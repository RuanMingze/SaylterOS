/* ============================================================
 * run_cmd.c - 在开发机上以终端方式运行 SLYZ v3 应用
 * ------------------------------------------------------------
 * 指令语义一行都不在这里：全部来自 src/kernel/slyzvm3.c，和裸机
 * 内核解释器是同一份代码。本文件只提供 Slyz3Ops 的宿主侧实现，
 * 也就是"这台机器上，系统调用该落到哪儿"。
 *
 * 宿主策略（刻意保持保守）：
 *   - 文件类调用落在 --workroot 指定的目录里，且拒绝任何 ".." 组件。
 *     应用写盘只能写在自己那一亩地里，别把开发机的家目录点了。
 *   - 目录类调用声明为不支持，返回空数组而不是假装成功：让应用
 *     自己走"空目录"分支，比返回一个错的名字列表诚实。
 *   - GUI 类调用有两种策略：stub（空事件，跑够帧数就退出）与 exit
 *     （第一次要界面就退出并给出明确提示）。默认 stub，这样带
 *     screen 块的应用也能跑到逻辑层，看到 println 的输出。
 *
 * 输出约定：程序输出走 stdout，宿主诊断走 stderr。扩展把两者分开
 * 上色，不需要额外协议。
 * ============================================================ */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <time.h>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <wchar.h>
#else
#include <dirent.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

#include "slyz3.h"
#include "saylter_version.h"
#include "slyz_notify.h"

/* ============================================================
 * 全局状态
 * ============================================================ */

#define RUN_MAX_TEXT      (8u * 1024u * 1024u)
#define RUN_MAX_ENTRIES   512
/* 界面循环的帧数闸门。宿主没有事件源，每一帧都是纯空转，
 * 3000 帧足够让应用把初始化逻辑（读配置、算初值）跑完。 */
#define RUN_GUI_FRAME_CAP 3000

static char            g_root[1024] = ".";
static int             g_verbose = 0;
static int             g_gui_exit_on_present = 0;
/* 输出总量闸门。
 * 一个跑飞的程序（典型场景：stdin 关闭后交互循环疯狂刷提示符）
 * 可以在几秒内吐出几十 MB，把扩展的 Webview 直接顶死。这里设一个
 * 上限，超了就停：宁可让用户看到"输出被截断"，也不要让面板卡住。 */
#define RUN_MAX_OUTPUT    (8u * 1024u * 1024u)

static size_t          g_out_bytes = 0;
static int             g_out_clipped = 0;
static int             g_stdin_eof = 0;
static int             g_gui_frames = 0;
static int             g_gui_noticed = 0;
/* 是否见过 ui.markup。
 *
 * 注意不能用镜像头部的 GUI 标志来判断：slyz3c 给每个应用都合成了一个
 * 带 ui.present 的 __main 循环，因此 flags bit0 对所有镜像都是 1，
 * hello 和 settings 在这件事上没有区别。真正能区分的是"应用有没有
 * 描述过界面"——只有 screen / style 块会让编译器发出 ui.markup。 */
static int             g_saw_markup = 0;
static int64_t         g_max_steps = 60000000;
static struct Slyz3Vm *g_vm = NULL;
static uint64_t        g_start_ms = 0;

static void say(const char *text) {
    if (!text) return;
    fprintf(stderr, "slyzhost: %s\n", text);
}

static uint64_t now_ms(void) {
#ifdef _WIN32
    return (uint64_t)GetTickCount64();
#else
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000ull + (uint64_t)(ts.tv_nsec / 1000000);
#endif
}

/* ============================================================
 * UTF-8 <-> 宽字符
 * ------------------------------------------------------------
 * Windows 的 ANSI API 处理中文路径会按当前代码页解释，用户在扩展里
 * 指定的工作目录只要带中文就会打不开。这里统一走宽字符 API，
 * 路径在边界处转换一次，内部一律用 UTF-8。
 * ============================================================ */

#ifdef _WIN32
static int utf8_to_wide(const char *src, wchar_t *dst, int cap) {
    if (!src || !dst || cap <= 0) return 0;
    int n = MultiByteToWideChar(CP_UTF8, 0, src, -1, dst, cap);
    if (n <= 0) {
        dst[0] = L'\0';
        return 0;
    }
    return 1;
}

static int wide_to_utf8(const wchar_t *src, char *dst, int cap) {
    if (!src || !dst || cap <= 0) return 0;
    int n = WideCharToMultiByte(CP_UTF8, 0, src, -1, dst, cap, NULL, NULL);
    if (n <= 0) {
        dst[0] = '\0';
        return 0;
    }
    return 1;
}

static FILE *open_utf8(const char *path, const wchar_t *mode) {
    wchar_t wpath[2048];
    if (!utf8_to_wide(path, wpath, 2048)) return NULL;
    return _wfopen(wpath, mode);
}
#else
static FILE *open_utf8(const char *path, const char *mode) {
    return fopen(path, mode);
}
#endif

/* ============================================================
 * 卷路径 -> 宿主路径
 * ------------------------------------------------------------
 * 应用写的是 SlyzFS 风格路径（slyz\sys\boot.slyz）。这里做三件事：
 *   1. 分隔符统一成 '/'，压掉重复分隔符；
 *   2. 拒绝任何 ".." 组件 —— 这是唯一能越出工作根目录的写法；
 *   3. 与 g_root 拼起来。
 * 返回 0 表示路径不合法，调用方按"文件不存在"处理。
 * ============================================================ */

static int host_path(const char *vpath, char *out, int cap) {
    char norm[1024];
    int n = 0;

    if (!vpath) return 0;

    for (const char *p = vpath; *p && n < (int)sizeof(norm) - 1; p++) {
        char c = *p;
        if (c == '\\') c = '/';
        if (c == '/' && (n == 0 || norm[n - 1] == '/')) continue;
        norm[n++] = c;
    }
    while (n > 0 && norm[n - 1] == '/') n--;
    norm[n] = '\0';

    /* 逐组件检查 ".." */
    {
        const char *p = norm;
        while (*p) {
            const char *q = p;
            while (*q && *q != '/') q++;
            int len = (int)(q - p);
            if (len == 2 && p[0] == '.' && p[1] == '.') {
                say("拒绝含 '..' 的路径：越出工作根目录");
                return 0;
            }
            if (len == 0 && *q == '/') return 0;
            p = (*q) ? q + 1 : q;
        }
    }

    if (norm[0] == '\0') {
        snprintf(out, (size_t)cap, "%s", g_root);
        return 1;
    }
    snprintf(out, (size_t)cap, "%s/%s", g_root, norm);
    return 1;
}

/* ============================================================
 * 宿主文件操作
 * ============================================================ */

