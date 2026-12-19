/* ============================================================
 * gui_icon.c - 桌面图标策略层
 * ------------------------------------------------------------
 * icon.c 只负责"给定字节/路径，解出像素并缓存"；这一层决定"这个
 * 窗口该用哪个图标"。查找顺序（与文档一致）：
 *
 *   1. .slyz 内嵌 ICON 段（编译期打进镜像，最可靠）；
 *   2. 与 .slyz/.exe 同目录同名的 .slyo / .png；
 *   3. system\icons\<slug>.slyo / .png（系统图标库）；
 *   4. 当前目录下的 <slug>.slyo / .png；
 *   5. 内置矢量图标（gui_core.c 的 icon_* 函数）。
 *
 * 第 5 步是回退而不是主路径：内置应用也应当由图标资源提供图标，
 * 矢量函数保留是为了在图标文件缺失时界面不至于空白。
 *
 * 负缓存：
 *   查找失败时会把路径记进短时黑名单（5 秒）。任务栏每帧都会请求
 *   图标，没有负缓存就会每帧对不存在的文件做一次目录查找，在
 *   SlyzFS 上是实打实的 I/O。5 秒后自动重试，兼顾"运行期新装图标"。
 * ============================================================ */

#include <stdint.h>

#include "gui_internal.h"
#include "icon.h"
#include "slyz3.h"
#include "mem.h"
#include "net.h"

/* ============================================================
 * 内嵌图标绑定
 * ------------------------------------------------------------
 * 绑定持有数据的独立副本，而不是指向 .slyz 镜像。原因：镜像在应用
 * 退出时被 kfree，若绑定还在（例如窗口销毁顺序晚一拍），直接引用
 * 就是悬垂指针。副本上限 256KB，正常 SLYO 只有几 KB。
 * ============================================================ */

#define GUI_ICON_EMBED_BYTES (256u * 1024u)
#define GUI_ICON_MISS_MAX    16
#define GUI_ICON_MISS_TTL_US (5u * 1000u * 1000u)
#define GUI_ICON_PATH_MAX    112

struct GuiIconEmbed {
    int      used;
    int      win;
    uint8_t *data;
    int      len;
    int      format;
    char     key[32];
};

struct GuiIconMiss {
    int      used;
    char     path[GUI_ICON_PATH_MAX];
    uint32_t when_us;
};

static struct GuiIconEmbed g_embeds[GUI_WIN_MAX];
static struct GuiIconMiss  g_miss[GUI_ICON_MISS_MAX];

/* ---------------- 字符串工具 ---------------- */

static int gic_strlen(const char *s) {
    int n = 0;
    while (s && s[n]) n++;
    return n;
}

static int gic_strcmp(const char *a, const char *b) {
    while (*a && *b && *a == *b) { a++; b++; }
    return (int)(unsigned char)*a - (int)(unsigned char)*b;
}

static void gic_copy(char *dst, int cap, const char *src) {
    int i = 0;
    if (cap <= 0) return;
    while (src && src[i] && i < cap - 1) {
        dst[i] = src[i];
        i++;
    }
    dst[i] = '\0';
}

static void gic_append(char *dst, int cap, const char *src) {
    int len = gic_strlen(dst);
    int i = 0;
    while (src && src[i] && len + i < cap - 1) {
        dst[len + i] = src[i];
        i++;
    }
    dst[len + i] = '\0';
}

/* 去掉路径里的扩展名，得到同名图标的基路径。 */
static void gic_strip_ext(char *path) {
    int len = gic_strlen(path);
    for (int i = len - 1; i >= 0; i--) {
        if (path[i] == '\\' || path[i] == '/') break;
        if (path[i] == '.') {
            path[i] = '\0';
            return;
        }
    }
}

/* ---------------- 负缓存 ---------------- */

static int gic_miss_hit(const char *path, uint32_t now) {
    for (int i = 0; i < GUI_ICON_MISS_MAX; i++) {
        if (!g_miss[i].used) continue;
        if (gic_strcmp(g_miss[i].path, path) != 0) continue;
        if (now - g_miss[i].when_us < GUI_ICON_MISS_TTL_US) return 1;
        /* 过期：清掉，允许重新尝试。 */
        g_miss[i].used = 0;
        g_miss[i].path[0] = '\0';
    }
    return 0;
}

