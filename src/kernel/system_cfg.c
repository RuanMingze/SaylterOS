/* ============================================================
 * system_cfg.c - 全局系统配置实现
 * ------------------------------------------------------------
 * 配置文件是纯文本，示例：
 *
 *   # SaylterOS system configuration
 *   # boot.mode = tty : text shell at startup
 *   # boot.mode = gui : graphical login and desktop
 *   boot.mode=gui
 *   timezone=8
 *
 * 读取发生在 shell_main 挂载文件系统之后、进入任何登录界面之前，
 * 因此 GUI 模式可以完全跳过 TTY banner 与 TTY 登录。
 *
 * 写回策略：配置文件里除 boot.mode / mode / timezone / tz 之外的行
 * （包括用户自己添加的注释和未知键）全部原样保留，只重建这两行，
 * 这样 `nano etc\system.cfg` 手工加的内容不会被设置页覆盖掉。
 * ============================================================ */

#include <stdint.h>
#include "system_cfg.h"
#include "install_marker.h"
#include "lang.h"

/* ---- SlyzFS 接口（与 shell.c / auth.c 使用同一组 C 入口） ---- */
extern int   slyzfs_mkdir(const char *path);
extern void *slyzfs_open(const char *path, const char *mode);
extern int   slyzfs_read(void *fh, uint8_t *buf, int n);
extern int   slyzfs_write(void *fh, const uint8_t *buf, int n);
extern void  slyzfs_close(void *fh);
extern void  slyzfs_set_uid(int uid);
extern int   slyzfs_get_uid(void);

#define CFG_MAX_BYTES 2048
#define CFG_TZ_MIN    (-12)
#define CFG_TZ_MAX    14
#define CFG_PATH_MAX  160

/* 安装器写入的启动模式标记扇区（见 src\boot\installer.asm）。
 * 只有首次启动、etc\system.cfg 还不存在时才会读它。 */
#define CFG_BOOTMODE_LBA 8191u

extern int blk_read(uint32_t lba, uint8_t *buf);

static int cfg_bootmode_flag_gui(void) {
    uint8_t sec[512];
    if (!blk_read(CFG_BOOTMODE_LBA, sec)) return 0;
    static const char magic[8] = { 'S','L','Y','B','M','O','D','E' };
    for (int i = 0; i < 8; i++) {
        if (sec[i] != (uint8_t)magic[i]) return 0;
    }
    return sec[8] == 1;
}

static int g_boot_gui = 0;
static int g_timezone = 8;
/* 界面语言：0 = English，1 = 简体中文。首次生成配置时默认中文，
 * 因为本机面向中文用户；改成 lang=en 即可回到英文界面。 */
static int g_lang = 1;
/* 外观：壁纸与头像都是 SlyzFS 绝对路径，空表示使用内置样式。
 * 出厂默认指向镜像预置的 JPEG 壁纸与 SVG 头像；设置页可以选择
 * 其他文件或"还原默认"（清空后由 cfg_parse 补回这两个值）。 */
#define CFG_DEFAULT_WALLPAPER "system\\wallpapers\\default.bmp"
#define CFG_DEFAULT_AVATAR    "system\\avatars\\default.svg"

static char g_wallpaper[CFG_PATH_MAX] = CFG_DEFAULT_WALLPAPER;
static char g_avatar[CFG_PATH_MAX] = CFG_DEFAULT_AVATAR;

/* 界面主题：默认深色科技橙。 */
static int g_theme = SYSTEM_THEME_DARK_ORANGE;
/* 界面动画：默认关闭。 */
static int g_anim = 0;

/* 材质特效（Mica）：1 = 窗口/任务栏/面板使用壁纸模糊玻璃。
 * 出厂默认开启——它只在 GPU 后端可用时真正生效，没有硬件加速的
 * 机器由 GUI 侧自动禁用，不会因为默认值而掉帧。
 * 配置项写作 mica=on / mica=off（也接受 effects=1/0）。 */
static int g_mica = 1;