static char *read_text_file(const char *host, int *out_len, size_t max)
{
    FILE *f = open_utf8(host
#ifdef _WIN32
                        , L"rb"
#else
                        , "rb"
#endif
                        );
    if (!f) return NULL;

    if (fseek(f, 0, SEEK_END) != 0) { fclose(f); return NULL; }
    long long size = (long long)ftell(f);
    if (size < 0) { fclose(f); return NULL; }
    rewind(f);

    if ((unsigned long long)size > (unsigned long long)max) {
        fclose(f);
        say("文件超过宿主读取上限，已拒绝");
        return NULL;
    }

    char *buf = (char *)malloc((size_t)size + 1);
    if (!buf) { fclose(f); return NULL; }

    size_t got = (size > 0) ? fread(buf, 1, (size_t)size, f) : 0;
    fclose(f);

    if ((long long)got != size) {
        free(buf);
        return NULL;
    }
    buf[got] = '\0';
    if (out_len) *out_len = (int)got;
    return buf;
}

static int write_text_file(const char *host, const char *data, int len) {
    FILE *f = open_utf8(host
#ifdef _WIN32
                        , L"wb"
#else
                        , "wb"
#endif
                        );
    if (!f) return -1;
    size_t put = (len > 0) ? fwrite(data, 1, (size_t)len, f) : 0;
    int close_rc = fclose(f);
    if (close_rc != 0) return -1;
    if ((int)put != len) return -1;
    return len;
}

static int path_exists(const char *host) {
#ifdef _WIN32
    wchar_t wpath[2048];
    if (!utf8_to_wide(host, wpath, 2048)) return 0;
    return GetFileAttributesW(wpath) != INVALID_FILE_ATTRIBUTES;
#else
    struct stat st;
    return stat(host, &st) == 0;
#endif
}

/* 目录项：名字 + 是否目录 */
typedef struct {
    char name[256];
    int  is_dir;
    int64_t size;
} HostEntry;

static int list_host_dir(const char *host, HostEntry *out, int cap) {
    int count = 0;

#ifdef _WIN32
    wchar_t wdir[2048];
    if (!utf8_to_wide(host, wdir, 2048)) return -1;
    wchar_t pattern[2100];
    _snwprintf(pattern, 2100, L"%s\\*", wdir);

    WIN32_FIND_DATAW data;
    HANDLE h = FindFirstFileW(pattern, &data);
    if (h == INVALID_HANDLE_VALUE) return -1;

    do {
        if (wcscmp(data.cFileName, L".") == 0) continue;
        if (wcscmp(data.cFileName, L"..") == 0) continue;
        if (count >= cap) break;

        char name[256];
        if (!wide_to_utf8(data.cFileName, name, (int)sizeof(name))) continue;

        strncpy(out[count].name, name, sizeof(out[count].name) - 1);
        out[count].name[sizeof(out[count].name) - 1] = '\0';
        out[count].is_dir = (data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) ? 1 : 0;
        out[count].size = ((int64_t)data.nFileSizeHigh << 32) | (int64_t)data.nFileSizeLow;
        count++;
    } while (FindNextFileW(h, &data));

    FindClose(h);
    return count;
#else
    DIR *d = opendir(host);
    if (!d) return -1;
    struct dirent *ent;
    while ((ent = readdir(d)) != NULL) {
        if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0) continue;
        if (count >= cap) break;
        strncpy(out[count].name, ent->d_name, sizeof(out[count].name) - 1);
        out[count].name[sizeof(out[count].name) - 1] = '\0';

        char child[2048];
        snprintf(child, sizeof(child), "%s/%s", host, ent->d_name);
        struct stat st;
        if (stat(child, &st) == 0) {
            out[count].is_dir = S_ISDIR(st.st_mode) ? 1 : 0;
            out[count].size = (int64_t)st.st_size;
        } else {
            out[count].is_dir = 0;
            out[count].size = 0;
        }
        count++;
    }
    closedir(d);
    return count;
#endif
}

static int remove_host(const char *host) {
#ifdef _WIN32
    wchar_t wpath[2048];
    if (!utf8_to_wide(host, wpath, 2048)) return -1;
    return DeleteFileW(wpath) ? 0 : -1;
#else
    return remove(host) == 0 ? 0 : -1;
#endif
}

static int rmdir_host(const char *host) {
#ifdef _WIN32
    wchar_t wpath[2048];
    if (!utf8_to_wide(host, wpath, 2048)) return -1;
    return RemoveDirectoryW(wpath) ? 0 : -1;
#else
    return rmdir(host) == 0 ? 0 : -1;
#endif
}

static int mkdir_host(const char *host) {
#ifdef _WIN32
    wchar_t wpath[2048];
    if (!utf8_to_wide(host, wpath, 2048)) return -1;
    if (CreateDirectoryW(wpath, NULL)) return 0;
    return (GetLastError() == ERROR_ALREADY_EXISTS) ? 0 : -1;
#else
    if (mkdir(host, 0755) == 0) return 0;
    return (errno == EEXIST) ? 0 : -1;
#endif
}

/* ============================================================
 * 值辅助
 * ============================================================ */

static const char *arg_str(struct SlyzVal *args, uint16_t argc, int index, int *len) {
    if (index < 0 || index >= (int)argc) {
        if (len) *len = 0;
        return "";
    }
    const char *s = slyz_val_str(&args[index], len);
    if (!s) {
        if (len) *len = 0;
        return "";
    }
    return s;
}

static int64_t arg_int(struct SlyzVal *args, uint16_t argc, int index) {
    if (index < 0 || index >= (int)argc) return 0;
    if (args[index].type == SLYZ_T_INT) return args[index].u.i;

    if (args[index].type == SLYZ_T_STR) {
        int len = 0;
        const char *s = slyz_val_str(&args[index], &len);
        if (!s) return 0;
        int i = 0;
        int neg = 0;
        int64_t v = 0;
        if (i < len && (s[i] == '-' || s[i] == '+')) { neg = (s[i] == '-'); i++; }
        while (i < len && s[i] >= '0' && s[i] <= '9') { v = v * 10 + (s[i] - '0'); i++; }
        return neg ? -v : v;
    }
    if (args[index].type == SLYZ_T_ARR) return (int64_t)slyz_val_arr_len(&args[index]);
    return 0;
}

/* 输出闸门。返回 1 表示还可以继续写。
 * 超限后立刻请求 VM 退出，并把退出码定成 126，让扩展能和
 * "正常结束(0)""运行时错误(3)""步数超限(124)""需要图形宿主(125)"区分开。 */
static int output_allowed(size_t n) {
    if (g_out_clipped) return 0;
    g_out_bytes += n;
    if (g_out_bytes > RUN_MAX_OUTPUT) {
        g_out_clipped = 1;
        say("输出超过 8MB，已停止应用（是不是有无限打印的循环？）");
        if (g_vm) slyz3vm_request_exit(g_vm, 126);
        return 0;
    }
    return 1;
}

