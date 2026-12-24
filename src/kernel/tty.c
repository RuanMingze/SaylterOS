/* ============================================================
 * tty.c - SaylterOS 终端驱动
 * ------------------------------------------------------------
 * 双后端：
 *   1. 图形后端（默认）：VBE 线性帧缓冲 + 16x32 VGA ROM 字体。
 *      字符矩阵保存在影子缓冲 cells[][] 里，绘制时按单元格渲染到
 *      backbuffer 再回写屏幕；分辨率由 bootloader 选出的 VBE 模式决定，
 *      因此可以比 80x25 文本模式大得多。
 *   2. 文本后端（回退）：VBE 不可用时沿用 0xB8000 + CRTC 硬件光标，
 *      保证老机器/无 VBE 环境仍能进 shell。
 *
 * 光标在图形模式下没有硬件支持，按单元格重绘实现：
 *   - 插入模式：整格反色（相当于方块光标）
 *   - 覆盖模式：底部 3 像素下划线
 *
 * 所有绘制都经过 cells[][]，滚动/批刷新/光标恢复互不干扰。
 * ============================================================ */

#include <stdint.h>
#include <stdarg.h>
#include "io.h"
#include "tty.h"
#include "vbe.h"
#include "mouse.h"
#include "unicode.h"
#include "debug.h"
#include "clock.h"

/* VGA 文本模式常量 */
#define VGA_MEM   0xB8000
#define VGA_PORT  0x3D4    /* CRTC 地址寄存器 */
#define VGA_DATA  0x3D5    /* CRTC 数据寄存器 */

#define CRT_CURSOR_START 0x0A
#define CRT_CURSOR_END   0x0B
#define CRT_CURSOR_HIGH  0x0E
#define CRT_CURSOR_LOW   0x0F

/* 图形终端上限：128 列 x 56 行（2048x1792 字符栅格）。
 * 1600x1200 模式下实际为 100x37；上限只用于静态数组定尺寸。
 * 14336 字节 BSS，仍在 0xB8000 红线以内。 */
#define TTY_MAX_COLS  128
#define TTY_MAX_ROWS  56

#define GFX_FONT_W    16
#define GFX_FONT_H    32

/* 默认颜色：黑底白字 */
#define COLOR_DEFAULT 0x0F

/* 16 色 VGA 调色板（0x00RRGGBB） */
static const uint32_t vga_palette[16] = {
    0x00000000u, 0x000000AAu, 0x0000AA00u, 0x0000AAAAu,
    0x00AA0000u, 0x00AA00AAu, 0x00AA5500u, 0x00AAAAAAu,
    0x00555555u, 0x005555FFu, 0x0055FF55u, 0x0055FFFFu,
    0x00FF5555u, 0x00FF55FFu, 0x00FFFF55u, 0x00FFFFFFu
};

/* ---- 全局状态 ---- */
static uint16_t tty_cols = 80;
static uint16_t tty_rows = 25;
static uint8_t  tty_gfx = 0;
static uint16_t cursor_x = 0;
static uint16_t cursor_y = 0;
static uint8_t  tty_color = COLOR_DEFAULT;
static uint16_t scroll_limit = 24;
/* 屏幕输出开关：启动阶段关闭后，printk 只写串口，
 * 屏幕上只保留图形启动画面与登录界面。 */
static int g_screen_output = 1;
/* GUI 独占：进入图形会话后为 1。此时任何"打开屏幕输出"的请求都被
 * 忽略，tty_clear/tty_repaint 也一律不执行——否则后台 printk（授时、
 * 挂载、错误日志）会把图形画面往上顶一行，输入与重绘随之错位。 */
static int g_gui_exclusive;

/* 图形模式光标形态：1 = 方块（插入），0 = 下划线（覆盖） */
static uint8_t gfx_cursor_block = 1;

/* 影子字符矩阵：图形模式下的唯一可信状态。
 * 每个单元 32 位：(attr << 24) | Unicode 码位。
 * 汉字占两个单元：头格存码位，续格存 CELL_CONT，绘制时由头格
 * 一并画满 32px 宽，续格本身不出墨。 */
#define CELL_CONT 0xFFFFu

static uint32_t cells[TTY_MAX_ROWS][TTY_MAX_COLS];

/* 批量绘制深度：tty_begin_batch / tty_end_batch 之间的所有字符输出
 * 合并成一次上屏。光标闪烁、鼠标补画与脏区提交都在 tty_end_batch
 * 收口，避免每个字符都发一条 GPU 呈现命令。 */
static int batch_depth = 0;

/* 批次内发生过绘制、等待批次结束时统一上屏。 */
static int g_present_pending = 0;

/* 两次真正上屏之间的最小间隔（毫秒）。
 *
 * 终端连续输出（help、cat 大文件）时，每一行都可能触发一次整屏滚动：
 * CPU 搬移整块 backbuffer 之后再让 GPU transfer 整屏。实测 VirtGpu 下
 * 一次整屏呈现约 10~14 ms，一屏 help 文本要滚几十次，输出就被拖到十几秒。
 * 把呈现节流到 16 ms（约 60 Hz）后，中途的滚屏只累积脏区，由下一帧
 * 合并提交；屏幕观感仍是"连续滚动"，命令耗时却下降一个数量级。 */
#define TTY_PRESENT_MIN_MS 16u
static uint32_t g_present_last_ms = 0;

/* ============================================================
 * TTY 鼠标与回滚历史
 * ------------------------------------------------------------
 * 光标直接画在 LFB 上，移动/覆盖时按 cells[][] 重画受影响单元格，
 * 不保存屏幕像素，避免文字更新后旧像素被"还原"成花屏。
 * 回滚历史是一个行环形缓冲：每次滚屏把最上面一行推进去，滚轮向上
 * 时按历史行重新渲染整屏，向下回到实时画面。
 * ============================================================ */
#define TTY_HIST_LINES 256

static uint32_t hist[TTY_HIST_LINES][TTY_MAX_COLS];
static int hist_head;                 /* 下一个写入槽 */
static int hist_count;
static int view_off;                  /* 0=实时；>0=向上回滚的行数 */

static int mouse_on;
static int mouse_shown;
static int mouse_x, mouse_y;

/* 与 GUI 桌面完全相同的 16x24 箭头指针：
 * X = 黑色描边，W = 白色填充，. = 透明。
 * TTY 直接写 LFB，不能用 backbuffer 的 save/restore，所以擦除时
 * 按 cells[][] 重画受影响单元格。 */
#define TTY_CURSOR_W 16
#define TTY_CURSOR_H 24

static const char *const tty_cursor_img[TTY_CURSOR_H] = {
    "X...............",
    "XX..............",
    "XWX.............",
    "XWWX............",
    "XWWWX...........",
    "XWWWWX..........",
    "XWWWWWX.........",
    "XWWWWWWX........",
    "XWWWWWWWX.......",
    "XWWWWWWWWX......",
    "XWWWWWWWWWX.....",
    "XWWWWWWWWWWX....",
    "XWWWWWWWWWWWX...",
    "XWWWWWWWWWWWWX..",
    "XWWWWWXXXXXXXX..",
    "XWWXWWX.........",
    "XWX.XWWX........",
    "XX..XWWX........",
    "X....XWWX.......",
    ".....XWWX.......",
    "......XWWX......",
    "......XWWX......",
    ".......XX.......",
    "................"
};

/* forward declarations */
static void tty_newline(void);
static void tty_update_hw_cursor(void);
static void tty_text_scroll(void);
static void gfx_scroll_up(void);
static void gfx_draw_glyph(int x, int y);
static void gfx_draw_cursor_overlay(void);
static void gfx_present(void);
static void gfx_present_with_mouse(void);
static void gfx_paint_row(int y);
static void tty_view_repaint(void);
static void tty_mouse_paint(void);
static void tty_mouse_erase(void);
static void tty_mouse_poll(void);
static void tty_snap_live(void);

