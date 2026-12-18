/* ============================================================
 * slys_module.cpp - 加载并驱动 SlyzFS v2 的 .slys 裸机模块
 * ------------------------------------------------------------
 * 这个文件是整个宿主工具里最容易踩坑的一处，坑只有一个：
 * **调用约定**。
 *
 * slyz3c --baremetal 生成的代码遵循 System V AMD64 ABI：参数在
 * rdi / rsi / rdx / rcx / r8，返回值在 rax。Windows 默认是
 * Microsoft x64 ABI（rcx / rdx / r8 / r9），两者寄存器不同。
 * 直接互相调用，表现为"模块跑飞"或"参数全变垃圾"。
 *
 * MinGW GCC 支持 __attribute__((sysv_abi))，用它给每个跨边界函数
 * 打标记，GCC 会自动插寄存器搬运。必须打标记的有三处：
 *   1. 我们塞进 SlysFsApi 的回调（模块会直接 jmp 过去）；
 *   2. 模块入口 slyzfs_start(api)；
 *   3. 入口返回的 SlysFsCall。
 *
 * 少任何一处都会得到一个"看起来加载成功、一调用就崩"的假象。
 * ============================================================ */

#include "slys_module.h"

#include "slyzhost.h"

/* 权威 ABI 定义来自仓库头文件，这里只做布局校验，不重复实现语义。 */
#include "slysfs.h"

#include <cstddef>
#include <cstdio>
#include <cstring>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#endif

