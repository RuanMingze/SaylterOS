/* ============================================================
 * disk_backend.cpp - SlyzFS 模块的宿主侧扇区后端
 * ------------------------------------------------------------
 * slyzfs2.slyz3 只认 SlysFsApi 里的 disk_read / disk_write /
 * total_sectors 三个函数指针，所以"卷从哪来"完全由这一层决定。
 * 这里实现两种来源：
 *
 *   Image     普通文件，大小 / 512 就是扇区数。开发机上最常用，
 *             可以随便格式化、删文件，坏了删掉重建。
 *   Physical  Windows 物理盘 \\.\PhysicalDriveN。默认只读：
 *             写物理盘需要显式 --write，而且必须管理员权限。
 *             这是有意的——把人的分区表写坏是不可恢复事故。
 *
 * 物理盘读写必须按扇区对齐：Windows 对未开 FILE_FLAG_NO_BUFFERING
 * 的句柄会替我们处理部分对齐，但偏移一旦不是 512 的倍数就会直接
 * 失败。这里统一用一圈 512 对齐的中间缓冲，把对齐问题关在这层里，
 * 上层文件系统模块完全无感。
 *
 * 注意：这里的读写函数由模块通过 SysV ABI 的跳板调用，函数体本身
 * 用普通 C++ 约定即可 —— ABI 转换发生在 slys_module.cpp 的包装层。
 * ============================================================ */

#include "slyzhost.h"

#include <cstdio>
#include <cstring>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#endif

