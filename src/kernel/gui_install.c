/* ============================================================
 * gui_install.c - 全屏 GUI 安装向导
 * ------------------------------------------------------------
 * 在安装介质上由内核直接运行，复用 GUI 绘制与 SlyerType。
 * 步骤：地区 -> 用户 -> 启动模式 -> 安装 -> 完成。
 * ============================================================ */

#include "gui_install.h"

#include "gui_internal.h"
#include "install_core.h"
#include "install_marker.h"
#include "install_text.h"
#include "install_region.h"
#include "reboot.h"

/* 首次启动导入/清标记在 install_core.c；这里只需要写入参数。 */

extern void slyzfs_set_quiet(int quiet);
extern void kserial_puts(const char *s);

enum {
    STEP_REGION = 0,
    STEP_USER,
    STEP_BOOT,
    STEP_PROGRESS,
    STEP_DONE,
    STEP_ERROR
};

static struct {
    int step;
    int region;
    int lang;
    int tz;
    int boot_mode;
    int focus;
    char user[24];
    char pass[32];
    char pass2[32];
    int error_id;
    int progress;
    int stage;
    int result;
    int down_ms;
    uint32_t tick;
    int last_blink;
    int last_percent_draw;
} s;

static int g_need_render = 1;

static struct InstallMarker g_media;

static ui_rect g_card;
static ui_rect g_regions[16];
static int    g_region_n;
static ui_rect g_fields[3];
static ui_rect g_boots[2];
static ui_rect g_btn_primary;
static ui_rect g_btn_back;
static ui_rect g_btn_alt;

/* ------------------------------------------------------------
 * 小工具
 * ------------------------------------------------------------ */

static int app_str(char *dst, int pos, const char *src) {
    while (src && *src) dst[pos++] = *src++;
    dst[pos] = '\0';
    return pos;
}

static void tz_label(int tz, char *out) {
    int p = 0;
    out[p++] = 'U';
    out[p++] = 'T';
    out[p++] = 'C';
    if (tz >= 0) out[p++] = '+';
    else { out[p++] = '-'; tz = -tz; }
    if (tz >= 10) out[p++] = (char)('0' + tz / 10);
    out[p++] = (char)('0' + tz % 10);
    out[p] = '\0';
}

static void step_label(int n, int total, char *out) {
    int p = g_utoa((uint32_t)n, out);
    out[p++] = '/';
    p += g_utoa((uint32_t)total, out + p);
    out[p] = '\0';
}

static int in_rect(const ui_rect *r) {
    return g_point_in(r, g_mx, g_my);
}

static int clicked(const ui_rect *r) {
    return g_mclicked && g_point_in(r, g_mx, g_my);
}

static void layout(void) {
    int w = gW - 64;
    int h = gH - 48;
    if (w > 1000) w = 1000;
    if (h > 720) h = 720;
    g_card.x = (gW - w) / 2;
    g_card.y = (gH - h) / 2;
    g_card.w = w;
    g_card.h = h;

    g_btn_primary.w = 260;
    g_btn_primary.h = 56;
    g_btn_primary.x = g_card.x + g_card.w - 44 - g_btn_primary.w;
    g_btn_primary.y = g_card.y + g_card.h - 84;

    g_btn_back.w = 180;
    g_btn_back.h = 56;
    g_btn_back.x = g_card.x + 44;
    g_btn_back.y = g_btn_primary.y;

    g_btn_alt.w = 180;
    g_btn_alt.h = 56;
    g_btn_alt.x = g_card.x + g_card.w - 44 - g_btn_alt.w - 16 - g_btn_primary.w;
    g_btn_alt.y = g_btn_primary.y;
}

static void draw_background(void) {
    /* 安装向导只在状态变化时重绘；纯色底比逐像素渐变省得多，
     * QEMU TCG 下整屏渐变每帧重画会把交互拖到个位数帧率。 */
    ui_rect_fill((ui_rect){ 0, 0, gW, gH }, C_BG);
    ui_shadow(g_card, 18, 18);
    ui_round_panel(g_card, 18, C_BORDER, C_PANEL);
}