static void emit_value(struct SlyzVal *v, FILE *stream, int newline) {
    char buf[1024];
    /* vm 参数在 render_value 里只做透传，永远不访问，传 NULL 是安全的。
     * 这里不能传 Slyz3Vm*：两者布局不同，一旦未来 render_value 用到 vm
     * 就会读到错误字段。保持 NULL 反而更诚实。 */
    int n = slyz_val_to_text(NULL, v, buf, (int)sizeof(buf));
    if (n > 0 && output_allowed((size_t)n)) {
        fwrite(buf, 1, (size_t)n, stream);
    }
    if (newline && output_allowed(1)) {
        fputc('\n', stream);
    }
    fflush(stream);
}

/* ============================================================
 * 配置（etc/system.cfg）
 * ============================================================ */

static int cfg_get(const char *key, char *out, int cap) {
    char host[2048];
    if (cap <= 0) return 0;
    out[0] = '\0';
    if (!host_path("etc/system.cfg", host, (int)sizeof(host))) return 0;

    char *data = read_text_file(host, NULL, RUN_MAX_TEXT);
    if (!data) return 0;

    int key_len = (int)strlen(key);
    int found = 0;
    char *line = data;

    while (line && *line) {
        char *nl = strchr(line, '\n');
        if (nl) *nl = '\0';

        if (line[0] != '#' && line[0] != '\0') {
            char *eq = strchr(line, '=');
            if (eq && (int)(eq - line) == key_len && memcmp(line, key, (size_t)key_len) == 0) {
                char *v = eq + 1;
                while (*v == ' ' || *v == '\t') v++;
                int end = (int)strlen(v);
                while (end > 0 && (v[end - 1] == '\r' || v[end - 1] == ' ' || v[end - 1] == '\t')) {
                    v[--end] = '\0';
                }
                strncpy(out, v, (size_t)cap - 1);
                out[cap - 1] = '\0';
                found = 1;
                break;
            }
        }

        line = nl ? nl + 1 : NULL;
    }

    free(data);
    return found;
}

static int cfg_set(const char *key, const char *value) {
    char host[2048];
    if (!host_path("etc/system.cfg", host, (int)sizeof(host))) return -1;

    char *data = read_text_file(host, NULL, RUN_MAX_TEXT);
    size_t cap_out = (data ? strlen(data) : 0) + strlen(key) + strlen(value) + 64;
    char *out = (char *)malloc(cap_out);
    if (!out) { free(data); return -1; }

    size_t o = 0;
    int replaced = 0;
    int key_len = (int)strlen(key);

    if (data) {
        char *line = data;
        while (line && *line) {
            char *nl = strchr(line, '\n');
            int had_nl = (nl != NULL);
            if (nl) *nl = '\0';

            char *eq = strchr(line, '=');
            if (!replaced && eq && (int)(eq - line) == key_len &&
                memcmp(line, key, (size_t)key_len) == 0) {
                o += (size_t)snprintf(out + o, cap_out - o, "%s=%s", key, value);
                if (had_nl) out[o++] = '\n';
                replaced = 1;
            } else if (line[0] != '\0') {
                o += (size_t)snprintf(out + o, cap_out - o, "%s", line);
                if (had_nl) out[o++] = '\n';
            }

            line = nl ? nl + 1 : NULL;
        }
    }

    if (!replaced) {
        o += (size_t)snprintf(out + o, cap_out - o, "%s=%s\n", key, value);
    }

    int rc = write_text_file(host, out, (int)o);
    free(out);
    free(data);
    return rc >= 0 ? 0 : -1;
}

/* ============================================================
 * 版本文案
 * ------------------------------------------------------------
 * 与内核 slyz3_tty.c 的 slyz_ver_info_text 保持同一份措辞。
 * 这里不能直接链内核那份实现（它拖着整个 tty 栈），所以文案在
 * 两处各写一遍；改动版本语义时两边都要动。
 * ============================================================ */

static const char *ver_text(int key) {
    switch (key) {
    case SLE_VER_PRODUCT:      return "SaylterOS";
    case SLE_VER_VERSION:      return SAYLTER_VERSION;
    case SLE_VER_BUILD_NUMBER: return SAYLTER_BUILD_NUMBER;
    case SLE_VER_ARCH:         return SAYLTER_VERSION_ARCH;
    case SLE_VER_EDITION:      return SAYLTER_EDITION_NAME;
    case SLE_VER_COPYRIGHT:    return "© 2026 Ruanftrix。保留所有权利。";
    case SLE_VER_LICENSE_NOTE:
        return "SaylterOS " SAYLTER_EDITION_NAME
               " 操作系统及其用户界面受《中华人民共和国著作权法》"
               "及其他适用法律保护。";
    default:                   return "";
    }
}

/* ============================================================
 * 系统调用分发
 * ============================================================ */

/* ---------------- 命令行宿主的通知表 ----------------
 * 这个宿主没有桌面通知中心，但 notify.* 不能因此变成"静默无效"：
 * 脚本在真机与命令行上的行为必须一致到"能看见结果"。
 * 这里完整实现草稿构建与历史查询，提交时把通知打一行到 stdout，
 * 并保留最近 64 条供 list / count / read / remove 查询。
 *
 * 能力边界（如实写在代码里，不假装支持）：
 *   - 没有点击来源，pending 永远为空；
 *   - 没有窗口事件队列，notify.hook 返回 -1；
 *   - delivery 三档在这里都不产生额外行为，只记录下来。
 */
#define HOST_NOTIFY_MAX 64

struct HostNotifyRec {
    uint32_t id;
    uint32_t delivery;
    uint32_t read;
    uint32_t buttons;
    char     app[SAYLTER_NOTIFY_APP_MAX];
    char     title[SAYLTER_NOTIFY_TITLE_MAX];
    char     body[SAYLTER_NOTIFY_BODY_MAX];
    char     button_text[SAYLTER_NOTIFY_BTN_MAX][SAYLTER_NOTIFY_BTN_TEXT];
};

static struct HostNotifyRec g_notify[HOST_NOTIFY_MAX];
static int      g_notify_n = 0;
static uint32_t g_notify_next = 1;
static struct SlyzNotifyDraft g_ndrafts[SLYZ_NOTIFY_DRAFT_MAX];

static int64_t args_i(struct SlyzVal *args, uint16_t argc, int i) {
    if (!args || i < 0 || i >= (int)argc) return 0;
    return args[i].u.i;
}

static void host_copy(char *dst, const char *src, int cap) {
    int i = 0;
    if (cap <= 0) return;
    while (src && src[i] && i < cap - 1) {
        dst[i] = src[i];
        i++;
    }
    dst[i] = '\0';
}

/* 把一条通知打成一行动画友好的文本。多行正文压成一行，
 * 命令行里换行会把下一条输出挤到看不见的地方。 */
static void host_notify_print(const struct HostNotifyRec *r) {
    if (!output_allowed(1)) return;
    printf("[notify #%u] %s: %s", (unsigned)r->id, r->app,
           r->title[0] ? r->title : "");
    if (r->body[0]) {
        printf(" - ");
        for (const char *p = r->body; *p; p++) {
            fputc(*p == '\n' ? ' ' : *p, stdout);
        }
    }
    if (r->buttons > 0) {
        printf("  [");
        for (uint32_t b = 0; b < r->buttons; b++) {
            printf("%s%s", b ? " | " : "", r->button_text[b]);
        }
        printf("]");
    }
    printf("\n");
    fflush(stdout);
}

