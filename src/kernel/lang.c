/* ============================================================
 * lang.c - 界面语言包（内置表 + 服务器分发 + 本地缓存）
 * ------------------------------------------------------------
 * 查表顺序：运行时表 → 内置简体表 → 英文原文。
 *
 * 运行时表来自 UTF-8 JSON 语言包：
 *   { "code": "zh-Hant", "version": 1,
 *     "strings": { "Refresh": "重新整理", ... } }
 *
 * 分发链路（与 SFC 同域）：
 *   https://saylter-storage.ruanftrix.cn/lang/list.json
 *   https://saylter-storage.ruanftrix.cn/lang/<code>.json
 * 列表给出每个包的 file 与 sha256；下载后先校验再写
 * system\lang\<code>.json，断网时直接读缓存。
 *
 * 内置表只做两件事：保证英文/简体中文永远可用；给未收录条目
 * 保留"原样返回英文"的退路，绝不让界面出现空白。
 * ============================================================ */

#include "lang.h"
#include "system_cfg.h"
#include "mem.h"
#include "task.h"

#include <stdint.h>

/* ---------------- SlyzFS ---------------- */

#pragma pack(push, 1)
struct LangDirEntry {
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
};
#pragma pack(pop)

extern int   slyzfs_stat(const char *path, struct LangDirEntry *out);
extern void *slyzfs_open(const char *path, const char *mode);
extern int   slyzfs_read(void *fh, uint8_t *buf, int n);
extern int   slyzfs_write(void *fh, const uint8_t *buf, int n);
extern void  slyzfs_close(void *fh);
extern int   slyzfs_mkdir(const char *path);
extern void  kserial_puts(const char *s);
extern void  kserial_dec32(uint32_t v);

extern int  net_http_get(const char *url, char *out, int cap, int *status_out,
                         char *ctype_out, int ctype_cap);

void sha256_hex(const uint8_t *data, uint32_t len, char out[65]);

/* ---------------- 配置常量 ---------------- */

#define LANG_DIR            "system\\lang"
#define LANG_CACHE_FMT      "system\\lang\\%s.json"
#define LANG_URL_LIST       "https://saylter-storage.ruanftrix.cn/lang/list.json"
#define LANG_URL_BASE       "https://saylter-storage.ruanftrix.cn/lang/"
#define LANG_NET_CAP        (96 * 1024)
#define LANG_FILE_MAX       (256 * 1024)
#define LANG_RT_MAX         320
#define LANG_KEY_MAX        56
#define LANG_VAL_MAX        120
#define LANG_LIST_MAX       8
#define LANG_LIST_NAME_MAX  32
#define LANG_LIST_FILE_MAX  48

/* ---------------- 内置简体表 ---------------- */

typedef struct {
    const char *en;
    const char *zh;
} lang_entry_t;