static void gic_miss_add(const char *path, uint32_t now) {
    int slot = -1;
    for (int i = 0; i < GUI_ICON_MISS_MAX; i++) {
        if (!g_miss[i].used) { slot = i; break; }
    }
    if (slot < 0) {
        /* 全满时覆盖最旧的一条。 */
        uint32_t oldest = 0xFFFFFFFFu;
        for (int i = 0; i < GUI_ICON_MISS_MAX; i++) {
            if (g_miss[i].when_us <= oldest) {
                oldest = g_miss[i].when_us;
                slot = i;
            }
        }
    }
    if (slot < 0) return;
    g_miss[slot].used = 1;
    gic_copy(g_miss[slot].path, GUI_ICON_PATH_MAX, path);
    g_miss[slot].when_us = now;
}

/* ---------------- 内嵌绑定 ---------------- */

int gui_icon_register_embedded(int win, const uint8_t *data, int len, int format) {
    if (win < 0 || win >= GUI_WIN_MAX) return 0;
    if (!data || len <= 0 || len > (int)GUI_ICON_EMBED_BYTES) return 0;

    struct GuiIconEmbed *e = &g_embeds[win];
    if (e->used && e->data) {
        kfree(e->data);
        e->data = 0;
    }
    e->used = 0;

    uint8_t *copy = (uint8_t *)kmalloc_tag((uint32_t)len, "icon-embed");
    if (!copy) return 0;
    for (int i = 0; i < len; i++) copy[i] = data[i];

    e->used = 1;
    e->win = win;
    e->data = copy;
    e->len = len;
    e->format = format;
    e->key[0] = 'e';
    e->key[1] = 'm';
    e->key[2] = 'b';
    e->key[3] = ':';
    /* 键用窗口号区分：同一窗口的内嵌图标互不覆盖，也便于整体失效。 */
    if (win >= 10) {
        e->key[4] = (char)('0' + (win / 10) % 10);
        e->key[5] = (char)('0' + win % 10);
        e->key[6] = '\0';
    } else {
        e->key[4] = (char)('0' + win);
        e->key[5] = '\0';
    }
    return 1;
}

void gui_icon_unregister(int win) {
    if (win < 0 || win >= GUI_WIN_MAX) return;
    struct GuiIconEmbed *e = &g_embeds[win];
    if (!e->used) return;
    if (e->data) kfree(e->data);
    e->data = 0;
    e->len = 0;
    e->used = 0;
    icon_forget(e->key);
}

void gui_icon_clear(void) {
    for (int i = 0; i < GUI_WIN_MAX; i++) gui_icon_unregister(i);
    for (int i = 0; i < GUI_ICON_MISS_MAX; i++) {
        g_miss[i].used = 0;
        g_miss[i].path[0] = '\0';
    }
    icon_cache_clear();
}

/* ---------------- 查找 ---------------- */

static int gic_try_file(const char *path, int size, uint32_t color, uint32_t now) {
    if (gic_miss_hit(path, now)) return ICON_NONE;
    int handle = icon_from_file(path, size, color);
    if (handle == ICON_NONE) gic_miss_add(path, now);
    return handle;
}

/* 在基路径上依次尝试 .slyo 与 .png。 */
static int gic_try_base(const char *base, int size, uint32_t color, uint32_t now) {
    char path[GUI_ICON_PATH_MAX];

    gic_copy(path, GUI_ICON_PATH_MAX, base);
    gic_append(path, GUI_ICON_PATH_MAX, ".slyo");
    int handle = gic_try_file(path, size, color, now);
    if (handle != ICON_NONE) return handle;

    gic_copy(path, GUI_ICON_PATH_MAX, base);
    gic_append(path, GUI_ICON_PATH_MAX, ".png");
    return gic_try_file(path, size, color, now);
}