/* 网络授时（NTP/SNTP）。
 *   ntp.auto   1 = 进入桌面后自动校时一次
 *   ntp.server 主授时服务器，默认国家授时中心
 *   ntp.last_* 最近一次同步结果，仅用于设置页展示
 * 这里的默认值只影响首次启动生成配置；用户改过的值以配置文件为准。 */
#define CFG_DEFAULT_NTP_SERVER "ntp.ntsc.ac.cn"
static int  g_ntp_auto = 1;
static char g_ntp_server[128] = CFG_DEFAULT_NTP_SERVER;
static char g_ntp_last_status[16] = "none";
static char g_ntp_last_time[40] = "";

static int g_loaded = 0;
/* etc\system.cfg 是否已经成功写入内存并落盘。首次启动导入用户后，
 * install_apply_first_boot() 需要它确认配置已经生效再清标记。 */
static int g_cfg_ready = 0;

int system_cfg_ready(void) {
    return g_cfg_ready;
}

/* 最近一次从磁盘读到的原始内容。写回时以它为底稿过滤托管行。 */
static char g_raw[CFG_MAX_BYTES];
static int  g_raw_len = 0;

static int cfg_strlen(const char *s) {
    int n = 0;
    while (s && s[n]) n++;
    return n;
}

static int cfg_strcmp(const char *a, const char *b) {
    while (*a && *b && *a == *b) {
        a++;
        b++;
    }
    return (int)(unsigned char)*a - (int)(unsigned char)*b;
}

static void cfg_copy_str(char *dst, const char *src, int cap) {
    int i = 0;
    if (cap <= 0) return;
    while (src && src[i] && i < cap - 1) {
        dst[i] = src[i];
        i++;
    }
    dst[i] = '\0';
}

static int cfg_is_space(char c) {
    return c == ' ' || c == '\t' || c == '\r' || c == '\n';
}

static int cfg_read_all(char *buf, int cap) {
    int saved = slyzfs_get_uid();
    slyzfs_set_uid(0);

    void *fh = slyzfs_open(SYSTEM_CFG_PATH, "r");
    if (!fh) {
        slyzfs_set_uid(saved);
        return -1;
    }

    int total = 0;
    while (total < cap - 1) {
        int n = slyzfs_read(fh, (uint8_t *)buf + total, cap - 1 - total);
        if (n <= 0) break;
        total += n;
    }
    slyzfs_close(fh);
    slyzfs_set_uid(saved);

    buf[total] = '\0';
    return total;
}

static int cfg_write_all(const char *data, int len) {
    int saved = slyzfs_get_uid();
    slyzfs_set_uid(0);

    void *fh = slyzfs_open(SYSTEM_CFG_PATH, "w");
    if (!fh) {
        slyzfs_set_uid(saved);
        return 0;
    }

    int total = 0;
    while (total < len) {
        int n = slyzfs_write(fh, (const uint8_t *)data + total, len - total);
        if (n <= 0) break;
        total += n;
    }
    slyzfs_close(fh);
    slyzfs_set_uid(saved);
    return total == len;
}

/* 十进制解析，允许前导 +/-。成功返回 1。 */
static int cfg_parse_int(const char *s, int *out) {
    int sign = 1;
    int i = 0;
    int v = 0;
    int any = 0;

    while (s[i] == ' ' || s[i] == '\t') i++;
    if (s[i] == '-') {
        sign = -1;
        i++;
    } else if (s[i] == '+') {
        i++;
    }
    while (s[i] >= '0' && s[i] <= '9') {
        v = v * 10 + (s[i] - '0');
        i++;
        any = 1;
    }
    if (!any) return 0;
    *out = sign * v;
    return 1;
}

