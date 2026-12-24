#ifndef SLYZHOST_H
#define SLYZHOST_H

/* ============================================================
 * slyzhost.h - SlyzCormin 扩展的宿主侧工具箱
 * ------------------------------------------------------------
 * 这个工具只解决两件事，别的一概不做：
 *
 *   1. 让人能在开发机上直接读写 SlyzFS v2 卷（文件镜像或物理盘）；
 *   2. 让 SLYZ v3 应用能在开发机上以终端方式跑起来做快速验证。
 *
 * 关于 SlyzFS 的真源，这里必须说清楚，因为踩过坑：
 *   v2 文件系统本体是 src/fs/slyzfs2.slyz3，用 Slyz 语言编写，
 *   由 slyz3c --baremetal 编成 .slys 裸机模块，内核只负责加载并
 *   按 slysfs.h 的 ABI 转发调用。本工具走的是同一条路：把同一个
 *   .slys 加载进自己的地址空间，用同一张 SlysFsApi 驱动它。
 *   v0.1 的 C++ 实现（slyzfs.cpp / slyzfs_bridge.cpp / kernel_disk.cpp）
 *   已从代码库移除，不要再引入任何那套接口。
 *
 * 输出约定（扩展按这个解析，改动时同步 extension 侧）：
 *   - fs 子命令：stdout 只有一个 JSON 对象，失败也是 JSON（带 ok:false）；
 *     人类可读的错误摘要同时写 stderr，方便命令行直接看。
 *   - run 子命令：stdout 是程序自身的输出流，stderr 是宿主的诊断。
 *     这样可以原样回放到扩展的终端里，不需要再做一次转义。
 * ============================================================ */

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace slyzhost {

/* ============================================================
 * 磁盘后端
 * ============================================================ */

enum class DiskKind {
    None = 0,
    Image,      /* 普通文件：镜像大小就是容量 */
    Physical    /* Windows 物理盘：\\.\PhysicalDriveN */
};

struct DiskOptions {
    DiskKind     kind = DiskKind::None;
    std::string  image_path;
    int          physical_index = -1;
    bool         writable = false;
    bool         create = false;        /* 镜像不存在时创建 */
    uint32_t     create_sectors = 0;    /* 创建时的扇区数，0 表示取默认 65536 */
};

/* 打开卷。失败时写入 err 并返回 false。
 * 注意：这里不做任何"自动修复"，坏卷就是坏卷，报错让人来看。 */
bool disk_open(const DiskOptions& opt, std::string* err);
void disk_close();

bool        disk_is_open();
bool        disk_is_writable();
uint32_t    disk_total_sectors();
const std::string& disk_display_path();

/* 扇区读写。被 slys_module.cpp 的 SysV 跳板调用，返回 1 成功 / 0 失败。 */
bool disk_read_sector(uint32_t lba, void* buf);
bool disk_write_sector(uint32_t lba, const void* buf);
void disk_flush();

/* ============================================================
 * JSON 输出
 * ============================================================ */

/* 追加一个合法的 JSON 字符串字面量（含两侧引号）。 */
void json_append_quoted(std::string& out, const char* s, size_t n);
void json_append_quoted(std::string& out, const std::string& s);

/* 轻量 JSON 构造器。只服务于本工具的固定结构，不做通用序列化。 */
class JsonWriter {
public:
    JsonWriter();

    void begin_object();
    void end_object();
    void begin_array();
    void end_array();

    void key(const char* k);

    void value_string(const char* s);
    void value_string(const std::string& s);
    void value_string_len(const char* s, size_t n);
    void value_int(int64_t v);
    void value_bool(bool v);
    void value_null();
    void value_raw(const std::string& raw);

    /* 便捷写法：key + 值一步到位 */
    void field_string(const char* k, const std::string& v);
    void field_int(const char* k, int64_t v);
    void field_bool(const char* k, bool v);

    const std::string& text() const { return out_; }

private:
    void before_value();
    void newline_indent(size_t depth);

    std::string       out_;
    std::vector<bool> first_;   /* 每层容器的"还没写过元素"标记 */
    std::vector<bool> object_;  /* 每层容器是否为对象 */
    bool              pending_key_ = false;  /* key() 之后的下一个值不能再补逗号 */
};

/* 统一的失败响应：{"ok":false,"error":"..."}。
 * kind 用于让扩展区分"参数不对"和"卷坏了"。 */
std::string make_error_json(const char* kind, const std::string& message);

/* ============================================================
 * 通用小工具
 * ============================================================ */

/* 把 Windows 反斜杠路径统一成 SlyzFS 认识的形式并去掉首尾分隔符。 */
std::string normalize_volume_path(const std::string& raw);

/* 读整个文件到内存。失败返回 false。 */
bool read_file_all(const std::string& path, std::string* out, std::string* err);

/* 原子写整个文件（先写 .tmp 再改名），避免写一半留下残缺文件。 */
bool write_file_all(const std::string& path, const void* data, size_t len,
                    std::string* err);

/* 大小写不敏感的前缀判断，用于把用户输入的 "slyz\SYS" 与卷内名字对上。 */
bool equals_ignore_case(const std::string& a, const std::string& b);

/* ============================================================
 * 子命令入口
 * ============================================================ */

struct Args {
    std::string                             command;    /* fs / run / version */
    std::string                             sub;        /* fs 的子命令 */
    std::vector<std::string>                positional;
    std::vector<std::pair<std::string, std::string>> options;

    bool        has(const char* key) const;
    std::string get(const char* key, const char* fallback = "") const;
    int64_t     get_int(const char* key, int64_t fallback) const;
};

int run_fs_command(const Args& args);
int run_run_command(const Args& args);
int run_version_command(const Args& args);

/* SlyzFS 模块自身的日志开关（模块通过 api->log 把诊断送上来）。
 * 默认关闭：格式化与挂载会输出不少进度文本，日常浏览卷只会刷屏。 */
void set_module_log(bool on);

} /* namespace slyzhost */

#endif /* SLYZHOST_H */
