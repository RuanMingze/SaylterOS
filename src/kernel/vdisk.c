/* ============================================================
 * vdisk.c - Pro 版虚拟磁盘
 * ------------------------------------------------------------
 * 容器是 srv\vdisks\<name>.vdisk 稀疏文件：
 *   文件扇区 0        头（魔数/逻辑扇区数/位图位置）
 *   文件扇区 1..       已分配块位图（64 扇区 = 32KB 一块）
 *   文件扇区 data_lba+ 实际数据块，按需追加
 * SlydxFS 是 slyzfs2 模块的第二个实例（不同加载基址），
 * 通过 SlysFsApi 直接读写容器扇区，挂在 E:。
 * ============================================================ */

#include <stdint.h>
#include "vdisk.h"
#include "slys.h"
#include "../include/slysfs.h"
#include "mem.h"

extern int  printk(const char *fmt, ...);
extern void *slyzfs_open(const char *path, const char *mode);
extern int  slyzfs_read(void *fh, uint8_t *buf, int n);
extern int  slyzfs_write(void *fh, const uint8_t *buf, int n);
extern int  slyzfs_seek(void *fh, uint32_t offset);
extern void slyzfs_close(void *fh);
extern int  slyzfs_mkdir(const char *path);
extern int  slyzfs_stat(const char *path, struct SlysDirEntry *out);
extern int  slyzfs_remove(const char *path);
extern int  slyzfs_vdisk_attach(SlysFsCall call);
extern void slyzfs_vdisk_detach(void);

typedef void *(*VdStartFn)(const struct SlysFsApi *api);

#define VD_CHUNK_SECTORS 64u
#define VD_HEADER_SECTORS 1u
#define VD_MAX_NAME 31

struct VdHeader {
    char     magic[8];
    uint32_t version;
    uint32_t sectors;
    uint32_t chunk_sectors;
    uint32_t bmp_sectors;
    uint32_t data_lba;
    char     name[32];
};

static void       *g_fh;
static uint32_t    g_sectors;
static uint32_t    g_chunks;
static uint32_t    g_bmp_sectors;
static uint32_t    g_data_lba;
static uint8_t    *g_bmp;
static uint32_t    g_bmp_bytes;
static SlysFsCall  g_engine;
static int         g_mounted;
static char        g_name[32];

static int name_ok(const char *name) {
    int n = 0;
    if (!name || !name[0]) return 0;
    for (; name[n]; n++) {
        char c = name[n];
        if (n >= VD_MAX_NAME) return 0;
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
              (c >= '0' && c <= '9') || c == '_' || c == '-')) return 0;
    }
    return 1;
}

static void path_of(const char *name, char *out, int cap) {
    int i = 0;
    const char *p = "srv\\vdisks\\";
    while (*p && i < cap - 1) out[i++] = *p++;
    for (int k = 0; name[k] && i < cap - 1; k++) out[i++] = name[k];
    const char *e = ".vdisk";
    for (int k = 0; e[k] && i < cap - 1; k++) out[i++] = e[k];
    out[i] = '\0';
}

static int write_bitmap_sector(uint32_t chunk) {
    uint32_t byte_off = chunk >> 3;
    uint32_t sec = byte_off / 512u;
    uint8_t buf[512];
    for (int i = 0; i < 512; i++) {
        uint32_t idx = sec * 512u + (uint32_t)i;
        buf[i] = idx < g_bmp_bytes ? g_bmp[idx] : 0;
    }
    if (!slyzfs_seek(g_fh, (VD_HEADER_SECTORS + sec) * 512u)) return 0;
    return slyzfs_write(g_fh, buf, 512) == 512;
}

static int read_sector(uint32_t lba, void *buf) {
    uint8_t *p = (uint8_t *)buf;
    for (int i = 0; i < 512; i++) p[i] = 0;
    if (!g_fh || lba >= g_sectors) return 0;

    uint32_t chunk = lba / VD_CHUNK_SECTORS;
    uint32_t off = lba % VD_CHUNK_SECTORS;
    if (!(g_bmp[chunk >> 3] & (1u << (chunk & 7u)))) return 1;

    uint32_t fs = g_data_lba + chunk * VD_CHUNK_SECTORS + off;
    if (!slyzfs_seek(g_fh, fs * 512u)) return 0;
    return slyzfs_read(g_fh, p, 512) == 512;
}