namespace slyzhost {

/* 一个扇区的字节数。SlyzFS v2 的 SlysFsApi 只认 512 字节扇区，
 * 这里直接写死，避免再去依赖已废弃的 disk_io.h。 */
static constexpr uint32_t kSectorSize = 512u;

namespace {

DiskKind     g_kind = DiskKind::None;
std::string  g_display_path;
uint32_t     g_total_sectors = 0;
bool         g_writable = false;

/* ---- 文件镜像 ---- */
std::FILE* g_file = nullptr;

/* ---- 物理盘 ---- */
#ifdef _WIN32
HANDLE g_handle = INVALID_HANDLE_VALUE;
/* 512 对齐的中间缓冲。SlyzFS 每次只读写一个扇区，复用同一块即可；
 * 用 VirtualAlloc 而不是 new 是为了保证起始地址本身按页对齐。 */
uint8_t* g_aligned = nullptr;
#endif

void reset_state() {
    g_kind = DiskKind::None;
    g_display_path.clear();
    g_total_sectors = 0;
    g_writable = false;
    g_file = nullptr;
#ifdef _WIN32
    g_handle = INVALID_HANDLE_VALUE;
    g_aligned = nullptr;
#endif
}

bool open_image(const DiskOptions& opt, std::string* err) {
    std::string path = opt.image_path;
    if (path.empty()) {
        if (err) *err = "没有给出镜像路径（--image）";
        return false;
    }

    /* 先探测文件是否存在，决定是打开还是创建。 */
    std::FILE* probe = std::fopen(path.c_str(), "rb");
    bool exists = (probe != nullptr);
    if (probe) std::fclose(probe);

    if (!exists) {
        if (!opt.create) {
            if (err) *err = "镜像不存在：" + path;
            return false;
        }
        uint32_t sectors = opt.create_sectors ? opt.create_sectors : 65536u;
        std::FILE* mk = std::fopen(path.c_str(), "wb");
        if (!mk) {
            if (err) *err = "无法创建镜像：" + path;
            return false;
        }
        /* 用 4KB 全零块铺满，避免 fseek 之后稀疏文件在部分文件系统上
         * 读回不确定内容。32MB 也就 8192 次写入，快得很。 */
        static uint8_t zeros[4096];
        uint64_t remain = (uint64_t)sectors * kSectorSize;
        bool ok = true;
        while (remain > 0) {
            size_t chunk = remain > sizeof(zeros) ? sizeof(zeros) : (size_t)remain;
            if (std::fwrite(zeros, 1, chunk, mk) != chunk) { ok = false; break; }
            remain -= chunk;
        }
        std::fclose(mk);
        if (!ok) {
            if (err) *err = "写镜像时失败（磁盘空间不足？）：" + path;
            return false;
        }
    }

    const char* mode = opt.writable ? "r+b" : "rb";
    std::FILE* f = std::fopen(path.c_str(), mode);
    if (!f && opt.writable) {
        /* 只读文件但要求可写：退一步按只读打开，并明确告知调用方，
         * 而不是悄悄把写操作变成 no-op。 */
        f = std::fopen(path.c_str(), "rb");
        if (f) {
            g_writable = false;
        }
    } else {
        g_writable = opt.writable;
    }
    if (!f) {
        if (err) *err = "打不开镜像：" + path;
        return false;
    }

    if (std::fseek(f, 0, SEEK_END) != 0) {
        std::fclose(f);
        if (err) *err = "无法定位镜像末尾：" + path;
        return false;
    }
    long long size = (long long)std::ftell(f);
    if (size < 0) {
        std::fclose(f);
        if (err) *err = "无法读取镜像大小：" + path;
        return false;
    }

    uint32_t sectors = (uint32_t)((unsigned long long)size / kSectorSize);
    if (sectors > 0 && (unsigned long long)sectors * kSectorSize != (unsigned long long)size) {
        /* 不强制拒绝：尾部不足一个扇区的残片对读没有影响，
         * 只是容量按整扇区算。这里只在 stderr 提示一次。 */
        std::fprintf(stderr,
                     "slyzhost: 警告：镜像大小 %lld 不是 512 的整数倍，"
                     "末尾 %lld 字节不参与寻址\n",
                     size, size % kSectorSize);
    }

    g_file = f;
    g_kind = DiskKind::Image;
    g_total_sectors = sectors;
    g_display_path = path;
    return true;
}

#ifdef _WIN32
bool open_physical(const DiskOptions& opt, std::string* err) {
    if (opt.physical_index < 0) {
        if (err) *err = "物理盘号无效（--disk 需要 >= 0）";
        return false;
    }

    char path[64];
    std::snprintf(path, sizeof(path), "\\\\.\\PhysicalDrive%d", opt.physical_index);

    /* 转成宽字符：设备路径只可能是 ASCII，这里逐字符扩展即可。 */
    wchar_t wpath[64];
    size_t n = std::strlen(path);
    for (size_t i = 0; i <= n; i++) wpath[i] = (wchar_t)(unsigned char)path[i];

    DWORD access = GENERIC_READ;
    if (opt.writable) access |= GENERIC_WRITE;

    HANDLE h = CreateFileW(wpath, access,
                           FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                           OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        DWORD code = GetLastError();
        if (err) {
            if (code == ERROR_ACCESS_DENIED) {
                *err = std::string("打不开 ") + path +
                       "：需要以管理员身份运行才能访问物理盘";
            } else {
                char buf[160];
                std::snprintf(buf, sizeof(buf),
                              "打不开 %s：Windows 错误码 %lu", path, (unsigned long)code);
                *err = buf;
            }
        }
        return false;
    }

    LARGE_INTEGER size;
    LARGE_INTEGER zero;
    zero.QuadPart = 0;
    size.QuadPart = 0;
    if (!SetFilePointerEx(h, zero, &size, FILE_END)) {
        CloseHandle(h);
        if (err) *err = std::string("无法获取 ") + path + " 的容量";
        return false;
    }

    void* aligned = VirtualAlloc(nullptr, kSectorSize, MEM_COMMIT | MEM_RESERVE,
                                 PAGE_READWRITE);
    if (!aligned) {
        CloseHandle(h);
        if (err) *err = "无法申请对齐缓冲";
        return false;
    }

    g_handle = h;
    g_aligned = (uint8_t*)aligned;
    g_kind = DiskKind::Physical;
    g_total_sectors = (uint32_t)(size.QuadPart / kSectorSize);
    g_writable = opt.writable;
    std::snprintf(path, sizeof(path), "\\\\.\\PhysicalDrive%d", opt.physical_index);
    g_display_path = path;
    return true;
}
#else
bool open_physical(const DiskOptions& opt, std::string* err) {
    (void)opt;
    if (err) *err = "物理盘后端只在 Windows 上可用";
    return false;
}
#endif

} /* namespace */

bool disk_open(const DiskOptions& opt, std::string* err) {
    disk_close();
    if (opt.kind == DiskKind::Image) return open_image(opt, err);
    if (opt.kind == DiskKind::Physical) return open_physical(opt, err);
    if (err) *err = "没有指定卷来源（--image 或 --disk）";
    return false;
}

void disk_close() {
    if (g_file) {
        std::fflush(g_file);
        std::fclose(g_file);
    }
#ifdef _WIN32
    if (g_handle != INVALID_HANDLE_VALUE) {
        CloseHandle(g_handle);
    }
    if (g_aligned) {
        VirtualFree(g_aligned, 0, MEM_RELEASE);
    }
#endif
    reset_state();
}

bool     disk_is_open()        { return g_kind != DiskKind::None; }
bool     disk_is_writable()    { return g_writable; }
uint32_t disk_total_sectors()  { return g_total_sectors; }
const std::string& disk_display_path() { return g_display_path; }

} /* namespace slyzhost */

