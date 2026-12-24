/* ============================================================
 * gui_slyz.c - SLYZ 桌面应用宿主（对外门面）
 * ------------------------------------------------------------
 * 这里只剩两件事：
 *
 *   1. 把桌面（gui.c / gui_dwm.c）的"按窗口号"调用转发给
 *      ring3 宿主（slyz_ring3.c）。桌面不知道应用跑在哪个特权级，
 *      也不需要知道 —— 接口与旧的内核态宿主完全一致。
 *   2. 维护 cfg.* 的键值表。这是脚本可见的配置白名单，
 *      必须只有一份实现，否则 GUI 与 TTY 两个宿主会各写一套
 *      键名匹配，迟早出现"设置页能改、脚本读不到"的分裂。
 *
 * 旧实现（VM 实例、每帧 6000 步、gfx 指令流、内核态事件队列）已经
 * 整体搬到 ring3：解释器在 slyzrun 进程里跑，宿主能力经
 * SYS_SLYZ_* 进内核（slyz_ring3.c）。这里不再保留任何 VM 代码，
 * 避免"两条路径各修一半"的历史包袱。
 * ============================================================ */

#include <stdint.h>

#include "gui_slyz.h"
#include "slyz_ring3.h"
#include "system_cfg.h"
#include "ui.h"

/* gui_core.c / gui_taskbar.c 的入口（gui_internal.h 是内核私有头，
 * 门面层只声明自己用到的几个）。 */
extern void gui_theme_apply(int id);
extern void gui_request_redraw_all(void);
extern int  gui_tb_pos(void);
extern void gui_taskbar_set_pos(int pos);

/* ============================================================
 * cfg.* 键集合
 * ------------------------------------------------------------
 * 键名与 system.cfg 一一对应，值是文本。未知键一律返回失败：
 * 静默返回空串会让脚本以为"配置项存在但为空"，比报错更难查。
 * ============================================================ */

static int slz_strlen(const char *s) {
    int n = 0;
    while (s && s[n]) n++;
    return n;
}

static void slz_copy(char *dst, const char *src, int cap) {
    int i = 0;
    if (cap <= 0) return;
    while (src && src[i] && i < cap - 1) {
        dst[i] = src[i];
        i++;
    }
    dst[i] = '\0';
}

int gui_slyz_cfg_get(const char *key, char *out, int cap) {
    if (!key || !out || cap <= 0) return -1;
    out[0] = '\0';

    int n = slz_strlen(key);

    if (n == 9 && key[0] == 'b' && key[1] == 'o') {          /* boot.mode */
        slz_copy(out, system_cfg_boot_gui() ? "gui" : "tty", cap);
        return slz_strlen(out);
    }
    if (n == 4 && key[0] == 'l') {                            /* lang */
        slz_copy(out, system_cfg_lang() ? "zh" : "en", cap);
        return slz_strlen(out);
    }
    if (n == 8 && key[0] == 't') {                            /* timezone */
        int tz = system_cfg_timezone();
        int neg = 0;
        char tmp[8];
        int tn = 0;
        if (tz < 0) { neg = 1; tz = -tz; }
        if (tz == 0) tmp[tn++] = '0';
        while (tz > 0) {
            tmp[tn++] = (char)('0' + tz % 10);
            tz /= 10;
        }
        int o = 0;
        if (neg && o < cap - 1) out[o++] = '-';
        while (tn > 0 && o < cap - 1) out[o++] = tmp[--tn];
        out[o] = '\0';
        return o;
    }
    if (n == 9 && key[0] == 'w') {                            /* wallpaper */
        slz_copy(out, system_cfg_wallpaper(), cap);
        return slz_strlen(out);
    }
    if (n == 6 && key[0] == 'a') {                            /* avatar */
        slz_copy(out, system_cfg_avatar(), cap);
        return slz_strlen(out);
    }
    if (n == 5 && key[0] == 't') {                            /* theme */
        slz_copy(out, system_cfg_theme() == SYSTEM_THEME_LIGHT_GREEN
                          ? "light" : "dark", cap);
        return slz_strlen(out);
    }
    if (n == 4 && key[0] == 'a') {                            /* anim */
        slz_copy(out, system_cfg_anim() ? "on" : "off", cap);
        return slz_strlen(out);
    }
    if (n == 4 && key[0] == 'm') {                            /* mica */
        slz_copy(out, system_cfg_mica() ? "on" : "off", cap);
        return slz_strlen(out);
    }
    if (n == 7 && key[0] == 't' && key[1] == 'a') {           /* taskbar */
        int pos = gui_tb_pos();
        slz_copy(out, pos == 1 ? "top" : (pos == 2 ? "left"
                                     : (pos == 3 ? "right" : "bottom")), cap);
        return slz_strlen(out);
    }
    if (n == 8 && key[0] == 'n' && key[4] == 'a') {           /* ntp.auto */
        slz_copy(out, system_cfg_ntp_auto() ? "1" : "0", cap);
        return slz_strlen(out);
    }
    if (n == 10 && key[0] == 'n' && key[4] == 's') {          /* ntp.server */
        slz_copy(out, system_cfg_ntp_server(), cap);
        return slz_strlen(out);
    }
    if (n == 15 && key[0] == 'n') {                          /* ntp.last_status */
        slz_copy(out, system_cfg_ntp_last_status(), cap);
        return slz_strlen(out);
    }
    if (n == 13 && key[0] == 'n') {                          /* ntp.last_time */
        slz_copy(out, system_cfg_ntp_last_time(), cap);
        return slz_strlen(out);
    }
    return -1;
}