static int host_notify_push(const struct SaylterNotifySend *req) {
    if (g_notify_n >= HOST_NOTIFY_MAX) {
        for (int i = 0; i + 1 < g_notify_n; i++) g_notify[i] = g_notify[i + 1];
        g_notify_n--;
    }
    struct HostNotifyRec *r = &g_notify[g_notify_n++];
    memset(r, 0, sizeof(*r));
    r->id = g_notify_next++;
    r->delivery = req->delivery;
    r->buttons = req->buttons;
    host_copy(r->app, "slyzrun-cli", SAYLTER_NOTIFY_APP_MAX);
    host_copy(r->title, req->title, SAYLTER_NOTIFY_TITLE_MAX);
    host_copy(r->body, req->body, SAYLTER_NOTIFY_BODY_MAX);
    for (uint32_t b = 0; b < req->buttons && b < SAYLTER_NOTIFY_BTN_MAX; b++) {
        host_copy(r->button_text[b], req->button_text[b], SAYLTER_NOTIFY_BTN_TEXT);
    }
    host_notify_print(r);
    return (int)r->id;
}

static struct HostNotifyRec *host_notify_find(uint32_t id) {
    for (int i = 0; i < g_notify_n; i++) {
        if (g_notify[i].id == id) return &g_notify[i];
    }
    return NULL;
}

static int host_notify_drop(uint32_t id) {
    for (int i = 0; i < g_notify_n; i++) {
        if (g_notify[i].id != id) continue;
        for (int k = i; k + 1 < g_notify_n; k++) g_notify[k] = g_notify[k + 1];
        g_notify_n--;
        return 1;
    }
    return 0;
}