/* ============================================================
 * 基础工具
 * ============================================================ */

static inline uint32_t attr_fg(uint8_t attr) {
    return vga_palette[attr & 0x0Fu];
}

static inline uint32_t attr_bg(uint8_t attr) {
    return vga_palette[(attr >> 4) & 0x0Fu];
}

static inline uint32_t cell_value(char c, uint8_t attr) {
    return ((uint32_t)attr << 24) | (uint32_t)(uint8_t)c;
}

static inline uint32_t cell_make(uint32_t cp, uint8_t attr) {
    return ((uint32_t)attr << 24) | (cp & 0x00FFFFFFu);
}

static inline uint32_t cell_cp(uint32_t cell) {
    return cell & 0x00FFFFFFu;
}

static inline uint8_t cell_attr(uint32_t cell) {
    return (uint8_t)(cell >> 24);
}

/* 文本后端（0xB8000）仍是 16 位单元：高字节属性、低字节字符。
 * 中文只能显示成替代符，所以这里单独给一套转换。 */
static inline uint16_t vga_cell(uint16_t cp, uint8_t attr) {
    return (uint16_t)(((uint16_t)attr << 8) | (uint8_t)cp);
}

static inline uint16_t vga_blank(uint8_t attr) {
    return vga_cell(' ', attr);
}

static inline uint32_t blank_cell(uint8_t attr) {
    return cell_value(' ', attr);
}

/* 单元是否属于一个双宽字符的头格 */
static inline int cell_is_wide_head(uint32_t cell) {
    uint32_t cp = cell_cp(cell);
    return (cp != CELL_CONT) && (utf32_width(cp) == 2);
}

static inline uint16_t *text_mem(void) {
    return (uint16_t *)VGA_MEM;
}

uint16_t tty_get_cols(void) { return tty_cols; }
uint16_t tty_get_rows(void) { return tty_rows; }
uint16_t tty_get_cursor_x(void) { return cursor_x; }
uint16_t tty_get_cursor_y(void) { return cursor_y; }

/* ============================================================
 * 图形后端：脏矩形与单元格绘制
 * ============================================================ */

/* ============================================================
 * 图形终端：直写帧缓冲
 * ------------------------------------------------------------
 * 单缓冲策略：字形直接渲染到 VBE LFB，不再维护 backbuffer→LFB 的
 * 逐字符复制。字符写入的显存流量因此减半，这是无 GPU 加速环境下
 * 最直接的优化；backbuffer 只保留给 GUI 使用。
 * ============================================================ */

/* 只画字符像素，不含光标。
 * 双宽字符的续格不单独出墨：它由头格一次性画满 32px。
 * 若被单独要求重绘（行编辑清格、光标扫过），则回溯到同一行的
 * 头格重画，保证不会留下半截汉字。 */
static void gfx_draw_glyph(int x, int y) {
    if (x < 0 || y < 0 || x >= (int)tty_cols || y >= (int)tty_rows) return;
    uint32_t cell = cells[y][x];
    uint32_t cp = cell_cp(cell);
    uint8_t attr = cell_attr(cell);

    if (cp == CELL_CONT) {
        if (x > 0 && cell_is_wide_head(cells[y][x - 1])) {
            uint32_t head = cells[y][x - 1];
            vbe_fb_draw_cjk((uint16_t)(x - 1), (uint16_t)y, cell_cp(head),
                            attr_fg(cell_attr(head)), attr_bg(cell_attr(head)));
        }
        return;
    }

    if (utf32_width(cp) == 2) {
        vbe_fb_draw_cjk((uint16_t)x, (uint16_t)y, cp, attr_fg(attr), attr_bg(attr));
    } else {
        vbe_fb_draw_char((uint16_t)x, (uint16_t)y, (char)cp,
                         attr_fg(attr), attr_bg(attr));
    }
}

/* 光标闪烁计时：统一时钟（TSC 校准，毫秒精度）。
 *
 * 原先直接 latch PIT 通道 0 的 16 位递减计数器并累加"两次采样差值"，
 * 前提是两次采样之间不会跨圈。抢占式调度把 PIT 改成 1 kHz 之后，
 * 计数器每 1 ms 就回绕一次，而终端刷新间隔是十几毫秒，那种累加会
 * 静默算错——光标会变成几百秒才闪一下。改用 clock 的毫秒计时后，
 * 闪烁节奏与 PIT 分频、PIT 是否被重编程完全无关。 */
#define CURSOR_BLINK_HALF_MS 500u

static uint32_t cursor_last_ms = 0;
static uint32_t cursor_accum_ms = 0;
static int cursor_on = 1;

static void gfx_draw_cursor_overlay(void) {
    if (cursor_x >= tty_cols || cursor_y >= tty_rows) return;
    uint32_t cell = cells[cursor_y][cursor_x];
    uint8_t attr = cell_attr(cell);
    uint32_t fg = attr_fg(attr);

    /* 光标宽度跟随字符：汉字 32px，ASCII 16px。
     * 光标只落在头格，不会停在续格上。 */
    uint16_t cw = cell_is_wide_head(cell) ? (uint16_t)(GFX_FONT_W * 2)
                                          : (uint16_t)GFX_FONT_W;

    /* 任何一次显式重绘都视为"用户又在操作"，光标立即恢复可见并重新计时 */
    cursor_on = 1;
    cursor_accum_ms = 0;

    if (gfx_cursor_block) {
        /* Ins 插入模式：底部半个字符高度的实心块 */
        vbe_fb_fill_rect((uint16_t)(cursor_x * GFX_FONT_W),
                         (uint16_t)(cursor_y * GFX_FONT_H + GFX_FONT_H / 2),
                         cw, GFX_FONT_H / 2, fg);
    } else {
        /* 默认（覆盖）模式：底部粗横线，类似加粗的下划线 */
        vbe_fb_fill_rect((uint16_t)(cursor_x * GFX_FONT_W),
                         (uint16_t)(cursor_y * GFX_FONT_H + GFX_FONT_H - 5),
                         cw, 5, fg);
    }
}

/* 终端刷新出口。
 * 无 GPU 时 vbe_fb_* 直写 LFB，这里无事可做；virtio 扫描输出激活
 * 后 vbe_fb_* 改为写 backbuffer 并累积脏区，这里把脏区一次性交给
 * GPU 上屏。tty 的所有输出路径都在这一个点收敛，因此每个刷新周期
 * （一行输出、一次滚动、一次清屏）只产生一次 GPU 命令。 */
static void gfx_present(void) {
    /* 批次内（一次 printk 的所有字符）只记录"待上屏"，由 tty_end_batch
     * 合并提交。这是本文件 batch 机制原本的设计意图——此前 begin/end
     * 只改了计数却没人读取，结果每个字符都触发一次完整上屏。
     *
     * VirtGpu 接管扫描输出后，每次上屏都是一条 virtio 2D 命令加等待；
     * 一屏 help 文本要发上千条命令，输出能拖到十几秒。合并成"一行一次"
     * 后，命令数下降两个数量级。 */
    if (batch_depth > 0) {
        g_present_pending = 1;
        return;
    }

    /* 时间节流：距上次真正上屏不足 16 ms 就只保留脏区，
     * 由下一个批次（或 tty_tick）合并提交。 */
    uint32_t now = clock_ms();
    if ((uint32_t)(now - g_present_last_ms) < TTY_PRESENT_MIN_MS) {
        g_present_pending = 1;
        return;
    }

    g_present_last_ms = now;
    g_present_pending = 0;
    vbe_fb_present();
}

