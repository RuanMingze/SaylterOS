/* ============================================================
 * sysreg.c - 注册表重定向的持久化层
 * ------------------------------------------------------------
 * 文件格式与 system.cfg 相同：一行一个 key=value，'#' 开头为注释。
 * 写入时保留未知行，只替换同名键，避免覆盖用户手工编辑的内容。
 *
 * 注意：SlyzFS 模块本身不是多核重入的，这里用一把自旋锁把所有
 * sysreg 调用串行化；GUI/内核其它路径的 FS 访问不在本锁范围内
 * （注册表写入频率很低，且主要发生在 shell 启动的程序里）。
 * ============================================================ */

#include <stdint.h>
#include "sysreg.h"
#include "system_cfg.h"
#include "smp.h"

extern int   slyzfs_mkdir(const char *path);
extern void *slyzfs_open(const char *path, const char *mode);
extern int   slyzfs_read(void *fh, uint8_t *buf, int n);
extern int   slyzfs_write(void *fh, const uint8_t *buf, int n);
extern void  slyzfs_close(void *fh);
extern void  slyzfs_set_uid(int uid);
extern int   slyzfs_get_uid(void);

#define REG_LINE_MAX  512
#define REG_FILE_MAX  2048
#define REG_OUT_MAX   4096

static smp_lock_t g_reg_lock;
static char g_reg_in[REG_FILE_MAX];
static char g_reg_out[REG_OUT_MAX];

/* ---------------- 字符串小工具 ---------------- */

static int reg_len(const char *s) {
    int n = 0;
    while (s && s[n]) n++;
    return n;
}

static int reg_eq(const char *a, const char *b) {
    while (*a && *b && *a == *b) { a++; b++; }
    return *a == '\0' && *b == '\0';
}

static int reg_prefix(const char *s, const char *p) {
    while (*p) {
        if (*s++ != *p++) return 0;
    }
    return 1;
}

static void reg_copy(char *dst, const char *src, int cap) {
    int i = 0;
    if (cap <= 0) return;
    while (src && src[i] && i < cap - 1) { dst[i] = src[i]; i++; }
    dst[i] = '\0';
}

static void reg_append(char *dst, int cap, int *o, char c) {
    if (*o < cap - 1) dst[(*o)++] = c;
}

static void reg_append_str(char *dst, int cap, int *o, const char *s) {
    while (s && *s) reg_append(dst, cap, o, *s++);
}

static void reg_append_int(char *dst, int cap, int *o, int v) {
    char tmp[12];
    int n = 0;
    if (v < 0) { reg_append(dst, cap, o, '-'); v = -v; }
    if (v == 0) tmp[n++] = '0';
    while (v > 0) { tmp[n++] = (char)('0' + v % 10); v /= 10; }
    while (n > 0) reg_append(dst, cap, o, tmp[--n]);
}

static int reg_atoi(const char *s) {
    int sign = 1, v = 0;
    while (*s == ' ' || *s == '\t') s++;
    if (*s == '-') { sign = -1; s++; }
    while (*s >= '0' && *s <= '9') v = v * 10 + (*s++ - '0');
    return v * sign;
}

/* 只允许 [A-Za-z0-9_.-]，其它字符变 '_'。用于程序名与键名。 */
static void reg_sanitize(const char *src, char *dst, int cap) {
    int i = 0;
    if (cap <= 0) return;
    while (src && *src && i < cap - 1) {
        char c = *src++;
        int ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                 (c >= '0' && c <= '9') || c == '_' || c == '-' || c == '.';
        dst[i++] = ok ? c : '_';
    }
    dst[i] = '\0';
}

/* ---------------- 配置文件读写 ---------------- */

static int reg_read_file(const char *path, char *buf, int cap) {
    int saved = slyzfs_get_uid();
    slyzfs_set_uid(0);
    void *fh = slyzfs_open(path, "r");
    if (!fh) { slyzfs_set_uid(saved); return -1; }
    int n = slyzfs_read(fh, (uint8_t *)buf, cap - 1);
    slyzfs_close(fh);
    slyzfs_set_uid(saved);
    if (n < 0) n = 0;
    buf[n] = '\0';
    return n;
}

