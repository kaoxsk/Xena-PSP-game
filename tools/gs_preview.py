"""Rejoue hors ligne un sous-ensemble des commandes graphiques d'une capture privée."""
import argparse
from collections import Counter, deque
from dataclasses import dataclass
import math
from pathlib import Path

import numpy as np
from PIL import Image

from gs_trace import replay
from gs_vram import FORMATS, Memory
from vu_replay import VectorReplay, as_float

DIMENSION = 512
ALPHA_COMPARE = (None, None, np.less, np.less_equal, np.equal, np.greater_equal, np.greater, np.not_equal)


@dataclass
class Vertex:
    x: float
    y: float
    z: float
    stq: tuple
    rgba: tuple


class Preview:
    def __init__(self, output, frames):
        self.output = output
        self.frames = frames
        self.render_frames = (
            {frame - delta for frame in frames for delta in range(3) if frame >= delta}
            if frames is not None else None
        )
        self.stats = Counter()
        self.regs = [0] * 128
        self.priv = {}
        self.targets = {}
        self.depths = {}
        self.queued = deque(maxlen=3)
        self.fan_first = None
        self.last_target = None
        self.dirty = False
        self.vram = Memory()
        self.transfer = None
        self.upload = bytearray()

    def register(self, frame, path, reg, value):
        if reg >= len(self.regs):
            self.stats["unknown registers"] += 1
            return
        self.regs[reg] = value
        if reg == 0:
            self.queued.clear()
            self.fan_first = None
        elif reg in (4, 5, 12, 13) and (self.render_frames is None or frame in self.render_frames):
            self.vertex(reg, value)
        elif reg == 0x53:
            self.start_upload(value & 3)

    def start_upload(self, direction):
        self.transfer = None
        self.upload.clear()
        if direction:
            self.stats[f"unsupported transfer direction {direction}"] += 1
            return
        blit, pos, reg = self.regs[0x50:0x53]
        base, width, mode = (blit >> 32) & 0x3FFF, (blit >> 48) & 63, (blit >> 56) & 63
        x, y = (pos >> 32) & 2047, (pos >> 48) & 2047
        w, h = reg & 4095, (reg >> 32) & 4095
        if mode not in FORMATS or not 0 < w <= 1024 or not 0 < h <= 1024 or not width:
            self.stats[f"unsupported upload format {mode}"] += 1
            return
        self.transfer = (mode, base, width, x, y, w, h)

    def image(self, frame, path, data):
        if not self.transfer:
            return
        mode, base, width, x, y, w, h = self.transfer
        stride = FORMATS[mode][-1]
        required = w * h * stride if stride else (w * h + 1) // 2
        self.upload.extend(data[:required - len(self.upload)])
        if len(self.upload) == required:
            self.vram.upload(mode, base, width, x, y, w, h, bytes(self.upload))
            self.transfer = None
            self.upload.clear()
            self.stats[f"uploads format {mode}"] += 1

    def vif(self, *args):
        pass

    def privileged(self, frame, off, size, value):
        self.priv[off] = value

    def end_frame(self, frame):
        if frame not in self.frames or self.last_target is None:
            return
        image = self.targets[self.last_target]
        Image.fromarray(image[:, :, :3]).save(self.output / f"frame-{frame:04d}.png")
        self.stats["frames saved"] += 1

    def xy_origin(self, ctx):
        offset = self.regs[0x18 + ctx]
        return offset & 0xFFFF, (offset >> 32) & 0xFFFF

    def vertex(self, reg, word):
        prim = self.regs[0]
        ctx = (prim >> 9) & 1
        ox, oy = self.xy_origin(ctx)
        x, y = ((word & 0xFFFF) - ox) / 16, (((word >> 16) & 0xFFFF) - oy) / 16
        z = (word >> 32) & (0xFFFFFF if reg in (4, 12) else 0xFFFFFFFF)
        rgbaq = self.regs[1]
        rgba = tuple((rgbaq >> (8 * lane)) & 255 for lane in range(4))
        if prim & 0x100:  # fixed UV
            uv = self.regs[3]
            stq = ((uv & 0x3FFF) / 16, ((uv >> 16) & 0x3FFF) / 16, 1.0)
        else:
            st = self.regs[2]
            stq = (as_float(st & 0xFFFFFFFF), as_float(st >> 32), as_float(rgbaq >> 32))
        vertex = Vertex(x, y, z, stq, rgba)
        self.queued.append(vertex)
        if self.fan_first is None:
            self.fan_first = vertex
        if reg in (12, 13):
            return
        mode = prim & 7
        if mode == 6 and len(self.queued) >= 2:
            vertices = tuple(self.queued)[-2:]
            self.queued.clear()
            self.draw(prim, ctx, vertices)
        elif mode in (3, 4) and len(self.queued) == 3:
            self.draw(prim, ctx, tuple(self.queued))
            if mode == 3:
                self.queued.clear()
        elif mode == 5 and len(self.queued) == 3:
            self.draw(prim, ctx, (self.fan_first, self.queued[-2], self.queued[-1]))
        elif mode not in (3, 4, 5, 6):
            self.stats[f"unsupported primitive {mode}"] += 1

    def draw(self, prim, ctx, vertices):
        scissor = self.regs[0x40 + ctx]
        xmin = max(0, scissor & 0x7FF, math.floor(min(v.x for v in vertices)))
        xmax = min(DIMENSION, ((scissor >> 16) & 0x7FF) + 1, math.ceil(max(v.x for v in vertices)))
        ymin = max(0, (scissor >> 32) & 0x7FF, math.floor(min(v.y for v in vertices)))
        ymax = min(DIMENSION, ((scissor >> 48) & 0x7FF) + 1, math.ceil(max(v.y for v in vertices)))
        if xmin >= xmax or ymin >= ymax:
            return
        yy = np.arange(ymin, ymax, dtype=np.float32)[:, None] + 0.5
        xx = np.arange(xmin, xmax, dtype=np.float32)[None, :] + 0.5
        if len(vertices) == 2:
            a, b = vertices
            covered = (xx >= min(a.x, b.x)) & (xx < max(a.x, b.x)) & (yy >= min(a.y, b.y)) & (yy < max(a.y, b.y))
            weights = (0, 1)
        else:
            a, b, c = vertices
            area = (b.x - a.x) * (c.y - a.y) - (b.y - a.y) * (c.x - a.x)
            if not area:
                return
            # Use the GS's top-left convention so adjoining triangles do not blend their common edge twice.
            order = vertices if area > 0 else (a, c, b)
            edges = []
            included = []
            for start, end in zip(order, order[1:] + order[:1]):
                dx, dy = end.x - start.x, end.y - start.y
                edge = dx * (yy - start.y) - dy * (xx - start.x)
                edges.append(edge)
                included.append((edge > 0) | ((edge == 0) & (dy < 0 or (dy == 0 and dx > 0))))
            covered = included[0] & included[1] & included[2]
            weights = (edges[1] / abs(area), edges[2] / abs(area), edges[0] / abs(area))
            if area < 0:
                weights = (weights[0], weights[2], weights[1])
        if not np.any(covered):
            return
        color = np.broadcast_to(np.array(vertices[-1].rgba, dtype=np.float32), covered.shape + (4,))
        if prim & 8 and len(vertices) == 3:
            color = sum(w[:, :, None] * vertex.rgba for w, vertex in zip(weights, vertices))
        if prim & 16:
            if len(vertices) != 3:
                self.stats["textured sprites unsupported"] += 1
                return
            sampled = self.sample(prim, ctx, vertices, weights)
            if sampled is None:
                return
            texels, mode, color_mode = sampled
            if mode == 0:
                alpha = color[:, :, 3] * texels[:, :, 3] / 128 if color_mode else color[:, :, 3]
                color = np.concatenate((color[:, :, :3] * texels[:, :, :3] / 128, alpha[:, :, None]), axis=-1)
            elif mode == 1:
                alpha = texels[:, :, 3] if color_mode else color[:, :, 3]
                color = np.concatenate((texels[:, :, :3], alpha[:, :, None]), axis=-1)
            else:
                self.stats[f"unsupported texture function {mode}"] += 1
                return
        depth = sum(w * vertex.z for w, vertex in zip(weights, vertices))
        self.store(prim, ctx, (slice(ymin, ymax), slice(xmin, xmax)), covered, color, depth)
        self.stats["textured triangles" if prim & 16 else "flat primitives"] += 1

    def sample(self, prim, ctx, vertices, weights):
        tex = self.regs[6 + ctx]
        psm = (tex >> 20) & 63
        texture = self.vram.texture(tex, self.regs[0x3B])
        if texture is None:
            self.stats[f"texture unavailable format {psm}"] += 1
            return None
        self.stats[f"texture used format {psm}"] += 1
        width, height = 1 << ((tex >> 26) & 15), 1 << ((tex >> 30) & 15)
        s, t, q = (sum(w * vertex.stq[lane] for w, vertex in zip(weights, vertices)) for lane in range(3))
        if not prim & 0x100:
            safe_q = np.where(q != 0, q, 1)
            s, t = s * width / safe_q, t * height / safe_q
        clamp = self.regs[8 + ctx]
        filter_linear = (self.regs[0x14 + ctx] >> 5) & 1

        def indices(x, span, clamp_mode, low, high):
            ix = np.floor(x).astype(np.int32)
            if clamp_mode == 0:
                return ix & (span - 1)
            if clamp_mode == 1:
                return np.clip(ix, 0, span - 1)
            if clamp_mode == 2:
                ix = np.clip(ix, low, high)
            else:
                ix = (ix & low) | high
            return np.clip(ix, 0, span - 1)

        def read(x, y):
            ix = indices(x, width, clamp & 3, (clamp >> 4) & 1023, (clamp >> 14) & 1023)
            iy = indices(y, height, (clamp >> 2) & 3, (clamp >> 24) & 1023, (clamp >> 34) & 1023)
            return texture[iy, ix].astype(np.float32)

        if filter_linear:
            s -= 0.5
            t -= 0.5
            u, v = (s - np.floor(s))[:, :, None], (t - np.floor(t))[:, :, None]
            texels = (1 - v) * ((1 - u) * read(s, t) + u * read(s + 1, t)) + v * ((1 - u) * read(s, t + 1) + u * read(s + 1, t + 1))
        else:
            texels = read(s, t)
        return texels, (tex >> 35) & 3, (tex >> 34) & 1

    def store(self, prim, ctx, region, covered, color, depth):
        mode = self.regs[0x47 + ctx]
        if mode & 1:
            atst = (mode >> 1) & 7
            if (mode >> 12) & 3:  # other AFAIL modes are not included in the preview
                self.stats["unsupported alpha fail mode"] += 1
            if atst == 0:
                return
            if atst >= 2:
                alpha = np.clip(color[:, :, 3], 0, 255).astype(np.int32)
                covered &= ALPHA_COMPARE[atst](alpha, (mode >> 4) & 255)
        frame = self.regs[0x4C + ctx]
        frame_format = (frame >> 24) & 63
        if frame_format not in (0, 1):
            self.stats[f"unsupported framebuffer format {frame_format}"] += 1
            return
        base = frame & 0x1FF
        if base not in self.targets:
            self.targets[base] = np.zeros((DIMENSION, DIMENSION, 4), dtype=np.uint8)
        target = self.targets[base][region]
        zbuf = self.regs[0x4E + ctx]
        zbase = zbuf & 0x1FF
        if zbase not in self.depths:
            self.depths[zbase] = np.zeros((DIMENSION, DIMENSION), dtype=np.float32)
        zregion = self.depths[zbase][region]
        if mode & (1 << 16):
            func = (mode >> 17) & 3
            if func == 0:
                return
            if func == 2:
                covered &= depth >= zregion
            elif func == 3:
                covered &= depth > zregion
        if not np.any(covered):
            return
        src = np.clip(color[covered], 0, 255)
        if prim & 0x40:
            alpha = self.regs[0x42 + ctx]
            a, b, c, d = ((alpha >> (2 * i)) & 3 for i in range(4))
            dst = target[covered].astype(np.float32)
            colors = (src[:, :3], dst[:, :3], 0, 0)
            factor = (src[:, 3:4], dst[:, 3:4], (alpha >> 32) & 255, 0)[c]
            src[:, :3] = (colors[a] - colors[b]) * factor / 128 + colors[d]
        mask = np.array([(frame >> (32 + 8 * lane)) & 255 for lane in range(4)], dtype=np.uint8)
        if frame_format == 1:
            mask[3] = 0xFF
        target[covered] = (np.clip(src, 0, 255).astype(np.uint8) & ~mask) | (target[covered] & mask)
        if not (zbuf >> 32) & 1:
            zregion[covered] = np.broadcast_to(depth, covered.shape)[covered]
        self.last_target = base
        self.dirty = True


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("capture", type=Path)
    parser.add_argument("output", type=Path)
    parser.add_argument("frames", type=int, nargs="+")
    args = parser.parse_args()
    destination = args.output.resolve()
    if any(git.is_file() or (git / "HEAD").is_file()
           for git in (parent / ".git" for parent in (destination, *destination.parents))):
        parser.error("Les images de jeu doivent rester hors d'un dépôt Git.")
    destination.mkdir(mode=0o700)
    sink = Preview(destination, set(args.frames))
    vector = VectorReplay(sink, max(args.frames))
    with args.capture.open("rb") as file:
        replay(file, vector, through_frame=max(args.frames))
    print(sink.stats)
    print("VU GIF transfers", sum(vector.vu.kick_sizes.values()))


if __name__ == "__main__":
    main()