namespace slyzhost {

/* ============================================================
 * 扇区读写 —— 供 slys_module.cpp 的 SysV 跳板直接调用
 * ------------------------------------------------------------
 * 返回值沿用 SlysFsApi 的语义：1 成功，0 失败。
 * 上层不再有 disk_io.h 那套 bool 接口：那份接口是给已废弃的
 * src/fs/slyzfs.cpp 用的，v2 模块只认函数指针。
 * ============================================================ */

bool disk_read_sector(uint32_t lba, void* buf) {
    if (!buf) return false;
    if (!disk_is_open()) return false;
    if (lba >= disk_total_sectors()) {
        std::fprintf(stderr, "slyzhost: 读越界 lba=%u total=%u\n",
                     lba, disk_total_sectors());
        return false;
    }

    if (g_kind == DiskKind::Image) {
        if (std::fseek(g_file, (long)((uint64_t)lba * kSectorSize), SEEK_SET) != 0) {
            return false;
        }
        uint8_t* dst = static_cast<uint8_t*>(buf);
        size_t got = std::fread(dst, 1, kSectorSize, g_file);
        if (got != kSectorSize) {
            /* 短读按全零补齐：文件尾部被截断时还能读完已有内容，
             * 但模块会从卷头/日志校验里发现异常。 */
            std::memset(dst + got, 0, kSectorSize - got);
            std::fprintf(stderr, "slyzhost: 短读 lba=%u（%u/%u 字节）\n",
                         lba, (unsigned)got, (unsigned)kSectorSize);
        }
        return true;
    }

#ifdef _WIN32
    LARGE_INTEGER off;
    off.QuadPart = (LONGLONG)((uint64_t)lba * kSectorSize);
    if (!SetFilePointerEx(g_handle, off, nullptr, FILE_BEGIN)) return false;
    DWORD got = 0;
    if (!ReadFile(g_handle, g_aligned, kSectorSize, &got, nullptr)) {
        std::fprintf(stderr, "slyzhost: 物理盘读失败 lba=%u 错误码=%lu\n",
                     lba, (unsigned long)GetLastError());
        return false;
    }
    if (got != kSectorSize) {
        std::memset(g_aligned + got, 0, kSectorSize - got);
    }
    std::memcpy(buf, g_aligned, kSectorSize);
    return true;
#else
    return false;
#endif
}

bool disk_write_sector(uint32_t lba, const void* buf) {
    if (!buf) return false;
    if (!disk_is_open()) return false;
    if (!disk_is_writable()) {
        std::fprintf(stderr, "slyzhost: 卷以只读方式打开，拒绝写入 lba=%u\n", lba);
        return false;
    }
    if (lba >= disk_total_sectors()) {
        std::fprintf(stderr, "slyzhost: 写越界 lba=%u total=%u\n",
                     lba, disk_total_sectors());
        return false;
    }

    if (g_kind == DiskKind::Image) {
        if (std::fseek(g_file, (long)((uint64_t)lba * kSectorSize), SEEK_SET) != 0) {
            return false;
        }
        size_t put = std::fwrite(buf, 1, kSectorSize, g_file);
        return put == kSectorSize;
    }

#ifdef _WIN32
    std::memcpy(g_aligned, buf, kSectorSize);
    LARGE_INTEGER off;
    off.QuadPart = (LONGLONG)((uint64_t)lba * kSectorSize);
    if (!SetFilePointerEx(g_handle, off, nullptr, FILE_BEGIN)) return false;
    DWORD put = 0;
    if (!WriteFile(g_handle, g_aligned, kSectorSize, &put, nullptr)) {
        std::fprintf(stderr, "slyzhost: 物理盘写失败 lba=%u 错误码=%lu\n",
                     lba, (unsigned long)GetLastError());
        return false;
    }
    return put == kSectorSize;
#else
    return false;
#endif
}

/* 把还没落盘的内容刷出去。镜像后端必须 fflush，否则模块刚写的
 * 分区表/日志可能还躺在 CRT 缓冲里，下一个进程读到的就是旧数据。 */
void disk_flush() {
    if (g_file) std::fflush(g_file);
#ifdef _WIN32
    if (g_handle != INVALID_HANDLE_VALUE) FlushFileBuffers(g_handle);
#endif
}

} /* namespace slyzhost */
