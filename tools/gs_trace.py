"""Replay the GIF and VIF1 input of a PS2RC host capture."""
import argparse
from collections import Counter
import struct
from pathlib import Path

MAGIC = b"PS2G\x01\x00\x00\x00"
RECORD = struct.Struct("<III")
QWORD = struct.Struct("<QQ")
PRIVILEGED, VIF1, FRAME_END, GIF_PATH3 = 0, 1, 2, 3


def records(stream):
    if stream.read(len(MAGIC)) != MAGIC:
        raise ValueError("Wrong GS capture signature or version")
    previous_frame = 0
    previous_closed = False
    while header := stream.read(RECORD.size):
        if len(header) != RECORD.size:
            raise ValueError("Truncated GS capture header")
        frame, channel, size = RECORD.unpack(header)
        valid_size = size == 0 if channel == FRAME_END else 0 < size <= 4096 and size % 4 == 0
        if frame < previous_frame or (frame == previous_frame and previous_closed) or not valid_size:
            raise ValueError(f"Invalid record at frame {frame}")
        data = stream.read(size)
        if len(data) != size:
            raise ValueError(f"Truncated record at frame {frame}")
        previous_frame = frame
        previous_closed = channel == FRAME_END
        yield frame, channel, data


class GifDecoder:
    def __init__(self, sink, path):
        self.sink = sink
        self.path = path
        self.data = bytearray()
        self.count = 0
        self.format = 0
        self.regs = ()
        self.reg_index = 0
        self.q = 0x3F800000

    def feed(self, frame, data):
        self.data.extend(data)
        usable = len(self.data) & ~15
        pos = 0
        while pos < usable:
            if self.count and self.format >= 2:
                blocks = min(self.count, (usable - pos) // 16)
                end = pos + 16 * blocks
                self.sink.image(frame, self.path, self.data[pos:end])
                self.count -= blocks
                pos = end
                continue
            low, high = QWORD.unpack_from(self.data, pos)
            pos += 16
            if not self.count:
                loops = low & 0x7FFF
                nreg = ((low >> 60) & 15) or 16
                self.format = (low >> 58) & 3
                self.regs = tuple((high >> (4 * index)) & 15 for index in range(nreg))
                self.reg_index = 0
                self.q = 0x3F800000
                self.count = loops * nreg if self.format < 2 else loops
                if self.format == 0 and (low >> 46) & 1:
                    self.sink.register(frame, self.path, 0, (low >> 47) & 0x7FF)
            elif self.format == 1:
                self.write(frame, low)
                if self.count:
                    self.write(frame, high)
            else:
                self.write_packed(frame, low, high)
        del self.data[:usable]

    def next_register(self):
        register = self.regs[self.reg_index]
        self.reg_index = (self.reg_index + 1) % len(self.regs)
        self.count -= 1
        return register

    def write(self, frame, value):
        self.sink.register(frame, self.path, self.next_register(), value)

    def write_packed(self, frame, low, high):
        register = self.next_register()
        if register == 0xE:  # A+D
            self.sink.register(frame, self.path, high & 0xFF, low)
        elif register == 0x1:  # RGBAQ
            rgba = (low & 0xFF) | ((low >> 24) & 0xFF00)
            rgba |= ((high << 16) & 0xFF0000) | ((high >> 8) & 0xFF000000)
            self.sink.register(frame, self.path, register, rgba | (self.q << 32))
        elif register == 0x2:  # ST
            self.q = high & 0xFFFFFFFF
            self.sink.register(frame, self.path, register, low)
        elif register == 0x3:  # UV
            self.sink.register(frame, self.path, register, (low & 0x3FFF) | ((low >> 16) & 0x3FFF0000))
        elif register in (4, 5, 12, 13):  # XYZF2, XYZ2, XYZF3, XYZ3
            xy = (low & 0xFFFF) | ((low >> 16) & 0xFFFF0000)
            zf = high & 0xFFFFFFFF
            if register in (4, 12):
                zf = ((high >> 4) & 0xFFFFFF) | ((high >> 12) & 0xFF000000)
            if (high >> 47) & 1 and register < 8:  # ADC disables drawing, while still advancing the vertex queue.
                register += 8
            self.sink.register(frame, self.path, register, xy | (zf << 32))
        elif register not in (0xB, 0xF):
            self.sink.register(frame, self.path, register, low)


class Vif1Decoder:
    NO_PAYLOAD = frozenset((0, 1, 2, 3, 4, 5, 6, 7, 0x10, 0x11, 0x13, 0x14, 0x15, 0x17))

    def __init__(self, gif, sink):
        self.gif = gif
        self.sink = sink
        self.data = bytearray()
        self.remaining = 0
        self.direct = False
        self.pending = None
        self.payload = bytearray()
        self.cycle_length = 1
        self.write_length = 1

    def feed(self, frame, data):
        self.data.extend(data)
        pos = 0
        while pos + 4 <= len(self.data):
            if self.remaining:
                length = min(self.remaining, len(self.data) - pos)
                if self.direct:
                    self.gif.feed(frame, self.data[pos:pos + length])
                elif self.pending is not None:
                    self.payload.extend(self.data[pos:pos + length])
                self.remaining -= length
                pos += length
                if not self.remaining and self.pending is not None:
                    self.sink.payload(frame, *self.pending, self.payload)
                    self.pending = None
                    self.payload.clear()
                continue
            word, = struct.unpack_from("<I", self.data, pos)
            pos += 4
            command = (word >> 24) & 0x7F
            count = ((word >> 16) & 0xFF) or 256
            immediate = word & 0xFFFF
            self.sink.vif(frame, command, count, immediate)
            self.direct = command in (0x50, 0x51)
            if command == 1:
                self.cycle_length = immediate & 0xFF
                self.write_length = (immediate >> 8) or 256
            elif command == 0x20:
                self.remaining = 4
            elif command in (0x30, 0x31):
                self.remaining = 16
            elif command == 0x4A:
                self.remaining = 8 * count
            elif self.direct:
                self.remaining = 16 * (immediate or 65536)
            elif command >= 0x60:
                elements = count
                if self.write_length > self.cycle_length:
                    groups, tail = divmod(count, self.write_length)
                    elements = groups * self.cycle_length + min(tail, self.cycle_length)
                components = ((command >> 2) & 3) + 1
                width = command & 3
                bits = 16 if width == 3 else (32 >> width) * components
                self.remaining = ((bits * elements + 31) // 32) * 4
            elif command not in self.NO_PAYLOAD:
                raise ValueError(f"Unsupported VIF1 command 0x{command:02x} at frame {frame}")
            if command == 0x4A or command >= 0x60 or command in (0x20, 0x30, 0x31):
                if self.remaining:
                    self.pending = (command, count, immediate)
                else:
                    self.sink.payload(frame, command, count, immediate, self.payload)
        del self.data[:pos]


def replay(stream, sink, through_frame=None, *, vif1=None):
    path3 = GifDecoder(sink, 3)
    if vif1 is None:
        vif1 = Vif1Decoder(GifDecoder(sink, 2), sink)
    frame = None
    for next_frame, channel, data in records(stream):
        if frame is not None and next_frame != frame:
            sink.end_frame(frame)
        if through_frame is not None and next_frame > through_frame:
            return
        frame = next_frame
        if channel == FRAME_END:
            sink.end_frame(frame)
            frame = None
        elif channel == PRIVILEGED and len(data) == 16:
            off, size, value = struct.unpack("<IIQ", data)
            sink.privileged(frame, off, size, value)
        elif channel == VIF1:
            vif1.feed(frame, data)
        elif channel == GIF_PATH3:
            path3.feed(frame, data)
        else:
            raise ValueError(f"Unknown GS capture channel {channel} at frame {frame}")
    if frame is not None:
        sink.end_frame(frame)


class Stats:
    def __init__(self):
        self.frames = set()
        self.commands = Counter()
        self.registers = Counter()
        self.priv = {}
        self.img = Counter()
        self.primitive = 0
        self.draws = Counter()
        self.transfers = Counter()
        self.texture_modes = Counter()
        self.last = {}

    def register(self, frame, path, reg, value):
        self.registers[path, reg] += 1
        self.last[reg] = value
        if reg == 0:
            self.primitive = value
        elif reg in (4, 5):
            self.draws[self.primitive & 7, (self.primitive >> 4) & 1] += 1
            self.frames.add(frame)
        elif reg == 0x53:
            buf = self.last.get(0x50, 0)
            self.transfers[value & 3, (buf >> 56) & 0x3F] += 1
        elif reg in (6, 7):
            self.texture_modes[(value >> 20) & 0x3F, (value >> 51) & 15] += 1

    def image(self, frame, path, data):
        self.img[path] += len(data)

    def vif(self, frame, command, count, immediate):
        self.commands[command] += 1

    def payload(self, frame, command, count, immediate, data):
        pass

    def privileged(self, frame, off, size, value):
        self.priv[off] = value

    def end_frame(self, frame):
        pass

    def report(self):
        print("Frames with vertices:", len(self.frames), min(self.frames, default=None), max(self.frames, default=None))
        print("VIF1 commands:", [(f"{k:02x}", n) for k, n in sorted(self.commands.items())])
        print("Vertices by primitive type and texture enable:", self.draws)
        print("Image bytes by GIF path:", self.img)
        print("Transfers by direction and destination PSM:", self.transfers)
        print("Texture/CLUT PSM combinations:", self.texture_modes)
        print("GS privileged registers:", {f"{reg:04x}": f"{v:016x}" for reg, v in sorted(self.priv.items())})
        print("GS register writes by GIF path:", sorted(self.registers.items()))


def main():
    parser = argparse.ArgumentParser(description="Summarize a PS2RC host graphics capture.")
    parser.add_argument("capture", type=Path)
    parser.add_argument("--through-frame", type=int)
    args = parser.parse_args()
    stats = Stats()
    with args.capture.open("rb") as capture:
        replay(capture, stats, args.through_frame)
    stats.report()


if __name__ == "__main__":
    main()