static int reg_write_file(const char *path, const char *buf, int len) {
    int saved = slyzfs_get_uid();
    slyzfs_set_uid(0);
    void *fh = slyzfs_open(path, "w");
    if (!fh) { slyzfs_set_uid(saved); return -1; }
    int n = slyzfs_write(fh, (const uint8_t *)buf, len);
    slyzfs_close(fh);
    slyzfs_set_uid(saved);
    return n == len ? 0 : -1;
}

/* 行是否属于 key（key= 开头，忽略前导空白）。 */
static int reg_line_is_key(const char *line, int len, const char *key) {
    int i = 0;
    while (i < len && (line[i] == ' ' || line[i] == '\t')) i++;
    int k = 0;
    while (key[k]) {
        if (i + k >= len || line[i + k] != key[k]) return 0;
        k++;
    }
    i += k;
    while (i < len && (line[i] == ' ' || line[i] == '\t')) i++;
    return i < len && line[i] == '=';
}

/* 在 key=value 文件里设置一个键（保留其它行）。返回 0 = 成功。 */
static int reg_cfg_set(const char *path, const char *key, const char *value) {
    int in_len = reg_read_file(path, g_reg_in, (int)sizeof(g_reg_in));
    if (in_len < 0) in_len = 0;

    int o = 0;
    int i = 0;
    while (i < in_len) {
        int start = i;
        while (i < in_len && g_reg_in[i] != '\n') i++;
        int end = i;
        if (i < in_len) i++;

        if (!reg_line_is_key(g_reg_in + start, end - start, key)) {
            for (int k = start; k < end; k++) reg_append(g_reg_out, (int)sizeof(g_reg_out), &o, g_reg_in[k]);
            reg_append(g_reg_out, (int)sizeof(g_reg_out), &o, '\n');
        }
    }

    reg_append_str(g_reg_out, (int)sizeof(g_reg_out), &o, key);
    reg_append(g_reg_out, (int)sizeof(g_reg_out), &o, '=');
    reg_append_str(g_reg_out, (int)sizeof(g_reg_out), &o, value ? value : "");
    reg_append(g_reg_out, (int)sizeof(g_reg_out), &o, '\n');

    return reg_write_file(path, g_reg_out, o);
}

static int reg_cfg_get(const char *path, const char *key, char *out, int cap) {
    int n = reg_read_file(path, g_reg_in, (int)sizeof(g_reg_in));
    if (n <= 0) return -1;

    int i = 0;
    while (i < n) {
        int start = i;
        while (i < n && g_reg_in[i] != '\n') i++;
        int end = i;
        if (i < n) i++;
        if (end > start && g_reg_in[end - 1] == '\r') end--;

        if (reg_line_is_key(g_reg_in + start, end - start, key)) {
            int p = start;
            while (p < end && g_reg_in[p] != '=') p++;
            p++;
            while (p < end && (g_reg_in[p] == ' ' || g_reg_in[p] == '\t')) p++;
            int j = 0;
            while (p < end && j < cap - 1) out[j++] = g_reg_in[p++];
            out[j] = '\0';
            return j;
        }
    }
    return -1;
}

/* ---------------- 系统设置映射 ---------------- */

/* 同一会话内的读回缓存：即使 system.cfg 落盘失败或内存状态还没同步，
 * 程序写进去的值也能立刻读回来，避免"写成功、读却是旧值"的怪现象。 */
struct SysCache {
    char name[24];
    char value[128];
};
static struct SysCache g_sc[12];
static int g_sc_count;

static void sc_put(const char *name, const char *value) {
    for (int i = 0; i < g_sc_count; i++) {
        if (reg_eq(g_sc[i].name, name)) {
            reg_copy(g_sc[i].value, value, (int)sizeof(g_sc[i].value));
            return;
        }
    }
    if (g_sc_count < 12) {
        reg_copy(g_sc[g_sc_count].name, name, (int)sizeof(g_sc[0].name));
        reg_copy(g_sc[g_sc_count].value, value, (int)sizeof(g_sc[0].value));
        g_sc_count++;
    }
}