/* 解析 key=value。未知键忽略；timezone 支持带符号整数。 */
static void cfg_parse(const char *buf, int len) {
    int i = 0;

    while (i < len) {
        while (i < len && cfg_is_space(buf[i])) i++;
        if (i >= len) break;

        if (buf[i] == '#') {
            while (i < len && buf[i] != '\n') i++;
            continue;
        }

        char key[32];
        int kn = 0;
        while (i < len && buf[i] != '=' && buf[i] != '\n' && kn < (int)sizeof(key) - 1) {
            if (!cfg_is_space(buf[i])) key[kn++] = buf[i];
            i++;
        }
        key[kn] = '\0';

        if (i >= len || buf[i] != '=') {
            /* 不是 key=value 行：整行跳过。必须先吃掉的换行，
             * 否则外层循环会原地打转。 */
            while (i < len && buf[i] != '\n') i++;
            if (i < len) i++;
            continue;
        }
        i++;   /* 跳过 '=' */

        while (i < len && (buf[i] == ' ' || buf[i] == '\t')) i++;

        char value[CFG_PATH_MAX];
        int vn = 0;
        while (i < len && buf[i] != '\n' && buf[i] != '\r' && vn < (int)sizeof(value) - 1) {
            value[vn++] = buf[i];
            i++;
        }
        value[vn] = '\0';

        /* 去掉值尾部的空白 */
        while (vn > 0 && cfg_is_space(value[vn - 1])) {
            value[--vn] = '\0';
        }

        if (cfg_strcmp(key, "boot.mode") == 0 || cfg_strcmp(key, "mode") == 0) {
            if (cfg_strcmp(value, "gui") == 0 ||
                cfg_strcmp(value, "graphical") == 0) {
                g_boot_gui = 1;
            } else {
                g_boot_gui = 0;
            }
        } else if (cfg_strcmp(key, "timezone") == 0 || cfg_strcmp(key, "tz") == 0) {
            int tz = 0;
            if (cfg_parse_int(value, &tz)) {
                if (tz < CFG_TZ_MIN) tz = CFG_TZ_MIN;
                if (tz > CFG_TZ_MAX) tz = CFG_TZ_MAX;
                g_timezone = tz;
            }
        } else if (cfg_strcmp(key, "lang") == 0 ||
                   cfg_strcmp(key, "language") == 0) {
            if (cfg_strcmp(value, "en") == 0 ||
                cfg_strcmp(value, "english") == 0) {
                g_lang = LANG_EN;
            } else if (cfg_strcmp(value, "zh") == 0 ||
                       cfg_strcmp(value, "zh-cn") == 0 ||
                       cfg_strcmp(value, "zh-hans") == 0 ||
                       cfg_strcmp(value, "cn") == 0 ||
                       cfg_strcmp(value, "chinese") == 0) {
                g_lang = LANG_ZH;
            } else if (cfg_strcmp(value, "zh-hant") == 0 ||
                       cfg_strcmp(value, "zh-tw") == 0 ||
                       cfg_strcmp(value, "zh-hk") == 0 ||
                       cfg_strcmp(value, "traditional") == 0) {
                g_lang = LANG_ZH_HANT;
            } else if (cfg_strcmp(value, "ja") == 0 ||
                       cfg_strcmp(value, "jp") == 0 ||
                       cfg_strcmp(value, "japanese") == 0) {
                g_lang = LANG_JA;
            }
        } else if (cfg_strcmp(key, "wallpaper") == 0) {
            /* 空值表示"使用默认壁纸"：设置页的还原默认就是写空，
             * 再由这里补回出厂素材路径。 */
            cfg_copy_str(g_wallpaper, value[0] ? value : CFG_DEFAULT_WALLPAPER,
                         CFG_PATH_MAX);
        } else if (cfg_strcmp(key, "avatar") == 0) {
            cfg_copy_str(g_avatar, value[0] ? value : CFG_DEFAULT_AVATAR,
                         CFG_PATH_MAX);
        } else if (cfg_strcmp(key, "theme") == 0) {
            if (cfg_strcmp(value, "light") == 0 ||
                cfg_strcmp(value, "green") == 0 ||
                cfg_strcmp(value, "light_green") == 0) {
                g_theme = SYSTEM_THEME_LIGHT_GREEN;
            } else {
                g_theme = SYSTEM_THEME_DARK_ORANGE;
            }
        } else if (cfg_strcmp(key, "anim") == 0 ||
                   cfg_strcmp(key, "animation") == 0) {
            g_anim = (cfg_strcmp(value, "on") == 0 ||
                      cfg_strcmp(value, "1") == 0 ||
                      cfg_strcmp(value, "yes") == 0) ? 1 : 0;
        } else if (cfg_strcmp(key, "mica") == 0 || cfg_strcmp(key, "effects") == 0) {
            g_mica = (cfg_strcmp(value, "on") == 0 ||
                      cfg_strcmp(value, "1") == 0 ||
                      cfg_strcmp(value, "yes") == 0) ? 1 : 0;
        } else if (cfg_strcmp(key, "ntp.auto") == 0) {
            g_ntp_auto = (cfg_strcmp(value, "1") == 0 ||
                          cfg_strcmp(value, "on") == 0 ||
                          cfg_strcmp(value, "yes") == 0) ? 1 : 0;
        } else if (cfg_strcmp(key, "ntp.server") == 0) {
            cfg_copy_str(g_ntp_server,
                         value[0] ? value : CFG_DEFAULT_NTP_SERVER, 128);
        } else if (cfg_strcmp(key, "ntp.last_status") == 0) {
            cfg_copy_str(g_ntp_last_status, value, 16);
        } else if (cfg_strcmp(key, "ntp.last_time") == 0) {
            cfg_copy_str(g_ntp_last_time, value, 40);
        }
    }
}

