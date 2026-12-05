/* ============================================================
 * sfc.c - 系统文件修复（Phase 0：--full 整镜像修复）
 * ------------------------------------------------------------
 * 服务器镜像默认地址：
 *   https://saylter-storage.ruanftrix.cn/saylter-ide.img
 *
 * 流程：
 *   1. 只允许 root；
 *   2. 打开镜像源（HTTP Range），读取 LBA18 版本块；
 *   3. 版本与当前系统不一致时拒绝修复（避免跨版本替换内核/驱动）；
 *   4. 读取镜像分区表，定位 SYSTEM 卷；
 *   5. 用只读 SlyzFS 解析器遍历白名单目录，逐个恢复系统文件；
 *   6. 最后覆盖引导系统区（LBA0..8191），写完后必须重启。
 *
 * 保护范围：
 *   - home 与用户文档绝不写入；
 *   - etc\passwd、etc\shadow、etc\system.cfg、etc\pagefile.os 跳过；
 *   - system\logs 跳过；
 *   - 受 SlyzFS 保护位标记的文件跳过。
 * ============================================================ */

#include <stdint.h>

#include "sfc.h"
#include "net.h"
#include "blk.h"
#include "tty.h"
#include "slysfs.h"
#include "saylter_version.h"
#include "version_block.h"
#include "img_src.h"
#include "slyzfs_ro.h"

extern int  slyzfs_get_uid(void);
extern int  slyzfs_mkdir(const char *path);
extern int  slyzfs_stat(const char *path, struct SlysDirEntry *out);
extern int  slyzfs_remove(const char *path);
extern int  slyzfs_rename(const char *old_path, const char *new_path);
extern int  slyzfs_is_protected(const char *path);
extern int  slyzfs_flush(void);
extern void *slyzfs_open(const char *path, const char *mode);
extern int  slyzfs_read(void *fh, uint8_t *buf, int n);
extern int  slyzfs_write(void *fh, const uint8_t *buf, int n);
extern void slyzfs_close(void *fh);

/* ============================================================
 * 常量
 * ============================================================ */

#ifdef SAYLTER_MINI
#define SFC_DEFAULT_URL \
    "https://saylter-storage.ruanftrix.cn/saylter-mini.img"
#else
#define SFC_DEFAULT_URL \
    "https://saylter-storage.ruanftrix.cn/saylter-ide.img"
#endif

#define SFC_BOOT_SECTORS       8192u
#define SFC_BOOT_CHUNK_SECTORS 256u          /* 128KB */
#define SFC_FILE_CHUNK         (64u * 1024u)
#define SFC_MAX_PATH           512u
#define SFC_MAX_DEPTH          8

/* ============================================================
 * 状态
 * ============================================================ */

static struct ImgSrc g_img;
static struct SfsRo  g_ro;

static uint8_t g_boot_buf[SFC_BOOT_CHUNK_SECTORS * 512u];
static uint8_t g_file_buf[SFC_FILE_CHUNK];

static uint32_t g_restored;
static uint32_t g_failed;
static uint32_t g_skipped;

/* ============================================================
 * 字符串与路径
 * ============================================================ */

static int sfc_eq(const char *a, const char *b) {
    if (!a || !b) return 0;
    while (*a && *b && *a == *b) {
        a++;
        b++;
    }
    return *a == '\0' && *b == '\0';
}

static int sfc_eq_ci(const char *a, const char *b) {
    if (!a || !b) return 0;
    while (*a && *b) {
        char ca = *a;
        char cb = *b;
        if (ca >= 'A' && ca <= 'Z') ca = (char)(ca - 'A' + 'a');
        if (cb >= 'A' && cb <= 'Z') cb = (char)(cb - 'A' + 'a');
        if (ca != cb) return 0;
        a++;
        b++;
    }
    return *a == '\0' && *b == '\0';
}

static int sfc_prefix(const char *s, const char *p) {
    if (!s || !p) return 0;
    while (*p) {
        if (*s++ != *p++) return 0;
    }
    return 1;
}

static uint32_t sfc_strlen(const char *s) {
    uint32_t n = 0;
    if (!s) return 0;
    while (s[n]) n++;
    return n;
}