static int host_sys(struct Slyz3Vm *vm, uint16_t id,
                    struct SlyzVal *args, uint16_t argc,
                    struct SlyzVal *ret) {
    switch (id) {

    case SLE_SYS_PRINT:
        if (argc >= 1) emit_value(&args[0], stdout, 0);
        slyz3_ret_nil(ret);
        return 0;

    case SLE_SYS_PRINTLN:
        if (argc >= 1) emit_value(&args[0], stdout, 1);
        else if (output_allowed(1)) { fputc('\n', stdout); fflush(stdout); }
        slyz3_ret_nil(ret);
        return 0;

    case SLE_SYS_EPRINT:
        if (argc >= 1) emit_value(&args[0], stderr, 1);
        slyz3_ret_nil(ret);
        return 0;

    /* ---------------- 通知（T2） ---------------- */

    case SLE_SYS_NOTIFY_BEGIN:
        slyz3_ret_int(ret, (int64_t)slyz_notify_begin(g_ndrafts));
        return 0;

    case SLE_SYS_NOTIFY_TITLE:
    case SLE_SYS_NOTIFY_BODY:
    case SLE_SYS_NOTIFY_ICON:
    case SLE_SYS_NOTIFY_IMAGE: {
        struct SlyzNotifyDraft *d =
            slyz_notify_draft(g_ndrafts, (int)args_i(args, argc, 0));
        const char *s = arg_str(args, argc, 1, NULL);
        if (!d || !s) { slyz3_ret_int(ret, -1); return 0; }

        char *dst = d->req.title;
        int cap = SAYLTER_NOTIFY_TITLE_MAX;
        if (id == SLE_SYS_NOTIFY_BODY) {
            dst = d->req.body;
            cap = SAYLTER_NOTIFY_BODY_MAX;
        } else if (id == SLE_SYS_NOTIFY_ICON) {
            dst = d->req.icon;
            cap = SAYLTER_NOTIFY_ICON_MAX;
        } else if (id == SLE_SYS_NOTIFY_IMAGE) {
            dst = d->req.image;
            cap = SAYLTER_NOTIFY_IMAGE_MAX;
        }
        slyz3_ret_int(ret, slyz_notify_set(dst, cap, s, -1) == 0 ? 0 : -1);
        return 0;
    }

    case SLE_SYS_NOTIFY_BUTTON: {
        struct SlyzNotifyDraft *d =
            slyz_notify_draft(g_ndrafts, (int)args_i(args, argc, 0));
        const char *s = arg_str(args, argc, 1, NULL);
        if (!d || !s) { slyz3_ret_int(ret, -1); return 0; }
        slyz3_ret_int(ret, (int64_t)slyz_notify_add_button(d, s, -1));
        return 0;
    }

    case SLE_SYS_NOTIFY_DELIVERY: {
        struct SlyzNotifyDraft *d =
            slyz_notify_draft(g_ndrafts, (int)args_i(args, argc, 0));
        if (!d) { slyz3_ret_int(ret, -1); return 0; }
        slyz3_ret_int(ret, (int64_t)slyz_notify_set_delivery(
                          d, (int)args_i(args, argc, 1)));
        return 0;
    }

    case SLE_SYS_NOTIFY_TTL: {
        struct SlyzNotifyDraft *d =
            slyz_notify_draft(g_ndrafts, (int)args_i(args, argc, 0));
        if (!d) { slyz3_ret_int(ret, -1); return 0; }
        slyz3_ret_int(ret, (int64_t)slyz_notify_set_ttl(
                          d, args_i(args, argc, 1)));
        return 0;
    }

    case SLE_SYS_NOTIFY_SEND: {
        struct SlyzNotifyDraft *d =
            slyz_notify_draft(g_ndrafts, (int)args_i(args, argc, 0));
        if (!d) { slyz3_ret_int(ret, -1); return 0; }
        if (!slyz_notify_ready(d)) {
            slyz_notify_release(d);
            slyz3_ret_int(ret, -1);
            return 0;
        }
        int nid = host_notify_push(&d->req);
        slyz_notify_release(d);
        slyz3_ret_int(ret, (int64_t)nid);
        return 0;
    }

    case SLE_SYS_NOTIFY_HOOK:
        /* 命令行宿主没有事件队列可回投，绑定请求如实拒绝。 */
        slyz3_ret_int(ret, -1);
        return 0;

    case SLE_SYS_NOTIFY_CANCEL:
    case SLE_SYS_NOTIFY_REMOVE:
        slyz3_ret_int(ret, (int64_t)host_notify_drop(
                          (uint32_t)args_i(args, argc, 0)));
        return 0;

    case SLE_SYS_NOTIFY_COUNT:
        slyz3_ret_int(ret, (int64_t)g_notify_n);
        return 0;

    case SLE_SYS_NOTIFY_READ: {
        struct HostNotifyRec *r =
            host_notify_find((uint32_t)args_i(args, argc, 0));
        if (!r) { slyz3_ret_int(ret, 0); return 0; }
        r->read = 1;
        slyz3_ret_int(ret, 1);
        return 0;
    }

    case SLE_SYS_NOTIFY_LIST: {
        int idx = (int)args_i(args, argc, 0);
        if (idx < 0 || idx >= g_notify_n) { slyz3_ret_nil(ret); return 0; }
        struct HostNotifyRec *r = &g_notify[g_notify_n - 1 - idx];

        if (!slyz3_ret_arr(vm, ret, SLE_NOTIFY_FIELDS)) return -1;
        struct SlyzVal v;
        v.type = SLYZ_T_INT;
        v.aux = 0;
        v.u.i = (int64_t)r->id;
        slyz3_arr_set(vm, ret, SLE_NOTIFY_F_ID, v);
        v.u.i = (int64_t)r->buttons;
        slyz3_arr_set(vm, ret, SLE_NOTIFY_F_BUTTONS, v);
        v.u.i = (int64_t)r->read;
        slyz3_arr_set(vm, ret, SLE_NOTIFY_F_READ, v);
        v.u.i = (int64_t)r->delivery;
        slyz3_arr_set(vm, ret, SLE_NOTIFY_F_DELIVERY, v);

        struct SlyzVal s;
        if (slyz3_ret_str(vm, &s, r->app, -1)) {
            slyz3_arr_set(vm, ret, SLE_NOTIFY_F_APP, s);
            slyz3_val_release(vm, s);
        }
        if (slyz3_ret_str(vm, &s, r->title, -1)) {
            slyz3_arr_set(vm, ret, SLE_NOTIFY_F_TITLE, s);
            slyz3_val_release(vm, s);
        }
        if (slyz3_ret_str(vm, &s, r->body, -1)) {
            slyz3_arr_set(vm, ret, SLE_NOTIFY_F_BODY, s);
            slyz3_val_release(vm, s);
        }
        return 0;
    }

    case SLE_SYS_NOTIFY_PENDING:
        /* 没有点击来源，队列永远是空的。返回 nil 而不是 0：
         * 脚本里 `if (x == nil)` 与内核宿主的行为完全一致。 */
        slyz3_ret_nil(ret);
        return 0;

    case SLE_SYS_NOTIFY_LAUNCH:
        if (!slyz3_ret_str(vm, ret, "", 0)) return -1;
        return 0;

    case SLE_SYS_INPUT: {
        const char *prompt = arg_str(args, argc, 0, NULL);
        char line[512];
        /* 已经 EOF 过就不要再打提示符：退出请求要等当前 step 窗口
         * 结束才生效，这期间应用还会反复调用 input，重复打印会把
         * 面板刷满同一条 "slyzfs>"。 */
        if (g_stdin_eof) {
            slyz3vm_request_exit(vm, 0);
            if (!slyz3_ret_str(vm, ret, "", 0)) return -1;
            return 0;
        }

        if (prompt && *prompt && output_allowed(strlen(prompt))) {
            fputs(prompt, stdout);
            fflush(stdout);
        }
        if (!fgets(line, (int)sizeof(line), stdin)) {
            /* stdin 关闭。终端里的等价物是 Ctrl+D —— 用户不会再输入了，
             * 与其让交互循环拿着空串空转到步数上限，不如按"用户结束"
             * 正常退出。扩展关掉输入流时就是这个语义。 */
            g_stdin_eof = 1;
            say("标准输入已关闭，按用户结束处理");
            slyz3vm_request_exit(vm, 0);
            line[0] = '\0';
        }
        size_t len = strlen(line);
        while (len > 0 && (line[len - 1] == '\n' || line[len - 1] == '\r')) {
            line[--len] = '\0';
        }
        if (!slyz3_ret_str(vm, ret, line, (int)len)) return -1;
        return 0;
    }

    /* ---------------- 文件 ---------------- */

    case SLE_SYS_FS_READ: {
        const char *vpath = arg_str(args, argc, 0, NULL);
        char host[2048];
        if (!host_path(vpath, host, (int)sizeof(host))) {
            slyz3_ret_nil(ret);
            return 0;
        }
        int len = 0;
        char *data = read_text_file(host, &len, RUN_MAX_TEXT);
        if (!data) {
            slyz3_ret_nil(ret);
            return 0;
        }
        int ok = slyz3_ret_str(vm, ret, data, len);
        free(data);
        return ok ? 0 : -1;
    }

    case SLE_SYS_FS_WRITE: {
        const char *vpath = arg_str(args, argc, 0, NULL);
        int len = 0;
        const char *text = arg_str(args, argc, 1, &len);
        char host[2048];
        if (!host_path(vpath, host, (int)sizeof(host))) {
            slyz3_ret_int(ret, -1);
            return 0;
        }
        slyz3_ret_int(ret, (int64_t)write_text_file(host, text, len));
        return 0;
    }

    case SLE_SYS_FS_EXISTS: {
        const char *vpath = arg_str(args, argc, 0, NULL);
        char host[2048];
        if (!host_path(vpath, host, (int)sizeof(host))) {
            slyz3_ret_int(ret, 0);
            return 0;
        }
        slyz3_ret_int(ret, path_exists(host) ? 1 : 0);
        return 0;
    }

    case SLE_SYS_FS_REMOVE: {
        const char *vpath = arg_str(args, argc, 0, NULL);
        char host[2048];
        if (!host_path(vpath, host, (int)sizeof(host))) {
            slyz3_ret_int(ret, -1);
            return 0;
        }
        slyz3_ret_int(ret, (int64_t)remove_host(host));
        return 0;
    }

    case SLE_SYS_FS_MKDIR: {
        const char *vpath = arg_str(args, argc, 0, NULL);
        char host[2048];
        if (!host_path(vpath, host, (int)sizeof(host))) {
            slyz3_ret_int(ret, -1);
            return 0;
        }
        slyz3_ret_int(ret, (int64_t)mkdir_host(host));
        return 0;
    }

    case SLE_SYS_FS_RMDIR: {
        const char *vpath = arg_str(args, argc, 0, NULL);
        char host[2048];
        if (!host_path(vpath, host, (int)sizeof(host))) {
            slyz3_ret_int(ret, -1);
            return 0;
        }
        slyz3_ret_int(ret, (int64_t)rmdir_host(host));
        return 0;
    }

    case SLE_SYS_FS_LIST: {
        const char *vpath = arg_str(args, argc, 0, NULL);
        char host[2048];
        HostEntry entries[RUN_MAX_ENTRIES];

        if (!host_path(vpath, host, (int)sizeof(host))) {
            if (!slyz3_ret_arr(vm, ret, 0)) return -1;
            return 0;
        }
        int count = list_host_dir(host, entries, RUN_MAX_ENTRIES);
        if (count < 0) count = 0;

        if (!slyz3_ret_arr(vm, ret, count)) return -1;
        for (int i = 0; i < count; i++) {
            struct SlyzVal item;
            if (!slyz3_ret_str(vm, &item, entries[i].name, (int)strlen(entries[i].name))) return -1;
            slyz3_arr_set(vm, ret, i, item);
        }
        return 0;
    }

    case SLE_SYS_FS_ENTRIES: {
        const char *vpath = arg_str(args, argc, 0, NULL);
        char host[2048];
        HostEntry entries[RUN_MAX_ENTRIES];

        if (!host_path(vpath, host, (int)sizeof(host))) {
            if (!slyz3_ret_arr(vm, ret, 0)) return -1;
            return 0;
        }
        int count = list_host_dir(host, entries, RUN_MAX_ENTRIES);
        if (count < 0) count = 0;

        if (!slyz3_ret_arr(vm, ret, count)) return -1;
        for (int i = 0; i < count; i++) {
            struct SlyzVal row;
            if (!slyz3_ret_arr(vm, &row, 3)) return -1;

            struct SlyzVal name;
            if (!slyz3_ret_str(vm, &name, entries[i].name, (int)strlen(entries[i].name))) return -1;
            slyz3_arr_set(vm, &row, 0, name);

            struct SlyzVal type;
            type.type = SLYZ_T_INT;
            type.aux = 0;
            type.u.i = entries[i].is_dir ? 2 : 1;
            slyz3_arr_set(vm, &row, 1, type);

            struct SlyzVal size;
            size.type = SLYZ_T_INT;
            size.aux = 0;
            size.u.i = entries[i].size;
            slyz3_arr_set(vm, &row, 2, size);

            slyz3_arr_set(vm, ret, i, row);
        }
        return 0;
    }

    case SLE_SYS_FS_COPY:
    case SLE_SYS_FS_MOVE: {
        const char *src_vol = arg_str(args, argc, 0, NULL);
        const char *dst_vol = arg_str(args, argc, 1, NULL);
        char src[2048];
        char dst[2048];

        if (!host_path(src_vol, src, (int)sizeof(src)) ||
            !host_path(dst_vol, dst, (int)sizeof(dst))) {
            slyz3_ret_int(ret, -1);
            return 0;
        }

        int len = 0;
        char *data = read_text_file(src, &len, RUN_MAX_TEXT);
        if (!data) {
            slyz3_ret_int(ret, -1);
            return 0;
        }
        int put = write_text_file(dst, data, len);
        free(data);

        if (put >= 0 && id == SLE_SYS_FS_MOVE) {
            remove_host(src);
        }
        slyz3_ret_int(ret, (int64_t)put);
        return 0;
    }

    /* ---------------- 配置 ---------------- */

    case SLE_SYS_CFG_GET: {
        const char *key = arg_str(args, argc, 0, NULL);
        char buf[512];
        if (!cfg_get(key, buf, (int)sizeof(buf))) {
            slyz3_ret_str(vm, ret, "", 0);
            return 0;
        }
        return slyz3_ret_str(vm, ret, buf, (int)strlen(buf)) ? 0 : -1;
    }

    case SLE_SYS_CFG_SET: {
        const char *key = arg_str(args, argc, 0, NULL);
        const char *value = arg_str(args, argc, 1, NULL);
        slyz3_ret_int(ret, (int64_t)cfg_set(key, value));
        return 0;
    }

    case SLE_SYS_CFG_KEYS: {
        char host[2048];
        if (!host_path("etc/system.cfg", host, (int)sizeof(host))) {
            if (!slyz3_ret_arr(vm, ret, 0)) return -1;
            return 0;
        }
        char *data = read_text_file(host, NULL, RUN_MAX_TEXT);
        if (!data) {
            if (!slyz3_ret_arr(vm, ret, 0)) return -1;
            return 0;
        }

        char keys[64][128];
        int count = 0;
        char *line = data;
        while (line && *line && count < 64) {
            char *nl = strchr(line, '\n');
            if (nl) *nl = '\0';
            if (line[0] != '#' && line[0] != '\0') {
                char *eq = strchr(line, '=');
                if (eq) {
                    int len = (int)(eq - line);
                    if (len > 0 && len < 128) {
                        memcpy(keys[count], line, (size_t)len);
                        keys[count][len] = '\0';
                        count++;
                    }
                }
            }
            line = nl ? nl + 1 : NULL;
        }

        int ok = slyz3_ret_arr(vm, ret, count);
        if (ok) {
            for (int i = 0; i < count; i++) {
                struct SlyzVal item;
                if (!slyz3_ret_str(vm, &item, keys[i], (int)strlen(keys[i]))) {
                    ok = 0;
                    break;
                }
                slyz3_arr_set(vm, ret, i, item);
            }
        }
        free(data);
        return ok ? 0 : -1;
    }

    /* ---------------- 时间 ---------------- */

    case SLE_SYS_TIME_NOW:
        slyz3_ret_int(ret, (int64_t)time(NULL));
        return 0;

    case SLE_SYS_TIME_MS:
        slyz3_ret_int(ret, (int64_t)(now_ms() - g_start_ms));
        return 0;

    case SLE_SYS_TIME_TEXT: {
        time_t t = time(NULL);
        struct tm tmv;
#ifdef _WIN32
        localtime_s(&tmv, &t);
#else
        localtime_r(&t, &tmv);
#endif
        char buf[16];
        snprintf(buf, sizeof(buf), "%02d:%02d:%02d", tmv.tm_hour, tmv.tm_min, tmv.tm_sec);
        return slyz3_ret_str(vm, ret, buf, (int)strlen(buf)) ? 0 : -1;
    }

    case SLE_SYS_DATE_TEXT: {
        time_t t = time(NULL);
        struct tm tmv;
#ifdef _WIN32
        localtime_s(&tmv, &t);
#else
        localtime_r(&t, &tmv);
#endif
        char buf[32];
        snprintf(buf, sizeof(buf), "%04d-%02d-%02d",
                 tmv.tm_year + 1900, tmv.tm_mon + 1, tmv.tm_mday);
        return slyz3_ret_str(vm, ret, buf, (int)strlen(buf)) ? 0 : -1;
    }

    case SLE_SYS_TIME_LOCAL: {
        time_t t = time(NULL);
        struct tm tmv;
#ifdef _WIN32
        localtime_s(&tmv, &t);
#else
        localtime_r(&t, &tmv);
#endif
        if (!slyz3_ret_arr(vm, ret, 6)) return -1;
        int fields[6];
        fields[0] = tmv.tm_year + 1900;
        fields[1] = tmv.tm_mon + 1;
        fields[2] = tmv.tm_mday;
        fields[3] = tmv.tm_hour;
        fields[4] = tmv.tm_min;
        fields[5] = tmv.tm_sec;
        for (int i = 0; i < 6; i++) {
            struct SlyzVal v;
            v.type = SLYZ_T_INT;
            v.aux = 0;
            v.u.i = fields[i];
            slyz3_arr_set(vm, ret, i, v);
        }
        return 0;
    }

    case SLE_SYS_SLEEP: {
        int64_t ms = arg_int(args, argc, 0);
        if (ms < 0) ms = 0;
        if (ms > 60000) ms = 60000;   /* 宿主上不让应用睡过头 */
#ifdef _WIN32
        Sleep((DWORD)ms);
#else
        struct timespec ts;
        ts.tv_sec = (time_t)(ms / 1000);
        ts.tv_nsec = (long)((ms % 1000) * 1000000);
        nanosleep(&ts, NULL);
#endif
        slyz3_ret_nil(ret);
        return 0;
    }

    case SLE_SYS_BEEP:
        if (g_verbose) say("os.beep 在宿主上静音");
        slyz3_ret_nil(ret);
        return 0;

    /* ---------------- 进程 ---------------- */

    case SLE_SYS_EXIT:
        slyz3vm_request_exit(vm, (int)arg_int(args, argc, 0));
        slyz3_ret_nil(ret);
        return 0;

    case SLE_SYS_EXEC:
        /* 宿主不替应用执行外部命令：一条编译产物不该能拉起任意进程。 */
        if (!g_gui_noticed) {
            g_gui_noticed = 1;
            say("os.exec 在宿主上被禁用（避免编译产物拉起任意进程）");
        }
        slyz3_ret_int(ret, -1);
        return 0;

    case SLE_SYS_UID:
        slyz3_ret_int(ret, 0);
        return 0;

    case SLE_SYS_INFO: {
        int key = (int)arg_int(args, argc, 0);
        switch (key) {
        case SLE_INFO_MEM_TOTAL:   slyz3_ret_int(ret, 0); return 0;
        case SLE_INFO_MEM_USED:    slyz3_ret_int(ret, 0); return 0;
        case SLE_INFO_MEM_PEAK:    slyz3_ret_int(ret, 0); return 0;
        case SLE_INFO_MEM_FREE:    slyz3_ret_int(ret, 0); return 0;
        case SLE_INFO_TASKS_ALIVE: slyz3_ret_int(ret, 1); return 0;
        case SLE_INFO_TASK_MEM:    slyz3_ret_int(ret, 0); return 0;
        case SLE_INFO_DISK_WRITTEN:slyz3_ret_int(ret, 0); return 0;
        case SLE_INFO_UPTIME_MS:   slyz3_ret_int(ret, (int64_t)(now_ms() - g_start_ms)); return 0;
        case SLE_INFO_CPU_PERMILLE: slyz3_ret_int(ret, 0); return 0;
        case SLE_INFO_TASK_SLOTS:  slyz3_ret_int(ret, 1); return 0;
        default:                   slyz3_ret_int(ret, -1); return 0;
        }
    }

    case SLE_SYS_PROC:
    case SLE_SYS_PROC_NAME:
        /* 宿主没有内核任务表。返回 -1 / "" 让应用走"列不出进程"分支，
         * 比编一个假进程列表更容易让人看出这是在开发机上跑的。 */
        if (id == SLE_SYS_PROC_NAME) {
            slyz3_ret_str(vm, ret, "", 0);
        } else {
            slyz3_ret_int(ret, -1);
        }
        return 0;

    /* ---------------- 分区 ---------------- */

    case SLE_SYS_PART_LIST:
        if (!slyz3_ret_arr(vm, ret, 0)) return -1;
        return 0;

    case SLE_SYS_PART_ADD:
    case SLE_SYS_PART_DELETE:
    case SLE_SYS_PART_FORMAT:
    case SLE_SYS_PART_MOUNT:
    case SLE_SYS_PART_UNMOUNT:
        if (g_verbose) say("分区操作只在 SaylterOS 里可用");
        slyz3_ret_int(ret, -1);
        return 0;

    /* ---------------- 版本 ---------------- */

    case SLE_SYS_VER_INFO: {
        const char *text = ver_text((int)arg_int(args, argc, 0));
        return slyz3_ret_str(vm, ret, text, (int)strlen(text)) ? 0 : -1;
    }

    case SLE_SYS_WIN_FIXED:
        slyz3_ret_int(ret, 0);
        return 0;

    /* ---------------- 界面 ---------------- */

    case SLE_SYS_UI_MARKUP:
        /* 记录一次即可：宿主没有布局器，收下文本只是为了不让
         * ui.markup 变成错误路径。 */
        g_saw_markup = 1;
        if (!g_gui_noticed) {
            g_gui_noticed = 1;
            say("该应用含界面描述；宿主以无头方式运行，界面不会绘制");
        }
        slyz3_ret_nil(ret);
        return 0;

    case SLE_SYS_UI_STYLE:
        slyz3_ret_nil(ret);
        return 0;

    case SLE_SYS_UI_PRESENT: {
        /* 没描述过界面的应用再次进入 present，等价于"用户逻辑已经跑完"。
         * 正常收工，别把它当成等事件的死循环——否则 hello 这类程序都会
         * 挂到帧数上限才退出，退出码还会被污染成 125。 */
        if (!g_saw_markup) {
            slyz3vm_request_exit(vm, 0);
            if (!slyz3_ret_arr(vm, ret, 0)) return -1;
            return 0;
        }

        g_gui_frames++;

        if (g_gui_exit_on_present || g_gui_frames > RUN_GUI_FRAME_CAP) {
            /* 空事件流会把这个循环变成忙等。跑够帧数就主动收工，
             * 退出码 125 让扩展明确告诉用户"这需要图形宿主"。 */
            if (g_gui_frames == 1 || g_gui_frames == RUN_GUI_FRAME_CAP + 1) {
                say("应用在等待界面事件；宿主无头运行，已停止。"
                    "界面效果请到 SaylterOS 桌面里验证。");
            }
            slyz3vm_request_exit(vm, 125);
        }

        if (!slyz3_ret_arr(vm, ret, 0)) return -1;
        return 0;
    }

    case SLE_SYS_UI_SET:
    case SLE_SYS_UI_SHOW:
    case SLE_SYS_UI_VALUE:
        slyz3_ret_int(ret, -1);
        return 0;

    case SLE_SYS_UI_GET:
        slyz3_ret_str(vm, ret, "", 0);
        return 0;

    case SLE_SYS_WIN_OPEN:
    case SLE_SYS_WIN_CLOSE:
    case SLE_SYS_WIN_SIZE:
    case SLE_SYS_WIN_HEIGHT:
    case SLE_SYS_WIN_TITLE:
    case SLE_SYS_GFX_CLEAR:
    case SLE_SYS_GFX_RECT:
    case SLE_SYS_GFX_FRAME:
    case SLE_SYS_GFX_TEXT:
    case SLE_SYS_GFX_TWIDTH:
    case SLE_SYS_GFX_LINE:
    case SLE_SYS_GFX_CIRCLE:
    case SLE_SYS_GFX_FLUSH:
    case SLE_SYS_IMG_LOAD:
    case SLE_SYS_IMG_WIDTH:
    case SLE_SYS_IMG_HEIGHT:
    case SLE_SYS_IMG_DRAW:
    case SLE_SYS_IMG_DRAW_SCALED:
    case SLE_SYS_IMG_DRAW_CIRCLE:
    case SLE_SYS_IMG_FREE:
    case SLE_SYS_OPEN_UI:
    case SLE_SYS_MEDIA_REQ:
        if (!g_gui_noticed) {
            g_gui_noticed = 1;
            say("图形/媒体调用在宿主上不可用，已返回 -1");
        }
        if (id == SLE_SYS_MEDIA_REQ) {
            slyz3_ret_str(vm, ret, "", 0);
        } else {
            slyz3_ret_int(ret, -1);
        }
        return 0;

    case SLE_SYS_EVT_POLL:
    case SLE_SYS_EVT_WAIT:
        slyz3_ret_nil(ret);
        return 0;

    case SLE_SYS_AUDIO_PLAY:
    case SLE_SYS_AUDIO_STOP:
    case SLE_SYS_AUDIO_PAUSE:
    case SLE_SYS_AUDIO_VOL:
        slyz3_ret_int(ret, -1);
        return 0;

    case SLE_SYS_AUDIO_STATE:
    case SLE_SYS_AUDIO_POS:
    case SLE_SYS_AUDIO_DUR:
    case SLE_SYS_AUDIO_GETVOL:
        slyz3_ret_int(ret, 0);
        return 0;

    case SLE_SYS_THEME_GET:
        slyz3_ret_str(vm, ret, "light", 5);
        return 0;

    /* ---------------- 故障注入 ---------------- */

    case SLE_SYS_FAULT_TRIGGER:
    case SLE_SYS_FAULT_DUMP:
    case SLE_SYS_FAULT_LEAK:
    case SLE_SYS_FAULT_LEAK_FREE:
    case SLE_SYS_FAULT_SET:
    case SLE_SYS_FAULT_GET:
        /* 开发机不能被测试程序打崩，故障注入一律拒绝。 */
        if (g_verbose) say("SylFault 故障注入只在 SaylterOS 内核里生效");
        slyz3_ret_int(ret, -1);
        return 0;

    /* ---------------- 时间同步 ---------------- */

    case SLE_SYS_TIME_SYNC_START:
    case SLE_SYS_TIME_SYNC_POLL:
        slyz3_ret_int(ret, -1);
        return 0;

    default:
        if (g_verbose) {
            char msg[128];
            snprintf(msg, sizeof(msg), "未实现的系统调用 id=%u", (unsigned)id);
            say(msg);
        }
        slyz3_ret_nil(ret);
        return 0;
    }
}

