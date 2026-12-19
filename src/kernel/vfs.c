/* ============================================================
 * vfs.c - 虚拟文件系统抽象层与页缓存
 * ------------------------------------------------------------
 * 结构参照 NTFS 所处的 I/O 栈分层，但把「接口」与「实现」明确
 * 分开：
 *
 *   调用方（shell / gui / pe / syscall）
 *        │  vfs_open / vfs_read / vfs_write / vfs_stat ...
 *        ▼
 *   VFS 核心（路径校验、文件对象、页缓存）
 *        │  VfsBackend 函数表
 *        ▼
 *   后端实现（当前：内核内的 SlyzFS 桥接）
 *
 * 后端换成 ring3 文件系统服务时，只需要实现同一张函数表，
 * 上层一行都不用改。
 *
 * 页缓存：
 *   - 1MB，1024 个 1KB 块，内存来自 kmalloc，分配失败则直通；
 *   - 键是 (路径 FNV-1a, 块号, 文件修改时间)；
 *   - 读未命中时把后端数据直接读进缓存槽，不经过栈缓冲；
 *   - 任何写入都让整份缓存失效——写少读多，全量失效比逐块
 *     版本管理更不容易留下脏数据。
 * ============================================================ */

#include <stdint.h>
#include <stddef.h>

#include "vfs.h"
#include "slysfs.h"
#include "mem.h"
#include "debug.h"
#include "process.h"
#include "smp.h"
#include "svc_proto.h"

extern int printk(const char *fmt, ...);

/* ============================================================
 * 后端接口
 * ============================================================ */

struct VfsBackend {
    const char *name;
    int   (*stat)(const char *path, struct VfsStat *out);
    int   (*list)(const char *path, struct VfsDirEntry *out, int max);
    int   (*mkdir)(const char *path);
    int   (*rmdir)(const char *path);
    int   (*remove)(const char *path);
    int   (*rename)(const char *old_path, const char *new_path);
    int   (*create)(const char *path);
    void *(*open)(const char *path, const char *mode);
    int   (*read)(void *fh, void *buf, int len);
    int   (*write)(void *fh, const void *buf, int len);
    int   (*seek)(void *fh, uint32_t offset);
    void  (*close)(void *fh);
    int   (*flush)(void);
};

/* SlyzFS 桥接层（src/fs/slyzfs2_bridge.c）。 */
extern void *slyzfs_open(const char *path, const char *mode);
extern int   slyzfs_read(void *fh, uint8_t *buf, int n);
extern int   slyzfs_write(void *fh, const uint8_t *buf, int n);
extern int   slyzfs_seek(void *fh, uint32_t offset);
extern void  slyzfs_close(void *fh);
extern int   slyzfs_stat(const char *path, struct SlysDirEntry *out);
extern int   slyzfs_list_dir(const char *path, struct SlysDirEntry *out, int out_max);
extern int   slyzfs_mkdir(const char *path);
extern int   slyzfs_rmdir(const char *path);
extern int   slyzfs_remove(const char *path);
extern int   slyzfs_rename(const char *old_path, const char *new_path);
extern int   slyzfs_create(const char *path);
extern int   slyzfs_flush(void);

static int be_stat(const char *path, struct VfsStat *out) {
    struct SlysDirEntry e;

    if (!out) return 0;
    uint8_t *raw = (uint8_t *)&e;
    for (uint32_t i = 0; i < sizeof(e); i++) raw[i] = 0;

    if (!slyzfs_stat(path, &e)) return 0;

    out->size = e.size;
    out->mode = e.mode;
    out->type = e.type ? e.type : VFS_TYPE_FILE;
    out->mtime = e.modified_ts;
    for (int i = 0; i < (int)sizeof(out->name) - 1 && e.name[i]; i++) {
        out->name[i] = e.name[i];
    }
    out->name[sizeof(out->name) - 1] = '\0';
    return 1;
}

static int be_list(const char *path, struct VfsDirEntry *out, int max) {
    if (!out || max <= 0) return -1;

    struct SlysDirEntry *ents =
        (struct SlysDirEntry *)kmalloc_tag((uint32_t)(sizeof(struct SlysDirEntry) * max),
                                           "vfs");
    if (!ents) return -1;

    int n = slyzfs_list_dir(path, ents, max);
    if (n < 0) {
        kfree(ents);
        return -1;
    }
    if (n > max) n = max;

    for (int i = 0; i < n; i++) {
        uint8_t *raw = (uint8_t *)&out[i];
        for (uint32_t k = 0; k < sizeof(out[i]); k++) raw[k] = 0;

        out[i].type = ents[i].type;
        out[i].size = ents[i].size;
        out[i].mtime = ents[i].modified_ts;
        out[i].mode = ents[i].mode;
        out[i].uid = ents[i].uid;
        out[i].gid = ents[i].gid;
        for (uint32_t k = 0; k < sizeof(out[i].name) - 1 && ents[i].name[k]; k++) {
            out[i].name[k] = ents[i].name[k];
        }
    }

    kfree(ents);
    return n;
}

static int be_open_seek(void *fh, uint32_t offset) {
    return slyzfs_seek(fh, offset);
}

/* 后端读写用 uint8_t*，VFS 接口用 void*：这里做一层薄适配，
 * 避免把字节指针类型泄漏到上层。 */
static int be_read(void *fh, void *buf, int len) {
    return slyzfs_read(fh, (uint8_t *)buf, len);
}

static int be_write(void *fh, const void *buf, int len) {
    return slyzfs_write(fh, (const uint8_t *)buf, len);
}