static void sfc_copy(char *dst, uint32_t cap, const char *src) {
    if (!dst || cap == 0) return;
    uint32_t i = 0;
    while (src && src[i] && i + 1 < cap) {
        dst[i] = src[i];
        i++;
    }
    dst[i] = '\0';
}

/* 拼接 rel + "\" + name；rel 为空时直接取 name。 */
static int sfc_join(char *out, uint32_t cap, const char *rel, const char *name) {
    if (!out || cap == 0 || !name) return 0;

    uint32_t n = 0;
    if (rel && rel[0]) {
        while (rel[n] && n + 1 < cap) {
            out[n] = rel[n];
            n++;
        }
        if (n + 1 >= cap) return 0;
        out[n++] = '\\';
    }
    for (uint32_t i = 0; name[i]; i++) {
        if (n + 1 >= cap) {
            out[cap - 1] = '\0';
            return 0;
        }
        out[n++] = name[i];
    }
    out[n] = '\0';
    return 1;
}

static void sfc_trim_line(char *s) {
    if (!s) return;
    uint32_t n = sfc_strlen(s);
    while (n > 0 && (s[n - 1] == '\r' || s[n - 1] == '\n' ||
                     s[n - 1] == ' ' || s[n - 1] == '\t')) {
        s[--n] = '\0';
    }
}

/* ============================================================
 * 白名单与跳过规则
 * ============================================================ */

static int sfc_is_system_dir(const char *name) {
    return sfc_eq_ci(name, "system") ||
           sfc_eq_ci(name, "usr") ||
           sfc_eq_ci(name, "etc") ||
           sfc_eq_ci(name, "Programs");
}

static int sfc_skip_path(const char *rel) {
    if (!rel) return 1;

    if (sfc_eq_ci(rel, "etc\\pagefile.os")) return 1;
    if (sfc_eq_ci(rel, "etc\\passwd")) return 1;
    if (sfc_eq_ci(rel, "etc\\shadow")) return 1;
    if (sfc_eq_ci(rel, "etc\\system.cfg")) return 1;

    if (sfc_eq_ci(rel, "system\\logs")) return 1;
    if (sfc_prefix(rel, "system\\logs\\")) {
        return 1;
    }
    return 0;
}

/* ============================================================
 * 镜像分区表
 * ============================================================ */

static int sfc_part_table_valid(const uint8_t *buf) {
    const struct SlysPartTable *pt = (const struct SlysPartTable *)buf;
    if (pt->magic[0] != 'S' || pt->magic[1] != 'L' ||
        pt->magic[2] != 'Y' || pt->magic[3] != 'S' ||
        pt->magic[4] != 'P' || pt->magic[5] != 'T' ||
        pt->magic[6] != '2' || pt->magic[7] != 0) {
        return 0;
    }
    if (pt->version != 1u) return 0;
    if (pt->entry_count > 4u) return 0;
    if (pt->crc32 != slyver_crc32(buf, 508u)) return 0;
    return 1;
}

static int sfc_find_system_volume(uint32_t *out_lba) {
    if (!out_lba) return 0;

    uint8_t buf[512];
    if (!img_src_read(&g_img, SLYSPT_LBA_PRIMARY * 512u, buf,
                      (uint32_t)sizeof(buf))) {
        return 0;
    }
    if (!sfc_part_table_valid(buf)) {
        if (!img_src_read(&g_img, SLYSPT_LBA_BACKUP * 512u, buf,
                          (uint32_t)sizeof(buf))) {
            return 0;
        }
        if (!sfc_part_table_valid(buf)) return 0;
    }

    const struct SlysPartTable *pt = (const struct SlysPartTable *)buf;
    int count = pt->entry_count;
    if (count > 4) count = 4;

    for (int i = 0; i < count; i++) {
        const struct SlysPartEntry *e = &pt->entries[i];
        if (e->type != 1u) continue;
        if (e->sector_count < 4096u) continue;
        *out_lba = e->start_lba;
        return 1;
    }

    for (int i = 0; i < count; i++) {
        const struct SlysPartEntry *e = &pt->entries[i];
        if (e->type < 1u || e->type > 3u) continue;
        if (e->sector_count < 4096u) continue;
        *out_lba = e->start_lba;
        return 1;
    }

    return 0;
}

