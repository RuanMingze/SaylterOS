/* ============================================================
 * slyzfs_ro.c - SlyzFS v2 只读解析器实现
 * ------------------------------------------------------------
 * 磁盘格式（与 src/fs/slyzfs2.slyz3 完全一致）：
 *
 * 卷头（512B，卷起始 LBA）
 *   +0  magic u64 = 0x324C4F565A594C53
 *   +8  version u16 = 2
 *   +12 cluster_bytes u32
 *   +16 total_clusters u64（本解析器按 32 位读取）
 *   +24 mft_lba u64
 *   +32 mft_records u32
 *   +40 bitmap_lba u64
 *   +52 log_lba u64
 *   +64 root_record u64
 *   +152 crc32（前 152 字节）
 *
 * MFT 记录（4KB）
 *   +0 "FILE"，+4 USA 偏移，+6 USA 项数，+20 属性区偏移，
 *   +22 flags（bit0 in-use，bit1 目录）
 *
 * 属性
 *   +0 type，+4 len，+8 resident
 *   0x30 文件名：+32 名字长度，+48 名字
 *   0x80 数据：+32 extent 数，+48 文件大小，+64 起每 16B 一段
 *        （+0 LBA u64，+8 簇数 u32）
 *   0x90 目录索引根：+24 首索引块 LBA u64，+32 块数 u32
 *
 * 索引块（4KB）
 *   +0 "INDX"，+4 USA 偏移，+6 USA 项数，+16 下一块，
 *   +24 条目数，+64 起为条目（+0 记录号 u32，+4 flags u16，
 *   +6 名字长度 u16，+8 条目长度 u16，+16 名字）
 * ============================================================ */

#include <stdint.h>

#include "slyzfs_ro.h"
#include "version_block.h"

#define SFS_VOL_MAGIC       0x324C4F565A594C53ull
#define SFS_REC_MAGIC       0x454C4946u
#define SFS_INDX_MAGIC      0x58444E49u
#define SFS_ATTR_END        0xFFFFFFFFu
#define SFS_ATTR_NAME       0x30u
#define SFS_ATTR_DATA       0x80u
#define SFS_ATTR_INDEX      0x90u