/* 判断一行是否是托管键（key 允许前导空白，'#' 开头一律不算）。 */
static int cfg_line_owns_key(const char *line, int len, const char *key) {
    int i = 0;
    int kl = cfg_strlen(key);

    while (i < len && (line[i] == ' ' || line[i] == '\t')) i++;
    if (i >= len || line[i] == '#') return 0;
    if (i + kl > len) return 0;

    for (int k = 0; k < kl; k++) {
        if (line[i + k] != key[k]) return 0;
    }
    i += kl;
    if (i < len && line[i] != '=') return 0;
    return 1;
}

static int cfg_buf_append(char *out, int cap, int *o, const char *s) {
    while (*s) {
        if (*o >= cap - 1) return 0;
        out[(*o)++] = *s++;
    }
    return 1;
}

static int cfg_buf_append_line(char *out, int cap, int *o, const char *s) {
    if (!cfg_buf_append(out, cap, o, s)) return 0;
    if (*o >= cap - 1) return 0;
    out[(*o)++] = '\n';
    return 1;
}

static int cfg_buf_append_int(char *out, int cap, int *o, int v) {
    char tmp[16];
    int n = 0;

    if (v < 0) {
        if (*o >= cap - 1) return 0;
        out[(*o)++] = '-';
        v = -v;
    }
    if (v == 0) {
        tmp[n++] = '0';
    } else {
        while (v > 0 && n < (int)sizeof(tmp)) {
            tmp[n++] = (char)('0' + (v % 10));
            v /= 10;
        }
    }
    while (n > 0) {
        if (*o >= cap - 1) return 0;
        out[(*o)++] = tmp[--n];
    }
    return 1;
}