namespace slyzhost {

/* ============================================================
 * SysV ABI 函数指针类型
 * ============================================================ */

typedef int      (* __attribute__((sysv_abi)) SvDiskRead)(uint32_t lba, void* buf);
typedef int      (* __attribute__((sysv_abi)) SvDiskWrite)(uint32_t lba, const void* buf);
typedef uint32_t (* __attribute__((sysv_abi)) SvTotalSectors)(void);
typedef void     (* __attribute__((sysv_abi)) SvLog)(const char* text);
typedef int      (* __attribute__((sysv_abi)) SvFlush)(void);

typedef void*    (* __attribute__((sysv_abi)) SvEntry)(const void* api);
typedef int64_t  (* __attribute__((sysv_abi)) SvCall)(int64_t op, int64_t a, int64_t b,
                                                      int64_t c, int64_t d);

/* 与 SlysFsApi 逐字段等价的宿主版本，区别只在函数指针带了 SysV 标记。 */
struct HostFsApi {
    uint32_t       version;
    uint32_t       reserved;
    SvDiskRead     disk_read;
    SvDiskWrite    disk_write;
    SvTotalSectors total_sectors;
    SvLog          log;
    SvFlush        flush;
};

static_assert(sizeof(HostFsApi) == sizeof(SlysFsApi),
              "HostFsApi 必须与 slysfs.h 的 SlysFsApi 同尺寸");
static_assert(offsetof(HostFsApi, disk_read) == offsetof(SlysFsApi, disk_read),
              "disk_read 偏移必须与 ABI 一致");
static_assert(offsetof(HostFsApi, disk_write) == offsetof(SlysFsApi, disk_write),
              "disk_write 偏移必须与 ABI 一致");
static_assert(offsetof(HostFsApi, total_sectors) == offsetof(SlysFsApi, total_sectors),
              "total_sectors 偏移必须与 ABI 一致");
static_assert(offsetof(HostFsApi, log) == offsetof(SlysFsApi, log),
              "log 偏移必须与 ABI 一致");
static_assert(offsetof(HostFsApi, flush) == offsetof(SlysFsApi, flush),
              "flush 偏移必须与 ABI 一致");
static_assert(sizeof(SlysDirEntry) == SLYS_DIRENTRY_SIZE,
              "SlysDirEntry 尺寸必须与 SLYS_DIRENTRY_SIZE 一致");

/* ============================================================
 * 模块日志开关
 * ============================================================ */

static bool g_module_log = false;

void set_module_log(bool on) {
    g_module_log = on;
}

/* ============================================================
 * 提供给模块的回调（全部 SysV ABI）
 * ------------------------------------------------------------
 * 模块的 __bm_dread 是直接 jmp 到 api->disk_read 的，所以这些函数
 * 必须自己就能按 SysV 约定被调用，中间不能再插一层转换。
 * ============================================================ */

namespace {

int __attribute__((sysv_abi)) host_disk_read(uint32_t lba, void* buf) {
    return disk_read_sector(lba, buf) ? 1 : 0;
}

int __attribute__((sysv_abi)) host_disk_write(uint32_t lba, const void* buf) {
    return disk_write_sector(lba, buf) ? 1 : 0;
}

uint32_t __attribute__((sysv_abi)) host_total_sectors(void) {
    return disk_total_sectors();
}

void __attribute__((sysv_abi)) host_log(const char* text) {
    if (!g_module_log || !text) return;
    std::fprintf(stderr, "[slyzfs] %s\n", text);
    std::fflush(stderr);
}

int __attribute__((sysv_abi)) host_flush(void) {
    disk_flush();
    return 1;
}

/* 模块在入口里保存 api 指针，之后所有回调都通过它转发。
 * 因此这张表必须活到模块卸载为止，不能是栈上的临时对象。 */
HostFsApi g_api;

/* ---- 头部字段读取 ---- */

uint16_t rd16(const uint8_t* p) {
    return (uint16_t)(p[0] | ((uint16_t)p[1] << 8));
}

uint32_t rd32(const uint8_t* p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

/* mkslys 与 src/kernel/slys.c 用的是同一个 FNV-1a（无符号 32 位）。 */
uint32_t fnv1a(const uint8_t* p, size_t n) {
    uint32_t h = 2166136261u;
    for (size_t i = 0; i < n; i++) {
        h ^= (uint32_t)p[i];
        h *= 16777619u;
    }
    return h;
}

SlysDirEntry to_dirent(const uint8_t* raw) {
    SlysDirEntry de;
    std::memcpy(&de, raw, sizeof(de));
    return de;
}

FsEntry convert_entry(const SlysDirEntry& de) {
    FsEntry e;
    e.type = de.type;
    e.flags = de.flags;

    size_t len = de.name_len;
    if (len > sizeof(de.name)) len = sizeof(de.name);
    e.name.assign(de.name, len);

    e.size = de.size;
    e.start_lba = de.start_lba;
    e.created = de.created_ts;
    e.modified = de.modified_ts;
    e.mode = de.mode;
    e.uid = de.uid;
    e.gid = de.gid;
    return e;
}

} /* namespace */

/* ============================================================
 * 盘符
 * ============================================================ */

int parse_drive(const std::string& text, bool* ok) {
    if (ok) *ok = false;
    if (text.empty()) return 0;

    char c = text[0];
    if (c >= '0' && c <= '9') {
        int d = c - '0';
        if (d >= 0 && d < kDriveCount) {
            if (ok) *ok = true;
            return d;
        }
        return 0;
    }

    char up = (c >= 'a' && c <= 'z') ? (char)(c - 'a' + 'A') : c;
    int drive = -1;
    if (up == 'C') drive = 0;
    else if (up == 'R') drive = 1;
    else if (up == 'D') drive = 2;

    if (drive >= 0 && ok) *ok = true;
    return drive < 0 ? 0 : drive;
}

const char* drive_letter(int drive) {
    switch (drive) {
    case 0: return "C";
    case 1: return "R";
    case 2: return "D";
    default: return "?";
    }
}

const char* drive_role(int drive) {
    switch (drive) {
    case 0: return "SYSTEM";
    case 1: return "RECOVERY";
    case 2: return "DATA";
    default: return "UNKNOWN";
    }
}

/* ============================================================
 * 生命周期
 * ============================================================ */

SlysFsModule::~SlysFsModule() {
    unload();
}

bool SlysFsModule::load(const std::string& path, std::string* err) {
    unload();

    std::string raw;
    if (!read_file_all(path, &raw, err)) return false;

    if (raw.size() < 64) {
        if (err) *err = "模块文件不足 64 字节，不可能是 .slys：" + path;
        return false;
    }

    const uint8_t* head = reinterpret_cast<const uint8_t*>(raw.data());
    if (std::memcmp(head, "SLYSDRV", 7) != 0 || head[7] != 0) {
        if (err) *err = "模块头部魔数不是 SLYSDRV，确认给的是 slyzfs2.slys：" + path;
        return false;
    }

    uint16_t version = rd16(head + 8);
    uint16_t header_size = rd16(head + 10);
    uint32_t load_addr = rd32(head + 12);
    uint32_t image_size = rd32(head + 16);
    uint32_t bss_size = rd32(head + 20);
    uint32_t entry_off = rd32(head + 24);
    uint32_t checksum = rd32(head + 32);

    if (version != 1 || header_size != 64) {
        if (err) *err = "模块头部版本不受支持（只认 v1 / 64 字节头）";
        return false;
    }
    if (image_size == 0 || image_size > 4u * 1024u * 1024u) {
        if (err) *err = "模块镜像尺寸异常";
        return false;
    }
    if (bss_size > 64u * 1024u * 1024u) {
        if (err) *err = "模块 BSS 超过 64MB，拒绝分配";
        return false;
    }
    if (entry_off >= image_size) {
        if (err) *err = "模块入口偏移越界";
        return false;
    }
    if (raw.size() < (size_t)64 + image_size) {
        if (err) *err = "模块文件被截断：头部声明 " + std::to_string(image_size) +
                        " 字节镜像，实际只有 " +
                        std::to_string(raw.size() > 64 ? raw.size() - 64 : 0) + " 字节";
        return false;
    }

    const uint8_t* image = head + 64;
    if (fnv1a(image, image_size) != checksum) {
        if (err) *err = "模块校验和不匹配，文件可能损坏";
        return false;
    }

#ifndef _WIN32
    if (err) *err = "宿主模块加载只支持 Windows（需要执行 x86-64 裸机代码）";
    return false;
#else
    /* 模块的堆在 BSS 里，而 BSS 紧跟在镜像之后，所以必须一次申请
     * 「镜像 + BSS」连续内存，并且必须落在头部声明的 load_addr：
     * 生成代码里有按该基址算出来的相对位移，换地址就会指错地方。 */
    size_t total = (size_t)image_size + (size_t)bss_size;
    void* mem = VirtualAlloc(reinterpret_cast<void*>((uintptr_t)load_addr), total,
                             MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE);
    if (!mem) {
        DWORD code = GetLastError();
        char buf[320];
        std::snprintf(buf, sizeof(buf),
                      "无法在 0x%08X 申请 %llu 字节可执行内存（Windows 错误码 %lu）。"
                      "该地址可能已被别的程序占用；关掉占用者后重试。",
                      load_addr, (unsigned long long)total, (unsigned long)code);
        if (err) *err = buf;
        return false;
    }

    std::memcpy(mem, image, image_size);
    std::memset(reinterpret_cast<uint8_t*>(mem) + image_size, 0, bss_size);

    g_api.version = SLYSFS_ABI;
    g_api.reserved = 0;
    g_api.disk_read = host_disk_read;
    g_api.disk_write = host_disk_write;
    g_api.total_sectors = host_total_sectors;
    g_api.log = host_log;
    g_api.flush = host_flush;

    SvEntry entry = reinterpret_cast<SvEntry>(reinterpret_cast<uint8_t*>(mem) + entry_off);
    SvCall call_fn = reinterpret_cast<SvCall>(entry(&g_api));

    if (!call_fn) {
        VirtualFree(mem, 0, MEM_RELEASE);
        if (err) *err = "模块入口没有返回调用表（返回了空指针）";
        return false;
    }

    memory_ = reinterpret_cast<uint8_t*>(mem);
    memory_size_ = total;
    call_ptr_ = reinterpret_cast<void*>(call_fn);
    path_ = path;
    return true;
#endif
}

void SlysFsModule::unload() {
    if (call_ptr_) {
        /* 卸载前必须把日志提交掉：SlyzFS v2 是带日志的文件系统，
         * 内存里的脏页只有 FLUSH 之后才落到最终位置。 */
        call(SFS_OP_FLUSH, 0, 0, 0, 0);
    }

#ifdef _WIN32
    if (memory_) {
        VirtualFree(memory_, 0, MEM_RELEASE);
    }
#endif

    memory_ = nullptr;
    memory_size_ = 0;
    call_ptr_ = nullptr;
    path_.clear();
}

int64_t SlysFsModule::call(int64_t op, int64_t a, int64_t b, int64_t c, int64_t d) const {
    if (!call_ptr_) return 0;
    SvCall fn = reinterpret_cast<SvCall>(call_ptr_);
    return fn(op, a, b, c, d);
}

/* ============================================================
 * 卷
 * ============================================================ */

int SlysFsModule::mount_all(std::string* err) {
    if (!ready()) {
        if (err) *err = "模块尚未加载";
        return 0;
    }

    int64_t mask = call(SFS_OP_MOUNT_ALL, 0, 0, 0, 0);
    int count = 0;
    for (int i = 0; i < kDriveCount; i++) {
        if (mask & (int64_t)(1 << i)) count++;
    }

    if (count == 0 && err) {
        *err = "没有可挂载的卷。这个镜像大概还没格式化过——"
               "先用 fs format 建分区表，或者确认给的是 SaylterOS 的系统盘镜像。";
    }
    return count;
}

bool SlysFsModule::format_disk(std::string* err) {
    if (!ready()) {
        if (err) *err = "模块尚未加载";
        return false;
    }
    if (!disk_is_writable()) {
        if (err) *err = "当前卷以只读方式打开，拒绝格式化";
        return false;
    }

    int64_t rc = call(SFS_OP_FORMAT_DISK, 0, 0, 0, 0);
    if (rc == 0) {
        if (err) {
            *err = "整盘格式化失败。最常见原因是镜像容量不足："
                   "SlyzFS v2 的卷头 + 4MB 环形日志 + 三卷 MFT 至少需要约 32MB。"
                   "其次是镜像已被别的进程占用，或磁盘写入被拒绝。";
        }
        return false;
    }

    disk_flush();

    int mounted = mount_all(NULL);
    if (mounted == 0) {
        if (err) *err = "格式化完成但一个卷也没挂上，镜像可能不可用";
        return false;
    }
    return true;
}

bool SlysFsModule::volume_info(int drive, VolumeInfo* out) const {
    if (!ready() || !out) return false;
    if (drive < 0 || drive >= kDriveCount) return false;

    /* 先调用再读缓冲。别写成 printf(..., call(...), raw[0])：
     * C 的参数求值顺序未定义，GCC 会先把 raw[0] 取成 0。 */
    uint32_t raw[4] = {0, 0, 0, 0};
    int64_t rc = call(SFS_OP_VOLUME_INFO, drive, (int64_t)(uintptr_t)raw, 0, 0);
    if (rc == 0) {
        *out = VolumeInfo();
        return false;
    }

    out->mounted = true;
    out->base_lba = raw[0];
    out->sectors = raw[1];
    out->clusters = raw[2];
    out->cluster_sectors = raw[3];
    return true;
}

bool SlysFsModule::usage(int drive, uint32_t* total_clusters, uint32_t* used_clusters,
                         uint32_t* cluster_bytes) const {
    if (!ready()) return false;
    if (drive < 0 || drive >= kDriveCount) return false;

    uint32_t raw[3] = {0, 0, 0};
    int64_t rc = call(SFS_OP_USAGE, drive, (int64_t)(uintptr_t)raw, 0, 0);
    if (rc == 0) return false;

    if (total_clusters) *total_clusters = raw[0];
    if (used_clusters) *used_clusters = raw[1];
    if (cluster_bytes) *cluster_bytes = raw[2];
    return true;
}

/* ============================================================
 * 目录
 * ============================================================ */

int SlysFsModule::list(int drive, const std::string& path, std::vector<FsEntry>* out) const {
    if (!ready() || !out) return -1;
    if (drive < 0 || drive >= kDriveCount) return -1;

    /* SFS_OP_LIST 没有分页参数，只能一次给足缓冲。
     * 目录是 4KB 有序索引块链，一块约 250 条，这里留到 8192 条
     * （约 2.2MB），足够覆盖任何正常目录。 */
    const int kMaxEntries = 8192;
    int want = 256;
    int64_t got = 0;
    std::vector<uint8_t> buf;

    for (;;) {
        buf.assign((size_t)want * SLYS_DIRENTRY_SIZE, 0);
        got = call(SFS_OP_LIST, drive, (int64_t)(uintptr_t)path.c_str(),
                   (int64_t)(uintptr_t)buf.data(), want);
        if (got < 0) return -1;
        if (got < want) break;
        if (want >= kMaxEntries) break;
        want = (want * 2 > kMaxEntries) ? kMaxEntries : want * 2;
    }

    out->clear();
    out->reserve((size_t)got);
    for (int64_t i = 0; i < got; i++) {
        SlysDirEntry de = to_dirent(buf.data() + (size_t)i * SLYS_DIRENTRY_SIZE);
        out->push_back(convert_entry(de));
    }
    return (int)got;
}

bool SlysFsModule::stat(int drive, const std::string& path, FsEntry* out) const {
    if (!ready() || !out) return false;
    if (drive < 0 || drive >= kDriveCount) return false;

    uint8_t raw[SLYS_DIRENTRY_SIZE];
    std::memset(raw, 0, sizeof(raw));

    int64_t rc = call(SFS_OP_STAT, drive, (int64_t)(uintptr_t)path.c_str(),
                      (int64_t)(uintptr_t)raw, 0);
    if (rc == 0) return false;

    *out = convert_entry(to_dirent(raw));
    return true;
}

bool SlysFsModule::mkdir(int drive, const std::string& path) const {
    if (!ready()) return false;
    return call(SFS_OP_MKDIR, drive, (int64_t)(uintptr_t)path.c_str(), 0, 0) != 0;
}

bool SlysFsModule::rmdir(int drive, const std::string& path) const {
    if (!ready()) return false;
    return call(SFS_OP_RMDIR, drive, (int64_t)(uintptr_t)path.c_str(), 0, 0) != 0;
}

bool SlysFsModule::remove(int drive, const std::string& path) const {
    if (!ready()) return false;
    return call(SFS_OP_REMOVE, drive, (int64_t)(uintptr_t)path.c_str(), 0, 0) != 0;
}

bool SlysFsModule::rename(int drive, const std::string& from, const std::string& to) const {
    if (!ready()) return false;
    return call(SFS_OP_RENAME, drive, (int64_t)(uintptr_t)from.c_str(),
                (int64_t)(uintptr_t)to.c_str(), 0) != 0;
}

/* ============================================================
 * 文件句柄
 * ============================================================ */

int64_t SlysFsModule::open(int drive, const std::string& path, int mode) const {
    if (!ready()) return 0;
    return call(SFS_OP_OPEN, drive, (int64_t)(uintptr_t)path.c_str(), mode, 0);
}

int64_t SlysFsModule::read(int64_t handle, void* buf, uint32_t len) const {
    if (!ready() || handle <= 0 || !buf) return -1;
    return call(SFS_OP_READ, handle, (int64_t)(uintptr_t)buf, len, 0);
}

int64_t SlysFsModule::write(int64_t handle, const void* buf, uint32_t len) const {
    if (!ready() || handle <= 0 || !buf) return -1;
    return call(SFS_OP_WRITE, handle, (int64_t)(uintptr_t)buf, len, 0);
}

bool SlysFsModule::close(int64_t handle) const {
    if (!ready() || handle <= 0) return false;
    return call(SFS_OP_CLOSE, handle, 0, 0, 0) != 0;
}

bool SlysFsModule::flush() const {
    if (!ready()) return false;
    int64_t rc = call(SFS_OP_FLUSH, 0, 0, 0, 0);
    disk_flush();
    return rc != 0;
}

} /* namespace slyzhost */
