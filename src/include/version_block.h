/* ============================================================
 * version_block.h - 磁盘镜像版本固化块
 * ------------------------------------------------------------
 * 镜像布局（Legacy IDE 镜像）：
 *   LBA0        MBR / boot
 *   LBA1..4     stage2（2048 字节，4 个扇区）
 *   LBA5..11    pm
 *   LBA12..17   空闲
 *   LBA18       版本固化块（本文件定义，512 字节）
 *   LBA19..     内核
 *
 * 版本块让客户端只读取镜像的一个扇区就能判断版本，不需要下载
 * 完整的 128MB 镜像。build.ps1 在生成镜像后写入，sfc repair --full
 * 通过 HTTP Range 读取并校验。
 * ============================================================ */

#ifndef VERSION_BLOCK_H
#define VERSION_BLOCK_H

#include <stdint.h>

#define SLYVER_MAGIC          "SLYVER01"
#define SLYVER_BLOCK_VERSION  1u
#define SLYVER_LBA            18u
#define SLYVER_SECTOR_BYTES   512u
#define SLYVER_TEXT_MAX       24u
#define SLYVER_ARCH_MAX       12u
#define SLYVER_BUILD_MAX      24u
#define SLYVER_RESERVED_BYTES 424u
#define SLYVER_CRC_BYTES      508u

#pragma pack(push, 1)
struct SlyVersionBlock {
    char     magic[8];                       /* "SLYVER01" */
    char     version[SLYVER_TEXT_MAX];       /* 0.3-RC */
    char     arch[SLYVER_ARCH_MAX];          /* x86_64 */
    char     build[SLYVER_BUILD_MAX];        /* 构建日期 YYYYMMDD */
    uint32_t block_version;                  /* 结构版本，当前 1 */
    uint32_t image_sectors;                  /* 镜像总扇区数 */
    uint32_t kernel_sectors;                 /* 内核扇区数 */
    uint32_t flags;                          /* 保留，当前 0 */
    uint8_t  reserved[SLYVER_RESERVED_BYTES];
    uint32_t crc32;                          /* 前 508 字节的 CRC32 */
};
#pragma pack(pop)

/* 标准 CRC32（IEEE 802.3，多项式 0xEDB88320）。
 * 与 SlyzFS 分区表使用的多项式一致，构建期 PowerShell 实现必须
 * 产出相同的值。 */
static inline uint32_t slyver_crc32(const void *data, uint32_t len) {
    const uint8_t *p = (const uint8_t *)data;
    uint32_t c = 0xFFFFFFFFu;
    for (uint32_t i = 0; i < len; i++) {
        c ^= p[i];
        for (int k = 0; k < 8; k++) {
            if (c & 1u) c = (c >> 1) ^ 0xEDB88320u;
            else c >>= 1;
        }
    }
    return c ^ 0xFFFFFFFFu;
}

/* 校验一个 512 字节版本块。成功返回 1。 */
static inline int slyver_valid(const struct SlyVersionBlock *b) {
    if (!b) return 0;
    const char *m = SLYVER_MAGIC;
    for (int i = 0; i < 8; i++) {
        if (b->magic[i] != m[i]) return 0;
    }
    if (b->block_version != SLYVER_BLOCK_VERSION) return 0;
    if (b->crc32 != slyver_crc32(b, SLYVER_CRC_BYTES)) return 0;
    return 1;
}

/* 版本字符串严格比较（区分大小写，不做前缀匹配）。 */
static inline int slyver_same_version(const char *a, const char *b) {
    if (!a || !b) return 0;
    int i = 0;
    while (a[i] && b[i]) {
        if (a[i] != b[i]) return 0;
        i++;
    }
    return a[i] == '\0' && b[i] == '\0';
}

#endif /* VERSION_BLOCK_H */