static const struct VfsBackend g_slyzfs_backend = {
    "slyzfs",
    be_stat,
    be_list,
    slyzfs_mkdir,
    slyzfs_rmdir,
    slyzfs_remove,
    slyzfs_rename,
    slyzfs_create,
    slyzfs_open,
    be_read,
    be_write,
    be_open_seek,
    slyzfs_close,
    slyzfs_flush
};

static const struct VfsBackend *g_backend;
static int g_ready;
static char g_status[64];

/* ============================================================
 * ring3 服务后端（Track 01：文件系统服务化）
 * ------------------------------------------------------------
 * 这一层把 VFS 的每个后端操作翻译成一条 SvcMsg 请求，交给 ring3
 * 的 fsd 处理。设计要点：
 *
 *   - 请求/回复缓冲按 CPU 分开，避免 SMP 上两颗 CPU 同时发起文件
 *     操作时互相踩写同一份 512 字节消息；
 *   - 句柄就是服务返回的小整数，直接编码进 void*；服务重启后句柄
 *     失效，VFS 层用保存的路径重新打开（见 vfs_file_reopen）；
 *   - 所有调用都有超时，服务崩溃时不把内核卡死；
 *   - 一旦切换成功就不再回退到内核桥接：两个后端各有 FAT 缓存，
 *     混用会导致簇分配基于过期元数据，直接损坏卷。
 * ============================================================ */

static int g_svc_on;
static char g_svc_name[PROC_SVC_NAME_MAX] = "fsd";
static uint32_t g_svc_seq;
static uint32_t g_svc_calls;
static uint32_t g_svc_failures;
static uint32_t g_svc_timeouts;

/* 基础工具在文件后半段定义，服务后端先用前置声明引用它们。 */
static void vfs_memcpy(void *dst, const void *src, uint32_t n);
static void vfs_memzero(void *dst, uint32_t n);
static void vfs_strcpy(char *dst, const char *src, uint32_t cap);

/* 服务 RPC 超时。实测写路径（新建文件）在 2s 内无法完成，
 * 20s 时限下可以完成并返回 EIO——说明"慢"与"失败"是两件事，
 * 不能靠放大超时掩盖。恢复 2s，让超时如实暴露在日志里。
 *
 * 但读写不能共用一个值：只读操作走页缓存，2s 已经非常宽松；
 * 写操作要经过文件系统事务（日志页 + COMMIT + 数据页，各自 flush），
 * 在 QEMU/snapshot 磁盘上单次 flush 就可能几百毫秒。写类给 10s，
 * 读类保持 2s，这样"读很慢"仍然会立刻暴露，而不是被写超时拖累。 */
#define VFS_SVC_TIMEOUT_MS        2000u
#define VFS_SVC_TIMEOUT_WRITE_MS 10000u
/* 握手专用超时。fsd 第一次启动要加载 slyzfs2.slys（模块 BSS 约 48MB，
 * 加载器逐块清零）、挂载卷并重放日志，冷启动远超常规 RPC 的 3 秒。
 * 用常规超时会把"还没初始化完"误判成"服务不可用"，进而停掉服务、
 * 永久回退内核后端——这正是 `[VFS] fsd ping n=-9` 的成因。 */
#define VFS_SVC_HANDSHAKE_MS     15000u

/* 按操作类型挑选超时。OPEN 的 arg 是打开模式（0 只读 / 1 写 / 2 追加），
 * 其余提交型操作一律按写类处理。 */
static uint32_t vfs_rpc_timeout(const struct SvcMsg *req) {
    switch (req->op) {
        case SVC_OP_OPEN:
            return (req->arg != 0) ? VFS_SVC_TIMEOUT_WRITE_MS
                                   : VFS_SVC_TIMEOUT_MS;
        case SVC_OP_WRITE:
        case SVC_OP_CREATE:
        case SVC_OP_MKDIR:
        case SVC_OP_RMDIR:
        case SVC_OP_REMOVE:
        case SVC_OP_RENAME:
        case SVC_OP_FLUSH:
        case SVC_OP_SYNC:
            return VFS_SVC_TIMEOUT_WRITE_MS;
        default:
            return VFS_SVC_TIMEOUT_MS;
    }
}

static struct SvcMsg g_rpc_req[SMP_MAX_CPUS];
static struct SvcMsg g_rpc_rep[SMP_MAX_CPUS];

static int vfs_cpu_index(void) {
    int c = smp_current_cpu();
    if (c < 0 || c >= SMP_MAX_CPUS) c = 0;
    return c;
}

/* 发一条请求。返回 0 = 服务处理成功；负值 = 传输失败或服务返回错误。 */
static int vfs_svc_rpc(struct SvcMsg *req, struct SvcMsg *rep) {
    req->magic = SVC_MAGIC;
    req->version = SVC_VERSION;
    req->seq = ++g_svc_seq;

    for (uint32_t i = 0; i < sizeof(*rep); i++) ((uint8_t *)rep)[i] = 0;

    g_svc_calls++;
    int n = process_service_rpc(g_svc_name, req, (uint32_t)sizeof(*req),
                                rep, (uint32_t)sizeof(*rep),
                                vfs_rpc_timeout(req));
    if (n < 0) {
        g_svc_failures++;
        if (n == SAYLTER_ETIMEDOUT) g_svc_timeouts++;
        return n;
    }
    if (rep->magic != SVC_MAGIC || rep->seq != req->seq ||
        rep->version > SVC_VERSION) {
        g_svc_failures++;
        printk("[VFS] svc rpc rejected op=%u (magic/seq/version mismatch)\n",
               (unsigned int)req->op);
        return SAYLTER_EIO;
    }
    return rep->status;
}

