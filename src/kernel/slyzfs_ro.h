/* ============================================================
 * slyzfs_ro.h - SlyzFS v2 只读解析器
 * ------------------------------------------------------------
 * sfc repair --full 需要从服务器镜像里的 SlyzFS 卷读取系统文件，
 * 但内核只能挂载当前启动盘（.slys 模块绑定唯一的 SlysFsApi 后端）。
 * 因此这里实现一个最小的只读解析器：
 *
 *   - 解析卷头、MFT 记录、目录索引块链；
 *   - 支持 USA（Update Sequence Array）防撕裂校验；
 *   - 按 extent 表读取文件内容，不写任何磁盘。
 *
 * 所有块都通过 ImgSrc（HTTP Range + 缓存）读取，因此不需要把
 * 128MB 镜像落到本地磁盘。
 * ============================================================ */

#ifndef SLYZFS_RO_H
#define SLYZFS_RO_H

#include <stdint.h>

#include "img_src.h"

#define SFS_RO_NAME_MAX 256u
#define SFS_RO_REC_BYTES 4096u

struct SfsRoEntry {
    uint32_t record;
    uint16_t flags;          /* MFT 记录 flags：bit0 in-use，bit1 目录 */
    uint16_t name_len;
    char     name[SFS_RO_NAME_MAX];
    uint32_t size;
};

struct SfsRo {
    struct ImgSrc *src;

    uint32_t vol_lba;
    uint32_t cluster_bytes;
    uint32_t total_clusters;
    uint32_t mft_lba;
    uint32_t mft_records;
    uint32_t root_record;

    uint8_t  rec[SFS_RO_REC_BYTES];
    uint32_t rec_index;
    int      rec_loaded;
};

struct SfsRoIter {
    uint32_t blk_lba;
    uint32_t blk_index;
    uint32_t blk_count;

    uint32_t entry_index;
    uint32_t entry_off;
    uint32_t entries;

    uint8_t  buf[SFS_RO_REC_BYTES];
    int      loaded;
};

/* 挂载卷。vol_lba 是卷起始 LBA（512 字节扇区）。成功返回 1。 */
int sfs_ro_mount(struct SfsRo *ro, struct ImgSrc *src, uint32_t vol_lba);

/* 根目录记录号（由卷头给出，通常为 5）。 */
uint32_t sfs_ro_root(const struct SfsRo *ro);

/* 读取单条 MFT 记录的文件信息。成功返回 1。 */
int sfs_ro_entry(struct SfsRo *ro, uint32_t rec, struct SfsRoEntry *out);

/* 目录迭代。open 成功返回 1；next 返回 1 表示有下一条，0 表示结束。 */
int  sfs_ro_iter_open(struct SfsRo *ro, struct SfsRoIter *it, uint32_t dir_rec);
int  sfs_ro_iter_next(struct SfsRo *ro, struct SfsRoIter *it,
                      struct SfsRoEntry *out);
void sfs_ro_iter_close(struct SfsRoIter *it);

/* 按偏移读取文件内容。返回实际读取的字节数（<= len）。 */
uint32_t sfs_ro_read(struct SfsRo *ro, uint32_t rec, uint32_t offset,
                     void *buf, uint32_t len);

#endif /* SLYZFS_RO_H */