static const lang_entry_t g_zh[] = {
    /* 桌面 / 任务栏 */
    { "Search",                         "搜索" },
    { "Apps",                           "应用" },
    { "Power",                          "电源" },
    { "Network",                        "网络" },
    { "MORE APPS",                      "更多应用" },
    { "TASKBAR POSITION",               "任务栏位置" },
    { "Taskbar moved to bottom.",       "任务栏已移动到下方。" },
    { "Taskbar moved to top.",          "任务栏已移动到上方。" },
    { "Taskbar moved to left.",         "任务栏已移动到左侧。" },
    { "Open",                           "打开" },
    { "Close window",                   "关闭窗口" },
    { "End task",                       "结束任务" },
    { "Pin to taskbar",                 "固定到任务栏" },
    { "Unpin from taskbar",             "从任务栏取消固定" },
    { "Log Out",                        "注销" },
    { "SWITCH USER",                    "切换用户" },

    /* 应用名与描述（键必须与 g_apps 表里的英文逐字一致） */
    { "Files",                          "文件" },
    { "Text Editor",                    "文本编辑器" },
    { "Settings",                       "设置" },
    { "Terminal",                       "终端" },
    { "Browser",                        "浏览器" },
    { "Task Manager",                   "任务管理器" },
    { "Calculator",                     "计算器" },
    { "Media Player",                   "媒体播放器" },
    { "SylFault",                       "SylFault" },
    { "Slyz App",                       "Slyz 应用" },
    { "Slyz GUI",                       "Slyz 图形界面" },
    { "My App",                         "我的应用" },
    { "Browse your home directory",     "浏览主目录" },
    { "Create and edit text files",     "创建与编辑文本文件" },
    { "Run shell commands in a window", "在窗口中运行 shell 命令" },
    { "Browse http pages (HTML + CSS)", "浏览 http 页面（HTML + CSS）" },
    { "Boot mode, clock and account",   "启动模式、时钟与账户" },
    { "CPU, memory, disk and processes","处理器、内存、磁盘与进程" },
    { "Arithmetic with divide-by-zero guard", "带除零保护的四则运算" },
    { "Crash, dump and memory leak lab","崩溃、转储与内存泄漏实验台" },

    /* 电源菜单 */
    { "POWER",                          "电源" },
    { "Restart",                        "重启" },
    { "Shut Down",                      "关机" },
    { "Exit to Terminal",               "返回终端" },
    { "Cancel",                         "取消" },
    { "Power off",                      "关闭电源" },

    /* 登录 */
    { "SIGN IN",                        "登录" },
    { "Sign in",                        "登录" },
    { "Password",                       "密码" },
    { "Welcome",                        "欢迎" },
    { "Incorrect password",             "密码错误" },
    { "Incorrect password. Try again.", "密码错误，请重试。" },
    { "Press Enter to sign in",         "按回车登录" },
    { "No password set - press Enter",  "未设置密码，按回车继续" },

    /* 设置页 */
    { "BOOT MODE",                      "启动模式" },
    { "GRAPHICAL",                      "图形界面" },
    { "TEXT",                           "文本终端" },
    { "GRAPHICAL DESKTOP",              "图形桌面" },
    { "TEXT TERMINAL",                  "文本终端" },
    { "DATE & TIME",                    "日期与时间" },
    { "TIMEZONE",                       "时区" },
    { "CLOCK",                          "时钟" },
    { "HOUR",                           "小时" },
    { "MIN",                            "分钟" },
    { "LANGUAGE",                       "语言" },
    { "Config: etc\\system.cfg",        "配置：etc\\system.cfg" },
    { "Session: ",                      "会话：" },
    { "   Home: ",                      "   主目录：" },
    { "Edit: nano etc\\system.cfg   (TTY)", "编辑：nano etc\\system.cfg   (终端)" },
    { "Reboot to apply boot mode.",     "重启后生效。" },
    { "Language switched.",             "语言已切换。" },
    { "Clock updated.",                 "时钟已调整。" },

    /* 文件管理器 */
    { "Up",                             "上一级" },
    { "Refresh",                        "刷新" },
    { "New Dir",                        "新建目录" },
    { "Create",                         "创建" },
    { "Open Home in Files",             "在文件管理器中打开主目录" },
    { "New folder",                     "新建文件夹" },
    { "New file",                       "新建文件" },
    { "Delete",                         "删除" },
    { "Name",                           "名称" },
    { "Size",                           "大小" },
    { "Empty folder",                   "空文件夹" },
    { "This directory is empty.",       "此目录为空。" },
    { "Cannot open this directory",     "无法打开此目录" },
    { "Create directory failed",        "创建目录失败" },
    { "Create file failed",             "创建文件失败" },
    { "Delete failed",                  "删除失败" },
    { "Delete failed - directory may not be empty", "删除失败——目录可能不为空" },
    { "Delete the selected item?",      "删除所选项目？" },
    { "Are you sure?",                  "确定吗？" },
    { "This action cannot be undone",   "此操作无法撤销" },
    { "Enter / Y = yes     Esc / N = no", "回车 / Y = 是     Esc / N = 否" },
    { "Enter = confirm     Esc = cancel", "回车 = 确认     Esc = 取消" },
    { "Enter / Y = restart     Esc / N = close", "回车 / Y = 重启     Esc / N = 关闭" },
    { "Nothing selected",               "未选择任何项目" },
    { "Directory created",              "目录已创建" },
    { "File created",                   "文件已创建" },
    { "No file name",                   "未提供文件名" },

    /* 编辑器 */
    { "Save",                           "保存" },
    { "Close",                          "关闭" },
    { "Line",                           "行" },
    { "Col",                            "列" },
    { "New file - Ctrl+S to save",      "新文件——Ctrl+S 保存" },
    { "Unsaved changes",                "未保存的更改" },
    { "Save this file before closing?", "关闭前保存此文件？" },
    { "Editor buffer is full",          "编辑器缓冲区已满" },
    { "File is larger than the 64 KB editor buffer", "文件超过 64 KB 编辑器缓冲区" },
    { "Cannot open file for writing",   "无法打开文件进行写入" },
    { "Write failed (disk full?)",      "写入失败（磁盘已满？）" },
    { "usage: nano <file>",             "用法：nano <文件>" },

    /* 终端 */
    { "Type 'help' for commands",       "输入 'help' 查看命令" },
    { "reboot / poweroff / exit work in this window.", "reboot / poweroff / exit 在此窗口中可用。" },

    /* 桌面右键菜单（含重构后要用的项） */
    { "New File",                       "新建文件" },
    { "New Folder",                     "新建文件夹" },
    { "NEW FILE",                       "新建文件" },
    { "NEW FOLDER",                     "新建文件夹" },
    { "Rename",                         "重命名" },
    { "New",                            "新建" },
    { "Options",                        "选项" },
    { "Icon Size",                      "图标大小" },
    { "Small",                          "小" },
    { "Medium",                         "中" },
    { "Large",                          "大" },
    { "Custom...",                      "自定义..." },
    { "Show Desktop Icons",             "显示桌面图标" },
    { "Align Icons to Grid",            "将图标与网格对齐" },
};

