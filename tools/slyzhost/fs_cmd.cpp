/* ============================================================
 * fs_cmd.cpp - slyzhost 的 SlyzFS 子命令
 * ------------------------------------------------------------
 * 每条命令都是一次完整事务：
 *   打开磁盘后端 → 加载 .slys 模块 → 挂载卷 → 做事 → FLUSH → 卸载。
 *
 * 为什么每次都重新加载：SlyzFS v2 的内存状态（卷上下文、位图缓存、
 * 日志缓冲）全在模块 BSS 里，进程退出就没了。与其在进程间共享，
 * 不如让每次调用都从磁盘重建——语义清晰，也不会出现"两个进程各自
 * 缓存一份 FAT 然后互相覆盖"的经典事故。
 *
 * 代价是每次调用要重放一遍日志、重读位图。32MB 的卷上是毫秒级，
 * 对交互式浏览完全够用。
 * ============================================================ */

#include "slyzhost.h"
#include "slys_module.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#endif

namespace slyzhost {

namespace {

/* ============================================================
 * 模块定位
 * ============================================================ */

std::string exe_directory() {
#ifdef _WIN32
    char buf[MAX_PATH];
    DWORD n = GetModuleFileNameA(nullptr, buf, (DWORD)sizeof(buf));
    if (n == 0 || n >= (DWORD)sizeof(buf)) return ".";
    std::string path(buf, n);
    size_t slash = path.find_last_of("\\/");
    if (slash == std::string::npos) return ".";
    return path.substr(0, slash);
#else
    return ".";
#endif
}

bool file_exists(const std::string& path) {
    std::FILE* f = std::fopen(path.c_str(), "rb");
    if (!f) return false;
    std::fclose(f);
    return true;
}

/* 模块路径的解析顺序：
 *   1. --module 显式指定；
 *   2. 可执行文件同目录（发布包里 slyzhost.exe 和 slyzfs2.slys 放一起）；
 *   3. 仓库布局：exe 在 build\ 下，模块也在 build\ 下 —— 与 2 相同。
 * 找不到就报错，不猜别的目录：猜错加载到过期模块比失败更难查。 */
bool resolve_module_path(const Args& args, std::string* out, std::string* err) {
    std::string explicit_path = args.get("module");
    if (!explicit_path.empty()) {
        if (!file_exists(explicit_path)) {
            if (err) *err = "指定的文件系统模块不存在：" + explicit_path;
            return false;
        }
        *out = explicit_path;
        return true;
    }

    std::string candidate = exe_directory() + "\\slyzfs2.slys";
    if (file_exists(candidate)) {
        *out = candidate;
        return true;
    }

    if (err) {
        *err = "找不到 slyzfs2.slys。请用 --module 指定路径，"
               "或把模块放到 slyzhost.exe 同目录（跑一次 build.ps1 就会生成）。";
    }
    return false;
}

/* ============================================================
 * 卷会话
 * ============================================================ */

class Session {
public:
    ~Session() { close(); }

    bool open(const Args& args, std::string* err, bool need_mount) {
        DiskOptions opt;
        if (!parse_disk_options(args, &opt, err)) return false;
        if (!disk_open(opt, err)) return false;
        disk_open_ = true;

        std::string module_path;
        if (!resolve_module_path(args, &module_path, err)) return false;
        if (!module_.load(module_path, err)) return false;

        if (!need_mount) return true;

        std::string mount_err;
        int mounted = module_.mount_all(&mount_err);
        if (mounted == 0) {
            if (err) *err = mount_err;
            return false;
        }
        mounted_ = mounted;
        return true;
    }

    /* 写操作之后必须走这里：提交日志 + 刷盘。 */
    bool commit() {
        if (!module_.ready()) return true;
        return module_.flush();
    }

    void close() {
        if (module_.ready()) {
            /* unload 内部会先 FLUSH。这里再显式调一次是为了让
             * 只读路径也有明确的落盘点，行为一致。 */
            module_.unload();
        }
        if (disk_open_) {
            disk_close();
            disk_open_ = false;
        }
    }

