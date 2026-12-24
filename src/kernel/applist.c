/* ============================================================
 * applist.c - 应用注册表解析与拉起
 * ------------------------------------------------------------
 * 这里只做三件事：读 etc\applist.cfg、判断条目是否有效、按条目
 * 拉起主程序或卸载程序。信任判定不在这里——那是 T3 的事，
 * 本文件"认为有效"不代表"允许运行"，两层必须都过。
 *
 * 拉起走桌面已有的启动路径（gui_open_file_path_arg），不自己造
 * 窗口号：窗口分配、去重、焦点切换全在桌面那一处，复制一份必然
 * 会跟桌面状态漂移。
 *
 * 卸载程序 .slyzu 是 headless 的：它不需要窗口，也不该在用户面前
 * 弹一个空壳。执行入口是 slyz_r3_start_headless，与 GUI 应用共用
 * 同一套解释器与文件系统权限。
 * ============================================================ */

#include <stdint.h>

#include "applist.h"
#include "vfs.h"

/* 桌面启动入口（gui.c 导出）：分配窗口并启动 .slyz。
 * 返回窗口号或 -1。附加参数会写进 Slyz3 的启动参数块。 */
extern int gui_open_file_path_arg(const char *path, const char *arg);

/* headless 启动入口（slyz_ring3.c 导出）：不建窗口，只跑脚本。
 * 返回 1 成功。 */
extern int slyz_r3_start_headless(const char *path, const char *arg);

static struct AppListEntry g_entries[APPLIST_MAX_ENTRIES];
static int g_count = 0;
static int g_loaded = 0;
static char g_last_error[128];

#define APPLIST_CFG_MAX 8192

static int a_strlen(const char *s) {
    int n = 0;
    while (s && s[n]) n++;
    return n;
}

static void a_copy(char *dst, const char *src, int cap) {
    int i = 0;
    if (cap <= 0) return;
    while (src && src[i] && i < cap - 1) {
        dst[i] = src[i];
        i++;
    }
    dst[i] = '\0';
}

static int a_lower(int c) {
    if (c >= 'A' && c <= 'Z') return c - 'A' + 'a';
    return c;
}

static int a_streq_ci(const char *a, const char *b) {
    int i = 0;
    if (!a || !b) return a == b;
    while (a[i] && b[i]) {
        if (a_lower((unsigned char)a[i]) != a_lower((unsigned char)b[i])) return 0;
        i++;
    }
    return a_lower((unsigned char)a[i]) == a_lower((unsigned char)b[i]);
}

static void a_trim(char *s) {
    if (!s) return;
    int n = a_strlen(s);
    int start = 0;
    while (s[start] == ' ' || s[start] == '\t' || s[start] == '\r') start++;
    int end = n;
    while (end > start && (s[end - 1] == ' ' || s[end - 1] == '\t' ||
                           s[end - 1] == '\r' || s[end - 1] == '\n')) {
        end--;
    }
    int w = 0;
    for (int i = start; i < end; i++) s[w++] = s[i];
    s[w] = '\0';
}

static int a_ends_with_ci(const char *s, const char *suffix) {
    int n = a_strlen(s);
    int m = a_strlen(suffix);
    if (m > n) return 0;
    for (int i = 0; i < m; i++) {
        if (a_lower((unsigned char)s[n - m + i]) !=
            a_lower((unsigned char)suffix[i])) {
            return 0;
        }
    }
    return 1;
}

static int a_file_exists(const char *path) {
    struct VfsStat st;
    if (!path || !path[0]) return 0;
    if (!vfs_stat(path, &st)) return 0;
    return st.type == VFS_TYPE_FILE;
}

/* 把 "C:\system\apps\x.slyz" 或 "system\apps\x.slyz" 统一成
 * 文件系统接口能接受的形式：SlyzFS 的 stat 接受带盘符的绝对路径，
 * 也接受相对根路径，两种都原样传下去即可，只把正斜杠换成反斜杠。 */
