"""mkefiimg.py - 生成 El Torito 用的 FAT 启动镜像（无 MBR）

与 mkfat16.py 的区别：这里输出的是一个从偏移 0 开始的 FAT12/16
文件系统镜像，直接作为 ISO 的 EFI boot image 使用，不写 MBR 分区表。

用法：
    python tools/mkefiimg.py --out build/efi-installer.img \
        --sectors 4096 --src build/esp-installer
"""

from __future__ import annotations

import argparse
import math
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import mkfat16 as mf  # noqa: E402


def main() -> int:
    ap = argparse.ArgumentParser(description="生成 El Torito EFI FAT 镜像")
    ap.add_argument("--out", required=True)
    ap.add_argument("--sectors", type=int, default=4096)
    ap.add_argument("--src", required=True)
    ap.add_argument("--root-entries", type=int, default=32)
    args = ap.parse_args()

    if args.sectors < 64:
        mf.die("EFI 镜像太小")

    root_sectors = (args.root_entries * 32 + mf.SECTOR - 1) // mf.SECTOR
    fat_sectors = 1
    for _ in range(8):
        data_start = mf.RESERVED_SECTORS + mf.NUM_FATS * fat_sectors + root_sectors
        clusters = (args.sectors - data_start) // mf.SECTORS_PER_CLUSTER
        if clusters <= 0:
            mf.die("EFI 镜像扇区数不足")
        fat_bytes = math.ceil((clusters + 2) * (1.5 if clusters < 4085 else 2.0))
        need = math.ceil(fat_bytes / mf.SECTOR)
        if need <= fat_sectors:
            break
        fat_sectors = need
    else:
        mf.die("FAT 大小迭代未收敛")

    data_start = mf.RESERVED_SECTORS + mf.NUM_FATS * fat_sectors + root_sectors
    total_clusters = (args.sectors - data_start) // mf.SECTORS_PER_CLUSTER
    fat12 = total_clusters < 4085
    cluster_bytes = mf.SECTOR * mf.SECTORS_PER_CLUSTER

    tree = mf.scan_tree(args.src)
    fat = mf.FatWriter(fat12)
    mf.assign_clusters(tree, fat, cluster_bytes)

    root_dir = mf.build_dir_bytes(tree, cluster_bytes)
    if len(root_dir) > root_sectors * mf.SECTOR:
        mf.die(f"根目录超过 {args.root_entries} 项")

    dirs: list[mf.Entry] = []
    mf.collect_dir_chain(tree, dirs)

    layout = bytearray(args.sectors * mf.SECTOR)
    layout[0:mf.SECTOR] = mf.make_boot_sector(
        args.sectors, fat_sectors, args.root_entries, total_clusters)

    fat_bytes = fat.to_bytes()
    if len(fat_bytes) > fat_sectors * mf.SECTOR:
        mf.die("FAT 超出预留扇区")
    for i in range(mf.NUM_FATS):
        off = (mf.RESERVED_SECTORS + i * fat_sectors) * mf.SECTOR
        layout[off:off + len(fat_bytes)] = fat_bytes

    root_off = (mf.RESERVED_SECTORS + mf.NUM_FATS * fat_sectors) * mf.SECTOR
    layout[root_off:root_off + len(root_dir)] = root_dir

    def cluster_off(cluster: int) -> int:
        return (data_start + (cluster - 2) * mf.SECTORS_PER_CLUSTER) * mf.SECTOR

    for node in dirs:
        if node is tree:
            continue
        data = mf.build_dir_bytes(node, cluster_bytes)
        off = cluster_off(node.cluster)
        if off + len(data) > len(layout):
            mf.die(f"目录超出 EFI 镜像: {node.name}")
        layout[off:off + len(data)] = data

    def write_files(node: mf.Entry) -> None:
        for child in node.children:
            if child.is_dir:
                write_files(child)
                continue
            if child.size == 0:
                continue
            off = cluster_off(child.cluster)
            if off + child.size > len(layout):
                mf.die(f"文件超出 EFI 镜像: {child.name}")
            layout[off:off + child.size] = child.data

    write_files(tree)

    with open(args.out, "wb") as fh:
        fh.write(layout)

    files = sum(1 for _ in mf.walk_files(tree))
    print(f"mkefiimg: FAT{'12' if fat12 else '16'} {args.out} "
          f"({args.sectors} sectors, {total_clusters} clusters, files={files})")
    return 0


if __name__ == "__main__":
    sys.exit(main())
