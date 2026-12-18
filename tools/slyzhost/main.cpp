/* ============================================================
 * main.cpp - slyzhost 命令行入口
 * ------------------------------------------------------------
 * 这个程序被 VS Code 扩展当"后端"调用，所以参数设计优先照顾
 * 机械化调用：一条命令只做一件事，结果只有一种形状。
 *
 *   slyzhost fs <子命令> --image <镜像> [选项]
 *   slyzhost fs <子命令> --disk  <盘号>  [选项]
 *   slyzhost run --file <app.slyz> [--workroot <目录>]
 *   slyzhost version
 *
 * 退出码：
 *   0   成功
 *   1   子命令层面的失败（卷打不开、路径不存在……），JSON 里带原因
 *   2   用法错误
 *   run 子命令额外透传应用自己的退出码（125 = 需要图形宿主）
 * ============================================================ */

#include "slyzhost.h"

#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#ifdef _WIN32
#include <fcntl.h>
#include <io.h>
#include <windows.h>
#include <shellapi.h>
/* MinGW 在 -std=c++17（__STRICT_ANSI__）下会把 _setmode 的声明藏起来，
 * 但 crt 里符号确实存在。这里补一份原型，理由和 tools/slyz3c/slyz3_lsp.c
 * 里那段注释一致：stdio 必须切二进制，否则二进制内容会被改写。 */
extern "C" int _setmode(int _FileHandle, int _Mode);
#endif

extern "C" int slyzhost_run_image(const char* image_path, const char* workroot,
                                  long long max_steps, int gui_exit, int verbose);

namespace {

const char* kUsage =
    "slyzhost - SlyzCormin 的宿主侧工具（SlyzFS v2 读写 + SLYZ v3 本机运行）\n"
    "\n"
    "SlyzFS 的逻辑不在本程序里：它以 .slys 裸机模块的形态被加载进来，\n"
    "和 SaylterOS 内核跑的是同一份 slyzfs2.slyz3。因此需要一个模块文件，\n"
    "默认取 slyzhost.exe 同目录的 slyzfs2.slys，也可以用 --module 指定。\n"
    "\n"
    "卷命令：\n"
    "  slyzhost fs volumes --image <镜像> | --disk <n>\n"
    "  slyzhost fs info    --image <镜像> [--volume C|R|D]\n"
    "  slyzhost fs list    --image <镜像> [--volume C] --path <卷内路径>\n"
    "  slyzhost fs tree    --image <镜像> [--volume C] [--path <卷内路径>]\n"
    "  slyzhost fs stat    --image <镜像> [--volume C] --path <卷内路径>\n"
    "  slyzhost fs read    --image <镜像> [--volume C] --path <卷内路径>\n"
    "                      [--out <本地文件>] [--max <字节>]\n"
    "  slyzhost fs write   --image <镜像> [--volume C] --path <卷内路径>\n"
    "                      (--src <本地文件> | --text <内容>)\n"
    "  slyzhost fs mkdir   --image <镜像> [--volume C] --path <卷内路径>\n"
    "  slyzhost fs remove  --image <镜像> [--volume C] --path <卷内路径>\n"
    "  slyzhost fs rmdir   --image <镜像> [--volume C] --path <卷内路径>\n"
    "  slyzhost fs rename  --image <镜像> [--volume C] --path <原名> --to <新名>\n"
    "  slyzhost fs format  (--image <镜像> [--sectors 65536] | --disk <n>) --yes\n"
    "\n"
    "运行命令：\n"
    "  slyzhost run --file <app.slyz> [--workroot <目录>] [--max-steps <n>] [--gui-exit]\n"
    "\n"
    "通用选项：\n"
    "  --module <文件>  指定 slyzfs2.slys 的位置\n"
    "  --volume <C|R|D> 选择卷，默认 C（SYSTEM）\n"
    "  --readonly       以只读方式打开镜像（默认可写）\n"
    "  --create         镜像不存在时按 --sectors 创建（默认 65536 扇区 = 32MB）\n"
    "  --write          允许写物理盘（默认只读，需要管理员权限）\n"
    "  --yes            确认执行危险操作（目前只有 format 需要）\n"
    "  --verbose        打开额外的宿主与模块诊断\n"
    "\n"
    "卷内路径使用反斜杠，例如 slyz\\sys\\boot.slyz；根目录用空字符串。\n"
    "fs 子命令的 stdout 永远是一个 JSON 对象，原始字节只在 fs read 不带\n"
    "--out 时直接写 stdout。诊断信息一律走 stderr。\n";

/* 无值选项：出现即为 true */
bool is_flag(const std::string& key) {
    return key == "readonly" || key == "create" || key == "write" ||
           key == "verbose" || key == "gui-exit" || key == "help" ||
           key == "json" || key == "quiet" || key == "yes";
}

bool starts_with_dashes(const std::string& s) {
    return s.size() > 2 && s[0] == '-' && s[1] == '-';
}

void print_usage(std::FILE* stream) {
    std::fputs(kUsage, stream);
}

#ifdef _WIN32
/* ============================================================
 * UTF-8 命令行
 * ------------------------------------------------------------
 * MinGW 的 main(argc, argv) 拿到的参数是 CRT 用**当前 ANSI 代码页**
 * （中文环境是 GBK）转出来的窄字符串。如果命令行里带中文路径或中文
 * 内容，这里会得到 GBK 字节，而扩展侧寄来的是 UTF-8：
 *   · 25 字节 ASCII + 6 字节 UTF-8 中文 → 读进来变成 25 + 4（GBK）
 *   · 于是文件写短两字节，读回来是乱码
 * 这类问题在 ASCII 路径上完全不显形，只在中文里出现，必须从根上解决。
 *
 * 做法：直接读 UTF-16 命令行，自己切成 UTF-8 的 argv。
 * CommandLineToArgvW 的切分规则与 CRT 一致（含引号处理），所以
 * 引号包裹的空格参数不会被切错。
 * ============================================================ */

std::string wide_to_utf8(const wchar_t* text) {
    if (text == nullptr) return std::string();
    int need = WideCharToMultiByte(CP_UTF8, 0, text, -1, nullptr, 0, nullptr, nullptr);
    if (need <= 0) return std::string();
    std::string out((size_t)need - 1, '\0');
    if (need > 1) {
        WideCharToMultiByte(CP_UTF8, 0, text, -1, &out[0], need, nullptr, nullptr);
    }
    return out;
}

std::vector<std::string> read_utf8_argv() {
    int count = 0;
    LPWSTR* raw = CommandLineToArgvW(GetCommandLineW(), &count);
    std::vector<std::string> out;
    if (raw == nullptr) return out;
    out.reserve((size_t)count);
    for (int i = 0; i < count; i++) {
        out.push_back(wide_to_utf8(raw[i]));
    }
    LocalFree(raw);
    return out;
}
#endif

} /* namespace */

