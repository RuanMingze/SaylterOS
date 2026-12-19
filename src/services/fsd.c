/* ============================================================
 * fsd.c - ring3 文件系统服务（Track 01）
 * ------------------------------------------------------------
 * 这是第一个真正跑在 ring 3 的系统服务。它不链接任何内核符号，
 * 只通过系统调用访问外界：
 *
 *   SYS_BLK_READ / SYS_BLK_WRITE / SYS_BLK_FLUSH  原始扇区（CAP_BLK）
 *   SYS_PORT_RECV / SYS_PORT_SEND                 请求与回复邮箱
 *   SYS_YIELD                                     主动让出 CPU
 *   SYS_SBRK                                      为文件系统模块分配内存
 *
 * 文件系统本体不是在这里重写的：磁盘上的卷是 SlyzFS v3 格式
 * （SLYZVOL2 卷头 + MFT + 4KB 有序索引块 + 位图 + 环形日志），
 * 原实现是 build\slyzfs2.slys 这个裸机模块。fsd 的工作是：
 *
 *   1. 从磁盘 LBA 6144 读入模块镜像（与内核对模块的用法完全一致）；
 *   2. 用 SYS_SBRK 在用户地址空间为模块的镜像与 BSS 分配内存；
 *   3. 提供 SlysFsApi 的六个回调（读/写扇区、容量、日志、刷盘）；
 *   4. 调用模块入口，把 SvcMsg 协议翻译成 SFS_OP_* 调用。
 *
 * 模块是位置无关代码（镜像内没有任何绝对地址重定位），因此可以
 * 从内核的 0x04000000 搬到用户窗口里运行，磁盘格式与内核模块
 * 逐字节一致，不存在两套解析器漂移的风险。
 * ============================================================ */

#include <stdint.h>
#include <stddef.h>

#include "saylter_syscall.h"
#include "svc_proto.h"

/* ============================================================
 * 常量
 * ============================================================ */

#define FSD_MODULE_LBA       6144u      /* 内核 slyzfs2_bridge 用同一个 LBA */
#define FSD_SECTOR_BYTES     512u
#define FSD_MAX_SECTORS      64u        /* = SAYLTER_BLK_MAX_SECTORS */
#define FSD_RC_SECTORS       64u        /* 读缓存扇区数（32KB） */
#define FSD_MODULE_MAX_IMG   (256u * 1024u)
#define FSD_MODULE_MAX_BSS   (96u * 1024u * 1024u)
#define FSD_START_ALIGN      4096u
#define FSD_LIST_MAX         64u        /* 单次目录快照上限（64 条 × 280B） */
#define FSD_USER_WINDOW_END  0x0000400040000000ull  /* 用户窗口 1GB 结尾 */

#define FSD_SLYS_VERSION     1u
#define FSD_SLYS_HEADER      64u

/* 模块操作码（与 src/include/slysfs.h 的 enum 完全一致） */
enum {
    FSD_SFS_FORMAT_DISK = 1,
    FSD_SFS_MOUNT_ALL = 2,
    FSD_SFS_FORMAT_VOLUME = 3,
    FSD_SFS_MOUNT_VOLUME = 4,
    FSD_SFS_UNMOUNT_VOLUME = 5,
    FSD_SFS_FLUSH = 6,
    FSD_SFS_LIST = 7,
    FSD_SFS_STAT = 8,
    FSD_SFS_MKDIR = 9,
    FSD_SFS_RMDIR = 10,
    FSD_SFS_REMOVE = 11,
    FSD_SFS_CREATE = 12,
    FSD_SFS_USAGE = 13,
    FSD_SFS_OPEN = 14,
    FSD_SFS_READ = 15,
    FSD_SFS_WRITE = 16,
    FSD_SFS_SEEK = 17,
    FSD_SFS_CLOSE = 18,
    FSD_SFS_CHMOD = 19,
    FSD_SFS_CHOWN = 20,
    FSD_SFS_PROTECT = 21,
    FSD_SFS_IS_PROTECTED = 22,
    FSD_SFS_COUNT_VOLUMES = 23,
    FSD_SFS_VOLUME_INFO = 24,
    FSD_SFS_FAULT_READ = 25,
    FSD_SFS_FAULT_WRITE = 26,
    FSD_SFS_RENAME = 27
};