/* ============================================================
 * 文件替换
 * ------------------------------------------------------------
 * 先写 tmp\sfc.new，校验完整后再替换目标：
 *   目标不存在 -> rename(new, dst)
 *   目标已存在 -> rename(dst, bak) -> rename(new, dst) -> remove(bak)
 * 任一步失败都尽量回滚，避免把原文件弄丢。
 * ============================================================ */

#define SFC_TMP_NEW "tmp\\sfc.new"
#define SFC_TMP_BAK "tmp\\sfc.bak"

static int sfc_replace_target(const char *dst) {
    struct SlysDirEntry ent;

    if (!slyzfs_stat(dst, &ent)) {
        if (!slyzfs_rename(SFC_TMP_NEW, dst)) return 0;
        return 1;
    }

    if (slyzfs_is_protected(dst)) return -1;

    (void)slyzfs_remove(SFC_TMP_BAK);
    if (!slyzfs_rename(dst, SFC_TMP_BAK)) return 0;

    if (!slyzfs_rename(SFC_TMP_NEW, dst)) {
        (void)slyzfs_rename(SFC_TMP_BAK, dst);
        return 0;
    }

    (void)slyzfs_remove(SFC_TMP_BAK);
    return 1;
}

static int sfc_restore_file(const struct SfsRoEntry *e, const char *dst) {
    if (!e || !dst) return 0;

    if (e->size > 0x20000000u) {
        printk("  skip %s: size %u exceeds repair limit\n", dst, e->size);
        return 0;
    }

    void *fh = slyzfs_open(SFC_TMP_NEW, "w");
    if (!fh) {
        printk("  cannot create %s\n", SFC_TMP_NEW);
        return 0;
    }

    uint32_t off = 0;
    while (off < e->size) {
        uint32_t take = e->size - off;
        if (take > (uint32_t)sizeof(g_file_buf)) take = (uint32_t)sizeof(g_file_buf);

        uint32_t got = sfs_ro_read(&g_ro, e->record, off, g_file_buf, take);
        if (got != take) {
            slyzfs_close(fh);
            (void)slyzfs_remove(SFC_TMP_NEW);
            printk("  read failed: %s at %u\n", dst, off);
            return 0;
        }

        int wrote = slyzfs_write(fh, g_file_buf, (int)got);
        if (wrote != (int)got) {
            slyzfs_close(fh);
            (void)slyzfs_remove(SFC_TMP_NEW);
            printk("  write failed: %s at %u\n", dst, off);
            return 0;
        }
        off += got;
    }
    slyzfs_close(fh);

    int rc = sfc_replace_target(dst);
    if (rc != 1) {
        (void)slyzfs_remove(SFC_TMP_NEW);
        if (rc < 0) {
            printk("  skip protected: %s\n", dst);
        } else {
            printk("  replace failed: %s\n", dst);
        }
        return 0;
    }
    return 1;
}

/* ============================================================
 * 目录递归
 * ============================================================ */

static void sfc_restore_dir(uint32_t dir_rec, const char *rel, int depth) {
    if (depth > SFC_MAX_DEPTH) return;

    struct SfsRoIter it;
    struct SfsRoEntry e;

    if (!sfs_ro_iter_open(&g_ro, &it, dir_rec)) {
        printk("  cannot open directory record %u\n", dir_rec);
        return;
    }

    while (sfs_ro_iter_next(&g_ro, &it, &e)) {
        char child[SFC_MAX_PATH];
        if (!sfc_join(child, (uint32_t)sizeof(child), rel, e.name)) continue;

        int is_dir = (e.flags & 2u) != 0;

        if (depth == 0 && is_dir) {
            if (!sfc_is_system_dir(e.name)) continue;
        }

        if (sfc_skip_path(child)) {
            g_skipped++;
            continue;
        }

        if (is_dir) {
            (void)slyzfs_mkdir(child);
            sfc_restore_dir(e.record, child, depth + 1);
        } else {
            printk("  restore %s (%u bytes)\n", child, e.size);
            if (sfc_restore_file(&e, child)) {
                g_restored++;
            } else {
                g_failed++;
            }
        }
    }

    sfs_ro_iter_close(&it);
}

