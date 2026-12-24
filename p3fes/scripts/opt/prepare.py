#!/usr/bin/env python3
"""What p3fes_opt.py needs from the game: its segments in one piece and the map of its functions (ps2core's fnmap.py).

    prepare.py <SLUS_216.21> <output directory>      writes p3.elf, functions.csv and functions_jumptables.csv

These hold the game's code: they stay out of git, like everything else made from it."""
import os
import struct
import sys

PS2CORE = os.environ.get("PS2CORE", os.path.expanduser("~/Fun/ps2core"))
sys.path.insert(0, os.path.join(PS2CORE, "tools"))
TEXT_END = 0x5A1D4C     # the last function; data follows in the same segment


def flatten(src, dst):
    d = open(src, "rb").read()
    table, count = struct.unpack_from("<I", d, 0x1C)[0], struct.unpack_from("<H", d, 0x2C)[0]
    segs = []
    for k in range(count):
        kind, off, va, _, size, mem, _, _ = struct.unpack_from("<8I", d, table + 32 * k)
        if kind == 1 and size and va < 0x02000000:
            segs.append((va, off, size, mem))
    lo = min(s[0] for s in segs)
    data = bytearray(max(s[0] + s[2] for s in segs) - lo)
    for va, off, size, _ in segs:
        data[va - lo:va - lo + size] = d[off:off + size]
    end = max(s[0] + s[3] for s in segs)
    head = bytearray(d[:52])
    struct.pack_into("<I", head, 0x1C, 52)
    struct.pack_into("<H", head, 0x2C, 1)
    struct.pack_into("<I", head, 0x20, 0)
    struct.pack_into("<HH", head, 0x30, 0, 0)
    ph = struct.pack("<8I", 1, 0x1000, lo, lo, len(data), end - lo, 7, 0x1000)
    open(dst, "wb").write(bytes(head) + ph + bytes(0x1000 - 84) + data)


def main():
    if len(sys.argv) != 3:
        sys.exit(__doc__)
    out = sys.argv[2]
    os.makedirs(out, exist_ok=True)
    elf = os.path.join(out, "p3.elf")
    flatten(sys.argv[1], elf)
    import fnmap
    fnmap.text_extent = lambda im: TEXT_END
    sys.argv = ["fnmap.py", elf, os.path.join(out, "functions.csv")]
    return fnmap.main()


if __name__ == "__main__":
    sys.exit(main())