/* 刷新批次的统一收口：先泵一次鼠标输入，再补画指针，最后上屏。
 *
 * 为什么必须在"上屏"这个位置泵输入：
 *   终端输出（printk/help 列表）是一整段同步调用，主循环根本回不到
 *   tty_tick()，期间鼠标事件无人消费——表现就是"输出多久，指针冻多久"。
 *   把轮询挂到每个刷新批次上，输出多少行就更新多少次指针。
 *
 * 为什么先 poll 再 paint：poll 里会擦掉旧位置的指针、写入新位置；
 * 随后 paint 再画一次，是为了盖在"刚刚输出、覆盖到指针区域"的文字之上。
 * paint 是幂等的直接像素写，重复调用只多几百次写。
 *
 * 重入保护：滚轮翻历史会走到 tty_view_repaint → 这里，若再 poll 就会
 * 递归。标志位只放行最外层一次输入泵。
 */
static int g_mouse_pump_active = 0;

static void gfx_present_with_mouse(void) {
    if (mouse_on && !g_mouse_pump_active) {
        g_mouse_pump_active = 1;
        tty_mouse_poll();
        tty_mouse_paint();
        g_mouse_pump_active = 0;
    }
    gfx_present();
}

/* ============================================================
 * TTY 鼠标 / 回滚历史
 * ============================================================ */

static void hist_push_row(const uint32_t *row) {
    for (int x = 0; x < TTY_MAX_COLS; x++) hist[hist_head][x] = row[x];
    hist_head = (hist_head + 1) % TTY_HIST_LINES;
    if (hist_count < TTY_HIST_LINES) hist_count++;
}

/* 当前视图第 y 行、第 x 列对应的字符单元。
 * view_off=0 取实时矩阵；>0 时从历史环形缓冲取。 */
static uint32_t view_cell(int x, int y) {
    int s = hist_count + y - view_off;
    if (s < 0) return blank_cell(tty_color);
    if (s < hist_count) {
        int slot = hist_head - hist_count + s;
        slot %= TTY_HIST_LINES;
        if (slot < 0) slot += TTY_HIST_LINES;
        return hist[slot][x];
    }
    int ly = s - hist_count;
    if (ly < 0 || ly >= (int)tty_rows) return blank_cell(tty_color);
    return cells[ly][x];
}

static void view_draw_cell(int x, int y) {
    if (x < 0 || y < 0 || x >= (int)tty_cols || y >= (int)tty_rows) return;
    uint32_t cell = view_cell(x, y);
    uint32_t cp = cell_cp(cell);
    uint8_t attr = cell_attr(cell);
    if (cp == CELL_CONT) {
        if (x > 0) view_draw_cell(x - 1, y);
        return;
    }
    if (utf32_width(cp) == 2) {
        vbe_fb_draw_cjk((uint16_t)x, (uint16_t)y, cp,
                        attr_fg(attr), attr_bg(attr));
    } else {
        vbe_fb_draw_char((uint16_t)x, (uint16_t)y, (char)cp,
                         attr_fg(attr), attr_bg(attr));
    }
}

/* 按当前视图（实时或历史）整屏重绘。 */
static void tty_view_repaint(void) {
    vbe_fb_clear(attr_bg(tty_color));

    for (int y = 0; y < (int)tty_rows; y++) {
        for (int x = 0; x < (int)tty_cols; x++) {
            uint32_t cell = view_cell(x, y);
            uint32_t cp = cell_cp(cell);
            uint8_t attr = cell_attr(cell);
            if (cp == CELL_CONT) continue;
            if (cp == ' ' &&
                (uint8_t)((attr >> 4) & 0x0F) == (uint8_t)((tty_color >> 4) & 0x0F)) {
                continue;
            }
            if (utf32_width(cp) == 2) {
                vbe_fb_draw_cjk((uint16_t)x, (uint16_t)y, cp,
                                attr_fg(attr), attr_bg(attr));
            } else {
                vbe_fb_draw_char((uint16_t)x, (uint16_t)y, (char)cp,
                                 attr_fg(attr), attr_bg(attr));
            }
        }
    }
    if (view_off == 0) gfx_draw_cursor_overlay();
    mouse_shown = 0;
}

/* 单像素绘制必须走统一后端，不能直接写 vbe_current.framebuffer。
 *
 * 无 GPU 加速时 vbe_fb_* 就是直写 LFB，与手写等价；但 virtio GPU
 * 扫描输出激活后，vbe_fb_* 改为写 backbuffer 并累积脏区，由
 * gfx_present() 一次性上传。若这里仍然直写 LFB，鼠标像素既没进
 * backbuffer（下一次 present 会用旧内容覆盖），也不会被脏区机制
 * 上传——表现就是 VirtGpu 模式下执行 `mouse on` 完全看不到指针。 */
static void tty_mouse_pixel(int x, int y, uint32_t color) {
    if (x < 0 || y < 0) return;
    if (x >= (int)vbe_current.width || y >= (int)vbe_current.height) return;
    vbe_fb_fill_rect((uint16_t)x, (uint16_t)y, 1, 1, color);
}

static void tty_mouse_paint(void) {
    if (!mouse_on) return;

    /* 指针必须完全落在字符网格内：网格下方/右侧可能还有几个像素
     * 不属于任何单元格，擦除时无法按 cells 还原，会留下白点。 */
    int max_x = (int)tty_cols * GFX_FONT_W - TTY_CURSOR_W;
    int max_y = (int)tty_rows * GFX_FONT_H - TTY_CURSOR_H;
    if (max_x < 0) max_x = 0;
    if (max_y < 0) max_y = 0;
    if (mouse_x > max_x) mouse_x = max_x;
    if (mouse_y > max_y) mouse_y = max_y;
    if (mouse_x < 0) mouse_x = 0;
    if (mouse_y < 0) mouse_y = 0;

    /* 与 GUI 相同的逐像素箭头：X 黑描边、W 白填充 */
    for (int row = 0; row < TTY_CURSOR_H; row++) {
        const char *line = tty_cursor_img[row];
        for (int col = 0; col < TTY_CURSOR_W; col++) {
            char c = line[col];
            if (c == 'X') {
                tty_mouse_pixel(mouse_x + col, mouse_y + row, 0x00000000u);
            } else if (c == 'W') {
                tty_mouse_pixel(mouse_x + col, mouse_y + row, 0x00FFFFFFu);
            }
        }
    }
    mouse_shown = 1;
}

/* 擦除鼠标：按当前视图重画受影响单元格（不保存像素，文字更新后
 * 也不会把旧内容还原回来）。这里不依赖 mouse_shown：任何一次
 * 重绘/滚动都可能让旧位置失去记录，无条件重画才不会留下残影。 */
static void tty_mouse_erase_cells(void) {
    int x0 = mouse_x / GFX_FONT_W;
    int x1 = (mouse_x + TTY_CURSOR_W - 1) / GFX_FONT_W;
    int y0 = mouse_y / GFX_FONT_H;
    int y1 = (mouse_y + TTY_CURSOR_H - 1) / GFX_FONT_H;
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 >= (int)tty_cols) x1 = (int)tty_cols - 1;
    if (y1 >= (int)tty_rows) y1 = (int)tty_rows - 1;
    for (int y = y0; y <= y1; y++) {
        for (int x = x0; x <= x1; x++) view_draw_cell(x, y);
    }
    mouse_shown = 0;
}

/* 普通移动/关闭：擦除后补画文字光标。滚动路径不能用它，否则
 * 光标会被一起搬走留下残影，那里改用 tty_mouse_erase_cells()。 */
static void tty_mouse_erase(void) {
    tty_mouse_erase_cells();
    if (view_off == 0) gfx_draw_cursor_overlay();
}