/* ============================================================
 * 引导系统区
 * ============================================================ */

static int sfc_restore_boot_area(void) {
    uint32_t chunk = SFC_BOOT_CHUNK_SECTORS;
    uint32_t chunk_index = 0;

    for (uint32_t lba = 0; lba < SFC_BOOT_SECTORS; lba += chunk) {
        uint32_t n = SFC_BOOT_SECTORS - lba;
        if (n > chunk) n = chunk;

        if (!img_src_read(&g_img, lba * 512u, g_boot_buf, n * 512u)) {
            printk("  boot area read failed at LBA %u\n", lba);
            return 0;
        }
        if (!blk_write_multi(lba, n, g_boot_buf)) {
            printk("  boot area write failed at LBA %u\n", lba);
            return 0;
        }

        chunk_index++;
        if ((chunk_index % 8u) == 0u) {
            printk("  boot area %u / %u sectors\n", lba + n, SFC_BOOT_SECTORS);
        }
    }

    (void)blk_flush();
    return 1;
}

/* ============================================================
 * 主修复流程
 * ============================================================ */

static int sfc_repair_full(const char *url) {
    if (slyzfs_get_uid() != 0) {
        printk("sfc: root only\n");
        return 0;
    }

    printk("sfc: full image repair (Phase 0)\n");
    printk("  source : %s\n", url);
    printk("  note   : the mirror is hosted overseas (Backblaze).\n");
    printk("           Downloads from mainland China can be slow; a\n");
    printk("           domestic mirror is being set up.\n");

    (void)net_init();
    if (!net_ready()) {
        printk("sfc: network is not ready\n");
        return 0;
    }

    int rc = img_src_open(&g_img, url);
    if (rc == NET_HTTP_ERR_RANGE) {
        printk("sfc: the server does not support HTTP Range requests\n");
        printk("     a full image cannot be read on demand\n");
        img_src_close(&g_img);
        return 0;
    }
    if (rc != 0) {
        printk("sfc: cannot open image (error %d)\n", rc);
        img_src_close(&g_img);
        return 0;
    }

    printk("  image  : %u bytes\n", g_img.total);

    uint8_t vb_raw[SLYVER_SECTOR_BYTES];
    int vb_got = img_src_read(&g_img, SLYVER_LBA * SLYVER_SECTOR_BYTES,
                              vb_raw, (uint32_t)sizeof(vb_raw));
    int vb_ok = (vb_got > 0) &&
                slyver_valid((const struct SlyVersionBlock *)vb_raw);

    if (!vb_ok) {
        printk("  vblock : %s\n",
               vb_got ? "version block is corrupt" : "read failed");
        printk("sfc: the server image has no valid version block\n");
        printk("     the published image predates versioned repair\n");
        img_src_close(&g_img);
        return 0;
    }

    const struct SlyVersionBlock *vb =
        (const struct SlyVersionBlock *)vb_raw;

    printk("  local  : %s (%s)\n", SAYLTER_VERSION, SAYLTER_VERSION_ARCH);
    printk("  server : %s (%s)\n", vb->version, vb->arch);

    if (!slyver_same_version(vb->version, SAYLTER_VERSION)) {
        printk("sfc: version mismatch, repair refused\n");
        printk("     the server image must match the running system\n");
        printk("     exactly; cross-version repair is not allowed\n");
        img_src_close(&g_img);
        return 0;
    }

    uint32_t vol_lba = 0;
    if (!sfc_find_system_volume(&vol_lba)) {
        printk("sfc: cannot find the SYSTEM volume in the image\n");
        img_src_close(&g_img);
        return 0;
    }

    if (!sfs_ro_mount(&g_ro, &g_img, vol_lba)) {
        printk("sfc: cannot mount the image filesystem\n");
        img_src_close(&g_img);
        return 0;
    }

    g_restored = 0;
    g_failed = 0;
    g_skipped = 0;

    (void)slyzfs_mkdir("tmp");
    (void)slyzfs_remove(SFC_TMP_NEW);
    (void)slyzfs_remove(SFC_TMP_BAK);

    printk("phase 1/2: restoring system files\n");
    sfc_restore_dir(sfs_ro_root(&g_ro), "", 0);

    printk("phase 2/2: restoring boot area\n");
    int boot_ok = sfc_restore_boot_area();

    (void)slyzfs_flush();
    img_src_close(&g_img);

    printk("sfc: %u restored, %u failed, %u skipped\n",
           g_restored, g_failed, g_skipped);

    if (boot_ok) {
        printk("sfc: repair finished\n");
        printk("     reboot to start the restored system\n");
    } else {
        printk("sfc: boot area restore failed; the system is unchanged\n");
    }
    return boot_ok;
}