    SlysFsModule& module() { return module_; }
    int mounted() const { return mounted_; }

private:
    bool parse_disk_options(const Args& args, DiskOptions* opt, std::string* err) {
        bool has_image = args.has("image");
        bool has_disk = args.has("disk");

        if (has_image && has_disk) {
            if (err) *err = "--image 与 --disk 只能给一个：一个进程只操作一块盘";
            return false;
        }
        if (!has_image && !has_disk) {
            if (err) *err = "必须指定卷来源：--image <镜像文件> 或 --disk <物理盘号>";
            return false;
        }

        if (has_image) {
            opt->kind = DiskKind::Image;
            opt->image_path = args.get("image");
            opt->writable = !args.has("readonly");
            /* format 本身就是"从无到有"的动作，不该再要求用户补一个
             * --create：他只是想把指定路径变成一块可用的卷。 */
            opt->create = args.has("create") || args.sub == "format";
            opt->create_sectors = (uint32_t)args.get_int("sectors", 0);
            return true;
        }

        /* 物理盘默认只读。要写必须显式 --write。 */
        opt->kind = DiskKind::Physical;
        opt->physical_index = (int)args.get_int("disk", -1);
        opt->writable = args.has("write");
        if (opt->physical_index < 0) {
            if (err) *err = "--disk 需要一个 >= 0 的物理盘号（0 表示第一块盘）";
            return false;
        }
        return true;
    }