#define LANG_ZH_COUNT ((int)(sizeof(g_zh) / sizeof(g_zh[0])))

/* ---------------- 运行时表 ---------------- */

struct LangPair {
    char key[LANG_KEY_MAX];
    char val[LANG_VAL_MAX];
};

static struct LangPair g_rt[LANG_RT_MAX];
static int  g_rt_count;
static int  g_lang = LANG_EN;
static char g_pack_code[LANG_CODE_MAX];
static const char *g_pack_error = "";
static int  g_bg_state;
static volatile int g_sync_busy;

static const char *const g_code_by_id[LANG_COUNT] = {
    "en", "zh-Hans", "zh-Hant", "ja"
};

static const char *const g_builtin_native[2] = { "English", "简体中文" };

static struct LangCatalogEntry g_catalog[LANG_CATALOG_MAX];
static int g_catalog_count;

/* ---------------- 基础工具 ---------------- */

static int s_len(const char *s) {
    int n = 0;
    while (s && s[n]) n++;
    return n;
}

static int s_eq(const char *a, const char *b) {
    if (!a || !b) return 0;
    while (*a && *b && *a == *b) { a++; b++; }
    return *a == *b;
}

static int s_ncmp(const char *a, const char *b, int n) {
    for (int i = 0; i < n; i++) {
        if (a[i] != b[i]) return 0;
        if (!a[i]) return 1;
    }
    return 1;
}

static void s_copy(char *dst, const char *src, int cap) {
    int i = 0;
    if (cap <= 0) return;
    while (src && src[i] && i < cap - 1) {
        dst[i] = src[i];
        i++;
    }
    dst[i] = '\0';
}

static void s_cat(char *dst, const char *src, int cap) {
    int n = s_len(dst);
    s_copy(dst + n, src, cap - n);
}

int lang_id_of_code(const char *code) {
    if (!code) return -1;
    for (int i = 0; i < LANG_COUNT; i++) {
        if (s_eq(code, g_code_by_id[i])) return i;
    }
    /* 旧配置 lang=zh 兼容 */
    if (s_eq(code, "zh")) return LANG_ZH;
    if (s_eq(code, "zh_CN") || s_eq(code, "zh-CN")) return LANG_ZH;
    if (s_eq(code, "zh_TW") || s_eq(code, "zh-TW")) return LANG_ZH_HANT;
    return -1;
}

const char *lang_code_of_id(int id) {
    return (id >= 0 && id < LANG_COUNT) ? g_code_by_id[id] : "en";
}

/* ---------------- 初始化与切换 ---------------- */

void lang_init(void) {
    lang_catalog_reset();
    int id = system_cfg_lang();
    if (id < 0 || id >= LANG_COUNT) id = LANG_EN;
    (void)lang_apply(id);
}