static void a_normalize_path(char *path) {
    for (int i = 0; path[i]; i++) {
        if (path[i] == '/') path[i] = '\\';
    }
}

/* 判断一条解析出来的条目是否有效，并把原因写进 e->why。 */
static void a_validate(struct AppListEntry *e) {
    e->valid = 0;
    e->why[0] = '\0';

    if (!e->app_id[0]) {
        a_copy(e->why, "appId 为空", (int)sizeof(e->why));
        return;
    }
    if (!e->main_path[0]) {
        a_copy(e->why, "主程序路径为空", (int)sizeof(e->why));
        return;
    }
    if (!e->uninstall_path[0]) {
        a_copy(e->why, "卸载程序路径为空", (int)sizeof(e->why));
        return;
    }

    /* 0.3 只支持 .slyz / .slys。写 .exe 的条目在这里被明确拒绝，
     * 而不是"先收下、运行时再说"——那会让用户以为注册成功了。 */
    if (a_ends_with_ci(e->main_path, ".exe")) {
        a_copy(e->why, "0.3 只支持 .slyz / .slys，.exe 留到 0.4",
               (int)sizeof(e->why));
        return;
    }
    if (!a_ends_with_ci(e->main_path, ".slyz") &&
        !a_ends_with_ci(e->main_path, ".slys")) {
        a_copy(e->why, "主程序必须是 .slyz 或 .slys", (int)sizeof(e->why));
        return;
    }
    if (!a_ends_with_ci(e->uninstall_path, ".slyzu")) {
        a_copy(e->why, "卸载程序必须是 .slyzu（不许与主程序共用扩展名）",
               (int)sizeof(e->why));
        return;
    }
    if (a_streq_ci(e->main_path, e->uninstall_path)) {
        a_copy(e->why, "主程序与卸载程序不能是同一个文件",
               (int)sizeof(e->why));
        return;
    }

    if (!a_file_exists(e->main_path)) {
        a_copy(e->why, "主程序文件不存在", (int)sizeof(e->why));
        return;
    }
    if (!a_file_exists(e->uninstall_path)) {
        a_copy(e->why, "卸载程序文件不存在", (int)sizeof(e->why));
        return;
    }

    e->valid = 1;
}

/* 把一行按 '|' 切成四段。返回切出来的段数。 */
static int a_split4(char *line, char *out[4]) {
    int n = 0;
    out[n++] = line;
    for (char *p = line; *p && n < 4; p++) {
        if (*p == '|') {
            *p = '\0';
            out[n++] = p + 1;
        }
    }
    return n;
}