int gui_slyz_cfg_set(const char *key, const char *value) {
    if (!key || !value) return -1;

    int n = slz_strlen(key);

    if (n == 9 && key[0] == 'b' && key[1] == 'o') {
        int gui = (value[0] == 'g') ? 1 : 0;
        return system_cfg_set_boot_gui(gui) ? 0 : -1;
    }
    if (n == 4 && key[0] == 'l') {
        int id = (value[0] == 'z') ? 1 : 0;
        return system_cfg_set_lang(id) ? 0 : -1;
    }
    if (n == 8 && key[0] == 't') {
        int v = 0;
        int neg = 0;
        int i = 0;
        if (value[0] == '-') { neg = 1; i = 1; }
        while (value[i] >= '0' && value[i] <= '9') {
            v = v * 10 + (value[i] - '0');
            i++;
        }
        return system_cfg_set_timezone(neg ? -v : v) ? 0 : -1;
    }
    if (n == 9 && key[0] == 'w') {
        if (!system_cfg_set_wallpaper(value)) return -1;
        /* 壁纸影响整个桌面，不能只重绘设置窗口 */
        gui_request_redraw_all();
        return 0;
    }
    if (n == 6 && key[0] == 'a') {
        if (!system_cfg_set_avatar(value)) return -1;
        gui_request_redraw_all();
        return 0;
    }
    if (n == 5 && key[0] == 't') {
        int id = (value[0] == 'l') ? SYSTEM_THEME_LIGHT_GREEN
                                   : SYSTEM_THEME_DARK_ORANGE;
        if (!system_cfg_set_theme(id)) return -1;
        gui_theme_apply(id);
        gui_request_redraw_all();
        return 0;
    }
    if (n == 4 && key[0] == 'a') {
        if (!system_cfg_set_anim(value[0] == 'o' && value[1] == 'n')) return -1;
        gui_request_redraw_all();
        return 0;
    }
    if (n == 4 && key[0] == 'm') {
        if (!system_cfg_set_mica(value[0] == 'o' && value[1] == 'n')) return -1;
        gui_request_redraw_all();
        return 0;
    }
    if (n == 7 && key[0] == 't' && key[1] == 'a') {
        int pos = 0;                    /* bottom */
        if (value[0] == 't') pos = 1;
        else if (value[0] == 'l') pos = 2;
        else if (value[0] == 'r') pos = 3;
        gui_taskbar_set_pos(pos);
        return 0;
    }
    if (n == 8 && key[0] == 'n' && key[4] == 'a') {          /* ntp.auto */
        return system_cfg_set_ntp_auto(value[0] == '1' ||
                                       (value[0] == 'o' && value[1] == 'n'))
               ? 0 : -1;
    }
    if (n == 10 && key[0] == 'n' && key[4] == 's') {         /* ntp.server */
        return system_cfg_set_ntp_server(value) ? 0 : -1;
    }
    return -1;
}

/* 键名列表：'\n' 分隔，返回写入字节数（不含结尾 NUL）。
 * 脚本用 split(text, "\n") 就能拿到数组。 */
int gui_slyz_cfg_keys(char *out, int cap) {
    static const char *const keys[] = {
        "boot.mode", "lang", "timezone", "wallpaper", "avatar",
        "theme", "anim", "mica", "taskbar",
        "ntp.auto", "ntp.server", "ntp.last_status", "ntp.last_time",
        0
    };
    if (!out || cap <= 0) return -1;

    int o = 0;
    for (int i = 0; keys[i]; i++) {
        int len = slz_strlen(keys[i]);
        int need = len + (i ? 1 : 0);
        if (o + need >= cap) break;
        if (i) out[o++] = '\n';
        slz_copy(out + o, keys[i], cap - o);
        o += len;
    }
    out[o] = '\0';
    return o;
}

/* ============================================================
 * 对外门面：全部转发给 ring3 宿主
 * ============================================================ */

void gui_app_init(void) {
    slyz_r3_init();
}

void gui_app_begin_frame(void) {
    /* ring3 宿主不需要"每帧去重纪元"：应用自己持有表面，
     * 桌面只在 commit/flush 之后标脏。保留空实现是为了不动
     * gui.c 的调用点（它属于桌面渲染节奏，不属于应用宿主）。 */
}

int gui_app_start(int win, const char *path) {
    return slyz_r3_start(win, path);
}

/* 带启动参数的启动：通知的 launch 档用它把 "notify:<id>:<button>"
 * 一并交给应用。参数原样进 SaylterSlyzRunArgs，解释器用
 * notify.launch() 取，不需要额外的进程间握手。 */
int gui_app_start_arg(int win, const char *path, const char *arg) {
    return slyz_r3_start_arg(win, path, arg);
}

void gui_app_stop(int win) {
    slyz_r3_stop(win);
}

int gui_app_active(int win) {
    return slyz_r3_active(win);
}

int gui_app_render(int win, ui_rect content) {
    return slyz_r3_render(win, content);
}

void gui_app_click(int win, int x, int y, int button) {
    slyz_r3_click(win, x, y, button);
}

void gui_app_mouse(int win, int x, int y, int down) {
    slyz_r3_mouse(win, x, y, down);
}

void gui_app_key(int win, int ch) {
    slyz_r3_key(win, ch);
}

void gui_app_wheel(int win, int delta) {
    slyz_r3_wheel(win, delta);
}

int gui_app_should_close(int win) {
    return slyz_r3_should_close(win);
}

const char *gui_app_status(int win) {
    return slyz_r3_status(win);
}

const char *gui_app_title(int win) {
    return slyz_r3_title(win);
}

/* 应用镜像路径：图标查找需要"同名文件"，gui_icon.c 从这里取。 */
const char *gui_app_path(int win) {
    return slyz_r3_path(win);
}