static const struct GuiAppDef *gic_app_def(int win) {
    for (int i = 0; i < GUI_APP_COUNT; i++) {
        if (g_apps[i].win == win) return &g_apps[i];
    }
    return 0;
}

int gui_icon_handle(int win, int size, uint32_t color) {
    if (size <= 0) size = 20;
    uint32_t now = net_now_us();

    /* 1. 内嵌 ICON 段 */
    if (win >= 0 && win < GUI_WIN_MAX && g_embeds[win].used) {
        struct GuiIconEmbed *e = &g_embeds[win];
        int handle = icon_from_memory(e->key, e->data, e->len, e->format,
                                      size, color);
        if (handle != ICON_NONE) return handle;
    }

    /* 2. 与 .slyz / .exe 同目录同名的图标 */
    const char *app_path = gui_app_path(win);
    if (app_path && app_path[0]) {
        char base[GUI_ICON_PATH_MAX];
        gic_copy(base, GUI_ICON_PATH_MAX, app_path);
        gic_strip_ext(base);
        int handle = gic_try_base(base, size, color, now);
        if (handle != ICON_NONE) return handle;
    }

    /* 3/4. 系统图标库与当前目录 */
    const struct GuiAppDef *def = gic_app_def(win);
    if (def && def->icon && def->icon[0]) {
        char base[GUI_ICON_PATH_MAX];
        gic_copy(base, GUI_ICON_PATH_MAX, "system\\icons\\");
        gic_append(base, GUI_ICON_PATH_MAX, def->icon);
        int handle = gic_try_base(base, size, color, now);
        if (handle != ICON_NONE) return handle;

        return gic_try_base(def->icon, size, color, now);
    }

    return ICON_NONE;
}

/* 内置矢量图标：只在图标资源缺失时使用。 */
static void gic_vector(int win, int x, int y, int s, uint32_t color) {
    if (win == WIN_FILES) {
        icon_folder(x, y, s, color);
    } else if (win == WIN_EDITOR) {
        icon_editor(x, y, s, color);
    } else if (win == WIN_TERM) {
        icon_terminal(x, y, s, color);
    } else if (win == WIN_BROWSER) {
        icon_globe(x, y, s, color);
    } else if (win == WIN_TASKMGR) {
        icon_chart(x, y, s, color);
    } else if (win == WIN_CALC) {
        icon_calc(x, y, s, color);
    } else if (win == WIN_SLYZ) {
        icon_fault(x, y, s, color);
    } else if (win == WIN_EXTERNAL) {
        icon_editor(x, y, s, color);
    } else {
        icon_settings(x, y, s, color);
    }
}

void gui_icon_draw(int win, int x, int y, int size, uint32_t color) {
    int handle = gui_icon_handle(win, size, color);
    if (handle == ICON_NONE) {
        gic_vector(win, x, y, size, color);
        return;
    }
    icon_draw(handle, x, y, size);
}

/* 按"图标描述"绘制：桌面快捷方式用。
 *   - 带路径分隔符或扩展名：当作 SlyzFS 路径；
 *   - 纯单词：当作 system\icons 下的 slug。
 * 返回 1 表示画了位图，0 表示调用方需要自行回退。 */
int gui_icon_draw_named(const char *icon, int x, int y, int size, uint32_t color) {
    if (!icon || !icon[0] || size <= 0) return 0;

    int is_path = 0;
    for (const char *p = icon; *p; p++) {
        if (*p == '\\' || *p == '/' || *p == '.') {
            is_path = 1;
            break;
        }
    }

    uint32_t now = net_now_us();
    int handle = ICON_NONE;

    if (is_path) {
        handle = gic_try_file(icon, size, color, now);
    } else {
        char base[GUI_ICON_PATH_MAX];
        gic_copy(base, GUI_ICON_PATH_MAX, "system\\icons\\");
        gic_append(base, GUI_ICON_PATH_MAX, icon);
        handle = gic_try_base(base, size, color, now);
        if (handle == ICON_NONE) {
            handle = gic_try_base(icon, size, color, now);
        }
    }

    if (handle == ICON_NONE) return 0;
    icon_draw(handle, x, y, size);
    return 1;
}