static int svc_stat(const char *path, struct VfsStat *out) {
    int cpu = vfs_cpu_index();
    struct SvcMsg *req = &g_rpc_req[cpu];
    struct SvcMsg *rep = &g_rpc_rep[cpu];
    struct VfsSvcStat st;

    if (!out) return 0;
    vfs_memzero(req, (uint32_t)sizeof(*req));
    req->op = SVC_OP_STAT;
    vfs_strcpy(req->u.p.path, path, SVC_PATH_MAX);

    if (vfs_svc_rpc(req, rep) != 0) return 0;

    vfs_memcpy(&st, rep->u.data, (uint32_t)sizeof(st));
    out->size = st.size;
    out->mode = st.mode;
    out->type = st.type ? st.type : VFS_TYPE_FILE;
    out->mtime = st.mtime;
    for (uint32_t i = 0; i + 1u < sizeof(out->name) && st.name[i]; i++) {
        out->name[i] = st.name[i];
    }
    out->name[sizeof(out->name) - 1] = '\0';
    return 1;
}

static int svc_list(const char *path, struct VfsDirEntry *out, int max) {
    int cpu = vfs_cpu_index();
    struct SvcMsg *req = &g_rpc_req[cpu];
    struct SvcMsg *rep = &g_rpc_rep[cpu];
    int total = 0;

    if (!out || max <= 0) return -1;

    while (total < max) {
        vfs_memzero(req, (uint32_t)sizeof(*req));
        req->op = SVC_OP_LIST;
        req->arg = (uint32_t)total;
        req->aux = SVC_DIRENT_MAX;
        vfs_strcpy(req->u.p.path, path, SVC_PATH_MAX);

        int r = vfs_svc_rpc(req, rep);
        if (r < 0) return total > 0 ? total : -1;

        uint32_t n = rep->aux;
        if (n > SVC_DIRENT_MAX) n = SVC_DIRENT_MAX;
        if (n == 0) break;

        for (uint32_t i = 0; i < n && total < max; i++) {
            struct VfsSvcDirEntry de;
            vfs_memcpy(&de, rep->u.data + i * SVC_DIRENT_BYTES, SVC_DIRENT_BYTES);

            vfs_memzero(&out[total], (uint32_t)sizeof(out[total]));
            out[total].type = de.type;
            out[total].size = de.size;
            out[total].mtime = de.mtime;
            out[total].mode = de.mode;
            out[total].uid = de.uid;
            out[total].gid = de.gid;
            for (uint32_t k = 0; k + 1u < sizeof(out[total].name) && de.name[k]; k++) {
                out[total].name[k] = de.name[k];
            }
            total++;
        }

        if (n < SVC_DIRENT_MAX) break;
    }
    return total;
}

static int svc_simple(const char *path, uint32_t op) {
    int cpu = vfs_cpu_index();
    struct SvcMsg *req = &g_rpc_req[cpu];
    struct SvcMsg *rep = &g_rpc_rep[cpu];

    vfs_memzero(req, (uint32_t)sizeof(*req));
    req->op = op;
    vfs_strcpy(req->u.p.path, path, SVC_PATH_MAX);

    return vfs_svc_rpc(req, rep) == 0 ? 1 : 0;
}

static int svc_mkdir(const char *path) {
    return svc_simple(path, SVC_OP_MKDIR);
}

static int svc_rmdir(const char *path) {
    return svc_simple(path, SVC_OP_RMDIR);
}

static int svc_remove(const char *path) {
    return svc_simple(path, SVC_OP_REMOVE);
}

static int svc_create(const char *path) {
    return svc_simple(path, SVC_OP_CREATE);
}

static int svc_rename(const char *old_path, const char *new_path) {
    int cpu = vfs_cpu_index();
    struct SvcMsg *req = &g_rpc_req[cpu];
    struct SvcMsg *rep = &g_rpc_rep[cpu];

    vfs_memzero(req, (uint32_t)sizeof(*req));
    req->op = SVC_OP_RENAME;
    vfs_strcpy(req->u.p.path, old_path, SVC_PATH_MAX);
    vfs_strcpy(req->u.p.extra, new_path, SVC_PATH_MAX);

    return vfs_svc_rpc(req, rep) == 0 ? 1 : 0;
}

static void *svc_open(const char *path, const char *mode) {
    int cpu = vfs_cpu_index();
    struct SvcMsg *req = &g_rpc_req[cpu];
    struct SvcMsg *rep = &g_rpc_rep[cpu];
    uint32_t m = 0;

    if (!path || !mode) return 0;
    if (mode[0] == 'w') m = 1;
    else if (mode[0] == 'a') m = 2;

    vfs_memzero(req, (uint32_t)sizeof(*req));
    req->op = SVC_OP_OPEN;
    req->arg = m;
    vfs_strcpy(req->u.p.path, path, SVC_PATH_MAX);

    if (vfs_svc_rpc(req, rep) != 0) return 0;
    if (rep->handle == 0) return 0;
    return (void *)(uintptr_t)rep->handle;
}

static int svc_read(void *fh, void *buf, int len) {
    uint32_t h = (uint32_t)(uintptr_t)fh;
    int cpu = vfs_cpu_index();
    struct SvcMsg *req = &g_rpc_req[cpu];
    struct SvcMsg *rep = &g_rpc_rep[cpu];
    uint8_t *dst = (uint8_t *)buf;
    int done = 0;

    if (!fh || !buf || len <= 0) return -1;

    while (done < len) {
        uint32_t want = (uint32_t)(len - done);
        if (want > SVC_DATA_BYTES) want = SVC_DATA_BYTES;

        vfs_memzero(req, (uint32_t)sizeof(*req));
        req->op = SVC_OP_READ;
        req->handle = h;
        req->arg = want;

        int r = vfs_svc_rpc(req, rep);
        if (r < 0) return done > 0 ? done : -1;

        uint32_t n = rep->aux;
        if (n > want) n = want;
        if (n == 0) break;

        vfs_memcpy(dst + done, rep->u.data, n);
        done += (int)n;
        if (n < want) break;
    }
    return done;
}

