#!/usr/bin/env python3
import os
import subprocess
import sys

SECTOR = 512
SECTOR_BOOT = 0
SECTOR_STAGE2 = 1
SECTOR_PM = 5
SECTOR_KERNEL = 19
SECTOR_MODULE = 6144
SECTOR_FS = 8192
IDE_SECTORS = 262144


def write_at(f, lba, path):
    f.seek(lba * SECTOR)
    f.write(open(path, "rb").read())


def main():
    if len(sys.argv) < 9:
        print("usage: mkimage.py <out> <boot> <stage2> <pm> <kernel> <module.slys> <module.bin> <mkfs2> [src=dst ...]")
        return 2
    out, boot, stage2, pm, kernel, module_slys, module_bin, mkfs2 = sys.argv[1:9]
    preload = sys.argv[9:]

    out = os.path.abspath(out)
    with open(out, "wb") as f:
        f.truncate(IDE_SECTORS * SECTOR)
        write_at(f, SECTOR_BOOT, boot)
        write_at(f, SECTOR_STAGE2, stage2)
        write_at(f, SECTOR_PM, pm)
        write_at(f, SECTOR_KERNEL, kernel)
        write_at(f, SECTOR_MODULE, module_slys)

    args = [os.path.abspath(mkfs2), out, os.path.abspath(module_bin)]
    for item in preload:
        src, dst = item.split("=", 1)
        args.append(os.path.abspath(src) + "=" + dst)
    rc = subprocess.call(args)
    if rc != 0:
        print("mkfs2 failed:", rc)
        return rc
    print("image:", out, os.path.getsize(out), "bytes")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