int main(int argc, char** argv) {
#ifdef _WIN32
    /* stdout 必须切二进制：fs read 会把镜像里的文件原样吐出来，
     * 文本模式会把 0x0A 翻成 0x0D 0x0A，直接污染二进制内容。 */
    _setmode(_fileno(stdout), _O_BINARY);

    /* 换成 UTF-8 的 argv。arg_storage 必须活到 main 结束：
     * argv 里存的是它内部缓冲区的指针。 */
    std::vector<std::string> arg_storage = read_utf8_argv();
    std::vector<char*> arg_pointers;
    arg_pointers.reserve(arg_storage.size());
    for (auto& item : arg_storage) {
        arg_pointers.push_back(item.data());
    }
    argc = (int)arg_pointers.size();
    argv = arg_pointers.data();
#endif

    if (argc < 2) {
        print_usage(stderr);
        return 2;
    }

    slyzhost::Args args;
    args.command = argv[1];

    if (args.command == "help" || args.command == "--help" || args.command == "-h") {
        print_usage(stdout);
        return 0;
    }
    if (args.command == "version" || args.command == "--version") {
        return slyzhost::run_version_command(args);
    }

    int index = 2;

    if (args.command == "fs") {
        if (index >= argc) {
            print_usage(stderr);
            return 2;
        }
        args.sub = argv[index];
        if (args.sub == "help" || args.sub == "--help") {
            print_usage(stdout);
            return 0;
        }
        index++;
    }

    /* 其余按 --key value / --key=value / --flag 解析。 */
    for (; index < argc; index++) {
        std::string token = argv[index];

        if (!starts_with_dashes(token)) {
            args.positional.push_back(token);
            continue;
        }

        std::string key = token.substr(2);
        std::string value;

        size_t eq = key.find('=');
        if (eq != std::string::npos) {
            value = key.substr(eq + 1);
            key = key.substr(0, eq);
            args.options.emplace_back(key, value);
            continue;
        }

        if (is_flag(key)) {
            args.options.emplace_back(key, std::string());
            continue;
        }

        if (index + 1 >= argc) {
            std::string err = "选项 --" + key + " 缺少取值";
            std::string json = slyzhost::make_error_json("args", err);
            std::fputs(json.c_str(), stdout);
            std::fputc('\n', stdout);
            std::fprintf(stderr, "slyzhost: %s\n", err.c_str());
            return 2;
        }

        value = argv[++index];
        args.options.emplace_back(key, value);
    }

    if (args.has("help")) {
        print_usage(stdout);
        return 0;
    }

    if (args.command == "fs") {
        return slyzhost::run_fs_command(args);
    }
    if (args.command == "run") {
        return slyzhost::run_run_command(args);
    }

    {
        std::string err = "未知命令：'" + args.command + "'。可用：fs / run / version / help";
        std::string json = slyzhost::make_error_json("args", err);
        std::fputs(json.c_str(), stdout);
        std::fputc('\n', stdout);
        std::fprintf(stderr, "slyzhost: %s\n", err.c_str());
    }
    return 2;
}

namespace slyzhost {

int run_version_command(const Args& args) {
    (void)args;

    JsonWriter w;
    w.begin_object();
    w.field_bool("ok", true);
    w.field_string("tool", "slyzhost");
    w.field_string("version", "1.1.0");
    w.field_string("engine", "slyzvm3 (src/kernel/slyzvm3.c)");
    w.field_string("fs", "SlyzFS v2 (src/fs/slyzfs2.slyz3 via .slys module)");
    w.field_string("image_formats", "SLYZ3BIN v3");
    w.field_string("volume_sources", "image, physical");
    w.end_object();

    std::fputs(w.text().c_str(), stdout);
    std::fputc('\n', stdout);
    std::fflush(stdout);
    return 0;
}

int run_run_command(const Args& args) {
    std::string file = args.get("file");
    if (file.empty()) {
        std::string err = "run 需要 --file <app.slyz>";
        std::string json = make_error_json("args", err);
        std::fputs(json.c_str(), stdout);
        std::fputc('\n', stdout);
        std::fprintf(stderr, "slyzhost: %s\n", err.c_str());
        return 2;
    }

    std::string workroot = args.get("workroot", ".");
    long long max_steps = args.get_int("max-steps", 60000000);
    int gui_exit = args.has("gui-exit") ? 1 : 0;
    int verbose = args.has("verbose") ? 1 : 0;

    return slyzhost_run_image(file.c_str(), workroot.c_str(), max_steps, gui_exit, verbose);
}

} /* namespace slyzhost */