static int svc_write(void *fh, const void *buf, int len) {
    uint32_t h = (uint32_t)(uintptr_t)fh;
    int cpu = vfs_cpu_index();
    struct SvcMsg *req = &g_rpc_req[cpu];
    struct SvcMsg *rep = &g_rpc_rep[cpu];
    const uint8_t *src = (const uint8_t *)buf;
    int done = 0;

    if (!fh || !buf || len <= 0) return -1;

    while (done < len) {
        uint32_t want = (uint32_t)(len - done);
        if (want > SVC_DATA_BYTES) want = SVC_DATA_BYTES;

        vfs_memzero(req, (uint32_t)sizeof(*req));
        req->op = SVC_OP_WRITE;
        req->handle = h;
        req->arg = want;
        vfs_memcpy(req->u.data, src + done, want);

        int r = vfs_svc_rpc(req, rep);
        if (r < 0) return done > 0 ? done : -1;

        uint32_t n = rep->aux;
        if (n > want) n = want;
        if (n == 0) break;

        done += (int)n;
        if (n < want) break;
    }
    return done;
}

static int svc_seek(void *fh, uint32_t offset) {
    uint32_t h = (uint32_t)(uintptr_t)fh;
    int cpu = vfs_cpu_index();
    struct SvcMsg *req = &g_rpc_req[cpu];
    struct SvcMsg *rep = &g_rpc_rep[cpu];

    if (!fh) return 0;

    vfs_memzero(req, (uint32_t)sizeof(*req));
    req->op = SVC_OP_SEEK;
    req->handle = h;
    req->arg = offset;

    if (vfs_svc_rpc(req, rep) != 0) return 0;
    /* 成功返回 1，不返回偏移。调用方一律用 `if (!seek(...))` 判断成败，
     * 而在偏移 0 处 seek 是写新文件的第一步——返回 0 会被当成失败，
     * 写路径当场退 EIO，连 fsd 的 write 都到不了。
     * 内核后端（slyzfs_seek）本来就返回 1，这里与它对齐。 */
    return 1;
}

static void svc_close(void *fh) {
    uint32_t h = (uint32_t)(uintptr_t)fh;
    int cpu = vfs_cpu_index();
    struct SvcMsg *req = &g_rpc_req[cpu];
    struct SvcMsg *rep = &g_rpc_rep[cpu];

    if (!fh) return;

    vfs_memzero(req, (uint32_t)sizeof(*req));
    req->op = SVC_OP_CLOSE;
    req->handle = h;
    (void)vfs_svc_rpc(req, rep);
}

static int svc_flush(void) {
    int cpu = vfs_cpu_index();
    struct SvcMsg *req = &g_rpc_req[cpu];
    struct SvcMsg *rep = &g_rpc_rep[cpu];

    vfs_memzero(req, (uint32_t)sizeof(*req));
    req->op = SVC_OP_SYNC;

    return vfs_svc_rpc(req, rep) == 0 ? 1 : 0;
}

static const struct VfsBackend g_svc_backend = {
    "fsd",
    svc_stat,
    svc_list,
    svc_mkdir,
    svc_rmdir,
    svc_remove,
    svc_rename,
    svc_create,
    svc_open,
    svc_read,
    svc_write,
    svc_seek,
    svc_close,
    svc_flush
};

/* ============================================================
 * 基础工具（内核禁用 libc，全部手写）
 * ============================================================ */

static void vfs_memcpy(void *dst, const void *src, uint32_t n) {
    uint8_t *d = (uint8_t *)dst;
    const uint8_t *s = (const uint8_t *)src;
    for (uint32_t i = 0; i < n; i++) d[i] = s[i];
}

static void vfs_memzero(void *dst, uint32_t n) {
    uint8_t *d = (uint8_t *)dst;
    for (uint32_t i = 0; i < n; i++) d[i] = 0;
}

static void vfs_strcpy(char *dst, const char *src, uint32_t cap) {
    uint32_t i = 0;
    if (cap == 0) return;
    while (src[i] && i < cap - 1) {
        dst[i] = src[i];
        i++;
    }
    dst[i] = '\0';
}

static uint32_t vfs_hash(const char *s) {
    uint32_t h = 2166136261u;
    while (*s) {
        h ^= (uint32_t)(uint8_t)(*s);
        h *= 16777619u;
        s++;
    }
    return h;
}

/* ============================================================
 * 路径校验
 * ============================================================ */

/* ============================================================
 * 路径规范化
 * ------------------------------------------------------------
 * 文件名由文件系统用长度前缀精确记录，不依赖任何分隔符解析，
 * 所以 '<' '>' '|' ':' 这些字符都可以出现在文件名里。
 *
 * 但 '/' 与 '\' 永远是层级分隔符：这是可读性的底线。指向不存在
 * 的目录时由后端报错，绝不会把 "a/b" 当成一个叫 "a/b" 的文件。
 *
 * 规则：
 *   '/' -> '\'、折叠重复分隔符、丢弃 "." 段与末尾分隔符、
 *   ".." 段直接拒绝、保留盘符与前导分隔符。
 * ============================================================ */