/* 用原始内容 + 新的托管键组装配置文件并落盘。 */
static int cfg_save_state(int gui, int tz, int lang, int theme, int anim,
                          const char *wallpaper, const char *avatar) {
    char out[CFG_MAX_BYTES];
    int o = 0;

    if (g_raw_len <= 0) {
        if (!cfg_buf_append_line(out, (int)sizeof(out), &o,
                "# SaylterOS system configuration")) return 0;
        if (!cfg_buf_append_line(out, (int)sizeof(out), &o, "#")) return 0;
        if (!cfg_buf_append_line(out, (int)sizeof(out), &o,
                "# boot.mode = tty : text shell at startup")) return 0;
        if (!cfg_buf_append_line(out, (int)sizeof(out), &o,
                "# boot.mode = gui : graphical login and desktop")) return 0;
        if (!cfg_buf_append_line(out, (int)sizeof(out), &o, "#")) return 0;
        if (!cfg_buf_append_line(out, (int)sizeof(out), &o,
                "# timezone = UTC offset in hours, -12 .. 14")) return 0;
        if (!cfg_buf_append_line(out, (int)sizeof(out), &o, "#")) return 0;
        if (!cfg_buf_append_line(out, (int)sizeof(out), &o,
                "# lang = zh : 简体中文界面")) return 0;
        if (!cfg_buf_append_line(out, (int)sizeof(out), &o,
                "# lang = en : English interface")) return 0;
        if (!cfg_buf_append_line(out, (int)sizeof(out), &o, "#")) return 0;
        if (!cfg_buf_append_line(out, (int)sizeof(out), &o,
                "# wallpaper = .bmp/.jpg/.png/.svg path (empty = default)")) return 0;
        if (!cfg_buf_append_line(out, (int)sizeof(out), &o,
                "# avatar    = .bmp/.jpg/.png/.svg path (empty = default)")) return 0;
        if (!cfg_buf_append_line(out, (int)sizeof(out), &o, "#")) return 0;
        if (!cfg_buf_append_line(out, (int)sizeof(out), &o,
                "# Edit with: nano etc\\system.cfg   then reboot.")) return 0;
    } else {
        int i = 0;
        while (i < g_raw_len) {
            int start = i;
            while (i < g_raw_len && g_raw[i] != '\n') i++;
            int end = i;
            if (i < g_raw_len) i++;

            if (cfg_line_owns_key(g_raw + start, end - start, "boot.mode") ||
                cfg_line_owns_key(g_raw + start, end - start, "mode") ||
                cfg_line_owns_key(g_raw + start, end - start, "timezone") ||
                cfg_line_owns_key(g_raw + start, end - start, "tz") ||
                cfg_line_owns_key(g_raw + start, end - start, "lang") ||
                cfg_line_owns_key(g_raw + start, end - start, "language") ||
                cfg_line_owns_key(g_raw + start, end - start, "theme") ||
                cfg_line_owns_key(g_raw + start, end - start, "anim") ||
                cfg_line_owns_key(g_raw + start, end - start, "animation") ||
                cfg_line_owns_key(g_raw + start, end - start, "mica") ||
                cfg_line_owns_key(g_raw + start, end - start, "effects") ||
                cfg_line_owns_key(g_raw + start, end - start, "wallpaper") ||
                cfg_line_owns_key(g_raw + start, end - start, "avatar") ||
                cfg_line_owns_key(g_raw + start, end - start, "ntp.auto") ||
                cfg_line_owns_key(g_raw + start, end - start, "ntp.server") ||
                cfg_line_owns_key(g_raw + start, end - start, "ntp.last_status") ||
                cfg_line_owns_key(g_raw + start, end - start, "ntp.last_time")) {
                continue;
            }

            if (o + (end - start) + 2 >= (int)sizeof(out)) return 0;
            for (int k = start; k < end; k++) out[o++] = g_raw[k];
            out[o++] = '\n';
        }
    }

    if (!cfg_buf_append_line(out, (int)sizeof(out), &o,
            gui ? "boot.mode=gui" : "boot.mode=tty")) return 0;
    if (!cfg_buf_append_line(out, (int)sizeof(out), &o, "timezone=")) return 0;
    if (!cfg_buf_append_int(out, (int)sizeof(out), &o, tz)) return 0;
    /* append_int 在 timezone= 之后追加数字，还需要换行。 */
    if (o >= (int)sizeof(out) - 1) return 0;
    out[o++] = '\n';

    if (!cfg_buf_append_line(out, (int)sizeof(out), &o,
            lang == LANG_ZH ? "lang=zh-Hans" :
            lang == LANG_ZH_HANT ? "lang=zh-Hant" :
            lang == LANG_JA ? "lang=ja" : "lang=en")) return 0;

    if (!cfg_buf_append_line(out, (int)sizeof(out), &o,
            theme == SYSTEM_THEME_LIGHT_GREEN ? "theme=light" : "theme=dark")) {
        return 0;
    }
    if (!cfg_buf_append_line(out, (int)sizeof(out), &o,
            anim ? "anim=on" : "anim=off")) return 0;
    /* 材质特效跟随每一次配置保存一起写出，避免"改壁纸把特效设置
     * 冲掉"这类丢配置问题（与 ntp.* 的处理方式一致）。 */
    if (!cfg_buf_append_line(out, (int)sizeof(out), &o,
            g_mica ? "mica=on" : "mica=off")) return 0;

    if (!cfg_buf_append_line(out, (int)sizeof(out), &o, "wallpaper=")) return 0;
    if (!cfg_buf_append(out, (int)sizeof(out), &o, wallpaper ? wallpaper : "")) return 0;
    if (!cfg_buf_append_line(out, (int)sizeof(out), &o, "")) return 0;

    if (!cfg_buf_append_line(out, (int)sizeof(out), &o, "avatar=")) return 0;
    if (!cfg_buf_append(out, (int)sizeof(out), &o, avatar ? avatar : "")) return 0;
    if (!cfg_buf_append_line(out, (int)sizeof(out), &o, "")) return 0;

    /* 网络授时：四个键统一在本函数写出，任何一次配置保存都会保留它们，
     * 不会因为改了壁纸就把授时设置丢掉。 */
    if (!cfg_buf_append_line(out, (int)sizeof(out), &o,
            g_ntp_auto ? "ntp.auto=1" : "ntp.auto=0")) return 0;
    if (!cfg_buf_append_line(out, (int)sizeof(out), &o, "ntp.server=")) return 0;
    if (!cfg_buf_append(out, (int)sizeof(out), &o, g_ntp_server)) return 0;
    if (!cfg_buf_append_line(out, (int)sizeof(out), &o, "")) return 0;
    if (!cfg_buf_append_line(out, (int)sizeof(out), &o, "ntp.last_status=")) return 0;
    if (!cfg_buf_append(out, (int)sizeof(out), &o, g_ntp_last_status)) return 0;
    if (!cfg_buf_append_line(out, (int)sizeof(out), &o, "")) return 0;
    if (!cfg_buf_append_line(out, (int)sizeof(out), &o, "ntp.last_time=")) return 0;
    if (!cfg_buf_append(out, (int)sizeof(out), &o, g_ntp_last_time)) return 0;
    if (!cfg_buf_append_line(out, (int)sizeof(out), &o, "")) return 0;

    if (!cfg_write_all(out, o)) return 0;

    g_raw_len = o;
    if (g_raw_len > (int)sizeof(g_raw)) g_raw_len = (int)sizeof(g_raw);
    for (int k = 0; k < g_raw_len; k++) g_raw[k] = out[k];

    g_boot_gui = gui ? 1 : 0;
    g_timezone = tz;
    g_lang = (lang >= 0 && lang < LANG_COUNT) ? lang : LANG_EN;
    g_theme = (theme == SYSTEM_THEME_LIGHT_GREEN)
                  ? SYSTEM_THEME_LIGHT_GREEN : SYSTEM_THEME_DARK_ORANGE;
    g_anim = anim ? 1 : 0;
    cfg_copy_str(g_wallpaper, wallpaper ? wallpaper : "", CFG_PATH_MAX);
    cfg_copy_str(g_avatar, avatar ? avatar : "", CFG_PATH_MAX);
    return 1;
}