static const char *sc_get(const char *name) {
    for (int i = 0; i < g_sc_count; i++) {
        if (reg_eq(g_sc[i].name, name)) return g_sc[i].value;
    }
    return 0;
}

static int reg_sys_set(const char *name, const char *value) {
    char norm[128];
    const char *filekey = 0;

    if (reg_eq(name, "theme")) {
        int light = reg_eq(value, "light") || reg_eq(value, "green") ||
                    reg_eq(value, "1");
        reg_copy(norm, light ? "light" : "dark", (int)sizeof(norm));
        filekey = "theme";
        system_cfg_set_theme(light ? SYSTEM_THEME_LIGHT_GREEN
                                   : SYSTEM_THEME_DARK_ORANGE);
    } else if (reg_eq(name, "wallpaper")) {
        reg_copy(norm, value, (int)sizeof(norm));
        filekey = "wallpaper";
        system_cfg_set_wallpaper(norm);
    } else if (reg_eq(name, "avatar")) {
        reg_copy(norm, value, (int)sizeof(norm));
        filekey = "avatar";
        system_cfg_set_avatar(norm);
    } else if (reg_eq(name, "timezone")) {
        int o = 0;
        reg_append_int(norm, (int)sizeof(norm), &o, reg_atoi(value));
        norm[o] = '\0';
        filekey = "timezone";
        system_cfg_set_timezone(reg_atoi(value));
    } else if (reg_eq(name, "lang") || reg_eq(name, "language")) {
        int zh = reg_eq(value, "zh") || reg_eq(value, "cn") || reg_eq(value, "1");
        reg_copy(norm, zh ? "zh" : "en", (int)sizeof(norm));
        filekey = "lang";
        system_cfg_set_lang(zh ? 1 : 0);
    } else if (reg_eq(name, "anim")) {
        int on = reg_eq(value, "on") || reg_eq(value, "1");
        reg_copy(norm, on ? "on" : "off", (int)sizeof(norm));
        filekey = "anim";
        system_cfg_set_anim(on);
    } else if (reg_eq(name, "boot.mode") || reg_eq(name, "bootmode")) {
        int gui = reg_eq(value, "gui") || reg_eq(value, "1");
        reg_copy(norm, gui ? "gui" : "tty", (int)sizeof(norm));
        filekey = "boot.mode";
        system_cfg_set_boot_gui(gui);
    } else if (reg_eq(name, "taskbar")) {
        if (!reg_eq(value, "bottom") && !reg_eq(value, "top") &&
            !reg_eq(value, "left")) {
            return -1;
        }
        reg_copy(norm, value, (int)sizeof(norm));
        filekey = "taskbar";
        if (reg_cfg_set("etc\\desktop.cfg", "taskbar", norm) != 0) return -1;
        sc_put("taskbar", norm);
        return 0;
    } else {
        return -1;
    }

    /* 持久化：system_cfg_set_* 可能因为当前处于系统调用上下文而写盘
     * 失败，所以这里再直接写一次 etc\system.cfg（同 key=value 格式）。 */
    if (reg_cfg_set("etc\\system.cfg", filekey, norm) != 0) {
        extern void kserial_puts(const char *s);
        kserial_puts("[REG] system.cfg write failed: ");
        kserial_puts(filekey);
        kserial_puts("\r\n");
        return -1;
    }
    sc_put(name, norm);
    return 0;
}