int vfs_path_normalize(const char *in, char *out, int cap) {
    int i = 0;
    int oi = 0;

    if (!in || !out || cap < 2) return 0;

    /* 空路径表示卷根目录。shell 的 cwd 在根处就是空字符串，
     * 必须映射成 "\" 才能交给后端枚举。 */
    if (in[0] == '\0') {
        out[0] = '\\';
        out[1] = '\0';
        return 1;
    }

    /* 盘符原样保留，大小写不转换。 */
    if (((in[0] >= 'A' && in[0] <= 'Z') || (in[0] >= 'a' && in[0] <= 'z'))
        && in[1] == ':') {
        out[oi++] = in[0];
        out[oi++] = ':';
        i = 2;
    }

    /* 前导分隔符只保留一个，后续一律按相对层级处理。 */
    if (in[i] == '\\' || in[i] == '/') {
        if (oi + 1 >= cap) return 0;
        out[oi++] = '\\';
        while (in[i] == '\\' || in[i] == '/') i++;
    }

    while (in[i]) {
        unsigned char c = (unsigned char)in[i];

        if (c < 0x20u || c == 0x7Fu) return 0;

        if (c == '\\' || c == '/') {
            while (in[i] == '\\' || in[i] == '/') i++;
            if (!in[i]) break;
            if (oi + 1 >= cap) return 0;
            out[oi++] = '\\';
            continue;
        }

        /* "." 与 ".." 只在成为完整段时才特殊处理。 */
        if (c == '.' && (in[i + 1] == '\\' || in[i + 1] == '/' || in[i + 1] == '\0')) {
            i += 1;
            while (in[i] == '\\' || in[i] == '/') i++;
            continue;
        }
        if (c == '.' && in[i + 1] == '.' &&
            (in[i + 2] == '\\' || in[i + 2] == '/' || in[i + 2] == '\0')) {
            return 0;
        }

        if (oi + 1 >= cap) return 0;
        out[oi++] = (char)c;
        i++;
    }

    /* 丢弃规范化后残留的末尾分隔符（根路径 "\" 除外）。 */
    if (oi > 1 && out[oi - 1] == '\\') oi--;
    out[oi] = '\0';

    if (oi == 0) return 0;
    if (oi == 2 && out[1] == ':') {
        /* 只有盘符：补一个根分隔符，例如 "C:" -> "C:\" */
        if (cap < 4) return 0;
        out[2] = '\\';
        out[3] = '\0';
    }
    return 1;
}

int vfs_path_ok(const char *path) {
    char norm[VFS_PATH_MAX];

    return vfs_path_normalize(path, norm, (int)sizeof(norm));
}

/* ============================================================
 * 文件对象
 * ============================================================ */

#define VFS_F_READ  1u
#define VFS_F_WRITE 2u

struct VfsFile {
    void    *fh;            /* 后端句柄 */
    uint32_t pos;
    uint32_t size;
    uint32_t flags;
    uint32_t path_id;
    uint32_t version;
    char     path[96];
    uint8_t  used;
};

static struct VfsFile g_files[VFS_MAX_OPEN];

static struct VfsFile *vfs_file_alloc(void) {
    for (int i = 0; i < VFS_MAX_OPEN; i++) {
        if (!g_files[i].used) return &g_files[i];
    }
    return 0;
}

/* 服务后端专用：服务崩溃重启后所有句柄失效（新进程的句柄表是空的）。
 * 用 VFS 保存的规范化路径重新打开，并把位置恢复到原处。
 *
 * "w" 模式打开会截断文件，所以恢复时一律用 "a"（追加不截断）：
 * 真正的位置由随后的 seek 决定。 */
static int vfs_file_reopen(struct VfsFile *f) {
    const char *mode;
    void *nh;

    if (!f || !f->used || !f->path[0]) return 0;
    if (!g_svc_on) return 0;

    mode = (f->flags & VFS_F_WRITE) ? "a" : "r";
    nh = g_backend->open(f->path, mode);
    if (!nh) return 0;

    if (f->pos && !g_backend->seek(nh, f->pos)) {
        g_backend->close(nh);
        return 0;
    }
    if (f->fh) g_backend->close(f->fh);
    f->fh = nh;
    return 1;
}

/* ============================================================
 * 页缓存
 * ============================================================ */

#define VFS_BLOCK        1024u
#define VFS_BLOCK_COUNT  1024u
#define VFS_CACHE_BYTES  (VFS_BLOCK * VFS_BLOCK_COUNT)   /* 1MB */

struct VfsCacheBlock {
    uint32_t path_id;
    uint32_t block_no;
    uint32_t size;      /* 有效字节数；0 表示后端读取失败 */
    uint32_t version;
    uint32_t stamp;     /* LRU 时间戳 */
    uint8_t  used;
};

static struct VfsCacheBlock g_blocks[VFS_BLOCK_COUNT];
static uint8_t *g_cache;
static uint32_t g_stamp;
static uint32_t g_hits;
static uint32_t g_misses;
static uint32_t g_invals;

static int vfs_cache_find(uint32_t path_id, uint32_t block_no, uint32_t version) {
    for (int i = 0; i < (int)VFS_BLOCK_COUNT; i++) {
        if (g_blocks[i].used &&
            g_blocks[i].path_id == path_id &&
            g_blocks[i].block_no == block_no &&
            g_blocks[i].version == version) {
            return i;
        }
    }
    return -1;
}

/* 取一个可用槽：优先空白槽，其次最久未使用的。 */
static int vfs_cache_take(void) {
    int victim = 0;
    uint32_t oldest = 0xFFFFFFFFu;

    for (int i = 0; i < (int)VFS_BLOCK_COUNT; i++) {
        if (!g_blocks[i].used) return i;
        if (g_blocks[i].stamp < oldest) {
            oldest = g_blocks[i].stamp;
            victim = i;
        }
    }
    return victim;
}

void vfs_cache_invalidate_all(void) {
    if (!g_cache) return;

    for (int i = 0; i < (int)VFS_BLOCK_COUNT; i++) {
        g_blocks[i].used = 0;
        g_blocks[i].size = 0;
    }
    g_invals++;
}