static void draw_header(const char *heading, const char *hint, int step_no) {
    ui_text_big(g_card.x + 44, g_card.y + 26,
                install_text(IT_APP_TITLE, s.lang), C_TEXT);
    ui_text_transparent(g_card.x + 44, g_card.y + 98,
                        install_text(IT_APP_SUBTITLE, s.lang), C_DIM);

    if (step_no > 0) {
        char buf[16];
        int total = (step_no >= 4) ? 4 : 3;
        step_label(step_no, total, buf);
        int w = ui_text_width(buf);
        ui_text_transparent(g_card.x + g_card.w - 44 - w,
                            g_card.y + 44, buf, C_ACCENT);
    }

    if (heading) {
        ui_text_big(g_card.x + 44, g_card.y + 140, heading, C_TEXT);
    }
    if (hint) {
        ui_text_wrap(g_card.x + 44, g_card.y + 212, g_card.w - 88, 34,
                     hint, C_DIM, 2);
    }
}

/* ------------------------------------------------------------
 * 绘制
 * ------------------------------------------------------------ */

static void draw_buttons(const char *primary_label, int show_back) {
    int hov = in_rect(&g_btn_primary);
    gui_button(g_btn_primary, primary_label, hov, 1);

    if (show_back) {
        hov = in_rect(&g_btn_back);
        gui_button(g_btn_back, install_text(IT_BTN_BACK, s.lang), hov, 0);
    }
}

static void draw_region_page(void) {
    draw_background();
    draw_header(install_text(IT_STEP_REGION, s.lang),
                install_text(IT_REGION_HINT, s.lang), 1);

    int n = install_region_count();
    int gap = 6;
    int colw = (g_card.w - 88 - gap) / 2;
    int y0 = g_card.y + 292;
    int avail = (g_card.y + g_card.h - 100) - y0;
    int rowh = avail / 7 - gap;
    if (rowh > 36) rowh = 36;
    if (rowh < 26) rowh = 26;

    g_region_n = 0;
    for (int i = 0; i < n && i < 16; i++) {
        int col = i % 2;
        int row = i / 2;
        ui_rect r;
        r.x = g_card.x + 44 + col * (colw + gap);
        r.y = y0 + row * (rowh + gap);
        r.w = colw;
        r.h = rowh;
        g_regions[i] = r;
        g_region_n++;

        int sel = (i == s.region);
        uint32_t fill = sel ? C_SEL : C_PANEL2;
        uint32_t border = sel ? C_ACCENT : C_BORDER;
        if (in_rect(&r)) border = C_ACCENT2;
        ui_round_panel(r, 8, border, fill);

        const struct InstallRegion *reg = install_region_at(i);
        const char *name = (reg && s.lang) ? reg->name_zh : (reg ? reg->name_en : "");
        if (reg && !s.lang) name = reg->name_en;
        ui_text_transparent(r.x + 14, r.y + 1, name,
                            sel ? C_TEXT : C_DIM);

        char tz[12];
        tz_label(reg ? reg->tz : 0, tz);
        int tw = ui_text_width(tz);
        ui_text_transparent(r.x + r.w - 14 - tw, r.y + 1, tz,
                            sel ? C_ACCENT : C_DIM);
    }

    draw_buttons(install_text(IT_BTN_NEXT, s.lang), 0);
}

static void draw_field(int index, const char *label, const char *value,
                       int mask) {
    ui_rect r = g_fields[index];
    ui_text_transparent(r.x, r.y - 26, label, C_DIM);

    int focus = (s.focus == index);
    ui_round_panel(r, 8, focus ? C_ACCENT : C_BORDER,
                   focus ? C_PANEL3 : C_PANEL2);

    int max_chars = (r.w - 28) / 16;
    if (max_chars < 1) max_chars = 1;

    char shown[40];
    int len = g_strlen(value);
    int visible = len;
    if (visible > max_chars) visible = max_chars;
    if (visible > 31) visible = 31;

    int p = 0;
    for (int i = 0; i < visible; i++) {
        shown[p++] = mask ? '*' : value[i];
    }
    shown[p] = '\0';
    ui_text_transparent(r.x + 14, r.y + 10, shown, C_TEXT);

    if (focus && ((s.tick / 450) & 1) == 0) {
        int cpos = len;
        if (cpos > max_chars) cpos = max_chars;
        int cx = r.x + 14 + cpos * 16;
        if (cx > r.x + r.w - 16) cx = r.x + r.w - 16;
        ui_rect_fill((ui_rect){ cx, r.y + 12, 2, 28 }, C_ACCENT);
    }
}