/* 有新输出时从历史视图回到实时画面。 */
static void tty_snap_live(void) {
    if (view_off == 0) return;
    view_off = 0;
    tty_view_repaint();
    gfx_present_with_mouse();
}

static void tty_mouse_set_view(int off) {
    if (off < 0) off = 0;
    if (off > hist_count) off = hist_count;
    if (off == view_off) return;
    view_off = off;
    tty_view_repaint();
    gfx_present_with_mouse();
}

static void tty_mouse_poll(void) {
    int8_t dx = 0, dy = 0, wheel = 0;
    uint8_t buttons = 0;

    while (ps2_mouse_poll_ex(&dx, &dy, &buttons, &wheel)) {
        if (dx || dy) {
            int nx = mouse_x + dx;
            int ny = mouse_y + dy;
            int w = (int)vbe_current.width;
            int h = (int)vbe_current.height;
            if (nx < 0) nx = 0;
            if (ny < 0) ny = 0;
            if (nx > w - TTY_CURSOR_W) nx = w - TTY_CURSOR_W;
            if (ny > h - TTY_CURSOR_H) ny = h - TTY_CURSOR_H;
            if (nx != mouse_x || ny != mouse_y) {
                tty_mouse_erase();
                mouse_x = nx;
                mouse_y = ny;
                tty_mouse_paint();
            }
        }
        if (wheel) {
            /* 一格滚轮 3 行。鼠标驱动的 wheel 正方向与用户直觉相反：
             * 向下滚必须回到较新的内容（view_off 减小）。 */
            tty_mouse_set_view(view_off - (int)wheel * 3);
        }
    }
}

int tty_mouse_supported(void) {
    return tty_gfx ? 1 : 0;
}

int tty_mouse_enabled(void) {
    return mouse_on;
}

int tty_mouse_set_enabled(int on) {
    if (!on) {
        if (mouse_on) {
            tty_mouse_erase();
            mouse_on = 0;
        }
        return 1;
    }
    if (!tty_gfx) return 0;
    if (!ps2_mouse_init()) return 0;

    if (!mouse_on) {
        mouse_on = 1;
        mouse_x = (int)vbe_current.width / 2;
        mouse_y = (int)vbe_current.height / 2;
        mouse_shown = 0;
        /* 命令是独立入口，不像 tty_tick 有统一刷新收口，
         * 这里必须自己画指针并上屏，否则 VirtGpu 下看不到。 */
        gfx_present_with_mouse();
    }
    return 1;
}

/* ============================================================
 * 光标闪烁驱动（PIT 计数，软件实现）
 * ============================================================ */

void tty_tick(void) {
    debug_cpu_idle_mark();
    debug_tick();

    if (!tty_gfx) return;

    uint32_t now = clock_ms();
    uint32_t delta = now - cursor_last_ms;
    cursor_last_ms = now;
    if (delta) cursor_accum_ms += delta;

    if (cursor_accum_ms >= CURSOR_BLINK_HALF_MS) {
        cursor_accum_ms -= CURSOR_BLINK_HALF_MS;
        /* 擦除 → 等待 → 重绘，形成闪烁 */
        gfx_draw_glyph(cursor_x, cursor_y);
        cursor_on = !cursor_on;
        if (cursor_on) gfx_draw_cursor_overlay();
    }

    /* 鼠标轮询、指针补画与上屏都收敛在统一出口里：
     * 本函数每轮都要走到这里，否则光标闪烁和指针移动都上不了屏。 */
    gfx_present_with_mouse();
}

static void gfx_paint_row(int y) {
    for (int x = 0; x < (int)tty_cols; x++) {
        gfx_draw_glyph(x, y);
    }
}

/* 整行重绘（含光标叠加），用于清行/行编辑 */
static void gfx_paint_row_with_cursor(int y) {
    gfx_paint_row(y);
    if ((int)cursor_y == y) gfx_draw_cursor_overlay();
    gfx_present_with_mouse();
}

/* 整屏重绘：先整屏填背景，再只画非空字符。
 * 终端绝大多数格子是空格，跳过它们能省掉大量字模展开与显存写。 */
static void gfx_paint_all(void) {
    uint8_t clear_attr = tty_color;
    uint8_t clear_bg = (uint8_t)((clear_attr >> 4) & 0x0F);

    vbe_fb_clear(attr_bg(clear_attr));

    for (int y = 0; y < (int)tty_rows; y++) {
        for (int x = 0; x < (int)tty_cols; x++) {
            uint32_t cell = cells[y][x];
            uint32_t cp = cell_cp(cell);
            uint8_t attr = cell_attr(cell);
            if (cp == CELL_CONT) continue;
            if (cp == ' ' && (uint8_t)((attr >> 4) & 0x0F) == clear_bg) continue;
            if (utf32_width(cp) == 2) {
                vbe_fb_draw_cjk((uint16_t)x, (uint16_t)y, cp,
                                attr_fg(attr), attr_bg(attr));
            } else {
                vbe_fb_draw_char((uint16_t)x, (uint16_t)y, (char)cp,
                                 attr_fg(attr), attr_bg(attr));
            }
        }
    }
    gfx_draw_cursor_overlay();
    /* 整屏重绘是一个完整刷新批次，脏区在这里一次性上屏。
     * GPU 后端下缺少这一步会导致清屏/重绘只改了 backbuffer。 */
    gfx_present_with_mouse();
}

/* 从影子字符矩阵强制重绘整个屏幕。
 * 调试 HUD 关闭时需要它：HUD 直接覆盖在 LFB 上，不清掉会残留。 */
void tty_repaint(void) {
    if (!tty_gfx) return;
    tty_view_repaint();
    gfx_present_with_mouse();
}

/* ============================================================
 * 文本后端（无 VBE 回退）
 * ============================================================ */

static void tty_update_hw_cursor(void) {
    if (tty_gfx) return;
    uint16_t pos = (uint16_t)(cursor_y * tty_cols + cursor_x);
    outb(VGA_PORT, CRT_CURSOR_HIGH);
    outb(VGA_DATA, (pos >> 8) & 0xFF);
    outb(VGA_PORT, CRT_CURSOR_LOW);
    outb(VGA_DATA, pos & 0xFF);
}

static void tty_text_scroll(void) {
    uint16_t *video = text_mem();
    for (int row = 1; row <= (int)scroll_limit; row++) {
        for (int col = 0; col < (int)tty_cols; col++) {
            video[(row - 1) * tty_cols + col] = video[row * tty_cols + col];
        }
    }
    for (int col = 0; col < (int)tty_cols; col++) {
        video[scroll_limit * tty_cols + col] = vga_blank(tty_color);
    }
    cursor_y = scroll_limit;
}

/* ============================================================
 * 图形后端滚动 / 提交保留区
 * ============================================================ */

static void gfx_scroll_up(void) {
    int oy = cursor_y;

    /* 滚动会搬移整屏像素：如果不先擦掉鼠标，箭头会被一起搬到上一行
     * 变成"鼠标副本"。先按字符矩阵擦除，滚完再重画。 */
    int mouse_was = (mouse_on && mouse_shown);
    if (mouse_was) tty_mouse_erase_cells();

    /* 1. 把即将离开屏幕的最上面一行推进回滚历史 */
    hist_push_row(cells[0]);

    /* 2. 字符矩阵上移一行 */
    for (int y = 0; y < (int)scroll_limit; y++) {
        for (int x = 0; x < (int)tty_cols; x++) {
            cells[y][x] = cells[y + 1][x];
        }
    }
    for (int x = 0; x < (int)tty_cols; x++) {
        cells[scroll_limit][x] = blank_cell(tty_color);
    }

    /* 3. 像素直接在 LFB 内按行上移 32 像素，底部填当前背景色。
     * 单缓冲下无需再回写整屏，滚动只产生一次显存内搬运。 */
    vbe_fb_scroll_up(GFX_FONT_H, attr_bg(tty_color));

    cursor_y = scroll_limit;

    /* 4. 旧光标若落在保留区，那一行像素没有被搬移，需要按字符矩阵重绘 */
    if (oy > (int)scroll_limit) {
        gfx_paint_row(oy);
    }
    gfx_draw_cursor_overlay();
    /* 滚动同样是一个完整刷新批次：搬移结果与鼠标层要一起上屏。
     * VirtGpu 下缺少这一步，滚动只改 backbuffer，屏幕看起来"卡住"。 */
    gfx_present_with_mouse();
}