void vfs_cache_stats(uint32_t *hits, uint32_t *misses,
                     uint32_t *used_pages, uint32_t *capacity,
                     uint32_t *invalidations) {
    uint32_t used = 0;

    for (int i = 0; i < (int)VFS_BLOCK_COUNT; i++) {
        if (g_blocks[i].used) used++;
    }
    if (hits) *hits = g_hits;
    if (misses) *misses = g_misses;
    if (used_pages) *used_pages = used;
    if (capacity) *capacity = g_cache ? (uint32_t)VFS_BLOCK_COUNT : 0u;
    if (invalidations) *invalidations = g_invals;
}

uint32_t vfs_cached_bytes(void) {
    uint32_t bytes = 0;

    if (!g_cache) return 0;
    for (int i = 0; i < (int)VFS_BLOCK_COUNT; i++) {
        if (g_blocks[i].used) bytes += g_blocks[i].size;
    }
    return bytes;
}

/* ============================================================
 * 初始化
 * ============================================================ */

int vfs_init(void) {
    if (g_ready) return 1;

    vfs_memzero(g_files, (uint32_t)sizeof(g_files));
    vfs_memzero(g_blocks, (uint32_t)sizeof(g_blocks));
    g_stamp = 0;
    g_hits = 0;
    g_misses = 0;
    g_invals = 0;

    g_backend = &g_slyzfs_backend;

    /* 缓存是可选项：堆内存不足时降级为直通，功能不受影响。 */
    g_cache = (uint8_t *)kmalloc_tag(VFS_CACHE_BYTES, "vfs-cache");
    if (g_cache) {
        vfs_strcpy(g_status, "ready (slyzfs + 1MB cache)", (uint32_t)sizeof(g_status));
    } else {
        vfs_strcpy(g_status, "ready (slyzfs, no cache)", (uint32_t)sizeof(g_status));
    }

    g_ready = 1;
    return 1;
}

int vfs_ready(void) {
    return g_ready;
}

const char *vfs_backend_name(void) {
    if (!g_ready) return "uninitialized";
    return g_backend ? g_backend->name : "none";
}

int vfs_mount_service(const char *name) {
    int cpu;
    struct SvcMsg *req;
    struct SvcMsg *rep;
    int n;

    if (!g_ready || !name || !name[0]) return 0;
    if (g_svc_on) return 1;

    /* 先把服务名写进全局，握手请求本身也要用它寻址。 */
    vfs_strcpy(g_svc_name, name, (uint32_t)sizeof(g_svc_name));

    cpu = vfs_cpu_index();
    req = &g_rpc_req[cpu];
    rep = &g_rpc_rep[cpu];

    /* 握手带重试：第一次可能撞上服务还在清零 BSS。请求本身是幂等的
     * PING，重发不会改变服务状态，所以重试是安全的。 */
    n = -1;
    for (int attempt = 0; attempt < 3; attempt++) {
        vfs_memzero(rep, (uint32_t)sizeof(*rep));
        req->magic = SVC_MAGIC;
        req->version = SVC_VERSION;
        req->seq = ++g_svc_seq;
        req->op = SVC_OP_PING;
        g_svc_calls++;
        n = process_service_rpc(g_svc_name, req, (uint32_t)sizeof(*req),
                                rep, (uint32_t)sizeof(*rep),
                                VFS_SVC_HANDSHAKE_MS);
        if (n >= 0 && rep->magic == SVC_MAGIC && rep->seq == req->seq) break;
    }

    /* 握手校验四件事：传输成功、魔数正确、seq 回填一致、服务真的
     * 挂载了卷。只检查前两项会让一个 mount 失败的 fsd 顶替内核
     * 后端，之后所有文件操作都返回 EIO，系统看起来像"文件全丢了"。 */
    if (n < 0 || rep->magic != SVC_MAGIC || rep->seq != req->seq ||
        rep->status < 0 || rep->aux2 != 1) {
        g_svc_failures++;
        printk("[VFS] fsd ping n=%d magic=0x%x status=%d aux=%u mounted=%u\n",
               n, (unsigned int)rep->magic, (int)rep->status,
               (unsigned int)rep->aux, (unsigned int)rep->aux2);
        vfs_strcpy(g_status, "kernel backend (svc handshake failed)",
                   (uint32_t)sizeof(g_status));
        return 0;
    }

    /* 第二次确认：真实走一次根目录 STAT。SlyzFS 模块的路径参数按
     * 32 位指针 ABI 处理，把高地址用户指针传进去会被截断成空路径，
     * 表现为"卷挂载成功但所有路径都找不到"。这条探测能把这种
     * 半可用状态挡在切换之前，避免把系统切到一个读不到文件的
     * 服务后端上。 */
    vfs_memzero(req, (uint32_t)sizeof(*req));
    vfs_memzero(rep, (uint32_t)sizeof(*rep));
    req->magic = SVC_MAGIC;
    req->version = SVC_VERSION;
    req->seq = ++g_svc_seq;
    req->op = SVC_OP_STAT;
    vfs_strcpy(req->u.p.path, "\\", SVC_PATH_MAX);

    n = process_service_rpc(g_svc_name, req, (uint32_t)sizeof(*req),
                            rep, (uint32_t)sizeof(*rep), 3000);
    if (n < 0 || rep->magic != SVC_MAGIC || rep->seq != req->seq ||
        rep->status < 0) {
        g_svc_failures++;
        printk("[VFS] fsd stat probe failed (n=%d status=%d)\n",
               n, (int)rep->status);
        vfs_strcpy(g_status, "kernel backend (svc path probe failed)",
                   (uint32_t)sizeof(g_status));
        return 0;
    }

    g_svc_on = 1;
    g_backend = &g_svc_backend;
    vfs_cache_invalidate_all();
    vfs_strcpy(g_status, "ready (fsd service + 1MB cache)",
               (uint32_t)sizeof(g_status));
    return 1;
}