static int write_sector(uint32_t lba, const void *buf) {
    if (!g_fh || lba >= g_sectors) return 0;
    uint32_t chunk = lba / VD_CHUNK_SECTORS;
    uint32_t off = lba % VD_CHUNK_SECTORS;

    uint32_t mask = 1u << (chunk & 7u);
    if (!(g_bmp[chunk >> 3] & mask)) {
        g_bmp[chunk >> 3] |= (uint8_t)mask;
        if (!write_bitmap_sector(chunk)) return 0;
    }

    uint32_t fs = g_data_lba + chunk * VD_CHUNK_SECTORS + off;
    if (!slyzfs_seek(g_fh, fs * 512u)) return 0;
    return slyzfs_write(g_fh, (const uint8_t *)buf, 512) == 512;
}

static int api_read(uint32_t lba, void *buf) { return read_sector(lba, buf); }
static int api_write(uint32_t lba, const void *buf) { return write_sector(lba, buf); }
static uint32_t api_total(void) { return g_sectors; }
static int api_flush(void) { return 1; }
static void api_log(const char *s) { if (s) printk("[SlydxFS] %s", s); }

static const struct SlysFsApi g_api = {
    SLYSFS_ABI, 0, api_read, api_write, api_total, api_log, api_flush
};

static int engine_load(void) {
    if (g_engine) return 1;
    void *entry = 0;
    char nm[24];
    if (!slys_load("system\\apps\\slydxfs.slys", &entry, nm, (int)sizeof(nm))) {
        printk("[vdisk] system\\apps\\slydxfs.slys missing\n");
        return 0;
    }
    VdStartFn start = (VdStartFn)entry;
    g_engine = (SlysFsCall)start(&g_api);
    return g_engine ? 1 : 0;
}

static void close_container(void) {
    if (g_bmp) { kfree(g_bmp); g_bmp = 0; }
    if (g_fh) { slyzfs_close(g_fh); g_fh = 0; }
    g_mounted = 0;
    g_sectors = g_chunks = g_bmp_sectors = g_data_lba = g_bmp_bytes = 0;
}

static int open_container(const char *name) {
    struct SlysDirEntry st;
    char path[160];
    path_of(name, path, (int)sizeof(path));
    if (!slyzfs_stat(path, &st) || st.type != 1 || st.size < 512) return 0;

    g_fh = slyzfs_open(path, "r");
    if (!g_fh) return 0;

    uint8_t hdr[512];
    if (slyzfs_read(g_fh, hdr, 512) != 512 ||
        hdr[0] != 'S' || hdr[1] != 'L' || hdr[2] != 'Y' || hdr[3] != 'X' ||
        hdr[4] != 'D' || hdr[5] != 'V' || hdr[6] != '0' || hdr[7] != '1') {
        close_container();
        return 0;
    }

    struct VdHeader *h = (struct VdHeader *)hdr;
    if (h->version != 1 || h->chunk_sectors != VD_CHUNK_SECTORS ||
        h->sectors == 0 || h->bmp_sectors == 0) {
        close_container();
        return 0;
    }

    g_sectors = h->sectors;
    g_chunks = (g_sectors + VD_CHUNK_SECTORS - 1u) / VD_CHUNK_SECTORS;
    g_bmp_sectors = h->bmp_sectors;
    g_data_lba = h->data_lba;
    g_bmp_bytes = g_bmp_sectors * 512u;
    g_bmp = (uint8_t *)kmalloc(g_bmp_bytes);
    if (!g_bmp) { close_container(); return 0; }

    if (!slyzfs_seek(g_fh, VD_HEADER_SECTORS * 512u)) { close_container(); return 0; }
    if (slyzfs_read(g_fh, g_bmp, (int)g_bmp_bytes) != (int)g_bmp_bytes) {
        close_container();
        return 0;
    }

    int i = 0;
    while (name[i] && i < 31) { g_name[i] = name[i]; i++; }
    g_name[i] = '\0';
    return 1;
}