int lang_current(void) {
    return g_lang;
}

void lang_set(int id) {
    if (id < 0 || id >= LANG_COUNT) return;
    g_lang = id;
}

int lang_apply(int id) {
    if (id < 0 || id >= LANG_COUNT) return -1;
    g_lang = id;
    g_rt_count = 0;
    g_pack_code[0] = '\0';
    g_pack_error = "";

    if (id == LANG_EN) {
        return 0;
    }
    const char *code = lang_code_of_id(id);
    int rc = lang_load_cached(code);
    if (rc != 0 && rc != LANG_ERR_EMPTY) {
        g_pack_error = "cache unavailable";
    }
    return 0;
}

/* ---------------- 查表 ---------------- */

static int pair_eq(const char *a, const char *b) {
    while (*a && *b && *a == *b) { a++; b++; }
    return *a == '\0' && *b == '\0';
}

const char *lang_tr(const char *en) {
    if (!en) return "";
    if (g_lang == LANG_EN) return en;

    for (int i = 0; i < g_rt_count; i++) {
        if (pair_eq(g_rt[i].key, en)) return g_rt[i].val;
    }
    if (g_lang == LANG_ZH) {
        for (int i = 0; i < LANG_ZH_COUNT; i++) {
            if (pair_eq(g_zh[i].en, en)) return g_zh[i].zh;
        }
    }
    return en;
}

const char *lang_pack_code(void) {
    return g_pack_code;
}

int lang_pack_count(void) {
    return g_rt_count;
}

const char *lang_pack_error(void) {
    return g_pack_error;
}

/* ---------------- JSON 解析 ---------------- */

static int j_ws(const char *s, int len, int i) {
    while (i < len) {
        char c = s[i];
        if (c == ' ' || c == '\t' || c == '\r' || c == '\n') { i++; continue; }
        break;
    }
    return i;
}