static int reg_sys_get(const char *name, char *out, int cap) {
    const char *cached = sc_get(name);
    if (cached) {
        reg_copy(out, cached, cap);
        return reg_len(out);
    }

    char tmp[64];
    if (reg_eq(name, "theme")) {
        reg_copy(out, system_cfg_theme() == SYSTEM_THEME_LIGHT_GREEN ? "light" : "dark", cap);
        return reg_len(out);
    }
    if (reg_eq(name, "wallpaper")) {
        reg_copy(out, system_cfg_wallpaper(), cap);
        return reg_len(out);
    }
    if (reg_eq(name, "avatar")) {
        reg_copy(out, system_cfg_avatar(), cap);
        return reg_len(out);
    }
    if (reg_eq(name, "timezone")) {
        int o = 0;
        reg_append_int(tmp, (int)sizeof(tmp), &o, system_cfg_timezone());
        reg_copy(out, tmp, cap);
        return reg_len(out);
    }
    if (reg_eq(name, "lang") || reg_eq(name, "language")) {
        reg_copy(out, system_cfg_lang() ? "zh" : "en", cap);
        return reg_len(out);
    }
    if (reg_eq(name, "anim")) {
        reg_copy(out, system_cfg_anim() ? "on" : "off", cap);
        return reg_len(out);
    }
    if (reg_eq(name, "boot.mode") || reg_eq(name, "bootmode")) {
        reg_copy(out, system_cfg_boot_gui() ? "gui" : "tty", cap);
        return reg_len(out);
    }
    if (reg_eq(name, "taskbar")) {
        return reg_cfg_get("etc\\desktop.cfg", "taskbar", out, cap);
    }
    return -1;
}

/* ---------------- 对外入口 ---------------- */

int sysreg_set(const char *key, const char *value) {
    if (!key || !value) return -1;

    int rc = -1;
    smp_spin_lock(&g_reg_lock);

    if (reg_prefix(key, "sys.")) {
        rc = reg_sys_set(key + 4, value);
    } else if (reg_prefix(key, "app.")) {
        /* app.<程序名>.<键> */
        const char *p = key + 4;
        char app[32];
        int n = 0;
        while (*p && *p != '.' && n < (int)sizeof(app) - 1) app[n++] = *p++;
        app[n] = '\0';
        if (*p == '.') p++;
        if (app[0] && *p) {
            char sapp[40], skey[96], path[120];
            reg_sanitize(app, sapp, (int)sizeof(sapp));
            reg_sanitize(p, skey, (int)sizeof(skey));
            int saved = slyzfs_get_uid();
            slyzfs_set_uid(0);
            slyzfs_mkdir("etc\\apps");
            slyzfs_set_uid(saved);
            /* 目录创建用 root；随后写文件由 reg_cfg_set 自己提权。 */
            int o = 0;
            reg_append_str(path, (int)sizeof(path), &o, "etc\\apps\\");
            reg_append_str(path, (int)sizeof(path), &o, sapp);
            reg_append_str(path, (int)sizeof(path), &o, ".cfg");
            if (o < (int)sizeof(path)) rc = reg_cfg_set(path, skey, value);
        }
    }

    smp_spin_unlock(&g_reg_lock);
    return rc;
}

int sysreg_get(const char *key, char *out, int cap) {
    if (!key || !out || cap <= 0) return -1;

    int rc = -1;
    smp_spin_lock(&g_reg_lock);

    if (reg_prefix(key, "sys.")) {
        rc = reg_sys_get(key + 4, out, cap);
    } else if (reg_prefix(key, "app.")) {
        const char *p = key + 4;
        char app[32];
        int n = 0;
        while (*p && *p != '.' && n < (int)sizeof(app) - 1) app[n++] = *p++;
        app[n] = '\0';
        if (*p == '.') p++;
        if (app[0] && *p) {
            char sapp[40], skey[96], path[120];
            reg_sanitize(app, sapp, (int)sizeof(sapp));
            reg_sanitize(p, skey, (int)sizeof(skey));
            int o = 0;
            reg_append_str(path, (int)sizeof(path), &o, "etc\\apps\\");
            reg_append_str(path, (int)sizeof(path), &o, sapp);
            reg_append_str(path, (int)sizeof(path), &o, ".cfg");
            if (o < (int)sizeof(path)) rc = reg_cfg_get(path, skey, out, cap);
        }
    }

    smp_spin_unlock(&g_reg_lock);
    return rc;
}
