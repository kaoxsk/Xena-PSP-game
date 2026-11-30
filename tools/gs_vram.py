"""VRAM address mapping for the GS pixel formats exercised by the preview."""
import numpy as np

PSMCT32, PSMCT16, PSMCT16S, PSMT8, PSMT4 = 0x00, 0x02, 0x0A, 0x13, 0x14
VRAM_SIZE = 4 << 20
FORMATS = {
    PSMCT32: (64, 32, 8, 8, 4),
    PSMCT16: (64, 64, 16, 8, 2),
    PSMCT16S: (64, 64, 16, 8, 2),
    PSMT8: (128, 64, 16, 16, 1),
    PSMT4: (128, 128, 32, 16, 0),
}


def bit(value, n):
    return (value >> n) & 1


def block_number(mode, x, y):
    if mode in (PSMCT32, PSMT8):
        return bit(x, 0) | (bit(y, 0) << 1) | (bit(x, 1) << 2) | (bit(y, 1) << 3) | (bit(x, 2) << 4)
    if mode == PSMCT16S:
        return bit(y, 0) | (bit(x, 0) << 1) | (bit(y, 2) << 2) | (bit(y, 1) << 3) | (bit(x, 1) << 4)
    return bit(y, 0) | (bit(x, 0) << 1) | (bit(y, 1) << 2) | (bit(x, 1) << 3) | (bit(y, 2) << 4)


def block_offset(mode, x, y):
    if mode == PSMCT32:
        return bit(x, 0) | (bit(y, 0) << 1) | ((x & 6) << 1) | ((y & 6) << 3)
    if mode in (PSMCT16S, PSMCT16):
        return bit(x, 3) | (bit(x, 0) << 1) | (bit(y, 0) << 2) | ((x & 6) << 2) | ((y & 6) << 4)
    toggle = bit(x, 2) ^ bit(y, 1) ^ bit(y, 2)
    if mode == PSMT8:
        return bit(y, 1) | (bit(x, 3) << 1) | (bit(x, 0) << 2) | (bit(y, 0) << 3) | (bit(x, 1) << 4) | (toggle << 5) | ((y & 12) << 4)
    return bit(y, 1) | ((x & 24) >> 2) | (bit(x, 0) << 3) | (bit(y, 0) << 4) | (bit(x, 1) << 5) | (toggle << 6) | ((y & 12) << 5)


def address(mode, base, pitch, x, y):
    pw, ph, bw, bh, scale = FORMATS[mode]
    pages = x // pw + y // ph * (pitch // (pw // 64))
    block = block_number(mode, x % pw // bw, y % ph // bh)
    offset = block_offset(mode, x % bw, y % bh)
    origin = (base + 32 * pages + block) << 8
    if scale:
        return (origin + scale * offset) % VRAM_SIZE
    return ((origin + offset // 2) % VRAM_SIZE, (offset & 1) * 4)


def clut_offsets(mode):
    index = np.arange(16 if mode == PSMT4 else 256, dtype=np.int32)
    # CSM1 RGBA32 palette entries within the first 16-color block have XY order 8x2.
    low = block_offset(PSMCT32, index & 7, bit(index, 3))
    if mode == PSMT8:
        low |= ((index & 16) << 2) | ((index & 96) >> 1) | (index & 128)
    return low


class Memory:
    def __init__(self):
        self.data = np.zeros(VRAM_SIZE, dtype=np.uint8)
        self.cache = {}

    def upload(self, mode, base, pitch, x, y, w, h, data):
        stride = FORMATS[mode][-1]
        sy, sx = np.ogrid[y:y + h, x:x + w]
        locations = address(mode, base, pitch, sx, sy)
        if stride:
            pixels = np.frombuffer(data, dtype=np.uint8).reshape(h, w, stride)
            self.data[locations[:, :, None] + np.arange(stride)] = pixels
        else:
            source = np.frombuffer(data, dtype=np.uint8)
            indices = np.arange(w * h)
            values = ((source[indices // 2] >> (4 * (indices & 1))) & 15).astype(np.uint8).reshape(h, w)
            offsets, shifts = locations
            for shift in (0, 4):
                match = shifts == shift
                dest = offsets[match]
                other_bits = 0xF0 if shift == 0 else 0x0F
                self.data[dest] = (self.data[dest] & other_bits) | (values[match] << shift)
        self.cache.clear()

    def texture(self, tex0, texa):
        key = tex0, texa
        if key in self.cache:
            return self.cache[key]
        base, pitch, mode = tex0 & 0x3FFF, (tex0 >> 14) & 63, (tex0 >> 20) & 63
        width, height = 1 << ((tex0 >> 26) & 15), 1 << ((tex0 >> 30) & 15)
        if mode not in FORMATS or max(width, height) > 1024:
            return None
        y, x = np.ogrid[:height, :width]
        offsets = address(mode, base, pitch, x, y)
        if mode == PSMCT32:
            color = self.data[offsets[:, :, None] + np.arange(4)]
        elif mode in (PSMCT16, PSMCT16S):
            pixels = self.data.view("<u2")[offsets // 2]
            color = np.empty((height, width, 4), dtype=np.uint8)
            for lane in range(3):
                color[:, :, lane] = ((pixels >> (5 * lane)) & 31) << 3
            color[:, :, 3] = np.where(pixels >> 15, (texa >> 32) & 255, texa & 255)
            if (texa >> 15) & 1:
                color[:, :, 3] = np.where(pixels & 0x7FFF, color[:, :, 3], 0)
        else:
            cbp, cpsm, csm = (tex0 >> 37) & 0x3FFF, (tex0 >> 51) & 15, (tex0 >> 55) & 1
            if cpsm or csm:
                return None
            if mode == PSMT8:
                indices = self.data[offsets]
            else:
                locations, shifts = offsets
                indices = (self.data[locations] >> shifts) & 15
            locations = (cbp * 256 + 4 * clut_offsets(mode)) % VRAM_SIZE
            palette = self.data[locations[:, None] + np.arange(4)]
            color = palette[indices]
        self.cache[key] = color
        return color