/* ============================================================
 * 初始化
 * ============================================================ */

void tty_init(void) {
    /* 先关闭 VGA 文本硬件光标：图形模式下它没有意义 */
    outb(VGA_PORT, CRT_CURSOR_START);
    outb(VGA_DATA, 0x20);

    if (vbe_is_enabled()) {
        uint16_t c = (uint16_t)(vbe_current.width / GFX_FONT_W);
        uint16_t r = (uint16_t)(vbe_current.height / GFX_FONT_H);
        if (c < 1) c = 1;
        if (r < 1) r = 1;
        if (c > TTY_MAX_COLS) c = TTY_MAX_COLS;
        if (r > TTY_MAX_ROWS) r = TTY_MAX_ROWS;
        tty_cols = c;
        tty_rows = r;
        tty_gfx = 1;
        /* 默认覆盖模式：底部粗线光标 */
        gfx_cursor_block = 0;
    } else {
        tty_cols = 80;
        tty_rows = 25;
        tty_gfx = 0;
        tty_set_cursor_shape(0x0E, 0x0F);
    }

    tty_color = COLOR_DEFAULT;
    cursor_x = 0;
    cursor_y = 0;
    scroll_limit = (uint16_t)(tty_rows - 1);
    cursor_last_ms = clock_ms();
    cursor_accum_ms = 0;
    cursor_on = 1;
    tty_clear();
}

/* ============================================================
 * 清屏 / 光标 / 滚动区
 * ============================================================ */

void tty_clear(void) {
    /* GUI 独占期间禁止清屏：tty_clear 会整屏重绘并直接上屏，等于把
     * 图形会话的帧擦掉。退出 GUI 时调用方会先解除独占。 */
    if (g_gui_exclusive) return;
    if (tty_gfx) {
        for (int y = 0; y < (int)tty_rows; y++) {
            for (int x = 0; x < (int)tty_cols; x++) {
                cells[y][x] = blank_cell(tty_color);
            }
        }
        cursor_x = 0;
        cursor_y = 0;
        scroll_limit = (uint16_t)(tty_rows - 1);
        /* 清屏同时清空回滚历史，回到实时画面。 */
        hist_head = 0;
        hist_count = 0;
        view_off = 0;
        mouse_shown = 0;
        gfx_paint_all();
        gfx_present_with_mouse();
        return;
    }

    uint16_t *video = text_mem();
    for (int i = 0; i < (int)tty_cols * (int)tty_rows; i++) {
        video[i] = vga_blank(tty_color);
    }
    cursor_x = 0;
    cursor_y = 0;
    scroll_limit = (uint16_t)(tty_rows - 1);
    tty_update_hw_cursor();
}

void tty_set_cursor(uint16_t x, uint16_t y) {
    if (x >= tty_cols) x = (uint16_t)(tty_cols - 1);
    if (y >= tty_rows) y = (uint16_t)(tty_rows - 1);

    if (!tty_gfx) {
        cursor_x = x;
        cursor_y = y;
        tty_update_hw_cursor();
        return;
    }

    tty_snap_live();
    if (x == cursor_x && y == cursor_y) return;

    int ox = cursor_x;
    int oy = cursor_y;
    cursor_x = x;
    cursor_y = y;
    /* 擦掉旧光标：重画旧格字符，再叠加新光标 */
    gfx_draw_glyph(ox, oy);
    gfx_draw_cursor_overlay();
    gfx_present_with_mouse();
}

void tty_set_cursor_shape(uint8_t start_scanline, uint8_t end_scanline) {
    if (!tty_gfx) {
        outb(VGA_PORT, CRT_CURSOR_START);
        outb(VGA_DATA, start_scanline);
        outb(VGA_PORT, CRT_CURSOR_END);
        outb(VGA_DATA, end_scanline);
        return;
    }

    /* 图形模式：扫描线起点在 0x08 及以上视为粗光标（方块），否则下划线 */
    tty_snap_live();
    uint8_t block = (start_scanline >= 0x08) ? 1 : 0;
    if (block == gfx_cursor_block) return;
    gfx_cursor_block = block;
    gfx_draw_glyph(cursor_x, cursor_y);
    gfx_draw_cursor_overlay();
    gfx_present_with_mouse();
}

void tty_set_scroll_limit(uint16_t row) {
    if (row >= tty_rows) row = (uint16_t)(tty_rows - 1);
    if (row == scroll_limit) return;

    int ox = cursor_x;
    int oy = cursor_y;
    scroll_limit = row;
    if (cursor_y > scroll_limit) cursor_y = scroll_limit;

    if (!tty_gfx) {
        tty_update_hw_cursor();
        return;
    }

    tty_snap_live();
    if (oy != (int)cursor_y) {
        gfx_draw_glyph(ox, oy);
        gfx_draw_cursor_overlay();
        gfx_present_with_mouse();
    }
}

uint16_t tty_get_scroll_limit(void) {
    return scroll_limit;
}

void tty_commit_reserved(void) {
    uint16_t reserved = (uint16_t)(tty_rows - 1 - scroll_limit);

    if (tty_gfx) {
        tty_snap_live();
        for (uint16_t r = 0; r < reserved; r++) {
            /* 把保留区第 r 行搬到滚动区末行，再整体上滚一行 */
            for (int x = 0; x < (int)tty_cols; x++) {
                cells[scroll_limit][x] = cells[scroll_limit + 1 + r][x];
            }
            for (int y = 0; y < (int)scroll_limit; y++) {
                for (int x = 0; x < (int)tty_cols; x++) {
                    cells[y][x] = cells[y + 1][x];
                }
            }
            for (int x = 0; x < (int)tty_cols; x++) {
                cells[scroll_limit][x] = blank_cell(tty_color);
            }
        }
        for (int row = (int)scroll_limit + 1; row < (int)tty_rows; row++) {
            for (int x = 0; x < (int)tty_cols; x++) {
                cells[row][x] = blank_cell(tty_color);
            }
        }
        cursor_x = 0;
        cursor_y = scroll_limit;
        gfx_paint_all();
        gfx_present_with_mouse();
        return;
    }

    uint16_t *video = text_mem();
    for (uint16_t r = 0; r < reserved; r++) {
        for (int col = 0; col < (int)tty_cols; col++) {
            video[scroll_limit * tty_cols + col] =
                video[(scroll_limit + 1 + r) * tty_cols + col];
        }
        tty_text_scroll();
    }
    for (int row = (int)scroll_limit + 1; row < (int)tty_rows; row++) {
        for (int col = 0; col < (int)tty_cols; col++) {
            video[row * tty_cols + col] = vga_blank(tty_color);
        }
    }
    cursor_x = 0;
    cursor_y = scroll_limit;
    tty_update_hw_cursor();
}

/* ============================================================
 * 单元格直接绘制
 * ============================================================ */

void tty_clear_row(uint16_t row, uint8_t attr) {
    if (row >= tty_rows) return;
    if (!tty_gfx) {
        uint16_t *video = text_mem();
        for (int col = 0; col < (int)tty_cols; col++) {
            video[row * tty_cols + col] = vga_blank(attr);
        }
        tty_update_hw_cursor();
        return;
    }
    tty_snap_live();
    for (int col = 0; col < (int)tty_cols; col++) {
        cells[row][col] = blank_cell(attr);
    }
    gfx_paint_row_with_cursor(row);
    gfx_present_with_mouse();
}

