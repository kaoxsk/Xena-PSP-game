"""Verify pixels from the public PSP example's synthetic GS packets."""

from pathlib import Path
import struct
import sys


def check(path):
    data = Path(path).read_bytes()
    offset = struct.unpack_from("<I", data, 10)[0]
    width, height, planes, bits = struct.unpack_from("<iiHH", data, 18)
    if data[:2] != b"BM" or (width, height, planes, bits) != (480, 272, 1, 24):
        raise ValueError("Unexpected PSP framebuffer screenshot format.")

    stride = (width * 3 + 3) & ~3
    pixels = {
        (10, 15): (255, 0, 0),
        (50, 15): (0, 0, 255),
        (110, 100): (255, 0, 0),
        (365, 200): (0, 0, 255),
        (200, 15): (0, 255, 0),
        (218, 15): (0, 0, 0),
        (470, 270): (0, 0, 0),
    }
    for (x, y), rgb in pixels.items():
        start = offset + (height - 1 - y) * stride + x * 3
        actual = tuple(reversed(data[start:start + 3]))
        if actual != rgb:
            raise ValueError(f"PSP pixel {(x, y)} was {actual}, expected {rgb}.")
    print("PSP framebuffer passed the fixed UV, STQ and clipped sprite checks.")


if __name__ == "__main__":
    check(sys.argv[1])