    SlysFsModule module_;
    bool         disk_open_ = false;
    int          mounted_ = 0;
};

/* ============================================================
 * 输出辅助
 * ============================================================ */

const char* entry_type_text(uint8_t type) {
    switch (type) {
    case 1: return "file";
    case 2: return "dir";
    default: return "unknown";
    }
}

std::string mode_text(uint16_t mode) {
    char buf[8];
    std::snprintf(buf, sizeof(buf), "%04o", (unsigned)(mode & 07777u));
    return std::string(buf);
}

void write_disk_info(JsonWriter& w) {
    w.begin_object();
    w.field_string("path", disk_display_path());
    w.field_int("sectors", (int64_t)disk_total_sectors());
    w.field_int("bytes", (int64_t)disk_total_sectors() * 512);
    w.field_bool("writable", disk_is_writable());
    w.end_object();
}

void write_volume_object(JsonWriter& w, SlysFsModule& module, int drive) {
    w.begin_object();
    w.field_int("drive", drive);
    w.field_string("letter", std::string(drive_letter(drive)));
    w.field_string("role", std::string(drive_role(drive)));

    VolumeInfo vi;
    bool mounted = module.volume_info(drive, &vi);
    w.field_bool("mounted", mounted);

    if (mounted) {
        w.field_int("base_lba", (int64_t)vi.base_lba);
        w.field_int("sectors", (int64_t)vi.sectors);
        w.field_int("clusters", (int64_t)vi.clusters);
        w.field_int("cluster_sectors", (int64_t)vi.cluster_sectors);

        uint32_t total_clusters = 0, used_clusters = 0, cluster_bytes = 0;
        if (module.usage(drive, &total_clusters, &used_clusters, &cluster_bytes)) {
            int64_t total_bytes = (int64_t)total_clusters * (int64_t)cluster_bytes;
            int64_t used_bytes = (int64_t)used_clusters * (int64_t)cluster_bytes;
            w.field_int("total_clusters", (int64_t)total_clusters);
            w.field_int("used_clusters", (int64_t)used_clusters);
            w.field_int("cluster_bytes", (int64_t)cluster_bytes);
            w.field_int("total_bytes", total_bytes);
            w.field_int("used_bytes", used_bytes);
            w.field_int("free_bytes", total_bytes - used_bytes);
        }
    }
    w.end_object();
}

void write_entry(JsonWriter& w, const FsEntry& e) {
    w.begin_object();
    w.field_string("name", e.name);
    w.field_string("type", std::string(entry_type_text(e.type)));
    w.field_int("size", (int64_t)e.size);
    w.field_int("start_lba", (int64_t)e.start_lba);
    w.field_int("mode", (int64_t)(e.mode & 07777u));
    w.field_string("mode_text", mode_text(e.mode));
    w.field_int("uid", (int64_t)e.uid);
    w.field_int("gid", (int64_t)e.gid);
    w.field_int("created", (int64_t)e.created);
    w.field_int("modified", (int64_t)e.modified);
    w.field_bool("protected", e.is_protected());
    w.end_object();
}

int fail(const char* kind, const std::string& message) {
    std::string json = make_error_json(kind, message);
    std::fputs(json.c_str(), stdout);
    std::fputc('\n', stdout);
    std::fflush(stdout);
    std::fprintf(stderr, "slyzhost: %s\n", message.c_str());
    return 1;
}

void emit(const JsonWriter& w) {
    std::fputs(w.text().c_str(), stdout);
    std::fputc('\n', stdout);
    std::fflush(stdout);
}

int volume_from_args(const Args& args, bool* ok) {
    std::string text = args.get("volume", "C");
    bool good = false;
    int drive = parse_drive(text, &good);
    if (!good) {
        if (ok) *ok = false;
        return 0;
    }
    if (ok) *ok = true;
    return drive;
}

std::string volume_path(const std::string& raw) {
    return normalize_volume_path(raw);
}

/* ============================================================
 * 递归树
 * ============================================================ */

struct TreeLimits {
    int  depth_max = 12;
    int  entry_max = 20000;
    int  count = 0;
    bool truncated = false;
};

void build_tree(SlysFsModule& module, int drive, const std::string& path,
                JsonWriter& w, TreeLimits* lim, int depth) {
    std::vector<FsEntry> entries;
    w.begin_array();

    if (depth >= lim->depth_max) {
        lim->truncated = true;
        w.end_array();
        return;
    }

    int n = module.list(drive, path, &entries);
    if (n < 0) {
        w.end_array();
        return;
    }

    for (const auto& e : entries) {
        if (lim->count >= lim->entry_max) {
            lim->truncated = true;
            break;
        }
        lim->count++;

        w.begin_object();
        w.field_string("name", e.name);
        w.field_string("type", std::string(entry_type_text(e.type)));
        w.field_int("size", (int64_t)e.size);
        w.field_int("start_lba", (int64_t)e.start_lba);
        w.field_string("mode_text", mode_text(e.mode));
        w.field_int("modified", (int64_t)e.modified);
        w.field_bool("protected", e.is_protected());

        if (e.is_dir()) {
            std::string child = path.empty() ? e.name : path + "\\" + e.name;
            w.key("children");
            build_tree(module, drive, child, w, lim, depth + 1);
        }
        w.end_object();
    }
    w.end_array();
}

/* ============================================================
 * 子命令
 * ============================================================ */

int cmd_volumes(const Args& args) {
    Session session;
    std::string err;
    if (!session.open(args, &err, true)) return fail("volume", err);

    JsonWriter w;
    w.begin_object();
    w.field_bool("ok", true);
    w.field_string("module", session.module().path());
    w.field_int("mounted", session.mounted());
    w.key("disk");
    write_disk_info(w);

    w.key("volumes");
    w.begin_array();
    for (int drive = 0; drive < kDriveCount; drive++) {
        write_volume_object(w, session.module(), drive);
    }
    w.end_array();
    w.end_object();

    emit(w);
    session.close();
    return 0;
}

int cmd_info(const Args& args) {
    bool ok = false;
    int drive = volume_from_args(args, &ok);
    if (!ok) return fail("args", "--volume 只能是 C / R / D");

    Session session;
    std::string err;
    if (!session.open(args, &err, true)) return fail("volume", err);

    JsonWriter w;
    w.begin_object();
    w.field_bool("ok", true);
    w.field_int("drive", drive);
    w.field_string("letter", std::string(drive_letter(drive)));
    w.key("volume");
    write_volume_object(w, session.module(), drive);
    w.key("disk");
    write_disk_info(w);
    w.end_object();

    emit(w);
    session.close();
    return 0;
}

int cmd_list(const Args& args) {
    bool ok = false;
    int drive = volume_from_args(args, &ok);
    if (!ok) return fail("args", "--volume 只能是 C / R / D");

    Session session;
    std::string err;
    if (!session.open(args, &err, true)) return fail("volume", err);

    std::string path = volume_path(args.get("path", ""));
    std::vector<FsEntry> entries;

    if (session.module().list(drive, path, &entries) < 0) {
        session.close();
        return fail("path", std::string("列目录失败（路径不存在、不是目录）: ") +
                                drive_letter(drive) + ":\\" + path);
    }

    std::sort(entries.begin(), entries.end(), [](const FsEntry& a, const FsEntry& b) {
        if (a.is_dir() != b.is_dir()) return a.is_dir();
        return a.name < b.name;
    });

    JsonWriter w;
    w.begin_object();
    w.field_bool("ok", true);
    w.field_int("drive", drive);
    w.field_string("path", path);
    w.key("entries");
    w.begin_array();
    for (const auto& e : entries) write_entry(w, e);
    w.end_array();
    w.end_object();

    emit(w);
    session.close();
    return 0;
}

int cmd_tree(const Args& args) {
    bool ok = false;
    int drive = volume_from_args(args, &ok);
    if (!ok) return fail("args", "--volume 只能是 C / R / D");

    Session session;
    std::string err;
    if (!session.open(args, &err, true)) return fail("volume", err);

    std::string path = volume_path(args.get("path", ""));

    TreeLimits lim;
    lim.depth_max = (int)args.get_int("depth", 12);
    lim.entry_max = (int)args.get_int("limit", 20000);
    if (lim.depth_max <= 0) lim.depth_max = 12;
    if (lim.entry_max <= 0) lim.entry_max = 20000;

    JsonWriter w;
    w.begin_object();
    w.field_bool("ok", true);
    w.field_int("drive", drive);
    w.field_string("path", path);
    w.key("entries");
    build_tree(session.module(), drive, path, w, &lim, 0);
    w.field_bool("truncated", lim.truncated);
    w.field_int("entry_count", lim.count);
    w.end_object();

    emit(w);
    session.close();
    return 0;
}

int cmd_stat(const Args& args) {
    bool ok = false;
    int drive = volume_from_args(args, &ok);
    if (!ok) return fail("args", "--volume 只能是 C / R / D");

    std::string path = volume_path(args.get("path", ""));
    if (path.empty()) return fail("path", "stat 需要 --path 指定具体条目（根目录用 info）");

    Session session;
    std::string err;
    if (!session.open(args, &err, true)) return fail("volume", err);

    FsEntry e;
    if (!session.module().stat(drive, path, &e)) {
        session.close();
        return fail("path", "路径不存在：" + std::string(drive_letter(drive)) + ":\\" + path);
    }

    JsonWriter w;
    w.begin_object();
    w.field_bool("ok", true);
    w.field_int("drive", drive);
    w.field_string("path", path);
    w.key("entry");
    write_entry(w, e);
    w.end_object();

    emit(w);
    session.close();
    return 0;
}

int cmd_read(const Args& args) {
    bool ok = false;
    int drive = volume_from_args(args, &ok);
    if (!ok) return fail("args", "--volume 只能是 C / R / D");

    std::string path = volume_path(args.get("path", ""));
    if (path.empty()) return fail("path", "read 需要 --path 指定文件");

    Session session;
    std::string err;
    if (!session.open(args, &err, true)) return fail("volume", err);

    int64_t handle = session.module().open(drive, path, FS_OPEN_READ);
    if (handle <= 0) {
        session.close();
        return fail("path", "打不开文件：" + std::string(drive_letter(drive)) + ":\\" + path);
    }

    int64_t limit = args.get_int("max", 0);
    std::string data;
    std::vector<uint8_t> chunk(64 * 1024);

    for (;;) {
        uint32_t want = (uint32_t)chunk.size();
        if (limit > 0) {
            int64_t remain = limit - (int64_t)data.size();
            if (remain <= 0) break;
            if ((int64_t)want > remain) want = (uint32_t)remain;
        }
        int64_t got = session.module().read(handle, chunk.data(), want);
        if (got <= 0) break;
        data.append(reinterpret_cast<const char*>(chunk.data()), (size_t)got);
        if ((size_t)got < (size_t)want) break;
    }
    session.module().close(handle);

    bool clipped = (limit > 0 && (int64_t)data.size() >= limit);

    std::string out = args.get("out", "");
    if (!out.empty()) {
        if (!write_file_all(out, data.data(), data.size(), &err)) {
            session.close();
            return fail("io", err);
        }
        JsonWriter w;
        w.begin_object();
        w.field_bool("ok", true);
        w.field_int("drive", drive);
        w.field_string("path", path);
        w.field_int("bytes", (int64_t)data.size());
        w.field_bool("clipped", clipped);
        w.field_string("out", out);
        w.end_object();
        emit(w);
        session.close();
        return 0;
    }

    /* 没有 --out 就把原始字节吐到 stdout，扩展直接收 Buffer。 */
    if (!data.empty()) {
        std::fwrite(data.data(), 1, data.size(), stdout);
    }
    std::fflush(stdout);
    session.close();
    return 0;
}

int cmd_write(const Args& args) {
    bool ok = false;
    int drive = volume_from_args(args, &ok);
    if (!ok) return fail("args", "--volume 只能是 C / R / D");

    std::string path = volume_path(args.get("path", ""));
    if (path.empty()) return fail("path", "write 需要 --path 指定目标文件");

    std::string data;
    std::string err;
    if (args.has("text")) {
        data = args.get("text");
    } else if (args.has("src")) {
        if (!read_file_all(args.get("src"), &data, &err)) return fail("io", err);
    } else {
        return fail("args", "write 需要 --src <本地文件> 或 --text <内容>");
    }

    /* 只读判断必须放在 open 之后：打开的瞬间才知道卷到底能不能写。
     * 提前判断会因为 g_writable 还是默认的 false 而误报只读。 */
    Session session;
    if (!session.open(args, &err, true)) return fail("volume", err);

    if (!disk_is_writable()) {
        session.close();
        return fail("readonly", std::string("卷以只读方式打开，未执行写入。") +
                                    (args.has("disk") ? "物理盘需要显式 --write。"
                                                      : "去掉 --readonly 才能写。"));
    }

    int64_t handle = session.module().open(drive, path, FS_OPEN_WRITE);
    if (handle <= 0) {
        session.close();
        return fail("path", "无法创建/打开文件（父目录不存在或不是文件）：" +
                                std::string(drive_letter(drive)) + ":\\" + path);
    }

    size_t written = 0;
    while (written < data.size()) {
        uint32_t want = (uint32_t)std::min<size_t>(data.size() - written, 1024u * 1024u);
        int64_t put = session.module().write(handle,
                                             data.data() + written, want);
        if (put <= 0) break;
        written += (size_t)put;
    }
    session.module().close(handle);
    session.commit();

    if (written != data.size()) {
        session.close();
        char buf[200];
        std::snprintf(buf, sizeof(buf),
                      "写入中断：只写进 %llu/%llu 字节，卷可能已满",
                      (unsigned long long)written, (unsigned long long)data.size());
        return fail("io", buf);
    }

    JsonWriter w;
    w.begin_object();
    w.field_bool("ok", true);
    w.field_int("drive", drive);
    w.field_string("path", path);
    w.field_int("bytes", (int64_t)written);
    w.end_object();
    emit(w);
    session.close();
    return 0;
}

int cmd_mkdir(const Args& args) {
    bool ok = false;
    int drive = volume_from_args(args, &ok);
    if (!ok) return fail("args", "--volume 只能是 C / R / D");

    std::string path = volume_path(args.get("path", ""));
    if (path.empty()) return fail("path", "mkdir 需要 --path");

    Session session;
    std::string err;
    if (!session.open(args, &err, true)) return fail("volume", err);

    if (!session.module().mkdir(drive, path)) {
        session.close();
        return fail("io", "创建目录失败（已存在、父目录不存在或不是目录）：" +
                              std::string(drive_letter(drive)) + ":\\" + path);
    }
    session.commit();

    JsonWriter w;
    w.begin_object();
    w.field_bool("ok", true);
    w.field_int("drive", drive);
    w.field_string("path", path);
    w.end_object();
    emit(w);
    session.close();
    return 0;
}

int cmd_remove(const Args& args, bool directory) {
    bool ok = false;
    int drive = volume_from_args(args, &ok);
    if (!ok) return fail("args", "--volume 只能是 C / R / D");

    std::string path = volume_path(args.get("path", ""));
    if (path.empty()) return fail("path", std::string(directory ? "rmdir" : "remove") +
                                               " 需要 --path");

    Session session;
    std::string err;
    if (!session.open(args, &err, true)) return fail("volume", err);

    bool done = directory ? session.module().rmdir(drive, path)
                          : session.module().remove(drive, path);
    if (!done) {
        session.close();
        return fail("io", std::string(directory ? "删除目录失败（不存在、非空或受保护）："
                                               : "删除文件失败（不存在、是目录或受保护）：") +
                              std::string(drive_letter(drive)) + ":\\" + path);
    }
    session.commit();

    JsonWriter w;
    w.begin_object();
    w.field_bool("ok", true);
    w.field_int("drive", drive);
    w.field_string("path", path);
    w.end_object();
    emit(w);
    session.close();
    return 0;
}

int cmd_rename(const Args& args) {
    bool ok = false;
    int drive = volume_from_args(args, &ok);
    if (!ok) return fail("args", "--volume 只能是 C / R / D");

    std::string from = volume_path(args.get("path", ""));
    std::string to = volume_path(args.get("to", ""));
    if (from.empty() || to.empty()) {
        return fail("args", "rename 需要 --path <原名> 与 --to <新名>（同一卷内的完整路径）");
    }

    Session session;
    std::string err;
    if (!session.open(args, &err, true)) return fail("volume", err);

    if (!session.module().rename(drive, from, to)) {
        session.close();
        return fail("io", "重命名失败（源不存在、目标已存在或不在同一卷）：" +
                              std::string(drive_letter(drive)) + ":\\" + from);
    }
    session.commit();

    JsonWriter w;
    w.begin_object();
    w.field_bool("ok", true);
    w.field_int("drive", drive);
    w.field_string("path", from);
    w.field_string("to", to);
    w.end_object();
    emit(w);
    session.close();
    return 0;
}

/* SlyzFS v2 的最小可用容量。
 *
 * 一个卷要装下：512B 卷头 + 簇位图 + 4MB 环形日志 + MFT（4KB 记录）
 * 才是能用的数据区元数据，而分区表要把磁盘切成 C/R/D 三份，每份都得
 * 放得下这套东西。实测 32MB 刚好够，16MB 会格式化失败。
 *
 * 这里的下限是刻意保守的整数，不给"刚好卡在边上"的运气留空间：
 * 与其让人拿到一个勉强能挂载、写到一半没空间的卷，不如一开始就说清楚。 */
static constexpr uint32_t kMinFormatSectors = 65536u; /* 32MB */

/* 读镜像的实际扇区数。文件不存在时 exists=false。 */
bool probe_image(const std::string& path, bool* exists, uint32_t* sectors) {
    if (exists) *exists = false;
    if (sectors) *sectors = 0;

    std::FILE* f = std::fopen(path.c_str(), "rb");
    if (!f) return false;
    if (std::fseek(f, 0, SEEK_END) != 0) {
        std::fclose(f);
        return false;
    }
    long long size = (long long)std::ftell(f);
    std::fclose(f);
    if (size < 0) return false;

    if (exists) *exists = true;
    if (sectors) *sectors = (uint32_t)((unsigned long long)size / 512ull);
    return true;
}

int cmd_format(const Args& args) {
    if (!args.has("yes")) {
        return fail("args",
                    "格式化会重建分区表并清空 C/R/D 三个卷，不可撤销。"
                    "确认无误后加 --yes 再执行。");
    }

    /* 容量预检放在最前面：镜像一旦被打开并写坏，再报"容量不足"就晚了，
     * 而且用户会看到一堆看不懂的"模块拒绝了请求"。 */
    const uint32_t requested = (uint32_t)args.get_int("sectors", (int64_t)kMinFormatSectors);
    std::string imagePath = args.get("image");
    if (!imagePath.empty()) {
        bool exists = false;
        uint32_t sectors = 0;
        probe_image(imagePath, &exists, &sectors);

        if (exists && sectors < kMinFormatSectors) {
            char buf[320];
            std::snprintf(buf, sizeof(buf),
                          "镜像只有 %u MB（%u 扇区），SlyzFS v2 至少需要 %u MB。"
                          "一个卷要放下 4MB 环形日志加 MFT 和三卷元数据，"
                          "太小会在格式化阶段失败。请换一个更大的镜像，"
                          "或删掉它后让 slyzhost 用 --sectors 重建。",
                          (unsigned)((unsigned long long)sectors * 512ull / (1024ull * 1024ull)),
                          (unsigned)sectors,
                          (unsigned)(kMinFormatSectors / 2048u));
            return fail("capacity", buf);
        }
        if (!exists && requested < kMinFormatSectors) {
            char buf[260];
            std::snprintf(buf, sizeof(buf),
                          "--sectors %u 太小，SlyzFS v2 至少需要 %u 扇区（%u MB）。",
                          (unsigned)requested,
                          (unsigned)kMinFormatSectors,
                          (unsigned)(kMinFormatSectors / 2048u));
            return fail("capacity", buf);
        }
    }

    Session session;
    std::string err;
    /* 格式化不走 mount：空盘上挂载本来就会失败，顺序必须反过来。 */
    if (!session.open(args, &err, false)) return fail("volume", err);

    if (!session.module().format_disk(&err)) {
        session.close();
        return fail("format", err);
    }

    JsonWriter w;
    w.begin_object();
    w.field_bool("ok", true);
    w.field_string("module", session.module().path());
    w.key("disk");
    write_disk_info(w);
    w.key("volumes");
    w.begin_array();
    for (int drive = 0; drive < kDriveCount; drive++) {
        write_volume_object(w, session.module(), drive);
    }
    w.end_array();
    w.end_object();
    emit(w);

    session.close();
    return 0;
}

} /* namespace */

int run_fs_command(const Args& args) {
    set_module_log(args.has("verbose"));

    const std::string& sub = args.sub;

    if (sub == "volumes") return cmd_volumes(args);
    if (sub == "info")    return cmd_info(args);
    if (sub == "list" || sub == "ls") return cmd_list(args);
    if (sub == "tree")    return cmd_tree(args);
    if (sub == "stat")    return cmd_stat(args);
    if (sub == "read" || sub == "cat") return cmd_read(args);
    if (sub == "write" || sub == "put") return cmd_write(args);
    if (sub == "mkdir")   return cmd_mkdir(args);
    if (sub == "remove" || sub == "rm") return cmd_remove(args, false);
    if (sub == "rmdir")   return cmd_remove(args, true);
    if (sub == "rename")  return cmd_rename(args);
    if (sub == "format")  return cmd_format(args);

    return fail("args",
                "未知的 fs 子命令：'" + sub + "'。可用：volumes / info / list / tree / "
                "stat / read / write / mkdir / remove / rmdir / rename / format");
}

} /* namespace slyzhost */