static int j_hex(int c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

/* 解析 UTF-8 字符串。i 必须指向开引号；返回闭引号之后的位置，
 * 失败返回 -1。out 为 0 时只跳过不保存。 */
static int j_string(const char *s, int len, int i, char *out, int cap) {
    if (i >= len || s[i] != '"') return -1;
    i++;
    int o = 0;
    while (i < len) {
        unsigned char c = (unsigned char)s[i];
        if (c == '"') {
            if (out && cap > 0) out[o < cap ? o : cap - 1] = '\0';
            return i + 1;
        }
        if (c == '\\') {
            i++;
            if (i >= len) return -1;
            char e = s[i];
            if (e == 'n') { if (out && o < cap - 1) out[o++] = '\n'; i++; }
            else if (e == 'r') { if (out && o < cap - 1) out[o++] = '\r'; i++; }
            else if (e == 't') { if (out && o < cap - 1) out[o++] = '\t'; i++; }
            else if (e == 'b') { if (out && o < cap - 1) out[o++] = '\b'; i++; }
            else if (e == 'f') { if (out && o < cap - 1) out[o++] = '\f'; i++; }
            else if (e == '"' || e == '\\' || e == '/') {
                if (out && o < cap - 1) out[o++] = e;
                i++;
            } else if (e == 'u') {
                if (i + 4 >= len) return -1;
                int h0 = j_hex(s[i + 1]), h1 = j_hex(s[i + 2]);
                int h2 = j_hex(s[i + 3]), h3 = j_hex(s[i + 4]);
                if (h0 < 0 || h1 < 0 || h2 < 0 || h3 < 0) return -1;
                uint32_t cp = (uint32_t)((h0 << 12) | (h1 << 8) | (h2 << 4) | h3);
                i += 5;
                /* 代理对：高代理后紧跟 \uDC00..\uDFFF 时合并 */
                if (cp >= 0xD800 && cp <= 0xDBFF && i + 5 < len &&
                    s[i] == '\\' && s[i + 1] == 'u') {
                    int g0 = j_hex(s[i + 2]), g1 = j_hex(s[i + 3]);
                    int g2 = j_hex(s[i + 4]), g3 = j_hex(s[i + 5]);
                    if (g0 >= 0 && g1 >= 0 && g2 >= 0 && g3 >= 0) {
                        uint32_t lo = (uint32_t)((g0 << 12) | (g1 << 8) | (g2 << 4) | g3);
                        if (lo >= 0xDC00 && lo <= 0xDFFF) {
                            cp = 0x10000u + ((cp - 0xD800u) << 10) + (lo - 0xDC00u);
                            i += 6;
                        }
                    }
                }
                if (out) {
                    if (cp < 0x80) {
                        if (o < cap - 1) out[o++] = (char)cp;
                    } else if (cp < 0x800) {
                        if (o < cap - 2) {
                            out[o++] = (char)(0xC0 | (cp >> 6));
                            out[o++] = (char)(0x80 | (cp & 0x3F));
                        }
                    } else if (cp < 0x10000) {
                        if (o < cap - 3) {
                            out[o++] = (char)(0xE0 | (cp >> 12));
                            out[o++] = (char)(0x80 | ((cp >> 6) & 0x3F));
                            out[o++] = (char)(0x80 | (cp & 0x3F));
                        }
                    } else {
                        if (o < cap - 4) {
                            out[o++] = (char)(0xF0 | (cp >> 18));
                            out[o++] = (char)(0x80 | ((cp >> 12) & 0x3F));
                            out[o++] = (char)(0x80 | ((cp >> 6) & 0x3F));
                            out[o++] = (char)(0x80 | (cp & 0x3F));
                        }
                    }
                }
            } else {
                return -1;
            }
            continue;
        }
        if (out && o < cap - 1) out[o++] = (char)c;
        i++;
    }
    return -1;
}

static int j_skip_value(const char *s, int len, int i);

static int j_skip_array(const char *s, int len, int i) {
    i++;
    for (;;) {
        i = j_ws(s, len, i);
        if (i >= len) return -1;
        if (s[i] == ']') return i + 1;
        i = j_skip_value(s, len, i);
        if (i < 0) return -1;
        i = j_ws(s, len, i);
        if (i < len && s[i] == ',') { i++; continue; }
        if (i < len && s[i] == ']') return i + 1;
        return -1;
    }
}

static int j_skip_object(const char *s, int len, int i) {
    i++;
    for (;;) {
        i = j_ws(s, len, i);
        if (i >= len) return -1;
        if (s[i] == '}') return i + 1;
        i = j_string(s, len, i, 0, 0);
        if (i < 0) return -1;
        i = j_ws(s, len, i);
        if (i >= len || s[i] != ':') return -1;
        i = j_skip_value(s, len, i + 1);
        if (i < 0) return -1;
        i = j_ws(s, len, i);
        if (i < len && s[i] == ',') { i++; continue; }
        if (i < len && s[i] == '}') return i + 1;
        return -1;
    }
}

static int j_skip_value(const char *s, int len, int i) {
    i = j_ws(s, len, i);
    if (i >= len) return -1;
    char c = s[i];
    if (c == '"') return j_string(s, len, i, 0, 0);
    if (c == '{') return j_skip_object(s, len, i);
    if (c == '[') return j_skip_array(s, len, i);
    while (i < len) {
        char d = s[i];
        if (d == ',' || d == '}' || d == ']' || d == ' ' ||
            d == '\t' || d == '\r' || d == '\n') return i;
        i++;
    }
    return i;
}

/* 在对象 [i, end) 内查找键 key 的字符串值，写入 out（cap 可为 0）。 */
static int j_member_string(const char *s, int len, int start, int end,
                           const char *key, char *out, int cap) {
    int i = j_ws(s, len, start);
    if (i >= end || s[i] != '{') return -1;
    int klen = s_len(key);
    i++;
    for (;;) {
        i = j_ws(s, len, i);
        if (i >= len || i >= end) return -1;
        if (s[i] == '}') return -1;
        char name[LANG_KEY_MAX];
        int after = j_string(s, len, i, name, (int)sizeof(name));
        if (after < 0) return -1;
        i = j_ws(s, len, after);
        if (i >= len || s[i] != ':') return -1;
        i = j_ws(s, len, i + 1);
        if (s_len(name) == klen && s_ncmp(name, key, klen)) {
            if (i < len && s[i] == '"') return j_string(s, len, i, out, cap);
            return -1;
        }
        i = j_skip_value(s, len, i);
        if (i < 0) return -1;
        i = j_ws(s, len, i);
        if (i < len && s[i] == ',') { i++; continue; }
        return -1;
    }
}

/* ---------------- 语言包装载 ---------------- */

static int rt_set(const char *key, const char *val) {
    if (g_rt_count >= LANG_RT_MAX) return 0;
    int klen = s_len(key);
    int vlen = s_len(val);
    if (klen == 0 || klen >= LANG_KEY_MAX || vlen >= LANG_VAL_MAX) return 1;
    struct LangPair *p = &g_rt[g_rt_count++];
    s_copy(p->key, key, LANG_KEY_MAX);
    s_copy(p->val, val, LANG_VAL_MAX);
    return 1;
}

int lang_load_text(const char *json, int len) {
    g_rt_count = 0;
    g_pack_code[0] = '\0';
    g_pack_error = "";
    if (!json || len <= 0) {
        g_pack_error = "empty document";
        return LANG_ERR_EMPTY;
    }

    /* 顶层 code（可选） */
    char code[LANG_CODE_MAX];
    if (j_member_string(json, len, 0, len, "code", code, (int)sizeof(code)) > 0) {
        s_copy(g_pack_code, code, LANG_CODE_MAX);
    }

    /* 找到 "strings" 成员对象 */
    int i = j_ws(json, len, 0);
    if (i >= len || json[i] != '{') {
        g_pack_error = "not an object";
        return LANG_ERR_PARSE;
    }
    i++;
    int found = 0;
    for (;;) {
        i = j_ws(json, len, i);
        if (i >= len) break;
        if (json[i] == '}') break;
        char name[LANG_KEY_MAX];
        int after = j_string(json, len, i, name, (int)sizeof(name));
        if (after < 0) {
            g_pack_error = "bad key";
            return LANG_ERR_PARSE;
        }
        i = j_ws(json, len, after);
        if (i >= len || json[i] != ':') {
            g_pack_error = "missing colon";
            return LANG_ERR_PARSE;
        }
        i = j_ws(json, len, i + 1);
        if (s_eq(name, "strings")) {
            if (i >= len || json[i] != '{') {
                g_pack_error = "strings is not an object";
                return LANG_ERR_PARSE;
            }
            found = 1;
            i++;
            for (;;) {
                i = j_ws(json, len, i);
                if (i >= len) {
                    g_pack_error = "truncated strings";
                    return LANG_ERR_PARSE;
                }
                if (json[i] == '}') { i++; break; }
                char key[LANG_KEY_MAX];
                int ka = j_string(json, len, i, key, (int)sizeof(key));
                if (ka < 0) {
                    g_pack_error = "bad string key";
                    return LANG_ERR_PARSE;
                }
                i = j_ws(json, len, ka);
                if (i >= len || json[i] != ':') {
                    g_pack_error = "missing colon in strings";
                    return LANG_ERR_PARSE;
                }
                i = j_ws(json, len, i + 1);
                char val[LANG_VAL_MAX];
                int va = j_string(json, len, i, val, (int)sizeof(val));
                if (va < 0) {
                    g_pack_error = "bad string value";
                    return LANG_ERR_PARSE;
                }
                if (!rt_set(key, val)) {
                    g_pack_error = "too many strings";
                    return LANG_ERR_LIMIT;
                }
                i = j_ws(json, len, va);
                if (i < len && json[i] == ',') { i++; continue; }
                if (i < len && json[i] == '}') { i++; break; }
                g_pack_error = "malformed strings object";
                return LANG_ERR_PARSE;
            }
            continue;
        }
        i = j_skip_value(json, len, i);
        if (i < 0) {
            g_pack_error = "malformed document";
            return LANG_ERR_PARSE;
        }
        i = j_ws(json, len, i);
        if (i < len && json[i] == ',') { i++; continue; }
    }

    if (!found || g_rt_count == 0) {
        g_pack_error = "no strings";
        return LANG_ERR_EMPTY;
    }
    return 0;
}

/* ---------------- 缓存读写 ---------------- */

static int lang_cache_path(const char *code, char *out, int cap) {
    char buf[64];
    s_copy(buf, "system\\lang\\", (int)sizeof(buf));
    s_cat(buf, code, (int)sizeof(buf));
    s_cat(buf, ".json", (int)sizeof(buf));
    s_copy(out, buf, cap);
    return 0;
}

int lang_load_cached(const char *code) {
    if (!code || !code[0]) return LANG_ERR_PARSE;

    char path[64];
    lang_cache_path(code, path, (int)sizeof(path));

    struct LangDirEntry ent;
    if (!slyzfs_stat(path, &ent)) {
        g_pack_error = "no cache";
        return LANG_ERR_EMPTY;
    }
    if (ent.size == 0 || ent.size > LANG_FILE_MAX) {
        g_pack_error = "cache size invalid";
        return LANG_ERR_PARSE;
    }

    char *buf = (char *)kmalloc_tag((uint32_t)ent.size + 1u, "lang_cache");
    if (!buf) {
        g_pack_error = "out of memory";
        return LANG_ERR_EMPTY;
    }

    void *fh = slyzfs_open(path, "r");
    if (!fh) {
        kfree(buf);
        g_pack_error = "cache open failed";
        return LANG_ERR_EMPTY;
    }
    int got = 0;
    while ((uint32_t)got < ent.size) {
        int n = slyzfs_read(fh, (uint8_t *)buf + got, (int)(ent.size - (uint32_t)got));
        if (n <= 0) break;
        got += n;
    }
    slyzfs_close(fh);
    buf[got] = '\0';

    int rc = lang_load_text(buf, got);
    kfree(buf);
    return rc;
}

static int lang_cache_write(const char *code, const char *data, int len) {
    (void)slyzfs_mkdir(LANG_DIR);

    char path[64];
    lang_cache_path(code, path, (int)sizeof(path));

    void *fh = slyzfs_open(path, "w");
    if (!fh) return -1;
    int written = 0;
    while (written < len) {
        int n = slyzfs_write(fh, (const uint8_t *)data + written, len - written);
        if (n <= 0) break;
        written += n;
    }
    slyzfs_close(fh);
    return written == len ? 0 : -1;
}

/* ---------------- 语言目录 ---------------- */

static void catalog_add(const char *code, const char *native) {
    if (!code || !code[0]) return;
    for (int i = 0; i < g_catalog_count; i++) {
        if (s_eq(g_catalog[i].code, code)) {
            if (native && native[0]) s_copy(g_catalog[i].native, native, LANG_NAME_MAX);
            return;
        }
    }
    if (g_catalog_count >= LANG_CATALOG_MAX) return;
    struct LangCatalogEntry *e = &g_catalog[g_catalog_count++];
    s_copy(e->code, code, LANG_CODE_MAX);
    s_copy(e->native, (native && native[0]) ? native : code, LANG_NAME_MAX);
}

void lang_catalog_reset(void) {
    g_catalog_count = 0;
    for (int i = 0; i < 2; i++) {
        catalog_add(g_code_by_id[i], g_builtin_native[i]);
    }
}

int lang_catalog_count(void) {
    return g_catalog_count;
}

const struct LangCatalogEntry *lang_catalog_at(int i) {
    if (i < 0 || i >= g_catalog_count) return 0;
    return &g_catalog[i];
}

/* ---------------- 远程同步 ---------------- */

struct lang_list_item {
    char code[LANG_CODE_MAX];
    char native[LANG_NAME_MAX];
    char file[LANG_LIST_FILE_MAX];
    char sha[65];
};

int lang_sync_remote(void) {
    if (g_sync_busy) return -1;
    g_sync_busy = 1;

    char *buf = (char *)kmalloc_tag(LANG_NET_CAP, "lang_net");
    if (!buf) {
        g_sync_busy = 0;
        g_pack_error = "out of memory";
        return -1;
    }

    int status = 0;
    char ctype[48];
    int n = net_http_get(LANG_URL_LIST, buf, LANG_NET_CAP - 1, &status, ctype,
                         (int)sizeof(ctype));
    if (n <= 0) {
        kserial_puts("[lang] list fetch failed\r\n");
        kfree(buf);
        g_sync_busy = 0;
        return -1;
    }
    buf[n] = '\0';

    /* 定位 "languages" 键，再从它后面找数组左括号 */
    struct lang_list_item items[LANG_LIST_MAX];
    int item_count = 0;
    int key_at = -1;
    for (int k = 0; k + 10 < n; k++) {
        if (buf[k] == '"' && buf[k + 10] == '"' &&
            s_ncmp(buf + k + 1, "languages", 9)) {
            key_at = k;
            break;
        }
    }
    if (key_at >= 0) {
        int j = key_at + 10;
        while (j < n && buf[j] != '[') j++;
        int i = (j < n) ? j + 1 : n;
        while (i < n && item_count < LANG_LIST_MAX) {
            i = j_ws(buf, n, i);
            if (i >= n || buf[i] == ']') break;
            if (buf[i] != '{') { i++; continue; }
            int obj_end = j_skip_object(buf, n, i);
            if (obj_end < 0) break;
            struct lang_list_item *it = &items[item_count];
            it->code[0] = it->native[0] = it->file[0] = it->sha[0] = '\0';
            (void)j_member_string(buf, n, i, obj_end, "code", it->code, LANG_CODE_MAX);
            (void)j_member_string(buf, n, i, obj_end, "native", it->native, LANG_NAME_MAX);
            (void)j_member_string(buf, n, i, obj_end, "file", it->file, LANG_LIST_FILE_MAX);
            (void)j_member_string(buf, n, i, obj_end, "sha256", it->sha, 65);
            if (it->code[0]) item_count++;
            i = obj_end;
            i = j_ws(buf, n, i);
            if (i < n && buf[i] == ',') i++;
        }
    }

    lang_catalog_reset();
    for (int k = 0; k < item_count; k++) {
        catalog_add(items[k].code, items[k].native);
    }

    if (item_count == 0) {
        kserial_puts("[lang] list has no languages\r\n");
        kfree(buf);
        g_sync_busy = 0;
        return -2;
    }

    /* 当前语言条目 */
    const char *want = lang_code_of_id(g_lang);
    struct lang_list_item *sel = 0;
    for (int k = 0; k < item_count; k++) {
        if (s_eq(items[k].code, want)) { sel = &items[k]; break; }
    }
    if (!sel) {
        kfree(buf);
        g_sync_busy = 0;
        return 0;
    }

    char url[160];
    s_copy(url, LANG_URL_BASE, (int)sizeof(url));
    s_cat(url, sel->file[0] ? sel->file : sel->code, (int)sizeof(url));
    if (!sel->file[0]) s_cat(url, ".json", (int)sizeof(url));

    n = net_http_get(url, buf, LANG_NET_CAP - 1, &status, ctype, (int)sizeof(ctype));
    if (n <= 0) {
        kserial_puts("[lang] pack fetch failed\r\n");
        kfree(buf);
        g_sync_busy = 0;
        return -1;
    }
    buf[n] = '\0';

    if (sel->sha[0]) {
        char hex[65];
        sha256_hex((const uint8_t *)buf, (uint32_t)n, hex);
        if (!s_eq(hex, sel->sha)) {
            kserial_puts("[lang] sha256 mismatch, keep old pack\r\n");
            kfree(buf);
            g_sync_busy = 0;
            return -3;
        }
    }

    if (lang_cache_write(sel->code, buf, n) != 0) {
        kserial_puts("[lang] cache write failed\r\n");
        kfree(buf);
        g_sync_busy = 0;
        return -4;
    }

    int rc = lang_load_text(buf, n);
    kfree(buf);
    g_sync_busy = 0;

    kserial_puts("[lang] pack ");
    kserial_puts(sel->code);
    kserial_puts(" loaded, strings=");
    kserial_dec32((uint32_t)g_rt_count);
    kserial_puts("\r\n");
    return rc == 0 ? 0 : rc;
}

static void lang_task(void) {
    int rc = lang_sync_remote();
    g_bg_state = (rc == 0) ? 1 : -1;
    if (rc != 0) kserial_puts("[lang] background sync failed\r\n");
    task_exit(0);
}

void lang_start_background(void) {
    if (g_bg_state != 0) return;
    g_bg_state = 1;
    if (task_spawn("lang", lang_task, TASK_QUOTA_UNLIMITED) < 0) {
        g_bg_state = -1;
        kserial_puts("[lang] cannot spawn task\r\n");
    }
}

int lang_background_state(void) {
    return g_bg_state;
}