void system_cfg_init(void) {
    if (g_loaded) return;

    /* etc 目录可能还不存在（首次格式化后的第一次启动）。
     * mkdir 对已存在目录会返回失败，这里不需要区分。 */
    (void)slyzfs_mkdir("etc");

    char buf[CFG_MAX_BYTES];
    int n = cfg_read_all(buf, (int)sizeof(buf));

    if (n < 0) {
        g_raw_len = 0;
        /* 首次启动：优先使用 GUI 安装向导写入的 SLYSET02 参数，
         * 其次兼容旧安装器在 BOOT_MODE_LBA 留下的 "SLYBMODE" 标记，
         * 都没有（开发者直接写镜像）时保持 TTY 默认。 */
        int def_gui = 0;
        int def_tz = 8;
        int def_lang = 1;

        struct InstallMarker im;
        if (install_marker_setup_present(&im)) {
            def_gui = im.boot_mode ? 1 : 0;
            def_tz = im.timezone;
            def_lang = im.lang ? 1 : 0;
        } else {
            def_gui = cfg_bootmode_flag_gui();
        }

        g_boot_gui = def_gui;
        g_timezone = def_tz;
        g_lang = def_lang;
        cfg_copy_str(g_wallpaper, CFG_DEFAULT_WALLPAPER, CFG_PATH_MAX);
        cfg_copy_str(g_avatar, CFG_DEFAULT_AVATAR, CFG_PATH_MAX);
        if (!cfg_save_state(def_gui, def_tz, def_lang, SYSTEM_THEME_DARK_ORANGE, 0,
                            CFG_DEFAULT_WALLPAPER, CFG_DEFAULT_AVATAR)) {
            /* 文件系统不可写（未挂载/只读）时保持 TTY 默认模式 */
            g_boot_gui = 0;
            g_timezone = 8;
            g_lang = 1;
            g_theme = SYSTEM_THEME_DARK_ORANGE;
        } else {
            g_cfg_ready = 1;
        }
        g_loaded = 1;
        return;
    }

    g_raw_len = n;
    if (g_raw_len > (int)sizeof(g_raw)) g_raw_len = (int)sizeof(g_raw);
    for (int i = 0; i < g_raw_len; i++) g_raw[i] = buf[i];

    cfg_parse(buf, n);
    g_cfg_ready = 1;

    /* 安装后的首次启动：完整系统安装器会整盘复制镜像，目标盘可能
     * 已经自带 etc\system.cfg。只要 SLYSET02 标记还在，就用安装向导
     * 的选择覆盖启动模式/时区/语言，避免被镜像里的旧配置顶掉。
     * 标记随后由 install_apply_first_boot() 清除。 */
    struct InstallMarker im;
    if (install_marker_setup_present(&im)) {
        int gui = im.boot_mode ? 1 : 0;
        int tz = im.timezone;
        int lang = im.lang ? 1 : 0;
        if (!cfg_save_state(gui, tz, lang, g_theme, g_anim,
                            g_wallpaper, g_avatar)) {
            /* 落盘失败：保留标记，下次启动还能重试。 */
            g_cfg_ready = 0;
        }
    }

    g_loaded = 1;
    return;
}