void tty_clear_from(uint16_t x, uint16_t y) {
    if (y >= tty_rows) return;
    if (x >= tty_cols) return;

    if (!tty_gfx) {
        uint16_t *video = text_mem();
        for (int col = x; col < (int)tty_cols; col++) {
            video[y * tty_cols + col] = vga_blank(tty_color);
        }
        tty_update_hw_cursor();
        return;
    }

    tty_snap_live();
    for (int col = x; col < (int)tty_cols; col++) {
        cells[y][col] = blank_cell(tty_color);
        gfx_draw_glyph(col, y);
    }
    if ((int)cursor_y == y && cursor_x >= x) gfx_draw_cursor_overlay();
    gfx_present_with_mouse();
}

void tty_put_at(uint16_t x, uint16_t y, char c, uint8_t attr) {
    if (x >= tty_cols || y >= tty_rows) return;
    if (!tty_gfx) {
        text_mem()[y * tty_cols + x] = vga_cell((uint8_t)c, attr);
        tty_update_hw_cursor();
        return;
    }
    tty_snap_live();
    cells[y][x] = cell_value(c, attr);
    gfx_draw_glyph(x, y);
    if (cursor_x == x && cursor_y == y) gfx_draw_cursor_overlay();
    gfx_present_with_mouse();
}

int tty_put_at_cp(uint16_t x, uint16_t y, uint16_t cp, uint8_t attr) {
    if (x >= tty_cols || y >= tty_rows) return 0;

    int w = utf32_width(cp);
    if (w == 0) return 0;

    if (w == 1) {
        tty_put_at(x, y, (char)cp, attr);
        return 1;
    }

    if (x + 1 >= tty_cols) return 0;

    if (!tty_gfx) {
        text_mem()[y * tty_cols + x] = vga_cell('?', attr);
        text_mem()[y * tty_cols + x + 1] = vga_cell('?', attr);
        tty_update_hw_cursor();
        return 2;
    }

    tty_snap_live();
    cells[y][x] = cell_make(cp, attr);
    cells[y][x + 1] = cell_make(CELL_CONT, attr);
    gfx_draw_glyph(x, y);
    if (cursor_x == x && cursor_y == y) gfx_draw_cursor_overlay();
    gfx_present_with_mouse();
    return 2;
}

int tty_put_text_at(uint16_t x, uint16_t y, const char *utf8, uint8_t attr) {
    if (!utf8 || y >= tty_rows) return 0;

    uint16_t cx = x;
    int i = 0;
    while (utf8[i]) {
        uint32_t cp = 0;
        int used = utf8_decode((const uint8_t *)utf8 + i, 4, &cp);
        if (used <= 0) { i++; continue; }
        int w = utf32_width(cp);
        if (w == 0) { i += used; continue; }
        if (cx + (uint16_t)w > tty_cols) break;
        if (!tty_put_at_cp(cx, y, (uint16_t)cp, attr)) break;
        cx = (uint16_t)(cx + w);
        i += used;
    }
    return (int)(cx - x);
}

void tty_begin_batch(void) {
    batch_depth++;
}

void tty_end_batch(void) {
    if (batch_depth <= 0) return;
    batch_depth--;
    if (batch_depth == 0 && g_present_pending) {
        /* 批次结束：把攒下的脏区一次性推上屏（此时 depth 已归零，
         * gfx_present 会真正执行，而不是继续转成 pending）。 */
        gfx_present_with_mouse();
    }
}

/* ============================================================
 * 字符输出
 * ============================================================ */

static void tty_newline(void) {
    if (tty_gfx) {
        int ox = cursor_x;
        int oy = cursor_y;
        /* 先擦掉旧光标：否则滚动时反色方块会被一起搬到上一行留下残影 */
        gfx_draw_glyph(ox, oy);
        cursor_x = 0;
        cursor_y++;
        if (cursor_y > scroll_limit) {
            gfx_scroll_up();
        } else {
            gfx_draw_cursor_overlay();
            gfx_present_with_mouse();
        }
        return;
    }

    cursor_x = 0;
    cursor_y++;
    if (cursor_y > scroll_limit) {
        tty_text_scroll();
    }
    tty_update_hw_cursor();
}

/* ---- UTF-8 解码状态 ----
 * 输入以字节流到达（printk 字符串、串口回显、shell 逐字节重绘），
 * 解码状态必须跨调用保持，否则一个汉字被拆成两次输出就永远拼不回来。 */
static uint32_t u8_acc = 0;
static uint32_t u8_min = 0;
static int      u8_need = 0;

/* 退格：宽度感知。中文占两格，退格必须一次退掉整个字符。 */
static void tty_backspace(void) {
    if (cursor_x == 0) return;

    int nx = (int)cursor_x - 1;
    if (tty_gfx && cell_cp(cells[cursor_y][nx]) == CELL_CONT && nx > 0) {
        nx--;
    }
    cursor_x = (uint16_t)nx;

    if (!tty_gfx) {
        text_mem()[cursor_y * tty_cols + nx] = vga_blank(tty_color);
        tty_update_hw_cursor();
        return;
    }

    cells[cursor_y][nx] = blank_cell(tty_color);
    /* 双宽字符的续格一并清掉，否则左半被清空、右半还留着笔画 */
    if (nx + 1 < (int)tty_cols && cell_cp(cells[cursor_y][nx + 1]) == CELL_CONT) {
        cells[cursor_y][nx + 1] = blank_cell(tty_color);
    }
    gfx_draw_glyph(nx, cursor_y);
    gfx_draw_glyph(nx + 1, cursor_y);
    gfx_draw_glyph(nx + 2, cursor_y);
    gfx_draw_cursor_overlay();
    gfx_present_with_mouse();
}

/* 输出一个已解码的码位：负责换行、双格占用与光标推进 */
static void tty_put_cp(uint32_t cp) {
    int w = utf32_width(cp);
    if (w == 0) return;                 /* 组合附加符不单独占格 */

    /* 行尾放不下（含双宽需要 2 列的情况）先换行 */
    if ((int)cursor_x + w > (int)tty_cols) {
        tty_newline();
    }
    if (cursor_y >= tty_rows) cursor_y = (uint16_t)(tty_rows - 1);

    if (!tty_gfx) {
        uint16_t shown = (w == 2) ? (uint16_t)'?' : (uint16_t)(uint8_t)cp;
        text_mem()[cursor_y * tty_cols + cursor_x] = vga_cell(shown, tty_color);
        if (w == 2 && cursor_x + 1 < tty_cols) {
            text_mem()[cursor_y * tty_cols + cursor_x + 1] =
                vga_cell(shown, tty_color);
        }
        cursor_x = (uint16_t)(cursor_x + w);
        tty_update_hw_cursor();
        return;
    }

    int px = cursor_x;
    int py = cursor_y;
    cells[py][px] = cell_make(cp, tty_color);
    if (w == 2 && px + 1 < (int)tty_cols) {
        cells[py][px + 1] = cell_make(CELL_CONT, tty_color);
    }
    gfx_draw_glyph(px, py);
    cursor_x = (uint16_t)(cursor_x + w);
    /* 旧格去掉光标，新格补上光标 */
    gfx_draw_cursor_overlay();
    gfx_present_with_mouse();
}