/* 目录条目：模块 ABI 固定 280 字节（src/include/slysfs.h）。 */
struct FsdDirEntry {
    uint8_t  type;
    uint8_t  flags;
    uint16_t name_len;
    char     name[256];
    uint32_t size;
    uint32_t start_lba;
    uint32_t created_ts;
    uint32_t modified_ts;
    uint16_t mode;
    uint8_t  uid;
    uint8_t  gid;
} __attribute__((packed));

_Static_assert(sizeof(struct FsdDirEntry) == 280, "SlysDirEntry 必须是 280 字节");

/* 模块启动 ABI：入口接收这张函数表，返回 SFS 调用入口。 */
struct FsdApi {
    uint32_t version;
    uint32_t reserved;
    int (*disk_read)(uint32_t lba, void *buf);
    int (*disk_write)(uint32_t lba, const void *buf);
    uint32_t (*total_sectors)(void);
    void (*log)(const char *text);
    int (*flush)(void);
};

typedef void *(*FsdStartFn)(struct FsdApi *api);
typedef int64_t (*FsdCall)(int64_t op, int64_t a, int64_t b, int64_t c, int64_t d);

/* ============================================================
 * 系统调用封装
 * ============================================================ */

static inline uint64_t fsd_sys(uint64_t nr, uint64_t a, uint64_t b, uint64_t c) {
    register uint64_t rax __asm__("rax") = nr;
    register uint64_t rdi __asm__("rdi") = a;
    register uint64_t rsi __asm__("rsi") = b;
    register uint64_t rdx __asm__("rdx") = c;

    __asm__ volatile ("int $0x80"
                      : "+r"(rax)
                      : "r"(rdi), "r"(rsi), "r"(rdx)
                      : "rcx", "r11", "memory");
    return rax;
}

static void fsd_exit(int code) {
    fsd_sys(SYS_EXIT, (uint64_t)(int64_t)code, 0, 0);
    for (;;) {
        __asm__ volatile ("pause");
    }
}

/* ============================================================
 * 内存 / 字符串工具
 * ============================================================ */

static void fsd_memcpy(void *dst, const void *src, uint32_t n) {
    uint8_t *d = (uint8_t *)dst;
    const uint8_t *s = (const uint8_t *)src;
    for (uint32_t i = 0; i < n; i++) d[i] = s[i];
}

static void fsd_memset(void *dst, uint8_t v, uint32_t n) {
    uint8_t *d = (uint8_t *)dst;
    for (uint32_t i = 0; i < n; i++) d[i] = v;
}

/* 大块清零（模块 BSS 约 48MB）：按 8 字节写，避免 4800 万次字节循环
 * 把服务启动拖到几百毫秒。 */
static void fsd_zero_bulk(uint8_t *dst, uint32_t n) {
    uint32_t i = 0;
    uint64_t *q = (uint64_t *)dst;

    for (; i + 8u <= n; i += 8u) *q++ = 0;
    for (; i < n; i++) dst[i] = 0;
}

static void fsd_strncpy(char *dst, const char *src, uint32_t cap) {
    uint32_t i = 0;
    if (!cap) return;
    while (src && src[i] && i + 1u < cap) {
        dst[i] = src[i];
        i++;
    }
    dst[i] = '\0';
}

static int fsd_str_eq(const char *a, const char *b) {
    while (*a && *a == *b) {
        a++;
        b++;
    }
    return *a == *b;
}

/* ============================================================
 * 诊断输出（挂载失败时把阶段码打到串口）
 * ============================================================ */

static void fsd_putc(char c) {
    fsd_sys(SYS_PUTCHAR, (uint64_t)(uint8_t)c, 0, 0);
}

static void fsd_puts(const char *s) {
    while (s && *s) fsd_putc(*s++);
}

static void fsd_putdec(uint32_t v) {
    char b[12];
    int i = 0;

    if (v == 0) {
        fsd_putc('0');
        return;
    }
    while (v) {
        b[i++] = (char)('0' + (v % 10u));
        v /= 10u;
    }
    while (i > 0) fsd_putc(b[--i]);
}

/* ============================================================
 * 全局状态
 * ============================================================ */
static uint32_t g_total_sectors;
static int g_present;
/* 扇区读缓存：模块按 512 字节粒度读 MFT / 位图 / 索引块，命中率
 * 极高。写路径整份失效，和内核桥接层的策略保持一致。 */
static uint8_t g_rc[FSD_RC_SECTORS * FSD_SECTOR_BYTES];
static uint32_t g_rc_lba;
static uint32_t g_rc_count;
static int g_rc_valid;

