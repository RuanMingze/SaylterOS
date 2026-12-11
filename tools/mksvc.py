#!/usr/bin/env python3
import struct
import sys


def main():
    if len(sys.argv) != 6:
        print("usage: mksvc.py <raw> <out> <load> <entry> <bss>")
        return 2
    raw, out, load, entry, bss = sys.argv[1:]
    data = open(raw, "rb").read()
    load = int(load, 0)
    entry = int(entry, 0)
    bss = int(bss, 0)
    if entry < load:
        print("entry < load")
        return 1
    hdr = b"SLYZSVC1"
    hdr += struct.pack("<IIQIIII", 1, 40, load, len(data), bss, entry - load, 0)
    open(out, "wb").write(hdr + data)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