static uint16_t ro_u16(const uint8_t *p) {
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static uint32_t ro_u32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint64_t ro_u64(const uint8_t *p) {
    return (uint64_t)ro_u32(p) | ((uint64_t)ro_u32(p + 4) << 32);
}

static void ro_copy(void *dst, const void *src, uint32_t n) {
    uint8_t *d = (uint8_t *)dst;
    const uint8_t *s = (const uint8_t *)src;
    for (uint32_t i = 0; i < n; i++) d[i] = s[i];
}

static void ro_zero(void *dst, uint32_t n) {
    uint8_t *p = (uint8_t *)dst;
    for (uint32_t i = 0; i < n; i++) p[i] = 0;
}

/* USA 校验并还原：每 512 字节扇区末尾 2 字节先与 USN 比较，
 * 一致后替换成数组里保存的真实值。 */
static int ro_usa_fix(uint8_t *p, uint32_t bytes) {
    if (bytes < 512u * 2u) return 0;

    uint16_t off = ro_u16(p + 4);
    uint16_t cnt = ro_u16(p + 6);
    if (cnt < 2u) return 0;
    if ((uint32_t)off + (uint32_t)cnt * 2u > bytes) return 0;
    if ((uint32_t)(cnt - 1u) * 512u > bytes) return 0;

    uint16_t usn = ro_u16(p + off);
    for (uint32_t i = 1; i < cnt; i++) {
        uint32_t pos = i * 512u - 2u;
        if (ro_u16(p + pos) != usn) return 0;
    }
    for (uint32_t i = 1; i < cnt; i++) {
        uint32_t pos = i * 512u - 2u;
        uint16_t real = ro_u16(p + off + i * 2u);
        p[pos] = (uint8_t)(real & 0xFFu);
        p[pos + 1] = (uint8_t)(real >> 8);
    }
    return 1;
}

/* 读取一条 MFT 记录并做完整性检查，结果留在 ro->rec。 */
static int ro_load_rec(struct SfsRo *ro, uint32_t rec) {
    if (!ro || !ro->src) return 0;
    if (rec >= ro->mft_records) return 0;
    if (ro->rec_loaded && ro->rec_index == rec) return 1;

    uint32_t lba = ro->mft_lba + rec * 8u;
    if (!img_src_read(ro->src, lba * 512u, ro->rec, SFS_RO_REC_BYTES)) {
        ro->rec_loaded = 0;
        return 0;
    }
    if (ro_u32(ro->rec) != SFS_REC_MAGIC) {
        ro->rec_loaded = 0;
        return 0;
    }
    if (!ro_usa_fix(ro->rec, SFS_RO_REC_BYTES)) {
        ro->rec_loaded = 0;
        return 0;
    }

    ro->rec_index = rec;
    ro->rec_loaded = 1;
    return 1;
}

/* 在记录里查找属性，返回属性偏移；找不到返回 0。 */
static uint32_t ro_attr_find(struct SfsRo *ro, uint32_t type) {
    if (!ro || !ro->rec_loaded) return 0;

    uint32_t off = ro_u16(ro->rec + 20);
    if (off < 24u || off >= SFS_RO_REC_BYTES) return 0;

    for (uint32_t guard = 0; guard < 64u; guard++) {
        if (off + 8u > SFS_RO_REC_BYTES) return 0;
        uint32_t t = ro_u32(ro->rec + off);
        if (t == SFS_ATTR_END) return 0;
        if (t == type) return off;
        uint32_t len = ro_u32(ro->rec + off + 4u);
        if (len < 16u || off + len > SFS_RO_REC_BYTES) return 0;
        off += len;
    }
    return 0;
}

int sfs_ro_mount(struct SfsRo *ro, struct ImgSrc *src, uint32_t vol_lba) {
    if (!ro || !src) return 0;

    ro_zero(ro, (uint32_t)sizeof(*ro));
    ro->src = src;
    ro->vol_lba = vol_lba;

    uint8_t hdr[512];
    if (!img_src_read(src, vol_lba * 512u, hdr, (uint32_t)sizeof(hdr))) {
        return 0;
    }
    if (ro_u64(hdr) != SFS_VOL_MAGIC) return 0;
    if (ro_u16(hdr + 8) != 2u) return 0;
    if (ro_u32(hdr + 152) != slyver_crc32(hdr, 152u)) return 0;

    uint32_t cluster_bytes = ro_u32(hdr + 12);
    if (cluster_bytes != 4096u) return 0;

    uint64_t total = ro_u64(hdr + 16);
    if (total == 0 || total > 0xFFFFFFFFull) return 0;

    uint64_t mft_lba = ro_u64(hdr + 24);
    if (mft_lba == 0 || mft_lba > 0xFFFFFFFFull) return 0;

    uint32_t mft_records = ro_u32(hdr + 32);
    if (mft_records == 0) return 0;

    uint64_t root = ro_u64(hdr + 64);
    if (root >= mft_records) return 0;

    ro->cluster_bytes = cluster_bytes;
    ro->total_clusters = (uint32_t)total;
    ro->mft_lba = (uint32_t)mft_lba;
    ro->mft_records = mft_records;
    ro->root_record = (uint32_t)root;
    ro->rec_loaded = 0;
    return 1;
}

uint32_t sfs_ro_root(const struct SfsRo *ro) {
    return ro ? ro->root_record : 0;
}

int sfs_ro_entry(struct SfsRo *ro, uint32_t rec, struct SfsRoEntry *out) {
    if (!ro || !out) return 0;
    if (!ro_load_rec(ro, rec)) return 0;

    uint16_t flags = ro_u16(ro->rec + 22);
    if ((flags & 1u) == 0u) return 0;

    uint32_t name_off = ro_attr_find(ro, SFS_ATTR_NAME);
    if (name_off == 0) return 0;

    uint16_t nlen = ro_u16(ro->rec + name_off + 32);
    if (nlen > 255u) nlen = 255u;

    ro_zero(out, (uint32_t)sizeof(*out));
    out->record = rec;
    out->flags = flags;
    out->name_len = nlen;
    ro_copy(out->name, ro->rec + name_off + 48, nlen);
    out->name[nlen] = '\0';

    uint32_t data_off = ro_attr_find(ro, SFS_ATTR_DATA);
    if (data_off != 0) {
        uint64_t size = ro_u64(ro->rec + data_off + 48);
        if (size > 0xFFFFFFFFull) size = 0xFFFFFFFFull;
        out->size = (uint32_t)size;
    } else {
        out->size = 0;
    }
    return 1;
}

int sfs_ro_iter_open(struct SfsRo *ro, struct SfsRoIter *it, uint32_t dir_rec) {
    if (!ro || !it) return 0;
    if (!ro_load_rec(ro, dir_rec)) return 0;

    uint16_t flags = ro_u16(ro->rec + 22);
    if ((flags & 2u) == 0u) return 0;

    uint32_t root = ro_attr_find(ro, SFS_ATTR_INDEX);
    if (root == 0) return 0;

    uint64_t blk = ro_u64(ro->rec + root + 24);
    uint32_t blocks = ro_u32(ro->rec + root + 32);
    if (blk == 0 || blk > 0xFFFFFFFFull) return 0;

    ro_zero(it, (uint32_t)sizeof(*it));
    it->blk_lba = (uint32_t)blk;
    it->blk_count = blocks;
    it->loaded = 0;
    return 1;
}

int sfs_ro_iter_next(struct SfsRo *ro, struct SfsRoIter *it,
                     struct SfsRoEntry *out) {
    if (!ro || !it || !out) return 0;

    for (uint32_t guard = 0; guard < 4096u; guard++) {
        if (!it->loaded || it->entry_index >= it->entries) {
            if (it->loaded) {
                uint32_t next = ro_u32(it->buf + 16);
                it->blk_index++;
                if (next == 0) return 0;
                it->blk_lba = next;
            }
            if (it->blk_lba == 0) return 0;
            if (!img_src_read(ro->src, it->blk_lba * 512u,
                              it->buf, SFS_RO_REC_BYTES)) {
                return 0;
            }
            if (ro_u32(it->buf) != SFS_INDX_MAGIC) return 0;
            /* 当前 SlyzFS v2 的索引块不写 USA（只有 MFT 记录写），
             * 因此这里只在确实存在合法 USA 时还原，不能强制失败。 */
            (void)ro_usa_fix(it->buf, SFS_RO_REC_BYTES);

            it->entries = ro_u32(it->buf + 24);
            if (it->entries > 4096u) return 0;
            it->entry_index = 0;
            it->entry_off = 64;
            it->loaded = 1;
            if (it->entries == 0) continue;
        }

        if (it->entry_off + 16u > SFS_RO_REC_BYTES) return 0;
        uint32_t ref = ro_u32(it->buf + it->entry_off);
        uint16_t nlen = ro_u16(it->buf + it->entry_off + 6);
        uint16_t elen = ro_u16(it->buf + it->entry_off + 8);

        if (elen < 16u || it->entry_off + elen > SFS_RO_REC_BYTES) return 0;

        it->entry_index++;
        uint32_t this_off = it->entry_off;
        it->entry_off += elen;

        if (ref == 0) continue;
        if (!sfs_ro_entry(ro, ref, out)) continue;
        if (ro_u16(it->buf + this_off + 6) != out->name_len) {
            /* 索引条目与记录里的名字长度不一致时，以 MFT 记录为准。 */
        }
        return 1;
    }
    return 0;
}

void sfs_ro_iter_close(struct SfsRoIter *it) {
    if (!it) return;
    it->loaded = 0;
    it->blk_lba = 0;
    it->entries = 0;
    it->entry_index = 0;
}

uint32_t sfs_ro_read(struct SfsRo *ro, uint32_t rec, uint32_t offset,
                     void *buf, uint32_t len) {
    if (!ro || !buf || len == 0) return 0;
    if (!ro_load_rec(ro, rec)) return 0;

    uint32_t attr = ro_attr_find(ro, SFS_ATTR_DATA);
    if (attr == 0) return 0;

    uint64_t total = ro_u64(ro->rec + attr + 48);
    if ((uint64_t)offset >= total) return 0;

    uint64_t remain = total - (uint64_t)offset;
    if ((uint64_t)len > remain) len = (uint32_t)remain;

    uint32_t ext_count = ro_u32(ro->rec + attr + 32);
    if (ext_count > 8u) ext_count = 8u;

    uint32_t done = 0;
    uint64_t base = 0;

    for (uint32_t i = 0; i < ext_count && done < len; i++) {
        uint64_t elba = ro_u64(ro->rec + attr + 64u + i * 16u);
        uint32_t ecl = ro_u32(ro->rec + attr + 72u + i * 16u);
        uint64_t seg_bytes = (uint64_t)ecl * (uint64_t)ro->cluster_bytes;

        if (seg_bytes == 0) continue;

        uint64_t seg_start = base;
        uint64_t seg_end = base + seg_bytes;
        uint64_t want_start = (uint64_t)offset + done;
        uint64_t want_end = (uint64_t)offset + len;

        if (want_end <= seg_start) break;

        if (want_start < seg_end) {
            uint64_t from = (want_start > seg_start) ? want_start : seg_start;
            uint64_t to = (want_end < seg_end) ? want_end : seg_end;
            uint32_t take = (uint32_t)(to - from);
            if (take > len - done) take = len - done;

            uint64_t disk_off = elba * 512ull + (from - seg_start);
            if (disk_off > 0xFFFFFFFFull) return done;
            if (!img_src_read(ro->src, (uint32_t)disk_off,
                              (uint8_t *)buf + done, take)) {
                return done;
            }
            done += take;
        }

        base = seg_end;
    }

    return done;
}
