/* ============================================================
 * gui.c - SaylterOS 图形会话
 * ------------------------------------------------------------
 * 启动模式由 etc\system.cfg 的 boot.mode 决定：
 *   tty -> 原来的文本 shell（本文件完全不参与）
 *   gui -> 本文件接管：启动画面 -> 图形登录 -> 桌面
 *
 * 桌面布局刻意不用"顶部栏 + 底部 Dock"：
 *   左侧是一条竖向任务栏，头像、搜索、应用启动器、已打开窗口、
 *   电源菜单全部收纳在同一个容器里，窗口工作区从任务栏右侧开始。
 *   这样窗口标题栏本身就是唯一的"程序框"，不会再出现上下两条栏。
 *
 * 绘制约束与 ui.c 一致：只用整数运算，全部写 backbuffer，
 * ui_swap() 一次性上屏；鼠标移动只交换两个 16x24 小矩形。
 * ============================================================ */

#include <stdint.h>

#include "vbe.h"
#include "ui.h"
#include "mica.h"
#include "tty.h"
#include "io.h"
#include "keyboard.h"
#include "mouse.h"
#include "auth.h"
#include "system_cfg.h"
#include "acpi.h"
#include "acpica_glue.h"
#include "reboot.h"
#include "net.h"
#include "gui.h"
#include "slyz_ring3.h"
#include "notification.h"
#include "applist.h"
#include "sns_client.h"
#include "debug.h"
#include "shell.h"
#include "html.h"
#include "html_layout.h"
#include "mem.h"
#include "task.h"
#include "sched.h"
#include "smp.h"
#include "vm.h"
#include "process.h"
#include "ata.h"
#include "ime.h"
#include "unicode.h"
#include "slyertype.h"
#include "font_cjk.h"
#include "lang.h"
#include "gui_slyz.h"
#include "image.h"
#include "audio.h"
#include "blk.h"
#include "install_core.h"
#include "tls.h"
#include "js.h"
#include "js_internal.h"
#include "gui_internal.h"
#include "gui_pe.h"
#include "shortcut.h"
#include "saylter_version.h"
#include "a11y.h"
#include "fwcfg.h"
#include "boot_state.h"

/* 界面文案统一走语言包：LTR("Files") 在当前语言为中文时返回"文件"，
 * 未收录的条目自动回退英文，新增语言不需要改任何调用点。 */
#define LTR(s) lang_tr(s)

/* 串口实时诊断：桌面主循环与启动阶段把耗时写到 serial，
 * 方便在 QEMU 侧定位是绘制、上屏还是某个初始化步骤拖慢。 */
extern void kserial_puts(const char *s);
extern void kserial_dec32(uint32_t v);

static uint32_t g_perf_stage_us;

/* 图形会话是否已经跑起来。shell 的 runexe 用它判断带 USER32 导入的
 * 程序该交给窗口宿主，还是明确拒绝（TTY 会话里没有窗口系统）。 */
static int g_gui_live = 0;

int gui_session_active(void) {
    return g_gui_live;
}

/* 1 = 由 boot.mode=gui 直接启动，使用 Windows 风格开机画面 */
static int g_boot_start = 0;
static int g_boot_frame = 0;
static void gui_boot_stage(int frames);

/* 打一个启动阶段点：输出距上一点的耗时与启动后的绝对毫秒数。 */
static void perf_boot_stage(const char *name) {
    uint32_t now = net_now_us();
    kserial_puts("[PERF] boot ");
    kserial_puts(name);
    kserial_puts(" +");
    kserial_dec32((now - g_perf_stage_us) / 1000u);
    kserial_puts("ms t=");
    kserial_dec32(now / 1000u);
    kserial_puts("ms\r\n");
    g_perf_stage_us = now;
}

/* 磁盘统计由 blk.c 提供（USB 或 ATA） */

/* ============================================================
 * SlyzFS 接口与目录项镜像
 * ------------------------------------------------------------
 * 结构必须与 src/include/slysfs.h 的 struct SlysDirEntry 逐字节一致
 * （280 字节，SlyzFS v2 模块 ABI），否则按数组下标访问会整体错位。
 * shell.c 里有一份同样的定义。
 * ============================================================ */

#pragma pack(push, 1)
struct GuiDirEntry {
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

#define GUI_DIR_FILE 0x01
#define GUI_DIR_DIR  0x02

extern int   slyzfs_mkdir(const char *path);
extern int   slyzfs_rmdir(const char *path);
extern int   slyzfs_remove(const char *path);
extern int   slyzfs_create(const char *path);
extern int   slyzfs_list_dir(const char *path, struct GuiDirEntry *out, int out_max);
extern int   slyzfs_stat(const char *path, struct GuiDirEntry *out);
extern void *slyzfs_open(const char *path, const char *mode);
extern int   slyzfs_read(void *fh, uint8_t *buf, int n);
extern int   slyzfs_write(void *fh, const uint8_t *buf, int n);
extern void  slyzfs_close(void *fh);
extern void  slyzfs_set_quiet(int quiet);

/* ============================================================
 * 账户视图与登录页
 * ============================================================ */

struct GuiUserView {
    char    name[AUTH_NAME_MAX];
    uint8_t uid;
    char    home[40];
    int     has_password;
};

static struct GuiUserView g_users[AUTH_MAX_USERS];
static int g_user_count = 0;

static void gui_load_users(void) {
    auth_reload();

    int total = auth_user_count();
    int has_non_root = 0;

    for (int i = 0; i < total; i++) {
        const struct AuthUser *u = auth_user_at(i);
        if (u && u->uid != 0) {
            has_non_root = 1;
            break;
        }
    }

    g_user_count = 0;
    for (int i = 0; i < total && g_user_count < AUTH_MAX_USERS; i++) {
        const struct AuthUser *u = auth_user_at(i);
        if (!u) continue;

        /* 需求：系统中存在普通用户时隐藏 root，避免把管理员账号
         * 暴露在登录界面的用户列表里；只有 root 时才显示 root。 */
        if (has_non_root && u->uid == 0) continue;

        g_users[g_user_count].uid = u->uid;
        g_copy(g_users[g_user_count].name, u->name, AUTH_NAME_MAX);
        g_copy(g_users[g_user_count].home, u->home, (int)sizeof(g_users[0].home));
        g_users[g_user_count].has_password = (u->hash[0] != '\0');
        g_user_count++;
    }

    /* 账户库异常时至少给出一个可登录的 root，避免界面空白 */
    if (g_user_count == 0) {
        g_users[0].uid = 0;
        g_copy(g_users[0].name, "root", AUTH_NAME_MAX);
        g_copy(g_users[0].home, "home\\root", (int)sizeof(g_users[0].home));
        g_users[0].has_password = 0;
        g_user_count = 1;
    }
}

struct GuiLoginState {
    int  sel;
    char password[64];
    int  pw_len;
    char error[64];
    uint32_t error_until;
    int  blink;
};

/* 文件管理器/桌面在定义之前就会用到的打开入口 */
static int  gui_slyz_is_program(const char *path);
static int  gui_app_open_path(const char *path);
static int  gui_ext_is(const char *path, const char *ext);
static int  gui_open_media(const char *path);

/* 动态脏矩形由 gui_dwm.c 提供，登录页也要局部重绘。 */

static ui_rect login_card_rect(void) {
    ui_rect r;
    r.w = 620;
    r.h = 560;
    r.x = (gW - r.w) / 2;
    r.y = (gH - r.h) / 2;
    return r;
}

static ui_rect login_pw_rect(const ui_rect *card) {
    ui_rect r;
    r.w = 400;
    r.h = 60;
    r.x = card->x + (card->w - r.w) / 2;
    r.y = card->y + 300;
    return r;
}

static ui_rect login_btn_rect(const ui_rect *card) {
    ui_rect r = login_pw_rect(card);
    r.y = card->y + 416;
    return r;
}

static ui_rect login_switch_rect(const ui_rect *card) {
    ui_rect r;
    r.w = 220;
    r.h = 46;
    r.x = card->x + (card->w - r.w) / 2;
    r.y = card->y + 496;
    return r;
}

static void gui_login_render(const struct GuiLoginState *st) {
    gui_background();

    ui_rect card = login_card_rect();
    ui_shadow(card, 22, 12);
    ui_round_gradient(card, 22, C_PANEL2, C_PANEL);
    ui_round_panel(card, 22, C_BORDER, C_WIN_BG);

    ui_rect accent_line = { card.x + 180, card.y - 2, 260, 4 };
    ui_round_fill(accent_line, 2, C_ACCENT);

    gui_text_center("SAYLTER OS", card.x + card.w / 2, card.y + 34, C_TEXT);
    gui_text_center("graphical session", card.x + card.w / 2, card.y + 72, C_DIM);

    const struct GuiUserView *u = &g_users[st->sel];
    gui_avatar(card.x + card.w / 2, card.y + 178, 52, u->name,
               C_AVATAR_A, C_AVATAR_B);

    /* 用户名 */
    int name_w = g_strlen(u->name) * 16;
    ui_text_transparent(card.x + (card.w - name_w) / 2, card.y + 244,
                        u->name, C_TEXT);

    /* 密码框 */
    ui_rect pw = login_pw_rect(&card);
    ui_round_panel(pw, 12, C_ACCENT, C_PANEL);

    char stars[65];
    for (int i = 0; i < st->pw_len; i++) stars[i] = '*';
    stars[st->pw_len] = '\0';
    ui_text_transparent(pw.x + 18, pw.y + (pw.h - 32) / 2, stars, C_TEXT);

    if (st->blink) {
        vbe_fill_rect((uint16_t)(pw.x + 18 + st->pw_len * 16),
                      (uint16_t)(pw.y + 16), 2, (uint16_t)(pw.h - 32), C_ACCENT);
    }

    /* 提示与错误共用密码框和登录按钮之间的位置：提示只在无密码
     * 账户且没有错误时出现，避免两行文字压在一起。 */
    if (st->error[0]) {
        gui_text_center(st->error, card.x + card.w / 2, card.y + 370, C_ERR);
    } else if (!u->has_password) {
        /* 卡片宽 620px；这行必须控制在 38 个字符以内 */
        gui_text_center("No password set - press Enter",
                        card.x + card.w / 2, card.y + 370, C_DIM);
    }

    ui_rect btn = login_btn_rect(&card);
    int btn_hover = g_point_in(&btn, g_mx, g_my);
    gui_button(btn, "SIGN IN", btn_hover, 1);

    if (g_user_count > 1) {
        ui_rect sw = login_switch_rect(&card);
        int sw_hover = g_point_in(&sw, g_mx, g_my);
        gui_button(sw, "SWITCH USER", sw_hover, 0);
    }

    gui_text_center("SaylterOS v" SAYLTER_VERSION, gW / 2, gH - 44, C_DIM);
}

static void login_try(struct GuiLoginState *st, int *logged_in) {
    const struct GuiUserView *u = &g_users[st->sel];
    int uid = auth_login_as(u->name, st->password);
    if (uid >= 0) {
        /* 输入法词频按用户隔离：登录成功后再加载，避免沿用上一个用户。 */
        ime_reload_user();
        *logged_in = 1;
        return;
    }

    g_copy(st->error, "Incorrect password. Try again.", (int)sizeof(st->error));
    st->error_until = net_now_ms() + 2600;
    st->pw_len = 0;
    st->password[0] = '\0';
}

static int gui_login_screen(void) {
    struct GuiLoginState st;
    int logged_in = 0;
    int last_hover = -1;

    g_perf_stage_us = net_now_us();
    kserial_puts("[PERF] login enter\r\n");

    gui_load_users();
    perf_boot_stage("users");

    /* 开机画面一直转圈到登录页真正绘制出来。 */
    gui_boot_stage(3);

    st.sel = 0;
    st.pw_len = 0;
    st.password[0] = '\0';
    st.error[0] = '\0';
    st.error_until = 0;
    st.blink = 1;

    gui_mouse_update();
    gui_cursor_erase();
    gui_login_render(&st);
    perf_boot_stage("login_render");
    gui_cursor_draw(g_mx, g_my);
    ui_swap();
    perf_boot_stage("login_swap");

    /* 登录页已经上屏，之后的登录/注销不再显示开机画面。 */
    g_boot_start = 0;

    /* 自动化：宿主通过 fw_cfg 传入
     *   -fw_cfg name=opt/saylter/autologin,string=root
     * 登录页渲染完成后立即以该账户登录（要求该账户无密码）。
     * 参数缺失或账户需要密码时保持正常登录界面，不影响手动使用。 */
    {
        char who[64];
        int cfg = fwcfg_get_string("opt/saylter/autologin", who,
                                   (int)sizeof(who));
        if (cfg <= 0) {
            kserial_puts("[GUI] autologin cfg none\r\n");
        }
        if (cfg > 0) {
            int idx = -1;
            if (who[0] == '1' && who[1] == '\0') {
                idx = 0;
            } else {
                for (int i = 0; i < g_user_count; i++) {
                    if (g_strcasecmp(g_users[i].name, who) == 0) {
                        idx = i;
                        break;
                    }
                }
            }
            if (idx >= 0 && idx < g_user_count) {
                st.sel = idx;
                st.pw_len = 0;
                st.password[0] = '\0';
                kserial_puts("[GUI] autologin ");
                kserial_puts(g_users[idx].name);
                kserial_puts("\r\n");
                login_try(&st, &logged_in);
            } else {
                kserial_puts("[GUI] autologin user not found\r\n");
            }
        }
    }

    while (!logged_in) {
        int need_full = 0;

        gui_mouse_update();

        /* 悬停变化需要重绘按钮高亮 */
        ui_rect card = login_card_rect();
        ui_rect btn = login_btn_rect(&card);
        ui_rect sw = login_switch_rect(&card);
        ui_rect pw = login_pw_rect(&card);
        ui_rect av = { card.x + card.w / 2 - 52, card.y + 126, 104, 104 };
        int hover = g_point_in(&btn, g_mx, g_my) ? 1 :
                    (g_user_count > 1 && g_point_in(&sw, g_mx, g_my)) ? 2 :
                    g_point_in(&pw, g_mx, g_my) ? 3 : 0;
        if (hover != last_hover) {
            last_hover = hover;
            need_full = 1;
        }

        if (g_mclicked) {
            if (g_point_in(&btn, g_mx, g_my)) {
                login_try(&st, &logged_in);
                need_full = 1;
            } else if (g_user_count > 1 &&
                       (g_point_in(&sw, g_mx, g_my) || g_point_in(&av, g_mx, g_my))) {
                st.sel = (st.sel + 1) % g_user_count;
                st.pw_len = 0;
                st.password[0] = '\0';
                st.error[0] = '\0';
                need_full = 1;
            } else if (g_point_in(&pw, g_mx, g_my)) {
                need_full = 1;
            }
        }

        for (int k = 0; k < 8; k++) {
            char c = gui_kb_read();
            if (c == 0) break;

            if (c == '\r' || c == '\n') {
                login_try(&st, &logged_in);
                need_full = 1;
            } else if (c == '\b' || c == 127) {
                if (st.pw_len > 0) {
                    st.pw_len--;
                    st.password[st.pw_len] = '\0';
                }
                need_full = 1;
            } else if (c == '\t') {
                if (g_user_count > 1) {
                    st.sel = (st.sel + 1) % g_user_count;
                    st.pw_len = 0;
                    st.password[0] = '\0';
                    st.error[0] = '\0';
                }
                need_full = 1;
            } else if ((unsigned char)c >= 32 && (unsigned char)c < 127) {
                if (st.pw_len < (int)sizeof(st.password) - 1) {
                    st.password[st.pw_len++] = c;
                    st.password[st.pw_len] = '\0';
                }
                need_full = 1;
            }
        }

        if (st.error[0] && net_now_ms() > st.error_until) {
            st.error[0] = '\0';
            need_full = 1;
        }

        int blink = (int)((net_now_ms() / 500u) & 1u);
        if (blink != st.blink) {
            st.blink = blink;
            need_full = 1;
        }

        if (logged_in) break;

        if (need_full) {
            /* 登录页的所有可见变化（头像、用户名、密码框、提示、按钮）
             * 都在卡片内，只重绘卡片区域，避免每敲一个键就整屏重绘
             * 加整屏 blit。卡片外的背景与版本号是静态的。 */
            ui_rect card_dirty = login_card_rect();
            int old_x = g_cursor_x;
            int old_y = g_cursor_y;

            dirty_reset();
            dirty_add_padded(&card_dirty, 26);

            gui_cursor_erase();

            int dcount = dirty_rect_count();
            for (int i = 0; i < dcount; i++) {
                ui_rect d;
                dirty_rect_get(i, &d);
                vbe_set_clip(d.x, d.y, d.w, d.h);
                gui_login_render(&st);
                vbe_clear_clip();
            }

            gui_cursor_draw(g_mx, g_my);
            dirty_swap_all(old_x, old_y);
        } else if (g_mmoved) {
            int old_x = g_cursor_x;
            int old_y = g_cursor_y;
            gui_cursor_erase();
            gui_cursor_draw(g_mx, g_my);
            if (old_x >= 0) {
                vbe_swap_rect((uint16_t)old_x, (uint16_t)old_y,
                              GUI_CURSOR_W, GUI_CURSOR_H);
            }
            vbe_swap_rect((uint16_t)g_mx, (uint16_t)g_my,
                          GUI_CURSOR_W, GUI_CURSOR_H);
        }

        for (volatile int spin = 0; spin < 12000; spin++) {
            __asm__ volatile ("nop");
        }
    }

    gui_cursor_erase();
    return (int)g_users[st.sel].uid;
}

/* ============================================================
 * 启动画面
 * ============================================================ */

static void gui_startup_stage(const char *text, int value) {
    gui_background();
    gui_cursor_erase();

    int cx = gW / 2;
    int cy = gH / 2;

    gui_text_center("SAYLTER OS", cx, cy - 150, C_TEXT);

    ui_rect line = { cx - 150, cy - 96, 300, 3 };
    ui_round_fill(line, 1, C_ACCENT);

    gui_text_center(text, cx, cy - 40, C_DIM);

    ui_rect bar;
    bar.x = cx - 260;
    bar.y = cy + 20;
    bar.w = 520;
    bar.h = 18;

    /* 轨道 + 渐变填充 + 右侧高光，不使用 ui_progress_draw：
     * 后者会在轨道右侧再打印一遍百分比，和下面的大号百分比重复。 */
    ui_round_fill(bar, 9, C_PANEL3);
    int fill_w = bar.w * value / 100;
    if (fill_w > 0) {
        ui_rect fill = { bar.x, bar.y, fill_w, bar.h };
        ui_round_fill(fill, 9, C_ACCENT2);
        if (fill_w > 8) {
            ui_round_fill((ui_rect){ bar.x + 3, bar.y + 3, fill_w - 6, bar.h / 2 }, 4,
                          C_ACCENT3);
        }
    }

    char pct[8];
    int n = g_utoa((uint32_t)value, pct);
    pct[n++] = '%';
    pct[n] = '\0';
    gui_text_center(pct, cx, cy + 62, C_TEXT);

    gui_text_center("graphical session", cx, gH - 56, C_DIM);
    ui_swap();
}

static void gui_startup_screen(void) {
    gui_startup_stage("Initializing display", 10);
    gui_delay_ms(180);
    gui_startup_stage("Loading accounts", 40);
    gui_delay_ms(180);
    gui_startup_stage("Preparing user session", 72);
    gui_delay_ms(180);
    gui_startup_stage("Starting desktop", 100);
    gui_delay_ms(260);
}

/* ============================================================
 * 开机启动画面（boot.mode=gui 专用）
 * ------------------------------------------------------------
 * 模仿 Windows 的开机体验：纯黑背景、居中的几何 Logo、
 * 下方一圈旋转的圆点。只有从 system.cfg / bootmode 进入 GUI
 * 时才使用；在 TTY 里输入 gui 仍走原来的进度条版本。
 * ============================================================ */



void gui_set_boot_start(int from_boot) {
    g_boot_start = from_boot ? 1 : 0;
    g_boot_frame = 0;
}

static int boot_isqrt(int v) {
    int r = 0;
    while ((r + 1) * (r + 1) <= v) r++;
    return r;
}

static void boot_fill_circle(int cx, int cy, int r, uint32_t color) {
    for (int dy = -r; dy <= r; dy++) {
        int half = boot_isqrt(r * r - dy * dy);
        if (half <= 0) continue;
        vbe_fill_rect((uint16_t)(cx - half), (uint16_t)(cy + dy),
                      (uint16_t)(half * 2), 1, color);
    }
}

static void boot_ring(int cx, int cy, int r, int thick, uint32_t color) {
    if (thick <= 0) return;
    int inner_r = r - thick;

    for (int dy = -r; dy <= r; dy++) {
        int outer = boot_isqrt(r * r - dy * dy);
        if (outer <= 0) continue;

        if (inner_r > 0 && dy > -inner_r && dy < inner_r) {
            int inner = boot_isqrt(inner_r * inner_r - dy * dy);
            if (outer - inner > 0) {
                vbe_fill_rect((uint16_t)(cx - outer), (uint16_t)(cy + dy),
                              (uint16_t)(outer - inner), 1, color);
                vbe_fill_rect((uint16_t)(cx + inner), (uint16_t)(cy + dy),
                              (uint16_t)(outer - inner), 1, color);
            }
        } else {
            vbe_fill_rect((uint16_t)(cx - outer), (uint16_t)(cy + dy),
                          (uint16_t)(outer * 2), 1, color);
        }
    }
}

static void boot_thick_line(int x0, int y0, int x1, int y1, uint32_t color) {
    for (int dx = -1; dx <= 1; dx++) {
        for (int dy = -1; dy <= 1; dy++) {
            ui_line(x0 + dx, y0 + dy, x1 + dx, y1 + dy, color);
        }
    }
}

/* 开机画面的真实 Logo 句柄。状态位保证只解码一次。
 * 解码在绘制第一帧之前完成：宁可多等一次 1536×1536 的 PNG 解码
 * （QEMU TCG 约 2 秒），也不要先闪几帧几何占位图。 */
static int g_boot_logo = IMAGE_NONE;
static int g_boot_logo_state = 0;

static void boot_logo_preload(void) {
    if (g_boot_logo_state) return;
    g_boot_logo_state = 1;
    g_boot_logo = image_load("system\\logo.png");
}

static void gui_boot_splash_draw(void) {
    vbe_fill_rect(0, 0, (uint16_t)gW, (uint16_t)gH, 0x000000);

    /* 第一帧：先让黑底上屏，再做 PNG 解码（TCG 下约 2 秒）。
     * 否则这两秒里屏幕会停在上一帧残留内容上。 */
    if (!g_boot_logo_state) {
        ui_swap();
    }

    boot_logo_preload();

    int cx = gW / 2;
    int cy = gH / 2 - 40;

    if (g_boot_logo != IMAGE_NONE) {
        /* 按 280×280 居中绘制，透明像素按 alpha 合成到黑底上 */
        int size = 280;
        image_draw_scaled(g_boot_logo, cx - size / 2, cy - size / 2, size, size);
    } else {
        /* 几何占位：外环 + 内环 + 菱形 + 中心点 */
        boot_ring(cx, cy, 76, 6, 0xEDF2F8);
        boot_ring(cx, cy, 58, 2, 0x5B6B80);

        boot_thick_line(cx, cy - 34, cx + 34, cy, C_ACCENT);
        boot_thick_line(cx + 34, cy, cx, cy + 34, C_ACCENT);
        boot_thick_line(cx, cy + 34, cx - 34, cy, C_ACCENT);
        boot_thick_line(cx - 34, cy, cx, cy - 34, C_ACCENT);
        boot_fill_circle(cx, cy, 8, C_ACCENT2);
    }

    /* Windows 风格转圈：8 个点，尾部渐隐 */
    static const int dx[8] = { 100, 71, 0, -71, -100, -71, 0, 71 };
    static const int dy[8] = { 0, 71, 100, 71, 0, -71, -100, -71 };

    int scx = cx;
    int scy = cy + 232;

    for (int i = 7; i >= 0; i--) {
        int phase = (g_boot_frame - i) & 7;
        if (phase < 0) phase += 8;
        int level = 245 - phase * 26;
        if (level < 40) level = 40;
        uint32_t color = ((uint32_t)level << 16) |
                         ((uint32_t)level << 8) | (uint32_t)level;
        int px = scx + dx[i] * 46 / 100;
        int py = scy + dy[i] * 46 / 100;
        boot_fill_circle(px, py, 5, color);
    }

    ui_swap();
}

static void gui_boot_stage(int frames) {
    if (!g_boot_start) return;
    if (frames <= 0) frames = 1;
    for (int i = 0; i < frames; i++) {
        gui_boot_splash_draw();
        g_boot_frame++;
        gui_delay_ms(70);
    }
}

/* ============================================================
 * 文件管理器
 * ------------------------------------------------------------
 * 只做"浏览 + 打开 + 新建 + 删除"四件事，但每个入口都完整：
 *   - 目录优先排序，双击进入/打开
 *   - 新建文件与新建目录使用窗口内模态输入框
 *   - 删除目录时用 rmdir（非空会失败并给出提示）
 *   - 打开文件前检查 64KB 上限，避免把编辑器缓冲撑爆
 * ============================================================ */

static char g_fm_path[256] = "";
static struct GuiDirEntry g_fm_entries[GUI_FM_MAX];
static int g_fm_count = 0;
static int g_fm_sel = 0;
static int g_fm_top = 0;
char g_fm_msg[96];
uint32_t g_fm_msg_until = 0;
int g_fm_modal = 0;          /* 1=new file, 2=new dir, 3=delete */
static char g_fm_input[64];
static int g_fm_input_len = 0;
static uint32_t g_fm_last_click_ms = 0;
static int g_fm_last_click_index = -1;

static void fm_set_msg(const char *text, uint32_t ms) {
    g_copy(g_fm_msg, text, (int)sizeof(g_fm_msg));
    g_fm_msg_until = net_now_ms() + ms;
}

static void fm_join(char *out, int cap, const char *base, const char *name) {
    int pos = 0;
    out[0] = '\0';
    if (base && base[0]) {
        while (base[pos] && pos < cap - 1) {
            out[pos] = base[pos];
            pos++;
        }
    }
    if (name && name[0]) {
        if (pos > 0 && pos < cap - 1) out[pos++] = '\\';
        for (int i = 0; name[i] && pos < cap - 1; i++) {
            out[pos++] = name[i];
        }
    }
    out[pos] = '\0';
}

static void fm_parent(char *out, int cap, const char *path) {
    int last = -1;
    int i = 0;
    while (path[i] && i < cap - 1) {
        out[i] = path[i];
        if (path[i] == '\\') last = i;
        i++;
    }
    out[i] = '\0';
    if (last >= 0) out[last] = '\0';
    else out[0] = '\0';
}

static int fm_is_dir(const struct GuiDirEntry *e) {
    return e->type == GUI_DIR_DIR;
}

static int fm_less(const struct GuiDirEntry *a, const struct GuiDirEntry *b) {
    int ad = fm_is_dir(a);
    int bd = fm_is_dir(b);
    if (ad != bd) return ad > bd;
    return g_strcasecmp((const char *)a->name, (const char *)b->name) < 0;
}

static void fm_sort(void) {
    for (int i = 1; i < g_fm_count; i++) {
        struct GuiDirEntry key = g_fm_entries[i];
        int j = i - 1;
        while (j >= 0 && fm_less(&key, &g_fm_entries[j])) {
            g_fm_entries[j + 1] = g_fm_entries[j];
            j--;
        }
        g_fm_entries[j + 1] = key;
    }
}

static int fm_open_path(const char *path) {
    struct GuiDirEntry tmp[GUI_FM_MAX];
    int n = slyzfs_list_dir(path ? path : "", tmp, GUI_FM_MAX);

    if (n < 0) {
        fm_set_msg("Cannot open this directory", 2600);
        return 0;
    }

    g_copy(g_fm_path, path ? path : "", (int)sizeof(g_fm_path));
    g_fm_count = n;
    for (int i = 0; i < n; i++) {
        g_fm_entries[i] = tmp[i];
    }
    fm_sort();
    g_fm_sel = 0;
    g_fm_top = 0;
    return 1;
}

static void fm_select_name(const char *name) {
    for (int i = 0; i < g_fm_count; i++) {
        if (g_strcmp((const char *)g_fm_entries[i].name, name) == 0) {
            g_fm_sel = i;
            break;
        }
    }
}

void gui_files_open(const char *path) {
    const struct AuthUser *u = auth_current();

    if (!path || !*path) {
        path = u ? u->home : "";
    }

    g_fm_msg[0] = '\0';
    g_fm_modal = 0;
    g_fm_last_click_index = -1;

    if (!fm_open_path(path)) {
        g_fm_count = 0;
        g_copy(g_fm_path, path, (int)sizeof(g_fm_path));
    }
}

static void fm_activate_selected(void) {
    if (g_fm_sel < 0 || g_fm_sel >= g_fm_count) return;

    struct GuiDirEntry *e = &g_fm_entries[g_fm_sel];
    char full[256];
    fm_join(full, (int)sizeof(full), g_fm_path, (const char *)e->name);

    if (fm_is_dir(e)) {
        if (!fm_open_path(full)) {
            /* 打不开时保持在原目录 */
        }
        return;
    }

    if (e->size > GUI_ED_MAX) {
        fm_set_msg("File is larger than the 64 KB editor buffer", 3200);
        return;
    }

    /* MP3 交给媒体播放器；播放器不在任务栏，只有双击文件才出现 */
    if (gui_ext_is(full, ".mp3")) {
        if (!gui_open_media(full)) {
            fm_set_msg("Cannot start the media player", 3000);
        }
        return;
    }

    /* .slyz 是独立应用，不是文本：启动它自己的窗口 */
    if (gui_slyz_is_program(full)) {
        int win = gui_app_open_path(full);
        if (win >= 0) {
            win_open(win);
            g_focus = win;
        } else {
            fm_set_msg("Cannot launch this SLYZ program", 3000);
        }
        return;
    }

    gui_editor_open(full);
    win_open(WIN_EDITOR);
    g_focus = WIN_EDITOR;
}

static void fm_do_modal(void) {
    char full[256];

    if (g_fm_modal == 1 || g_fm_modal == 2) {
        if (g_fm_input_len == 0) {
            g_fm_modal = 0;
            return;
        }
        fm_join(full, (int)sizeof(full), g_fm_path, g_fm_input);

        int ok = (g_fm_modal == 1) ? slyzfs_create(full) : slyzfs_mkdir(full);
        if (!ok) {
            fm_set_msg(g_fm_modal == 1 ? "Create file failed" : "Create directory failed", 3000);
        } else {
            fm_open_path(g_fm_path);
            fm_select_name(g_fm_input);
            fm_set_msg(g_fm_modal == 1 ? "File created" : "Directory created", 2200);
        }
        g_fm_modal = 0;
        return;
    }

    if (g_fm_modal == 3) {
        if (g_fm_sel < 0 || g_fm_sel >= g_fm_count) {
            g_fm_modal = 0;
            return;
        }

        struct GuiDirEntry *e = &g_fm_entries[g_fm_sel];
        fm_join(full, (int)sizeof(full), g_fm_path, (const char *)e->name);

        int ok = fm_is_dir(e) ? slyzfs_rmdir(full) : slyzfs_remove(full);
        if (!ok) {
            fm_set_msg(fm_is_dir(e) ? "Delete failed - directory may not be empty"
                                    : "Delete failed", 3200);
        } else {
            fm_open_path(g_fm_path);
            fm_set_msg("Deleted", 1800);
        }
        g_fm_modal = 0;
    }
}

static int gui_files_modal_active(void) {
    return g_fm_modal != 0;
}

static int fm_toolbar_h(void) {
    return 40;
}

static void fm_toolbar_rects(ui_rect c, ui_rect out[5]) {
    int x = c.x;
    int y = c.y;
    int h = fm_toolbar_h();

    /* 宽度按最长标签计算：8 字符 × 16px = 128px，再留左右边距。
     * 之前的 96/100/110 宽会让 "Refresh"、"New File" 的文字
     * 压到相邻按钮上。 */
    out[0] = (ui_rect){ x, y, 64, h };      x += 72;
    out[1] = (ui_rect){ x, y, 128, h };     x += 136;
    out[2] = (ui_rect){ x, y, 148, h };     x += 156;
    out[3] = (ui_rect){ x, y, 132, h };     x += 140;
    out[4] = (ui_rect){ x, y, 116, h };
}

static int fm_list_top(ui_rect c) {
    return c.y + 94;
}

static int fm_list_height(ui_rect c) {
    return c.h - 94 - 34;
}

static int fm_visible_rows(ui_rect c) {
    int rows = fm_list_height(c) / 46;
    if (rows < 1) rows = 1;
    return rows;
}

static void gui_files_render(const ui_theme *t, ui_rect c) {
    (void)t;

    if (gui_app_render(WIN_FILES, c)) return;

    if (g_fm_msg[0] && net_now_ms() > g_fm_msg_until) {
        g_fm_msg[0] = '\0';
    }

    /* 工具栏 */
    ui_rect btns[5];
    fm_toolbar_rects(c, btns);
    const char *labels[5] = { "Up", "Refresh", "New File", "New Dir", "Delete" };

    for (int i = 0; i < 5; i++) {
        int hover = g_point_in(&btns[i], g_mx, g_my);
        gui_button(btns[i], LTR(labels[i]), hover, i == 2);
    }

    /* 路径栏 */
    ui_rect path_bar = { c.x, c.y + 52, c.w, 34 };
    ui_round_panel(path_bar, 8, C_BORDER, C_PANEL2);
    char shown[280];
    int p = 0;
    shown[p++] = '\\';
    for (int i = 0; g_fm_path[i] && p < (int)sizeof(shown) - 1; i++) {
        shown[p++] = (g_fm_path[i] == '\\') ? '\\' : g_fm_path[i];
    }
    shown[p] = '\0';
    gui_text_n(path_bar.x + 12, path_bar.y + 1, shown, (c.w - 30) / 16, C_DIM);

    /* 列表 */
    int list_y = fm_list_top(c);
    int list_h = fm_list_height(c);
    ui_round_fill((ui_rect){ c.x, list_y, c.w, list_h }, 10, C_PANEL);

    int rows = fm_visible_rows(c);
    if (g_fm_sel < g_fm_top) g_fm_top = g_fm_sel;
    if (g_fm_sel >= g_fm_top + rows) g_fm_top = g_fm_sel - rows + 1;
    if (g_fm_top < 0) g_fm_top = 0;

    for (int r = 0; r < rows; r++) {
        int idx = g_fm_top + r;
        if (idx >= g_fm_count) break;

        struct GuiDirEntry *e = &g_fm_entries[idx];
        ui_rect row = { c.x + 6, list_y + 4 + r * 46, c.w - 24, 42 };

        hunt_add(row);

        if (idx == g_fm_sel) {
            ui_round_fill(row, 8, C_SEL);
            ui_round_fill((ui_rect){ row.x, row.y + 8, 3, row.h - 16 }, 1, C_ACCENT);
        } else if (g_point_in(&row, g_mx, g_my)) {
            ui_round_fill(row, 8, C_HOVER);
        }

        int iy = row.y + 7;
        if (fm_is_dir(e)) {
            icon_folder(row.x + 12, iy, 28, C_WARN);
        } else {
            icon_file(row.x + 12, iy, 28, C_DIM);
        }

        gui_text_n(row.x + 52, row.y + 5, (const char *)e->name,
                  (c.w - 260) / 16, C_TEXT);

        if (fm_is_dir(e)) {
            ui_text_transparent(row.x + c.w - 150, row.y + 5, "<DIR>", C_DIM);
        } else {
            char size_text[16];
            int n = g_utoa(e->size, size_text);
            size_text[n++] = ' ';
            size_text[n++] = 'B';
            size_text[n] = '\0';
            /* 右侧列只有 180px（11 个字符），超过就会压到文件名 */
            gui_text_n(row.x + c.w - 180, row.y + 5, size_text, 11, C_DIM);
        }
    }

    if (g_fm_count == 0) {
        ui_text_transparent(c.x + 24, list_y + 20, "This directory is empty.", C_DIM);
    }

    /* 滚动条 */
    if (g_fm_count > rows) {
        int sb_x = c.x + c.w - 10;
        ui_round_fill((ui_rect){ sb_x, list_y + 4, 8, list_h - 8 }, 4, C_MENU_BG);
        int track_h = list_h - 8;
        int thumb_h = track_h * rows / g_fm_count;
        if (thumb_h < 26) thumb_h = 26;
        int max_top = g_fm_count - rows;
        int thumb_y = list_y + 4;
        if (max_top > 0) {
            thumb_y += (track_h - thumb_h) * g_fm_top / max_top;
        }
        ui_round_fill((ui_rect){ sb_x, thumb_y, 8, thumb_h }, 4, C_BORDER);
    }

    /* 状态栏 */
    char status[96];
    int p2 = 0;
    p2 += g_utoa((uint32_t)g_fm_count, status + p2);
    g_copy(status + p2, " items    Enter: open   Backspace: up   Del: delete", 60);

    if (g_fm_msg[0]) {
        gui_text_n(c.x + 12, c.y + c.h - 34, g_fm_msg, (c.w - 20) / 16, C_WARN);
    } else {
        gui_text_n(c.x + 12, c.y + c.h - 34, status, (c.w - 20) / 16, C_DIM);
    }
}

static void gui_files_click(ui_rect c, int x, int y) {
    if (gui_app_active(WIN_FILES)) {
        gui_app_click(WIN_FILES, x - c.x, y - c.y, 1);
        return;
    }

    ui_rect btns[5];
    fm_toolbar_rects(c, btns);

    if (g_point_in(&btns[0], x, y)) {
        char parent[256];
        fm_parent(parent, (int)sizeof(parent), g_fm_path);
        fm_open_path(parent);
        return;
    }
    if (g_point_in(&btns[1], x, y)) {
        fm_open_path(g_fm_path);
        return;
    }
    if (g_point_in(&btns[2], x, y)) {
        g_fm_modal = 1;
        g_fm_input_len = 0;
        g_fm_input[0] = '\0';
        return;
    }
    if (g_point_in(&btns[3], x, y)) {
        g_fm_modal = 2;
        g_fm_input_len = 0;
        g_fm_input[0] = '\0';
        return;
    }
    if (g_point_in(&btns[4], x, y)) {
        if (g_fm_count > 0) g_fm_modal = 3;
        return;
    }

    int list_y = fm_list_top(c);
    int list_h = fm_list_height(c);
    int rows = fm_visible_rows(c);

    if (y >= list_y && y < list_y + list_h) {
        /* 滚动条点击：上半页 / 下半页 */
        if (x >= c.x + c.w - 14 && g_fm_count > rows) {
            if (y < list_y + list_h / 2) {
                g_fm_top -= rows;
                if (g_fm_top < 0) g_fm_top = 0;
                g_fm_sel = g_fm_top;
            } else {
                g_fm_top += rows;
                int max_top = g_fm_count - rows;
                if (max_top < 0) max_top = 0;
                if (g_fm_top > max_top) g_fm_top = max_top;
                g_fm_sel = g_fm_top;
            }
            return;
        }

        int idx = g_fm_top + (y - list_y - 4) / 46;
        if (idx >= 0 && idx < g_fm_count) {
            uint32_t now = net_now_ms();
            int dbl = (idx == g_fm_last_click_index &&
                       now - g_fm_last_click_ms < 450u);

            g_fm_sel = idx;
            g_fm_last_click_index = idx;
            g_fm_last_click_ms = now;

            if (dbl) {
                g_fm_last_click_index = -1;
                fm_activate_selected();
            }
        }
    }
}

static void gui_files_key(char key) {
    if (gui_app_active(WIN_FILES)) {
        gui_app_key(WIN_FILES, (int)(unsigned char)key);
        return;
    }

    if (g_fm_modal) return;

    int rows = fm_visible_rows(win_content_rect(&g_wins[WIN_FILES].r));

    if (key == (char)0xF6) {
        if (g_fm_sel > 0) g_fm_sel--;
    } else if (key == (char)0xF7) {
        if (g_fm_sel + 1 < g_fm_count) g_fm_sel++;
    } else if (key == (char)0xF8) {
        g_fm_sel -= rows;
        if (g_fm_sel < 0) g_fm_sel = 0;
    } else if (key == (char)0xF9) {
        g_fm_sel += rows;
        if (g_fm_sel >= g_fm_count) g_fm_sel = g_fm_count > 0 ? g_fm_count - 1 : 0;
    } else if (key == (char)0xF3) {
        g_fm_sel = 0;
    } else if (key == (char)0xF4) {
        g_fm_sel = g_fm_count > 0 ? g_fm_count - 1 : 0;
    } else if (key == '\r' || key == '\n') {
        fm_activate_selected();
    } else if (key == '\b' || key == 127) {
        char parent[256];
        fm_parent(parent, (int)sizeof(parent), g_fm_path);
        fm_open_path(parent);
    } else if (key == (char)0xF5) {
        if (g_fm_count > 0) g_fm_modal = 3;
    } else if (key == 14) {           /* Ctrl+N: new file */
        g_fm_modal = 1;
        g_fm_input_len = 0;
        g_fm_input[0] = '\0';
    } else if (key == 4) {            /* Ctrl+D: new directory */
        g_fm_modal = 2;
        g_fm_input_len = 0;
        g_fm_input[0] = '\0';
    } else if (key == 18) {           /* Ctrl+R: refresh */
        fm_open_path(g_fm_path);
    }
}

/* ---------- 文件管理器模态框 ---------- */

static ui_rect fm_modal_card(ui_rect window) {
    ui_rect r;
    r.w = 440;
    r.h = 210;
    r.x = window.x + (window.w - r.w) / 2;
    r.y = window.y + (window.h - r.h) / 2;
    return r;
}

static void fm_modal_buttons(ui_rect window, ui_rect *ok, ui_rect *cancel) {
    ui_rect card = fm_modal_card(window);
    ok->x = card.x + 40;
    ok->y = card.y + 146;
    ok->w = 150;
    ok->h = 44;
    cancel->x = card.x + card.w - 190;
    cancel->y = card.y + 146;
    cancel->w = 150;
    cancel->h = 44;
}

static void gui_files_modal_render(const ui_theme *t, ui_rect window) {
    (void)t;

    ui_rect content = win_content_rect(&window);
    vbe_blend_rect((uint16_t)content.x, (uint16_t)content.y,
                   (uint16_t)content.w, (uint16_t)content.h, 0x000000, 130);

    ui_rect card = fm_modal_card(window);
    ui_shadow(card, 14, 8);
    ui_round_panel(card, 14, C_BORDER, C_MENU_BG);

    const char *title = g_fm_modal == 1 ? "New File" :
                        g_fm_modal == 2 ? "New Folder" : "Delete";
    ui_text_transparent(card.x + 24, card.y + 16, title, C_TEXT);
    ui_hline(card.x + 20, card.y + 58, card.w - 40, C_BORDER);

    if (g_fm_modal == 3) {
        gui_text_n(card.x + 24, card.y + 76,
                  "Delete the selected item?", 30, C_TEXT);
        if (g_fm_sel >= 0 && g_fm_sel < g_fm_count) {
            /* 卡片宽 440px，可用 24 个字符；文件名最长 52 字节，必须截断 */
            gui_text_n(card.x + 24, card.y + 112,
                       (const char *)g_fm_entries[g_fm_sel].name, 24, C_WARN);
        }
    } else {
        ui_text_transparent(card.x + 24, card.y + 68, "Name:", C_DIM);

        ui_rect box = { card.x + 24, card.y + 100, card.w - 48, 40 };
        ui_round_panel(box, 8, C_ACCENT, C_PANEL);
        gui_text_n(box.x + 12, box.y + 4, g_fm_input, 22, C_TEXT);
        if (((net_now_ms() / 500u) & 1u) == 0) {
            vbe_fill_rect((uint16_t)(box.x + 12 + g_fm_input_len * 16),
                          (uint16_t)(box.y + 8), 2, 24, C_ACCENT);
        }
    }

    ui_rect ok;
    ui_rect cancel;
    fm_modal_buttons(window, &ok, &cancel);

    int ok_hover = g_point_in(&ok, g_mx, g_my);
    int cancel_hover = g_point_in(&cancel, g_mx, g_my);

    gui_button(ok, LTR(g_fm_modal == 3 ? "Delete" : "Create"), ok_hover, 1);
    gui_button(cancel, "Cancel", cancel_hover, 0);
}

static int gui_files_modal_key(char key) {
    if (key == 27) {
        g_fm_modal = 0;
        return 1;
    }

    if (g_fm_modal == 3) {
        if (key == '\r' || key == '\n' || key == 'y' || key == 'Y') {
            fm_do_modal();
        }
        return 1;
    }

    if (key == '\r' || key == '\n') {
        fm_do_modal();
        return 1;
    }
    if (key == '\b' || key == 127) {
        if (g_fm_input_len > 0) {
            g_fm_input_len--;
            g_fm_input[g_fm_input_len] = '\0';
        }
        return 1;
    }
    if ((unsigned char)key >= 32 && (unsigned char)key < 127 &&
        g_fm_input_len < 21) {
        g_fm_input[g_fm_input_len++] = key;
        g_fm_input[g_fm_input_len] = '\0';
    }
    return 1;
}

static void gui_files_modal_click(ui_rect window, int x, int y) {
    ui_rect ok;
    ui_rect cancel;
    fm_modal_buttons(window, &ok, &cancel);

    if (g_point_in(&ok, x, y)) {
        fm_do_modal();
    } else if (g_point_in(&cancel, x, y)) {
        g_fm_modal = 0;
    }
}

/* ============================================================
 * 文本编辑器
 * ============================================================ */

static uint8_t  g_ed_buf[GUI_ED_MAX];
static uint32_t g_ed_len = 0;
static uint32_t g_ed_cursor = 0;
static uint32_t g_ed_top = 0;
static uint32_t g_ed_hscroll = 0;

/* 选区：a 是锚点，b 是活动端；[min,max) 为选中区间。
 * 复制/剪切/粘贴共用一个 4KB 剪贴板，足够覆盖正常文本片段。 */
static uint32_t g_ed_sel_a = 0;
static uint32_t g_ed_sel_b = 0;
int      g_ed_drag_sel = 0;
static char     g_clip[4096];
static int      g_clip_len = 0;
static uint32_t g_ed_desired_col = 0;
static int      g_ed_open = 0;
static char     g_ed_path[256];
static int      g_ed_dirty = 0;
char     g_ed_msg[96];
uint32_t g_ed_msg_until = 0;
int      g_ed_ask_save = 0;
static int      g_ed_close_request = 0;

static uint32_t ed_line_of(uint32_t pos) {
    if (pos > g_ed_len) pos = g_ed_len;
    uint32_t line = 0;
    for (uint32_t i = 0; i < pos; i++) {
        if (g_ed_buf[i] == '\n') line++;
    }
    return line;
}

static uint32_t ed_offset_of_line(uint32_t line);
static uint32_t ed_line_len_at(uint32_t start);

/* 光标在行内的"显示列"：汉字占 2 列 */
static uint32_t ed_col_of(uint32_t pos) {
    if (pos > g_ed_len) pos = g_ed_len;
    uint32_t start = pos;
    while (start > 0 && g_ed_buf[start - 1] != '\n') start--;
    return (uint32_t)utf8_width_n((const char *)g_ed_buf + start,
                                  (int)(pos - start));
}

/* 行内第 want_col 个显示列的字节偏移；落在宽字符中间取字符起点 */
static uint32_t ed_byte_at_col(uint32_t line, uint32_t want_col) {
    uint32_t start = ed_offset_of_line(line);
    uint32_t end = ed_line_len_at(start) + start;
    uint32_t col = 0;
    uint32_t i = start;
    while (i < end) {
        uint32_t cp = 0;
        int used = utf8_decode(g_ed_buf + i, (int)(end - i), &cp);
        if (used <= 0) { i++; continue; }
        int w = utf32_width(cp);
        if (w == 0) { i += (uint32_t)used; continue; }
        if (col + (uint32_t)w > want_col) break;
        col += (uint32_t)w;
        i += (uint32_t)used;
    }
    return i;
}

/* 前/后一个字符边界（缓冲区不保证 NUL 结尾，必须带长度） */
static uint32_t ed_prev_boundary(uint32_t pos) {
    if (pos == 0) return 0;
    uint32_t i = pos - 1;
    while (i > 0 && (g_ed_buf[i] & 0xC0u) == 0x80u) i--;
    return i;
}

static uint32_t ed_next_boundary(uint32_t pos) {
    if (pos >= g_ed_len) return g_ed_len;
    uint32_t cp = 0;
    int used = utf8_decode(g_ed_buf + pos, (int)(g_ed_len - pos), &cp);
    if (used <= 0) used = 1;
    return pos + (uint32_t)used;
}

static uint32_t ed_offset_of_line(uint32_t line) {
    uint32_t pos = 0;
    uint32_t current = 0;
    while (current < line && pos < g_ed_len) {
        if (g_ed_buf[pos] == '\n') current++;
        pos++;
    }
    return pos;
}

static uint32_t ed_line_len_at(uint32_t start) {
    uint32_t pos = start;
    while (pos < g_ed_len && g_ed_buf[pos] != '\n') pos++;
    return pos - start;
}

static uint32_t ed_line_count(void) {
    uint32_t lines = 1;
    for (uint32_t i = 0; i < g_ed_len; i++) {
        if (g_ed_buf[i] == '\n') lines++;
    }
    return lines;
}

/* ---- 选区与剪贴板 ---- */

static uint32_t ed_sel_lo(void) {
    return (g_ed_sel_a < g_ed_sel_b) ? g_ed_sel_a : g_ed_sel_b;
}

static uint32_t ed_sel_hi(void) {
    return (g_ed_sel_a < g_ed_sel_b) ? g_ed_sel_b : g_ed_sel_a;
}

static int ed_has_selection(void) {
    return g_ed_sel_a != g_ed_sel_b;
}

static void ed_clear_selection(void) {
    g_ed_sel_a = g_ed_cursor;
    g_ed_sel_b = g_ed_cursor;
    g_ed_drag_sel = 0;
}

static void ed_set_msg(const char *text, uint32_t ms) {
    g_copy(g_ed_msg, text, (int)sizeof(g_ed_msg));
    g_ed_msg_until = net_now_ms() + ms;
}

static int ed_insert(uint32_t at, const uint8_t *data, uint32_t n) {
    if (at > g_ed_len) at = g_ed_len;
    if (g_ed_len + n > GUI_ED_MAX) {
        ed_set_msg("Editor buffer is full", 2600);
        return 0;
    }

    for (uint32_t i = g_ed_len; i > at; i--) {
        g_ed_buf[i + n - 1] = g_ed_buf[i - 1];
    }
    for (uint32_t i = 0; i < n; i++) {
        g_ed_buf[at + i] = data[i];
    }
    g_ed_len += n;
    g_ed_dirty = 1;
    return 1;
}

static void ed_delete(uint32_t at, uint32_t n) {
    if (at >= g_ed_len || n == 0) return;
    if (at + n > g_ed_len) n = g_ed_len - at;

    for (uint32_t i = at; i + n < g_ed_len; i++) {
        g_ed_buf[i] = g_ed_buf[i + n];
    }
    g_ed_len -= n;
    if (g_ed_cursor > g_ed_len) g_ed_cursor = g_ed_len;
    g_ed_dirty = 1;
}

static void ed_insert_char(char c) {
    uint8_t ch = (uint8_t)c;
    if (ed_insert(g_ed_cursor, &ch, 1)) {
        g_ed_cursor++;
        g_ed_desired_col = ed_col_of(g_ed_cursor);
    }
}

/* 插入一段 UTF-8 文本（输入法上屏） */
static void ed_insert_utf8(const char *text) {
    int n = 0;
    while (text[n]) n++;
    if (n <= 0) return;
    if (ed_insert(g_ed_cursor, (const uint8_t *)text, (uint32_t)n)) {
        g_ed_cursor += (uint32_t)n;
        g_ed_desired_col = ed_col_of(g_ed_cursor);
    }
}

static void ed_backspace(void) {
    if (g_ed_cursor == 0) return;
    uint32_t prev = ed_prev_boundary(g_ed_cursor);
    ed_delete(prev, g_ed_cursor - prev);
    g_ed_cursor = prev;
    g_ed_desired_col = ed_col_of(g_ed_cursor);
}

static void ed_delete_forward(void) {
    if (g_ed_cursor >= g_ed_len) return;
    uint32_t next = ed_next_boundary(g_ed_cursor);
    ed_delete(g_ed_cursor, next - g_ed_cursor);
    g_ed_desired_col = ed_col_of(g_ed_cursor);
}

static void ed_move_vertical(int direction) {
    uint32_t line = ed_line_of(g_ed_cursor);
    uint32_t lines = ed_line_count();

    if (direction < 0) {
        if (line == 0) return;
        line--;
    } else {
        if (line + 1 >= lines) return;
        line++;
    }

    g_ed_cursor = ed_byte_at_col(line, g_ed_desired_col);
}

static int ed_save(void) {
    if (g_ed_path[0] == '\0') {
        ed_set_msg("No file name", 2600);
        return 0;
    }

    void *fh = slyzfs_open(g_ed_path, "w");
    if (!fh) {
        ed_set_msg("Cannot open file for writing", 3200);
        return 0;
    }

    uint32_t total = 0;
    while (total < g_ed_len) {
        int n = slyzfs_write(fh, g_ed_buf + total, (int)(g_ed_len - total));
        if (n <= 0) break;
        total += (uint32_t)n;
    }
    slyzfs_close(fh);

    if (total != g_ed_len) {
        ed_set_msg("Write failed - file may be truncated", 3200);
        return 0;
    }

    g_ed_dirty = 0;
    ed_set_msg("Saved", 1800);
    return 1;
}

void gui_editor_open(const char *path) {
    g_ed_len = 0;
    g_ed_cursor = 0;
    g_ed_top = 0;
    g_ed_hscroll = 0;
    g_ed_desired_col = 0;
    g_ed_dirty = 0;
    g_ed_ask_save = 0;
    g_ed_close_request = 0;
    g_ed_msg[0] = '\0';
    g_ed_open = 1;
    g_ed_sel_a = 0;
    g_ed_sel_b = 0;
    g_ed_drag_sel = 0;

    if (path && *path) {
        g_copy(g_ed_path, path, (int)sizeof(g_ed_path));

        void *fh = slyzfs_open(path, "r");
        if (fh) {
            while (g_ed_len < GUI_ED_MAX) {
                int n = slyzfs_read(fh, g_ed_buf + g_ed_len,
                                    (int)(GUI_ED_MAX - g_ed_len));
                if (n <= 0) break;
                g_ed_len += (uint32_t)n;
            }
            slyzfs_close(fh);
        } else {
            ed_set_msg("New file - Ctrl+S to save", 3200);
        }
    } else {
        const struct AuthUser *u = auth_current();
        const char *home = (u && u->home[0]) ? u->home : "home\\root";
        fm_join(g_ed_path, (int)sizeof(g_ed_path), home, "untitled.txt");
        ed_set_msg("New file - Ctrl+S to save", 3200);
    }
}

int gui_editor_is_open(void) {
    return g_ed_open && g_wins[WIN_EDITOR].open;
}

static void gui_editor_request_close(void) {
    if (g_ed_dirty) {
        g_ed_ask_save = 1;
    } else {
        g_ed_close_request = 1;
    }
}

static int gui_editor_should_close(void) {
    if (g_ed_close_request) {
        g_ed_close_request = 0;
        g_ed_open = 0;
        return 1;
    }
    return 0;
}

static int gui_editor_modal_active(void) {
    return g_ed_ask_save != 0;
}

static void gui_editor_render(const ui_theme *t, ui_rect c) {
    (void)t;

    if (g_ed_msg[0] && net_now_ms() > g_ed_msg_until) {
        g_ed_msg[0] = '\0';
    }

    int status_h = 38;
    int text_y = c.y + 8;
    int text_h = c.h - status_h - 12;
    if (text_h < 32) text_h = 32;

    ui_round_fill((ui_rect){ c.x, c.y, c.w, c.h - status_h }, 10, C_PANEL);

    int visible = text_h / 32;
    if (visible < 1) visible = 1;

    int gutter = 84;
    int text_x = c.x + gutter;
    int max_cols = (c.w - gutter - 24) / 16;
    if (max_cols < 1) max_cols = 1;

    uint32_t cursor_line = ed_line_of(g_ed_cursor);
    uint32_t cursor_col = ed_col_of(g_ed_cursor);

    if (cursor_line < g_ed_top) g_ed_top = cursor_line;
    if (cursor_line >= g_ed_top + (uint32_t)visible) {
        g_ed_top = cursor_line - (uint32_t)visible + 1;
    }

    if (cursor_col < g_ed_hscroll) g_ed_hscroll = cursor_col;
    if (cursor_col >= g_ed_hscroll + (uint32_t)max_cols) {
        g_ed_hscroll = cursor_col - (uint32_t)max_cols + 6;
    }

    /* 行号列 */
    ui_rect gutter_rect = { c.x, c.y, gutter, text_h };
    ui_round_fill(gutter_rect, 10, C_BG);

    uint32_t off = ed_offset_of_line(g_ed_top);
    for (int r = 0; r < visible; r++) {
        uint32_t line_no = g_ed_top + (uint32_t)r;
        if (off > g_ed_len && g_ed_len > 0) break;

        int y = text_y + r * 32;

        char num[12];
        g_itoa_pad(line_no + 1, num, 4);
        ui_text_transparent(c.x + 12, y, num, C_DIM);

        uint32_t end = off;
        while (end < g_ed_len && g_ed_buf[end] != '\n') end++;

        uint32_t line_len = end - off;
        uint32_t sel_lo = ed_sel_lo();
        uint32_t sel_hi = ed_sel_hi();

        uint32_t i = off;
        uint32_t col = 0;
        while (i < end) {
            uint32_t cp = 0;
            int used = utf8_decode(g_ed_buf + i, (int)(end - i), &cp);
            if (used <= 0) { i++; continue; }
            if (cp == '\t') cp = ' ';

            int w = utf32_width(cp);
            if (w == 0) { i += (uint32_t)used; continue; }

            if (col < g_ed_hscroll) {
                col += (uint32_t)w;
                i += (uint32_t)used;
                continue;
            }
            int vcol = (int)(col - g_ed_hscroll);
            if (vcol + w > max_cols) break;
            int cx = text_x + vcol * 16;

            /* 选区高亮：按字符实际宽度铺底，汉字占两格 */
            if (sel_lo != sel_hi && i >= sel_lo && i < sel_hi) {
                vbe_fill_rect((uint16_t)cx, (uint16_t)y, (uint16_t)(16 * w), 32,
                              C_SEL);
            }

            if (w == 2) {
                vbe_draw_cjk_transparent((uint16_t)cx, (uint16_t)y,
                                         cp, C_TEXT);
            } else {
                char ch = (char)cp;
                if ((unsigned char)ch < 0x20 || (unsigned char)ch >= 0x7F) ch = '.';
                ui_text_transparent(cx, y, (char[]){ ch, '\0' }, C_TEXT);
            }

            col += (uint32_t)w;
            i += (uint32_t)used;
        }

        off = (end < g_ed_len) ? end + 1 : end;
        if (end >= g_ed_len && line_no + 1 >= ed_line_count()) break;
    }

    /* 光标 */
    int anchor_cx = text_x + (int)(cursor_col - g_ed_hscroll) * 16;
    int anchor_cy = text_y + (int)(cursor_line - g_ed_top) * 32;
    if (cursor_line >= g_ed_top && cursor_line < g_ed_top + (uint32_t)visible) {
        /* 候选窗锚点：插入点正下方 */
        g_ime_ax = anchor_cx;
        g_ime_ay = anchor_cy + 40;
    }
    if (((net_now_ms() / 500u) & 1u) == 0) {
        if (cursor_line >= g_ed_top &&
            cursor_line < g_ed_top + (uint32_t)visible &&
            cursor_col >= g_ed_hscroll &&
            cursor_col < g_ed_hscroll + (uint32_t)max_cols) {
            int cx = text_x + (int)(cursor_col - g_ed_hscroll) * 16;
            int cy = text_y + (int)(cursor_line - g_ed_top) * 32;
            vbe_fill_rect((uint16_t)cx, (uint16_t)(cy + 2), 2, 28, C_ACCENT);
        }
    }

    /* 状态栏 */
    ui_hline(c.x, c.y + c.h - status_h, c.w, C_BORDER);

    /* 状态栏左侧 540px 给路径或临时消息，右侧 400px 给行列信息。
     * 路径最长 256 字节、消息最长 96 字节，都必须按像素宽度截断。 */
    int left_chars = (c.w - 420) / 16;
    if (left_chars < 8) left_chars = 8;

    if (g_ed_msg[0]) {
        gui_text_n(c.x + 12, c.y + c.h - 34, g_ed_msg, left_chars, C_OK);
    } else {
        char left[280];
        int p = 0;
        for (int i = 0; g_ed_path[i] && p < 180; i++) {
            left[p++] = g_ed_path[i];
        }
        left[p] = '\0';
        gui_text_n(c.x + 12, c.y + c.h - 34, left, left_chars, C_DIM);
    }

    /* 右侧信息必须控制在 24 个字符以内（384px < 400px） */
    char info[64];
    int q = 0;
    g_copy(info, "Ln ", 4); q += 3;
    q += g_utoa(cursor_line + 1, info + q);
    g_copy(info + q, "  Col ", 6); q += 5;
    q += g_utoa(cursor_col + 1, info + q);
    g_copy(info + q, "  ", 3); q += 2;
    q += g_utoa(g_ed_len, info + q);
    g_copy(info + q, " B", 3); q += 2;
    if (g_ed_dirty) {
        info[q++] = ' ';
        info[q++] = '*';
        info[q] = '\0';
    }

    gui_text_n(c.x + c.w - 400, c.y + c.h - 34, info, 24, C_TEXT);
}

static void ed_delete_selection(void) {
    if (!ed_has_selection()) return;

    uint32_t a = ed_sel_lo();
    uint32_t b = ed_sel_hi();

    ed_delete(a, b - a);
    g_ed_cursor = a;
    g_ed_sel_a = a;
    g_ed_sel_b = a;
    g_ed_desired_col = ed_col_of(a);
}

static void ed_copy_selection(int cut) {
    if (!ed_has_selection()) {
        g_clip_len = 0;
        ed_set_msg("Nothing selected", 1400);
        return;
    }

    uint32_t a = ed_sel_lo();
    uint32_t b = ed_sel_hi();
    uint32_t n = b - a;
    if (n > sizeof(g_clip) - 1) n = sizeof(g_clip) - 1;

    for (uint32_t i = 0; i < n; i++) {
        g_clip[i] = (char)g_ed_buf[a + i];
    }
    g_clip_len = (int)n;

    if (cut) ed_delete_selection();

    ed_set_msg(cut ? "Cut" : "Copied", 1400);
}

static void ed_paste(void) {
    if (g_clip_len <= 0) {
        ed_set_msg("Clipboard is empty", 1400);
        return;
    }

    ed_delete_selection();

    if (!ed_insert(g_ed_cursor, (const uint8_t *)g_clip, (uint32_t)g_clip_len)) {
        return;
    }

    g_ed_cursor += (uint32_t)g_clip_len;
    g_ed_sel_a = g_ed_cursor;
    g_ed_sel_b = g_ed_cursor;
    g_ed_desired_col = ed_col_of(g_ed_cursor);
    g_ed_dirty = 1;
}

/* 屏幕坐标 → 缓冲区偏移（列按等宽字符换算，越界自动夹到行尾） */
static void ed_pos_from_point(ui_rect c, int x, int y, uint32_t *out) {
    int status_h = 38;
    int text_y = c.y + 8;
    int text_h = c.h - status_h - 12;
    if (text_h < 32) text_h = 32;

    int gutter = 84;
    int text_x = c.x + gutter;

    if (y < text_y) y = text_y;

    uint32_t line = g_ed_top;
    if (y < text_y + text_h) {
        line += (uint32_t)((y - text_y) / 32);
    } else {
        line += (uint32_t)(text_h / 32);
    }

    uint32_t lines = ed_line_count();
    if (line >= lines) line = lines > 0 ? lines - 1 : 0;

    uint32_t col = g_ed_hscroll;
    if (x > text_x) col += (uint32_t)((x - text_x) / 16);

    uint32_t start = ed_offset_of_line(line);
    uint32_t len = ed_line_len_at(start);
    if (col > len) col = len;

    *out = start + col;
}

static void gui_editor_click(ui_rect c, int x, int y) {
    int status_h = 38;
    int text_y = c.y + 8;
    int text_h = c.h - status_h - 12;
    if (text_h < 32) text_h = 32;

    if (y < text_y || y >= text_y + text_h) return;

    uint32_t pos = 0;
    ed_pos_from_point(c, x, y, &pos);

    g_ed_cursor = pos;
    g_ed_desired_col = ed_col_of(pos);
    g_ed_sel_a = pos;
    g_ed_sel_b = pos;
    g_ed_drag_sel = 1;
}

/* 拖动选择：主循环在鼠标移动时调用，实时扩展选区 */
static void gui_editor_drag_to(ui_rect c, int x, int y) {
    if (!g_ed_drag_sel) return;

    uint32_t pos = 0;
    ed_pos_from_point(c, x, y, &pos);

    if (pos != g_ed_sel_b) {
        g_ed_sel_b = pos;
        g_ed_cursor = pos;
        g_ed_desired_col = ed_col_of(pos);
    }
}

static void gui_editor_key(char key) {
    if (g_ed_ask_save) return;

    switch (key) {
        case 1:    /* Ctrl+A 全选 */
            g_ed_sel_a = 0;
            g_ed_sel_b = g_ed_len;
            g_ed_cursor = g_ed_len;
            g_ed_desired_col = ed_col_of(g_ed_cursor);
            break;
        case 3:    /* Ctrl+C 复制 */
            ed_copy_selection(0);
            break;
        case 22:   /* Ctrl+V 粘贴 */
            ed_paste();
            break;
        case 24:   /* Ctrl+X 剪切 */
            ed_copy_selection(1);
            break;
        case 19:   /* Ctrl+S */
            ed_save();
            break;
        case 17:   /* Ctrl+Q */
        case 27:   /* Esc */
            gui_editor_request_close();
            break;
        case '\r':
        case '\n':
            ed_delete_selection();
            ed_insert_char('\n');
            break;
        case '\b':
        case 127:
            if (ed_has_selection()) {
                ed_delete_selection();
            } else {
                ed_backspace();
            }
            break;
        case '\t': {
            const uint8_t spaces[4] = { ' ', ' ', ' ', ' ' };
            ed_delete_selection();
            if (ed_insert(g_ed_cursor, spaces, 4)) {
                g_ed_cursor += 4;
                g_ed_desired_col = ed_col_of(g_ed_cursor);
            }
            break;
        }
        case (char)0xF1:   /* left */
            ed_clear_selection();
            if (g_ed_cursor > 0) g_ed_cursor = ed_prev_boundary(g_ed_cursor);
            g_ed_desired_col = ed_col_of(g_ed_cursor);
            break;
        case (char)0xF2:   /* right */
            ed_clear_selection();
            if (g_ed_cursor < g_ed_len) g_ed_cursor = ed_next_boundary(g_ed_cursor);
            g_ed_desired_col = ed_col_of(g_ed_cursor);
            break;
        case (char)0xF3: { /* home */
            ed_clear_selection();
            uint32_t start = ed_offset_of_line(ed_line_of(g_ed_cursor));
            g_ed_cursor = start;
            g_ed_desired_col = 0;
            break;
        }
        case (char)0xF4: { /* end */
            ed_clear_selection();
            uint32_t line = ed_line_of(g_ed_cursor);
            uint32_t start = ed_offset_of_line(line);
            g_ed_cursor = start + ed_line_len_at(start);
            g_ed_desired_col = ed_col_of(g_ed_cursor);
            break;
        }
        case (char)0xF5:   /* delete */
            if (ed_has_selection()) {
                ed_delete_selection();
            } else {
                ed_delete_forward();
            }
            break;
        case (char)0xF6:   /* up */
            ed_clear_selection();
            ed_move_vertical(-1);
            break;
        case (char)0xF7:   /* down */
            ed_clear_selection();
            ed_move_vertical(1);
            break;
        case (char)0xF8:   /* page up */
            ed_clear_selection();
            for (int i = 0; i < 10; i++) ed_move_vertical(-1);
            break;
        case (char)0xF9:   /* page down */
            ed_clear_selection();
            for (int i = 0; i < 10; i++) ed_move_vertical(1);
            break;
        default:
            if ((unsigned char)key >= 32 && (unsigned char)key < 127) {
                ed_delete_selection();
                ed_insert_char(key);
            }
            break;
    }
}

/* ---------- 未保存确认框 ---------- */

static ui_rect ed_modal_card(ui_rect window) {
    ui_rect r;
    r.w = 460;
    r.h = 200;
    r.x = window.x + (window.w - r.w) / 2;
    r.y = window.y + (window.h - r.h) / 2;
    return r;
}

static void ed_modal_buttons(ui_rect window, ui_rect *save, ui_rect *discard, ui_rect *cancel) {
    ui_rect card = ed_modal_card(window);
    save->x = card.x + 26;
    save->y = card.y + 136;
    save->w = 120;
    save->h = 44;

    discard->x = card.x + 160;
    discard->y = card.y + 136;
    discard->w = 130;
    discard->h = 44;

    cancel->x = card.x + 304;
    cancel->y = card.y + 136;
    cancel->w = 126;
    cancel->h = 44;
}

static void gui_editor_modal_render(const ui_theme *t, ui_rect window) {
    (void)t;

    ui_rect content = win_content_rect(&window);
    vbe_blend_rect((uint16_t)content.x, (uint16_t)content.y,
                   (uint16_t)content.w, (uint16_t)content.h, 0x000000, 130);

    ui_rect card = ed_modal_card(window);
    ui_shadow(card, 14, 8);
    ui_round_panel(card, 14, C_BORDER, C_MENU_BG);

    ui_text_transparent(card.x + 26, card.y + 18, "Unsaved changes", C_TEXT);
    ui_hline(card.x + 22, card.y + 62, card.w - 44, C_BORDER);
    gui_text_n(card.x + 26, card.y + 82,
              "Save this file before closing?", 34, C_DIM);

    ui_rect save;
    ui_rect discard;
    ui_rect cancel;
    ed_modal_buttons(window, &save, &discard, &cancel);

    gui_button(save, LTR("Save"), g_point_in(&save, g_mx, g_my), 1);
    gui_button(discard, "Discard", g_point_in(&discard, g_mx, g_my), 0);
    gui_button(cancel, "Cancel", g_point_in(&cancel, g_mx, g_my), 0);
}

static int gui_editor_modal_key(char key) {
    if (key == 27) {
        g_ed_ask_save = 0;
        return 1;
    }
    if (key == 'y' || key == 'Y') {
        if (ed_save()) {
            g_ed_ask_save = 0;
            g_ed_close_request = 1;
        }
        return 1;
    }
    if (key == 'n' || key == 'N') {
        g_ed_ask_save = 0;
        g_ed_close_request = 1;
        return 1;
    }
    return 1;
}

static void gui_editor_modal_click(ui_rect window, int x, int y) {
    ui_rect save;
    ui_rect discard;
    ui_rect cancel;
    ed_modal_buttons(window, &save, &discard, &cancel);

    if (g_point_in(&save, x, y)) {
        if (ed_save()) {
            g_ed_ask_save = 0;
            g_ed_close_request = 1;
        }
    } else if (g_point_in(&discard, x, y)) {
        g_ed_dirty = 0;
        g_ed_ask_save = 0;
        g_ed_close_request = 1;
    } else if (g_point_in(&cancel, x, y)) {
        g_ed_ask_save = 0;
    }
}

/* ============================================================
 * 设置
 * ============================================================ */

char g_set_msg[96];
uint32_t g_set_msg_until = 0;

static void set_num2(char *out, int v) {
    out[0] = (char)('0' + (v / 10) % 10);
    out[1] = (char)('0' + v % 10);
    out[2] = '\0';
}

/* 按本地时间加减若干分钟后写回 CMOS。CMOS 存的是 UTC，因此先把
 * 本地时间换算回 UTC 再落盘，避免用户看到的时间与调整结果不一致。 */
static int set_clock_shift(int delta_minutes) {
    int hour = 0;
    int minute = 0;
    if (!rtc_get_utc(&hour, &minute, 0)) return 0;

    int tz = system_cfg_timezone();
    int local = hour * 60 + minute + tz * 60 + delta_minutes;
    local = ((local % (24 * 60)) + (24 * 60)) % (24 * 60);

    int utc = local - tz * 60;
    utc = ((utc % (24 * 60)) + (24 * 60)) % (24 * 60);

    return rtc_set_utc(utc / 60, utc % 60);
}

/* 设置界面完全由 Slyz3 应用提供（system\apps\settings.slyz）。
 * 内核不再绘制任何设置控件：旧内嵌页的硬编码英文界面已删除，
 * 避免与 Slyz 版同时存在造成"两个设置"。 */
static void gui_settings_render(const ui_theme *t, ui_rect c) {
    (void)t;
    (void)gui_app_render(WIN_SETTINGS, c);
}

static void gui_settings_click(ui_rect c, int x, int y) {
    if (gui_app_active(WIN_SETTINGS)) {
        gui_app_click(WIN_SETTINGS, x - c.x, y - c.y, 1);
    }
}

/* ============================================================
 * 任务管理器
 * ------------------------------------------------------------
 * 三个页面：
 *   Overview  —— CPU 总占用与逐核占用、内存、磁盘、swap
 *   Processes —— 独立进程页：PID / 名称 / 状态 / CPU / 内存 / 磁盘写入
 *   Devices   —— CPU 型号、核数、内存容量、磁盘、显示、网络
 *
 * 数据来源全部是内核既有模块：
 *   smp.c   在线核数与 APIC ID
 *   task.c  任务表、steps、内存记账、磁盘写入记账
 *   mem.c   内核堆统计
 *   vm.c    物理 RAM、页帧池、swap
 *   shell.c ATA 累计读写扇区
 *   net.c   网卡与链路信息
 *
 * CPU 占用没有硬件性能计数器可用，采用"帧内忙时间比例"：
 * 主循环用 rdtsc 记录每帧从开始到 present 完成的时间，除以整帧时间，
 * 再做 8 帧滑动平均。它能真实反映 GUI/内核当前的忙碌程度，并且
 * 在打开窗口、重绘、执行命令时明显上升。
 * ============================================================ */

#define TM_TAB_OVERVIEW  0
#define TM_TAB_PROCESSES 1
#define TM_TAB_DEVICES   2
#define TM_TAB_COUNT     3

static int      g_tm_tab = TM_TAB_OVERVIEW;
static uint32_t g_tm_cpu_permille = 0;       /* 系统 CPU 占用 0..1000 */

/* SLYZ 任务管理器通过这个访问器读取 CPU 占用，避免把内部变量暴露成全局符号 */
uint32_t gui_system_cpu_permille(void) {
    return g_tm_cpu_permille;
}
static uint32_t g_tm_proc_cpu[TASK_MAX];
static uint32_t g_tm_proc_steps[TASK_MAX];
static uint32_t g_tm_last_sample_ms = 0;
static uint32_t g_tm_last_write_sectors = 0;
static uint32_t g_tm_disk_rate_kb = 0;
static uint32_t g_tm_uptime_sec = 0;
static uint32_t g_tm_core_units[SMP_MAX_CPUS];
static uint32_t g_tm_core_permille[SMP_MAX_CPUS];

static uint64_t gui_rdtsc(void) {
    uint32_t lo = 0;
    uint32_t hi = 0;
    __asm__ volatile ("rdtsc" : "=a"(lo), "=d"(hi));
    return ((uint64_t)hi << 32) | (uint64_t)lo;
}

/* 十进制无符号数（uint64 版本，g_utoa 只接受 32 位） */
static void tm_utoa64(uint64_t v, char *out, int cap) {
    char tmp[24];
    int n = 0;
    if (cap <= 0) return;
    if (v == 0) tmp[n++] = '0';
    while (v > 0 && n < (int)sizeof(tmp)) {
        tmp[n++] = (char)('0' + (int)(v % 10ull));
        v /= 10ull;
    }
    int i = 0;
    while (n > 0 && i < cap - 1) out[i++] = tmp[--n];
    out[i] = '\0';
}

/* 字节数 -> "123 B" / "4.5 KB" / "36.0 MB" */
static void tm_fmt_bytes(uint64_t v, char *out, int cap) {
    char num[24];
    uint32_t whole;
    uint32_t frac = 0;
    const char *unit;

    if (v < 1024ull) {
        whole = (uint32_t)v;
        unit = " B";
    } else if (v < 1024ull * 1024ull) {
        whole = (uint32_t)(v / 1024ull);
        frac = (uint32_t)((v % 1024ull) * 10ull / 1024ull);
        unit = " KB";
    } else if (v < 1024ull * 1024ull * 1024ull) {
        whole = (uint32_t)(v / (1024ull * 1024ull));
        frac = (uint32_t)((v % (1024ull * 1024ull)) * 10ull / (1024ull * 1024ull));
        unit = " MB";
    } else {
        whole = (uint32_t)(v / (1024ull * 1024ull * 1024ull));
        frac = (uint32_t)((v % (1024ull * 1024ull * 1024ull)) * 10ull /
                          (1024ull * 1024ull * 1024ull));
        unit = " GB";
    }

    g_utoa(whole, num);
    int p = 0;
    int i = 0;
    while (num[i] && p < cap - 1) out[p++] = num[i++];
    if (v >= 1024ull && p < cap - 4) {
        out[p++] = '.';
        out[p++] = (char)('0' + frac);
    }
    i = 0;
    while (unit[i] && p < cap - 1) out[p++] = unit[i++];
    out[p] = '\0';
}

/* CPU 品牌字符串（CPUID 0x80000002..0x80000004） */
static void tm_cpu_brand(char *out, int cap) {
    uint32_t a = 0, b = 0, c = 0, d = 0;
    __asm__ volatile ("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d) : "a"(0x80000000u));
    if (a < 0x80000004u) {
        g_copy(out, "x86_64 processor", cap);
        return;
    }

    char raw[49];
    int p = 0;
    for (uint32_t leaf = 0x80000002u; leaf <= 0x80000004u; leaf++) {
        __asm__ volatile ("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d) : "a"(leaf));
        uint32_t v[4];
        v[0] = a; v[1] = b; v[2] = c; v[3] = d;
        for (int k = 0; k < 4; k++) {
            raw[p++] = (char)(v[k] & 0xFFu);
            raw[p++] = (char)((v[k] >> 8) & 0xFFu);
            raw[p++] = (char)((v[k] >> 16) & 0xFFu);
            raw[p++] = (char)((v[k] >> 24) & 0xFFu);
        }
    }
    raw[48] = '\0';

    int start = 0;
    while (start < 48 && raw[start] == ' ') start++;
    g_copy(out, raw + start, cap);
}

/* 进度条：permille = 0..1000 */
static void tm_bar(ui_rect r, uint32_t permille, uint32_t color) {
    ui_round_fill(r, r.h / 2, C_PANEL);
    int w = (int)(((uint64_t)r.w * (uint64_t)permille) / 1000ull);
    if (w > r.w) w = r.w;
    if (w >= 4) {
        ui_round_fill((ui_rect){ r.x, r.y, w, r.h }, r.h / 2, color);
    }
}

static ui_rect tm_tab_rect(ui_rect c, int i) {
    return (ui_rect){ c.x + i * 170, c.y, 160, 44 };
}

/* 每秒采样一次：CPU 占用、每任务 CPU%、磁盘写入速率、运行时间。
 * 返回 1 表示产生了新样本，主循环据此把任务管理器窗口标脏。 */
int gui_tm_sample(void) {
    uint32_t now = net_now_ms();
    uint32_t dt;

    if (g_tm_last_sample_ms == 0) {
        dt = 1000u;
    } else {
        dt = now - g_tm_last_sample_ms;
        if (dt < 1000u) return 0;
    }
    if (dt == 0) dt = 1u;

    uint32_t reads = 0;
    uint32_t writes = 0;
    blk_stats(&reads, &writes);
    (void)reads;

    uint32_t delta_sectors = writes - g_tm_last_write_sectors;
    g_tm_last_write_sectors = writes;
    uint64_t delta_bytes = (uint64_t)delta_sectors * 512ull;
    g_tm_disk_rate_kb = (uint32_t)((delta_bytes * 1000ull) / (uint64_t)dt / 1024ull);

    uint32_t delta_steps[TASK_MAX];
    uint32_t total_steps = 0;
    for (int i = 0; i < TASK_MAX; i++) {
        struct Task *t = task_by_id(i);
        if (!t) {
            delta_steps[i] = 0;
            g_tm_proc_cpu[i] = 0;
            continue;
        }
        delta_steps[i] = t->steps - g_tm_proc_steps[i];
        g_tm_proc_steps[i] = t->steps;
        total_steps += delta_steps[i];
    }

    uint32_t user_sum = 0;
    for (int i = 1; i < TASK_MAX; i++) {
        if (total_steps == 0) {
            g_tm_proc_cpu[i] = 0;
        } else {
            g_tm_proc_cpu[i] =
                (uint32_t)(((uint64_t)g_tm_cpu_permille * (uint64_t)delta_steps[i]) /
                           (uint64_t)total_steps);
        }
        user_sum += g_tm_proc_cpu[i];
    }
    /* kernel 行吸收 GUI 与内核活动：系统占用 - 用户任务占用 */
    g_tm_proc_cpu[0] = (g_tm_cpu_permille > user_sum) ? (g_tm_cpu_permille - user_sum) : 0;

    /* 逐核占用：用每核实际执行的并行分片数做权重。
     * 系统总占用来自主循环帧内忙时间，分片权重决定它在各核之间的分配；
     * 若采样窗口内没有任何并行任务，则全部记到 BSP 上。 */
    int cpu_n = smp_cpu_count();
    if (cpu_n < 1) cpu_n = 1;
    if (cpu_n > SMP_MAX_CPUS) cpu_n = SMP_MAX_CPUS;

    uint32_t delta_units[SMP_MAX_CPUS];
    uint32_t total_units = 0;
    for (int i = 0; i < SMP_MAX_CPUS; i++) {
        uint32_t u = smp_cpu_work_units(i);
        delta_units[i] = u - g_tm_core_units[i];
        g_tm_core_units[i] = u;
        if (i < cpu_n) total_units += delta_units[i];
    }

    int bsp = smp_current_cpu();
    if (bsp < 0 || bsp >= SMP_MAX_CPUS) bsp = 0;

    for (int i = 0; i < SMP_MAX_CPUS; i++) {
        if (i >= cpu_n) {
            g_tm_core_permille[i] = 0;
            continue;
        }
        if (total_units == 0) {
            g_tm_core_permille[i] = (i == bsp) ? g_tm_cpu_permille : 0;
        } else {
            g_tm_core_permille[i] =
                (uint32_t)(((uint64_t)g_tm_cpu_permille * (uint64_t)delta_units[i]) /
                           (uint64_t)total_units);
        }
    }

    g_tm_uptime_sec = now / 1000u;
    g_tm_last_sample_ms = now;
    return 1;
}

static const char *tm_state_name(int state) {
    if (state == TASK_RUNNING) return "running";
    if (state == TASK_READY) return "ready";
    if (state == TASK_BLOCKED) return "blocked";
    if (state == TASK_DEAD) return "dead";
    return "free";
}

/* ---------- Overview ---------- */

static void gui_tm_render_overview(ui_rect p) {
    int left_w = (p.w * 54) / 100;
    int right_x = p.x + left_w + 12;
    int right_w = p.w - left_w - 12;

    /* 逐核列表决定 CPU 卡高度：卡片必须包住所有行，不能伸出内容区。
     * 超过 8 核时只显示前 8 个，避免页面被无限撑高。 */
    int cores = smp_cpu_count();
    if (cores < 1) cores = 1;
    if (cores > 8) cores = 8;

    int cpu_card_h = 156 + cores * 56;
    if (cpu_card_h > p.h - 130) {
        cpu_card_h = p.h - 130;
    }
    int rows = (cpu_card_h - 158) / 56;
    if (rows < 1) rows = 1;
    if (rows > cores) rows = cores;

    /* CPU 卡片 */
    ui_rect cpu_card = { p.x, p.y, left_w, cpu_card_h };
    ui_round_panel(cpu_card, 14, C_BORDER, C_PANEL);

    ui_text_transparent(cpu_card.x + 20, cpu_card.y + 12, "CPU", C_DIM);

    /* 每核累计执行的并行分片数：AP 只在全屏重绘等大任务时参与，
     * 瞬时占用可能为 0，但累计值能证明它们确实在工作。 */
    char par[72];
    int pp = 0;
    g_copy(par, "units ", sizeof(par));
    pp = 6;
    for (int ci = 0; ci < cores; ci++) {
        char nb[12];
        g_utoa(smp_cpu_work_units(ci), nb);
        if (ci > 0) par[pp++] = ' ';
        g_copy(par + pp, nb, 12);
        pp += g_strlen(nb);
    }
    par[pp] = '\0';
    gui_text_n(cpu_card.x + 160, cpu_card.y + 12, par,
               (cpu_card.w - 180) / 16, C_DIM);

    char big[16];
    g_utoa(g_tm_cpu_permille / 10u, big);
    int len = g_strlen(big);
    big[len] = '%';
    big[len + 1] = '\0';
    /* ui_text_big 是 32x64 的二倍字形，"100%" 宽 128、高 64。
     * 大数字占 y+38..y+102，进度条必须从 y+112 开始，不能压到字形上。 */
    ui_text_big(cpu_card.x + 20, cpu_card.y + 38, big, C_TEXT);

    ui_text_transparent(cpu_card.x + 160, cpu_card.y + 54,
                        "overall busy time", C_DIM);

    ui_rect bar = { cpu_card.x + 20, cpu_card.y + 112, cpu_card.w - 40, 14 };
    tm_bar(bar, g_tm_cpu_permille,
           g_tm_cpu_permille > 800u ? C_ERR :
           (g_tm_cpu_permille > 500u ? C_WARN : C_OK));

    /* 每核两行：第一行标签与百分比，第二行进度条。
     * 单行塞入 "CORE / APIC / 进度条 / 百分比" 在窄窗口下必然互相压字，
     * 纵向拆开可以从根本上避免重叠。 */
    int y = cpu_card.y + 150;
    for (int i = 0; i < rows; i++) {
        uint32_t used = g_tm_core_permille[i];

        char label[16];
        g_copy(label, "CORE ", sizeof(label));
        char idx[4];
        g_utoa((uint32_t)i, idx);
        g_copy(label + 5, idx, 8);
        ui_text_transparent(cpu_card.x + 20, y, label, C_TEXT);

        char meta[32];
        g_copy(meta, "APIC ", sizeof(meta));
        char apic[6];
        g_utoa((uint32_t)smp_cpu_apic_id(i), apic);
        g_copy(meta + 5, apic, 8);
        g_copy(meta + 5 + g_strlen(apic), smp_cpu_is_online(i) ? " up" : " down", 10);
        gui_text_n(cpu_card.x + 130, y, meta, 12, C_DIM);

        char pct[8];
        g_utoa(used / 10u, pct);
        int pl = g_strlen(pct);
        pct[pl] = '%';
        pct[pl + 1] = '\0';
        ui_text_transparent(cpu_card.x + cpu_card.w - 68, y, pct, C_TEXT);

        ui_rect cb = { cpu_card.x + 20, y + 34, cpu_card.w - 40, 10 };
        tm_bar(cb, used, used > 0 ? C_ACCENT3 : C_PANEL3);

        y += 56;
    }

    /* 内存卡片 */
    uint32_t heap_total = 0, heap_used = 0, heap_peak = 0, allocs = 0, frees = 0, failed = 0;
    mem_stats(&heap_total, &heap_used, &heap_peak, &allocs, &frees, &failed);

    uint64_t ram = vm_total_ram();
    uint32_t frames_total = 0, frames_free = 0, resident = 0;
    vm_frame_stats(&frames_total, &frames_free, &resident);

    uint64_t frame_used_bytes = (uint64_t)(frames_total - frames_free) * 4096ull;

    ui_rect mem_card = { right_x, p.y, right_w, 172 };
    ui_round_panel(mem_card, 14, C_BORDER, C_PANEL);
    ui_text_transparent(mem_card.x + 20, mem_card.y + 12, "MEMORY", C_DIM);

    char vbuf[32];
    char vbuf2[32];
    tm_fmt_bytes(ram, vbuf, sizeof(vbuf));
    tm_fmt_bytes(frame_used_bytes, vbuf2, sizeof(vbuf2));

    ui_text_transparent(mem_card.x + 20, mem_card.y + 44, vbuf, C_TEXT);
    ui_text_transparent(mem_card.x + 20, mem_card.y + 80, "physical RAM", C_DIM);

    ui_rect mb = { mem_card.x + 20, mem_card.y + 112, mem_card.w - 40, 14 };
    uint32_t mem_permille = (ram > 0) ?
        (uint32_t)((frame_used_bytes * 1000ull) / ram) : 0u;
    tm_bar(mb, mem_permille, C_ACCENT);

    char line[96];
    int lp = 0;
    g_copy(line, "paged ", sizeof(line));
    lp = 6;
    g_copy(line + lp, vbuf2, 24);
    lp += g_strlen(vbuf2);
    g_copy(line + lp, "   heap ", 10);
    lp += 7;
    tm_fmt_bytes((uint64_t)heap_used, vbuf, sizeof(vbuf));
    g_copy(line + lp, vbuf, 24);
    gui_text_n(mem_card.x + 20, mem_card.y + 134, line,
               (mem_card.w - 40) / 16, C_DIM);

    /* 磁盘卡片 */
    ui_rect disk_card = { right_x, p.y + 184, right_w, 150 };
    ui_round_panel(disk_card, 14, C_BORDER, C_PANEL);
    ui_text_transparent(disk_card.x + 20, disk_card.y + 12, "DISK", C_DIM);

    uint32_t rd = 0, wr = 0;
    blk_stats(&rd, &wr);
    uint64_t written_bytes = (uint64_t)wr * 512ull;

    char rate[32];
    g_utoa(g_tm_disk_rate_kb, rate);
    int rl = g_strlen(rate);
    g_copy(rate + rl, " KB/s", 8);
    ui_text_big(disk_card.x + 20, disk_card.y + 44, rate, C_TEXT);

    char wtxt[32];
    tm_fmt_bytes(written_bytes, wtxt, sizeof(wtxt));
    g_copy(line, "total written ", sizeof(line));
    lp = 14;
    g_copy(line + lp, wtxt, 24);
    gui_text_n(disk_card.x + 20, disk_card.y + 78, line,
               (disk_card.w - 40) / 16, C_DIM);

    char sectors[64];
    g_copy(sectors, "read ", sizeof(sectors));
    lp = 5;
    char nbuf[16];
    tm_utoa64(rd, nbuf, sizeof(nbuf));
    g_copy(sectors + lp, nbuf, 16);
    lp += g_strlen(nbuf);
    g_copy(sectors + lp, "  write ", 10);
    lp += 8;
    tm_utoa64(wr, nbuf, sizeof(nbuf));
    g_copy(sectors + lp, nbuf, 16);
    lp += g_strlen(nbuf);
    g_copy(sectors + lp, " sectors", 10);
    gui_text_n(disk_card.x + 20, disk_card.y + 112, sectors,
               (disk_card.w - 40) / 16, C_DIM);

    /* swap 卡片 */
    ui_rect swap_card = { right_x, p.y + 346, right_w, 120 };
    ui_round_panel(swap_card, 14, C_BORDER, C_PANEL);
    ui_text_transparent(swap_card.x + 20, swap_card.y + 12, "SWAP", C_DIM);

    uint32_t slots_used = vm_swap_slots_used();
    uint32_t slots_cap = vm_swap_slot_capacity();
    uint32_t slot_permille = (slots_cap > 0) ?
        (uint32_t)(((uint64_t)slots_used * 1000ull) / (uint64_t)slots_cap) : 0u;

    g_copy(line, "slots ", sizeof(line));
    lp = 6;
    g_utoa(slots_used, nbuf);
    g_copy(line + lp, nbuf, 16);
    lp += g_strlen(nbuf);
    g_copy(line + lp, " / ", 5);
    lp += 3;
    g_utoa(slots_cap, nbuf);
    g_copy(line + lp, nbuf, 16);
    ui_text_transparent(swap_card.x + 20, swap_card.y + 44, line, C_TEXT);

    ui_rect sb = { swap_card.x + 20, swap_card.y + 78, swap_card.w - 40, 8 };
    tm_bar(sb, slot_permille, C_WARN);

    g_copy(line, "out ", sizeof(line));
    lp = 4;
    g_utoa(vm_swapout_count(), nbuf);
    g_copy(line + lp, nbuf, 16);
    lp += g_strlen(nbuf);
    g_copy(line + lp, " pages   in ", 12);
    lp += 11;
    g_utoa(vm_swapin_count(), nbuf);
    g_copy(line + lp, nbuf, 16);
    gui_text_n(swap_card.x + 20, swap_card.y + 86, line,
               (swap_card.w - 40) / 16, C_DIM);

    /* 左下：进程摘要（紧跟在 CPU 卡下方，高度自适应剩余空间） */
    int proc_y = p.y + cpu_card_h + 12;
    int proc_h = p.h - cpu_card_h - 12;
    if (proc_h < 118) proc_h = 118;
    if (proc_y + proc_h > p.y + p.h) proc_h = p.y + p.h - proc_y;
    ui_rect proc_card = { p.x, proc_y, left_w, proc_h };
    ui_round_panel(proc_card, 14, C_BORDER, C_PANEL);
    ui_text_transparent(proc_card.x + 20, proc_card.y + 12, "PROCESSES", C_DIM);

    g_copy(line, "alive ", sizeof(line));
    lp = 6;
    g_utoa((uint32_t)task_count_alive(), nbuf);
    g_copy(line + lp, nbuf, 16);
    lp += g_strlen(nbuf);
    g_copy(line + lp, " / 4 slots", 12);
    ui_text_transparent(proc_card.x + 20, proc_card.y + 46, line, C_TEXT);

    char uptime[40];
    g_copy(uptime, "uptime ", sizeof(uptime));
    lp = 7;
    uint32_t up = g_tm_uptime_sec;
    uint32_t hh = up / 3600u;
    uint32_t mm = (up % 3600u) / 60u;
    uint32_t ss = up % 60u;
    g_utoa(hh, nbuf);
    g_copy(uptime + lp, nbuf, 12);
    lp += g_strlen(nbuf);
    g_copy(uptime + lp, "h ", 4);
    lp += 2;
    g_utoa(mm, nbuf);
    g_copy(uptime + lp, nbuf, 12);
    lp += g_strlen(nbuf);
    g_copy(uptime + lp, "m ", 4);
    lp += 2;
    g_utoa(ss, nbuf);
    g_copy(uptime + lp, nbuf, 12);
    lp += g_strlen(nbuf);
    g_copy(uptime + lp, "s", 4);
    ui_text_transparent(proc_card.x + 20, proc_card.y + 82, uptime, C_DIM);
}

/* ---------- Processes ---------- */

static void gui_tm_render_processes(ui_rect p) {
    int x_pid  = p.x + 16;
    int x_name = p.x + 90;
    int x_stat = p.x + 300;
    int x_cpu  = p.x + 430;
    int x_mem  = p.x + 530;
    int x_disk = p.x + 700;

    ui_text_transparent(x_pid, p.y + 8, "PID", C_DIM);
    ui_text_transparent(x_name, p.y + 8, "PROCESS", C_DIM);
    ui_text_transparent(x_stat, p.y + 8, "STATE", C_DIM);
    ui_text_transparent(x_cpu, p.y + 8, "CPU", C_DIM);
    ui_text_transparent(x_mem, p.y + 8, "MEMORY", C_DIM);
    ui_text_transparent(x_disk, p.y + 8, "DISK WRITE", C_DIM);

    ui_hline(p.x + 8, p.y + 40, p.w - 16, C_BORDER);

    uint32_t heap_total = 0, heap_used = 0, heap_peak = 0;
    uint32_t allocs = 0, frees = 0, failed = 0;
    mem_stats(&heap_total, &heap_used, &heap_peak, &allocs, &frees, &failed);

    uint32_t rd = 0, wr = 0;
    blk_stats(&rd, &wr);
    (void)rd;

    uint32_t task_mem = task_total_used();
    uint32_t task_disk = task_total_disk_written();

    uint64_t disk_total_bytes = (uint64_t)wr * 512ull;
    uint64_t disk_task_bytes = (uint64_t)task_disk;

    int y = p.y + 52;

    for (int i = 0; i < TASK_MAX; i++) {
        struct Task *t = task_by_id(i);
        if (!t) continue;

        ui_rect row = { p.x + 8, y - 4, p.w - 16, 40 };
        if ((i & 1) == 0) {
            ui_round_fill(row, 8, C_MENU_BG);
        }

        char num[16];
        g_utoa((uint32_t)i, num);
        ui_text_transparent(x_pid, y, num, C_TEXT);

        gui_text_n(x_name, y, t->name[0] ? t->name : "(unnamed)", 12,
                   i == 0 ? C_ACCENT3 : C_TEXT);

        uint32_t state = (uint32_t)t->state;
        const char *sn = tm_state_name((int)state);
        ui_text_transparent(x_stat, y, sn,
                           (state == TASK_RUNNING) ? C_OK :
                           (state == TASK_DEAD) ? C_ERR : C_DIM);

        char pct[8];
        g_utoa(g_tm_proc_cpu[i] / 10u, pct);
        int pl = g_strlen(pct);
        pct[pl] = '%';
        pct[pl + 1] = '\0';
        ui_text_transparent(x_cpu, y, pct, C_TEXT);

        uint32_t mem_bytes = t->used;
        if (i == 0) {
            /* kernel 行聚合内核堆与 GUI 会话的占用 */
            mem_bytes = (heap_used > task_mem) ? (heap_used - task_mem) : 0;
        }
        char mtext[24];
        tm_fmt_bytes((uint64_t)mem_bytes, mtext, sizeof(mtext));
        ui_text_transparent(x_mem, y, mtext, C_DIM);

        uint64_t disk_bytes = (uint64_t)t->disk_written;
        if (i == 0) {
            disk_bytes = (disk_total_bytes > disk_task_bytes) ?
                         (disk_total_bytes - disk_task_bytes) : 0;
        }
        char dtext[24];
        tm_fmt_bytes(disk_bytes, dtext, sizeof(dtext));
        ui_text_transparent(x_disk, y, dtext, C_DIM);

        y += 44;
        if (y > p.y + p.h - 60) break;
    }

    ui_hline(p.x + 8, p.y + p.h - 84, p.w - 16, C_BORDER);
    gui_text_n(p.x + 16, p.y + p.h - 76,
               "PID 0 aggregates kernel, GUI, filesystem and swap.",
               (p.w - 32) / 16, C_DIM);
    gui_text_n(p.x + 16, p.y + p.h - 40,
               "Keys: 1 overview / 2 processes / 3 devices",
               (p.w - 32) / 16, C_DIM);
}

/* ---------- Devices ---------- */

static void tm_hex(uint32_t v, char *out, int digits) {
    static const char hex[] = "0123456789ABCDEF";
    if (digits < 1) digits = 1;
    if (digits > 8) digits = 8;
    for (int i = 0; i < digits; i++) {
        out[i] = hex[(v >> ((digits - 1 - i) * 4)) & 0xFu];
    }
    out[digits] = '\0';
}

static void gui_tm_render_devices(ui_rect p) {
    int col_w = (p.w - 12) / 2;
    int rx = p.x + col_w + 12;
    int card_h = 162;
    int gap = 10;

    char brand[64];
    tm_cpu_brand(brand, sizeof(brand));

    uint64_t ram = vm_total_ram();
    uint32_t frames_total = 0, frames_free = 0, resident = 0;
    vm_frame_stats(&frames_total, &frames_free, &resident);

    uint32_t heap_total = 0, heap_used = 0, heap_peak = 0;
    uint32_t allocs = 0, frees = 0, failed = 0;
    mem_stats(&heap_total, &heap_used, &heap_peak, &allocs, &frees, &failed);

    uint32_t rd = 0, wr = 0;
    blk_stats(&rd, &wr);

    char buf[96];
    char val[32];
    int bp;

    /* ---- Processor ---- */
    ui_rect c1 = { p.x, p.y, col_w, card_h };
    ui_round_panel(c1, 14, C_BORDER, C_PANEL);
    ui_text_transparent(c1.x + 18, c1.y + 10, "PROCESSOR", C_DIM);
    gui_text_n(c1.x + 18, c1.y + 42, brand, (c1.w - 36) / 16, C_TEXT);

    g_copy(buf, "logical cores ", sizeof(buf));
    bp = 14;
    g_utoa((uint32_t)smp_cpu_count(), val);
    g_copy(buf + bp, val, 16);
    bp += g_strlen(val);
    g_copy(buf + bp, "   online ", 12);
    bp += 10;
    g_utoa((uint32_t)smp_online_count(), val);
    g_copy(buf + bp, val, 16);
    gui_text_n(c1.x + 18, c1.y + 80, buf, (c1.w - 36) / 16, C_DIM);

    g_copy(buf, "BSP APIC ID ", sizeof(buf));
    bp = 12;
    g_utoa((uint32_t)smp_cpu_apic_id(0), val);
    g_copy(buf + bp, val, 16);
    bp += g_strlen(val);
    g_copy(buf + bp, "   LAPIC 0x", 14);
    bp += 11;
    tm_hex(smp_lapic_base(), val, 8);
    g_copy(buf + bp, val, 16);
    gui_text_n(c1.x + 18, c1.y + 112, buf, (c1.w - 36) / 16, C_DIM);

    /* ---- Memory ---- */
    ui_rect c2 = { p.x, p.y + card_h + gap, col_w, card_h };
    ui_round_panel(c2, 14, C_BORDER, C_PANEL);
    ui_text_transparent(c2.x + 18, c2.y + 10, "MEMORY", C_DIM);

    tm_fmt_bytes(ram, val, sizeof(val));
    g_copy(buf, "installed ", sizeof(buf));
    bp = 10;
    g_copy(buf + bp, val, 24);
    gui_text_n(c2.x + 18, c2.y + 44, buf, (c2.w - 36) / 16, C_TEXT);

    tm_fmt_bytes((uint64_t)frames_total * 4096ull, val, sizeof(val));
    g_copy(buf, "frame pool ", sizeof(buf));
    bp = 11;
    g_copy(buf + bp, val, 24);
    bp += g_strlen(val);
    g_copy(buf + bp, "   free ", 12);
    bp += 8;
    g_utoa(frames_free, val);
    g_copy(buf + bp, val, 16);
    bp += g_strlen(val);
    g_copy(buf + bp, " pages", 10);
    gui_text_n(c2.x + 18, c2.y + 78, buf, (c2.w - 36) / 16, C_DIM);

    tm_fmt_bytes((uint64_t)heap_used, val, sizeof(val));
    g_copy(buf, "kernel heap used ", sizeof(buf));
    bp = 17;
    g_copy(buf + bp, val, 24);
    bp += g_strlen(val);
    g_copy(buf + bp, " of ", 8);
    bp += 4;
    tm_fmt_bytes((uint64_t)heap_total, val, sizeof(val));
    g_copy(buf + bp, val, 24);
    gui_text_n(c2.x + 18, c2.y + 112, buf, (c2.w - 36) / 16, C_DIM);

    /* ---- Storage ---- */
    ui_rect c3 = { p.x, p.y + (card_h + gap) * 2, col_w, card_h };
    ui_round_panel(c3, 14, C_BORDER, C_PANEL);
    ui_text_transparent(c3.x + 18, c3.y + 10, "STORAGE", C_DIM);
    ui_text_transparent(c3.x + 18, c3.y + 44, "ATA PIO (IDE primary master)", C_TEXT);

    uint32_t sectors = blk_total_sectors();
    tm_fmt_bytes((uint64_t)sectors * 512ull, val, sizeof(val));
    g_copy(buf, "capacity ", sizeof(buf));
    bp = 9;
    g_copy(buf + bp, val, 24);
    bp += g_strlen(val);
    g_copy(buf + bp, "   ", 6);
    bp += 3;
    tm_utoa64((uint64_t)sectors, val, sizeof(val));
    g_copy(buf + bp, val, 16);
    bp += g_strlen(val);
    g_copy(buf + bp, " sectors", 10);
    gui_text_n(c3.x + 18, c3.y + 78, buf, (c3.w - 36) / 16, C_DIM);

    g_copy(buf, "reads ", sizeof(buf));
    bp = 6;
    tm_utoa64((uint64_t)rd, val, sizeof(val));
    g_copy(buf + bp, val, 16);
    bp += g_strlen(val);
    g_copy(buf + bp, "   writes ", 12);
    bp += 10;
    tm_utoa64((uint64_t)wr, val, sizeof(val));
    g_copy(buf + bp, val, 16);
    bp += g_strlen(val);
    g_copy(buf + bp, " sectors", 10);
    gui_text_n(c3.x + 18, c3.y + 112, buf, (c3.w - 36) / 16, C_DIM);

    /* ---- Display ---- */
    ui_rect c4 = { rx, p.y, col_w, card_h };
    ui_round_panel(c4, 14, C_BORDER, C_PANEL);
    ui_text_transparent(c4.x + 18, c4.y + 10, "DISPLAY", C_DIM);

    g_copy(buf, "VBE ", sizeof(buf));
    bp = 4;
    g_utoa((uint32_t)vbe_current.width, val);
    g_copy(buf + bp, val, 16);
    bp += g_strlen(val);
    g_copy(buf + bp, " x ", 4);
    bp += 3;
    g_utoa((uint32_t)vbe_current.height, val);
    g_copy(buf + bp, val, 16);
    bp += g_strlen(val);
    g_copy(buf + bp, " x ", 4);
    bp += 3;
    g_utoa((uint32_t)vbe_current.bpp, val);
    g_copy(buf + bp, val, 16);
    bp += g_strlen(val);
    g_copy(buf + bp, " bpp", 6);
    gui_text_n(c4.x + 18, c4.y + 44, buf, (c4.w - 36) / 16, C_TEXT);

    g_copy(buf, "framebuffer 0x", sizeof(buf));
    bp = 14;
    tm_hex(vbe_current.framebuffer, val, 8);
    g_copy(buf + bp, val, 16);
    gui_text_n(c4.x + 18, c4.y + 78, buf, (c4.w - 36) / 16, C_DIM);

    g_copy(buf, "pitch ", sizeof(buf));
    bp = 6;
    g_utoa((uint32_t)vbe_current.pitch, val);
    g_copy(buf + bp, val, 16);
    bp += g_strlen(val);
    g_copy(buf + bp, " bytes   terminal ", 20);
    bp += 18;
    g_utoa((uint32_t)tty_get_cols(), val);
    g_copy(buf + bp, val, 16);
    bp += g_strlen(val);
    g_copy(buf + bp, "x", 2);
    bp += 1;
    g_utoa((uint32_t)tty_get_rows(), val);
    g_copy(buf + bp, val, 16);
    gui_text_n(c4.x + 18, c4.y + 112, buf, (c4.w - 36) / 16, C_DIM);

    /* ---- Network ---- */
    struct NetInfo *ni = net_info();
    ui_rect c5 = { rx, p.y + card_h + gap, col_w, card_h };
    ui_round_panel(c5, 14, C_BORDER, C_PANEL);
    ui_text_transparent(c5.x + 18, c5.y + 10, "NETWORK", C_DIM);

    if (ni && ni->present) {
        g_copy(buf, "Intel E1000  ", sizeof(buf));
        bp = 13;
        tm_hex(ni->vendor_id, val, 4);
        g_copy(buf + bp, val, 8);
        bp += 4;
        g_copy(buf + bp, ":", 2);
        bp += 1;
        tm_hex(ni->device_id, val, 4);
        g_copy(buf + bp, val, 8);
        bp += 4;
        g_copy(buf + bp, "  pci ", 8);
        bp += 5;
        g_utoa((uint32_t)ni->bus, val);
        g_copy(buf + bp, val, 8);
        bp += g_strlen(val);
        g_copy(buf + bp, ":", 2);
        bp += 1;
        g_utoa((uint32_t)ni->slot, val);
        g_copy(buf + bp, val, 8);
        bp += g_strlen(val);
        g_copy(buf + bp, ".", 2);
        bp += 1;
        g_utoa((uint32_t)ni->func, val);
        g_copy(buf + bp, val, 8);
        gui_text_n(c5.x + 18, c5.y + 44, buf, (c5.w - 36) / 16, C_TEXT);

        char mac[18];
        net_format_mac(ni->mac, mac);
        g_copy(buf, "MAC ", sizeof(buf));
        bp = 4;
        g_copy(buf + bp, mac, 18);
        gui_text_n(c5.x + 18, c5.y + 78, buf, (c5.w - 36) / 16, C_DIM);

        char ip[16];
        net_format_ipv4(ni->ip, ip);
        g_copy(buf, "IPv4 ", sizeof(buf));
        bp = 5;
        g_copy(buf + bp, ip, 16);
        bp += g_strlen(ip);
        g_copy(buf + bp, net_ready() ? "   link up" : "   link down", 16);
        gui_text_n(c5.x + 18, c5.y + 112, buf, (c5.w - 36) / 16,
                   net_ready() ? C_OK : C_ERR);
    } else {
        ui_text_transparent(c5.x + 18, c5.y + 44, "No E1000 adapter detected", C_DIM);
    }

    /* ---- System ---- */
    ui_rect c6 = { rx, p.y + (card_h + gap) * 2, col_w, card_h };
    ui_round_panel(c6, 14, C_BORDER, C_PANEL);
    ui_text_transparent(c6.x + 18, c6.y + 10, "SYSTEM", C_DIM);
    ui_text_transparent(c6.x + 18, c6.y + 44, "SaylterOS v" SAYLTER_VERSION "  x86_64 long mode", C_TEXT);

    g_copy(buf, "SMP ", sizeof(buf));
    bp = 4;
    g_utoa((uint32_t)smp_online_count(), val);
    g_copy(buf + bp, val, 16);
    bp += g_strlen(val);
    g_copy(buf + bp, " online / ", 12);
    bp += 9;
    g_utoa((uint32_t)smp_cpu_count(), val);
    g_copy(buf + bp, val, 16);
    bp += g_strlen(val);
    g_copy(buf + bp, " total   boot ", 16);
    bp += 13;
    g_copy(buf + bp, system_cfg_boot_gui() ? "graphical" : "text", 12);
    gui_text_n(c6.x + 18, c6.y + 78, buf, (c6.w - 36) / 16, C_DIM);

    g_copy(buf, "swap etc\\pagefile.os  ", sizeof(buf));
    bp = 22;
    g_utoa(vm_swap_slots_used(), val);
    g_copy(buf + bp, val, 16);
    bp += g_strlen(val);
    g_copy(buf + bp, " / ", 5);
    bp += 3;
    g_utoa(vm_swap_slot_capacity(), val);
    g_copy(buf + bp, val, 16);
    bp += g_strlen(val);
    g_copy(buf + bp, " slots", 8);
    gui_text_n(c6.x + 18, c6.y + 112, buf, (c6.w - 36) / 16, C_DIM);
}

/* ---------- 入口 / 交互 ---------- */

static void gui_tm_render(const ui_theme *t, ui_rect c) {
    (void)t;

    if (gui_app_render(WIN_TASKMGR, c)) return;

    static const char *labels[TM_TAB_COUNT] = { "Overview", "Processes", "Devices" };

    for (int i = 0; i < TM_TAB_COUNT; i++) {
        ui_rect r = tm_tab_rect(c, i);
        int hover = g_point_in(&r, g_mx, g_my);
        uint32_t fill = (g_tm_tab == i) ? C_SEL : (hover ? C_HOVER : C_PANEL2);
        ui_round_panel(r, 10, (g_tm_tab == i) ? C_ACCENT : C_BORDER, fill);
        ui_text_transparent(r.x + 20, r.y + 6, labels[i],
                            (g_tm_tab == i) ? C_TEXT : C_DIM);
    }
    ui_hline(c.x, c.y + 52, c.w, C_BORDER);

    ui_rect page = { c.x, c.y + 64, c.w, c.h - 64 };
    if (g_tm_tab == TM_TAB_OVERVIEW) {
        gui_tm_render_overview(page);
    } else if (g_tm_tab == TM_TAB_PROCESSES) {
        gui_tm_render_processes(page);
    } else {
        gui_tm_render_devices(page);
    }
}

static void gui_tm_click(ui_rect c, int x, int y) {
    if (gui_app_active(WIN_TASKMGR)) {
        gui_app_click(WIN_TASKMGR, x - c.x, y - c.y, 1);
        return;
    }

    for (int i = 0; i < TM_TAB_COUNT; i++) {
        ui_rect r = tm_tab_rect(c, i);
        if (g_point_in(&r, x, y)) {
            g_tm_tab = i;
            return;
        }
    }
}

static void gui_tm_key(char key) {
    if (gui_app_active(WIN_TASKMGR)) {
        gui_app_key(WIN_TASKMGR, (int)(unsigned char)key);
        return;
    }

    if (key == '1') {
        g_tm_tab = TM_TAB_OVERVIEW;
    } else if (key == '2') {
        g_tm_tab = TM_TAB_PROCESSES;
    } else if (key == '3') {
        g_tm_tab = TM_TAB_DEVICES;
    } else if (key == '\t') {
        g_tm_tab = (g_tm_tab + 1) % TM_TAB_COUNT;
    }
}

/* ============================================================
 * 计算器
 * ------------------------------------------------------------
 * 全部使用 1/10000 为单位的 int64 定点数：
 *   - 不依赖浮点，不会因 -mno-sse 引入 libgcc 软浮点；
 *   - 乘除先做溢出判断，超出 ±1e12 进入错误态。
 * 除零（0/0 与 n/0）统一进入错误态，显示
 * "Cannot divide by zero"，任何数字/小数点按键先清除错误。
 * ============================================================ */

#define CALC_SCALE     10000ll
#define CALC_MAX_INT   1000000000000ll
#define CALC_INPUT_MAX 20

static char    g_calc_input[CALC_INPUT_MAX + 1] = "0";
static int64_t g_calc_acc = 0;
static int     g_calc_pending = 0;   /* 0 none, 1 +, 2 -, 3 *, 4 / */
static int     g_calc_fresh = 1;
static int     g_calc_error = 0;     /* 1 = divide by zero, 2 = overflow */

static int64_t calc_clamp(int64_t v) {
    int64_t limit = CALC_MAX_INT * CALC_SCALE;
    if (v > limit) return limit;
    if (v < -limit) return -limit;
    return v;
}

static int64_t calc_parse(const char *s) {
    int neg = 0;
    if (*s == '-') {
        neg = 1;
        s++;
    }

    int64_t ip = 0;
    int idigits = 0;
    while (*s >= '0' && *s <= '9') {
        if (idigits < 13) {
            ip = ip * 10 + (int64_t)(*s - '0');
        }
        idigits++;
        s++;
    }

    int64_t frac = 0;
    int64_t div = 1;
    if (*s == '.') {
        s++;
        for (int i = 0; i < 4 && *s >= '0' && *s <= '9'; i++, s++) {
            frac = frac * 10 + (int64_t)(*s - '0');
            div *= 10;
        }
    }

    int64_t v = ip * CALC_SCALE + frac * (CALC_SCALE / div);
    return neg ? -v : v;
}

static void calc_format(int64_t v, char *out, int cap) {
    /* 只要还能放下至少一个字符就继续写。
     * 这里曾经用 cap < 24 直接返回：调用方传入的是 19 字节的输入缓冲，
     * 于是格式化永远不执行，计算结果根本写不回显示屏。 */
    if (cap < 2) return;
    v = calc_clamp(v);

    int neg = 0;
    if (v < 0) {
        neg = 1;
        v = -v;
    }

    int64_t ip = v / CALC_SCALE;
    int64_t fr = v % CALC_SCALE;

    char tmp[24];
    int n = 0;
    if (ip == 0) tmp[n++] = '0';
    while (ip > 0) {
        tmp[n++] = (char)('0' + (int)(ip % 10));
        ip /= 10;
    }

    int p = 0;
    if (neg && p < cap - 1) out[p++] = '-';
    while (n > 0 && p < cap - 1) out[p++] = tmp[--n];

    if (fr != 0) {
        char f[4];
        f[0] = (char)('0' + (int)((fr / 1000) % 10));
        f[1] = (char)('0' + (int)((fr / 100) % 10));
        f[2] = (char)('0' + (int)((fr / 10) % 10));
        f[3] = (char)('0' + (int)(fr % 10));
        int last = 3;
        while (last > 0 && f[last] == '0') last--;
        if (p < cap - 2) out[p++] = '.';
        for (int i = 0; i <= last && p < cap - 1; i++) out[p++] = f[i];
    }
    out[p] = '\0';
}

static int64_t calc_mul(int64_t a, int64_t b, int *overflow) {
    if (a == 0 || b == 0) return 0;

    int64_t aa = (a < 0) ? -a : a;
    int64_t bb = (b < 0) ? -b : b;
    int64_t limit = CALC_MAX_INT * CALC_SCALE;

    /* 先判断 |a|*|b| 是否会越过 int64 安全范围 */
    if (bb != 0 && aa > limit / bb) {
        *overflow = 1;
        return limit;
    }
    return calc_clamp((a * b) / CALC_SCALE);
}

static int64_t calc_div(int64_t a, int64_t b) {
    return calc_clamp((a * CALC_SCALE) / b);
}

static void calc_reset(void) {
    g_calc_input[0] = '0';
    g_calc_input[1] = '\0';
    g_calc_acc = 0;
    g_calc_pending = 0;
    g_calc_fresh = 1;
    g_calc_error = 0;
}

/* 错误态下按数字/小数点：清掉旧结果，从新输入开始 */
static void calc_clear_error(void) {
    if (!g_calc_error) return;
    g_calc_error = 0;
    g_calc_input[0] = '0';
    g_calc_input[1] = '\0';
    g_calc_acc = 0;
    g_calc_pending = 0;
    g_calc_fresh = 1;
}

static void calc_apply(void) {
    int64_t cur = calc_parse(g_calc_input);
    int overflow = 0;

    if (g_calc_pending == 0) {
        g_calc_acc = cur;
        return;
    }

    if (g_calc_pending == 1) {
        g_calc_acc = calc_clamp(g_calc_acc + cur);
    } else if (g_calc_pending == 2) {
        g_calc_acc = calc_clamp(g_calc_acc - cur);
    } else if (g_calc_pending == 3) {
        g_calc_acc = calc_mul(g_calc_acc, cur, &overflow);
    } else if (g_calc_pending == 4) {
        if (cur == 0) {
            /* 0/0 与 n/0 走同一条路径：不产生任何结果，直接错误态 */
            g_calc_error = 1;
            g_calc_pending = 0;
            g_calc_fresh = 1;
            return;
        }
        g_calc_acc = calc_div(g_calc_acc, cur);
    }

    g_calc_pending = 0;
    if (overflow) {
        g_calc_error = 2;
        g_calc_fresh = 1;
        return;
    }

    calc_format(g_calc_acc, g_calc_input, CALC_INPUT_MAX + 1);
    g_calc_fresh = 1;
}

static void calc_digit(char c) {
    calc_clear_error();

    if (g_calc_fresh) {
        g_calc_input[0] = '\0';
        g_calc_fresh = 0;
    }

    int len = g_strlen(g_calc_input);
    if (len >= 13) return;

    if (len == 1 && g_calc_input[0] == '0') {
        g_calc_input[0] = c;
        g_calc_input[1] = '\0';
        return;
    }
    if (len == 2 && g_calc_input[0] == '-' && g_calc_input[1] == '0') {
        g_calc_input[1] = c;
        g_calc_input[2] = '\0';
        return;
    }

    g_calc_input[len] = c;
    g_calc_input[len + 1] = '\0';
}

static void calc_dot(void) {
    calc_clear_error();

    if (g_calc_fresh) {
        g_calc_input[0] = '0';
        g_calc_input[1] = '\0';
        g_calc_fresh = 0;
    }

    for (int i = 0; g_calc_input[i]; i++) {
        if (g_calc_input[i] == '.') return;
    }

    int len = g_strlen(g_calc_input);
    if (len >= CALC_INPUT_MAX) return;
    g_calc_input[len] = '.';
    g_calc_input[len + 1] = '\0';
}

static void calc_negate(void) {
    if (g_calc_error) return;
    if (g_strcmp(g_calc_input, "0") == 0) return;

    if (g_calc_input[0] == '-') {
        for (int i = 0; g_calc_input[i]; i++) {
            g_calc_input[i] = g_calc_input[i + 1];
        }
    } else {
        int len = g_strlen(g_calc_input);
        if (len + 1 >= CALC_INPUT_MAX) return;
        for (int i = len; i >= 0; i--) {
            g_calc_input[i + 1] = g_calc_input[i];
        }
        g_calc_input[0] = '-';
    }
    g_calc_fresh = 0;
}

static void calc_percent(void) {
    if (g_calc_error) return;
    int64_t v = calc_parse(g_calc_input);
    calc_format(v / 100, g_calc_input, CALC_INPUT_MAX + 1);
    g_calc_fresh = 0;
}

static void calc_backspace(void) {
    if (g_calc_error) return;

    if (g_calc_fresh) {
        g_calc_input[0] = '0';
        g_calc_input[1] = '\0';
        return;
    }

    int len = g_strlen(g_calc_input);
    if (len <= 1 || (len == 2 && g_calc_input[0] == '-')) {
        g_calc_input[0] = '0';
        g_calc_input[1] = '\0';
        g_calc_fresh = 1;
        return;
    }
    g_calc_input[len - 1] = '\0';
}

static void calc_operator(int op) {
    if (g_calc_error) return;

    /* 连续按运算符只替换待定运算符，不重复结算 */
    if (!g_calc_fresh || g_calc_pending == 0) {
        calc_apply();
        if (g_calc_error) return;
    }
    g_calc_pending = op;
    g_calc_fresh = 1;
}

static void calc_equals(void) {
    if (g_calc_error) return;
    calc_apply();
}

static ui_rect calc_key_rect(ui_rect c, int row, int col, int span) {
    int pad = 8;
    int gap = 8;
    int top = 110;

    int cell_w = (c.w - pad * 2 - gap * 3) / 4;
    int cell_h = (c.h - top - pad - gap * 4) / 5;
    if (cell_w < 24) cell_w = 24;
    if (cell_h < 28) cell_h = 28;

    ui_rect r;
    r.x = c.x + pad + col * (cell_w + gap);
    r.y = c.y + top + row * (cell_h + gap);
    r.w = cell_w * span + gap * (span - 1);
    r.h = cell_h;
    return r;
}

static const char *g_calc_labels[5][4] = {
    { "C", "+/-", "%", "/" },
    { "7", "8", "9", "*" },
    { "4", "5", "6", "-" },
    { "1", "2", "3", "+" },
    { "0", "", ".", "=" }
};

static void gui_calc_render(const ui_theme *t, ui_rect c) {
    (void)t;

    /* 已加载 SLYZ 计算器时由虚拟机绘制内容区；
     * 镜像缺失才走下面的内置实现。 */
    if (gui_app_render(WIN_CALC, c)) return;

    ui_rect disp = { c.x, c.y, c.w, 96 };
    ui_round_panel(disp, 12, C_BORDER, C_PANEL);

    /* 左上角显示待定运算：按下运算符后必须有可见反馈，
     * 否则用户会以为按键没反应（主显示区此时仍是当前输入）。 */
    if (!g_calc_error && g_calc_pending != 0) {
        char expr[32];
        int p = 0;
        calc_format(g_calc_acc, expr, (int)sizeof(expr));
        p = g_strlen(expr);
        if (p < (int)sizeof(expr) - 3) {
            expr[p++] = ' ';
            expr[p++] = (g_calc_pending == 1) ? '+' :
                        (g_calc_pending == 2) ? '-' :
                        (g_calc_pending == 3) ? '*' : '/';
            expr[p] = '\0';
        }
        gui_text_n(disp.x + 16, disp.y + 6, expr, (disp.w - 32) / 16, C_DIM);
    }

    if (g_calc_error) {
        const char *msg = (g_calc_error == 2) ? "Overflow" : "Cannot divide by zero";
        ui_text_transparent(disp.x + 16, disp.y + 32, msg, C_ERR);
    } else {
        int len = g_strlen(g_calc_input);
        int max_chars = (disp.w - 32) / 16;
        if (max_chars < 1) max_chars = 1;

        char shown[24];
        int start = 0;
        if (len > max_chars) start = len - max_chars;
        g_copy(shown, g_calc_input + start, (int)sizeof(shown));

        int w = g_strlen(shown) * 16;
        ui_text_transparent(disp.x + disp.w - 16 - w, disp.y + 32, shown, C_TEXT);
    }

    for (int row = 0; row < 5; row++) {
        for (int col = 0; col < 4; col++) {
            if (row == 4 && col == 1) continue;   /* 0 键横跨两列 */

            int span = (row == 4 && col == 0) ? 2 : 1;
            const char *label = g_calc_labels[row][col];
            if (label[0] == '\0') continue;

            ui_rect r = calc_key_rect(c, row, col, span);
            int hover = g_point_in(&r, g_mx, g_my);

            uint32_t fill = C_PANEL2;
            uint32_t fg = C_TEXT;
            uint32_t border = hover ? C_ACCENT : C_BORDER;

            int is_pending = (label[1] == '\0') &&
                             ((g_calc_pending == 1 && label[0] == '+') ||
                              (g_calc_pending == 2 && label[0] == '-') ||
                              (g_calc_pending == 3 && label[0] == '*') ||
                              (g_calc_pending == 4 && label[0] == '/'));

            if (g_strcmp(label, "=") == 0) {
                fill = C_ACCENT;
                border = C_ACCENT3;
            } else if (g_strcmp(label, "C") == 0) {
                fill = C_HOVER;
                border = hover ? C_ERR : C_ERR;
                fg = C_ERR;
            } else if (is_pending) {
                fill = C_ACCENT2;
                border = C_ACCENT3;
            } else if (g_strcmp(label, "+/-") == 0 || g_strcmp(label, "%") == 0 ||
                       g_strcmp(label, "/") == 0 || g_strcmp(label, "*") == 0 ||
                       g_strcmp(label, "-") == 0 || g_strcmp(label, "+") == 0) {
                fill = hover ? C_ACCENT2 : C_PANEL3;
            } else if (hover) {
                fill = C_SEL;
            }

            ui_round_panel(r, 10, border, fill);
            gui_text_center(label, r.x + r.w / 2, r.y + (r.h - 32) / 2, fg);
        }
    }
}

static void gui_calc_click(ui_rect c, int x, int y) {
    if (gui_app_active(WIN_CALC)) {
        gui_app_click(WIN_CALC, x - c.x, y - c.y, 1);
        return;
    }

    for (int row = 0; row < 5; row++) {
        for (int col = 0; col < 4; col++) {
            if (row == 4 && col == 1) continue;

            int span = (row == 4 && col == 0) ? 2 : 1;
            const char *label = g_calc_labels[row][col];
            if (label[0] == '\0') continue;

            ui_rect r = calc_key_rect(c, row, col, span);
            if (!g_point_in(&r, x, y)) continue;

            if (label[0] >= '0' && label[0] <= '9' && label[1] == '\0') {
                calc_digit(label[0]);
            } else if (label[0] == '.') {
                calc_dot();
            } else if (label[0] == '=') {
                calc_equals();
            } else if (label[0] == '%') {
                calc_percent();
            } else if (label[0] == 'C') {
                calc_reset();
            } else if (g_strcmp(label, "+/-") == 0) {
                calc_negate();
            } else if (label[0] == '/') {
                calc_operator(4);
            } else if (label[0] == '*') {
                calc_operator(3);
            } else if (label[0] == '-') {
                calc_operator(2);
            } else if (label[0] == '+') {
                calc_operator(1);
            }
            return;
        }
    }
}

static void gui_calc_key(char key) {
    if (gui_app_active(WIN_CALC)) {
        gui_app_key(WIN_CALC, (int)(unsigned char)key);
        return;
    }

    /* 错误态：C 直接复位；数字/小数点清错误后继续；其它键先清错误 */
    if (g_calc_error) {
        if (key == 'c' || key == 'C') {
            calc_reset();
            return;
        }
        if ((key >= '0' && key <= '9') || key == '.') {
            calc_clear_error();
        } else {
            return;
        }
    }

    if (key >= '0' && key <= '9') {
        calc_digit(key);
    } else if (key == '.') {
        calc_dot();
    } else if (key == '+') {
        calc_operator(1);
    } else if (key == '-') {
        calc_operator(2);
    } else if (key == '*') {
        calc_operator(3);
    } else if (key == '/') {
        calc_operator(4);
    } else if (key == '=' || key == '\r' || key == '\n') {
        calc_equals();
    } else if (key == 'c' || key == 'C') {
        calc_reset();
    } else if (key == '%') {
        calc_percent();
    } else if (key == 'n' || key == 'N') {
        calc_negate();
    } else if (key == '\b' || key == 127) {
        calc_backspace();
    }
}



/* ============================================================
 * 终端应用
 * ------------------------------------------------------------
 * 与 TTY 同源的体验：同一套 shell 命令、同一个提示符、同样的
 * 字符网格语义；区别只是渲染目标是窗口内容区而不是整屏 LFB。
 * 输出通过 tty_set_output_hook 截获，命令执行期间不触碰 LFB，
 * 因此不会把桌面画花，也不需要 TTY 的保留区/滚动区机制。
 * ============================================================ */

#define GUI_TERM_COLS  76
#define GUI_TERM_ROWS  220
/* 双宽字符的续格：由头格一并绘制，本身不出墨 */
#define TERM_CONT      0xFFFFu
#define GUI_TERM_HIST  16
#define GUI_TERM_INPUT 192

/* 字符属性：0 普通 1 提示符 2 错误 3 暗淡 4 成功 */
static uint16_t g_term_ch[GUI_TERM_ROWS][GUI_TERM_COLS];
static uint8_t g_term_attr[GUI_TERM_ROWS][GUI_TERM_COLS];
static int     g_term_row = 0;
static int     g_term_col = 0;
static int     g_term_scroll = 0;
static int     g_term_vis_rows = 0;
static int     g_term_cols = 54;   /* 可见列数，由渲染时按窗口宽度更新 */

static char g_term_in[GUI_TERM_INPUT];
static int  g_term_len = 0;
static int  g_term_cur = 0;
static int  g_term_in_row = 0;
static int  g_term_in_col = 0;

static char g_term_hist[GUI_TERM_HIST][GUI_TERM_INPUT];
static int  g_term_hist_count = 0;
static int  g_term_hist_pos = 0;

static int  g_term_ready = 0;

static void term_scroll_up(void) {
    for (int r = 1; r < GUI_TERM_ROWS; r++) {
        for (int c = 0; c < GUI_TERM_COLS; c++) {
            g_term_ch[r - 1][c] = g_term_ch[r][c];
            g_term_attr[r - 1][c] = g_term_attr[r][c];
        }
    }
    for (int c = 0; c < GUI_TERM_COLS; c++) {
        g_term_ch[GUI_TERM_ROWS - 1][c] = ' ';
        g_term_attr[GUI_TERM_ROWS - 1][c] = 0;
    }
    if (g_term_row > 0) g_term_row--;
}

static void term_clear(void) {
    for (int r = 0; r < GUI_TERM_ROWS; r++) {
        for (int c = 0; c < GUI_TERM_COLS; c++) {
            g_term_ch[r][c] = ' ';
            g_term_attr[r][c] = 0;
        }
    }
    g_term_row = 0;
    g_term_col = 0;
    g_term_scroll = 0;
    g_term_len = 0;
    g_term_cur = 0;
    g_term_in[0] = '\0';
}

static void term_newline(void) {
    g_term_col = 0;
    g_term_row++;
    if (g_term_row >= GUI_TERM_ROWS) {
        term_scroll_up();
        g_term_row = GUI_TERM_ROWS - 1;
    }
}

/* 终端输出是 UTF-8 字节流（printk hook），解码状态必须跨字节保持 */
static uint32_t g_term_u8_acc;
static uint32_t g_term_u8_min;
static int      g_term_u8_need;

/* 输出一个已解码码位：宽字符占两格，第二格标 TERM_CONT */
static void term_put_cp(uint32_t cp, int attr) {
    int w = utf32_width(cp);
    if (w == 0) return;

    if (g_term_col + w > g_term_cols) term_newline();

    if (g_term_row < GUI_TERM_ROWS && g_term_col < GUI_TERM_COLS) {
        g_term_ch[g_term_row][g_term_col] = (uint16_t)cp;
        g_term_attr[g_term_row][g_term_col] = (uint8_t)attr;
        if (w == 2 && g_term_col + 1 < GUI_TERM_COLS) {
            g_term_ch[g_term_row][g_term_col + 1] = TERM_CONT;
            g_term_attr[g_term_row][g_term_col + 1] = (uint8_t)attr;
        }
    }
    g_term_col += w;
}

static void term_put(char c, int attr) {
    uint8_t b = (uint8_t)c;

    if (g_term_u8_need > 0) {
        if ((b & 0xC0u) != 0x80u) {
            g_term_u8_need = 0;
            g_term_u8_acc = 0;
            term_put_cp(0xFFFD, attr);
        } else {
            g_term_u8_acc = (g_term_u8_acc << 6) | (uint32_t)(b & 0x3Fu);
            g_term_u8_need--;
            if (g_term_u8_need == 0) {
                uint32_t cp = g_term_u8_acc;
                g_term_u8_acc = 0;
                if (cp < g_term_u8_min || cp > 0x10FFFFu ||
                    (cp >= 0xD800u && cp <= 0xDFFFu)) {
                    cp = 0xFFFD;
                }
                term_put_cp(cp, attr);
                return;
            }
            return;
        }
    }

    if (b == '\n') {
        term_newline();
        return;
    }
    if (b == '\r') {
        g_term_col = 0;
        return;
    }
    if (b == '\t') {
        int next = (g_term_col + 8) & ~7;
        while (g_term_col < next && g_term_col < g_term_cols) {
            g_term_ch[g_term_row][g_term_col] = ' ';
            g_term_attr[g_term_row][g_term_col] = (uint8_t)attr;
            g_term_col++;
        }
        if (g_term_col >= g_term_cols) term_newline();
        return;
    }

    if (b < 0x80u) {
        if (b < 32u) return;
        term_put_cp(b, attr);
        return;
    }

    if ((b & 0xE0u) == 0xC0u) {
        g_term_u8_acc = (uint32_t)(b & 0x1Fu);
        g_term_u8_min = 0x80u;
        g_term_u8_need = 1;
        return;
    }
    if ((b & 0xF0u) == 0xE0u) {
        g_term_u8_acc = (uint32_t)(b & 0x0Fu);
        g_term_u8_min = 0x800u;
        g_term_u8_need = 2;
        return;
    }
    if ((b & 0xF8u) == 0xF0u) {
        g_term_u8_acc = (uint32_t)(b & 0x07u);
        g_term_u8_min = 0x10000u;
        g_term_u8_need = 3;
        return;
    }

    term_put_cp(0xFFFD, attr);
}

static void term_print(const char *s, int attr) {
    for (int i = 0; s[i]; i++) term_put(s[i], attr);
}

static void term_sink(const char *s, int len) {
    for (int i = 0; i < len; i++) term_put(s[i], 0);
}

static void term_prompt(void) {
    term_print(shell_prompt_text(), 1);
    term_put(' ', 1);

    /* 提示符本身可能比可见宽度还长（深目录），先换行再记输入起点 */
    if (g_term_col >= g_term_cols) {
        term_newline();
    }

    g_term_in_row = g_term_row;
    g_term_in_col = g_term_col;
}

/* 输入变化后只改这一行：清掉提示符之后的旧内容再写新内容。
 * 中文按双格写入，光标列按显示列累加。 */
static void term_rewrite_input(void) {
    if (g_term_in_row >= GUI_TERM_ROWS) return;

    for (int c = g_term_in_col; c < GUI_TERM_COLS; c++) {
        g_term_ch[g_term_in_row][c] = ' ';
        g_term_attr[g_term_in_row][c] = 0;
    }

    int col = 0;
    int cur_col = 0;
    int i = 0;
    while (g_term_in[i]) {
        uint32_t cp = 0;
        int used = utf8_decode((const uint8_t *)g_term_in + i, 4, &cp);
        if (used <= 0) break;
        int w = utf32_width(cp);
        if (w == 0) { i += used; continue; }

        int screen = g_term_in_col + col;
        if (screen + w > GUI_TERM_COLS) break;

        if (i <= g_term_cur) cur_col = col;

        g_term_ch[g_term_in_row][screen] = (uint16_t)cp;
        g_term_attr[g_term_in_row][screen] = 0;
        if (w == 2) {
            g_term_ch[g_term_in_row][screen + 1] = TERM_CONT;
            g_term_attr[g_term_in_row][screen + 1] = 0;
        }
        col += w;
        i += used;
    }
    if (g_term_cur >= g_term_len) cur_col = col;

    g_term_row = g_term_in_row;
    g_term_col = g_term_in_col + cur_col;
    if (g_term_col >= g_term_cols) g_term_col = g_term_cols - 1;
}

/* 插入一段 UTF-8 文本（输入法上屏） */
static void term_insert_utf8(const char *text) {
    int n = 0;
    while (text[n]) n++;
    if (n <= 0) return;
    if (g_term_len + n >= GUI_TERM_INPUT) return;

    for (int i = g_term_len; i >= g_term_cur; i--) {
        g_term_in[i + n] = g_term_in[i];
    }
    for (int i = 0; i < n; i++) {
        g_term_in[g_term_cur + i] = text[i];
    }
    g_term_len += n;
    g_term_cur += n;
    term_rewrite_input();
}

/* ============================================================
 * 终端内置编辑器（nano 等价物）
 * ------------------------------------------------------------
 * 和 TTY 的 editor_run 行为一致：全屏字符界面、Ctrl+S 保存、
 * Ctrl+X 退出、方向键移动、退格/Delete、Home/End。
 * 区别只是渲染目标是终端窗口的内容区，而不是整屏 LFB——
 * 因此在图形会话里不会破坏桌面，也不阻塞鼠标。
 * ============================================================ */

#define TE_MAX 65536

static char g_te_buf[TE_MAX];
static int  g_te_len = 0;
static int  g_te_cursor = 0;
static int  g_te_top = 0;
static int  g_te_hscroll = 0;
static int  g_te_dirty = 0;
static int  g_te_active = 0;
static int  g_te_confirm = 0;
static int  g_te_rows = 14;      /* 可见文本行数，渲染时按窗口高度更新 */
static char g_te_path[256];
static char g_te_msg[96];
static uint32_t g_te_msg_until = 0;

static void te_set_msg(const char *m, uint32_t ms) {
    g_copy(g_te_msg, m, (int)sizeof(g_te_msg));
    g_te_msg_until = net_now_ms() + ms;
}

static int te_line_start(int line) {
    if (line <= 0) return 0;

    int idx = 0;
    int cur = 0;
    while (idx < g_te_len && cur < line) {
        if (g_te_buf[idx] == '\n') cur++;
        idx++;
    }
    return idx;
}

static int te_line_count(void) {
    int n = 1;
    for (int i = 0; i < g_te_len; i++) {
        if (g_te_buf[i] == '\n') n++;
    }
    return n;
}

static int te_line_of_cursor(void) {
    int n = 0;
    for (int i = 0; i < g_te_cursor && i < g_te_len; i++) {
        if (g_te_buf[i] == '\n') n++;
    }
    return n;
}

static int te_col_of_cursor(void) {
    int start = te_line_start(te_line_of_cursor());
    return g_te_cursor - start;
}

static void te_insert_char(char ch) {
    if (g_te_len >= TE_MAX - 1) {
        te_set_msg("Buffer full", 2000);
        return;
    }
    for (int i = g_te_len; i > g_te_cursor; i--) {
        g_te_buf[i] = g_te_buf[i - 1];
    }
    g_te_buf[g_te_cursor] = ch;
    g_te_len++;
    g_te_cursor++;
    g_te_dirty = 1;
}

static void te_delete_at(int idx) {
    if (idx < 0 || idx >= g_te_len) return;
    for (int i = idx; i < g_te_len - 1; i++) {
        g_te_buf[i] = g_te_buf[i + 1];
    }
    g_te_len--;
    g_te_dirty = 1;
}

static void te_move_vertical(int delta) {
    int line = te_line_of_cursor();
    int col = te_col_of_cursor();
    int total = te_line_count();
    int target = line + delta;

    if (target < 0) target = 0;
    if (target >= total) target = total - 1;

    int start = te_line_start(target);
    int end = start;
    while (end < g_te_len && g_te_buf[end] != '\n') end++;

    int maxcol = end - start;
    if (col > maxcol) col = maxcol;

    g_te_cursor = start + col;
}

static int te_open(const char *path) {
    g_copy(g_te_path, path, (int)sizeof(g_te_path));
    g_te_len = 0;
    g_te_cursor = 0;
    g_te_top = 0;
    g_te_hscroll = 0;
    g_te_dirty = 0;
    g_te_confirm = 0;
    g_te_msg[0] = '\0';

    void *fh = slyzfs_open(path, "r");
    if (fh) {
        while (g_te_len < TE_MAX - 1) {
            int n = slyzfs_read(fh, (uint8_t *)g_te_buf + g_te_len,
                                TE_MAX - 1 - g_te_len);
            if (n <= 0) break;
            g_te_len += n;
        }
        slyzfs_close(fh);
        te_set_msg("Loaded", 1600);
    } else {
        te_set_msg("New file - Ctrl+S to save", 3000);
    }

    g_te_active = 1;
    return 1;
}

static int te_save(void) {
    if (!g_te_path[0]) {
        te_set_msg("No file name", 2500);
        return 0;
    }

    void *fh = slyzfs_open(g_te_path, "w");
    if (!fh) {
        te_set_msg("Cannot open for writing", 3000);
        return 0;
    }

    int total = 0;
    while (total < g_te_len) {
        int n = slyzfs_write(fh, (const uint8_t *)g_te_buf + total,
                             g_te_len - total);
        if (n <= 0) break;
        total += n;
    }
    slyzfs_close(fh);

    if (total != g_te_len) {
        te_set_msg("Write failed (disk full?)", 3000);
        return 0;
    }

    g_te_dirty = 0;
    te_set_msg("Saved", 2000);
    return 1;
}

static void te_close(void) {
    g_te_active = 0;
    g_te_confirm = 0;
    g_term_scroll = 0;
    term_prompt();
}

static void te_render(ui_rect c) {
    ui_round_fill(c, 10, C_BG);

    int cols = (c.w - 24) / 16;
    if (cols < 24) cols = 24;

    int text_cols = cols - 5;
    if (text_cols < 10) text_cols = 10;

    /* 标题行 */
    char head[160];
    int p = 0;
    for (int i = 0; g_te_path[i] && p < 100; i++) head[p++] = g_te_path[i];
    if (g_te_dirty) {
        g_copy(head + p, "   [modified]", 16);
        p += 13;
    }
    head[p] = '\0';
    gui_text_n(c.x + 12, c.y + 2, head, cols - 1,
               g_te_dirty ? C_WARN : C_TEXT);

    /* 文本区行数 */
    int rows = (c.h - 76) / 32;
    if (rows < 1) rows = 1;
    g_te_rows = rows;

    int cur_line = te_line_of_cursor();
    int cur_col = te_col_of_cursor();

    /* 垂直滚动跟随光标 */
    if (cur_line < g_te_top) g_te_top = cur_line;
    if (cur_line >= g_te_top + rows) g_te_top = cur_line - rows + 1;
    if (g_te_top < 0) g_te_top = 0;

    /* 水平滚动跟随光标 */
    if (cur_col < g_te_hscroll) g_te_hscroll = cur_col;
    if (cur_col >= g_te_hscroll + text_cols) {
        g_te_hscroll = cur_col - text_cols + 1;
    }
    if (g_te_hscroll < 0) g_te_hscroll = 0;

    int total_lines = te_line_count();

    for (int r = 0; r < rows; r++) {
        int line = g_te_top + r;
        if (line >= total_lines) break;

        int y = c.y + 40 + r * 32;

        /* 行号：4 位右对齐 */
        char num[8];
        int n = g_utoa((uint32_t)(line + 1), num);
        for (int k = 0; k < 4; k++) {
            char one[2];
            one[0] = (k < 4 - n) ? ' ' : num[k - (4 - n)];
            one[1] = '\0';
            if (one[0] != ' ') {
                ui_text_transparent(c.x + 12 + k * 16, y, one, C_DIM);
            }
        }

        int start = te_line_start(line);
        int end = start;
        while (end < g_te_len && g_te_buf[end] != '\n') end++;

        int base_x = c.x + 12 + 5 * 16;
        for (int k = 0; k < text_cols; k++) {
            int idx = start + g_te_hscroll + k;
            if (idx >= end) break;

            char one[2];
            one[0] = g_te_buf[idx];
            one[1] = '\0';
            if (one[0] == '\t') continue;
            ui_text_transparent(base_x + k * 16, y, one, C_TEXT);
        }
    }

    /* 光标 */
    int crow = cur_line - g_te_top;
    int ccol = cur_col - g_te_hscroll;
    if (crow >= 0 && crow < rows && ccol >= 0 && ccol < text_cols &&
        ((net_now_ms() / 500u) & 1u) == 0) {
        int cx = c.x + 12 + 5 * 16 + ccol * 16;
        int cy = c.y + 40 + crow * 32;
        vbe_fill_rect((uint16_t)cx, (uint16_t)cy, 2, 28, C_ACCENT3);
    }

    /* 底部状态行 */
    int sy = c.y + c.h - 34;
    ui_hline(c.x + 12, sy - 6, c.w - 24, C_BORDER);

    if (g_te_confirm) {
        gui_text_n(c.x + 12, sy,
                   "Unsaved changes. Ctrl+X again to discard, Esc to cancel.",
                   cols - 1, C_ERR);
    } else if (g_te_msg[0] && net_now_ms() <= g_te_msg_until) {
        gui_text_n(c.x + 12, sy, g_te_msg, cols - 1, C_OK);
    } else {
        char status[128];
        int q = 0;
        g_copy(status, "Ln ", 6); q = 3;
        q += g_utoa((uint32_t)(cur_line + 1), status + q);
        g_copy(status + q, " Col ", 8); q += 5;
        q += g_utoa((uint32_t)(cur_col + 1), status + q);
        g_copy(status + q, "   Ctrl+S save   Ctrl+X exit", 40);
        gui_text_n(c.x + 12, sy, status, cols - 1, C_DIM);
    }
}

static void te_key(char key) {
    if (g_te_confirm) {
        if (key == 'y' || key == 'Y' || key == 24) {
            te_close();
            return;
        }
        if (key == 'n' || key == 'N' || key == 27 || key == 3) {
            g_te_confirm = 0;
            te_set_msg("Cancelled", 1600);
        }
        return;
    }

    if (key == 24) {                     /* Ctrl+X */
        if (g_te_dirty) {
            g_te_confirm = 1;
        } else {
            te_close();
        }
        return;
    }
    if (key == 19) {                     /* Ctrl+S */
        te_save();
        return;
    }
    if (key == 3) {                      /* Ctrl+C */
        te_set_msg("^C (file unchanged on disk)", 1800);
        return;
    }

    if (key == (char)0xF1) {             /* Left */
        if (g_te_cursor > 0) g_te_cursor--;
        return;
    }
    if (key == (char)0xF2) {             /* Right */
        if (g_te_cursor < g_te_len) g_te_cursor++;
        return;
    }
    if (key == (char)0xF6) {             /* Up */
        te_move_vertical(-1);
        return;
    }
    if (key == (char)0xF7) {             /* Down */
        te_move_vertical(1);
        return;
    }
    if (key == (char)0xF3) {             /* Home */
        g_te_cursor = te_line_start(te_line_of_cursor());
        return;
    }
    if (key == (char)0xF4) {             /* End */
        int line = te_line_of_cursor();
        int start = te_line_start(line);
        int end = start;
        while (end < g_te_len && g_te_buf[end] != '\n') end++;
        g_te_cursor = end;
        return;
    }
    if (key == (char)0xF8) {             /* PgUp */
        int line = te_line_of_cursor();
        int target = line - g_te_rows;
        if (target < 0) target = 0;
        g_te_cursor = te_line_start(target);
        return;
    }
    if (key == (char)0xF9) {             /* PgDn */
        int line = te_line_of_cursor();
        int total = te_line_count();
        int target = line + g_te_rows;
        if (target >= total) target = total - 1;
        g_te_cursor = te_line_start(target);
        return;
    }
    if (key == (char)0xF5) {             /* Delete */
        te_delete_at(g_te_cursor);
        return;
    }
    if (key == (char)0xF0) {             /* Insert：不需要特殊处理 */
        return;
    }

    if (key == '\r' || key == '\n') {
        te_insert_char('\n');
        return;
    }
    if (key == '\b' || key == 127) {
        if (g_te_cursor > 0) {
            g_te_cursor--;
            te_delete_at(g_te_cursor);
        }
        return;
    }
    if ((unsigned char)key >= 32 && (unsigned char)key < 127) {
        te_insert_char(key);
        return;
    }
}

/* ============================================================
 * GUI 模态输入
 * ------------------------------------------------------------
 * GUI 终端里没有 TTY 键盘：passwd / su / rm 确认 / ask 如果继续走
 * kb_read_char 会永久阻塞整个图形循环，用户只能"回到终端"再执行。
 * 这里提供键盘驱动的模态框；回调只在执行 GUI 终端命令期间注册。
 * ============================================================ */
static int  g_modal_kind;          /* 0=无 1=文本 2=密码 3=确认 */
static char g_modal_title[96];
static char g_modal_buf[80];
static int  g_modal_len;
static int  g_modal_mask;
static int  g_modal_result;

void gui_modal_render(void) {
    if (!g_modal_kind) return;

    int cw = 560;
    int ch = 200;
    ui_rect c = { (gW - cw) / 2, (gH - ch) / 2, cw, ch };
    ui_shadow(c, 20, 12);
    ui_round_panel(c, 16, C_BORDER, C_PANEL);
    gui_text_center(g_modal_title, c.x + c.w / 2, c.y + 26, C_TEXT);

    ui_rect box = { c.x + 28, c.y + 74, c.w - 56, 54 };
    ui_round_panel(box, 10, C_ACCENT, C_PANEL2);

    if (g_modal_kind == 3 || g_modal_kind == 4) {
        gui_text_center(g_modal_kind == 4
                            ? "Enter / Y = restart     Esc / N = close"
                            : "Enter / Y = yes     Esc / N = no",
                        c.x + c.w / 2, box.y + 12, C_TEXT);
        gui_text_center(g_modal_kind == 4
                            ? "The rest of the system keeps running"
                            : "This action cannot be undone",
                        c.x + c.w / 2, c.y + 146, C_DIM);
        return;
    }

    char shown[sizeof(g_modal_buf)];
    int n = g_modal_len;
    for (int i = 0; i < n; i++) shown[i] = g_modal_mask ? '*' : g_modal_buf[i];
    shown[n] = '\0';
    ui_text_transparent(box.x + 12, box.y + 10, shown, C_TEXT);
    vbe_fill_rect((uint16_t)(box.x + 12 + n * 16), (uint16_t)(box.y + 12),
                  2, 30, C_ACCENT);
    gui_text_center("Enter = confirm     Esc = cancel",
                    c.x + c.w / 2, c.y + 146, C_DIM);
}

static int gui_modal_run(int kind, const char *title, int mask,
                         char *out, int cap) {
    g_modal_kind = kind;
    g_copy(g_modal_title, (title && *title) ? title : "Input",
           (int)sizeof(g_modal_title));
    g_modal_len = 0;
    g_modal_buf[0] = '\0';
    g_modal_mask = mask;
    g_modal_result = 0;
    dirty_all();

    /* 8042 只有一个字节的输出缓冲：整帧渲染期间键盘字节会被丢掉。
     * 因此只在内容变化时重绘，其余时间紧循环读键。 */
    int need_render = 1;
    for (;;) {
        if (need_render) {
            gui_present_all();
            need_render = 0;
        }
        char key = gui_kb_read();
        if (key == 0) {
            /* 8042 只有一个输出缓冲：鼠标包滞留会让键盘字节永远读不到。
             * 主循环靠 gui_mouse_update 消费 AUX 字节，模态循环也必须做。 */
            gui_mouse_update();
            gui_delay_ms(4);
            continue;
        }
        need_render = 1;
        if (key == 27 || key == 3) {           /* Esc / Ctrl+C */
            g_modal_result = 0;
            break;
        }
        if (kind == 3 || kind == 4) {
            if (key == 'y' || key == 'Y' || key == '\r' || key == '\n') {
                g_modal_result = 1;
                break;
            }
            if (key == 'n' || key == 'N') {
                g_modal_result = 0;
                break;
            }
            continue;
        }
        if (key == '\r' || key == '\n') {
            g_modal_result = 1;
            break;
        }
        if (key == '\b' || key == 127) {
            if (g_modal_len > 0) g_modal_len--;
            continue;
        }
        if ((unsigned char)key >= 32 && (unsigned char)key < 127 &&
            g_modal_len < (int)sizeof(g_modal_buf) - 1) {
            g_modal_buf[g_modal_len++] = key;
        }
    }

    g_modal_buf[g_modal_len] = '\0';
    g_modal_kind = 0;
    if (out && cap > 0 && kind != 3) {
        int n = g_modal_len < cap - 1 ? g_modal_len : cap - 1;
        for (int i = 0; i < n; i++) out[i] = g_modal_buf[i];
        out[n] = '\0';
    }
    dirty_all();
    return g_modal_result;
}

static int gui_prompt_password_cb(const char *prompt, char *out, int cap) {
    return gui_modal_run(2, (prompt && *prompt) ? prompt : "Password",
                         1, out, cap);
}

static int gui_prompt_confirm_cb(const char *prompt) {
    return gui_modal_run(3, (prompt && *prompt) ? prompt : "Are you sure?",
                         0, 0, 0);
}

/* 进程崩溃弹窗：Enter/Y = 重启应用，Esc/N = 关闭窗口。
 * 详细信息（RIP/CR2/向量）已经由 process.c 打到终端与串口。 */
static int gui_process_crash_cb(const struct ProcessCrash *crash) {
    char title[96];
    int p = 0;
    const char *pre = "App '";
    while (*pre && p < (int)sizeof(title) - 1) title[p++] = *pre++;

    const char *name = (crash && crash->name[0]) ? crash->name : "unknown";
    for (int i = 0; name[i] && i < 24 && p < (int)sizeof(title) - 1; i++) {
        title[p++] = name[i];
    }
    const char *post = "' crashed. Restart?";
    while (*post && p < (int)sizeof(title) - 1) title[p++] = *post++;
    title[p] = '\0';

    return gui_modal_run(4, title, 0, 0, 0);
}

/* GUI 终端里必须由图形层接管的命令：
 *   - reboot/poweroff/logout 走桌面会话的统一退出路径；
 *   - gui 会递归进入图形会话，必须拦；
 *   - clear/exit 直接操作终端自身。
 * 其余命令全部交给 shell；交互式命令通过上面的模态框取输入，
 * 不再要求用户回到 TTY。 */
static int term_blocked(const char *cmd) {
    return g_strcmp(cmd, "gui") == 0;
}

static void term_execute(void) {
    term_newline();

    if (g_term_len == 0) {
        term_prompt();
        return;
    }

    char line[GUI_TERM_INPUT];
    g_copy(line, g_term_in, (int)sizeof(line));

    if (g_term_hist_count < GUI_TERM_HIST) {
        g_copy(g_term_hist[g_term_hist_count], line, GUI_TERM_INPUT);
        g_term_hist_count++;
    } else {
        for (int i = 1; i < GUI_TERM_HIST; i++) {
            g_copy(g_term_hist[i - 1], g_term_hist[i], GUI_TERM_INPUT);
        }
        g_copy(g_term_hist[GUI_TERM_HIST - 1], line, GUI_TERM_INPUT);
    }
    g_term_hist_pos = g_term_hist_count;

    g_term_len = 0;
    g_term_cur = 0;
    g_term_in[0] = '\0';

    char word[32];
    int wi = 0;
    const char *p = line;
    while (*p == ' ' || *p == '\t') p++;
    while (*p && *p != ' ' && *p != '\t' && wi < (int)sizeof(word) - 1) {
        word[wi++] = *p++;
    }
    word[wi] = '\0';

    if (g_strcmp(word, "clear") == 0 || g_strcmp(word, "cls") == 0) {
        term_clear();
        term_prompt();
        return;
    }
    if (g_strcmp(word, "exit") == 0 || g_strcmp(word, "quit") == 0) {
        win_close(WIN_TERM);
        return;
    }
    if (g_strcmp(word, "logout") == 0) {
        term_print("Logging out...", 3);
        term_newline();
        g_pending_action = ACT_LOGOUT;
        return;
    }
    if (g_strcmp(word, "reboot") == 0) {
        term_print("Rebooting...", 3);
        term_newline();
        g_pending_action = ACT_REBOOT;
        return;
    }
    if (g_strcmp(word, "poweroff") == 0 || g_strcmp(word, "shutdown") == 0 ||
        g_strcmp(word, "halt") == 0) {
        term_print("Shutting down...", 3);
        term_newline();
        g_pending_action = ACT_SHUTDOWN;
        return;
    }
    if (g_strcmp(word, "nano") == 0 || g_strcmp(word, "edit") == 0) {
        /* 与 TTY 完全一致的字符编辑器：解析相对路径后进入终端内编辑界面，
         * 不会弹出图形编辑器窗口。 */
        while (*p == ' ' || *p == '\t') p++;

        if (!*p) {
            term_print("usage: nano <file>", 2);
            term_newline();
            term_prompt();
            return;
        }

        char fname[256];
        int fn = 0;
        while (*p && fn < (int)sizeof(fname) - 1) fname[fn++] = *p++;
        while (fn > 0 && (fname[fn - 1] == ' ' || fname[fn - 1] == '\t')) fn--;
        fname[fn] = '\0';

        char path[256];
        if (!shell_resolve_input(fname, path, (int)sizeof(path))) {
            term_print("nano: invalid file name", 2);
            term_newline();
            term_prompt();
            return;
        }

        te_open(path);
        return;
    }

    /* GUI 终端里的 run：SLYZ 程序必须启动独立窗口，
     * 不能落到 TTY 宿主（那会误报"终端环境没有窗口"）。 */
    if (g_strcmp(word, "run") == 0) {
        while (*p == ' ' || *p == '\t') p++;

        if (*p) {
            char fname[256];
            int fn = 0;
            while (*p && fn < (int)sizeof(fname) - 1) fname[fn++] = *p++;
            while (fn > 0 && (fname[fn - 1] == ' ' || fname[fn - 1] == '\t')) fn--;
            fname[fn] = '\0';

            char path[256];
            if (shell_resolve_input(fname, path, (int)sizeof(path)) &&
                gui_slyz_is_program(path)) {
                int win = gui_app_open_path(path);
                if (win >= 0) {
                    term_print("Launched in its own window.", 4);
                    term_newline();
                    win_open(win);
                    g_focus = win;
                } else {
                    term_print("run: cannot start this SLYZ program", 7);
                    term_newline();
                    term_print("     reason: ", 3);
                    term_print(slyz_r3_last_error(), 7);
                    term_newline();
                }
                term_prompt();
                return;
            }
        }
    }

    if (term_blocked(word)) {
        term_print("Already running inside the graphical session.", 3);
        term_newline();
        term_print("Use the taskbar or the search panel to open apps.", 3);
        term_newline();
        term_prompt();
        return;
    }

    tty_set_output_hook(term_sink);
    shell_set_noninteractive(1);
    /* 交互式命令（passwd/su/rm 确认/ask）改走 GUI 模态框 */
    auth_set_password_prompt(gui_prompt_password_cb);
    shell_set_confirm_prompt(gui_prompt_confirm_cb);
    process_set_crash_handler(gui_process_crash_cb);
    shell_exec_line(line);
    process_set_crash_handler(0);
    shell_set_confirm_prompt(0);
    auth_set_password_prompt(0);
    shell_set_noninteractive(0);
    tty_set_output_hook(0);

    g_term_scroll = 0;
    term_prompt();
}

void gui_term_reset(void) {
    kserial_puts("[TERM] reset ready=");
    kserial_dec32((uint32_t)g_term_ready);
    kserial_puts(" te=");
    kserial_dec32((uint32_t)g_te_active);
    kserial_puts(" row=");
    kserial_dec32((uint32_t)g_term_row);
    kserial_puts("\r\n");
    if (g_term_ready) return;

    term_clear();
    term_print("SaylterOS v" SAYLTER_VERSION " - GUI terminal", 4);
    term_newline();
    term_print("Same shell as the TTY session. Type help for commands.", 3);
    term_newline();
    term_print("nano opens the GUI editor. rm/passwd use dialogs.", 3);
    term_newline();
    term_print("reboot / poweroff / exit work in this window.", 3);
    term_newline();
    term_newline();

    g_term_ready = 1;
    term_prompt();
}

static uint32_t term_attr_color(uint8_t attr) {
    switch (attr) {
        case 1: return C_ACCENT3;
        case 2: return C_ERR;
        case 3: return C_DIM;
        case 4: return C_OK;
        default: return C_TEXT;
    }
}

static void gui_term_render(const ui_theme *t, ui_rect c) {
    (void)t;

    if (g_te_active) {
        te_render(c);
        return;
    }

    ui_round_fill(c, 10, C_BG);

    int cols = (c.w - 24) / 16;
    if (cols > GUI_TERM_COLS) cols = GUI_TERM_COLS;
    if (cols <= 0) return;
    g_term_cols = cols;

    int rows = (c.h - 16) / 32;
    if (rows <= 0) return;
    if (rows > GUI_TERM_ROWS) rows = GUI_TERM_ROWS;
    g_term_vis_rows = rows;

    int total = g_term_row + 1;
    int maxs = total - rows;
    if (maxs < 0) maxs = 0;
    if (g_term_scroll > maxs) g_term_scroll = maxs;
    if (g_term_scroll < 0) g_term_scroll = 0;

    int bottom = total - g_term_scroll;
    if (bottom < 1) bottom = 1;
    int top = bottom - rows;
    if (top < 0) top = 0;

    for (int r = 0; r < rows; r++) {
        int src = top + r;
        if (src >= GUI_TERM_ROWS) break;

        int y = c.y + 8 + r * 32;
        for (int col = 0; col < cols; col++) {
            uint16_t cp = g_term_ch[src][col];
            if (cp == ' ' || cp == 0 || cp == TERM_CONT) continue;

            int x = c.x + 12 + col * 16;
            uint32_t color = term_attr_color(g_term_attr[src][col]);
            if (utf32_width(cp) == 2) {
                vbe_draw_cjk_transparent((uint16_t)x, (uint16_t)y, cp, color);
                col++;   /* 续格不单独绘制 */
            } else {
                char one[2];
                one[0] = (char)cp;
                one[1] = '\0';
                ui_text_transparent(x, y, one, color);
            }
        }
    }

    if (g_term_scroll == 0 && g_focus == WIN_TERM) {
        int crow = g_term_in_row - top;
        int cx = c.x + 12 + g_term_col * 16;
        int cy = c.y + 8 + crow * 32;

        /* 候选窗锚点：输入光标正下方 */
        g_ime_ax = cx;
        g_ime_ay = cy + 40;

        if (crow >= 0 && crow < rows && ((net_now_ms() / 500u) & 1u) == 0) {
            vbe_fill_rect((uint16_t)cx, (uint16_t)cy, 2, 26, C_ACCENT3);
        }
    }

    /* 右侧滚动条：轨道 + 滑块。只有内容超过一屏才显示。
     * scroll=0 时滑块在底部（最新输出），scroll 增大时向上移动。 */
    if (total > rows && rows > 0) {
        int track_x = c.x + c.w - 10;
        int track_y = c.y + 8;
        int track_h = rows * 32;
        if (track_h > c.h - 16) track_h = c.h - 16;

        ui_round_fill((ui_rect){ track_x, track_y, 6, track_h }, 3, C_PANEL);

        int thumb_h = (int)(((long)track_h * (long)rows) / (long)total);
        if (thumb_h < 24) thumb_h = 24;
        if (thumb_h > track_h) thumb_h = track_h;

        int denom = total - rows;
        int pos = (denom > 0) ?
            (int)(((long)g_term_scroll * (long)(track_h - thumb_h)) / (long)denom) : 0;
        int thumb_y = track_y + (track_h - thumb_h) - pos;

        ui_round_fill((ui_rect){ track_x, thumb_y, 6, thumb_h }, 3, C_ACCENT2);
    }

    if (g_term_scroll > 0) {
        gui_text_n(c.x + c.w - 360, c.y + 4,
                   "wheel / PgUp / PgDn scroll   Esc bottom", 22, C_DIM);
    }
}

static void gui_term_click(ui_rect c, int x, int y) {
    (void)c;
    (void)x;
    (void)y;
}

/* 统一滚动入口：正数向历史（上），负数向最新（下）。
 * 上限取决于当前可见行数，不足一屏时不允许滚动。 */
static void gui_term_scroll_by(int delta) {
    if (delta == 0) return;

    int total = g_term_row + 1;
    int maxs = total - g_term_vis_rows;
    if (maxs < 0) maxs = 0;

    g_term_scroll += delta;
    if (g_term_scroll > maxs) g_term_scroll = maxs;
    if (g_term_scroll < 0) g_term_scroll = 0;
}

static void gui_term_key(char key) {
    if (g_te_active) {
        te_key(key);
        return;
    }

    if (key == (char)0xF8) {                    /* PgUp */
        gui_term_scroll_by(8);
        return;
    }
    if (key == (char)0xF9) {                    /* PgDn */
        gui_term_scroll_by(-8);
        return;
    }
    if (key == 27) {                            /* Esc：回到最新输出 */
        g_term_scroll = 0;
        return;
    }
    if (key == 12) {                            /* Ctrl+L */
        term_clear();
        term_prompt();
        return;
    }
    if (key == 3) {                             /* Ctrl+C */
        g_term_len = 0;
        g_term_cur = 0;
        g_term_in[0] = '\0';
        term_print("^C", 3);
        term_newline();
        term_prompt();
        return;
    }
    if (key == (char)0xF1) {                    /* Left */
        if (g_term_cur > 0) {
            g_term_cur = utf8_prev_char(g_term_in, g_term_cur);
            term_rewrite_input();
        }
        return;
    }
    if (key == (char)0xF2) {                    /* Right */
        if (g_term_cur < g_term_len) {
            g_term_cur = utf8_next_char(g_term_in, g_term_cur);
            term_rewrite_input();
        }
        return;
    }
    if (key == (char)0xF3) {                    /* Home */
        g_term_cur = 0;
        term_rewrite_input();
        return;
    }
    if (key == (char)0xF4) {                    /* End */
        g_term_cur = g_term_len;
        term_rewrite_input();
        return;
    }
    if (key == (char)0xF5) {                    /* Delete */
        if (g_term_cur < g_term_len) {
            int next = utf8_next_char(g_term_in, g_term_cur);
            int del = next - g_term_cur;
            for (int i = g_term_cur; i + del <= g_term_len; i++) {
                g_term_in[i] = g_term_in[i + del];
            }
            g_term_len -= del;
            g_term_in[g_term_len] = '\0';
            term_rewrite_input();
        }
        return;
    }
    if (key == (char)0xF6) {                    /* Up：上一条历史 */
        if (g_term_hist_count > 0 && g_term_hist_pos > 0) {
            g_term_hist_pos--;
            g_copy(g_term_in, g_term_hist[g_term_hist_pos], GUI_TERM_INPUT);
            g_term_len = g_strlen(g_term_in);
            g_term_cur = g_term_len;
            term_rewrite_input();
        }
        return;
    }
    if (key == (char)0xF7) {                    /* Down */
        if (g_term_hist_count > 0) {
            if (g_term_hist_pos < g_term_hist_count - 1) {
                g_term_hist_pos++;
                g_copy(g_term_in, g_term_hist[g_term_hist_pos], GUI_TERM_INPUT);
            } else {
                g_term_hist_pos = g_term_hist_count;
                g_term_in[0] = '\0';
            }
            g_term_len = g_strlen(g_term_in);
            g_term_cur = g_term_len;
            term_rewrite_input();
        }
        return;
    }
    if (key == '\r' || key == '\n') {
        term_execute();
        return;
    }
    if (key == '\b' || key == 127) {
        if (g_term_cur > 0) {
            int prev = utf8_prev_char(g_term_in, g_term_cur);
            int del = g_term_cur - prev;
            for (int i = prev; i + del <= g_term_len; i++) {
                g_term_in[i] = g_term_in[i + del];
            }
            g_term_len -= del;
            g_term_cur = prev;
            g_term_in[g_term_len] = '\0';
            term_rewrite_input();
        }
        return;
    }
    if ((unsigned char)key >= 32 && (unsigned char)key < 127) {
        if (g_term_len < GUI_TERM_INPUT - 1 &&
            g_term_in_col + utf8_width(g_term_in) + 1 < g_term_cols) {
            for (int i = g_term_len; i > g_term_cur; i--) {
                g_term_in[i] = g_term_in[i - 1];
            }
            g_term_in[g_term_cur] = key;
            g_term_len++;
            g_term_cur++;
            g_term_in[g_term_len] = '\0';
            term_rewrite_input();
        }
        return;
    }
}

/* ============================================================
 * 浏览器应用
 * ------------------------------------------------------------
 * 支持 http:// 与 https://（TLS 1.3 / 1.2 / 1.1），带证书查看与
 * 不安全连接警告。HTML+CSS 由 html.c 排版，JavaScript 由 js.c
 * 执行；页面用浅色画布渲染，白底深字最接近真实网页。
 * 加载是同步的：点击 Go 之后 GUI 会等待网络收完，期间画面不动。
 * ============================================================ */

#define GUI_BR_MAX   131072
#define GUI_BR_URL   192
#define GUI_BR_HIST  8

static char g_br_src[GUI_BR_MAX];
static int  g_br_len = 0;

static char g_br_url[GUI_BR_URL];
static char g_br_input[GUI_BR_URL];
static int  g_br_input_len = 0;
static int  g_br_addr_focus = 1;

static int  g_br_scroll = 0;
static int  g_br_content_h = 0;
static int  g_br_view_h = 0;
static int  g_br_status = 0;        /* 0 空, 1 完成, 2 错误 */
static int  g_br_code = 0;
static char g_br_msg[96];

/* ============================================================
 * 浏览器诊断日志
 * ------------------------------------------------------------
 * 只写串口，不进入 UI。导航、请求、DOM、样式表、布局这几个阶段
 * 各打一行，出问题时能直接看出卡在哪一步，而不用靠截图猜。
 * 日志量按"每次导航一次 + 每份样式表一次"控制，不会刷屏。
 * ============================================================ */
static void br_log_str(const char *tag, const char *text) {
    kserial_puts("[BR] ");
    kserial_puts(tag);
    if (text && text[0]) {
        kserial_puts(" ");
        kserial_puts(text);
    }
    kserial_puts("\r\n");
}

static void br_log_num(const char *tag, const char *name, int v) {
    kserial_puts("[BR] ");
    kserial_puts(tag);
    kserial_puts(" ");
    kserial_puts(name);
    kserial_puts("=");
    kserial_dec32((uint32_t)(v < 0 ? 0 : v));
    kserial_puts("\r\n");
}

static void br_log_two(const char *tag, const char *n1, int v1,
                       const char *n2, int v2) {
    kserial_puts("[BR] ");
    kserial_puts(tag);
    kserial_puts(" ");
    kserial_puts(n1);
    kserial_puts("=");
    kserial_dec32((uint32_t)(v1 < 0 ? 0 : v1));
    kserial_puts(" ");
    kserial_puts(n2);
    kserial_puts("=");
    kserial_dec32((uint32_t)(v2 < 0 ? 0 : v2));
    kserial_puts("\r\n");
}

/* 请求在后台任务里跑，这里只记录"是否有请求在飞"。
 * 主循环每帧调 br_job_tick()，请求期间鼠标/窗口完全正常响应。 */
static int  g_br_loading = 0;
static int  g_br_autoretry = 0;     /* 网络未就绪时的自动重试计数 */

static void br_load_ex(const char *url, int add_history, int insecure);

/* ============================================================
 * 外链样式表（异步）
 * ------------------------------------------------------------
 * <link rel="stylesheet"> 的 CSS 决定整页布局：没有它，Tailwind
 * 站点会被排成一堆无样式的文字块。下载必须走后台队列，一次只
 * 处理一份（网络栈单连接，串行反而更快），完成后并入布局引擎
 * 的规则表并重绘。
 * ============================================================ */

#define GUI_BR_CSS_MAX   4
#define GUI_BR_CSS_BYTES (192 * 1024)

static char g_br_css_url[GUI_BR_CSS_MAX][512];
static int  g_br_css_count = 0;
static int  g_br_css_next = 0;
static int  g_br_css_ticket = -1;
static char g_br_css_buf[GUI_BR_CSS_BYTES];
static int  g_br_css_try = 0;

static int br_tag_is(const char *tag, const char *want) {
    int i = 0;
    if (!tag) return 0;
    while (tag[i] && want[i]) {
        char a = tag[i];
        char b = want[i];
        if (a >= 'A' && a <= 'Z') a = (char)(a + 32);
        if (b >= 'A' && b <= 'Z') b = (char)(b + 32);
        if (a != b) return 0;
        i++;
    }
    return tag[i] == '\0' && want[i] == '\0';
}

static int br_attr_eq(const char *name, const char *want) {
    return br_tag_is(name, want);
}

static int br_str_has(const char *hay, const char *needle) {
    if (!hay || !needle) return 0;
    int n = g_strlen(needle);
    for (int i = 0; hay[i]; i++) {
        int k = 0;
        while (k < n && hay[i + k] == needle[k]) k++;
        if (k == n) return 1;
    }
    return 0;
}

/* 把站点相对 URL 拼成绝对 URL（页面 URL 在 g_br_url）。 */
static void br_abs_url(const char *rel, char *out, int cap) {
    int pos = 0;
    out[0] = '\0';
    if (!rel || !rel[0] || cap < 16) return;

    int has_scheme = 0;
    for (int i = 0; rel[i] && rel[i] != '/' && rel[i] != ':'; i++) {
        if (rel[i] == ':') has_scheme = 1;
    }
    if (has_scheme) {
        g_copy(out, rel, cap);
        return;
    }

    if (rel[0] == '/' && rel[1] == '/') {
        const char *scheme = "https:";
        if (g_br_url[0] == 'h' && g_br_url[1] == 't' && g_br_url[2] == 't' &&
            g_br_url[3] == 'p' && g_br_url[4] == ':' && g_br_url[5] == '/' &&
            g_br_url[6] == '/') {
            scheme = "http:";
        }
        for (int i = 0; scheme[i] && pos < cap - 1; i++) out[pos++] = scheme[i];
        for (int i = 0; rel[i] && pos < cap - 1; i++) out[pos++] = rel[i];
        out[pos] = '\0';
        return;
    }

    int base_end = 0;
    for (int i = 0; g_br_url[i]; i++) {
        if (g_br_url[i] == ':' && g_br_url[i + 1] == '/' &&
            g_br_url[i + 2] == '/') {
            base_end = i + 3;
            while (g_br_url[base_end] && g_br_url[base_end] != '/') base_end++;
            break;
        }
    }

    if (rel[0] == '/') {
        for (int i = 0; i < base_end && pos < cap - 1; i++) out[pos++] = g_br_url[i];
        for (int i = 0; rel[i] && pos < cap - 1; i++) out[pos++] = rel[i];
        out[pos] = '\0';
        return;
    }

    int cut = 0;
    for (int i = 0; g_br_url[i]; i++) {
        if (g_br_url[i] == '/') cut = i + 1;
    }
    if (cut == 0) cut = base_end;
    for (int i = 0; i < cut && pos < cap - 1; i++) out[pos++] = g_br_url[i];
    for (int i = 0; rel[i] && pos < cap - 1; i++) out[pos++] = rel[i];
    out[pos] = '\0';
}

static void br_css_reset(void) {
    for (int i = 0; i < GUI_BR_CSS_MAX; i++) g_br_css_url[i][0] = '\0';
    g_br_css_count = 0;
    g_br_css_next = 0;
    if (g_br_css_ticket >= 0) {
        net_async_release(g_br_css_ticket);
        g_br_css_ticket = -1;
    }
    g_br_css_try = 0;
}

static void br_collect_css(struct JsDomNode *n) {
    if (!n) return;

    if (n->type == JS_NODE_ELEMENT && n->tag) {
        if (br_tag_is(n->tag, "style")) {
            for (struct JsDomNode *t = n->first; t; t = t->next) {
                if (t->type == JS_NODE_TEXT && t->text) {
                    int slen = g_strlen(t->text);
                    html_layout_add_css(t->text, slen);
                    br_log_num("css inline", "bytes", slen);
                }
            }
            return;
        }
        if (br_tag_is(n->tag, "link")) {
            const char *rel = 0;
            const char *href = 0;
            for (struct JsDomAttr *a = n->attrs; a; a = a->next) {
                if (br_attr_eq(a->name, "rel")) rel = a->value;
                else if (br_attr_eq(a->name, "href")) href = a->value;
            }
            if (rel && href && br_str_has(rel, "stylesheet") &&
                g_br_css_count < GUI_BR_CSS_MAX) {
                char abs[512];
                br_abs_url(href, abs, (int)sizeof(abs));
                if (abs[0]) {
                    g_copy(g_br_css_url[g_br_css_count], abs, 512);
                    g_br_css_count++;
                }
            }
            return;
        }
    }

    for (struct JsDomNode *c = n->first; c; c = c->next) br_collect_css(c);
}

/* 每帧推进一份样式表。返回 1 表示规则表变了，需要重绘。 */
static int br_css_tick(void) {
    if (g_br_css_next >= g_br_css_count) return 0;

    if (g_br_css_ticket < 0) {
        g_br_css_ticket = net_async_submit(NET_ASYNC_GET,
                                           g_br_css_url[g_br_css_next],
                                           0, 0, g_br_css_buf,
                                           (int)sizeof(g_br_css_buf) - 1, 0);
        if (g_br_css_ticket < 0) {
            br_log_str("css submit failed", g_br_css_url[g_br_css_next]);
            g_br_css_next++;
            return 1;
        }
        br_log_str("css get", g_br_css_url[g_br_css_next]);
        return 0;
    }

    int st = net_async_state(g_br_css_ticket);
    if (st == NET_ASYNC_PENDING || st == NET_ASYNC_RUNNING) return 0;

    int code = 0;
    int len = 0;
    uint32_t total = 0;
    net_async_take(g_br_css_ticket, &code, &len, &total);
    g_br_css_ticket = -1;

    br_log_two("css done", "code", code, "len", len);

    if (len > 0 && len < GUI_BR_CSS_BYTES) {
        g_br_css_buf[len] = '\0';
        html_layout_add_css(g_br_css_buf, len);
        g_br_css_next++;
        g_br_css_try = 0;
    } else {
        /* 下载失败（云边缘偶发丢连接）时不能直接跳过样式表：
         * 没有 CSS 的页面等于纯文本。重试三次再放弃。 */
        g_br_css_try++;
        br_log_num("css retry", "attempt", g_br_css_try);
        if (g_br_css_try >= 3) {
            g_br_css_try = 0;
            g_br_css_next++;
        }
    }
    return 1;
}

static char g_br_hist[GUI_BR_HIST][GUI_BR_URL];
static int  g_br_hist_count = 0;
static int  g_br_hist_pos = 0;

static int  g_br_ready = 0;

/* HTTPS 状态 */
static int  g_br_is_tls = 0;
static int  g_br_insecure = 0;       /* 用户选择“仍然继续” */
static int  g_br_warn = 0;           /* 显示证书警告页 */
static char g_br_warn_text[160];
static struct TlsInfo g_br_tls;
static int  g_br_tls_valid = 0;
static int  g_br_cert_open = 0;

/* JavaScript：每页一个运行时 + DOM */
static struct JsRuntime *g_br_js = 0;
static struct JsDom *g_br_dom = 0;
static char g_br_render[GUI_BR_MAX];
static int  g_br_render_len = 0;
static int  g_br_js_dirty = 0;
static uint32_t g_br_tick_ms = 0;

static ui_rect br_back_rect(ui_rect c) {
    return (ui_rect){ c.x, c.y, 88, 44 };
}

static ui_rect br_badge_rect(ui_rect c) {
    return (ui_rect){ c.x + 94, c.y, 92, 44 };
}

static ui_rect br_addr_rect(ui_rect c) {
    return (ui_rect){ c.x + 192, c.y, c.w - 192 - 100, 44 };
}

static ui_rect br_go_rect(ui_rect c) {
    return (ui_rect){ c.x + c.w - 92, c.y, 92, 44 };
}

static ui_rect br_view_rect(ui_rect c) {
    return (ui_rect){ c.x, c.y + 52, c.w, c.h - 52 - 36 };
}

static void br_set_msg(const char *m) {
    g_copy(g_br_msg, m, (int)sizeof(g_br_msg));
}

static void br_hist_add(const char *url) {
    if (g_br_hist_count < GUI_BR_HIST) {
        g_copy(g_br_hist[g_br_hist_count], url, GUI_BR_URL);
        g_br_hist_count++;
    } else {
        for (int i = 1; i < GUI_BR_HIST; i++) {
            g_copy(g_br_hist[i - 1], g_br_hist[i], GUI_BR_URL);
        }
        g_copy(g_br_hist[GUI_BR_HIST - 1], url, GUI_BR_URL);
    }
    g_br_hist_pos = g_br_hist_count;
}

static int br_has_prefix(const char *s, const char *p) {
    int i = 0;
    while (p[i]) {
        if (s[i] != p[i]) return 0;
        i++;
    }
    return 1;
}

/* 补全协议前缀：
 *   - 已经写明 http:// 或 https:// 的原样使用；
 *   - 纯 IP（首字符是数字）走 http://，方便连本地服务；
 *   - 其余主机名默认 https://。 */
static void br_normalize(const char *in, char *out, int cap) {
    if (!in || !in[0]) {
        out[0] = '\0';
        return;
    }

    if (br_has_prefix(in, "http://") || br_has_prefix(in, "https://")) {
        g_copy(out, in, cap);
        return;
    }

    const char *prefix = (in[0] >= '0' && in[0] <= '9') ? "http://" : "https://";
    int p = 0;
    for (int i = 0; prefix[i] && p < cap - 1; i++) out[p++] = prefix[i];
    for (int i = 0; in[i] && p < cap - 1; i++) out[p++] = in[i];
    out[p] = '\0';
}

static void br_capture_tls(void) {
    const struct TlsInfo *ti = tls_info();
    if (ti && ti->version != 0) {
        g_br_tls = *ti;
        g_br_tls_valid = 1;
    } else {
        g_br_tls_valid = 0;
    }
}

static void br_free_page(void) {
    if (g_br_dom) {
        js_dom_free(g_br_dom);
        g_br_dom = 0;
    }
    if (g_br_js) {
        js_destroy(g_br_js);
        g_br_js = 0;
    }
    g_br_render_len = 0;
    g_br_js_dirty = 0;
}

static int br_refresh_html(void) {
    if (!g_br_js || !g_br_dom) return 0;
    int n = js_dom_render_html(g_br_js, g_br_dom, g_br_render, GUI_BR_MAX);
    g_br_render_len = n > 0 ? n : 0;
    g_br_js_dirty = 0;
    return n;
}

static void br_build_page(const char *html, int len, const char *url) {
    br_free_page();

    g_br_js = js_create();
    if (!g_br_js) {
        br_log_str("dom", "js_create failed");
        return;
    }

    g_br_dom = js_dom_parse(html, len);
    if (!g_br_dom) {
        br_log_two("dom", "parse=failed", 1, "html_len", len);
        return;
    }

    js_bind_dom(g_br_js, g_br_dom, url);

    /* 关键顺序：先把样式表收集好并把第一份塞进后台队列，再让外链
     * 脚本入队。后台队列是串行 FIFO，如果先入队十几个脚本，
     * CSS 会排在它们后面，页面会长时间停在"无样式纯文本"状态。 */
    br_collect_css(g_br_dom->root);
    (void)br_css_tick();

    js_run_scripts(g_br_js, g_br_dom);
    int render_len = br_refresh_html();
    g_br_tick_ms = net_now_ms();

    br_log_two("dom", "html_len", len, "render_len", render_len);
    br_log_num("dom", "js_errors", js_error_count(g_br_js));
    br_log_num("css", "links", g_br_css_count);
}

/* 请求结果落地的唯一入口：只在主循环里、DONE 之后调用一次。
 * 网络层不再直接写 UI；TLS 状态也在这时才读取，避免与后台任务
 * 争用 g_tls。 */
static void br_apply_result(int code, int n) {
    g_br_code = code;

    br_log_two("http result", "code", code, "len", n);

    /* 网络尚未就绪（例如开机自动化立刻导航）时后台请求会直接失败。
     * 这里自动重试几次，而不是把"网络没起来"显示成页面错误。 */
    if (n <= 0 && g_br_autoretry < 3) {
        g_br_autoretry++;
        br_log_num("retry", "attempt", g_br_autoretry);
        br_load_ex(g_br_url, 0, g_br_insecure);
        return;
    }
    if (n > 0) g_br_autoretry = 0;

    if (g_br_is_tls) br_capture_tls();
    else g_br_tls_valid = 0;

    if (n == NET_HTTP_ERR_TLS_VERIFY) {
        g_br_len = 0;
        g_br_status = 2;
        g_br_warn = 1;
        const char *reason = g_br_tls_valid && g_br_tls.verify_error[0]
                                 ? g_br_tls.verify_error
                                 : tls_error_text();
        br_set_msg("Certificate verification failed");
        g_copy(g_br_warn_text, reason, (int)sizeof(g_br_warn_text));
        return;
    }

    if (n <= 0) {
        g_br_len = 0;
        g_br_status = 2;
        if (n == NET_HTTP_ERR_HEADERS) {
            br_set_msg("Incomplete HTTP response");
        } else if (n == NET_HTTP_ERR_TLS) {
            br_set_msg("TLS handshake failed");
            g_copy(g_br_warn_text, tls_error_text(), (int)sizeof(g_br_warn_text));
        } else {
            br_set_msg("Cannot load page (network or DNS)");
        }
        return;
    }

    g_br_src[n] = '\0';
    g_br_len = n;
    g_br_status = 1;

    br_build_page(g_br_src, n, g_br_url);
    br_log_num("status", "state", g_br_status);

    if (code >= 300 && code < 400) {
        br_set_msg("Redirect (not followed)");
    } else if (code >= 400) {
        br_set_msg("HTTP error");
    } else if (g_br_js && js_error_count(g_br_js) > 0) {
        char msg[96];
        int p = 0;
        const char *pre = "JS: ";
        for (int i = 0; pre[i] && p < (int)sizeof(msg) - 1; i++) msg[p++] = pre[i];
        const char *err = js_last_error(g_br_js);
        for (int i = 0; err[i] && p < (int)sizeof(msg) - 1; i++) msg[p++] = err[i];
        msg[p] = '\0';
        br_set_msg(msg);
    } else if (g_br_is_tls) {
        br_set_msg(g_br_tls_valid && g_br_tls.verified
                       ? "Done (secure)"
                       : "Done (certificate not verified)");
    } else {
        br_set_msg("Done (not secure: plain HTTP)");
    }
}

/* 提交导航：只切换 UI 状态并投递后台任务，立刻返回。
 * DNS/TCP/TLS/HTTP 全部在独立任务里跑，主循环继续响应输入。 */
static void br_load_ex(const char *url, int add_history, int insecure) {
    char full[GUI_BR_URL];
    br_normalize(url, full, (int)sizeof(full));
    if (!full[0]) return;

    g_copy(g_br_url, full, GUI_BR_URL);
    g_copy(g_br_input, full, GUI_BR_URL);
    g_br_input_len = g_strlen(g_br_input);
    g_br_addr_focus = 0;
    g_br_scroll = 0;
    g_br_content_h = 0;
    g_br_warn = 0;
    g_br_cert_open = 0;
    g_br_insecure = insecure;

    /* 新页面：上一页还没下载完的图片请求作废，并把 base URL 交给
     * html 的 <img src> 相对路径解析。 */
    html_img_reset();
    html_set_base_url(full);

    /* 布局引擎同样要清空：CSS 规则表、外链样式表队列、图片槽位。 */
    html_layout_reset();
    html_layout_set_viewport(gW, gH);
    html_layout_set_url(full);
    br_css_reset();

    g_br_is_tls = br_has_prefix(full, "https://");

    if (add_history) {
        br_hist_add(full);
        g_br_autoretry = 0;
    }

    br_set_msg("Loading...");
    g_br_status = 0;
    br_free_page();
    g_br_len = 0;
    g_br_code = 0;

    br_log_str("nav", full);

    int rc = net_http_job_start(full, g_br_src, GUI_BR_MAX, insecure);
    if (rc < 0) {
        br_log_num("nav failed", "rc", rc);
        g_br_loading = 0;
        g_br_status = 2;
        br_set_msg("Cannot start request (no free task)");
        return;
    }
    g_br_loading = 1;
    /* 标题栏与内容区都要立刻切到 Loading，不能等下一次局部脏矩形 */
    gui_request_redraw_all();
}

/* 每帧推进一次：DONE 时把结果搬进 UI，并整屏重绘一次。
 * 之所以整屏：页面替换会让所有文本/图片行号都变，局部脏矩形
 * 拆得再细也只是把一次全屏拆成几十块，没有收益。 */
static void br_job_tick(void) {
    if (!g_br_loading) return;

    int code = 0, len = 0, err = 0;
    int st = net_http_job_poll(&code, &len, &err);

    if (st == NET_HTTP_JOB_RUNNING) return;

    if (st == NET_HTTP_JOB_IDLE) {
        /* 被新导航取代或用户主动取消：没有结果可落地 */
        g_br_loading = 0;
        if (g_br_status == 0) {
            g_br_status = 2;
            br_set_msg("Navigation cancelled");
        }
        return;
    }

    g_br_loading = 0;
    br_apply_result(code, err);
    g_br_tick_ms = net_now_ms();
    gui_request_redraw_all();
}

static void br_load(const char *url, int add_history) {
    br_load_ex(url, add_history, 0);
}

/* 窗口标题栏用的动态标题：加载中/出错时给出状态，其余时间返回 0，
 * 让 DWM 继续用内置名称。这样标题栏就是"加载态"的指示器，
 * 不需要再在内容区堆进度条。 */
const char *gui_browser_title(void) {
    if (!g_br_ready) return 0;
    if (g_br_loading) return "Browser - Loading...";
    if (g_br_status == 2) return "Browser - Error";
    return 0;
}

void gui_browser_reset(void) {
    br_log_num("window reset", "ready", g_br_ready);
    if (g_br_ready) return;

    g_copy(g_br_input, "https://example.com/", GUI_BR_URL);
    g_br_input_len = g_strlen(g_br_input);
    g_br_addr_focus = 1;
    g_br_status = 0;
    g_br_code = 0;
    g_br_is_tls = 0;
    g_br_tls_valid = 0;
    g_br_warn = 0;
    g_br_cert_open = 0;
    g_br_loading = 0;
    br_set_msg("Enter an address and press Enter");

    g_br_ready = 1;
}

static void br_fmt_fingerprint(const uint8_t fp[32], char *out, int cap) {
    static const char hex[] = "0123456789ABCDEF";
    int p = 0;
    for (int i = 0; i < 32 && p + 3 < cap; i++) {
        if (i > 0) out[p++] = ':';
        out[p++] = hex[(fp[i] >> 4) & 15u];
        out[p++] = hex[fp[i] & 15u];
    }
    out[p] = '\0';
}

static void br_kv(int x, int y, int w, const char *label, const char *value,
                  uint32_t color) {
    char line[320];
    int p = 0;
    for (int i = 0; label[i] && p < (int)sizeof(line) - 3; i++) line[p++] = label[i];
    line[p++] = ':';
    line[p++] = ' ';
    for (int i = 0; value[i] && p < (int)sizeof(line) - 1; i++) line[p++] = value[i];
    line[p] = '\0';
    gui_text_n(x, y, line, w / 16, color);
}

static ui_rect br_cert_panel_rect(ui_rect view) {
    ui_rect p = { view.x + 26, view.y + 16, view.w - 52, view.h - 32 };
    if (p.w < 360) p = (ui_rect){ view.x + 8, view.y + 8, view.w - 16, view.h - 16 };
    return p;
}

static ui_rect br_cert_close_rect(ui_rect view) {
    ui_rect p = br_cert_panel_rect(view);
    return (ui_rect){ p.x + p.w - 140, p.y + p.h - 54, 118, 38 };
}

static void br_badge_draw(ui_rect r) {
    const char *label = "--";
    uint32_t fill = 0xE7ECF3;
    uint32_t fg = C_DIM;

    if (g_br_url[0]) {
        if (g_br_is_tls) {
            if (g_br_tls_valid && g_br_tls.verified) {
                label = "HTTPS";
                fill = 0xE2F6E8;
                fg = 0x1D7A3D;
            } else if (g_br_tls_valid && g_br_insecure) {
                label = "HTTPS*";
                fill = 0xFFF3D6;
                fg = 0x8A5B00;
            } else {
                label = "HTTPS?";
                fill = 0xFFF3D6;
                fg = 0x8A5B00;
            }
        } else {
            label = "HTTP";
            fill = 0xFDE7E7;
            fg = 0xA33A3A;
        }
    }

    ui_round_fill(r, 10, fill);
    int tw = 0;
    while (label[tw]) tw++;
    int tx = r.x + (r.w - tw * 16) / 2;
    if (tx < r.x + 4) tx = r.x + 4;
    ui_text_transparent(tx, r.y + 6, label, fg);
}

static void br_cert_draw(ui_rect view) {
    ui_rect p = br_cert_panel_rect(view);
    vbe_push_clip(view.x, view.y, view.w, view.h);

    ui_round_panel(p, 12, C_BORDER, 0xFFFFFF);
    gui_text_n(p.x + 22, p.y + 12, "Certificate", (p.w - 44) / 16, C_TEXT);

    char time_text[32];
    char key_text[40];
    char tls_text[160];
    char fp_text[110];

    if (g_br_tls.cert.key_type == X509_KEY_RSA) {
        int p2 = 0;
        const char *pre = "RSA ";
        for (int i = 0; pre[i]; i++) key_text[p2++] = pre[i];
        char num[12];
        int n = 0;
        int v = g_br_tls.cert.key_bits;
        if (v == 0) num[n++] = '0';
        while (v > 0) { num[n++] = (char)('0' + (v % 10)); v /= 10; }
        while (n > 0) key_text[p2++] = num[--n];
        const char *post = "-bit";
        for (int i = 0; post[i]; i++) key_text[p2++] = post[i];
        key_text[p2] = '\0';
    } else if (g_br_tls.cert.key_type == X509_KEY_EC) {
        int p2 = 0;
        const char *pre = "EC P-";
        for (int i = 0; pre[i]; i++) key_text[p2++] = pre[i];
        char num[8];
        int n = 0;
        int v = g_br_tls.cert.key_bits;
        if (v == 0) num[n++] = '0';
        while (v > 0) { num[n++] = (char)('0' + (v % 10)); v /= 10; }
        while (n > 0) key_text[p2++] = num[--n];
        key_text[p2] = '\0';
    } else {
        g_copy(key_text, "unknown", (int)sizeof(key_text));
    }

    {
        int q = 0;
        const char *vn = g_br_tls.version_name ? g_br_tls.version_name : "TLS";
        for (int i = 0; vn[i] && q < (int)sizeof(tls_text) - 2; i++) tls_text[q++] = vn[i];
        tls_text[q++] = ' ';
        tls_text[q++] = '/';
        tls_text[q++] = ' ';
        const char *cn = g_br_tls.cipher_name ? g_br_tls.cipher_name : "";
        for (int i = 0; cn[i] && q < (int)sizeof(tls_text) - 1; i++) tls_text[q++] = cn[i];
        tls_text[q] = '\0';
    }

    br_fmt_fingerprint(g_br_tls.cert.fingerprint, fp_text, (int)sizeof(fp_text));

    int lx = p.x + 22;
    int w = p.w - 44;
    int y = p.y + 54;

    br_kv(lx, y, w, "Subject", g_br_tls.cert.subject, C_TEXT); y += 34;
    br_kv(lx, y, w, "Issuer", g_br_tls.cert.issuer, C_TEXT); y += 34;

    x509_format_time(g_br_tls.cert.not_before, time_text, (int)sizeof(time_text));
    br_kv(lx, y, w, "Valid from", time_text, C_TEXT); y += 34;

    x509_format_time(g_br_tls.cert.not_after, time_text, (int)sizeof(time_text));
    br_kv(lx, y, w, "Valid to", time_text, C_TEXT); y += 34;

    br_kv(lx, y, w, "DNS names", g_br_tls.cert.san[0] ? g_br_tls.cert.san : "(none)",
          C_TEXT); y += 34;
    br_kv(lx, y, w, "Public key", key_text, C_TEXT); y += 34;
    br_kv(lx, y, w, "Protocol", tls_text, C_TEXT); y += 34;

    br_kv(lx, y, w, "Status",
          g_br_tls.verified ? "Verified"
                            : (g_br_insecure && g_br_tls_valid
                                   ? "Not verified (user accepted)"
                                   : "Not verified"),
          g_br_tls.verified ? 0x1D7A3D : 0xA33A3A);
    y += 34;

    gui_text_n(lx, y, "SHA-256 fingerprint:", w / 16, C_DIM);
    gui_text_wrap(lx, y + 30, w, fp_text, 0x51627A, 2);

    ui_rect close = br_cert_close_rect(view);
    gui_button(close, "Close", g_point_in(&close, g_mx, g_my), 1);

    vbe_pop_clip();
}

static ui_rect br_warn_back_rect(ui_rect view) {
    return (ui_rect){ view.x + 24, view.y + view.h - 76, 120, 42 };
}

static ui_rect br_warn_go_rect(ui_rect view) {
    return (ui_rect){ view.x + 160, view.y + view.h - 76, 240, 42 };
}

static void gui_browser_render(const ui_theme *t, ui_rect c) {
    (void)t;

    /* 后台请求每帧推进一次：完成时落地结果并请求整屏重绘。
     * 请求在飞的时候这里什么都不做，窗口保持 Loading 状态但输入不受影响。 */
    br_job_tick();

    /* 外链样式表最先推进：样式决定版面，脚本与图片都可以等。
     * 后台队列是单连接串行的，如果先跑十几个外链 JS，CSS 要排在
     * 它们后面，页面会长时间停在"无样式"状态。 */
    int css_pending = 0;
    if (g_br_status == 1) {
        if (br_css_tick()) gui_request_redraw_all();
        if (g_br_css_next < g_br_css_count) css_pending = 1;
    }

    /* 外链脚本：后台下载完成后在主循环里执行，执行完重新序列化 DOM。 */
    if (!css_pending && g_br_js && g_br_dom && g_br_status == 1) {
        if (js_dom_script_tick(g_br_js, g_br_dom)) {
            br_refresh_html();
            gui_request_redraw_all();
        }
    }

    /* 远程图片：下载完成 -> 解码入缓存 -> 下次重绘直接贴图 */
    if (!css_pending && g_br_status == 1 && html_img_tick()) {
        gui_request_redraw_all();
    }

    /* 布局引擎的图片：同一套后台队列，完成后重绘 */
    if (!css_pending && g_br_status == 1) {
        if (html_layout_img_tick()) gui_request_redraw_all();
    }

    /* 定时器与微任务：每帧推进一次 */
    if (g_br_js) {
        uint32_t now = net_now_ms();
        if (now != g_br_tick_ms) {
            int pending = js_has_pending_timers(g_br_js);
            js_tick(g_br_js, now);
            g_br_tick_ms = now;
            if (pending) br_refresh_html();
        }
    }

    ui_round_fill(c, 10, C_BG);

    ui_rect back = br_back_rect(c);
    ui_rect badge = br_badge_rect(c);
    ui_rect addr = br_addr_rect(c);
    ui_rect go = br_go_rect(c);
    ui_rect view = br_view_rect(c);

    g_br_view_h = view.h;

    int back_hover = g_point_in(&back, g_mx, g_my) && g_br_hist_pos > 1;
    gui_button(back, "Back", back_hover, 0);

    br_badge_draw(badge);

    ui_round_panel(addr, 10, g_br_addr_focus ? C_ACCENT : C_BORDER, C_PANEL);
    gui_text_n(addr.x + 14, addr.y + 6, g_br_input,
               (addr.w - 28) / 16, C_TEXT);
    if (g_br_addr_focus && ((net_now_ms() / 500u) & 1u) == 0) {
        int cx = addr.x + 14 + g_br_input_len * 16;
        if (cx < addr.x + addr.w - 8) {
            vbe_fill_rect((uint16_t)cx, (uint16_t)(addr.y + 10), 2, 24, C_ACCENT);
        }
    }

    gui_button(go, "Go", g_point_in(&go, g_mx, g_my), 1);

    ui_round_fill(view, 6, 0xF7F9FC);

    if (g_br_warn) {
        vbe_push_clip(view.x, view.y, view.w, view.h);

        gui_text_n(view.x + 24, view.y + 24, "Security Warning",
                   (view.w - 48) / 16, C_ERR);
        gui_text_wrap(view.x + 24, view.y + 68, view.w - 48,
                      "The certificate for this site could not be verified.",
                      0x51627A, 2);
        gui_text_wrap(view.x + 24, view.y + 108, view.w - 48,
                      g_br_warn_text[0] ? g_br_warn_text
                                        : "certificate verification failed",
                      0xA33A3A, 2);
        gui_text_wrap(view.x + 24, view.y + 152, view.w - 48,
                      g_br_url, 0x51627A, 2);
        gui_text_wrap(view.x + 24, view.y + 196, view.w - 48,
                      "Continuing may expose your data to an attacker.",
                      0x8A5B00, 2);

        ui_rect wb = br_warn_back_rect(view);
        ui_rect wg = br_warn_go_rect(view);
        gui_button(wb, "Go Back", g_point_in(&wb, g_mx, g_my), 0);
        gui_button(wg, "Continue (unsafe)", g_point_in(&wg, g_mx, g_my), 1);

        vbe_pop_clip();
    } else if (g_br_status == 1 && g_br_len > 0) {
        const char *page = (g_br_js && g_br_dom) ? g_br_render : g_br_src;
        int page_len = (g_br_js && g_br_dom) ? g_br_render_len : g_br_len;

        vbe_push_clip(view.x, view.y, view.w, view.h);
        if (g_br_js && g_br_dom) {
            /* 盒模型布局引擎：CSS 规则 + DOM 结构，坐标按真实字体度量
             * 计算；旧的字符网格渲染器保留给无 DOM 的纯文本响应。 */
            struct LxResult lxr;
            uint32_t t0 = net_now_us();
            int rc = html_layout_render(g_br_dom, view.x, view.y,
                                        view.w, view.h, g_br_scroll, 1, &lxr);
            uint32_t t1 = net_now_us();
            g_br_content_h = lxr.content_h;

            /* 每次内容高度变化打一行：布局耗时、视口、总高。
             * 页面稳定后不再输出，避免每帧刷屏。 */
            static int last_h = -1;
            if (lxr.content_h != last_h) {
                last_h = lxr.content_h;
                br_log_two("layout", "view_w", view.w, "view_h", view.h);
                br_log_two("layout", "content_h", lxr.content_h,
                           "us", (int)(t1 - t0));
                br_log_num("layout", "rc", rc);
            }
        } else {
            uint32_t pbg = 0, pfg = 0;
            int pfg_set = 0;
            if (html_page_background(page, page_len, &pbg, &pfg, &pfg_set)) {
                ui_rect_fill(view, pbg);
            }
            (void)pfg;
            (void)pfg_set;
            br_log_num("layout", "fallback_text_render", page_len);
            html_render(page, page_len, view.x + 18, view.y + 14,
                        view.w - 36, g_br_scroll, &g_br_content_h);
        }
        vbe_pop_clip();

        /* 滚动条：内容高于视口时画一个比例指示 */
        if (g_br_content_h > view.h && g_br_view_h > 0) {
            int track_h = view.h - 8;
            int thumb_h = track_h * view.h / g_br_content_h;
            if (thumb_h < 24) thumb_h = 24;
            int max_scroll = g_br_content_h - view.h;
            int thumb_y = view.y + 4;
            if (max_scroll > 0) {
                thumb_y += (track_h - thumb_h) * g_br_scroll / max_scroll;
            }
            ui_round_fill((ui_rect){ view.x + view.w - 10, view.y + 4, 6, track_h },
                          3, 0xD3DAE4);
            ui_round_fill((ui_rect){ view.x + view.w - 10, thumb_y, 6, thumb_h },
                          3, 0x8FA0B5);
        }
    } else if (g_br_status == 2) {
        gui_text_wrap(view.x + 24, view.y + 24, view.w - 48, g_br_msg, C_ERR, 2);
        gui_text_wrap(view.x + 24, view.y + 84, view.w - 48,
                      g_br_warn_text, 0x51627A, 2);
        gui_text_wrap(view.x + 24, view.y + 132, view.w - 48,
                      "Check the address, DNS and network, then try again.",
                      0x8FA0B5, 2);
    } else {
        gui_text_wrap(view.x + 24, view.y + 24, view.w - 48,
                      "Enter an address in the bar above, then press Enter or click Go.",
                      0x51627A, 3);
        gui_text_wrap(view.x + 24, view.y + 100, view.w - 48,
                      "HTTPS sites show a certificate button; click it to inspect "
                      "the certificate chain.",
                      0x8FA0B5, 3);
    }

    /* 证书面板画在最上层 */
    if (g_br_cert_open && g_br_tls_valid) {
        br_cert_draw(view);
    }

    /* 状态栏 */
    ui_rect st = { c.x, c.y + c.h - 32, c.w, 32 };
    ui_hline(st.x, st.y, st.w, C_BORDER);

    char line[192];
    int p = 0;
    if (g_br_code > 0) {
        p += g_utoa((uint32_t)g_br_code, line);
        line[p++] = ' ';
        line[p++] = ' ';
    }
    for (int i = 0; g_br_msg[i] && p < (int)sizeof(line) - 1; i++) {
        line[p++] = g_br_msg[i];
    }
    line[p] = '\0';

    gui_text_n(st.x, st.y + 1, line, st.w / 16 - 12, C_DIM);

    if (g_br_status == 1 && g_br_content_h > 0) {
        char pos[48];
        char num[12];
        int q = 0;
        q += g_utoa((uint32_t)g_br_scroll, num);
        for (int i = 0; num[i]; i++) pos[q++] = num[i];
        pos[q++] = '/';
        q += g_utoa((uint32_t)g_br_content_h, num);
        for (int i = 0; num[i]; i++) pos[q++] = num[i];
        pos[q] = '\0';
        ui_text_transparent(st.x + st.w - 120, st.y + 1, pos, C_DIM);
    }
}

static void gui_browser_click(ui_rect c, int x, int y) {
    ui_rect back = br_back_rect(c);
    ui_rect badge = br_badge_rect(c);
    ui_rect addr = br_addr_rect(c);
    ui_rect go = br_go_rect(c);
    ui_rect view = br_view_rect(c);

    br_log_two("click chrome", "x", x, "y", y);

    if (g_br_cert_open) {
        ui_rect close = br_cert_close_rect(view);
        g_br_cert_open = 0;
        (void)close;
        return;
    }

    if (g_point_in(&back, x, y)) {
        if (g_br_hist_pos > 1) {
            g_br_hist_pos--;
            br_load(g_br_hist[g_br_hist_pos - 1], 0);
        }
        return;
    }
    if (g_point_in(&badge, x, y)) {
        if (g_br_is_tls && g_br_tls_valid) g_br_cert_open = 1;
        return;
    }
    if (g_point_in(&go, x, y)) {
        br_load(g_br_input, 1);
        return;
    }
    if (g_point_in(&addr, x, y)) {
        g_br_addr_focus = 1;
        return;
    }

    g_br_addr_focus = 0;

    if (g_br_warn && g_point_in(&view, x, y)) {
        ui_rect wb = br_warn_back_rect(view);
        ui_rect wg = br_warn_go_rect(view);

        if (g_point_in(&wb, x, y)) {
            if (g_br_hist_pos > 1) {
                g_br_hist_pos--;
                br_load(g_br_hist[g_br_hist_pos - 1], 0);
            } else {
                g_br_warn = 0;
                g_br_status = 0;
                g_br_len = 0;
                br_set_msg("Navigation cancelled");
            }
            return;
        }
        if (g_point_in(&wg, x, y)) {
            br_load_ex(g_br_url, 0, 1);
            return;
        }
        return;
    }

    if (g_point_in(&view, x, y)) {
        int hid = html_hot_at(x, y);
        if (hid > 0 && g_br_js) {
            br_log_num("click hot", "id", hid);
            js_click(g_br_js, hid);
            br_refresh_html();
            return;
        }

        char href[128];
        if (html_layout_link_at(x, y, href, (int)sizeof(href)) ||
            html_link_at(x, y, href, (int)sizeof(href))) {
            br_log_str("click link", href);
            br_load(href, 1);
        } else {
            br_log_two("click view", "x", x, "y", y);
        }
    }
}

static void gui_browser_key(char key) {
    if (key == (char)0xF8) {                 /* PgUp */
        int step = (g_br_view_h > 96) ? g_br_view_h - 64 : 64;
        g_br_scroll -= step;
        if (g_br_scroll < 0) g_br_scroll = 0;
        return;
    }
    if (key == (char)0xF9) {                 /* PgDn */
        int step = (g_br_view_h > 96) ? g_br_view_h - 64 : 64;
        int maxs = g_br_content_h - g_br_view_h;
        if (maxs < 0) maxs = 0;
        g_br_scroll += step;
        if (g_br_scroll > maxs) g_br_scroll = maxs;
        return;
    }
    if (key == '\r' || key == '\n') {
        br_load(g_br_input, 1);
        return;
    }
    if (key == '\b' || key == 127) {
        if (g_br_input_len > 0) {
            g_br_input_len--;
            g_br_input[g_br_input_len] = '\0';
        }
        g_br_addr_focus = 1;
        return;
    }
    if (key == 27) {
        if (g_br_cert_open) {
            g_br_cert_open = 0;
            return;
        }
        g_br_addr_focus = 0;
        return;
    }
    if ((unsigned char)key >= 32 && (unsigned char)key < 127) {
        if (g_br_input_len < GUI_BR_URL - 1) {
            g_br_input[g_br_input_len++] = key;
            g_br_input[g_br_input_len] = '\0';
            g_br_addr_focus = 1;
        }
    }
}

/* ============================================================
 * 桌面图标、右键菜单与新建文件/文件夹
 * ------------------------------------------------------------
 * 桌面显示当前用户 home 目录的内容：
 *   - 双击文件夹：打开文件管理器并进入该目录
 *   - 双击文件：在文本编辑器里打开
 *   - 空白处右键：新建文件 / 新建文件夹 / 刷新 / 在文件管理器中打开
 * 新建走和文件管理器一致的模态输入卡片，写入后立即刷新网格。
 * ============================================================ */

#define GUI_DESK_MAX      24
#define GUI_DESK_CELL_W   168
#define GUI_DESK_CELL_H   128
#define GUI_DESK_ICON     40
#define GUI_DESK_LABEL_H  34
#define GUI_DESK_LABEL_LINES 2
#define GUI_DESK_INI      "desktop.ini"
#define GUI_DESK_DRAG_PX  6

struct GuiDeskEntry {
    char     name[52];       /* 显示名（快捷方式可能是 Name 字段） */
    char     file[52];       /* 真实文件名，排序与 desktop.ini 匹配用 */
    uint8_t  type;           /* GUI_DIR_DIR / GUI_DIR_FILE */
    ui_rect  r;
    uint8_t  is_link;        /* 0 普通, 1 = .slyk, 2 = .lnk */
    int      order;          /* desktop.ini 里的位置，-1 = 未登记 */
    char     link_target[256];
    char     link_icon[128];
    char     link_args[160];
    char     link_workdir[160];
};

static struct GuiDeskEntry g_desk[GUI_DESK_MAX];
int      g_desk_count = 0;
static char     g_desk_path[256];
int      g_desk_menu = 0;
static int      g_desk_menu_x = GUI_TASKBAR_W + 24;
static int      g_desk_menu_y = 24;
int      g_desk_prompt = 0;      /* 1 = 新建文件, 2 = 新建文件夹 */
static char     g_desk_input[64];
static int      g_desk_input_len = 0;
static uint32_t g_desk_click_ms = 0;
int      g_desk_click_idx = -1;

/* 拖动排序：按下图标后移动超过阈值才进入拖动，松开时按目标槽位重排。 */
static int g_desk_drag_idx = -1;
static int g_desk_drag_active = 0;
static int g_desk_drag_x = 0;
static int g_desk_drag_y = 0;
static int g_desk_drag_start_x = 0;
static int g_desk_drag_start_y = 0;

/* 桌面短提示（快捷方式目标不存在等），绘制在网格下方。 */
static char     g_desk_msg[96];
static uint32_t g_desk_msg_until = 0;

/* 被选中且标题超过两行的条目：展开显示完整名称（Windows 桌面行为）。 */
static int g_desk_expanded_idx = -1;

/* 桌面上一次悬停的图标下标。桌面图标不注册进控件 hunt 系统，
 * 悬停变化必须显式整屏重绘，否则只擦到鼠标附近一小块。 */
static int g_desk_hover_idx = -1;

/* ============================================================
 * 内核电源菜单（桌面按 Alt+F4 触发）
 * ------------------------------------------------------------
 * 独立的覆盖层，属于内核，不走 Slyz，也不复用桌面新建提示框
 * 与电源键的关机确认。选项：关机 / 重启 / 取消。
 * ============================================================ */
#define KPOWER_MENU_ITEMS 3

static int g_kpower_menu = 0;
static int g_kpower_sel = 0;

static ui_rect kpower_menu_rect(void) {
    ui_rect r;
    r.w = 340;
    r.h = 72 + KPOWER_MENU_ITEMS * 54;
    int wl = gui_work_left(), wt = gui_work_top();
    r.x = wl + (gui_work_right() - wl - r.w) / 2;
    r.y = wt + (gui_work_bottom() - wt - r.h) / 2;
    return r;
}

static ui_rect kpower_menu_row(const ui_rect *c, int i) {
    ui_rect row = { c->x + 16, c->y + 60 + i * 54, c->w - 32, 46 };
    return row;
}

static const char *kpower_menu_label(int i) {
    if (i == 0) return "Power off";
    if (i == 1) return "Reboot";
    return "Cancel";
}

static void kpower_menu_activate(int i) {
    g_kpower_menu = 0;
    if (i == 0) g_pending_action = ACT_SHUTDOWN;
    else if (i == 1) g_pending_action = ACT_REBOOT;
    dirty_all();
}

void gui_kpower_menu_render(void) {
    if (!g_kpower_menu) return;

    ui_rect c = kpower_menu_rect();
    ui_shadow(c, 18, 12);
    ui_round_panel(c, 16, C_BORDER, C_MENU_BG);
    ui_text_transparent(c.x + 24, c.y + 20, "POWER", C_DIM);

    for (int i = 0; i < KPOWER_MENU_ITEMS; i++) {
        ui_rect row = kpower_menu_row(&c, i);
        int hot = g_point_in(&row, g_mx, g_my) || g_kpower_sel == i;
        ui_round_panel(row, 10, hot ? C_ACCENT : C_PANEL, C_PANEL);
        ui_text_transparent(row.x + 18, row.y + 7, kpower_menu_label(i), C_TEXT);
    }
}

int gui_kpower_menu_active(void) {
    return g_kpower_menu;
}

/* 返回 1 表示这次点击已被电源菜单吃掉 */
int gui_kpower_menu_click(int x, int y) {
    if (!g_kpower_menu) return 0;

    ui_rect c = kpower_menu_rect();
    if (!g_point_in(&c, x, y)) {
        g_kpower_menu = 0;
        dirty_all();
        return 1;
    }

    for (int i = 0; i < KPOWER_MENU_ITEMS; i++) {
        ui_rect row = kpower_menu_row(&c, i);
        if (!g_point_in(&row, x, y)) continue;
        kpower_menu_activate(i);
        return 1;
    }
    return 1;
}

/* 返回 1 表示按键已被电源菜单吃掉 */
int gui_kpower_menu_key(char key) {
    if (!g_kpower_menu) return 0;

    if (key == 27) {
        g_kpower_menu = 0;
        dirty_all();
        return 1;
    }
    if (key == (char)0xF6) {                 /* 上 */
        g_kpower_sel = (g_kpower_sel + KPOWER_MENU_ITEMS - 1) % KPOWER_MENU_ITEMS;
        dirty_all();
        return 1;
    }
    if (key == (char)0xF7) {                 /* 下 */
        g_kpower_sel = (g_kpower_sel + 1) % KPOWER_MENU_ITEMS;
        dirty_all();
        return 1;
    }
    if (key == '\r' || key == '\n') {
        kpower_menu_activate(g_kpower_sel);
        return 1;
    }
    return 1;                                /* 菜单打开时吞掉其它按键 */
}

/* 无焦点窗口时打开菜单（桌面 Alt+F4） */
void gui_kpower_menu_open(void) {
    g_kpower_menu = 1;
    g_kpower_sel = 0;
    dirty_all();
}

/* ============================================================
 * 桌面标题排版
 * ------------------------------------------------------------
 * 字宽按像素算：ASCII 16px、汉字 32px（与 gui_text_n 一致）。
 * 按像素宽度断行，中文可以在任意字之间断；被行数上限截断时，
 * 最后一行预留 48px 补 "..."，避免文字压到格子外。
 * 选中项会以 max_lines=0 调用，展开显示完整名称。
 * ============================================================ */

#define DESK_WRAP_MAX_LINES 16

struct DeskWrap {
    int start[DESK_WRAP_MAX_LINES];
    int len[DESK_WRAP_MAX_LINES];
    int width[DESK_WRAP_MAX_LINES];
    int count;
    int truncated;
};

static int desk_glyph_w(uint32_t cp) {
    int w = utf32_width(cp);
    if (w <= 0) return 0;
    return w * 16;
}

static void desk_wrap(const char *s, int max_px, int max_lines, struct DeskWrap *out) {
    out->count = 0;
    out->truncated = 0;
    if (!s || !s[0] || max_px <= 0) return;

    int len = 0;
    while (s[len]) len++;

    int i = 0;
    while (i < len && out->count < DESK_WRAP_MAX_LINES) {
        int start = i;
        int width = 0;
        int j = i;
        int word_end = -1;      /* 最后一个空格之后的位置 */
        int word_width = 0;

        while (j < len) {
            uint32_t cp = 0;
            int used = utf8_decode((const uint8_t *)s + j, len - j, &cp);
            if (used <= 0) { j++; continue; }
            int w = desk_glyph_w(cp);
            if (w == 0) { j += used; continue; }
            if (width + w > max_px) break;
            width += w;
            j += used;
            if (cp == ' ') {
                word_end = j;
                word_width = width;
            }
        }

        /* 行尾还压着下一个词时，优先退回最后一个空格处断行，
         * 避免把单词从中间劈开（"Saylter OS" 不该拆成 "Saylter O"/"S"）。
         * 单词本身比整行还宽（如 "Terminal" 在窄格里）时无空格可退，
         * 仍按字符切分，由调用方在最后一行补省略号。 */
        if (j < len && j > start && s[j - 1] != ' ' &&
            word_end > start) {
            j = word_end;
            width = word_width;
        }

        /* 单个字比整行还宽时也要吃掉它，避免死循环。 */
        if (j == start) {
            uint32_t cp = 0;
            int used = utf8_decode((const uint8_t *)s + start, len - start, &cp);
            if (used <= 0) j = start + 1;
            else { j = start + used; width = desk_glyph_w(cp); }
        }

        out->start[out->count] = start;
        out->len[out->count] = j - start;
        out->width[out->count] = width;
        out->count++;
        i = j;

        if (max_lines > 0 && out->count >= max_lines) {
            if (i < len) out->truncated = 1;
            break;
        }
    }
}

static void desk_draw_line(const char *s, int start, int len, int x, int y,
                           uint32_t color) {
    int i = start;
    int end = start + len;
    int px = x;

    while (i < end) {
        uint32_t cp = 0;
        int used = utf8_decode((const uint8_t *)s + i, end - i, &cp);
        if (used <= 0) { i++; continue; }
        int w = utf32_width(cp);
        if (w <= 0) { i += used; continue; }

        if (w == 2) {
            vbe_draw_cjk_transparent((uint16_t)px, (uint16_t)y, cp, color);
            px += 32;
        } else {
            char one[2];
            one[0] = (char)cp;
            one[1] = '\0';
            ui_text_transparent(px, y, one, color);
            px += 16;
        }
        i += used;
    }
}

/* 居中折行绘制；返回占用高度（像素）。max_lines <= 0 表示不限制。 */
static int desk_draw_label(const char *s, int cx, int y, int max_px,
                           int max_lines, uint32_t color) {
    struct DeskWrap wrap;
    desk_wrap(s, max_px, max_lines, &wrap);
    if (wrap.count == 0) return 0;

    for (int line = 0; line < wrap.count; line++) {
        int start = wrap.start[line];
        int len = wrap.len[line];
        int width = wrap.width[line];
        int is_last = (line == wrap.count - 1);

        if (is_last && wrap.truncated) {
            /* 为 "..." 留出 48px：从尾部回退整字符。 */
            while (len > 0 && width + 48 > max_px) {
                int cut = len - 1;
                while (cut > 0 && ((unsigned char)s[start + cut] & 0xC0) == 0x80) cut--;
                len = cut;
                width = 0;
                int k = 0;
                while (k < len) {
                    uint32_t cp = 0;
                    int used = utf8_decode((const uint8_t *)s + start + k, len - k, &cp);
                    if (used <= 0) { k++; continue; }
                    width += desk_glyph_w(cp);
                    k += used;
                }
            }
        }

        int line_w = width + ((is_last && wrap.truncated) ? 48 : 0);
        int lx = cx - line_w / 2;

        desk_draw_line(s, start, len, lx, y + line * GUI_DESK_LABEL_H, color);

        if (is_last && wrap.truncated) {
            ui_text_transparent(lx + width, y + line * GUI_DESK_LABEL_H, "...", color);
        }
    }

    return wrap.count * GUI_DESK_LABEL_H;
}

static int desk_is_dir(const struct GuiDeskEntry *e) {
    return e->type == GUI_DIR_DIR;
}

/* 排序：desktop.ini 登记的条目按 Order 升序排最前；未登记项目录优先，
 * 再按文件名。这样自动生成的 Files 永远第一，拖动后的顺序也能保持。 */
static int desk_less(const struct GuiDeskEntry *a, const struct GuiDeskEntry *b) {
    int ao = a->order >= 0 ? a->order : 1000;
    int bo = b->order >= 0 ? b->order : 1000;
    if (ao != bo) return ao < bo;

    int ad = desk_is_dir(a);
    int bd = desk_is_dir(b);
    if (ad != bd) return ad > bd;
    return g_strcasecmp(a->file, b->file) < 0;
}

/* ============================================================
 * desktop.ini：桌面顺序
 * ------------------------------------------------------------
 * 这是我们自己的隐藏配置文件（Windows 上的 desktop.ini 不记录位置）：
 *   [Desktop]
 *   Version=1
 *   Order=files.slyk,terminal.slyk,browser.slyk,settings.slyk
 *
 * 只记录顺序，不碰快捷方式内容；.lnk 是外来文件，不可能安全改写，
 * 所以顺序统一放在这里。以后要加壁纸、分组、栅格密度，继续往这个
 * 文件里加键即可，不用改快捷方式格式。
 * ============================================================ */

#define DESK_INI_MAX 1024

static int desk_ci_prefix(const char *s, const char *prefix) {
    while (*prefix) {
        char a = *s;
        char b = *prefix;
        if (a >= 'A' && a <= 'Z') a = (char)(a - 'A' + 'a');
        if (b >= 'A' && b <= 'Z') b = (char)(b - 'A' + 'a');
        if (a != b) return 0;
        s++;
        prefix++;
    }
    return 1;
}

static int desk_ci_eq_n(const char *s, const char *t, int n) {
    for (int i = 0; i < n; i++) {
        char a = s[i];
        char b = t[i];
        if (a >= 'A' && a <= 'Z') a = (char)(a - 'A' + 'a');
        if (b >= 'A' && b <= 'Z') b = (char)(b - 'A' + 'a');
        if (a != b) return 0;
        if (a == '\0') return 1;
    }
    return s[n] == '\0';
}

static int desk_ini_read(char *buf, int cap) {
    char path[512];
    fm_join(path, (int)sizeof(path), g_desk_path, GUI_DESK_INI);

    void *fh = slyzfs_open(path, "r");
    if (!fh) return 0;

    int n = 0;
    while (n < cap - 1) {
        int got = slyzfs_read(fh, (uint8_t *)buf + n, cap - 1 - n);
        if (got <= 0) break;
        n += got;
    }
    slyzfs_close(fh);
    buf[n] = '\0';
    return n;
}

static void desk_ini_load_ranks(void) {
    char buf[DESK_INI_MAX];
    if (desk_ini_read(buf, (int)sizeof(buf)) <= 0) return;

    int rank = 0;
    char *line = buf;

    while (*line) {
        char *end = line;
        while (*end && *end != '\n' && *end != '\r') end++;
        char saved = *end;
        *end = '\0';

        char *s = line;
        while (*s == ' ' || *s == '\t') s++;

        if (desk_ci_prefix(s, "Order=")) {
            char *p = s + 6;
            while (*p) {
                while (*p == ' ' || *p == '\t' || *p == ',') p++;

                char *start = p;
                while (*p && *p != ',') p++;
                char *stop = p;
                while (stop > start && (stop[-1] == ' ' || stop[-1] == '\t')) stop--;

                int len = (int)(stop - start);
                if (len > 0) {
                    for (int i = 0; i < g_desk_count; i++) {
                        if (g_desk[i].order >= 0) continue;
                        if (desk_ci_eq_n(g_desk[i].file, start, len)) {
                            g_desk[i].order = rank++;
                            break;
                        }
                    }
                }

                if (*p == ',') p++;
                else break;
            }
        }

        *end = saved;
        line = saved ? end + 1 : end;
        while (*line == '\r' || *line == '\n') line++;
    }
}

static void desk_ini_save(void) {
    char out[768];
    int p = 0;

    const char *head = "[Desktop]\nVersion=1\nOrder=";
    while (*head && p < 600) out[p++] = *head++;

    int first = 1;
    for (int i = 0; i < g_desk_count && p < 700; i++) {
        /* 目录也记录：拖动排序不应该在下次刷新时把目录甩到末尾。 */
        if (!first && p < 700) out[p++] = ',';
        first = 0;
        for (const char *q = g_desk[i].file; *q && p < 700; q++) out[p++] = *q;
    }
    out[p++] = '\n';

    char path[512];
    fm_join(path, (int)sizeof(path), g_desk_path, GUI_DESK_INI);

    void *fh = slyzfs_open(path, "w");
    if (!fh) return;
    slyzfs_write(fh, (const uint8_t *)out, p);
    slyzfs_close(fh);
}

/* ============================================================
 * 首启动自动生成桌面快捷方式
 * ------------------------------------------------------------
 * 只在 desktop.ini 不存在时生成一次。用户后来删掉的快捷方式不会被
 * 复活——配置文件的"已初始化"语义比"每次缺啥补啥"更重要。
 * ============================================================ */

struct DeskSeed {
    const char *file;
    const char *target;
    const char *name;
    const char *icon;
};

static const struct DeskSeed g_desk_seed[4] = {
    { "files.slyk",    "app:files",    "Files",    "files"    },
    { "terminal.slyk", "app:terminal", "Terminal", "terminal" },
    { "browser.slyk",  "app:browser",  "Browser",  "browser"  },
    { "settings.slyk", "app:settings", "Settings", "settings" }
};

static int desk_cat(char *dst, int cap, int *pos, const char *s) {
    int p = *pos;
    while (s && *s && p < cap - 1) dst[p++] = *s++;
    dst[p] = '\0';
    *pos = p;
    return p;
}

static void desk_write_seed(const char *home, int idx) {
    char path[512];
    fm_join(path, (int)sizeof(path), home, g_desk_seed[idx].file);

    struct GuiDirEntry ent;
    if (slyzfs_stat(path, &ent)) return;   /* 已存在：不覆盖用户改动 */

    char body[512];
    int p = 0;
    body[0] = '\0';

    desk_cat(body, (int)sizeof(body), &p, "[SLYK]\nVersion=1\n\n[Shortcut]\nTarget=");
    desk_cat(body, (int)sizeof(body), &p, g_desk_seed[idx].target);
    desk_cat(body, (int)sizeof(body), &p, "\nName=");
    desk_cat(body, (int)sizeof(body), &p, g_desk_seed[idx].name);
    desk_cat(body, (int)sizeof(body), &p, "\nIcon=");
    desk_cat(body, (int)sizeof(body), &p, g_desk_seed[idx].icon);
    desk_cat(body, (int)sizeof(body), &p, "\nArgs=\nWorkDir=\nOrder=");

    char num[4];
    int n = 0;
    int v = idx;
    if (v == 0) {
        num[n++] = '0';
    } else {
        char rev[4];
        int r = 0;
        while (v > 0 && r < 3) { rev[r++] = (char)('0' + v % 10); v /= 10; }
        while (r > 0) num[n++] = rev[--r];
    }
    num[n] = '\0';
    desk_cat(body, (int)sizeof(body), &p, num);
    desk_cat(body, (int)sizeof(body), &p, "\n");

    void *fh = slyzfs_open(path, "w");
    if (!fh) return;
    slyzfs_write(fh, (const uint8_t *)body, p);
    slyzfs_close(fh);
}

static void desk_ensure_shortcuts(void) {
    const struct AuthUser *u = auth_current();
    const char *home = (u && u->home[0]) ? u->home : "home\\root";

    char ini[512];
    fm_join(ini, (int)sizeof(ini), home, GUI_DESK_INI);

    struct GuiDirEntry ent;
    if (slyzfs_stat(ini, &ent)) return;

    for (int i = 0; i < 4; i++) desk_write_seed(home, i);

    char out[512];
    int p = 0;
    out[0] = '\0';
    desk_cat(out, (int)sizeof(out), &p, "[Desktop]\nVersion=1\nOrder=");
    for (int i = 0; i < 4; i++) {
        if (i > 0) desk_cat(out, (int)sizeof(out), &p, ",");
        desk_cat(out, (int)sizeof(out), &p, g_desk_seed[i].file);
    }
    desk_cat(out, (int)sizeof(out), &p, "\n");

    void *fh = slyzfs_open(ini, "w");
    if (!fh) return;
    slyzfs_write(fh, (const uint8_t *)out, p);
    slyzfs_close(fh);
}

static void desk_layout(void) {
    int x0 = gui_work_left() + 24;
    int y0 = gui_work_top() + 24;
    int avail_h = gui_work_bottom() - gui_work_top() - 48;

    /* 竖排、列优先：先向下排满一列，再开下一列（Windows 桌面习惯）。 */
    int rows = avail_h / GUI_DESK_CELL_H;
    if (rows < 1) rows = 1;

    for (int i = 0; i < g_desk_count; i++) {
        int c = i / rows;
        int r = i % rows;
        g_desk[i].r.x = x0 + c * GUI_DESK_CELL_W;
        g_desk[i].r.y = y0 + r * GUI_DESK_CELL_H;
        g_desk[i].r.w = GUI_DESK_CELL_W - 8;
        g_desk[i].r.h = GUI_DESK_CELL_H - 8;
    }
}

void gui_desk_refresh(void) {
    const struct AuthUser *u = auth_current();
    const char *home = (u && u->home[0]) ? u->home : "home\\root";
    g_copy(g_desk_path, home, (int)sizeof(g_desk_path));

    struct GuiDirEntry tmp[GUI_DESK_MAX];
    int n = slyzfs_list_dir(g_desk_path, tmp, GUI_DESK_MAX);
    if (n < 0) n = 0;
    if (n > GUI_DESK_MAX) n = GUI_DESK_MAX;

    g_desk_count = 0;
    for (int i = 0; i < n; i++) {
        /* desktop.ini 是桌面自己的配置文件，不作为图标显示。 */
        if (g_strcasecmp((const char *)tmp[i].name, GUI_DESK_INI) == 0) continue;

        struct GuiDeskEntry *e = &g_desk[g_desk_count];
        e->name[0] = '\0';
        e->file[0] = '\0';
        e->is_link = 0;
        e->order = -1;
        e->link_target[0] = '\0';
        e->link_icon[0] = '\0';
        e->link_args[0] = '\0';
        e->link_workdir[0] = '\0';

        g_copy(e->file, (const char *)tmp[i].name, (int)sizeof(e->file));
        g_copy(e->name, (const char *)tmp[i].name, (int)sizeof(e->name));
        e->type = tmp[i].type;

        if (shortcut_is(e->file)) {
            char full[512];
            fm_join(full, (int)sizeof(full), g_desk_path, e->file);

            struct ShortcutInfo info;
            if (shortcut_load(full, &info)) {
                e->is_link = (info.kind == SHORTCUT_KIND_LNK) ? 2 : 1;
                if (info.name[0]) g_copy(e->name, info.name, (int)sizeof(e->name));
                g_copy(e->link_target, info.target, (int)sizeof(e->link_target));
                g_copy(e->link_icon, info.icon, (int)sizeof(e->link_icon));
                g_copy(e->link_args, info.args, (int)sizeof(e->link_args));
                g_copy(e->link_workdir, info.workdir, (int)sizeof(e->link_workdir));
                e->order = info.order;
            }
        }

        g_desk_count++;
    }

    /* desktop.ini 的顺序优先于快捷方式自带的 Order。 */
    desk_ini_load_ranks();

    for (int i = 1; i < g_desk_count; i++) {
        struct GuiDeskEntry key = g_desk[i];
        int j = i - 1;
        while (j >= 0 && desk_less(&key, &g_desk[j])) {
            g_desk[j + 1] = g_desk[j];
            j--;
        }
        g_desk[j + 1] = key;
    }

    desk_layout();
    g_desk_click_idx = -1;
    g_desk_expanded_idx = -1;
    g_desk_hover_idx = -1;
}

static void gui_desk_reset(void) {
    g_desk_menu = 0;
    g_desk_prompt = 0;
    g_desk_input[0] = '\0';
    g_desk_input_len = 0;
    g_desk_drag_idx = -1;
    g_desk_drag_active = 0;
    g_desk_msg[0] = '\0';
    /* 首启动生成桌面快捷方式；已有 desktop.ini 时是空操作。 */
    desk_ensure_shortcuts();
    gui_desk_refresh();
}

/* 右键菜单项定义。菜单尺寸完全由内容决定：宽度取最长文案，
 * 高度按项数增长，再夹在桌面可用区域内。这样中文/英文、不同
 * 字体宽度都不会出现文字被裁掉。 */
#define DESK_MENU_ITEMS 4
static const char *desk_menu_label(int i) {
    static const char *labels[DESK_MENU_ITEMS] = {
        "New File", "New Folder", "Refresh", "Open Home in Files"
    };
    return (i >= 0 && i < DESK_MENU_ITEMS) ? labels[i] : "";
}

static int desk_menu_width(void) {
    int w = 220;
    for (int i = 0; i < DESK_MENU_ITEMS; i++) {
        int tw = ui_text_width(LTR(desk_menu_label(i))) + 16 + 28;
        if (tw > w) w = tw;
    }

    int avail = gui_work_right() - gui_work_left() - 16;
    if (w > avail) w = avail;
    if (w < 160) w = 160;
    return w;
}

static ui_rect desk_menu_rect(void) {
    int w = desk_menu_width();
    int h = 16 + DESK_MENU_ITEMS * 38;

    int x = g_desk_menu_x;
    int y = g_desk_menu_y;
    if (x + w > gW - 8) x = gW - 8 - w;
    if (x < gui_work_left() + 4) x = gui_work_left() + 4;
    if (y + h > gui_work_bottom() - 8) y = gui_work_bottom() - 8 - h;
    if (y < gui_work_top() + 4) y = gui_work_top() + 4;
    return (ui_rect){ x, y, w, h };
}

static void gui_desk_menu_render(void) {
    ui_rect p = desk_menu_rect();

    ui_shadow(p, 12, 8);
    ui_round_panel(p, 12, C_BORDER, C_MENU_BG);

    for (int i = 0; i < DESK_MENU_ITEMS; i++) {
        ui_rect row = { p.x + 8, p.y + 8 + i * 38, p.w - 16, 34 };
        int hover = g_point_in(&row, g_mx, g_my);
        hunt_add(row);
        if (hover) ui_round_fill(row, 8, C_HOVER);
        ui_text_transparent(row.x + 14, row.y + 1, LTR(desk_menu_label(i)), C_TEXT);
    }

    g_desk_menu_x = p.x;
    g_desk_menu_y = p.y;
}

static ui_rect desk_prompt_card(void) {
    ui_rect c;
    c.w = 480;
    c.h = 210;
    int wl = gui_work_left(), wt = gui_work_top();
    c.x = wl + (gui_work_right() - wl - c.w) / 2;
    c.y = wt + (gui_work_bottom() - wt - c.h) / 2;
    return c;
}

static void gui_desk_prompt_render(void) {
    ui_rect c = desk_prompt_card();
    ui_shadow(c, 16, 10);
    ui_round_panel(c, 16, C_BORDER, C_MENU_BG);

    ui_text_transparent(c.x + 24, c.y + 16,
                        g_desk_prompt == 1 ? "NEW FILE" : "NEW FOLDER", C_DIM);

    ui_rect box = { c.x + 24, c.y + 60, c.w - 48, 44 };
    ui_round_panel(box, 10, C_ACCENT, C_PANEL);
    gui_text_n(box.x + 14, box.y + 7, g_desk_input, (box.w - 28) / 16, C_TEXT);
    if (((net_now_ms() / 500u) & 1u) == 0) {
        int cx = box.x + 14 + g_desk_input_len * 16;
        if (cx < box.x + box.w - 8) {
            vbe_fill_rect((uint16_t)cx, (uint16_t)(box.y + 10), 2, 24, C_ACCENT);
        }
    }

    ui_rect ok = { c.x + 24, c.y + 128, 180, 46 };
    ui_rect cancel = { c.x + 216, c.y + 128, 180, 46 };
    gui_button(ok, "Create", g_point_in(&ok, g_mx, g_my), 1);
    gui_button(cancel, "Cancel", g_point_in(&cancel, g_mx, g_my), 0);
}

static void desk_prompt_commit(void) {
    int kind = g_desk_prompt;
    g_desk_prompt = 0;

    if (g_desk_input_len == 0) return;

    char full[512];
    fm_join(full, (int)sizeof(full), g_desk_path, g_desk_input);

    if (kind == 1) {
        (void)slyzfs_create(full);
    } else {
        (void)slyzfs_mkdir(full);
    }

    gui_desk_refresh();
}

/* ============================================================
 * 快捷方式启动
 * ------------------------------------------------------------
 * Target 支持三种写法：
 *   app:<slug>          内置应用；
 *   system\apps\x.slyz  SlyzFS 路径；
 *   C:\...              Windows 路径，去掉盘符后在 SlyzFS 里找。
 * 找不到目标时只在桌面底部提示，不弹系统级错误框。
 * ============================================================ */

struct DeskAppMap {
    const char *slug;
    int         win;
};

static const struct DeskAppMap g_desk_apps[] = {
    { "files",      WIN_FILES    },
    { "terminal",   WIN_TERM     },
    { "editor",     WIN_EDITOR   },
    { "browser",    WIN_BROWSER  },
    { "settings",   WIN_SETTINGS },
    { "taskmgr",    WIN_TASKMGR  },
    { "calculator", WIN_CALC     },
    { "sylfault",   WIN_SLYZ     }
};

static void desk_notice(const char *text, uint32_t ms) {
    g_copy(g_desk_msg, text, (int)sizeof(g_desk_msg));
    g_desk_msg_until = net_now_ms() + ms;
}

static void desk_launch_shortcut(const struct GuiDeskEntry *e) {
    const char *t = e->link_target;
    if (!t[0]) {
        desk_notice("Shortcut has no target", 2500);
        return;
    }

    if (t[0] == 'a' && t[1] == 'p' && t[2] == 'p' && t[3] == ':') {
        const char *slug = t + 4;
        for (int i = 0; i < (int)(sizeof(g_desk_apps) / sizeof(g_desk_apps[0])); i++) {
            if (g_strcasecmp(slug, g_desk_apps[i].slug) != 0) continue;
            win_open(g_desk_apps[i].win);
            g_focus = g_desk_apps[i].win;
            return;
        }
        desk_notice("Unknown built-in application", 2500);
        return;
    }

    char path[256];
    g_copy(path, t, (int)sizeof(path));

    /* C:\system\apps\calc.exe → system\apps\calc.exe */
    if (path[0] && path[1] == ':' && (path[2] == '\\' || path[2] == '/')) {
        char stripped[256];
        g_copy(stripped, path + 3, (int)sizeof(stripped));
        g_copy(path, stripped, (int)sizeof(path));
    }
    for (int i = 0; path[i]; i++) {
        if (path[i] == '/') path[i] = '\\';
    }

    struct GuiDirEntry ent;
    if (!slyzfs_stat(path, &ent) || ent.type == GUI_DIR_DIR) {
        desk_notice("Shortcut target not found", 3000);
        return;
    }

    if (gui_ext_is(path, ".slyz")) {
        int win = gui_app_open_path(path);
        if (win >= 0) {
            win_open(win);
            g_focus = win;
        } else {
            desk_notice("Cannot start application", 3000);
        }
    } else if (gui_ext_is(path, ".mp3")) {
        gui_open_media(path);
    } else if (gui_ext_is(path, ".exe")) {
        if (!gui_pe_launch(path)) desk_notice("Cannot start executable", 3000);
    } else {
        gui_editor_open(path);
        win_open(WIN_EDITOR);
    }
}

/* ============================================================
 * 桌面拖动排序
 * ------------------------------------------------------------
 * 按下只记录候选，移动超过 6px 才进入拖动；松手时按指针所在格子
 * 重排，并把新顺序写进 desktop.ini。单击（未移动）不影响顺序。
 * ============================================================ */

static void gui_desk_drag_begin(int idx, int x, int y) {
    g_desk_drag_idx = idx;
    g_desk_drag_active = 0;
    g_desk_drag_x = x;
    g_desk_drag_y = y;
    g_desk_drag_start_x = x;
    g_desk_drag_start_y = y;
}

static void gui_desk_drag_update(int x, int y) {
    if (g_desk_drag_idx < 0) return;

    g_desk_drag_x = x;
    g_desk_drag_y = y;

    if (!g_desk_drag_active) {
        int dx = x - g_desk_drag_start_x;
        int dy = y - g_desk_drag_start_y;
        if (dx < 0) dx = -dx;
        if (dy < 0) dy = -dy;
        if (dx >= GUI_DESK_DRAG_PX || dy >= GUI_DESK_DRAG_PX) {
            g_desk_drag_active = 1;
        }
    }

    if (g_desk_drag_active) dirty_all();
}

static int desk_slot_at(int x, int y) {
    for (int i = 0; i < g_desk_count; i++) {
        if (g_point_in(&g_desk[i].r, x, y)) return i;
    }
    return -1;
}

static void gui_desk_drag_end(void) {
    int idx = g_desk_drag_idx;
    int active = g_desk_drag_active;

    g_desk_drag_idx = -1;
    g_desk_drag_active = 0;

    if (idx < 0 || idx >= g_desk_count) return;
    if (!active) return;

    int target = desk_slot_at(g_desk_drag_x, g_desk_drag_y);
    if (target < 0 || target == idx) {
        dirty_all();
        return;
    }

    struct GuiDeskEntry moved = g_desk[idx];
    if (target > idx) {
        for (int i = idx; i < target; i++) g_desk[i] = g_desk[i + 1];
    } else {
        for (int i = idx; i > target; i--) g_desk[i] = g_desk[i - 1];
    }
    g_desk[target] = moved;

    /* 拖动结果就是新顺序，写回 desktop.ini 后重新布局。 */
    for (int i = 0; i < g_desk_count; i++) g_desk[i].order = i;
    desk_ini_save();
    gui_desk_refresh();
    dirty_all();
}

static void gui_desk_click(int x, int y) {
    if (g_desk_prompt) {
        ui_rect c = desk_prompt_card();
        ui_rect ok = { c.x + 24, c.y + 128, 180, 46 };
        ui_rect cancel = { c.x + 216, c.y + 128, 180, 46 };

        if (g_point_in(&ok, x, y)) {
            desk_prompt_commit();
        } else if (g_point_in(&cancel, x, y)) {
            g_desk_prompt = 0;
        }
        return;
    }

    if (g_desk_menu) {
        ui_rect p = desk_menu_rect();
        if (!g_point_in(&p, x, y)) {
            g_desk_menu = 0;
            return;
        }
        for (int i = 0; i < DESK_MENU_ITEMS; i++) {
            ui_rect row = { p.x + 8, p.y + 8 + i * 38, p.w - 16, 34 };
            if (!g_point_in(&row, x, y)) continue;

            g_desk_menu = 0;
            if (i == 0 || i == 1) {
                g_desk_prompt = (i == 0) ? 1 : 2;
                g_desk_input_len = 0;
                g_desk_input[0] = '\0';
            } else if (i == 2) {
                gui_desk_refresh();
            } else {
                gui_files_open(g_desk_path);
                win_open(WIN_FILES);
            }
            return;
        }
        return;
    }

    /* 图标：单击选中，双击打开；空白处右键弹出菜单 */
    br_log_num("desk", "count", g_desk_count);
    if (g_desk_count > 0) {
        br_log_two("desk r0", "x", g_desk[0].r.x, "y", g_desk[0].r.y);
        br_log_two("desk r0", "w", g_desk[0].r.w, "h", g_desk[0].r.h);
    }

    for (int i = 0; i < g_desk_count; i++) {
        if (!g_point_in(&g_desk[i].r, x, y)) continue;

        uint32_t now = net_now_ms();
        int dbl = (g_desk_click_idx == i) && (now - g_desk_click_ms < 420u);
        br_log_two("desk hit", "idx", i, "dbl", dbl);
        g_desk_click_idx = i;
        g_desk_click_ms = now;

        if (!dbl) {
            /* 单击选中：标题超过两行时展开显示全文（Windows 行为）。 */
            g_desk_expanded_idx = i;
            gui_desk_drag_begin(i, x, y);
            return;
        }

        char full[512];
        fm_join(full, (int)sizeof(full), g_desk_path, g_desk[i].file);

        if (desk_is_dir(&g_desk[i])) {
            gui_files_open(full);
            win_open(WIN_FILES);
        } else if (g_desk[i].is_link) {
            desk_launch_shortcut(&g_desk[i]);
        } else if (gui_ext_is(full, ".mp3")) {
            gui_open_media(full);
        } else if (gui_slyz_is_program(full)) {
            int win = gui_app_open_path(full);
            if (win >= 0) {
                win_open(win);
                g_focus = win;
            }
        } else {
            gui_editor_open(full);
            win_open(WIN_EDITOR);
        }
        return;
    }

    g_desk_click_idx = -1;
    g_desk_expanded_idx = -1;

    /* 左键点桌面空白处只关闭已打开的菜单。
     * 右键菜单必须由右键上升沿触发，见 gui_desktop_rclick。 */
    g_desk_menu = 0;
}

/* 桌面右键：空白处弹出菜单；图标上右键选中图标后弹出；
 * 菜单已打开时，右键在菜单内等同执行该项，在菜单外则关闭。 */
static void gui_desktop_rclick(int x, int y) {
    if (gui_dialog_active()) {
        return;
    }
    if (g_desk_prompt) {
        g_desk_prompt = 0;
        return;
    }

    /* 任务栏右键菜单打开时：右键只关闭它 */
    if (g_tb_menu) {
        gui_tb_menu_close();
        return;
    }

    /* 任务栏/搜索/电源/用户/网络/时间/溢出弹出层打开时，右键先关闭它们 */
    if (g_power_menu || g_user_menu || g_net_menu || g_search_open ||
        g_time_menu || g_tb_overflow) {
        g_power_menu = 0;
        g_user_menu = 0;
        g_net_menu = 0;
        g_search_open = 0;
        g_time_menu = 0;
        g_tb_overflow = 0;
        return;
    }

    if (g_desk_menu) {
        ui_rect p = desk_menu_rect();
        if (g_point_in(&p, x, y)) {
            gui_desk_click(x, y);
        } else {
            g_desk_menu = 0;
        }
        return;
    }

    /* 原生应用窗口（含 PE 图形程序）：右键先交给应用，
     * 应用可以弹自己的 TrackPopupMenu 菜单。 */
    if (g_wins[WIN_EXTERNAL].open && !g_wins[WIN_EXTERNAL].minimized &&
        g_ext_host && g_ext_host->rclick &&
        win_topmost_at(x, y) == WIN_EXTERNAL) {
        ui_rect ec = win_content_rect(&g_wins[WIN_EXTERNAL].r);
        if (g_point_in(&ec, x, y)) {
            g_ext_host->rclick(x - ec.x, y - ec.y);
            dirty_window(WIN_EXTERNAL);
            return;
        }
    }

    /* 任务栏图标右键：打开"打开/取消固定"或"关闭/结束任务/固定"菜单 */
    if (gui_in_taskbar(x, y)) {
        gui_taskbar_rclick(x, y);
        return;
    }

    /* 右键落在窗口上：关闭桌面菜单，不做窗口级右键菜单 */
    if (win_topmost_at(x, y) >= 0) return;

    for (int i = 0; i < g_desk_count; i++) {
        if (!g_point_in(&g_desk[i].r, x, y)) continue;
        g_desk_click_idx = i;
        g_desk_menu = 1;
        g_desk_menu_x = x;
        g_desk_menu_y = y;
        return;
    }

    g_desk_click_idx = -1;
    g_desk_menu = 1;
    g_desk_menu_x = x;
    g_desk_menu_y = y;
}

static int gui_desk_modal(void) {
    return g_desk_prompt != 0;
}

static int gui_desk_key(char key) {
    if (!g_desk_prompt) {
        if (g_desk_menu && key == 27) {
            g_desk_menu = 0;
            return 1;
        }
        return 0;
    }

    if (key == 27) {
        g_desk_prompt = 0;
        return 1;
    }
    if (key == '\r' || key == '\n') {
        desk_prompt_commit();
        return 1;
    }
    if (key == '\b' || key == 127) {
        if (g_desk_input_len > 0) {
            g_desk_input_len--;
            g_desk_input[g_desk_input_len] = '\0';
        }
        return 1;
    }
    if ((unsigned char)key >= 32 && (unsigned char)key < 127) {
        if (g_desk_input_len < 40) {
            g_desk_input[g_desk_input_len++] = key;
            g_desk_input[g_desk_input_len] = '\0';
        }
        return 1;
    }
    return 1;
}

/* 计算标题占用尺寸：高亮框跟随内容收缩，而不是固定格子大小。 */
static void desk_measure_label(const struct GuiDeskEntry *e, int expanded,
                               int *box_w, int *label_h) {
    int max_px = GUI_DESK_CELL_W - 16;
    int max_lines = expanded ? 0 : GUI_DESK_LABEL_LINES;

    struct DeskWrap wrap;
    desk_wrap(e->name, max_px, max_lines, &wrap);

    int w = GUI_DESK_ICON;
    for (int i = 0; i < wrap.count; i++) {
        int lw = wrap.width[i] +
                 ((i == wrap.count - 1 && wrap.truncated) ? 48 : 0);
        if (lw > w) w = lw;
    }

    /* 高亮框 = 内容宽 + 16px 内边距，必须留在格子内，否则居中会把
     * 背景推到相邻格上（表现为"只覆盖左边"）。 */
    if (w > GUI_DESK_CELL_W - 8 - 16) w = GUI_DESK_CELL_W - 8 - 16;

    *box_w = w + 16;
    *label_h = wrap.count * GUI_DESK_LABEL_H;
}

static void desk_draw_entry(int i, int expanded) {
    struct GuiDeskEntry *e = &g_desk[i];
    ui_rect r = e->r;

    int box_w = 0;
    int label_h = 0;
    desk_measure_label(e, expanded, &box_w, &label_h);

    int box_h = 8 + GUI_DESK_ICON + 8 + label_h + 8;
    ui_rect hl = { r.x + (r.w - box_w) / 2, r.y, box_w, box_h };

    int selected = (g_desk_click_idx == i);
    int hover = g_point_in(&r, g_mx, g_my);

    if (selected) {
        ui_round_fill(hl, 10, C_SEL);
    } else if (hover) {
        ui_round_fill(hl, 10, C_HOVER);
    }

    int ix = r.x + (r.w - GUI_DESK_ICON) / 2;
    int iy = r.y + 8;

    if (desk_is_dir(e)) {
        icon_folder(ix, iy, GUI_DESK_ICON, C_WARN);
    } else if (e->is_link) {
        const char *ic = e->link_icon[0] ? e->link_icon : e->file;
        if (!gui_icon_draw_named(ic, ix, iy, GUI_DESK_ICON, C_ACCENT3)) {
            icon_file(ix, iy, GUI_DESK_ICON, C_ACCENT3);
        }
    } else {
        icon_file(ix, iy, GUI_DESK_ICON, C_DIM);
    }

    desk_draw_label(e->name, r.x + r.w / 2, iy + GUI_DESK_ICON + 8,
                    GUI_DESK_CELL_W - 16,
                    expanded ? 0 : GUI_DESK_LABEL_LINES,
                    selected ? 0xFFFFFF : C_TEXT);
}

/* 条目的实际绘制范围（图标 + 标题 + 内边距）。悬停脏矩形用它，
 * 只重绘受影响的图标，不动整屏。 */
static void desk_entry_box(int i, ui_rect *out) {
    struct GuiDeskEntry *e = &g_desk[i];
    int expanded = (g_desk_expanded_idx == i) ? 1 : 0;

    int box_w = 0;
    int label_h = 0;
    desk_measure_label(e, expanded, &box_w, &label_h);

    out->x = e->r.x + (e->r.w - box_w) / 2 - 2;
    out->y = e->r.y - 2;
    out->w = box_w + 4;
    out->h = 8 + GUI_DESK_ICON + 8 + label_h + 8 + 4;
}

void gui_desk_render(void) {
    /* 普通条目先画；拖动中的与被展开的留到最后，保证压在最上层。 */
    for (int i = 0; i < g_desk_count; i++) {
        if (g_desk_drag_active && i == g_desk_drag_idx) continue;
        if (i == g_desk_expanded_idx) continue;
        desk_draw_entry(i, 0);
    }

    if (g_desk_expanded_idx >= 0 && g_desk_expanded_idx < g_desk_count &&
        !(g_desk_drag_active && g_desk_expanded_idx == g_desk_drag_idx)) {
        desk_draw_entry(g_desk_expanded_idx, 1);
    }

    /* 拖动中的图标跟随指针。 */
    if (g_desk_drag_active && g_desk_drag_idx >= 0 &&
        g_desk_drag_idx < g_desk_count) {
        struct GuiDeskEntry *e = &g_desk[g_desk_drag_idx];
        int icon = GUI_DESK_ICON;
        int ix = g_desk_drag_x - icon / 2;
        int iy = g_desk_drag_y - icon / 2;

        if (desk_is_dir(e)) {
            icon_folder(ix, iy, icon, C_WARN);
        } else if (e->is_link) {
            const char *ic = e->link_icon[0] ? e->link_icon : e->file;
            if (!gui_icon_draw_named(ic, ix, iy, icon, C_ACCENT3)) {
                icon_file(ix, iy, icon, C_ACCENT3);
            }
        } else {
            icon_file(ix, iy, icon, C_DIM);
        }

        desk_draw_label(e->name, g_desk_drag_x, iy + icon + 4,
                        GUI_DESK_CELL_W - 16, 1, 0xFFFFFF);
    }

    /* 快捷方式目标缺失等短提示。 */
    if (g_desk_msg[0] && net_now_ms() < g_desk_msg_until) {
        int cx = gui_work_left() + (gui_work_right() - gui_work_left()) / 2;
        int cy = gui_work_bottom() - 48;
        gui_text_center(g_desk_msg, cx, cy, C_WARN);
    }

    if (g_desk_menu) gui_desk_menu_render();
    if (g_desk_prompt) gui_desk_prompt_render();
}

/* ============================================================
 * Slyz GUI 程序运行时
 * ------------------------------------------------------------
 * 首行为 "#gui" 的 .slyz 文件是声明式界面程序：
 *   #gui
 *   title "My App"
 *   size 560 460
 *   label "Hello"
 *   input name "Your name"
 *   button "Say hi" -> set:Hi {name}
 *   button "Date"   -> shell:date
 *   button "Close"  -> close
 *   space 8
 *   hr
 * 内核在独立窗口里渲染控件，按钮点击时执行动作：
 *   close            关闭窗口
 *   set:<text>       把文本追加到输出区（支持 {输入框名} 替换）
 *   open:<path>      在文件管理器 / 编辑器里打开
 *   shell:<command>  执行 shell 命令（非交互模式），输出进输出区
 * 解析失败或文件不合法时给出明确提示，不会静默失败。
 * ============================================================ */

#define GUI_SLZ_MAX        32
#define GUI_SLZ_LOG        4096
#define GUI_SLZ_SRC        16384

enum {
    SLZ_LABEL = 0,
    SLZ_BUTTON,
    SLZ_INPUT,
    SLZ_SPACE,
    SLZ_HR
};

struct SlzCtl {
    int     kind;
    char    text[96];
    char    action[80];
    char    name[32];
    char    value[64];
    int     value_len;
    ui_rect r;
};

static struct SlzCtl g_slz[GUI_SLZ_MAX];
static int      g_slz_count = 0;
static char     g_slz_title[64];
static int      g_slz_w = 560;
static int      g_slz_h = 480;
static char     g_slz_path[256];
static char     g_slz_log[GUI_SLZ_LOG];
static int      g_slz_log_len = 0;
static int      g_slz_focus = -1;
static int      g_slz_ready = 0;
static int      g_slz_kind = 0;   /* 窗口内容类型：1 = Slyz，0 = 旧内容 */

static void slz_log_clear(void) {
    g_slz_log[0] = '\0';
    g_slz_log_len = 0;
}

static void slz_log_append(const char *s, int len) {
    for (int i = 0; i < len; i++) {
        if (g_slz_log_len >= GUI_SLZ_LOG - 1) {
            /* 满了就丢弃最前面的 1/4，保留最近的输出 */
            int drop = GUI_SLZ_LOG / 4;
            for (int k = 0; k < g_slz_log_len - drop; k++) {
                g_slz_log[k] = g_slz_log[k + drop];
            }
            g_slz_log_len -= drop;
        }
        g_slz_log[g_slz_log_len++] = s[i];
    }
    g_slz_log[g_slz_log_len] = '\0';
}

static void slz_sink(const char *s, int len) {
    slz_log_append(s, len);
}

/* 读取引号字符串；没有引号时读到行尾 */
static const char *slz_arg(const char *p, char *out, int cap) {
    int n = 0;

    while (*p == ' ' || *p == '\t') p++;

    if (*p == '"') {
        p++;
        while (*p && *p != '"' && n < cap - 1) out[n++] = *p++;
        if (*p == '"') p++;
    } else {
        while (*p && *p != ' ' && *p != '\t' && n < cap - 1) out[n++] = *p++;
    }

    out[n] = '\0';
    return p;
}

static int slz_int(const char **pp, int def) {
    const char *p = *pp;
    int v = 0;
    int digits = 0;

    while (*p == ' ' || *p == '\t') p++;
    while (*p >= '0' && *p <= '9' && digits < 6) {
        v = v * 10 + (*p - '0');
        p++;
        digits++;
    }
    *pp = p;
    return digits > 0 ? v : def;
}

static int slz_starts(const char *line, const char *word) {
    int n = g_strlen(word);
    for (int i = 0; i < n; i++) {
        if (g_lower((unsigned char)line[i]) != word[i]) return 0;
    }
    return 1;
}

/* 解析源文本，成功返回 1 */
static int slz_parse(const char *src, int len) {
    g_slz_count = 0;
    g_slz_title[0] = '\0';
    g_copy(g_slz_title, "Slyz GUI", (int)sizeof(g_slz_title));
    g_slz_w = 560;
    g_slz_h = 480;

    int i = 0;

    /* 第一行必须是 #gui */
    while (i < len && (src[i] == ' ' || src[i] == '\t')) i++;
    if (i + 4 > len || src[i] != '#' ||
        g_lower((unsigned char)src[i + 1]) != 'g' ||
        g_lower((unsigned char)src[i + 2]) != 'u' ||
        g_lower((unsigned char)src[i + 3]) != 'i') {
        return 0;
    }
    while (i < len && src[i] != '\n') i++;
    if (i < len) i++;

    while (i < len) {
        int start = i;
        while (i < len && src[i] != '\n') i++;
        int line_len = i - start;
        if (i < len) i++;

        while (line_len > 0 && (src[start] == ' ' || src[start] == '\t')) {
            start++;
            line_len--;
        }
        while (line_len > 0 && (src[start + line_len - 1] == '\r' ||
                                src[start + line_len - 1] == ' ')) {
            line_len--;
        }
        if (line_len == 0 || src[start] == '#') continue;

        char line[200];
        int n = line_len < (int)sizeof(line) - 1 ? line_len : (int)sizeof(line) - 1;
        for (int k = 0; k < n; k++) line[k] = src[start + k];
        line[n] = '\0';

        const char *p = line;

        if (slz_starts(line, "title")) {
            p += 5;
            slz_arg(p, g_slz_title, (int)sizeof(g_slz_title));
        } else if (slz_starts(line, "size")) {
            p += 4;
            g_slz_w = slz_int(&p, 560);
            g_slz_h = slz_int(&p, 480);
            if (g_slz_w < 360) g_slz_w = 360;
            if (g_slz_h < 260) g_slz_h = 260;
        } else if (g_slz_count < GUI_SLZ_MAX) {
            struct SlzCtl *c = &g_slz[g_slz_count];

            if (slz_starts(line, "label")) {
                c->kind = SLZ_LABEL;
                slz_arg(p + 5, c->text, (int)sizeof(c->text));
                g_slz_count++;
            } else if (slz_starts(line, "input")) {
                c->kind = SLZ_INPUT;
                p = slz_arg(p + 5, c->name, (int)sizeof(c->name));
                slz_arg(p, c->text, (int)sizeof(c->text));
                c->value_len = 0;
                c->value[0] = '\0';
                g_slz_count++;
            } else if (slz_starts(line, "button")) {
                c->kind = SLZ_BUTTON;
                p = slz_arg(p + 6, c->text, (int)sizeof(c->text));
                while (*p == ' ' || *p == '\t') p++;
                if (p[0] == '-' && p[1] == '>') p += 2;
                slz_arg(p, c->action, (int)sizeof(c->action));
                g_slz_count++;
            } else if (slz_starts(line, "space")) {
                c->kind = SLZ_SPACE;
                p += 5;
                c->value_len = slz_int(&p, 8);
                g_slz_count++;
            } else if (slz_starts(line, "hr")) {
                c->kind = SLZ_HR;
                g_slz_count++;
            }
        }
    }

    return 1;
}

void gui_slyz_req_size(int *w, int *h) {
    if (!g_slz_ready) return;
    if (w) *w = g_slz_w;
    if (h) *h = g_slz_h;
}

static int gui_slyz_is_program(const char *path) {    void *fh = slyzfs_open(path, "r");
    if (!fh) return 0;

    uint8_t head[8];
    int n = slyzfs_read(fh, head, 8);
    slyzfs_close(fh);

    /* 两种二进制头都算独立应用：
     *   SLYZBIN\0  v2 字节码
     *   SLYZ3BIN   v3 字节码（声明式 screen）
     * 旧的 #gui 文本程序已不再识别：双击时应启动独立应用窗口，
     * 而不是把二进制当文本丢进编辑器。 */
    if (n < 8) return 0;

    if (head[0] == 'S' && head[1] == 'L' && head[2] == 'Y' && head[3] == 'Z' &&
        head[4] == 'B' && head[5] == 'I' && head[6] == 'N' && head[7] == 0) {
        return 1;
    }

    return head[0] == 'S' && head[1] == 'L' && head[2] == 'Y' && head[3] == 'Z' &&
           head[4] == '3' && head[5] == 'B' && head[6] == 'I' && head[7] == 'N';
}

/* 从路径取出不含目录与扩展名的文件名，用于把 .slyz 绑定到窗口 */
static void slyz_stem(const char *path, char *out, int cap) {
    const char *base = path;
    for (const char *p = path; p && *p; p++) {
        if (*p == '\\' || *p == '/') base = p + 1;
    }

    int n = 0;
    while (base[n] && base[n] != '.' && n < cap - 1) {
        out[n] = base[n];
        n++;
    }
    out[n] = '\0';
}

/* 启动一个 SLYZ 程序并返回它占用的窗口；失败返回 -1。
 * 已知应用映射到桌面固定的窗口 id，未知程序使用通用 Slyz 窗口。 */
static int gui_app_open_path_arg(const char *path, const char *arg) {
    if (!path || !*path) return -1;

    char stem[64];
    slyz_stem(path, stem, (int)sizeof(stem));

    int win = WIN_SLYZ;
    if (g_strcmp(stem, "calc") == 0) win = WIN_CALC;
    else if (g_strcmp(stem, "settings") == 0) win = WIN_SETTINGS;
    else if (g_strcmp(stem, "taskmgr") == 0) win = WIN_TASKMGR;
    else if (g_strcmp(stem, "files") == 0) win = WIN_FILES;
    else if (g_strcmp(stem, "media") == 0) win = WIN_MEDIA;

    if (!gui_app_start_arg(win, path, arg)) return -1;
    return win;
}

static int gui_app_open_path(const char *path) {
    return gui_app_open_path_arg(path, 0);
}

/* 扩展名比较（大小写不敏感） */
static int gui_ext_is(const char *path, const char *ext) {
    int n = g_strlen(path);
    int m = g_strlen(ext);
    if (n < m) return 0;
    for (int i = 0; i < m; i++) {
        if (g_lower((unsigned char)path[n - m + i]) !=
            g_lower((unsigned char)ext[i])) {
            return 0;
        }
    }
    return 1;
}

/* 双击 MP3：把路径交给媒体播放器，再启动它自己的窗口。
 * 播放器不在应用启动器里，只有这里会打开它。 */
static int gui_open_media(const char *path) {
    if (!path || !path[0]) return 0;
    audio_set_source(path);
    if (!gui_app_start(WIN_MEDIA, "system\\apps\\media.slyz")) return 0;
    win_open(WIN_MEDIA);
    g_focus = WIN_MEDIA;
    return 1;
}

int gui_open_file_path(const char *path) {
    return gui_open_file_path_arg(path, 0);
}

/* 带启动参数的打开：只有 .slyz 程序会消费 arg，其余类型忽略。
 * applist 的 launch 路径走这里——它需要把通知的参数一并交给应用，
 * 但又不该自己去分配窗口号。 */
int gui_open_file_path_arg(const char *path, const char *arg) {
    if (!path || !path[0]) return -1;

    if (gui_ext_is(path, ".mp3")) {
        return gui_open_media(path) ? WIN_MEDIA : -1;
    }

    if (gui_slyz_is_program(path)) {
        int win = gui_app_open_path_arg(path, arg);
        if (win >= 0) {
            win_open(win);
            g_focus = win;
        }
        return win;
    }

    gui_editor_open(path);
    win_open(WIN_EDITOR);
    g_focus = WIN_EDITOR;
    return WIN_EDITOR;
}

static int gui_slyz_open(const char *path) {
    void *fh = slyzfs_open(path, "r");
    if (!fh) return 0;

    char src[GUI_SLZ_SRC];
    int len = 0;

    while (len < GUI_SLZ_SRC - 1) {
        int n = slyzfs_read(fh, (uint8_t *)src + len, GUI_SLZ_SRC - 1 - len);
        if (n <= 0) break;
        len += n;
    }
    slyzfs_close(fh);
    src[len] = '\0';

    g_copy(g_slz_path, path, (int)sizeof(g_slz_path));

    if (!slz_parse(src, len)) {
        slz_log_clear();
        slz_log_append("Invalid Slyz GUI program.", 27);
        slz_log_append("The first line must be: #gui\n", 30);
        g_slz_count = 0;
        g_slz_ready = 1;
        g_slz_kind = 1;
        return 0;
    }

    slz_log_clear();
    slz_log_append("Ready. ", 7);
    slz_log_append(path, g_strlen(path));
    slz_log_append("\n", 1);

    g_slz_focus = -1;
    g_slz_ready = 1;
    g_slz_kind = 1;
    return 1;
}

/* 把 {name} 替换成对应输入框内容 */
static void slz_expand(const char *in, char *out, int cap) {
    int o = 0;
    int i = 0;

    while (in[i] && o < cap - 1) {
        if (in[i] == '{') {
            char key[32];
            int k = 0;
            int j = i + 1;
            while (in[j] && in[j] != '}' && k < (int)sizeof(key) - 1) {
                key[k++] = in[j++];
            }
            key[k] = '\0';

            if (in[j] == '}') {
                int found = 0;
                for (int c = 0; c < g_slz_count; c++) {
                    if (g_slz[c].kind != SLZ_INPUT) continue;
                    if (g_strcmp(g_slz[c].name, key) != 0) continue;

                    for (int v = 0; g_slz[c].value[v] && o < cap - 1; v++) {
                        out[o++] = g_slz[c].value[v];
                    }
                    found = 1;
                    break;
                }
                if (!found) {
                    for (int v = 0; key[v] && o < cap - 1; v++) out[o++] = key[v];
                }
                i = j + 1;
                continue;
            }
        }

        out[o++] = in[i++];
    }

    out[o] = '\0';
}

static int slz_prefixed(const char *s, const char *prefix) {
    for (int i = 0; prefix[i]; i++) {
        if (s[i] != prefix[i]) return 0;
    }
    return 1;
}

static void slz_run_action(const char *action) {
    char buf[256];
    slz_expand(action, buf, (int)sizeof(buf));

    if (g_strcmp(buf, "close") == 0) {
        win_close(WIN_SLYZ);
        return;
    }
    if (slz_prefixed(buf, "set:")) {
        slz_log_append(buf + 4, g_strlen(buf + 4));
        slz_log_append("\n", 1);
        return;
    }
    if (slz_prefixed(buf, "open:")) {
        const char *target = buf + 5;
        if (gui_slyz_is_program(target)) {
            gui_slyz_open(target);
            win_open(WIN_SLYZ);
        } else {
            gui_editor_open(target);
            win_open(WIN_EDITOR);
        }
        return;
    }
    if (slz_prefixed(buf, "shell:")) {
        slz_log_append("$ ", 2);
        slz_log_append(buf + 6, g_strlen(buf + 6));
        slz_log_append("\n", 1);

        tty_set_output_hook(slz_sink);
        shell_set_noninteractive(1);
        auth_set_password_prompt(gui_prompt_password_cb);
        shell_set_confirm_prompt(gui_prompt_confirm_cb);
        process_set_crash_handler(gui_process_crash_cb);
        shell_exec_line(buf + 6);
        process_set_crash_handler(0);
        shell_set_confirm_prompt(0);
        auth_set_password_prompt(0);
        shell_set_noninteractive(0);
        tty_set_output_hook(0);

        slz_log_append("\n", 1);
        return;
    }

    slz_log_append("Unknown action: ", 16);
    slz_log_append(buf, g_strlen(buf));
    slz_log_append("\n", 1);
}

static void gui_slyz_render(const ui_theme *t, ui_rect c) {
    (void)t;

    ui_round_fill(c, 10, C_BG);

    int x = c.x + 16;
    int y = c.y + 12;
    int w = c.w - 32;
    int bottom = c.y + c.h - 12;

    for (int i = 0; i < g_slz_count; i++) {
        struct SlzCtl *ctl = &g_slz[i];

        if (ctl->kind == SLZ_SPACE) {
            ctl->r = (ui_rect){ x, y, w, ctl->value_len };
            y += ctl->value_len;
            continue;
        }
        if (ctl->kind == SLZ_HR) {
            ctl->r = (ui_rect){ x, y + 8, w, 2 };
            ui_hline(x, y + 8, w, C_BORDER);
            y += 20;
            continue;
        }
        if (ctl->kind == SLZ_LABEL) {
            int lines = ui_text_wrap_lines(w, ctl->text);
            if (lines < 1) lines = 1;
            int h = lines * 32;
            ctl->r = (ui_rect){ x, y, w, h };
            ui_text_wrap(x, y, w, 32, ctl->text, C_TEXT, 0);
            y += h + 8;
            continue;
        }
        if (ctl->kind == SLZ_INPUT) {
            int h = 44;
            ctl->r = (ui_rect){ x, y, w, h };
            ui_round_panel(ctl->r, 10,
                           (g_slz_focus == i) ? C_ACCENT : C_BORDER, C_PANEL);

            if (ctl->value_len > 0) {
                gui_text_n(x + 14, y + 7, ctl->value, (w - 28) / 16, C_TEXT);
            } else if (ctl->text[0]) {
                gui_text_n(x + 14, y + 7, ctl->text, (w - 28) / 16, C_DIM);
            }

            if (g_slz_focus == i && ((net_now_ms() / 500u) & 1u) == 0) {
                int cx = x + 14 + ctl->value_len * 16;
                if (cx < x + w - 8) {
                    vbe_fill_rect((uint16_t)cx, (uint16_t)(y + 9), 2, 26, C_ACCENT);
                }
            }
            y += h + 10;
            continue;
        }
        if (ctl->kind == SLZ_BUTTON) {
            int h = 44;
            ctl->r = (ui_rect){ x, y, w, h };
            gui_button(ctl->r, ctl->text, g_point_in(&ctl->r, g_mx, g_my), 1);
            y += h + 10;
            continue;
        }
    }

    /* 输出区：占满剩余空间 */
    if (y < bottom - 60) {
        ui_rect out = { x, y + 6, w, bottom - y - 6 };
        ui_round_fill(out, 10, C_BG);

        int rows = (out.h - 12) / 32;
        if (rows < 1) rows = 1;

        /* 只显示日志最后 rows 行 */
        int line_count = 1;
        for (int i = 0; i < g_slz_log_len; i++) {
            if (g_slz_log[i] == '\n') line_count++;
        }
        int skip = line_count - rows;
        if (skip < 0) skip = 0;

        int idx = 0;
        int cur = 0;
        while (idx < g_slz_log_len && cur < skip) {
            if (g_slz_log[idx] == '\n') cur++;
            idx++;
        }

        int r = 0;
        int col = 0;
        int cx = out.x + 12;
        while (idx < g_slz_log_len && r < rows) {
            char ch = g_slz_log[idx++];
            if (ch == '\n') {
                r++;
                col = 0;
                continue;
            }
            if (ch == '\r' || ch == '\t') continue;
            if ((unsigned char)ch < 32) continue;
            if (col < (out.w - 24) / 16) {
                ui_text_transparent(cx + col * 16, out.y + 8 + r * 32,
                                    (char[]){ ch, '\0' },
                                    (ch == '$') ? C_ACCENT3 : C_TEXT);
                col++;
            }
        }
    }
}

static void gui_slyz_click(ui_rect c, int x, int y) {
    (void)c;

    for (int i = 0; i < g_slz_count; i++) {
        if (!g_point_in(&g_slz[i].r, x, y)) continue;

        if (g_slz[i].kind == SLZ_INPUT) {
            g_slz_focus = i;
            return;
        }
        if (g_slz[i].kind == SLZ_BUTTON) {
            slz_run_action(g_slz[i].action);
            return;
        }
    }

    g_slz_focus = -1;
}

static void gui_slyz_key(char key) {
    if (g_slz_focus < 0 || g_slz_focus >= g_slz_count) {
        if (key == 27) win_close(WIN_SLYZ);
        return;
    }

    struct SlzCtl *ctl = &g_slz[g_slz_focus];

    if (key == 27) {
        g_slz_focus = -1;
        return;
    }
    if (key == '\b' || key == 127) {
        if (ctl->value_len > 0) {
            ctl->value_len--;
            ctl->value[ctl->value_len] = '\0';
        }
        return;
    }
    if (key == '\r' || key == '\n') {
        /* 回车：执行第一个按钮，符合"填完就提交"的直觉 */
        for (int i = 0; i < g_slz_count; i++) {
            if (g_slz[i].kind == SLZ_BUTTON) {
                slz_run_action(g_slz[i].action);
                return;
            }
        }
        return;
    }
    if ((unsigned char)key >= 32 && (unsigned char)key < 127) {
        if (ctl->value_len < (int)sizeof(ctl->value) - 1) {
            ctl->value[ctl->value_len++] = key;
            ctl->value[ctl->value_len] = '\0';
        }
        return;
    }
}

static int gui_slyz_modal(void) {
    return g_slz_kind == 1 && g_slz_ready;
}

/* ============================================================
 * 桌面事件
 * ============================================================ */

static void gui_desktop_reset(void) {
    for (int i = 0; i < GUI_WIN_MAX; i++) {
        g_wins[i].open = 0;
        g_wins[i].z = 0;
        g_wins[i].maximized = 0;
        g_wins[i].minimized = 0;
    }

    g_z_counter = 0;
    g_focus = -1;
    g_dragging = -1;
    g_resizing = -1;
    g_resize_edge = 0;
    g_pending_action = ACT_NONE;

    /* 任务管理器：新会话从干净的采样窗口开始 */
    g_tm_cpu_permille = 0;
    g_tm_last_sample_ms = 0;
    g_tm_last_write_sectors = 0;
    g_tm_disk_rate_kb = 0;
    g_tm_tab = TM_TAB_OVERVIEW;

    g_search_open = 0;
    g_search_len = 0;
    g_search[0] = '\0';
    g_search_sel = 0;

    g_user_menu = 0;
    g_power_menu = 0;
    g_net_menu = 0;
    g_time_menu = 0;
    g_tb_overflow = 0;
    g_tb_menu = 0;

    g_fm_modal = 0;
    g_fm_last_click_index = -1;

    g_ed_ask_save = 0;
    g_ed_close_request = 0;
    g_ed_open = 0;

    gui_desk_reset();
}

static void gui_desktop_key(char key) {
    /* 模态对话框优先吃掉所有按键（Esc/Enter/文件名编辑）。 */
    if (gui_dialog_active()) {
        gui_dialog_key(key);
        return;
    }

    /* 通知中心是浮在最上面的面板：Esc 关它，其它按键继续往下走
     * （用户可能一边看通知一边用快捷键切应用）。 */
    if (gui_notify_key(key)) return;

    /* 通知中心入口。键盘层拿不到 Win 修饰键（8042 轮询只给字符），
     * 所以这里用无焦点时的单键 n，与 f/e/t/b/s/m 那套启动键一致。 */
    if (g_focus < 0 && (key == 'n' || key == 'N')) {
        if (gui_notify_center_open()) gui_notify_close_center();
        else gui_notify_open_center();
        return;
    }

    /* PrtSc：先抓屏，再弹保存位置选择。 */
    if (key == (char)0xFB) {
        gui_dialog_open_screenshot();
        return;
    }

    /* Ctrl+Space 是输入法开关，任何焦点下都生效 */
    if (key == (char)0xFE) {
        int had_popup = gui_ime_active();
        ui_rect before = gui_ime_rect();
        ime_toggle_chinese();
        if (had_popup) {
            dirty_add(before.x - 6, before.y - 6, before.w + 12, before.h + 12);
        }
        dirty_key_surface();
        return;
    }

    /* 电源菜单打开时它是模态的：按键全部交给它 */
    if (gui_kpower_menu_key(key)) return;

    /* Alt+F4：有焦点窗口就关闭，桌面则打开内核电源菜单 */
    if (key == (char)0xFD) {
        if (g_focus >= 0 && g_focus < GUI_WIN_MAX && g_wins[g_focus].open) {
            win_close(g_focus);
            dirty_all();
        } else {
            gui_kpower_menu_open();
        }
        return;
    }

    /* 拼音状态只在文本输入窗口内生效，避免在计算器里把按键吃掉 */
    int text_focus = (g_focus == WIN_EDITOR || g_focus == WIN_TERM);
    if (text_focus && (ime_chinese_enabled() || ime_composing()[0] != '\0')) {
        int had_popup = gui_ime_active();
        ui_rect before = gui_ime_rect();

        char commit[64];
        int ir = ime_key((int)(unsigned char)key, commit, sizeof(commit));
        if (ir == IME_CONSUMED || ir == IME_COMMIT) {
            if (ir == IME_COMMIT) {
                if (g_focus == WIN_EDITOR) {
                    ed_insert_utf8(commit);
                } else {
                    term_insert_utf8(commit);
                }
            }
            /* 候选窗可能在窗口边缘之外，必须单独标脏，否则会留残影 */
            if (had_popup) {
                dirty_add(before.x - 6, before.y - 6, before.w + 12, before.h + 12);
            }
            if (gui_ime_active()) {
                ui_rect now = gui_ime_rect();
                dirty_add(now.x - 6, now.y - 6, now.w + 12, now.h + 12);
            }
            dirty_key_surface();
            return;
        }
    }

    if (gui_desk_key(key)) return;

    if (gui_files_modal_active()) {
        gui_files_modal_key(key);
        return;
    }
    if (gui_editor_modal_active()) {
        gui_editor_modal_key(key);
        return;
    }

    if (g_search_open) {
        if (key == 27) {
            g_search_open = 0;
            return;
        }
        if (key == '\r' || key == '\n') {
            int matches[GUI_APP_COUNT];
            int n = search_filter(matches);
            if (n > 0) {
                if (g_search_sel >= n) g_search_sel = 0;
                launch_app(g_apps[matches[g_search_sel]].win);
            }
            return;
        }
        if (key == (char)0xF6) {
            int matches[GUI_APP_COUNT];
            int n = search_filter(matches);
            if (n > 0) g_search_sel = (g_search_sel + n - 1) % n;
            return;
        }
        if (key == (char)0xF7) {
            int matches[GUI_APP_COUNT];
            int n = search_filter(matches);
            if (n > 0) g_search_sel = (g_search_sel + 1) % n;
            return;
        }
        if (key == '\b' || key == 127) {
            if (g_search_len > 0) {
                g_search_len--;
                g_search[g_search_len] = '\0';
                g_search_sel = 0;
            }
            return;
        }
        if ((unsigned char)key >= 32 && (unsigned char)key < 127 &&
            g_search_len < (int)sizeof(g_search) - 1) {
            g_search[g_search_len++] = key;
            g_search[g_search_len] = '\0';
            g_search_sel = 0;
        }
        return;
    }

    if (g_power_menu || g_user_menu || g_net_menu) {
        if (key == 27) {
            g_power_menu = 0;
            g_user_menu = 0;
            g_net_menu = 0;
        }
        return;
    }

    /* 没有任何窗口获得焦点时，用快捷键启动应用：
     * 这既方便纯键盘用户，也让 QEMU 自动化测试不必模拟鼠标坐标。 */
    if (g_focus < 0) {
        if (key == 'f' || key == 'F') {
            launch_app(WIN_FILES);
            return;
        }
        if (key == 'e' || key == 'E') {
            launch_app(WIN_EDITOR);
            return;
        }
        if (key == 't' || key == 'T') {
            launch_app(WIN_TERM);
            return;
        }
        if (key == 'b' || key == 'B') {
            launch_app(WIN_BROWSER);
            return;
        }
        if (key == 's' || key == 'S') {
            launch_app(WIN_SETTINGS);
            return;
        }
        if (key == 'm' || key == 'M') {
            launch_app(WIN_TASKMGR);
            return;
        }
        if (key == 'c' || key == 'C') {
            launch_app(WIN_CALC);
            return;
        }
        if (key == '/') {
            g_search_open = 1;
            g_search_len = 0;
            g_search[0] = '\0';
            g_search_sel = 0;
            return;
        }
        if (key == 12) {   /* Ctrl+L: log out */
            g_pending_action = ACT_LOGOUT;
            return;
        }
    }

    if (g_focus == WIN_FILES) {
        gui_files_key(key);
    } else if (g_focus == WIN_EDITOR) {
        gui_editor_key(key);
    } else if (g_focus == WIN_TERM) {
        gui_term_key(key);
    } else if (g_focus == WIN_BROWSER) {
        gui_browser_key(key);
    } else if (g_focus == WIN_SLYZ) {
        if (gui_app_active(WIN_SLYZ)) {
            gui_app_key(WIN_SLYZ, (int)(unsigned char)key);
        } else {
            gui_slyz_key(key);
        }
    } else if (g_focus == WIN_TASKMGR) {
        gui_tm_key(key);
    } else if (g_focus == WIN_CALC) {
        gui_calc_key(key);
    } else if (g_focus == WIN_MEDIA) {
        gui_app_key(WIN_MEDIA, (int)(unsigned char)key);
    } else if (g_focus == WIN_EXTERNAL) {
        if (g_ext_host && g_ext_host->key) {
            g_ext_host->key((int)(unsigned char)key);
        }
    }
}


static void gui_desktop_click(int x, int y) {
    /* 通知浮层是全屏最上层（连模态对话框都压得住）：点 toast、
     * 点通知中心、点铃铛都必须先经过它。返回 1 表示这次点击
     * 已经被通知层消化，桌面不要再往下分发。 */
    if (gui_notify_click(x, y)) return;

    if (gui_dialog_active()) {
        gui_dialog_click(x, y);
        return;
    }
    if (g_fm_modal) {
        gui_files_modal_click(g_wins[WIN_FILES].r, x, y);
        return;
    }
    if (g_ed_ask_save) {
        gui_editor_modal_click(g_wins[WIN_EDITOR].r, x, y);
        return;
    }

    /* 任务栏右键菜单优先级最高：点菜单项执行，点外面关闭 */
    if (g_tb_menu) {
        if (gui_tb_menu_click(x, y)) return;
    }
    if (g_time_menu) {
        gui_time_menu_click(x, y);
        return;
    }
    if (g_tb_overflow) {
        gui_tb_overflow_click(x, y);
        return;
    }

    if (g_power_menu) {
        gui_power_menu_click(x, y);
        return;
    }
    if (g_net_menu) {
        gui_net_menu_click(x, y);
        return;
    }
    if (g_user_menu) {
        gui_user_menu_click(x, y);
        return;
    }
    if (g_search_open) {
        gui_search_click(x, y);
        return;
    }

    if (gui_kpower_menu_click(x, y)) return;

    if (gui_in_taskbar(x, y)) {
        br_log_two("taskbar click", "x", x, "y", y);
        gui_taskbar_click(x, y);
        return;
    }

    int id = win_topmost_at(x, y);
    if (id >= 0) {
        br_log_num("window click", "id", id);
        gui_window_click(id, x, y);
        return;
    }

    g_focus = -1;
    gui_desk_click(x, y);
}

/* ---------- 呈现 ---------- */

/* 结构性状态指纹：兜底检测"该刷新但没人标脏"的情况。
 * 刻意不含窗口坐标——拖动是逐帧标脏的，若把坐标算进来，每一帧
 * 指纹都会变化并退化成全屏刷新，动态脏矩形就白做了。 */

/* ============================================================
 * 内置应用分发（dwm 的唯一入口）
 * ------------------------------------------------------------
 * 窗口装饰/层级由 gui_dwm.c 负责，内容区的绘制、点击与关闭确认
 * 由本文件负责。两边只通过这三个函数耦合，以后把内置应用替换成
 * 独立进程时，只需要在这里改成 surface 提交。
 * ============================================================ */

void gui_app_content_render(int id, const ui_theme *t, ui_rect c) {
    if (id == WIN_FILES) {
        gui_files_render(t, c);
    } else if (id == WIN_EDITOR) {
        gui_editor_render(t, c);
    } else if (id == WIN_TERM) {
        gui_term_render(t, c);
    } else if (id == WIN_BROWSER) {
        gui_browser_render(t, c);
    } else if (id == WIN_SLYZ) {
        /* 通用 SLYZ 窗口：有独立应用时由虚拟机绘制，
         * 否则回退到旧的声明式界面渲染。 */
        if (!gui_app_render(WIN_SLYZ, c)) {
            gui_slyz_render(t, c);
        }
    } else if (id == WIN_TASKMGR) {
        gui_tm_render(t, c);
    } else if (id == WIN_CALC) {
        gui_calc_render(t, c);
    } else if (id == WIN_MEDIA) {
        if (!gui_app_render(WIN_MEDIA, c)) {
            vbe_fill_rect((uint16_t)c.x, (uint16_t)c.y, (uint16_t)c.w,
                          (uint16_t)c.h, C_BG);
        }
    } else if (id == WIN_EXTERNAL) {
        /* 原生预装应用：只画内容区，标题栏/边框/层级由窗口系统负责。
         * 内容区尺寸变化时先通知应用重新布局，再让它绘制。 */
        if (g_ext_host) {
            int resized = (!g_ext_content_valid ||
                           g_ext_content.w != c.w || g_ext_content.h != c.h);
            g_ext_content = c;
            g_ext_content_valid = 1;
            if (resized && g_ext_host->resize) {
                g_ext_host->resize(c.w, c.h);
            }
            if (g_ext_host->render) {
                g_ext_host->render(c.x, c.y, c.w, c.h);
            }
        } else {
            vbe_fill_rect((uint16_t)c.x, (uint16_t)c.y, (uint16_t)c.w,
                          (uint16_t)c.h, C_BG);
        }
    } else {
        gui_settings_render(t, c);
    }

    /* 模态框覆盖整个窗口（不只是内容区），必须在内容之后绘制 */
    if (id == WIN_FILES && gui_files_modal_active()) {
        gui_files_modal_render(t, g_wins[id].r);
    } else if (id == WIN_EDITOR && gui_editor_modal_active()) {
        gui_editor_modal_render(t, g_wins[id].r);
    }
}

void gui_app_content_click(int id, ui_rect c, int x, int y) {
    if (id == WIN_FILES) {
        gui_files_click(c, x, y);
    } else if (id == WIN_EDITOR) {
        gui_editor_click(c, x, y);
    } else if (id == WIN_TERM) {
        gui_term_click(c, x, y);
    } else if (id == WIN_BROWSER) {
        gui_browser_click(c, x, y);
    } else if (id == WIN_SLYZ) {
        if (gui_app_active(WIN_SLYZ)) {
            gui_app_click(WIN_SLYZ, x - c.x, y - c.y, 1);
        } else {
            gui_slyz_click(c, x, y);
        }
    } else if (id == WIN_TASKMGR) {
        gui_tm_click(c, x, y);
    } else if (id == WIN_CALC) {
        gui_calc_click(c, x, y);
    } else if (id == WIN_MEDIA) {
        if (gui_app_active(WIN_MEDIA)) {
            gui_app_click(WIN_MEDIA, x - c.x, y - c.y, 1);
        }
    } else if (id == WIN_EXTERNAL) {
        if (g_ext_host && g_ext_host->mouse) {
            g_ext_host->mouse(x - c.x, y - c.y, 1);
        }
    } else {
        gui_settings_click(c, x, y);
    }
}

/* 关闭按钮：编辑器有未保存修改时先弹确认框，其余窗口直接关闭。 */
void gui_window_request_close(int id) {
    if (id == WIN_EDITOR && g_ed_dirty) {
        g_ed_ask_save = 1;
        win_focus(id);
        return;
    }
    win_close(id);
}

/* ============================================================
 * 网络授时（开机自动校时）
 * ------------------------------------------------------------
 * 授时不能放在 GUI 主循环里同步跑：DNS 解析与 UDP 往返最长要几秒，
 * 同步等待会让鼠标和动画完全冻住（历史上浏览器同步请求就是这个
 * 症状）。这里用 task_spawn 起抢占式后台任务，主循环每帧照常出图，
 * 任务自己等待网络、等服务器，然后一次性写 RTC。
 * ============================================================ */

static void ntp_auto_task(void) {
    if (!system_cfg_ntp_auto()) {
        task_exit(0);
    }

    /* 等网络就绪：DHCP 或静态地址配置完成。最多 20 秒，
     * 期间每次循环都让出 CPU，不占用时间片。 */
    uint32_t t0 = net_now_ms();
    while ((uint32_t)(net_now_ms() - t0) < 20000u) {
        if (net_ready()) break;
        task_yield();
    }
    if (!net_ready()) {
        kserial_puts("[NTP] auto skip: network not ready\r\n");
        task_exit(0);
    }

    const char *server = system_cfg_ntp_server();
    if (net_ntp_start(server) != 0) {
        kserial_puts("[NTP] auto start failed\r\n");
        task_exit(0);
    }

    /* 任务内部会依次尝试主服务器与三家候选，每台 6 秒超时；
     * 这里留 40 秒上限，保证任务一定能退出，不留下僵尸任务。 */
    uint32_t t1 = net_now_ms();
    while (net_ntp_state() == 0 && (uint32_t)(net_now_ms() - t1) < 40000u) {
        task_yield();
    }

    int st = net_ntp_state();
    if (st == 1) {
        int ok = rtc_set_unix(net_ntp_unix());

        char text[48];
        gui_time_stamp(text, (int)sizeof(text));
        system_cfg_set_ntp_last(ok ? "ok" : "fail", text);

        kserial_puts("[NTP] auto ok server=");
        kserial_puts(net_ntp_server_used());
        kserial_puts(" rtt=");
        kserial_dec32((uint32_t)net_ntp_rtt_ms());
        kserial_puts("ms local=");
        kserial_puts(text);
        kserial_puts("\r\n");
    } else {
        kserial_puts("[NTP] auto failed code=");
        kserial_dec32((uint32_t)(int32_t)st);
        kserial_puts("\r\n");
    }
    task_exit(0);
}

static int g_ntp_autostart_done;

static void gui_ntp_autostart(void) {
    if (g_ntp_autostart_done) return;
    g_ntp_autostart_done = 1;

    /* 出厂默认开；用户可以在 etc\system.cfg 写 ntp.auto=0 关掉。
     * 这个判断过去漏了，配置项写了也不生效，网络不通的机器每次
     * 进桌面都会先跑一轮 40 秒的校时失败流程。 */
    if (!system_cfg_ntp_auto()) {
        kserial_puts("[NTP] auto disabled by config\r\n");
        return;
    }

    if (task_spawn("ntp-auto", ntp_auto_task, TASK_QUOTA_DEFAULT) < 0) {
        kserial_puts("[NTP] auto task spawn failed (no free slot)\r\n");
    }
}

static int gui_desktop_run(void) {
    int last_hover = -1;
    int last_blink = -1;
    char last_clock[6];
    uint32_t last_sig = 0;

    gui_desktop_reset();
    kserial_puts("[GUI] desktop state reset\r\n");

    dirty_reset();

    gui_mouse_update();
    gui_present_all();
    kserial_puts("[GUI] desktop first frame presented\r\n");

    /* 自动化入口：宿主通过 QEMU fw_cfg 传入
     *   -fw_cfg name=opt/saylter/autorun,string=https://example.com/
     * 桌面第一帧之后立刻打开浏览器并导航，不依赖任何鼠标/键盘注入。
     * 参数缺失时这一段完全跳过，正常启动行为不变。 */
    {
        char autorun[256];
        if (fwcfg_get_string("opt/saylter/autorun", autorun,
                             (int)sizeof(autorun)) > 0) {
            kserial_puts("[GUI] autorun ");
            kserial_puts(autorun);
            kserial_puts("\r\n");
            launch_app(WIN_BROWSER);
            br_load(autorun, 1);
            gui_present_all();
        }
    }

    gui_clock_text(last_clock);
    last_sig = gui_state_sig();
    last_hover = gui_hover_id();

    /* 桌面已经可见，再起后台授时任务：网络初始化与校时都在
     * 抢占式任务里完成，不影响第一帧之后的操作手感。 */
    gui_ntp_autostart();

    /* 性能窗口：每 500ms 往串口打一行，报告帧数、呈现次数、
     * 最近一帧耗时以及呈现内部（渲染/上屏）的分段耗时。 */
    uint32_t perf_last_us = net_now_us();
    uint32_t perf_frames = 0;
    uint32_t perf_presents = 0;

    /* 每 500ms 窗口的帧耗时 / 呈现耗时 / 输入到可见延迟统计 */
    uint32_t stat_n = 0, stat_work_sum = 0, stat_work_max = 0;
    uint32_t stat_blit_sum = 0, stat_blit_max = 0;
    uint32_t stat_lat_sum = 0, stat_lat_max = 0;
    uint32_t stat_yield_max = 0;
    uint32_t stat_acpi_max = 0, stat_audio_max = 0, stat_rest_max = 0;
    uint32_t event_us = 0;

    for (;;) {
        uint64_t frame_start = gui_rdtsc();
        uint32_t frame_t0_us = net_now_us();

        uint32_t acpi_t0 = net_now_us();
        if (acpica_power_button_pending()) {
            gui_cursor_erase();
            return ACT_SHUTDOWN;
        }
        acpica_drain_deferred();
        uint32_t acpi_us = net_now_us() - acpi_t0;
        if (acpi_us > stat_acpi_max) stat_acpi_max = acpi_us;

        uint32_t audio_t0 = net_now_us();
        audio_pump();
        uint32_t audio_us = net_now_us() - audio_t0;
        if (audio_us > stat_audio_max) stat_audio_max = audio_us;

        /* 协作式调度：给音频驱动任务一个执行时间片。
         * 单独计时，用于定位偶发的帧内长停顿究竟来自任务切换。 */
        uint32_t yield_t0 = net_now_us();
        task_yield();
        uint32_t yield_us = net_now_us() - yield_t0;
        if (yield_us > stat_yield_max) stat_yield_max = yield_us;

        /* 消费调度器统计：tick 通路、切换次数、抢占次数低频打到串口。
         * 只读几个计数器，对帧时间没有可测影响。 */
        sched_poll();

        dirty_reset();
        if (g_redraw_all_pending) {
            g_redraw_all_pending = 0;
            dirty_all();
        }
        gui_app_begin_frame();
        /* PE 图形应用（user32 子集）：推进进程、回收退出的应用。
         * 应用自己开窗后才进入逐帧重绘节奏。 */
        gui_pe_frame();

        /* SLYZ v3 应用：每个应用一个 ring3 进程，这里给每个存活应用
         * 一个时间片（定时器 tick 到点强制切走，不依赖应用主动让出），
         * 并回收退出/崩溃的进程。 */
        slyz_r3_frame();

        /* 无障碍：处理 Shift 长按（筛选键）与连按（粘滞键）的确认请求。
         * 模态框内部自己渲染并读键，用户回答后立即回到正常循环；
         * 这段时间不推进 SLYZ/PE 应用，与其它模态对话框行为一致。 */
        a11y_tick(net_now_ms());
        {
            int aev = a11y_take_event();
            if (aev == A11Y_EV_STICKY) {
                if (gui_modal_run(3, "Enable Sticky Keys?", 0, 0, 0)) {
                    a11y_set_sticky(1);
                }
                dirty_all();
            } else if (aev == A11Y_EV_FILTER) {
                if (gui_modal_run(3, "Enable Filter Keys?", 0, 0, 0)) {
                    a11y_set_filter(1);
                }
                dirty_all();
            }
        }
        /* SLYZ 应用按帧自绘：每帧把内容区标脏，渲染阶段由虚拟机
         * 推进一帧并完整重画。窗口尺寸变化时这里拿到的是新内容区。 */
        for (int sw = 0; sw < GUI_WIN_MAX; sw++) {
            if (g_wins[sw].open && !g_wins[sw].minimized && gui_app_active(sw)) {
                ui_rect sr = win_content_rect(&g_wins[sw].r);
                dirty_add_rect(&sr);
            }
        }

        int old_mx = g_mx;
        int old_my = g_my;

        /* 通知层的节拍：先让到期的组消失、把新通知并进组，
         * 再采样鼠标。顺序反过来会让"这一帧刚弹出的通知"
         * 直到下一帧才拿到 hover 判定。 */
        gui_notify_tick();
        gui_notify_sync();
        sns_client_tick();
        /* 通知子系统的节拍：过期清理与落盘节流。与渲染分开是因为
         * 它属于内核数据，即使通知层这一帧没画东西也必须推进。 */
        notification_tick();

        gui_mouse_update();

        /* 通知浮层与铃铛的悬停：只更新状态并标脏，不消费输入。 */
        gui_notify_hover(g_mx, g_my);

        /* 记录"输入到达"的时间戳；present 完成后就能算出输入→可见延迟。 */
        int input_seen = (old_mx != g_mx) || (old_my != g_my) ||
                         g_mclicked || g_rclicked;
        if (input_seen && !event_us) event_us = net_now_us();

        /* 鼠标滚轮：通知中心/展开组优先，其次模态对话框、内容区内的
         * SLYZ 应用，终端窗口沿用历史滚动。 */
        if (g_mwheel != 0 && gui_notify_wheel(g_mwheel)) {
            g_mwheel = 0;
        }
        if (g_mwheel != 0 && gui_dialog_active()) {
            gui_dialog_wheel(g_mwheel);
            g_mwheel = 0;
        }
        if (g_mwheel != 0) {
            int top = win_topmost_at(g_mx, g_my);
            if (top >= 0 && gui_app_active(top)) {
                ui_rect ac = win_content_rect(&g_wins[top].r);
                if (g_point_in(&ac, g_mx, g_my)) {
                    gui_app_wheel(top, g_mwheel);
                    dirty_window(top);
                }
            } else if (g_wins[WIN_TERM].open && !g_wins[WIN_TERM].minimized &&
                       top == WIN_TERM) {
                ui_rect tc = win_content_rect(&g_wins[WIN_TERM].r);
                if (g_point_in(&tc, g_mx, g_my)) {
                    gui_term_scroll_by(g_mwheel * 3);
                    dirty_window(WIN_TERM);
                }
            }
            g_mwheel = 0;
        }

        /* v3 应用需要逐帧的鼠标位置来更新 hover；这里统一转发，
         * 不在窗口内的坐标会作为 down=0 传入，从而清除旧 hover。 */
        for (int mw = 0; mw < GUI_WIN_MAX; mw++) {
            if (!g_wins[mw].open || g_wins[mw].minimized || !gui_app_active(mw)) continue;
            ui_rect mc = win_content_rect(&g_wins[mw].r);
            int lx = g_mx - mc.x;
            int ly = g_my - mc.y;
            int is_top = (win_topmost_at(g_mx, g_my) == mw);
            int down = (is_top && g_point_in(&mc, g_mx, g_my) && g_mdown) ? 1 : 0;
            gui_app_mouse(mw, lx, ly, down);
        }

        /* 原生应用窗口（含 PE 图形程序）同样逐帧转发鼠标位置：
         * 应用据此更新 hover，并用 SetCursor 切换光标形状。 */
        if (g_wins[WIN_EXTERNAL].open && !g_wins[WIN_EXTERNAL].minimized &&
            g_ext_host && g_ext_host->move) {
            ui_rect ec = win_content_rect(&g_wins[WIN_EXTERNAL].r);
            int inside = g_point_in(&ec, g_mx, g_my) &&
                         win_topmost_at(g_mx, g_my) == WIN_EXTERNAL;
            g_ext_host->move(g_mx - ec.x, g_my - ec.y, inside,
                             (inside && g_mdown) ? 1 : 0);
        }

        /* 任务栏固定图标拖动排序 */
        if (g_mdown && g_mmoved) {
            gui_taskbar_drag_update(g_mx, g_my);
        }

        if (g_dragging >= 0 && g_mmoved) {
            ui_rect *r = &g_wins[g_dragging].r;

            int nx = g_mx - g_drag_dx;
            int ny = g_my - g_drag_dy;

            if (nx < gui_work_left()) nx = gui_work_left();
            if (ny < gui_work_top()) ny = gui_work_top();
            if (nx + r->w > gui_work_right() - 4)
                nx = gui_work_right() - 4 - r->w;
            if (ny + r->h > gui_work_bottom() - 4)
                ny = gui_work_bottom() - 4 - r->h;

            /* 窗口跟手：像素直接从旧位置搬走，只重绘让出来的背景，
             * 不必把标题栏/内容重新画一遍。 */
            gui_drag_apply(g_dragging, nx, ny);
        } else if (g_resizing >= 0 && g_mmoved) {
            ui_rect before = g_wins[g_resizing].r;
            ui_rect *rr = &g_wins[g_resizing].r;

            int dx = g_mx - g_resize_mx0;
            int dy = g_my - g_resize_my0;

            if (g_resize_edge & 1) {
                int nw = g_resize_start.w + dx;
                int min_w = (g_resizing == WIN_TASKMGR) ? 900 : 520;
                if (nw < min_w) nw = min_w;
                if (rr->x + nw > gui_work_right() - 8)
                    nw = gui_work_right() - 8 - rr->x;
                rr->w = nw;
            }
            if (g_resize_edge & 2) {
                int nh = g_resize_start.h + dy;
                int min_h = (g_resizing == WIN_TASKMGR) ? 660 : 360;
                if (nh < min_h) nh = min_h;
                if (rr->y + nh > gui_work_bottom() - 8)
                    nh = gui_work_bottom() - 8 - rr->y;
                rr->h = nh;
            }

            dirty_add_padded(&before, GUI_SHADOW_PAD);
            dirty_add_padded(rr, GUI_SHADOW_PAD);
        } else if (g_mmoved) {
            /* 窗口内部按钮的高亮不由 gui_hover_id 体现，靠渲染时登记的
             * 控件矩形精确擦除；任务栏/面板元素再由 hover id 补一层。 */
            dirty_hover_scan(old_mx, old_my, g_mx, g_my);

            /* 桌面图标悬停：只把"离开的"和"进入的"两个图标加脏。
             * 桌面图标不在控件 hunt 里，靠整屏重绘虽然正确但太贵。 */
            int hov = -1;
            if (win_topmost_at(g_mx, g_my) < 0 && !gui_in_taskbar(g_mx, g_my)) {
                for (int i = 0; i < g_desk_count; i++) {
                    if (g_point_in(&g_desk[i].r, g_mx, g_my)) {
                        hov = i;
                        break;
                    }
                }
            }
            if (hov != g_desk_hover_idx) {
                ui_rect box;
                if (g_desk_hover_idx >= 0 && g_desk_hover_idx < g_desk_count) {
                    desk_entry_box(g_desk_hover_idx, &box);
                    dirty_add_rect(&box);
                }
                if (hov >= 0 && hov < g_desk_count) {
                    desk_entry_box(hov, &box);
                    dirty_add_rect(&box);
                }
                g_desk_hover_idx = hov;
            }
        }

        int hover = gui_hover_id();
        if (hover != last_hover) {
            ui_rect box;
            if (gui_hover_rect(last_hover, &box)) dirty_add_rect(&box);
            if (gui_hover_rect(hover, &box)) dirty_add_rect(&box);
            last_hover = hover;
        }

        if (g_mclicked) {
            uint32_t before = gui_state_sig();
            br_log_two("desktop click", "x", g_mx, "y", g_my);
            gui_desktop_click(g_mx, g_my);
            if (gui_state_sig() != before) {
                dirty_all();
            } else {
                dirty_surface_at(g_mx, g_my);
            }
        }

        /* 右键：桌面右键菜单由它打开/关闭/执行，与左键互不替代 */
        if (g_rclicked) {
            uint32_t before_r = gui_state_sig();
            gui_desktop_rclick(g_mx, g_my);
            if (gui_state_sig() != before_r) {
                dirty_all();
            }
        }

        if (g_mmoved && g_mdown) {
            gui_desk_drag_update(g_mx, g_my);
        }

        if (g_mreleased) {
            /* 松开固定图标：没拖动就是普通点击，启动/聚焦应用 */
            gui_taskbar_drag_end();
            gui_desk_drag_end();
        }

        if (g_mreleased && g_dragging >= 0) {
            dirty_window(g_dragging);
            g_dragging = -1;
        }

        if (g_mreleased && g_resizing >= 0) {
            dirty_window(g_resizing);
            g_resizing = -1;
            g_resize_edge = 0;
        }

        /* 编辑器内拖动选择：按下时已记录锚点，这里持续更新活动端 */
        if (g_ed_drag_sel) {
            if (!g_mdown) {
                g_ed_drag_sel = 0;
            } else if (g_mmoved && g_wins[WIN_EDITOR].open &&
                       !g_wins[WIN_EDITOR].minimized) {
                ui_rect ec = win_content_rect(&g_wins[WIN_EDITOR].r);
                gui_editor_drag_to(ec, g_mx, g_my);
                dirty_window(WIN_EDITOR);
            }
        }

        int typed = 0;
        for (int k = 0; k < 8; k++) {
            char c = gui_kb_read();
            if (c == 0) break;
            gui_desktop_key(c);
            typed = 1;
        }
        if (typed) {
            dirty_key_surface();
            if (!event_us) event_us = net_now_us();
        }

        if (gui_editor_should_close()) {
            win_close(WIN_EDITOR);
            dirty_all();
        }

        /* SLYZ 应用主动退出或请求关闭窗口 */
        for (int sw = 0; sw < GUI_WIN_MAX; sw++) {
            if (g_wins[sw].open && gui_app_active(sw) && gui_app_should_close(sw)) {
                win_close(sw);
                dirty_all();
            }
        }

        if (g_fm_msg[0] && net_now_ms() > g_fm_msg_until) {
            g_fm_msg[0] = '\0';
            dirty_window(WIN_FILES);
        }
        if (g_ed_msg[0] && net_now_ms() > g_ed_msg_until) {
            g_ed_msg[0] = '\0';
            dirty_window(WIN_EDITOR);
        }
        if (g_set_msg[0] && net_now_ms() > g_set_msg_until) {
            g_set_msg[0] = '\0';
            dirty_window(WIN_SETTINGS);
        }

        int blink = (int)((net_now_ms() / 500u) & 1u);
        if (blink != last_blink) {
            last_blink = blink;
            dirty_blink_surface();
        }

        /* 时钟每秒跳一次，只重绘右上角徽标与任务栏时钟卡片 */
        char clock[6];
        gui_clock_text(clock);
        if (g_strcmp(clock, last_clock) != 0) {
            g_copy(last_clock, clock, (int)sizeof(last_clock));
            dirty_add(gW - 116, 16, 100, 44);
            ui_rect cb = tb_clock_rect();
            dirty_add_rect(&cb);

            /* 网络链路是异步协商的：每秒重新读一次链路状态，
             * 让任务栏指示点与打开的面板能自己从红变绿。 */
            ui_rect nb = tb_net_rect();
            dirty_add_rect(&nb);
            if (g_net_menu) {
                ui_rect nm = net_menu_rect();
                dirty_add_rect(&nm);
            }
            /* 时间菜单里的秒数每秒刷新 */
            if (g_time_menu) {
                ui_rect tm = time_menu_rect();
                dirty_add_rect(&tm);
            }
        }

        if (g_pending_action != ACT_NONE) {
            gui_cursor_erase();
            return g_pending_action;
        }

        /* 动画期间强制整帧重绘：淡入混合需要完整的底图与前景，
         * 局部脏矩形会重复混合同一块像素。 */
        if (gui_anim_active()) dirty_all();

        /* 结构性状态变了却没人标脏时，兜底整帧刷新 */
        if (!dirty_is_full() && gui_state_sig() != last_sig) {
            dirty_all();
        }

        if (dirty_is_full() || g_dirty_count > 0) {
            dirty_compact();
            gui_present_dirty();
            perf_presents++;
            last_sig = gui_state_sig();
        } else if (g_mmoved) {
            gui_present_cursor();
        }

        uint64_t work_end = gui_rdtsc();

        /* 帧/延迟统计：全部用微秒，串口每 500ms 汇总一次 */
        {
            uint32_t now_us = net_now_us();
            uint32_t work_us = now_us - frame_t0_us;
            stat_n++;
            stat_work_sum += work_us;
            if (work_us > stat_work_max) stat_work_max = work_us;

            /* 去掉已单独计时的阶段（ACPI 延迟队列、音频泵、任务让出、
             * 上次呈现的渲染/上屏），剩下的就是 GUI 主循环自身逻辑。 */
            uint32_t accounted = acpi_us + audio_us + yield_us +
                                 g_perf_render_us + g_perf_blit_us;
            uint32_t rest_us = (work_us > accounted) ? (work_us - accounted) : 0;
            if (rest_us > stat_rest_max) stat_rest_max = rest_us;

            stat_blit_sum += g_perf_blit_us;
            if (g_perf_blit_us > stat_blit_max) stat_blit_max = g_perf_blit_us;
            if (event_us) {
                uint32_t lat = now_us - event_us;
                stat_lat_sum += lat;
                if (lat > stat_lat_max) stat_lat_max = lat;
                event_us = 0;
            }
        }

        /* 少量让步，避免纯空转把 CPU 打满；不要再用上万次 nop，
         * 那会直接增加下一帧的输入响应延迟。 */
        for (volatile int spin = 0; spin < 2000; spin++) {
            __asm__ volatile ("nop");
        }

        /* CPU 占用：本帧从循环开始到 present 完成的时间 ÷ 整帧时间。
         * 8 帧滑动平均，避免单帧抖动让数字乱跳。 */
        uint64_t frame_end = gui_rdtsc();
        uint64_t frame_total = frame_end - frame_start;
        if (frame_total > 0) {
            uint32_t inst = (uint32_t)(((work_end - frame_start) * 1000ull) / frame_total);
            if (inst > 1000u) inst = 1000u;
            g_tm_cpu_permille = (g_tm_cpu_permille * 7u + inst) / 8u;
        }

        /* 每秒采样一次任务/磁盘数据；任务管理器打开时同步刷新 */
        if (gui_tm_sample()) {
            if (g_wins[WIN_TASKMGR].open && !g_wins[WIN_TASKMGR].minimized) {
                dirty_window(WIN_TASKMGR);
            }
        }

        /* 调试 HUD：画在 backbuffer 上并单独上屏，覆盖在所有窗口之上。 */
        debug_hud_gui_tick();

        /* ---- 串口实时性能报告（限频 500ms） ---- */
        uint32_t frame_t1_us = net_now_us();
        perf_frames++;
        if ((int32_t)(frame_t1_us - perf_last_us) >= 500000) {
            kserial_puts("[PERF] t=");
            kserial_dec32(frame_t1_us / 1000u);
            kserial_puts("ms frames=");
            kserial_dec32(perf_frames);
            kserial_puts(" present=");
            kserial_dec32(perf_presents);
            kserial_puts(" last=");
            kserial_dec32(frame_t1_us - frame_t0_us);
            kserial_puts("us render=");
            kserial_dec32(g_perf_render_us);
            kserial_puts("us blit=");
            kserial_dec32(g_perf_blit_us);
            kserial_puts("us dirty=");
            kserial_dec32(g_perf_dirty_rects);
            kserial_puts(" px=");
            kserial_dec32(g_perf_dirty_px);
            kserial_puts(" full=");
            kserial_dec32((uint32_t)g_perf_full);
            kserial_puts(" anim=");
            kserial_dec32((uint32_t)(gui_anim_active() ? 1 : 0));
            kserial_puts(" work_avg=");
            kserial_dec32(stat_n ? stat_work_sum / stat_n : 0);
            kserial_puts("us work_max=");
            kserial_dec32(stat_work_max);
            kserial_puts("us blit_avg=");
            kserial_dec32(stat_n ? stat_blit_sum / stat_n : 0);
            kserial_puts("us blit_max=");
            kserial_dec32(stat_blit_max);
            kserial_puts("us lat_avg=");
            kserial_dec32(stat_n ? stat_lat_sum / stat_n : 0);
            kserial_puts("us lat_max=");
            kserial_dec32(stat_lat_max);
            kserial_puts("us yield_max=");
            kserial_dec32(stat_yield_max);
            kserial_puts("us acpi_max=");
            kserial_dec32(stat_acpi_max);
            kserial_puts("us audio_max=");
            kserial_dec32(stat_audio_max);
            kserial_puts("us rest_max=");
            kserial_dec32(stat_rest_max);
            kserial_puts("us\r\n");

            perf_last_us = frame_t1_us;
            perf_frames = 0;
            perf_presents = 0;
            stat_n = 0; stat_work_sum = 0; stat_work_max = 0;
            stat_blit_sum = 0; stat_blit_max = 0;
            stat_lat_sum = 0; stat_lat_max = 0; stat_yield_max = 0;
            stat_acpi_max = 0; stat_audio_max = 0; stat_rest_max = 0;
        }
    }
}

/* ============================================================
 * 图形会话入口
 * ============================================================ */

void gui_main(void) {
    /* 进入图形会话的第一件事：把 TTY 屏幕输出关掉并上锁。
     * 之后的授时、挂载、错误日志只走串口——此前它们会在桌面上滚动，
     * 把整帧画面往上顶，输入与重绘随之错位。 */
    tty_set_gui_exclusive(1);
    g_perf_stage_us = net_now_us();
    kserial_puts("[PERF] boot enter\r\n");
    if (!vbe_is_enabled()) return;

    gW = vbe_current.width;
    gH = vbe_current.height;
    if (gW < 800 || gH < 600) return;
    perf_boot_stage("geom");

    /* 外置 CJK 点阵字库：登录页、桌面、设置页都会立刻用到中文，
     * 在进入第一帧之前加载，避免首帧缺字。失败只影响 CJK 字形，
     * 界面照常运行（font_cjk_index 会返回 -1）。 */
    (void)font_cjk_load(FONT_CJK_PATH);
    perf_boot_stage("font_cjk");

    /* 图形会话的输入法状态：从干净缓冲开始，登录后再加载用户词频。 */
    ime_init();
    perf_boot_stage("ime");

    /* ---- 合成服务（Track 01） ----
     * 在进入第一帧之前把 cmpd 拉起来：之后的局部刷新都由它裁剪、
     * 合并脏矩形并提交。握手失败时 GUI 保持内核对齐的呈现路径，
     * 画面与性能都不受影响。 */
    {
        extern int gui_present_service_bringup(void);
        (void)gui_present_service_bringup();
    }
    perf_boot_stage("compositor");

    /* 主题在登录前就应用，启动画面与登录页也使用用户选择的配色。 */
    gui_theme_apply(system_cfg_theme());
    perf_boot_stage("theme");

    /* 材质系统（Mica）：登录页与桌面都会用到窗口/面板的玻璃效果，
     * 所以在第一帧之前初始化。内部先看配置再探测 GPU，两者任一
     * 不满足就整体禁用，所有 ui_*_glass 退回不透明填充——不会出现
     * "半套生效"导致面板忽明忽暗。材质图等壁纸缓存就绪后由
     * gui_background → mica_refresh 生成，这里只做能力检查。 */
    mica_init();
    perf_boot_stage("mica");

    /* boot.mode=gui 时立刻切到 Windows 风格开机画面，覆盖 TTY 残留。 */
    gui_boot_stage(1);

    (void)ps2_mouse_init();
    perf_boot_stage("mouse");

    /* 进入 GUI 时屏蔽 IRQ1，键盘改由 gui_kb_read 轮询。
     * 8086 的 8042 输出缓冲只有一个字节，键盘中断和鼠标轮询同时
     * 读会互抢数据（表现为按一个键出乱码），因此 GUI 全程只能有
     * 一个键盘读者。gui_kb_begin 内部已清空残留按键。 */
    gui_kb_begin();
    perf_boot_stage("kbd");

    gui_app_init();
    perf_boot_stage("apps");

    /* 通知子系统：必须在 SlyzFS 就绪之后（库文件在 etc\notify\ 下），
     * 且必须早于第一个应用启动——应用一起来就可能发通知。 */
    notification_init();
    /* 应用注册表：launch 档的前置。文件不存在时表为空，不是错误。 */
    applist_reload();
    /* SNS 客户端：配置缺失时整体休眠，本地通知不受影响。 */
    sns_client_init();
    perf_boot_stage("notify");

    /* 任务栏固定应用与顺序来自 etc\desktop.cfg */
    gui_taskbar_prefs_load();

    /* AC'97 声卡与媒体播放服务；没有声卡时自动降级为静音。 */
    audio_init();
    perf_boot_stage("audio_init");
    audio_start_task();
    perf_boot_stage("audio_task");

    /* GUI 会话期间关闭 SlyzFS 的屏幕日志：文件管理器的 list_dir/open
     * 会在错误路径调用 printk，而 printk 直写 LFB，会直接在窗口上
     * 打出一行文本。串口日志仍然保留。 */
    slyzfs_set_quiet(1);

    if (!g_boot_start) {
        gui_startup_stage("Initializing display", 8);
        gui_delay_ms(80);
    } else {
        gui_boot_stage(2);
    }
    perf_boot_stage("splash1");

    /* 网络栈只初始化一次：任务栏指示点、网络面板、浏览器都依赖它。
     * 没有网卡时 init 返回 -1，不影响后续启动。 */
    (void)net_init();
    perf_boot_stage("net");

    auth_init();
    perf_boot_stage("auth_init");
    install_apply_first_boot();

    if (!g_boot_start) {
        gui_startup_stage("Loading accounts", 42);
        gui_delay_ms(100);
    } else {
        gui_boot_stage(3);
    }
    auth_reload();
    perf_boot_stage("auth_reload");

    if (!g_boot_start) {
        gui_startup_stage("Preparing user session", 74);
        gui_delay_ms(100);
    } else {
        gui_boot_stage(3);
    }
    perf_boot_stage("splash2");

    if (!g_boot_start) {
        gui_startup_stage("Starting desktop", 100);
        gui_delay_ms(140);
    } else {
        gui_boot_stage(4);
    }
    perf_boot_stage("splash3");

    /* 图形启动已走完全部阶段，下一帧就是登录界面：这是"正常启动
     * 成功"的盖章点。它只写一个裸扇区，不依赖 SlyzFS，所以文件系统
     * 半死不活时也不会被误判成启动成功。 */
    boot_mark_ok();

    for (;;) {
        int uid = gui_login_screen();
        if (uid < 0) {
            slyzfs_set_quiet(0);
            gui_kb_end();
            return;
        }
        perf_boot_stage("login_done");

        g_gui_live = 1;

        /* 语言包同步不在登录后自动执行：协作式调度下 TLS 握手与
         * HTTP 等待不会让出 CPU，后台任务会把 GUI 主循环饿死（实测
         * 表现为进桌面后鼠标完全冻结）。同步改为设置应用里的显式
         * 操作，由用户承担一次可预期的等待。 */
        int action = gui_desktop_run();
        g_gui_live = 0;
        perf_boot_stage("desktop_exit");

        if (action == ACT_LOGOUT) {
            auth_logout();
            continue;
        }
        if (action == ACT_TTY) {
            /* 回终端不是注销：会话身份必须保留，否则回到 TTY 后
             * root 会变成"未登录"，useradd 之类命令会报权限不足。 */
            slyzfs_set_quiet(0);
            gui_kb_end();
            return;
        }
        if (action == ACT_REBOOT) {
            gui_kb_end();
            reboot();
            slyzfs_set_quiet(0);
            return;
        }
        if (action == ACT_SHUTDOWN) {
            gui_kb_end();
            if (!acpica_request_s5()) {
                acpi_power_off();
            }
            slyzfs_set_quiet(0);
            return;
        }
    }
}