/* ============================================================
 * 内存与调度回调
 * ============================================================ */

static void *host_alloc(uint32_t bytes) {
    return malloc(bytes ? bytes : 1u);
}

static void host_free(void *ptr) {
    free(ptr);
}

static void host_tick(void) {
    /* 解释器每跑满一个预算窗口会回调一次。这里不做判断：真要卡住
     * 长循环，靠主循环里对 slyz3vm_steps 的检查更准确。 */
}

static void host_log(const char *text) {
    if (!text) return;
    /* 解释器每跑满一个预算窗口就会报一次 "step budget exceeded"，
     * 那是正常的协作式调度信号，不该出现在用户眼前。 */
    if (strstr(text, "step budget exceeded")) return;
    fprintf(stderr, "slyz3: %s\n", text);
}

static const struct Slyz3Ops g_host_ops = {
    host_sys,
    host_alloc,
    host_free,
    host_tick,
    host_log
};

/* ============================================================
 * 入口
 * ============================================================ */

int slyzhost_run_image(const char *image_path, const char *workroot,
                       long long max_steps, int gui_exit, int verbose) {
    g_start_ms = now_ms();
    g_verbose = verbose;
    g_gui_exit_on_present = gui_exit;
    g_gui_frames = 0;
    g_gui_noticed = 0;
    g_saw_markup = 0;
    g_out_bytes = 0;
    g_out_clipped = 0;
    g_stdin_eof = 0;
    g_max_steps = (max_steps > 0) ? max_steps : 60000000;

    if (workroot && workroot[0]) {
        strncpy(g_root, workroot, sizeof(g_root) - 1);
        g_root[sizeof(g_root) - 1] = '\0';
        size_t n = strlen(g_root);
        while (n > 1 && (g_root[n - 1] == '/' || g_root[n - 1] == '\\')) {
            g_root[--n] = '\0';
        }
    }

    if (!image_path || !image_path[0]) {
        say("缺少镜像路径（--file）");
        return 2;
    }

    int len = 0;
    char *image = read_text_file(image_path, &len, 64u * 1024u * 1024u);
    if (!image) {
        fprintf(stderr, "slyzhost: 读取镜像失败：%s\n", image_path);
        return 2;
    }

    if (!slyz3_is_binary((const uint8_t *)image, len)) {
        free(image);
        say("不是 SLYZ v3 镜像（魔数或版本不符）。"
            "请先用 slyz3c compile 把你改的 .slyz3 编出来。");
        return 2;
    }

    g_vm = slyz3vm_create((const uint8_t *)image, len, &g_host_ops, image_path);
    if (!g_vm) {
        free(image);
        say("镜像加载失败：头部校验或常量池越界");
        return 2;
    }

    int rc = 0;
    for (;;) {
        /* 预算刻意给得小：解释器在一次 step 内部不检查 state，
         * 退出请求要等 step 返回才生效。给 20 万条的话，一个
         * "stdin 已关闭但还在 loop 里刷屏"的程序会在这一个窗口里
         * 喷出上万个提示符才停下。4096 条既让开销可忽略（每次
         * 调用只是一次函数进出），又让退出足够及时。 */
        int st = slyz3vm_step(g_vm, 4096u);
        if (st == 0) break;
        if (st < 0) {
            fprintf(stderr, "slyzhost: 运行时错误：%s（已执行 %u 步）\n",
                    slyz3vm_error(g_vm), (unsigned)slyz3vm_steps(g_vm));
            rc = 3;
            break;
        }
        if ((long long)slyz3vm_steps(g_vm) > g_max_steps) {
            if (g_saw_markup) {
                fprintf(stderr,
                        "slyzhost: 界面循环已跑满步数上限 %lld，停止。"
                        "宿主没有事件源，界面效果请到 SaylterOS 桌面里验证。\n",
                        (long long)g_max_steps);
            } else {
                fprintf(stderr,
                        "slyzhost: 超过步数上限 %lld，已中止（可能有死循环）\n",
                        (long long)g_max_steps);
            }
            rc = 124;
            break;
        }
    }

    int exit_code = slyz3vm_exit_code(g_vm);
    uint32_t steps = slyz3vm_steps(g_vm);

    slyz3vm_destroy(g_vm);
    g_vm = NULL;
    free(image);

    if (rc == 0) {
        rc = exit_code;
    }

    if (verbose) {
        fprintf(stderr, "slyzhost: 结束 rc=%d steps=%u\n", rc, (unsigned)steps);
    }
    fflush(stdout);
    fflush(stderr);
    return rc;
}