static void draw_user_page(void) {
    draw_background();
    draw_header(install_text(IT_STEP_USER, s.lang),
                install_text(IT_USER_HINT, s.lang), 2);

    int x = g_card.x + 44;
    int y = g_card.y + 292;
    int w = g_card.w - 88;

    for (int i = 0; i < 3; i++) {
        g_fields[i].x = x;
        g_fields[i].y = y + i * 88;
        g_fields[i].w = w;
        g_fields[i].h = 52;
    }

    draw_field(0, install_text(IT_USERNAME, s.lang), s.user, 0);
    draw_field(1, install_text(IT_PASSWORD, s.lang), s.pass, 1);
    draw_field(2, install_text(IT_CONFIRM, s.lang), s.pass2, 1);

    if (s.error_id) {
        ui_text_wrap(x, y + 3 * 88 - 18, w, 34,
                     install_text(s.error_id, s.lang), C_ERR, 1);
    }

    draw_buttons(install_text(IT_BTN_NEXT, s.lang), 1);
}

static void draw_boot_page(void) {
    draw_background();
    draw_header(install_text(IT_STEP_BOOT, s.lang),
                install_text(IT_BOOT_HINT, s.lang), 3);

    int x = g_card.x + 44;
    int w = g_card.w - 88;
    int y = g_card.y + 292;
    int h = 112;
    int gap = 16;

    for (int i = 0; i < 2; i++) {
        g_boots[i].x = x;
        g_boots[i].y = y + i * (h + gap);
        g_boots[i].w = w;
        g_boots[i].h = h;

        int sel = (s.boot_mode == (i == 0 ? 1 : 0));
        uint32_t border = sel ? C_ACCENT : C_BORDER;
        if (in_rect(&g_boots[i])) border = C_ACCENT2;
        ui_round_panel(g_boots[i], 10, border, sel ? C_SEL : C_PANEL2);

        const char *title = install_text(i == 0 ? IT_BOOT_GUI : IT_BOOT_TTY, s.lang);
        const char *desc  = install_text(i == 0 ? IT_BOOT_GUI_DESC : IT_BOOT_TTY_DESC, s.lang);
        ui_text_transparent(x + 20, y + i * (h + gap) + 12, title,
                            sel ? C_TEXT : C_DIM);
        ui_text_transparent(x + 20, y + i * (h + gap) + 52, desc, C_DIM);
    }

    /* 明确告知安装内容：完整系统（全部应用/壁纸/字体），不是精简版。 */
    ui_text_wrap(x, y + 2 * (h + gap) + 12, w, 32,
                 install_text(IT_FULL_NOTE, s.lang), C_ACCENT, 2);

    draw_buttons(install_text(IT_BTN_INSTALL, s.lang), 1);
}

static const char *stage_text(void) {
    switch (s.stage) {
        case INST_STAGE_COPY:    return install_text(IT_PROGRESS_COPY, s.lang);
        case INST_STAGE_VERIFY:  return install_text(IT_PROGRESS_VERIFY, s.lang);
        case INST_STAGE_FINISH:  return install_text(IT_PROGRESS_FINISH, s.lang);
        case INST_STAGE_DONE:    return install_text(IT_STEP_DONE, s.lang);
        default:                 return install_text(IT_PROGRESS_PREP, s.lang);
    }
}

static void draw_progress_page(void) {
    draw_background();
    draw_header(install_text(IT_STEP_PROGRESS, s.lang), 0, 4);

    int x = g_card.x + 44;
    int w = g_card.w - 88;
    int y = g_card.y + 360;

    ui_text_transparent(x, y - 46, stage_text(), C_DIM);

    /* 自绘进度条：ui_progress_draw 会在轨道右侧再打印一次百分比，
     * 与我们自己的百分比重复，而且会越出卡片边界。 */
    ui_round_fill((ui_rect){ x, y, w, 30 }, 15, C_PANEL3);
    int fill_w = w * s.progress / 100;
    if (fill_w > 0) {
        ui_round_fill((ui_rect){ x, y, fill_w, 30 }, 15, C_ACCENT2);
        if (fill_w > 12) {
            ui_round_fill((ui_rect){ x + 3, y + 4, fill_w - 6, 10 }, 5, C_ACCENT3);
        }
    }

    char pct[8];
    int p = g_utoa((uint32_t)s.progress, pct);
    pct[p++] = '%';
    pct[p] = '\0';
    int tw = ui_text_width(pct);
    ui_text_transparent(x + w - tw, y + 46, pct, C_ACCENT);
}

