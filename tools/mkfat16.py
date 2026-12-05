#!/usr/bin/env python3
"""mkfat16.py - 在磁盘镜像里生成 FAT12/FAT16 ESP 并写 MBR 分区表。

调用接口（由 build.ps1 使用）：

    python tools/mkfat16.py --image build/saylter-ide.img \
        --start 4416 --sectors 1728 --esp-dir build/esp \
        --total-sectors 262144

参数说明：
    --start           ESP 在镜像内的起始 LBA
    --sectors         ESP 占用的扇区数
    --esp-dir         要放进 ESP 的目录树（通常只有 EFI/BOOT/BOOTX64.EFI）
    --total-sectors   整盘扇区数，用于写 MBR 的 SlyzFS 分区
    --fs-start        SlyzFS 分区起始 LBA（默认 8192）
    --root-entries    根目录项数（默认 16，即 1 个扇区）

簇数小于 4085 时按 FAT12 生成，否则按 FAT16 生成。当前 1728 扇区的
ESP 一定是 FAT12；保留 FAT16 分支是因为参数可能被调大。

脚本只修改 --image 指向的普通文件，不接触任何物理磁盘。
"""

from __future__ import annotations

import argparse
import math
import os
import struct
import sys
from dataclasses import dataclass, field

SECTOR = 512
SECTORS_PER_CLUSTER = 1
RESERVED_SECTORS = 1
NUM_FATS = 2
MEDIA_DESC = 0xF8
FS_TYPE_FAT12 = b"FAT12   "
FS_TYPE_FAT16 = b"FAT16   "
EOC12 = 0xFFF
EOC16 = 0xFFFF
PART_TYPE_ESP = 0xEF
PART_TYPE_SLYZFS = 0x7F


@dataclass
class Entry:
    """ESP 目录树里的一个节点。"""

    name: str
    is_dir: bool
    size: int = 0
    data: bytes = b""
    children: list["Entry"] = field(default_factory=list)
    cluster: int = 0
    parent: "Entry | None" = None


def die(msg: str) -> None:
    print(f"mkfat16: {msg}", file=sys.stderr)
    sys.exit(1)


def scan_tree(root: str) -> Entry:
    """把 --esp-dir 读成一棵内存树。"""
    if not os.path.isdir(root):
        die(f"ESP 源目录不存在: {root}")

    def walk(path: str, name: str) -> Entry:
        node = Entry(name=name, is_dir=True)
        for item in sorted(os.listdir(path)):
            full = os.path.join(path, item)
            if os.path.isdir(full):
                child = walk(full, item)
                child.parent = node
                node.children.append(child)
            elif os.path.isfile(full):
                with open(full, "rb") as fh:
                    payload = fh.read()
                child = Entry(name=item, is_dir=False, size=len(payload), data=payload)
                child.parent = node
                node.children.append(child)
        return node

    return walk(root, "")


def to_83(name: str) -> bytes:
    """把文件名转成 8.3 大写形式，不足补空格。"""
    base = name
    ext = ""
    if "." in name:
        base, ext = name.rsplit(".", 1)
    base = base.upper()
    ext = ext.upper()
    if len(base) > 8 or len(ext) > 3:
        die(f"文件名不符合 8.3 规则: {name}")
    return base.ljust(8).encode("ascii") + ext.ljust(3).encode("ascii")


def dir_entry(name_bytes: bytes, attr: int, cluster: int, size: int) -> bytes:
    """生成一个 32 字节目录项；时间字段留 0。"""
    return struct.pack(
        "<11sBBBHHHHHHHI",
        name_bytes,
        attr,
        0,          # NTRes
        0,          # 创建时间 1/10 秒
        0, 0,       # 创建时间 / 日期
        0,          # 最后访问日期
        (cluster >> 16) & 0xFFFF,
        0, 0,       # 修改时间 / 日期
        cluster & 0xFFFF,
        size,
    )


def make_boot_sector(total_sectors: int, fat_sectors: int, root_entries: int,
                     total_clusters: int) -> bytes:
    """构造 FAT 引导扇区（也用于 FAT12/FAT16 的 BPB）。"""
    bs = bytearray(SECTOR)
    bs[0:3] = b"\xEB\x3C\x90"          # jmp short +0x3C; nop
    bs[3:11] = b"SAYLTER "             # OEM 名称
    struct.pack_into("<HBHBHHBHHHII", bs, 11,
                     SECTOR,                # 每扇区字节数
                     SECTORS_PER_CLUSTER,   # 每簇扇区数
                     RESERVED_SECTORS,      # 保留扇区数
                     NUM_FATS,              # FAT 份数
                     root_entries,          # 根目录项数
                     total_sectors if total_sectors < 0x10000 else 0,
                     MEDIA_DESC,
                     fat_sectors,           # 每份 FAT 扇区数
                     32, 64, 0,             # 每道扇区 / 磁头 / 隐藏扇区
                     total_sectors if total_sectors >= 0x10000 else 0)
    if total_clusters < 4085:
        struct.pack_into("<BBB I 11s 8s", bs, 36,
                         0, 0, 0x29, 0x12345678, b"SAYLTER ESP", FS_TYPE_FAT12)
    else:
        struct.pack_into("<BBB I 11s 8s", bs, 36,
                         0, 0, 0x29, 0x12345678, b"SAYLTER ESP", FS_TYPE_FAT16)
    bs[510] = 0x55
    bs[511] = 0xAA
    return bytes(bs)


