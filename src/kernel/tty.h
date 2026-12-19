#ifndef TTY_H
#define TTY_H

#include <stdint.h>

/* 终端初始化：检测 VBE 是否可用。
 *   - 可用：进入图形终端，字符单元 16x32（内置 VGA ROM 字体），
 *           行列为 framebuffer 尺寸 / 字形尺寸（如 1600x1200 → 100x37）。
 *   - 不可用：回退到 80x25 VGA 文本模式，行为与旧版一致。
 * 必须在 vbe_init() 之后调用。 */
void tty_init(void);

/* 当前字符终端尺寸（图形/文本模式都有效） */
uint16_t tty_get_cols(void);
uint16_t tty_get_rows(void);

void tty_clear(void);
/* 按影子字符矩阵整屏重绘（清除 HUD 等外部覆盖内容）。 */
void tty_repaint(void);
void tty_putchar(char c);
void tty_write(const char *s, int len);
void tty_set_color(uint8_t color);
uint8_t tty_get_color(void);
/* 启动阶段静音屏幕输出：串口日志照常，屏幕不被文字覆盖。 */
void tty_set_screen_output(int on);
int  tty_screen_output(void);
/* GUI 独占：进入图形会话时置 1。此后 tty_set_screen_output(1) 与
 * tty_clear() 全部失效，所有 TTY 输出只走串口，图形画面不受打扰。
 * 必须在 gui_main() 返回后解除，否则切回 TTY 会一片空白。 */
void tty_set_gui_exclusive(int on);
int  tty_gui_exclusive(void);
void tty_set_cursor(uint16_t x, uint16_t y);
void tty_set_cursor_shape(uint8_t start_scanline, uint8_t end_scanline);
uint16_t tty_get_cursor_x(void);
uint16_t tty_get_cursor_y(void);
/* 滚动区底部行（含）。其下方为保留区（安全区），不参与滚动，
 * 用于固定显示 shell 提示符。shell 按 prompt 实际行数动态设置。 */
void tty_set_scroll_limit(uint16_t row);
uint16_t tty_get_scroll_limit(void);
/* 把整个保留区（scroll_limit 下方那些行）逐行上提到滚动区，
 * 相当于"提交"当前输入行：历史 prompt 进入可滚动区域，
 * 保留区被清空，光标落到滚动区最后一行等待命令输出。
 * shell 在用户按下回车后调用一次。 */
void tty_commit_reserved(void);
/* 只写屏幕、不回显串口的字符输出，用于 cat 这类大块文本场景 */
void tty_putchar_vga(char c);
void printk(const char *fmt, ...);

/* 输出重定向：fn 非 NULL 时 printk 的字符全部交给它，不写屏幕/串口。
 * GUI 内嵌终端用它在窗口里显示 shell 命令输出。传 NULL 恢复默认。 */
void tty_set_output_hook(void (*fn)(const char *s, int len));

/* 串口镜像开关：关闭后 printk 只写屏幕，不再逐字符等待 COM1。
 * 交互使用时能显著降低打字/整屏输出的延迟。 */
void tty_set_serial_mirror(int on);
int  tty_serial_mirror(void);

/* ---- 直接单元格绘制（编辑器 / 蓝屏 / shell 行编辑使用） ---- */

/* 整行用指定颜色属性填充为空格 */
void tty_clear_row(uint16_t row, uint8_t attr);
/* 从 (x, y) 清到该行行尾（不影响其它行） */
void tty_clear_from(uint16_t x, uint16_t y);
/* 在指定位置写一个带属性的字符（不移动光标） */
void tty_put_at(uint16_t x, uint16_t y, char c, uint8_t attr);
/* 写一个 Unicode 码位；双宽字符会占用 x 与 x+1 两格。
 * 返回占用的列数（0/1/2），越界返回 0。 */
int  tty_put_at_cp(uint16_t x, uint16_t y, uint16_t cp, uint8_t attr);
/* 写 UTF-8 字符串，返回占用的列数 */
int  tty_put_text_at(uint16_t x, uint16_t y, const char *utf8, uint8_t attr);
/* 批量绘制：成批写单元格时只做一次帧缓冲回写，降低全屏重绘开销 */
void tty_begin_batch(void);
void tty_end_batch(void);

/* 光标闪烁驱动：输入空闲时周期调用。
 * 图形终端用 PIT 通道 0 计数计时，约 0.5 秒切换一次"擦除 / 重绘"；
 * 文本终端由 VGA 硬件光标负责，本函数直接返回。 */
void tty_tick(void);

/* 光标闪烁驱动：空闲等待（无按键）时周期调用。
 * 图形终端用 PIT 计数器计时，约 0.5s 切换一次"擦除/重绘"；
 * 文本终端由 VGA 硬件光标负责，本函数直接返回。 */
void tty_tick(void);

/* ---- TTY 鼠标 ----
 * 图形终端下可选的 PS/2 指针：启用后屏幕上出现箭头光标，滚轮向上
 * 翻阅回滚历史（最多 256 行），向下回到实时画面。文本模式不支持。
 * tty_mouse_set_enabled(1) 返回 0 表示当前后端不支持或没有鼠标。 */
int tty_mouse_supported(void);
int tty_mouse_enabled(void);
int tty_mouse_set_enabled(int on);

#endif