const char *vfs_status(void) {
    if (g_status[0] == '\0') return "uninitialized";
    return g_status;
}

/* ============================================================
 * 元数据与管理
 * ============================================================ */

int vfs_stat(const char *path, struct VfsStat *out) {
    char norm[VFS_PATH_MAX];

    if (!g_ready || !path || !out) return 0;
    if (!vfs_path_normalize(path, norm, (int)sizeof(norm))) return 0;
    return g_backend->stat(norm, out);
}

int vfs_list(const char *path, struct VfsDirEntry *out, int max) {
    char norm[VFS_PATH_MAX];

    if (!g_ready || !out || max <= 0) return -1;
    if (!vfs_path_normalize(path, norm, (int)sizeof(norm))) return -1;
    return g_backend->list(norm, out, max);
}

/* 所有会改变文件系统内容的操作都让缓存整份失效。
 * 桥接层被绕过直接调用时也会回调这里（见 slyzfs2_bridge.c）。 */
int vfs_mkdir(const char *path) {
    char norm[VFS_PATH_MAX];
    int r;

    if (!g_ready || !vfs_path_normalize(path, norm, (int)sizeof(norm))) return 0;
    r = g_backend->mkdir(norm);
    if (r) vfs_cache_invalidate_all();
    return r;
}

int vfs_rmdir(const char *path) {
    char norm[VFS_PATH_MAX];
    int r;

    if (!g_ready || !vfs_path_normalize(path, norm, (int)sizeof(norm))) return 0;
    r = g_backend->rmdir(norm);
    if (r) vfs_cache_invalidate_all();
    return r;
}

int vfs_remove(const char *path) {
    char norm[VFS_PATH_MAX];
    int r;

    if (!g_ready || !vfs_path_normalize(path, norm, (int)sizeof(norm))) return 0;
    r = g_backend->remove(norm);
    if (r) vfs_cache_invalidate_all();
    return r;
}

int vfs_rename(const char *old_path, const char *new_path) {
    char a[VFS_PATH_MAX];
    char b[VFS_PATH_MAX];
    int r;

    if (!g_ready) return 0;
    if (!vfs_path_normalize(old_path, a, (int)sizeof(a))) return 0;
    if (!vfs_path_normalize(new_path, b, (int)sizeof(b))) return 0;

    r = g_backend->rename(a, b);
    if (r) vfs_cache_invalidate_all();
    return r;
}

int vfs_create(const char *path) {
    char norm[VFS_PATH_MAX];
    int r;

    if (!g_ready || !vfs_path_normalize(path, norm, (int)sizeof(norm))) return 0;
    r = g_backend->create(norm);
    if (r) vfs_cache_invalidate_all();
    return r;
}

/* ============================================================
 * 打开 / 读取 / 写入 / 关闭
 * ============================================================ */

void *vfs_open(const char *path, const char *mode) {
    char norm[VFS_PATH_MAX];
    struct VfsFile *f;
    struct VfsStat st;
    void *bh;
    int write_mode;

    if (!g_ready || !path || !mode) return 0;
    if (!vfs_path_normalize(path, norm, (int)sizeof(norm))) return 0;

    write_mode = (mode[0] == 'w' || mode[0] == 'a');

    f = vfs_file_alloc();
    if (!f) return 0;

    bh = g_backend->open(norm, mode);
    if (!bh) return 0;

    vfs_memzero(f, (uint32_t)sizeof(*f));
    f->fh = bh;
    f->pos = 0;
    f->size = 0;
    f->version = 0;
    f->flags = write_mode ? VFS_F_WRITE : VFS_F_READ;
    vfs_strcpy(f->path, norm, (uint32_t)sizeof(f->path));
    f->path_id = vfs_hash(norm);

    if (g_backend->stat(norm, &st)) {
        f->size = st.size;
        f->version = st.mtime;
    }

    /* "w" 是截断写入：旧大小不能参与追加定位。
     * "a" 是追加写入：把偏移对齐到文件末尾，保证 vfs_write 的
     * seek(pos) 落在末尾而不是从头覆盖。 */
    if (mode[0] == 'w') {
        f->size = 0;
    } else if (mode[0] == 'a' && f->size > 0) {
        f->pos = f->size;
    }

    f->used = 1;

    /* 写模式打开会截断文件：旧缓存必须立刻作废。 */
    if (write_mode) vfs_cache_invalidate_all();

    return f;
}