static uint8_t g_io[FSD_MAX_SECTORS * FSD_SECTOR_BYTES];
static uint8_t g_hdr[FSD_SECTOR_BYTES];

static FsdCall g_call;
static uint32_t g_mounted_mask;
static uint32_t g_reads;
static uint32_t g_writes;

/* 目录列举缓冲：模块一次最多写 FSD_LIST_MAX 条 280 字节目录项。
 * 目录快照按路径缓存：一次 RPC 只能带 5 条（消息 512 字节），
 * 而 VFS 会按 start 分页连续列举；每次都让模块从头遍历会让一个
 * 20 项的目录产生 4 次完整 MFT 扫描。 */
static struct FsdDirEntry g_list[FSD_LIST_MAX];
static char g_list_path[SVC_PATH_MAX];
static int64_t g_list_count = -1;

/* ============================================================
 * 块设备（模块 API 实现）
 * ============================================================ */

static int fsd_blk_read(uint32_t lba, uint32_t count, void *buf) {
    int64_t r = (int64_t)fsd_sys(SYS_BLK_READ, lba,
                                 (uint64_t)(uintptr_t)buf, count);
    if (r == (int64_t)count) {
        g_reads += count;
        return 1;
    }
    return 0;
}

static int api_disk_read(uint32_t lba, void *buf) {
    if (!buf) return 0;

    if (g_rc_valid && lba >= g_rc_lba && lba < g_rc_lba + g_rc_count) {
        const uint8_t *src = g_rc + (lba - g_rc_lba) * FSD_SECTOR_BYTES;
        fsd_memcpy(buf, src, FSD_SECTOR_BYTES);
        return 1;
    }

    if (lba >= g_total_sectors) {
        fsd_puts("[FSD] read oob ");
        fsd_putdec(lba);
        fsd_puts("\r\n");
        return 0;
    }

    uint32_t n = FSD_RC_SECTORS;
    if (lba + n > g_total_sectors) n = g_total_sectors - lba;

    if (!fsd_blk_read(lba, n, g_rc)) {
        g_rc_valid = 0;
        if (!fsd_blk_read(lba, 1, buf)) {
            fsd_puts("[FSD] read fail ");
            fsd_putdec(lba);
            fsd_puts("\r\n");
            return 0;
        }
        return 1;
    }

    g_rc_lba = lba;
    g_rc_count = n;
    g_rc_valid = 1;
    fsd_memcpy(buf, g_rc, FSD_SECTOR_BYTES);
    return 1;
}

static int api_disk_write(uint32_t lba, const void *buf) {
    g_rc_valid = 0;
    if (!buf) return 0;

    int64_t r = (int64_t)fsd_sys(SYS_BLK_WRITE, lba,
                                 (uint64_t)(uintptr_t)buf, 1u);
    if (r == 1) {
        g_writes++;
        return 1;
    }
    return 0;
}

static uint32_t api_total_sectors(void) {
    return g_total_sectors;
}

static void api_log(const char *text) {
    fsd_puts(text);
}

static int api_flush(void) {
    g_rc_valid = 0;
    return (int64_t)fsd_sys(SYS_BLK_FLUSH, 0, 0, 0) == 0;
}

static struct FsdApi g_api = {
    2u,
    0u,
    api_disk_read,
    api_disk_write,
    api_total_sectors,
    api_log,
    api_flush
};

/* ============================================================
 * 模块加载
 * ------------------------------------------------------------
 * .slys 文件 = 64 字节头 + 镜像。头字段（小端）：
 *   +0 magic "SLYSDRV\0"   +8 version u16   +10 header_size u16
 *   +12 load_addr u32（模块链接地址，仅作校验）
 *   +16 image_size u32     +20 bss_size u32  +24 entry_off u32
 *   +32 checksum u32（FNV-1a over image）
 *
 * 镜像在文件里从偏移 64 开始，所以第一个扇区里有 448 字节属于
 * 镜像，不能整扇区跳过。
 * ============================================================ */