int system_cfg_boot_gui(void) {
    return g_boot_gui;
}

int system_cfg_set_boot_gui(int gui) {
    return cfg_save_state(gui ? 1 : 0, g_timezone, g_lang, g_theme, g_anim,
                          g_wallpaper, g_avatar);
}

int system_cfg_timezone(void) {
    return g_timezone;
}

int system_cfg_set_timezone(int hours) {
    if (hours < CFG_TZ_MIN) hours = CFG_TZ_MIN;
    if (hours > CFG_TZ_MAX) hours = CFG_TZ_MAX;
    return cfg_save_state(g_boot_gui, hours, g_lang, g_theme, g_anim,
                          g_wallpaper, g_avatar);
}

int system_cfg_lang(void) {
    return g_lang;
}

int system_cfg_set_lang(int id) {
    if (id < 0 || id >= LANG_COUNT) id = LANG_EN;
    return cfg_save_state(g_boot_gui, g_timezone, id, g_theme, g_anim,
                          g_wallpaper, g_avatar);
}

const char *system_cfg_wallpaper(void) {
    return g_wallpaper;
}

int system_cfg_set_wallpaper(const char *path) {
    char value[CFG_PATH_MAX];
    /* 空路径 = 还原默认壁纸（立即生效，不必等下次启动重新解析配置）。 */
    cfg_copy_str(value, (path && path[0]) ? path : CFG_DEFAULT_WALLPAPER,
                 (int)sizeof(value));
    return cfg_save_state(g_boot_gui, g_timezone, g_lang, g_theme, g_anim,
                          value, g_avatar);
}

const char *system_cfg_avatar(void) {
    return g_avatar;
}

int system_cfg_set_avatar(const char *path) {
    char value[CFG_PATH_MAX];
    cfg_copy_str(value, (path && path[0]) ? path : CFG_DEFAULT_AVATAR,
                 (int)sizeof(value));
    return cfg_save_state(g_boot_gui, g_timezone, g_lang, g_theme, g_anim,
                          g_wallpaper, value);
}

int system_cfg_theme(void) {
    return g_theme;
}