class FatWriter:
    """按簇分配并写 FAT 表。"""

    def __init__(self, fat12: bool):
        self.fat12 = fat12
        self.entries: list[int] = [0, 0]   # 簇 0/1 保留

    def alloc(self) -> int:
        cluster = len(self.entries)
        self.entries.append(0)
        return cluster

    def link(self, cluster: int, next_cluster: int) -> None:
        while len(self.entries) <= cluster:
            self.entries.append(0)
        self.entries[cluster] = next_cluster

    def end(self, cluster: int) -> None:
        self.link(cluster, EOC12 if self.fat12 else EOC16)

    def to_bytes(self) -> bytes:
        if self.fat12:
            size = (len(self.entries) * 3 + 1) // 2
            buf = bytearray(size + 2)
            for idx, value in enumerate(self.entries):
                off = idx * 3 // 2
                if idx & 1:
                    buf[off] = (buf[off] & 0x0F) | ((value << 4) & 0xF0)
                    buf[off + 1] = (value >> 4) & 0xFF
                else:
                    buf[off] = value & 0xFF
                    buf[off + 1] = (buf[off + 1] & 0xF0) | ((value >> 8) & 0x0F)
            return bytes(buf)
        buf = bytearray(len(self.entries) * 2)
        for idx, value in enumerate(self.entries):
            struct.pack_into("<H", buf, idx * 2, value & 0xFFFF)
        return bytes(buf)


def assign_clusters(root: Entry, fat: FatWriter, cluster_bytes: int) -> None:
    """先序遍历分配簇号：目录至少 1 簇，文件按大小向上取整。"""
    for child in root.children:
        if child.is_dir:
            child.cluster = fat.alloc()
        elif child.size > 0:
            count = math.ceil(child.size / cluster_bytes)
            child.cluster = fat.alloc()
            for _ in range(count - 1):
                fat.alloc()
            for i in range(count - 1):
                fat.link(child.cluster + i, child.cluster + i + 1)
            fat.end(child.cluster + count - 1)
        else:
            child.cluster = 0

    for child in root.children:
        if child.is_dir:
            assign_clusters(child, fat, cluster_bytes)


