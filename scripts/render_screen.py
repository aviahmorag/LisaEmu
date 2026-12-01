"""Render a Lisa 720x364 1-bpp framebuffer from a physical RAM dump to PNG.

Usage: render_screen.py <ram.bin> <phys_addr_hex> <out.png>
"""
import struct
import sys
import zlib

WIDTH, HEIGHT, ROW_BYTES = 720, 364, 90


def render(ram: bytes, addr: int) -> bytes:
    end = addr + ROW_BYTES * HEIGHT
    if end > len(ram):
        raise ValueError(f"framebuffer ${addr:X}..${end:X} is outside the {len(ram)}-byte dump")
    rows = bytearray()
    for y in range(HEIGHT):
        row = ram[addr + y * ROW_BYTES: addr + (y + 1) * ROW_BYTES]
        # Lisa: set bit = black. PNG 1-bit grayscale: set bit = white.
        rows.append(0)
        rows.extend(b ^ 0xFF for b in row)

    def chunk(kind: bytes, data: bytes) -> bytes:
        return struct.pack(">I", len(data)) + kind + data + struct.pack(">I", zlib.crc32(kind + data))

    header = struct.pack(">IIBBBBB", WIDTH, HEIGHT, 1, 0, 0, 0, 0)
    return b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", header) + chunk(b"IDAT", zlib.compress(bytes(rows))) + chunk(b"IEND", b"")


if __name__ == "__main__":
    if len(sys.argv) != 4:
        sys.exit(__doc__)
    with open(sys.argv[1], "rb") as f:
        data = f.read()
    with open(sys.argv[3], "wb") as f:
        f.write(render(data, int(sys.argv[2], 16)))