static uint32_t fsd_rd32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint16_t fsd_rd16(const uint8_t *p) {
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static uint32_t fsd_fnv1a(const uint8_t *p, uint32_t n) {
    uint32_t h = 2166136261u;
    for (uint32_t i = 0; i < n; i++) {
        h ^= (uint32_t)p[i];
        h *= 16777619u;
    }
    return h;
}

/* 返回：0 = 成功；否则为阶段码（打印到串口）。 */
static int fsd_load_module(uint8_t **entry_out) {
    static const char magic[8] = { 'S', 'L', 'Y', 'S', 'D', 'R', 'V', 0 };

    if (!fsd_blk_read(FSD_MODULE_LBA, 1u, g_hdr)) return 20;
    for (uint32_t i = 0; i < 8u; i++) {
        if ((char)g_hdr[i] != magic[i]) return 21;
    }
    if (fsd_rd16(g_hdr + 8) != FSD_SLYS_VERSION) return 22;
    if (fsd_rd16(g_hdr + 10) != FSD_SLYS_HEADER) return 23;

    uint32_t image_size = fsd_rd32(g_hdr + 16);
    uint32_t bss_size = fsd_rd32(g_hdr + 20);
    uint32_t entry_off = fsd_rd32(g_hdr + 24);
    uint32_t checksum = fsd_rd32(g_hdr + 32);

    if (image_size == 0 || image_size > FSD_MODULE_MAX_IMG) return 24;
    if (bss_size > FSD_MODULE_MAX_BSS) return 25;
    if (entry_off >= image_size) return 26;

    /* 镜像 + BSS 一起分配：模块的 BSS 必须紧跟在镜像之后，
     * 它的全局变量寻址基于这个相对布局。 */
    uint64_t need = (uint64_t)image_size + (uint64_t)bss_size;
    need = (need + FSD_START_ALIGN - 1u) & ~(uint64_t)(FSD_START_ALIGN - 1u);

    int64_t base = (int64_t)fsd_sys(SYS_SBRK, need, 0, 0);
    if (base < 0) return 27;
    if ((uint64_t)base + need > FSD_USER_WINDOW_END) return 28;

    uint8_t *dst = (uint8_t *)(uintptr_t)base;

    /* 第一个扇区里偏移 64 之后是镜像开头。 */
    uint32_t first = FSD_SECTOR_BYTES - FSD_SLYS_HEADER;
    if (first > image_size) first = image_size;
    fsd_memcpy(dst, g_hdr + FSD_SLYS_HEADER, first);

    uint32_t done = first;
    uint32_t lba = FSD_MODULE_LBA + 1u;
    while (done < image_size) {
        uint32_t n = image_size - done;
        if (n > (uint32_t)sizeof(g_io)) n = (uint32_t)sizeof(g_io);

        uint32_t sectors = (n + FSD_SECTOR_BYTES - 1u) / FSD_SECTOR_BYTES;
        if (!fsd_blk_read(lba, sectors, g_io)) return 29;

        fsd_memcpy(dst + done, g_io, n);
        done += n;
        lba += sectors;
    }

    if (fsd_fnv1a(dst, image_size) != checksum) return 30;

    if (bss_size > 0) fsd_zero_bulk(dst + image_size, bss_size);

    *entry_out = dst + entry_off;
    return 0;
}

/* ============================================================
 * 路径与盘符
 * ------------------------------------------------------------
 * 内核 VFS 传来的路径已经规范化（'/' 折叠成 '\'、无 ".."），
 * 但服务不能信任客户端，这里再校验一次长度与控制字符。
 * 盘符语义与内核桥接一致：C:=0  R:=1  D:=2，缺省 C:。
 * ============================================================ */

static int fsd_pick_drive(const char **path, const char *norm) {
    const char *p = norm;
    int drive = 0;

    if (p[0] && p[1] == ':') {
        char c = (char)(p[0] | 0x20);
        if (c == 'r') drive = 1;
        else if (c == 'd') drive = 2;
        else if (c == 'c') drive = 0;
        else return -1;
        p += 2;
        if (*p == '\\' || *p == '/') p++;
    }
    *path = p;
    return drive;
}

static int fsd_norm_path(const char *in, char *out, uint32_t cap) {
    uint32_t oi = 0;
    uint32_t i = 0;

    if (!in || !out || cap < 4) return 0;

    /* 前导分隔符必须保留：内核桥接传给 SlyzFS 模块的根路径是 "\"，
     * 模块按这个形状识别根目录。旧实现把前导分隔符当重复分隔符
     * 吃掉，根路径变成空字符串，模块的 STAT/LIST 全部返回"找不到"，
     * 表现为"卷挂载成功但所有路径都打不开"。 */
    if (in[0] == '/' || in[0] == '\\') {
        out[oi++] = '\\';
        while (in[i] == '/' || in[i] == '\\') i++;
    }

    while (in[i]) {
        uint8_t c = (uint8_t)in[i];
        if (c < 0x20u || c == 0x7Fu) return 0;
        if (c == '/' || c == '\\') {
            while (in[i] == '/' || in[i] == '\\') i++;
            if (!in[i]) break;
            if (oi + 2u >= cap) return 0;
            out[oi++] = '\\';
            continue;
        }
        if (oi + 2u >= cap) return 0;
        out[oi++] = (char)c;
        i++;
    }

    /* 空路径（客户端直接传 ""）统一成根目录。 */
    if (oi == 0) out[oi++] = '\\';
    out[oi] = '\0';
    return 1;
}

/* ============================================================
 * 请求处理
 * ============================================================ */

static int fsd_do_open(struct SvcMsg *req, struct SvcMsg *rep) {
    char norm[SVC_PATH_MAX];
    const char *path;
    int drive;

    if (!g_call) return SAYLTER_EIO;
    if (!fsd_norm_path(req->u.p.path, norm, sizeof(norm))) return SAYLTER_EINVAL;
    drive = fsd_pick_drive(&path, norm);
    if (drive < 0) return SAYLTER_EINVAL;

    int64_t h = g_call(FSD_SFS_OPEN, drive, (int64_t)(uintptr_t)path,
                       (int64_t)req->arg, 0);
    if (h <= 0) return (h < 0) ? SAYLTER_EIO : SAYLTER_ENOENT;

    /* 用 STAT 取大小与类型：模块的 OPEN 只返回句柄。 */
    struct FsdDirEntry st;
    int64_t ok = g_call(FSD_SFS_STAT, drive, (int64_t)(uintptr_t)path,
                        (int64_t)(uintptr_t)&st, 0);

    rep->handle = (uint32_t)h;
    rep->aux = ok ? st.size : 0u;
    rep->aux2 = ok ? (uint32_t)st.type : SAYLTER_TYPE_FILE;
    return 0;
}

static int fsd_do_read(struct SvcMsg *req, struct SvcMsg *rep) {
    uint32_t want = req->arg;

    if (!g_call) return SAYLTER_EIO;
    if (want > SVC_DATA_BYTES) want = SVC_DATA_BYTES;

    int64_t n = g_call(FSD_SFS_READ, (int64_t)req->handle,
                       (int64_t)(uintptr_t)rep->u.data, (int64_t)want, 0);
    if (n < 0) return SAYLTER_EIO;

    rep->aux = (uint32_t)n;
    return 0;
}

static int fsd_do_write(struct SvcMsg *req, struct SvcMsg *rep) {
    uint32_t want = req->arg;

    if (!g_call) return SAYLTER_EIO;
    if (want > SVC_DATA_BYTES) return SAYLTER_EINVAL;

    int64_t n = g_call(FSD_SFS_WRITE, (int64_t)req->handle,
                       (int64_t)(uintptr_t)req->u.data, (int64_t)want, 0);
    if (n <= 0) {
        /* 负值是模块的失败阶段码（-1..-4，不是 errno）；0 表示模块
         * 认为"一字节都没写"。两种情况上层都只会看到 EIO，必须在这里
         * 区分开，否则永远不知道是失败还是长度不符。 */
        fsd_puts("[fsd] write stage ");
        if (n < 0) {
            fsd_putdec((uint32_t)(-n));
        } else {
            fsd_puts("0 (wrote nothing, want ");
            fsd_putdec(want);
            fsd_puts(")");
        }
        fsd_puts("\r\n");
        return SAYLTER_EIO;
    }

    rep->aux = (uint32_t)n;
    return 0;
}

static int fsd_do_seek(struct SvcMsg *req, struct SvcMsg *rep) {
    if (!g_call) return SAYLTER_EIO;

    int64_t ok = g_call(FSD_SFS_SEEK, (int64_t)req->handle,
                        (int64_t)req->arg, 0, 0);
    if (ok <= 0) return SAYLTER_EIO;

    rep->aux = req->arg;
    return 0;
}

static int fsd_do_close(struct SvcMsg *req, struct SvcMsg *rep) {
    (void)rep;
    if (!g_call) return SAYLTER_EIO;

    int64_t ok = g_call(FSD_SFS_CLOSE, (int64_t)req->handle, 0, 0, 0);
    return ok > 0 ? 0 : SAYLTER_EIO;
}

static int fsd_do_stat(struct SvcMsg *req, struct SvcMsg *rep) {
    char norm[SVC_PATH_MAX];
    const char *path;
    int drive;
    struct FsdDirEntry de;
    struct VfsSvcStat st;

    if (!g_call) return SAYLTER_EIO;
    if (!fsd_norm_path(req->u.p.path, norm, sizeof(norm))) return SAYLTER_EINVAL;
    drive = fsd_pick_drive(&path, norm);
    if (drive < 0) return SAYLTER_EINVAL;

    fsd_memset(&de, 0, sizeof(de));
    if (g_call(FSD_SFS_STAT, drive, (int64_t)(uintptr_t)path,
               (int64_t)(uintptr_t)&de, 0) <= 0) {
        return SAYLTER_ENOENT;
    }

    fsd_memset(&st, 0, sizeof(st));
    st.size = de.size;
    st.mode = de.mode;
    st.type = (de.type == 2u) ? SAYLTER_TYPE_DIR : SAYLTER_TYPE_FILE;
    st.mtime = de.modified_ts;
    st.uid = de.uid;
    st.gid = de.gid;

    uint32_t n = 0;
    while (de.name[n] && n + 1u < sizeof(st.name)) {
        st.name[n] = de.name[n];
        n++;
    }
    st.name[n] = '\0';

    fsd_memcpy(rep->u.data, &st, sizeof(st));
    rep->aux = st.size;
    return 0;
}

static int fsd_do_list(struct SvcMsg *req, struct SvcMsg *rep) {
    char norm[SVC_PATH_MAX];
    const char *path;
    int drive;
    uint32_t start = req->arg;
    uint32_t max = req->aux;

    if (!g_call) return SAYLTER_EIO;
    if (!fsd_norm_path(req->u.p.path, norm, sizeof(norm))) return SAYLTER_EINVAL;
    drive = fsd_pick_drive(&path, norm);
    if (drive < 0) return SAYLTER_EINVAL;

    if (max == 0 || max > SVC_DIRENT_MAX) max = SVC_DIRENT_MAX;

    /* 同一目录的连续分页命中快照；路径变化或上一次失败才重新枚举。 */
    if (g_list_count < 0 || !fsd_str_eq(g_list_path, path)) {
        int64_t got = g_call(FSD_SFS_LIST, drive, (int64_t)(uintptr_t)path,
                             (int64_t)(uintptr_t)g_list,
                             (int64_t)FSD_LIST_MAX);
        if (got < 0) {
            g_list_count = -1;
            return SAYLTER_EIO;
        }
        if (got > (int64_t)FSD_LIST_MAX) got = (int64_t)FSD_LIST_MAX;
        g_list_count = got;
        fsd_strncpy(g_list_path, path, (uint32_t)sizeof(g_list_path));

        /* 目录条目数必须能在串口看到：上层"少了几项"可能是模块只返回
         * 了这么多，也可能是分页/截断，两者修法完全不同。 */
        fsd_puts("[FSD] list count=");
        fsd_putdec((uint32_t)(g_list_count < 0 ? 0 : g_list_count));
        fsd_puts(" path=");
        fsd_puts(path);
        fsd_puts("\r\n");
    }

    uint32_t written = 0;
    for (uint32_t i = start; i < (uint32_t)g_list_count && written < max; i++) {
        struct VfsSvcDirEntry *o =
            (struct VfsSvcDirEntry *)(rep->u.data + written * SVC_DIRENT_BYTES);
        fsd_memset(o, 0, sizeof(*o));
        o->type = (g_list[i].type == 2u) ? SAYLTER_TYPE_DIR : SAYLTER_TYPE_FILE;
        o->size = g_list[i].size;
        o->mtime = g_list[i].modified_ts;
        o->mode = g_list[i].mode;
        o->uid = g_list[i].uid;
        o->gid = g_list[i].gid;

        uint32_t n = 0;
        while (g_list[i].name[n] && n + 1u < sizeof(o->name)) {
            o->name[n] = g_list[i].name[n];
            n++;
        }
        o->name[n] = '\0';
        written++;
    }

    rep->aux = written;
    return 0;
}

static int fsd_do_path_op(struct SvcMsg *req, struct SvcMsg *rep, int64_t op) {
    char norm[SVC_PATH_MAX];
    const char *path;
    int drive;

    (void)rep;
    if (!g_call) return SAYLTER_EIO;
    if (!fsd_norm_path(req->u.p.path, norm, sizeof(norm))) return SAYLTER_EINVAL;
    drive = fsd_pick_drive(&path, norm);
    if (drive < 0) return SAYLTER_EINVAL;

    int64_t ok = g_call(op, drive, (int64_t)(uintptr_t)path, 0, 0);
    if (ok > 0) g_list_count = -1;      /* 目录内容变了，快照作废 */
    return ok > 0 ? 0 : SAYLTER_EACCES;
}

static int fsd_do_rename(struct SvcMsg *req, struct SvcMsg *rep) {
    char old_norm[SVC_PATH_MAX];
    char new_norm[SVC_PATH_MAX];
    const char *old_path;
    const char *new_path;
    int old_drive;
    int new_drive;

    (void)rep;
    if (!g_call) return SAYLTER_EIO;
    if (!fsd_norm_path(req->u.p.path, old_norm, sizeof(old_norm))) {
        return SAYLTER_EINVAL;
    }
    if (!fsd_norm_path(req->u.p.extra, new_norm, sizeof(new_norm))) {
        return SAYLTER_EINVAL;
    }

    old_drive = fsd_pick_drive(&old_path, old_norm);
    new_drive = fsd_pick_drive(&new_path, new_norm);
    if (old_drive < 0 || new_drive < 0) return SAYLTER_EINVAL;
    if (old_drive != new_drive) return SAYLTER_EINVAL;

    int64_t ok = g_call(FSD_SFS_RENAME, old_drive,
                        (int64_t)(uintptr_t)old_path,
                        (int64_t)(uintptr_t)new_path, 0);
    if (ok > 0) g_list_count = -1;
    return ok > 0 ? 0 : SAYLTER_EACCES;
}

static int fsd_do_usage(struct SvcMsg *req, struct SvcMsg *rep) {
    char norm[SVC_PATH_MAX];
    const char *path;
    int drive;
    uint32_t out[3];

    if (!g_call) return SAYLTER_EIO;
    fsd_strncpy(norm, req->u.p.path[0] ? req->u.p.path : "C:\\",
                (uint32_t)sizeof(norm));
    drive = fsd_pick_drive(&path, norm);
    if (drive < 0) drive = 0;

    fsd_memset(out, 0, sizeof(out));
    if (g_call(FSD_SFS_USAGE, drive, (int64_t)(uintptr_t)out, 0, 0) <= 0) {
        return SAYLTER_EIO;
    }

    /* out[0]=总簇，out[1]=已用簇，out[2]=簇字节数 */
    rep->aux = out[0];
    rep->aux2 = out[1];
    return 0;
}

static int fsd_do_sync(struct SvcMsg *req, struct SvcMsg *rep) {
    (void)req;
    if (!g_call) return SAYLTER_EIO;

    if (g_call(FSD_SFS_FLUSH, 0, 0, 0, 0) <= 0) return SAYLTER_EIO;
    if (!api_flush()) return SAYLTER_EIO;

    rep->aux = g_reads;
    rep->aux2 = g_writes;
    return 0;
}

static void fsd_dispatch(struct SvcMsg *req, struct SvcMsg *rep) {
    rep->magic = SVC_MAGIC;
    rep->version = SVC_VERSION;
    rep->seq = req->seq;
    rep->op = req->op;
    rep->handle = req->handle;
    rep->status = 0;
    rep->aux = 0;
    rep->aux2 = 0;

    if (req->magic != SVC_MAGIC || req->version != SVC_VERSION) {
        rep->status = SAYLTER_EINVAL;
        return;
    }

    switch (req->op) {
    case SVC_OP_PING:
        rep->aux = SVC_VERSION;
        /* aux2 必须反映"卷真的挂载了"：只检查模块入口非空会让一个
         * mount 失败的 fsd 顶替内核后端，之后所有路径都返回 ENOENT。 */
        rep->aux2 = (g_mounted_mask != 0) ? 1u : 0u;
        break;
    case SVC_OP_OPEN:
        rep->status = fsd_do_open(req, rep);
        break;
    case SVC_OP_READ:
        rep->status = fsd_do_read(req, rep);
        break;
    case SVC_OP_WRITE:
        rep->status = fsd_do_write(req, rep);
        break;
    case SVC_OP_SEEK:
        rep->status = fsd_do_seek(req, rep);
        break;
    case SVC_OP_CLOSE:
        rep->status = fsd_do_close(req, rep);
        break;
    case SVC_OP_STAT:
        rep->status = fsd_do_stat(req, rep);
        break;
    case SVC_OP_LIST:
        rep->status = fsd_do_list(req, rep);
        break;
    case SVC_OP_CREATE:
        rep->status = fsd_do_path_op(req, rep, FSD_SFS_CREATE);
        break;
    case SVC_OP_MKDIR:
        rep->status = fsd_do_path_op(req, rep, FSD_SFS_MKDIR);
        break;
    case SVC_OP_RMDIR:
        rep->status = fsd_do_path_op(req, rep, FSD_SFS_RMDIR);
        break;
    case SVC_OP_REMOVE:
        rep->status = fsd_do_path_op(req, rep, FSD_SFS_REMOVE);
        break;
    case SVC_OP_RENAME:
        rep->status = fsd_do_rename(req, rep);
        break;
    case SVC_OP_USAGE:
        rep->status = fsd_do_usage(req, rep);
        break;
    case SVC_OP_FLUSH:
    case SVC_OP_SYNC:
        rep->status = fsd_do_sync(req, rep);
        break;
    default:
        rep->status = SAYLTER_EINVAL;
        break;
    }

    /* 服务内部异常一律归一成负错误码，绝不让"返回 0 但内容无效"
     * 的回复进入调用方。 */
    if (rep->status > 0) rep->status = SAYLTER_EIO;
}

/* ============================================================
 * 入口
 * ============================================================ */

void _start(void) __attribute__((section(".text._start"), noreturn));

void _start(void) {
    struct SaylterBlkInfo info;
    struct SaylterMsg inbox;
    struct SvcMsg reply;
    uint8_t *entry = 0;
    int port;
    int stage;

    /* 端口必须最先打开：内核 RPC 的握手请求会在模块加载与卷挂载
     * 期间就到达，端口未开时发送方只能拿到 ENOENT，而那次握手一旦
     * 失败，VFS 会直接停掉本服务并回退到内核后端，整套文件服务就此
     * 下线。提前打开端口后，请求在队列里等初始化完成即可。 */
    port = (int)(int64_t)fsd_sys(SYS_PORT_OPEN, 0, 0, 0);
    if (port < 0) fsd_exit(5);

    /* 块设备能力确认：没有这个能力位，后面的所有读写都会 EPERM。 */
    fsd_memset(&info, 0, sizeof(info));
    if ((int64_t)fsd_sys(SYS_BLK_INFO, (uint64_t)(uintptr_t)&info, 0, 0) < 0) {
        fsd_puts("[FSD] blk info denied\r\n");
        fsd_exit(1);
    }
    g_present = (int)info.present;
    g_total_sectors = (uint32_t)info.sectors;
    if (!g_present || info.sector_size != FSD_SECTOR_BYTES || g_total_sectors == 0) {
        fsd_puts("[FSD] no block device\r\n");
        fsd_exit(2);
    }

    stage = fsd_load_module(&entry);
    if (stage != 0) {
        fsd_puts("[FSD] module load failed, stage=");
        fsd_putdec((uint32_t)stage);
        fsd_puts("\r\n");
        fsd_exit(3);
    }

    FsdStartFn start = (FsdStartFn)(void *)entry;
    g_call = (FsdCall)start(&g_api);
    if (!g_call) {
        fsd_puts("[FSD] module returned no entry\r\n");
        fsd_exit(4);
    }

    int64_t mask = g_call(FSD_SFS_MOUNT_ALL, 0, 0, 0, 0);
    g_mounted_mask = (mask > 0) ? (uint32_t)mask : 0;

    fsd_puts("[FSD] online, volumes=");
    fsd_putdec(g_mounted_mask);
    fsd_puts("\r\n");

    for (;;) {
        int64_t got = (int64_t)fsd_sys(SYS_PORT_RECV,
                                       (uint64_t)(uintptr_t)&inbox,
                                       (uint64_t)sizeof(inbox), 0);
        if (got == 1) {
            struct SvcMsg *req = (struct SvcMsg *)inbox.data;

            fsd_dispatch(req, &reply);

            /* 回复地址沿用请求的发送者：内核 RPC 的发送者是保留端口
             * SVC_KERNEL_PORT，普通进程则是自己的 pid。 */
            fsd_sys(SYS_PORT_SEND, inbox.from, (uint64_t)(uintptr_t)&reply,
                    (uint64_t)sizeof(reply));
        }

        /* 主动让出：内核 RPC 的等待循环靠这次 yield 立刻拿到控制权，
         * 不必等满一个 55ms 的定时器 tick。 */
        fsd_sys(SYS_YIELD, 0, 0, 0);
    }
}