static void summary_line(int y, const char *label, const char *value) {
    char line[192];
    int p = 0;
    p = app_str(line, p, label);
    p = app_str(line, p, "：");
    p = app_str(line, p, value);
    ui_text_transparent(g_card.x + 44, y, line, C_TEXT);
}

static void draw_done_page(void) {
    draw_background();
    draw_header(install_text(IT_STEP_DONE, s.lang),
                install_text(IT_DONE_HINT, s.lang), 0);

    const struct InstallRegion *reg = install_region_at(s.region);
    char region[96];
    int p = 0;
    if (reg) {
        p = app_str(region, p, s.lang ? reg->name_zh : reg->name_en);
        p = app_str(region, p, "  ");
        char tz[12];
        tz_label(s.tz, tz);
        p = app_str(region, p, tz);
    } else {
        region[0] = '\0';
    }

    int y = g_card.y + 320;
    summary_line(y, install_text(IT_DONE_USER, s.lang), s.user);
    summary_line(y + 44, install_text(IT_DONE_REGION, s.lang), region);
    summary_line(y + 88, install_text(IT_DONE_BOOT, s.lang),
                 install_text(s.boot_mode ? IT_BOOT_GUI : IT_BOOT_TTY, s.lang));

    char cd[64];
    int q = 0;
    int sec = (s.down_ms + 999) / 1000;
    q = app_str(cd, q, s.lang ? "将在 " : "Restarting in ");
    q += g_utoa((uint32_t)sec, cd + q);
    q = app_str(cd, q, s.lang ? " 秒后自动重启" : " seconds");

    ui_text_transparent(g_btn_primary.x, g_btn_primary.y - 46, cd, C_DIM);
    gui_button(g_btn_primary, install_text(IT_BTN_REBOOT, s.lang),
               in_rect(&g_btn_primary), 1);
}

static void draw_error_page(void) {
    draw_background();
    draw_header(install_text(IT_STEP_ERROR, s.lang),
                install_text(s.error_id, s.lang), 0);

    gui_button(g_btn_alt, install_text(IT_BTN_SHUTDOWN, s.lang),
               in_rect(&g_btn_alt), 0);
    gui_button(g_btn_primary, install_text(IT_BTN_RETRY, s.lang),
               in_rect(&g_btn_primary), 1);
}

static void render_all(void) {
    layout();

    switch (s.step) {
        case STEP_REGION:   draw_region_page(); break;
        case STEP_USER:     draw_user_page(); break;
        case STEP_BOOT:     draw_boot_page(); break;
        case STEP_PROGRESS: draw_progress_page(); break;
        case STEP_DONE:     draw_done_page(); break;
        default:            draw_error_page(); break;
    }
}

/* ------------------------------------------------------------
 * 安装执行
 * ------------------------------------------------------------ */

static int map_error(int result) {
    switch (result) {
        case INST_ERR_SOURCE_BACKEND:
        case INST_ERR_SOURCE_READ:   return IT_ERR_SOURCE;
        case INST_ERR_NO_TARGET:     return IT_ERR_NO_TARGET;
        case INST_ERR_TARGET_SMALL:  return IT_ERR_TARGET_SMALL;
        case INST_ERR_VERIFY:        return IT_ERR_VERIFY;
        default:                     return IT_ERR_WRITE;
    }
}

static void progress_cb(int percent, int stage, void *ctx) {
    (void)ctx;
    /* 只在阶段变化或百分比前进 2% 以上时重绘，避免每 1% 都整屏绘制。 */
    if (stage == s.stage && percent < 100 &&
        s.last_percent_draw >= 0 && percent - s.last_percent_draw < 2) {
        return;
    }
    s.progress = percent;
    s.stage = stage;
    s.last_percent_draw = percent;
    render_all();
    ui_swap();
    g_need_render = 0;
}