/* 只写屏幕（图形或文本），不回显串口 */
static void tty_screen_putc(char c) {
    uint8_t b = (uint8_t)c;

    tty_snap_live();

    if (b == '\n' || b == '\r') {
        u8_need = 0;
        tty_newline();
        return;
    }

    if (b == '\b') {
        u8_need = 0;
        tty_backspace();
        return;
    }

    /* 续字节：继续拼当前码位 */
    if (u8_need > 0) {
        if ((b & 0xC0u) != 0x80u) {
            /* 序列被打断：残码位丢弃，当前字节按新首字节重新解析 */
            u8_need = 0;
            u8_acc = 0;
            tty_put_cp(UTF8_REPLACEMENT);
        } else {
            u8_acc = (u8_acc << 6) | (uint32_t)(b & 0x3Fu);
            u8_need--;
            if (u8_need == 0) {
                uint32_t cp = u8_acc;
                u8_acc = 0;
                if (cp < u8_min || cp > 0x10FFFFu ||
                    (cp >= 0xD800u && cp <= 0xDFFFu)) {
                    cp = UTF8_REPLACEMENT;
                }
                tty_put_cp(cp);
                return;
            }
            return;
        }
    }

    if (b < 0x80u) {
        tty_put_cp((uint32_t)b);
        return;
    }

    if ((b & 0xE0u) == 0xC0u) {
        u8_acc = (uint32_t)(b & 0x1Fu);
        u8_min = 0x80u;
        u8_need = 1;
        return;
    }
    if ((b & 0xF0u) == 0xE0u) {
        u8_acc = (uint32_t)(b & 0x0Fu);
        u8_min = 0x800u;
        u8_need = 2;
        return;
    }
    if ((b & 0xF8u) == 0xF0u) {
        u8_acc = (uint32_t)(b & 0x07u);
        u8_min = 0x10000u;
        u8_need = 3;
        return;
    }

    tty_put_cp(UTF8_REPLACEMENT);
}

void tty_putchar_vga(char c) {
    tty_screen_putc(c);
}

/* 串口镜像开关。每个字符都要在 0x3FD 上自旋等待再写 0x3F8，在 QEMU
 * 里是一次完整陷入；交互使用时（尤其是整屏刷新与打字回显）这部分
 * 比屏幕绘制还贵。默认开启以保留启动日志，shell 可以用 `serial off`
 * 关掉，换成纯屏幕输出。 */
static int g_serial_mirror = 1;

void tty_set_serial_mirror(int on) {
    g_serial_mirror = on ? 1 : 0;
}

int tty_serial_mirror(void) {
    return g_serial_mirror;
}

void tty_putchar(char c) {
    if (g_serial_mirror) {
        /* COM1 echo: 等 TX buffer 空再写, 否则 printk 快速输出时丢字节 */
        while ((inb(0x3FD) & 0x20) == 0) {}
        outb(0x3F8, (uint8_t)c);

        /* 调试模式：把实际送出的串口字节镜像到落盘缓冲。 */
        debug_serial_byte(c);
    }

    /* 启动阶段可以静音屏幕输出：串口日志照常，屏幕上只保留
     * 图形启动画面/登录界面，不再被内核日志打花。 */
    if (g_screen_output) tty_screen_putc(c);
}

void tty_set_gui_exclusive(int on) {
    g_gui_exclusive = on ? 1 : 0;
    if (g_gui_exclusive) {
        /* 进入独占立刻静音，不让最后一个字节漏到画面上 */
        g_screen_output = 0;
    }
}

int tty_gui_exclusive(void) {
    return g_gui_exclusive;
}

void tty_set_screen_output(int on) {
    /* GUI 独占期间"打开屏幕输出"一律无效：调用方可能是几分钟后的某个
     * 后台任务，它没有能力判断自己正在污染图形会话。 */
    if (on && g_gui_exclusive) return;
    g_screen_output = on ? 1 : 0;
}

int tty_screen_output(void) {
    return g_screen_output;
}

void tty_write(const char *s, int len) {
    for (int i = 0; i < len; i++) tty_putchar(s[i]);
}

void tty_set_color(uint8_t color) {
    tty_color = color;
}

/* 当前文本属性（低 4 位前景 / 高 4 位背景）。
 * TTY 版 Slyz3 应用的 tty.color(fg, bg) 支持只改一维：
 * 另一维保持原值，就必须能读回当前属性，而不是写死默认色。 */
uint8_t tty_get_color(void) {
    return tty_color;
}

/* ============================================================
 * 生产级 vsprintf
 * ------------------------------------------------------------
 * 标志   - + 空格 # 0
 * 宽度   十进制数字 / *（负数等价于 '-' 加绝对值）
 * 精度   .数字 / .*
 * 长度   hh h l ll z t j L
 * 转换   d i u o x X b c s p %
 * 未知转换原样输出且不消费参数，避免把后续参数整体带偏——之前
 * systeminfo 里 xHCI 端口字段全部错位一格就是 `%-2u` 落到 default
 * 却不消费参数导致的。
 * 浮点不在支持范围内：内核以 -mno-sse 编译，printk 不经过 FPU，
 * 与 Linux printk 的边界一致。
 * 输出上限 510 字节，保证 printk 的 512 字节栈缓冲不溢出。
 * ============================================================ */
static int tty_fmt_num(char *buf, int len, uint64_t uv, int neg, int base,
                       int upper, int width, int prec, int f_minus,
                       int f_zero, int f_plus, int f_space, int f_hash) {
    char tmp[72];
    int digits = 0;

    if (prec == 0 && uv == 0) {
        digits = 0;
    } else if (uv == 0) {
        tmp[digits++] = '0';
    } else {
        while (uv) {
            unsigned d = (unsigned)(uv % (uint64_t)base);
            tmp[digits++] = (char)(d < 10u ? ('0' + d)
                                           : ((upper ? 'A' : 'a') + (d - 10u)));
            uv /= (uint64_t)base;
        }
    }

    int zeros = 0;
    if (prec > digits) {
        zeros = prec - digits;
    }

    char sign = 0;
    if (neg) {
        sign = '-';
    } else if (f_plus) {
        sign = '+';
    } else if (f_space) {
        sign = ' ';
    }

    const char *pfx = "";
    int pfxn = 0;
    if (f_hash && base == 16 && zeros == 0 && digits > 0 &&
        !(digits == 1 && tmp[0] == '0')) {
        pfx = upper ? "0X" : "0x";
        pfxn = 2;
    } else if (f_hash && base == 8 && zeros == 0 &&
               (digits == 0 || tmp[digits - 1] != '0')) {
        pfx = "0";
        pfxn = 1;
    }

    int body = (sign ? 1 : 0) + pfxn + zeros + digits;
    int pad = 0;
    if (width > body) {
        pad = width - body;
    }
    if (f_zero && !f_minus && prec < 0) {
        zeros += pad;
        pad = 0;
    }

#define TTY_NPUT(ch) do { if (len < 510) buf[len++] = (char)(ch); } while (0)

    if (!f_minus) {
        for (int i = 0; i < pad; i++) TTY_NPUT(' ');
    }
    if (sign) TTY_NPUT(sign);
    for (int i = 0; i < pfxn; i++) TTY_NPUT(pfx[i]);
    for (int i = 0; i < zeros; i++) TTY_NPUT('0');
    while (digits > 0) TTY_NPUT(tmp[--digits]);
    if (f_minus) {
        for (int i = 0; i < pad; i++) TTY_NPUT(' ');
    }

#undef TTY_NPUT

    return len;
}

static int tty_fmt_str(char *buf, int len, const char *s, int width,
                       int prec, int f_minus) {
    if (!s) {
        s = "(null)";
    }

    int n = 0;
    while (s[n] && (prec < 0 || n < prec) && n < 510) {
        n++;
    }

    int pad = 0;
    if (width > n) {
        pad = width - n;
    }

#define TTY_SPUT(ch) do { if (len < 510) buf[len++] = (char)(ch); } while (0)

    if (!f_minus) {
        for (int i = 0; i < pad; i++) TTY_SPUT(' ');
    }
    for (int i = 0; i < n; i++) TTY_SPUT(s[i]);
    if (f_minus) {
        for (int i = 0; i < pad; i++) TTY_SPUT(' ');
    }

#undef TTY_SPUT

    return len;
}

