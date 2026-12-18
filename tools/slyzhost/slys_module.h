#ifndef SLYZHOST_SLYS_MODULE_H
#define SLYZHOST_SLYS_MODULE_H

/* ============================================================
 * slys_module.h - 在开发机上加载并驱动 SlyzFS v2 的 .slys 模块
 * ------------------------------------------------------------
 * SlyzFS v2 的本体是 src/fs/slyzfs2.slyz3，由 slyz3c --baremetal
 * 编成裸机模块。内核的做法是：把模块拷到固定物理地址、清零 BSS、
 * 调入口拿到调用表，之后所有文件操作都是 SFS_OP_* 转发。
 *
 * 本类在 Windows 上复刻这套流程，一个字节都不改写文件系统逻辑：
 * 模块就是内核里跑的那一份，宿主只提供 SlysFsApi 的三个扇区函数。
 *
 * 因此这里有个硬约束：**一个进程只允许一个模块实例**。模块内部用
 * 全局变量保存 api 指针和自己的堆，加载两次会互相踩。
 * ============================================================ */

#include <cstdint>
#include <string>
#include <vector>

namespace slyzhost {

/* 盘符编号与内核桥接层一致：
 *   0 = C: SYSTEM   1 = R: RECOVERY   2 = D: DATA */
static constexpr int kDriveCount = 3;

int         parse_drive(const std::string& text, bool* ok);
const char* drive_letter(int drive);
const char* drive_role(int drive);

/* 卷信息，来自 SFS_OP_VOLUME_INFO */
struct VolumeInfo {
    bool     mounted = false;
    uint32_t base_lba = 0;
    uint32_t sectors = 0;
    uint32_t clusters = 0;
    uint32_t cluster_sectors = 0;
};

/* 目录条目，来自 SFS_OP_LIST / SFS_OP_STAT 的 280 字节结构 */
struct FsEntry {
    uint8_t     type = 0;      /* 1 = 文件，2 = 目录 */
    uint8_t     flags = 0;     /* bit0 = 受保护 */
    std::string name;
    uint32_t    size = 0;
    uint32_t    start_lba = 0;
    uint32_t    created = 0;
    uint32_t    modified = 0;
    uint16_t    mode = 0;
    uint8_t     uid = 0;
    uint8_t     gid = 0;

    bool is_dir() const { return type == 2; }
    bool is_protected() const { return (flags & 0x01u) != 0; }
};

/* 文件打开模式，对应模块 op_open 的 mode 参数 */
enum FsOpenMode {
    FS_OPEN_READ   = 0,
    FS_OPEN_WRITE  = 1,   /* 截断写 */
    FS_OPEN_APPEND = 2
};

class SlysFsModule {
public:
    SlysFsModule() = default;
    ~SlysFsModule();

    SlysFsModule(const SlysFsModule&) = delete;
    SlysFsModule& operator=(const SlysFsModule&) = delete;

    /* 加载模块。失败时把原因写进 err，且不会留下半个模块。 */
    bool load(const std::string& path, std::string* err);

    /* 卸载：先提交日志再释放内存。可重复调用。 */
    void unload();

    bool ready() const { return call_ptr_ != nullptr; }
    const std::string& path() const { return path_; }

    /* 挂载分区表里的全部卷。返回成功挂载的卷数。 */
    int mount_all(std::string* err);

    /* 整盘格式化：重建分区表 + 格式化 C/R/D，随后自动挂载。
     * 这是唯一会毁掉整盘数据的操作，调用方必须先征求用户同意。 */
    bool format_disk(std::string* err);

    bool volume_info(int drive, VolumeInfo* out) const;
    bool usage(int drive, uint32_t* total_clusters, uint32_t* used_clusters,
               uint32_t* cluster_bytes) const;

    /* 列目录。返回条目数；-1 表示路径不存在或不是目录。 */
    int list(int drive, const std::string& path, std::vector<FsEntry>* out) const;

    bool stat(int drive, const std::string& path, FsEntry* out) const;

    bool mkdir(int drive, const std::string& path) const;
    bool rmdir(int drive, const std::string& path) const;
    bool remove(int drive, const std::string& path) const;
    bool rename(int drive, const std::string& from, const std::string& to) const;

    int64_t open(int drive, const std::string& path, int mode) const;
    int64_t read(int64_t handle, void* buf, uint32_t len) const;
    int64_t write(int64_t handle, const void* buf, uint32_t len) const;
    bool    close(int64_t handle) const;

    /* 提交日志并刷盘。任何写操作之后都应该调一次。 */
    bool flush() const;

private:
    int64_t call(int64_t op, int64_t a, int64_t b, int64_t c, int64_t d) const;

    std::string path_;
    uint8_t*    memory_ = nullptr;
    void*       call_ptr_ = nullptr;
    size_t      memory_size_ = 0;
};

} /* namespace slyzhost */

#endif /* SLYZHOST_SLYS_MODULE_H */