static void begin_install(void) {
    gui_cursor_erase();

    s.step = STEP_PROGRESS;
    s.progress = 0;
    s.stage = INST_STAGE_PREP;
    s.last_percent_draw = -1;
    render_all();
    ui_swap();
    g_need_render = 0;

    struct InstallOptions opt;
    opt.username[0] = '\0';
    opt.password[0] = '\0';
    g_copy(opt.username, s.user, (int)sizeof(opt.username));
    g_copy(opt.password, s.pass, (int)sizeof(opt.password));
    opt.boot_mode = (uint8_t)(s.boot_mode ? 1 : 0);
    opt.lang = (uint8_t)(s.lang ? 1 : 0);
    opt.region_id = (uint8_t)s.region;
    opt.timezone = (int8_t)s.tz;
    opt.payload_sectors = g_media.payload_sectors;

    kserial_puts("[INSTALL] start\r\n");
    int rc = install_execute(&opt, progress_cb, 0);
    kserial_puts("[INSTALL] result=");
    {
        char num[8];
        int p = g_utoa((uint32_t)rc, num);
        num[p] = '\0';
        kserial_puts(num);
    }
    kserial_puts("\r\n");

    s.result = rc;
    if (rc == INST_OK) {
        s.step = STEP_DONE;
        s.down_ms = 10000;
    } else {
        s.step = STEP_ERROR;
        s.error_id = map_error(rc);
    }
    render_all();
    ui_swap();
    g_need_render = 0;
}

/* ------------------------------------------------------------
 * 交互
 * ------------------------------------------------------------ */

static int valid_username(const char *name) {
    if (!auth_name_valid(name)) return 0;
    if (g_strcmp(name, "root") == 0) return 0;
    return 1;
}

static int validate_user(void) {
    if (!valid_username(s.user)) return IT_ERR_NAME;
    if (g_strlen(s.pass) < 4) return IT_ERR_PASS_SHORT;
    if (g_strcmp(s.pass, s.pass2) != 0) return IT_ERR_PASS_MISMATCH;
    return 0;
}

static void type_char(char *buf, int cap, char c) {
    int n = g_strlen(buf);
    if (n < cap - 1) {
        buf[n] = c;
        buf[n + 1] = '\0';
    }
}

static void handle_region_key(char c) {
    int n = install_region_count();
    if (c == 0xF6 || c == 0xF1) {
        s.region = (s.region + n - 1) % n;
    } else if (c == 0xF7 || c == 0xF2 || c == '\t') {
        s.region = (s.region + 1) % n;
    }

    const struct InstallRegion *reg = install_region_at(s.region);
    if (reg) {
        s.lang = reg->lang;
        s.tz = reg->tz;
    }

    if (c == '\r') {
        s.step = STEP_USER;
        s.focus = 0;
        s.error_id = 0;
    }
}

static void handle_user_key(char c) {
    if (c == '\t') {
        s.focus = (s.focus + 1) % 3;
        return;
    }
    if (c == '\r') {
        if (s.focus < 2) {
            s.focus++;
            return;
        }
        int err = validate_user();
        if (err) {
            s.error_id = err;
            return;
        }
        s.error_id = 0;
        s.step = STEP_BOOT;
        return;
    }
    if (c == '\b') {
        if (s.focus == 0) {
            int n = g_strlen(s.user);
            if (n > 0) s.user[n - 1] = '\0';
        } else if (s.focus == 1) {
            int n = g_strlen(s.pass);
            if (n > 0) s.pass[n - 1] = '\0';
        } else {
            int n = g_strlen(s.pass2);
            if (n > 0) s.pass2[n - 1] = '\0';
        }
        return;
    }
    if (c < 0x20 || c > 0x7E) return;

    if (s.focus == 0) {
        int ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                 (c >= '0' && c <= '9') || c == '_';
        if (ok) type_char(s.user, (int)sizeof(s.user), c);
    } else if (s.focus == 1) {
        if (c != ' ') type_char(s.pass, (int)sizeof(s.pass), c);
    } else {
        if (c != ' ') type_char(s.pass2, (int)sizeof(s.pass2), c);
    }
}

static void handle_boot_key(char c) {
    if (c == '\t' || c == 0xF1 || c == 0xF2) {
        s.boot_mode = s.boot_mode ? 0 : 1;
    }
    if (c == '\r') {
        begin_install();
    }
}

static int handle_keys(void) {
    int any = 0;
    for (int i = 0; i < 16; i++) {
        char c = gui_kb_read();
        if (!c) break;
        any = 1;

        if (s.step == STEP_REGION) {
            handle_region_key(c);
        } else if (s.step == STEP_USER) {
            handle_user_key(c);
        } else if (s.step == STEP_BOOT) {
            handle_boot_key(c);
        }
    }
    return any;
}