static int tty_vsprintf(char *buf, const char *fmt, va_list args) {
    int len = 0;

#define TTY_PUT(ch) do { if (len < 510) buf[len++] = (char)(ch); } while (0)

    while (*fmt) {
        if (*fmt != '%') {
            TTY_PUT(*fmt);
            fmt++;
            continue;
        }

        fmt++;
        if (*fmt == '%') {
            TTY_PUT('%');
            fmt++;
            continue;
        }

        int f_minus = 0;
        int f_plus = 0;
        int f_space = 0;
        int f_hash = 0;
        int f_zero = 0;

        for (;; fmt++) {
            if (*fmt == '-') f_minus = 1;
            else if (*fmt == '+') f_plus = 1;
            else if (*fmt == ' ') f_space = 1;
            else if (*fmt == '#') f_hash = 1;
            else if (*fmt == '0') f_zero = 1;
            else break;
        }

        int width = 0;
        if (*fmt == '*') {
            width = va_arg(args, int);
            if (width < 0) {
                f_minus = 1;
                width = -width;
            }
            fmt++;
        } else {
            while (*fmt >= '0' && *fmt <= '9') {
                width = width * 10 + (*fmt - '0');
                if (width > 510) width = 510;
                fmt++;
            }
        }

        int prec = -1;
        if (*fmt == '.') {
            fmt++;
            prec = 0;
            if (*fmt == '*') {
                prec = va_arg(args, int);
                if (prec < 0) prec = -1;
                fmt++;
            } else {
                while (*fmt >= '0' && *fmt <= '9') {
                    prec = prec * 10 + (*fmt - '0');
                    if (prec > 510) prec = 510;
                    fmt++;
                }
            }
        }

        int lmod = 0;
        if (*fmt == 'h') {
            fmt++;
            if (*fmt == 'h') {
                fmt++;
                lmod = 4;
            } else {
                lmod = 3;
            }
        } else if (*fmt == 'l') {
            fmt++;
            if (*fmt == 'l') {
                fmt++;
                lmod = 2;
            } else {
                lmod = 1;
            }
        } else if (*fmt == 'z' || *fmt == 't' || *fmt == 'j') {
            lmod = 5;
            fmt++;
        } else if (*fmt == 'L') {
            lmod = 6;
            fmt++;
        }

        char conv = *fmt;
        if (conv) {
            fmt++;
        }

        switch (conv) {
            case 'd':
            case 'i': {
                uint64_t uv = 0;
                int neg = 0;

                if (lmod == 1 || lmod == 5) {
                    long v = va_arg(args, long);
                    if (v < 0) {
                        neg = 1;
                        uv = (uint64_t)(-(v + 1)) + 1u;
                    } else {
                        uv = (uint64_t)v;
                    }
                } else if (lmod == 2 || lmod == 6) {
                    long long v = va_arg(args, long long);
                    if (v < 0) {
                        neg = 1;
                        uv = (uint64_t)(-(v + 1)) + 1u;
                    } else {
                        uv = (uint64_t)v;
                    }
                } else {
                    int v = va_arg(args, int);
                    if (lmod == 3) {
                        v = (short)v;
                    } else if (lmod == 4) {
                        v = (signed char)v;
                    }
                    if (v < 0) {
                        neg = 1;
                        uv = (uint64_t)(-(int64_t)(v + 1)) + 1u;
                    } else {
                        uv = (uint64_t)(uint32_t)v;
                    }
                }

                len = tty_fmt_num(buf, len, uv, neg, 10, 0, width, prec,
                                  f_minus, f_zero, f_plus, f_space, 0);
                break;
            }
            case 'u':
            case 'o':
            case 'x':
            case 'X':
            case 'b': {
                uint64_t uv;

                if (lmod == 1 || lmod == 5) {
                    uv = va_arg(args, unsigned long);
                } else if (lmod == 2 || lmod == 6) {
                    uv = va_arg(args, unsigned long long);
                } else {
                    uv = (uint32_t)va_arg(args, unsigned int);
                    if (lmod == 3) {
                        uv &= 0xFFFFu;
                    } else if (lmod == 4) {
                        uv &= 0xFFu;
                    }
                }

                int base = 10;
                int upper = 0;
                if (conv == 'o') {
                    base = 8;
                } else if (conv == 'x') {
                    base = 16;
                } else if (conv == 'X') {
                    base = 16;
                    upper = 1;
                } else if (conv == 'b') {
                    base = 2;
                }

                len = tty_fmt_num(buf, len, uv, 0, base, upper, width, prec,
                                  f_minus, f_zero, 0, 0, f_hash);
                break;
            }
            case 'p': {
                uintptr_t pv = (uintptr_t)va_arg(args, void *);
                char tmp[24];
                int n = 0;

                if (pv == 0) {
                    tmp[n++] = '0';
                } else {
                    while (pv) {
                        tmp[n++] = "0123456789abcdef"[pv & 0xFu];
                        pv >>= 4;
                    }
                }

                int total = 2 + n;
                int pad = (width > total) ? (width - total) : 0;

                if (!f_minus) {
                    for (int i = 0; i < pad; i++) TTY_PUT(' ');
                }
                TTY_PUT('0');
                TTY_PUT('x');
                while (n > 0) TTY_PUT(tmp[--n]);
                if (f_minus) {
                    for (int i = 0; i < pad; i++) TTY_PUT(' ');
                }
                break;
            }
            case 'c': {
                int c = va_arg(args, int);
                int pad = (width > 1) ? (width - 1) : 0;

                if (!f_minus) {
                    for (int i = 0; i < pad; i++) TTY_PUT(' ');
                }
                TTY_PUT(c);
                if (f_minus) {
                    for (int i = 0; i < pad; i++) TTY_PUT(' ');
                }
                break;
            }
            case 's': {
                const char *s = va_arg(args, const char *);
                len = tty_fmt_str(buf, len, s, width, prec, f_minus);
                break;
            }
            case 0: {
                TTY_PUT('%');
                break;
            }
            default: {
                TTY_PUT('%');
                TTY_PUT(conv);
                break;
            }
        }
    }

#undef TTY_PUT

    buf[len] = '\0';
    return len;
}

/* ------------------------------------------------------------
 * 输出重定向
 * ------------------------------------------------------------
 * GUI 内嵌终端需要一个"和 TTY 同源"的命令输出通道：命令本身仍然
 * 调用 printk，只是字符流向从 LFB/串口改成终端的字符网格。
 * hook 非 NULL 时 printk 不写屏幕也不写串口，避免把 GUI 画面打花。 */
static void (*g_out_hook)(const char *s, int len) = 0;

void tty_set_output_hook(void (*fn)(const char *s, int len)) {
    g_out_hook = fn;
}

/* ------------------------------------------------------------
 * printk —— 格式化输出到屏幕（并回显串口）
 * ------------------------------------------------------------ */
void printk(const char *fmt, ...) {
    char buf[512];
    va_list args;
    va_start(args, fmt);
    int len = tty_vsprintf(buf, fmt, args);
    va_end(args);

    if (g_out_hook) {
        g_out_hook(buf, len);
        return;
    }

    /* 一次 printk 的所有字符只做一次帧缓冲回写：
     * 逐字符 swap 在 1600x1200 下会产生大量 MMIO 写，是卡顿的主要来源。 */
    tty_begin_batch();
    tty_write(buf, len);
    tty_end_batch();
}
