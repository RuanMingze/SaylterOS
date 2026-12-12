/* ============================================================
 * vfs.h - 虚拟文件系统抽象层
 * ------------------------------------------------------------
 * 目的：把「谁在提供文件系统」与「谁在使用文件系统」拆开。
 *
 * 现在的调用点（shell / gui / pe / auth / syscall）直接调用
 * slyzfs_* 桥接函数，换后端就要改所有调用点。VFS 层插入一层
 * 稳定接口后，上层只认 vfs_open/read/write，后端可以是：
 *   - 内核里的 SlyzFS 桥接（当前）
 *   - 未来的 ring3 文件系统服务（IPC 转发）
 *   - 内存文件系统 / 只读镜像
 *
 * 设计参考 NTFS 的分层：I/O Manager 只认 IRP 接口，文件系统驱动
 * 注册自己的处理函数。这里对应的是 VfsBackend 函数表。
 *
 * 页缓存：
 *   按 (路径, 页号) 缓存文件内容，容量 2MB（512 × 4KB），
 *   内存来自 kmalloc，分配失败时自动降级为无缓存直通，不影响功能。
 *   一致性策略：任何写入路径（VFS 自己的 vfs_write 或绕过 VFS 的
 *   桥接层写入）都会让整份缓存失效。写操作远少于读操作，全量失效
 *   比维护逐页版本号更不容易出错。
 * ============================================================ */

#ifndef VFS_H
#define VFS_H

#include <stdint.h>

/* 与 saylter_syscall.h 保持一致的类型码 */
#define VFS_TYPE_FILE 1u
#define VFS_TYPE_DIR  2u

struct VfsStat {
    uint32_t size;
    uint32_t mode;
    uint32_t type;
    uint32_t mtime;
    char     name[64];
};

struct VfsDirEntry {
    uint32_t type;
    uint32_t size;
    uint32_t mtime;
    uint32_t mode;
    uint32_t uid;
    uint32_t gid;
    char     name[96];
};

/* 最大同时打开文件数（内核侧，所有进程共享的后端句柄池）。 */
#define VFS_MAX_OPEN 48

/* 规范化后的路径上限（含结尾 NUL）。 */
#define VFS_PATH_MAX 128

/* 初始化：注册当前后端、分配页缓存。失败仍返回 0，
 * 但 vfs_ready() 为假时所有接口直接返回失败。 */
int  vfs_init(void);
int  vfs_ready(void);
const char *vfs_status(void);

/* ============================================================
 * 后端切换（Track 01：文件系统服务化）
 * ------------------------------------------------------------
 * 默认后端是内核内的 SlyzFS 桥接；启动完成后由 kernel.c 调用
 * vfs_mount_service("fsd") 把后端换成 ring3 文件系统服务。
 *
 * 切换是不可逆的：两个后端各自持有 FAT 缓存，混用会让其中一个
 * 基于过期元数据做簇分配，直接损坏卷。因此握手失败时保持内核
 * 后端不变（系统仍然可用），一旦切换成功就不再回退，服务崩溃
 * 期间文件操作返回失败，由守护进程重启后继续。
 *
 * 返回 1 = 已切到服务后端，0 = 握手失败（保持内核后端）。
 * ============================================================ */
int vfs_mount_service(const char *name);
const char *vfs_backend_name(void);

/* 路径校验：拒绝控制字符、超长与任何 ".." 独立段。
 * 返回 1 = 合法。syscall 层复用它，避免两份规则漂移。 */
int vfs_path_ok(const char *path);

/* 路径规范化：
 *   - '/' 与 '\' 都表示目录层级，统一写成 '\'；
 *   - 折叠重复分隔符、丢弃 "." 段与末尾分隔符；
 *   - ".." 段直接拒绝（返回 0），不做目录穿越；
 *   - 保留盘符（C:）与前导分隔符；
 *   - 文件名里的其它字符（含 '<' '>' '|'）原样保留：SlyzFS 用
 *     name_len + name[256] 精确记录，不靠分隔符解析文件名。
 * 返回 1 = 成功，规范化结果写入 out。 */
int vfs_path_normalize(const char *in, char *out, int cap);

/* 元数据 */
int vfs_stat(const char *path, struct VfsStat *out);
int vfs_list(const char *path, struct VfsDirEntry *out, int max);

/* 目录与文件管理 */
int vfs_mkdir(const char *path);
int vfs_rmdir(const char *path);
int vfs_remove(const char *path);
int vfs_rename(const char *old_path, const char *new_path);
int vfs_create(const char *path);

/* 文件读写。句柄是 VFS 自己的对象，不是后端句柄。 */
void *vfs_open(const char *path, const char *mode);
int   vfs_read(void *fh, void *buf, int len);
int   vfs_write(void *fh, const void *buf, int len);
int   vfs_seek(void *fh, uint32_t offset);
void  vfs_close(void *fh);

/* 缓存管理 */
void vfs_cache_invalidate_all(void);
void vfs_cache_stats(uint32_t *hits, uint32_t *misses,
                     uint32_t *used_pages, uint32_t *capacity,
                     uint32_t *invalidations);
uint32_t vfs_cached_bytes(void);

/* 缓存自测：同一个文件连读两次，第二次必须命中且内容一致。
 * 返回 1 = 通过。 */
int vfs_selftest(void);

#endif /* VFS_H */