static int handle_mouse(void) {
    if (!g_mclicked) return 0;

    if (s.step == STEP_REGION) {
        for (int i = 0; i < g_region_n; i++) {
            if (in_rect(&g_regions[i])) {
                s.region = i;
                const struct InstallRegion *reg = install_region_at(i);
                if (reg) { s.lang = reg->lang; s.tz = reg->tz; }
                return 1;
            }
        }
        if (clicked(&g_btn_primary)) { s.step = STEP_USER; return 1; }
        return 0;
    }

    if (s.step == STEP_USER) {
        for (int i = 0; i < 3; i++) {
            if (in_rect(&g_fields[i])) { s.focus = i; return 1; }
        }
        if (clicked(&g_btn_back)) {
            s.step = STEP_REGION;
            s.error_id = 0;
            return 1;
        }
        if (clicked(&g_btn_primary)) {
            int err = validate_user();
            if (err) { s.error_id = err; return 1; }
            s.error_id = 0;
            s.step = STEP_BOOT;
            return 1;
        }
        return 0;
    }

    if (s.step == STEP_BOOT) {
        for (int i = 0; i < 2; i++) {
            if (in_rect(&g_boots[i])) {
                s.boot_mode = (i == 0) ? 1 : 0;
                return 1;
            }
        }
        if (clicked(&g_btn_back)) { s.step = STEP_USER; return 1; }
        if (clicked(&g_btn_primary)) { begin_install(); return 1; }
        return 0;
    }

    if (s.step == STEP_DONE) {
        if (clicked(&g_btn_primary)) reboot();
        return 0;
    }

    if (s.step == STEP_ERROR) {
        if (clicked(&g_btn_primary)) { begin_install(); return 1; }
        if (clicked(&g_btn_alt)) acpi_power_off();
        return 0;
    }
    return 0;
}

/* ------------------------------------------------------------
 * 入口
 * ------------------------------------------------------------ */

static void fallback_text_mode(void) {
    tty_set_screen_output(1);
    tty_clear();
    printk("SaylterOS Setup\n");
    printk("%s\n", install_text(IT_ERR_VBE, 1));
    printk("%s\n", install_text(IT_ERR_VBE, 0));
    printk("Use the legacy installer image if this machine has no VBE.\n");
    gui_delay_ms(8000);
    reboot();
}

void gui_install_main(const struct InstallMarker *media) {
    if (media) g_media = *media;

    if (!vbe_is_enabled() || vbe_current.width < 1024 || vbe_current.height < 720) {
        fallback_text_mode();
    }

    gW = (int)vbe_current.width;
    gH = (int)vbe_current.height;

    gui_theme_apply(GUI_THEME_DARK_ORANGE);
    (void)ps2_mouse_init();
    gui_kb_begin();
    slyzfs_set_quiet(1);

    s.step = STEP_REGION;
    s.region = 0;
    s.lang = 1;
    s.tz = 8;
    s.boot_mode = 1;
    s.focus = 0;
    s.error_id = 0;
    s.progress = 0;
    s.stage = INST_STAGE_PREP;
    s.result = INST_OK;
    s.down_ms = 10000;
    s.tick = 0;
    s.last_blink = -1;
    s.last_percent_draw = -1;
    s.user[0] = '\0';
    s.pass[0] = '\0';
    s.pass2[0] = '\0';

    int last_sec = -1;

    for (;;) {
        gui_mouse_update();

        int changed = handle_keys();
        changed |= handle_mouse();
        s.tick += 16;

        /* 输入框光标闪烁：只在相位翻转时重绘。 */
        if (s.step == STEP_USER) {
            int blink = (int)((s.tick / 450) & 1u);
            if (blink != s.last_blink) {
                s.last_blink = blink;
                changed = 1;
            }
        }

        if (s.step == STEP_DONE) {
            if (s.down_ms > 0) {
                s.down_ms -= 16;
                int sec = (s.down_ms + 999) / 1000;
                if (sec != last_sec) {
                    last_sec = sec;
                    changed = 1;
                }
                if (s.down_ms <= 0) reboot();
            }
        }

        if (changed) g_need_render = 1;

        if (g_need_render) {
            gui_cursor_erase();
            render_all();
            gui_cursor_draw(g_mx, g_my);
            ui_swap();
            g_need_render = 0;
        } else if (g_mmoved) {
            /* 鼠标移动只交换光标附近的小矩形，不重画整页。 */
            gui_present_cursor();
        }

        gui_delay_ms(16);
    }
}