int system_cfg_set_theme(int id) {
    int theme = (id == SYSTEM_THEME_LIGHT_GREEN)
                    ? SYSTEM_THEME_LIGHT_GREEN : SYSTEM_THEME_DARK_ORANGE;
    return cfg_save_state(g_boot_gui, g_timezone, g_lang, theme, g_anim,
                          g_wallpaper, g_avatar);
}

int system_cfg_anim(void) {
    return g_anim;
}

int system_cfg_set_anim(int on) {
    return cfg_save_state(g_boot_gui, g_timezone, g_lang, g_theme,
                          on ? 1 : 0, g_wallpaper, g_avatar);
}

/* 材质特效开关。与 ntp.* 同样的"落盘成功才算生效"语义：
 * 先改内存再保存，失败则回滚，避免设置页显示已开启而配置文件
 * 里还是旧值。 */
int system_cfg_mica(void) {
    return g_mica;
}

int system_cfg_set_mica(int on) {
    int old = g_mica;
    g_mica = on ? 1 : 0;
    if (!cfg_save_state(g_boot_gui, g_timezone, g_lang, g_theme, g_anim,
                        g_wallpaper, g_avatar)) {
        g_mica = old;
        return 0;
    }
    return 1;
}

/* ============================================================
 * 网络授时配置
 * ------------------------------------------------------------
 * ntp.* 四个键不是 cfg_save_state 的参数（那会让函数签名无限膨胀），
 * 而是直接读写本文件的静态状态。为了保持"落盘成功才算生效"的语义，
 * 写失败时把旧值恢复回去，避免内存与磁盘不一致。
 * ============================================================ */

int system_cfg_ntp_auto(void) {
    return g_ntp_auto;
}

int system_cfg_set_ntp_auto(int on) {
    int old = g_ntp_auto;
    g_ntp_auto = on ? 1 : 0;
    if (!cfg_save_state(g_boot_gui, g_timezone, g_lang, g_theme, g_anim,
                        g_wallpaper, g_avatar)) {
        g_ntp_auto = old;
        return 0;
    }
    return 1;
}

const char *system_cfg_ntp_server(void) {
    return g_ntp_server;
}

int system_cfg_set_ntp_server(const char *host) {
    if (!host || !host[0]) return 0;
    if (cfg_strlen(host) >= (int)sizeof(g_ntp_server) - 1) return 0;

    char old[sizeof(g_ntp_server)];
    cfg_copy_str(old, g_ntp_server, (int)sizeof(old));
    cfg_copy_str(g_ntp_server, host, (int)sizeof(g_ntp_server));

    if (!cfg_save_state(g_boot_gui, g_timezone, g_lang, g_theme, g_anim,
                        g_wallpaper, g_avatar)) {
        cfg_copy_str(g_ntp_server, old, (int)sizeof(g_ntp_server));
        return 0;
    }
    return 1;
}

const char *system_cfg_ntp_last_status(void) {
    return g_ntp_last_status;
}

const char *system_cfg_ntp_last_time(void) {
    return g_ntp_last_time;
}

int system_cfg_set_ntp_last(const char *status, const char *time_text) {
    char old_status[sizeof(g_ntp_last_status)];
    char old_time[sizeof(g_ntp_last_time)];

    cfg_copy_str(old_status, g_ntp_last_status, (int)sizeof(old_status));
    cfg_copy_str(old_time, g_ntp_last_time, (int)sizeof(old_time));
    cfg_copy_str(g_ntp_last_status, status ? status : "none",
                 (int)sizeof(g_ntp_last_status));
    cfg_copy_str(g_ntp_last_time, time_text ? time_text : "",
                 (int)sizeof(g_ntp_last_time));

    if (!cfg_save_state(g_boot_gui, g_timezone, g_lang, g_theme, g_anim,
                        g_wallpaper, g_avatar)) {
        cfg_copy_str(g_ntp_last_status, old_status, (int)sizeof(g_ntp_last_status));
        cfg_copy_str(g_ntp_last_time, old_time, (int)sizeof(g_ntp_last_time));
        return 0;
    }
    return 1;
}