def build_dir_bytes(node: Entry, cluster_bytes: int) -> bytes:
    """把一个目录节点序列化成一簇（或多簇）的目录数据。"""
    entries = bytearray()

    # 非根目录先写 . 和 ..
    if node.parent is not None:
        entries += dir_entry(b".          ", 0x10, node.cluster, 0)
        parent_cluster = node.parent.cluster if node.parent.parent is not None else 0
        entries += dir_entry(b"..         ", 0x10, parent_cluster, 0)

    for child in node.children:
        attr = 0x10 if child.is_dir else 0x20
        entries += dir_entry(to_83(child.name), attr, child.cluster,
                             0 if child.is_dir else child.size)

    needed = max(cluster_bytes, ((len(entries) + cluster_bytes - 1) // cluster_bytes) * cluster_bytes)
    return bytes(entries).ljust(needed, b"\x00")


def collect_dir_chain(node: Entry, out: list[Entry]) -> None:
    out.append(node)
    for child in node.children:
        if child.is_dir:
            collect_dir_chain(child, out)


def write_mbr(image: bytearray, start: int, sectors: int, total_sectors: int,
              fs_start: int) -> None:
    """只覆盖 446..510 的分区表，保留引导代码与 55AA 签名。"""
    def chs(lba: int) -> bytes:
        # 固件用 LBA 寻址，这里填规范里表示"使用 LBA"的常见占位值。
        return bytes((0xFE, 0xFF, 0xFF))

    part1 = struct.pack("<B3sB3sII", 0x80, chs(start), PART_TYPE_ESP,
                        chs(start + sectors - 1), start, sectors)
    fs_sectors = max(0, total_sectors - fs_start)
    part2 = struct.pack("<B3sB3sII", 0x00, chs(fs_start), PART_TYPE_SLYZFS,
                        chs(min(fs_start + fs_sectors - 1, 0xFFFFFF)),
                        fs_start, fs_sectors)
    image[446:446 + 16] = part1
    image[446 + 16:446 + 32] = part2
    image[446 + 32:446 + 64] = b"\x00" * 32
    image[510] = 0x55
    image[511] = 0xAA


def main() -> int:
    ap = argparse.ArgumentParser(description="生成 FAT ESP 并写 MBR 分区表")
    ap.add_argument("--image", required=True)
    ap.add_argument("--start", type=int, required=True)
    ap.add_argument("--sectors", type=int, required=True)
    ap.add_argument("--esp-dir", required=True)
    ap.add_argument("--total-sectors", type=int, required=True)
    ap.add_argument("--fs-start", type=int, default=8192)
    ap.add_argument("--root-entries", type=int, default=16)
    args = ap.parse_args()

    if args.sectors < 16:
        die(f"ESP 太小: {args.sectors} 扇区")
    if args.start + args.sectors > args.total_sectors:
        die("ESP 超出镜像范围")

    root_sectors = (args.root_entries * 32 + SECTOR - 1) // SECTOR
    fat_sectors = 1
    for _ in range(8):
        data_start = RESERVED_SECTORS + NUM_FATS * fat_sectors + root_sectors
        clusters = (args.sectors - data_start) // SECTORS_PER_CLUSTER
        if clusters <= 0:
            die("ESP 扇区数不足，无法容纳 FAT 与数据区")
        fat_bytes = math.ceil((clusters + 2) * (1.5 if clusters < 4085 else 2.0))
        need = math.ceil(fat_bytes / SECTOR)
        if need <= fat_sectors:
            break
        fat_sectors = need
    else:
        die("FAT 大小迭代未收敛")

    data_start = RESERVED_SECTORS + NUM_FATS * fat_sectors + root_sectors
    total_clusters = (args.sectors - data_start) // SECTORS_PER_CLUSTER
    fat12 = total_clusters < 4085
    cluster_bytes = SECTOR * SECTORS_PER_CLUSTER

    tree = scan_tree(args.esp_dir)
    fat = FatWriter(fat12)
    assign_clusters(tree, fat, cluster_bytes)

    root_dir = build_dir_bytes(tree, cluster_bytes)
    if len(root_dir) > root_sectors * SECTOR:
        die(f"根目录超过 {args.root_entries} 项")

    dirs: list[Entry] = []
    collect_dir_chain(tree, dirs)

    layout = bytearray(args.sectors * SECTOR)
    layout[0:SECTOR] = make_boot_sector(args.sectors, fat_sectors,
                                        args.root_entries, total_clusters)

    fat_bytes = fat.to_bytes()
    if len(fat_bytes) > fat_sectors * SECTOR:
        die("FAT 超出预留扇区")
    for i in range(NUM_FATS):
        off = (RESERVED_SECTORS + i * fat_sectors) * SECTOR
        layout[off:off + len(fat_bytes)] = fat_bytes

    root_off = (RESERVED_SECTORS + NUM_FATS * fat_sectors) * SECTOR
    layout[root_off:root_off + len(root_dir)] = root_dir

    def cluster_off(cluster: int) -> int:
        return (data_start + (cluster - 2) * SECTORS_PER_CLUSTER) * SECTOR

    for node in dirs:
        if node is tree:
            continue
        data = build_dir_bytes(node, cluster_bytes)
        off = cluster_off(node.cluster)
        if off + len(data) > len(layout):
            die(f"目录超出 ESP: {node.name}")
        layout[off:off + len(data)] = data

    def write_files(node: Entry) -> None:
        for child in node.children:
            if child.is_dir:
                write_files(child)
                continue
            if child.size == 0:
                continue
            off = cluster_off(child.cluster)
            if off + child.size > len(layout):
                die(f"文件超出 ESP: {child.name}")
            layout[off:off + child.size] = child.data

    write_files(tree)

    with open(args.image, "r+b") as fh:
        fh.seek(args.start * SECTOR)
        fh.write(layout)
        fh.seek(0)
        mbr = bytearray(fh.read(SECTOR))
        if len(mbr) < SECTOR:
            die("镜像小于一个扇区")
        write_mbr(mbr, args.start, args.sectors, args.total_sectors, args.fs_start)
        fh.seek(0)
        fh.write(mbr)

    print(f"mkfat16: FAT{'12' if fat12 else '16'} ESP LBA{args.start}.."
          f"{args.start + args.sectors - 1} ({args.sectors} sectors, "
          f"{total_clusters} clusters), root={args.root_entries}, "
          f"files={sum(1 for _ in walk_files(tree))}")
    return 0


def walk_files(node: Entry):
    for child in node.children:
        if child.is_dir:
            yield from walk_files(child)
        else:
            yield child


if __name__ == "__main__":
    sys.exit(main())