int vdisk_create(const char *name, uint32_t mb) {
    if (!name_ok(name) || mb < 8 || mb > 2048) return 0;
    struct SlysDirEntry de;
    if (!slyzfs_stat("srv", &de)) slyzfs_mkdir("srv");
    if (!slyzfs_stat("srv\\vdisks", &de)) slyzfs_mkdir("srv\\vdisks");

    uint32_t sectors = mb * 2048u;
    uint32_t chunks = (sectors + VD_CHUNK_SECTORS - 1u) / VD_CHUNK_SECTORS;
    uint32_t bmp_bytes = (chunks + 7u) / 8u;
    uint32_t bmp_sectors = (bmp_bytes + 511u) / 512u;

    char path[160];
    path_of(name, path, (int)sizeof(path));
    void *fh = slyzfs_open(path, "w");
    if (!fh) return 0;

    uint8_t hdr[512];
    for (int i = 0; i < 512; i++) hdr[i] = 0;
    hdr[0] = 'S'; hdr[1] = 'L'; hdr[2] = 'Y'; hdr[3] = 'X';
    hdr[4] = 'D'; hdr[5] = 'V'; hdr[6] = '0'; hdr[7] = '1';
    struct VdHeader *h = (struct VdHeader *)hdr;
    h->version = 1;
    h->sectors = sectors;
    h->chunk_sectors = VD_CHUNK_SECTORS;
    h->bmp_sectors = bmp_sectors;
    h->data_lba = VD_HEADER_SECTORS + bmp_sectors;
    for (int i = 0; name[i] && i < 31; i++) h->name[i] = name[i];

    int ok = slyzfs_write(fh, hdr, 512) == 512;
    uint8_t zero[512];
    for (int i = 0; i < 512; i++) zero[i] = 0;
    for (uint32_t i = 0; ok && i < bmp_sectors; i++) {
        ok = slyzfs_write(fh, zero, 512) == 512;
    }
    slyzfs_close(fh);
    if (!ok) slyzfs_remove(path);
    return ok;
}

int vdisk_format(const char *name) {
    vdisk_umount();
    if (!open_container(name)) return 0;
    if (!engine_load()) { close_container(); return 0; }

    if (g_engine(SFS_OP_FORMAT_VOLUME, 0, 0, g_sectors,
                 (int64_t)(uintptr_t)"VDISK") == 0) {
        close_container();
        return 0;
    }
    if (g_engine(SFS_OP_MOUNT_VOLUME, 0, 0, g_sectors, 0) == 0) {
        close_container();
        return 0;
    }
    if (!slyzfs_vdisk_attach(g_engine)) { close_container(); return 0; }
    g_mounted = 1;
    return 1;
}

int vdisk_mount(const char *name) {
    vdisk_umount();
    if (!open_container(name)) return 0;
    if (!engine_load()) { close_container(); return 0; }
    if (g_engine(SFS_OP_MOUNT_VOLUME, 0, 0, g_sectors, 0) == 0) {
        close_container();
        return 0;
    }
    if (!slyzfs_vdisk_attach(g_engine)) { close_container(); return 0; }
    g_mounted = 1;
    return 1;
}

void vdisk_umount(void) {
    if (g_engine && g_mounted) {
        g_engine(SFS_OP_FLUSH, 0, 0, 0, 0);
        g_engine(SFS_OP_UNMOUNT_VOLUME, 0, 0, 0, 0);
    }
    slyzfs_vdisk_detach();
    close_container();
}

int vdisk_mounted(void) { return g_mounted; }
uint32_t vdisk_sectors(void) { return g_sectors; }
const char *vdisk_name(void) { return g_name; }

uint32_t vdisk_used_sectors(void) {
    uint32_t used = 0;
    if (!g_bmp) return 0;
    for (uint32_t c = 0; c < g_chunks; c++) {
        if (g_bmp[c >> 3] & (1u << (c & 7u))) used++;
    }
    return used * VD_CHUNK_SECTORS;
}