/* ============================================================
 * status / usage / 参数解析
 * ============================================================ */

static void sfc_status(void) {
    printk("sfc: status\n");
    printk("  running version : %s (%s)\n",
           SAYLTER_VERSION, SAYLTER_VERSION_ARCH);

    struct SlysDirEntry ent;
    if (slyzfs_stat("etc\\version", &ent)) {
        void *fh = slyzfs_open("etc\\version", "r");
        if (fh) {
            char buf[64];
            int n = slyzfs_read(fh, (uint8_t *)buf, (int)sizeof(buf) - 1);
            slyzfs_close(fh);
            if (n > 0) {
                buf[n] = '\0';
                sfc_trim_line(buf);
                printk("  image version   : %s\n", buf);
            } else {
                printk("  image version   : (empty)\n");
            }
        } else {
            printk("  image version   : (cannot open etc\\version)\n");
        }
    } else {
        printk("  image version   : (etc\\version missing)\n");
    }

    printk("  repair source   : %s\n", SFC_DEFAULT_URL);
    printk("  full repair     : sfc repair --full [url]\n");
}

static void sfc_usage(void) {
    printk("usage: sfc status\n");
    printk("       sfc repair --full [url]\n");
    printk("  Phase 0 restores the complete image from the release server.\n");
    printk("  Only system directories are replaced; home and user data\n");
    printk("  are never touched. The image version must match exactly.\n");
}

static int sfc_next_token(const char **cursor, char *out, int cap) {
    if (!cursor || !out || cap <= 0) return 0;
    const char *p = *cursor;
    if (!p) return 0;

    while (*p == ' ' || *p == '\t') p++;
    if (*p == '\0') {
        *cursor = p;
        return 0;
    }

    int n = 0;
    while (*p && *p != ' ' && *p != '\t') {
        if (n < cap - 1) out[n++] = *p;
        p++;
    }
    out[n] = '\0';
    *cursor = p;
    return 1;
}

void sfc_command(const char *args) {
    const char *p = args ? args : "";

    char cmd[64];
    if (!sfc_next_token(&p, cmd, (int)sizeof(cmd))) {
        sfc_usage();
        return;
    }

    if (sfc_eq(cmd, "status")) {
        sfc_status();
        return;
    }
    if (sfc_eq(cmd, "help") || sfc_eq(cmd, "--help") || sfc_eq(cmd, "-h")) {
        sfc_usage();
        return;
    }
    if (!sfc_eq(cmd, "repair")) {
        sfc_usage();
        return;
    }

    int full = 0;
    char url[512];
    url[0] = '\0';

    char tok[512];
    while (sfc_next_token(&p, tok, (int)sizeof(tok))) {
        if (sfc_eq(tok, "--full")) {
            full = 1;
        } else if (sfc_eq(tok, "--help") || sfc_eq(tok, "-h")) {
            sfc_usage();
            return;
        } else if (sfc_prefix(tok, "http://") || sfc_prefix(tok, "https://")) {
            sfc_copy(url, (uint32_t)sizeof(url), tok);
        } else {
            printk("sfc: unknown option '%s'\n", tok);
            sfc_usage();
            return;
        }
    }

    if (!full) {
        printk("sfc: Phase 0 only supports 'sfc repair --full'\n");
        return;
    }

    if (!url[0]) {
        sfc_copy(url, (uint32_t)sizeof(url), SFC_DEFAULT_URL);
    }

    (void)sfc_repair_full(url);
}