void applist_reload(void) {
    g_count = 0;
    g_loaded = 1;
    g_last_error[0] = '\0';

    if (!vfs_ready()) return;

    void *fh = vfs_open(APPLIST_PATH, "r");
    if (!fh) return;   /* 文件不存在 = 没有任何第三方应用，合法状态 */

    static char buf[APPLIST_CFG_MAX];
    int got = 0;
    while (got < APPLIST_CFG_MAX - 1) {
        int n = vfs_read(fh, buf + got, APPLIST_CFG_MAX - 1 - got);
        if (n <= 0) break;
        got += n;
    }
    vfs_close(fh);
    buf[got] = '\0';

    int pos = 0;
    while (pos < got && g_count < APPLIST_MAX_ENTRIES) {
        /* 取一行 */
        int start = pos;
        while (pos < got && buf[pos] != '\n') pos++;
        int end = pos;
        if (pos < got) pos++;
        if (end > start && buf[end - 1] == '\r') end--;
        buf[end] = '\0';

        char *line = buf + start;
        a_trim(line);
        if (!line[0] || line[0] == '#') continue;

        char *fields[4];
        int nf = a_split4(line, fields);
        if (nf < 4) {
            /* 字段缺失也要留一条可见记录：静默跳过会让用户以为
             * 这一行"生效了但没起作用"。 */
            struct AppListEntry *e = &g_entries[g_count++];
            for (uint32_t i = 0; i < (uint32_t)sizeof(*e); i++) {
                ((uint8_t *)e)[i] = 0;
            }
            a_trim(fields[0]);
            a_copy(e->app_id, fields[0], APPLIST_ID_MAX);
            a_copy(e->why, "字段不足：需要 appId | 显示名 | 主程序 | 卸载程序",
                   (int)sizeof(e->why));
            continue;
        }

        struct AppListEntry *e = &g_entries[g_count++];
        for (uint32_t i = 0; i < (uint32_t)sizeof(*e); i++) {
            ((uint8_t *)e)[i] = 0;
        }

        for (int i = 0; i < 4; i++) a_trim(fields[i]);
        a_copy(e->app_id, fields[0], APPLIST_ID_MAX);
        a_copy(e->display, fields[1], APPLIST_NAME_MAX);
        a_copy(e->main_path, fields[2], APPLIST_PATH_MAX);
        a_copy(e->uninstall_path, fields[3], APPLIST_PATH_MAX);
        a_normalize_path(e->main_path);
        a_normalize_path(e->uninstall_path);
        if (!e->display[0]) a_copy(e->display, e->app_id, APPLIST_NAME_MAX);

        a_validate(e);
    }
}

int applist_count(void) {
    if (!g_loaded) applist_reload();
    return g_count;
}

const struct AppListEntry *applist_at(int index) {
    if (!g_loaded) applist_reload();
    if (index < 0 || index >= g_count) return 0;
    return &g_entries[index];
}

const struct AppListEntry *applist_find(const char *app) {
    if (!app || !app[0]) return 0;
    if (!g_loaded) applist_reload();
    for (int i = 0; i < g_count; i++) {
        if (a_streq_ci(g_entries[i].app_id, app)) return &g_entries[i];
    }
    return 0;
}

int applist_valid(const char *app, char *why, int cap) {
    const struct AppListEntry *e = applist_find(app);
    if (!e) {
        if (why && cap > 0) {
            a_copy(why, "未在 applist.cfg 注册", cap);
        }
        return 0;
    }
    if (!e->valid) {
        if (why && cap > 0) a_copy(why, e->why, cap);
        return 0;
    }
    return 1;
}

int applist_launch(const char *app, const char *arg) {
    g_last_error[0] = '\0';

    const struct AppListEntry *e = applist_find(app);
    if (!e) {
        a_copy(g_last_error, "not registered in applist.cfg",
               (int)sizeof(g_last_error));
        return 0;
    }
    if (!e->valid) {
        a_copy(g_last_error, e->why, (int)sizeof(g_last_error));
        return 0;
    }

    int win = gui_open_file_path_arg(e->main_path, arg);
    if (win < 0) {
        a_copy(g_last_error, "desktop refused to start the application",
               (int)sizeof(g_last_error));
        return 0;
    }
    return 1;
}

int applist_uninstall(const char *app) {
    g_last_error[0] = '\0';

    const struct AppListEntry *e = applist_find(app);
    if (!e) {
        a_copy(g_last_error, "not registered in applist.cfg",
               (int)sizeof(g_last_error));
        return 0;
    }
    if (!e->valid) {
        a_copy(g_last_error, e->why, (int)sizeof(g_last_error));
        return 0;
    }

    /* .slyzu 必须 headless：卸载脚本不需要窗口，弹一个空窗口
     * 只会让用户以为程序卡住了。 */
    if (!slyz_r3_start_headless(e->uninstall_path, 0)) {
        a_copy(g_last_error, "uninstaller failed to start",
               (int)sizeof(g_last_error));
        return 0;
    }
    return 1;
}

const char *applist_last_error(void) {
    return g_last_error;
}