int vfs_read(void *fh, void *buf, int len) {
    struct VfsFile *f = (struct VfsFile *)fh;
    uint8_t *dst = (uint8_t *)buf;
    int done = 0;

    if (!g_ready || !f || !f->used || !buf || len <= 0) return -1;
    if (!(f->flags & VFS_F_READ)) return -1;

    while (done < len) {
        uint32_t block_no;
        uint32_t offset;
        uint32_t want;
        int idx = -1;

        if (f->size != 0 && f->pos >= f->size) break;

        block_no = f->pos / VFS_BLOCK;
        offset = f->pos % VFS_BLOCK;
        want = (uint32_t)(len - done);

        if (g_cache) {
            idx = vfs_cache_find(f->path_id, block_no, f->version);
            if (idx >= 0) {
                g_hits++;
                g_blocks[idx].stamp = ++g_stamp;
            }
        }

        if (idx < 0 && g_cache) {
            uint32_t chunk = VFS_BLOCK;
            if (f->size != 0) {
                uint32_t base = block_no * VFS_BLOCK;
                if (base >= f->size) break;
                if (chunk > f->size - base) chunk = f->size - base;
            }

            idx = vfs_cache_take();
            g_blocks[idx].path_id = f->path_id;
            g_blocks[idx].block_no = block_no;
            g_blocks[idx].version = f->version;
            g_blocks[idx].size = 0;
            g_blocks[idx].stamp = ++g_stamp;
            g_blocks[idx].used = 1;

            /* 直接读进缓存槽，不经过内核栈缓冲。 */
            if (!g_backend->seek(f->fh, block_no * VFS_BLOCK) &&
                vfs_file_reopen(f)) {
                (void)g_backend->seek(f->fh, block_no * VFS_BLOCK);
            }
            {
                int got = g_backend->read(f->fh,
                                          g_cache + (uint32_t)idx * VFS_BLOCK,
                                          (int)chunk);
                if (got < 0 && vfs_file_reopen(f) &&
                    g_backend->seek(f->fh, block_no * VFS_BLOCK)) {
                    got = g_backend->read(f->fh,
                                          g_cache + (uint32_t)idx * VFS_BLOCK,
                                          (int)chunk);
                }
                if (got > 0) g_blocks[idx].size = (uint32_t)got;
            }
            g_misses++;
        }

        if (idx >= 0 && g_blocks[idx].size > offset) {
            uint32_t avail = g_blocks[idx].size - offset;
            uint32_t n = (want < avail) ? want : avail;
            vfs_memcpy(dst + done,
                       g_cache + (uint32_t)idx * VFS_BLOCK + offset, n);
            done += (int)n;
            f->pos += n;
            continue;
        }

        /* 无缓存，或该块后端读取失败：退化为直读。 */
        {
            int got;
            if (!g_backend->seek(f->fh, f->pos) && vfs_file_reopen(f)) {
                (void)g_backend->seek(f->fh, f->pos);
            }
            got = g_backend->read(f->fh, dst + done, (int)want);
            if (got < 0 && vfs_file_reopen(f) &&
                g_backend->seek(f->fh, f->pos)) {
                got = g_backend->read(f->fh, dst + done, (int)want);
            }
            if (got <= 0) break;
            done += got;
            f->pos += (uint32_t)got;
            if ((uint32_t)got < want) break;
        }
    }

    return done;
}

int vfs_write(void *fh, const void *buf, int len) {
    struct VfsFile *f = (struct VfsFile *)fh;
    int n;

    if (!g_ready || !f || !f->used || !buf || len <= 0) return -1;
    if (!(f->flags & VFS_F_WRITE)) return -1;

    if (!g_backend->seek(f->fh, f->pos) && !vfs_file_reopen(f)) return -1;
    if (!g_backend->seek(f->fh, f->pos)) return -1;
    n = g_backend->write(f->fh, buf, len);
    if (n < 0 && vfs_file_reopen(f) && g_backend->seek(f->fh, f->pos)) {
        n = g_backend->write(f->fh, buf, len);
    }
    if (n < 0) return -1;

    f->pos += (uint32_t)n;
    if (f->pos > f->size) f->size = f->pos;

    /* 内容变了，整份缓存作废；下次读会重新填充。 */
    vfs_cache_invalidate_all();
    return n;
}

int vfs_seek(void *fh, uint32_t offset) {
    struct VfsFile *f = (struct VfsFile *)fh;

    if (!g_ready || !f || !f->used) return -1;
    f->pos = offset;
    return (int)offset;
}

void vfs_close(void *fh) {
    struct VfsFile *f = (struct VfsFile *)fh;

    if (!g_ready || !f || !f->used) return;
    if (f->fh) g_backend->close(f->fh);
    f->fh = 0;
    f->used = 0;
}

/* ============================================================
 * 缓存自测
 * ------------------------------------------------------------
 * 断言两件事：
 *   1. 同一个文件第二次读取必须命中缓存（hits 严格增加）；
 *   2. 命中返回的内容与第一次逐字节一致。
 * 直接调用 VFS 接口，不经过 syscall，便于在 shell 里一条命令验证。
 * ============================================================ */

int vfs_selftest(void) {
    static const char probe_path[] = "etc\\version";
    char first[32];
    char second[32];
    uint32_t h0 = 0, m0 = 0, u0 = 0, c0 = 0, i0 = 0;
    uint32_t h1 = 0, m1 = 0, u1 = 0, c1 = 0, i1 = 0;
    int n1, n2;
    int pass = 1;
    void *f;

    if (!g_ready) {
        printk("vfs: not initialized\n");
        return 0;
    }
    if (!g_cache) {
        printk("vfs: cache unavailable (direct mode)\n");
        return 0;
    }

    vfs_cache_stats(&h0, &m0, &u0, &c0, &i0);

    f = vfs_open(probe_path, "r");
    if (!f) {
        printk("vfs: cannot open %s\n", probe_path);
        return 0;
    }

    n1 = vfs_read(f, first, 16);
    if (n1 <= 0) pass = 0;

    vfs_seek(f, 0);
    n2 = vfs_read(f, second, 16);
    if (n2 != n1) pass = 0;

    for (int i = 0; i < n1 && i < n2; i++) {
        if (first[i] != second[i]) pass = 0;
    }

    vfs_close(f);

    vfs_cache_stats(&h1, &m1, &u1, &c1, &i1);
    if (h1 <= h0) pass = 0;

    printk("vfs: %s read twice (%d bytes), hits %u -> %u, merged=%s\n",
           probe_path, n1,
           (unsigned int)h0, (unsigned int)h1,
           pass ? "yes" : "no");
    printk("vfs cache selftest: %s\n", pass ? "PASS" : "FAIL");
    return pass;
}
