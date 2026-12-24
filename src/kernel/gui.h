/* ============================================================
 * gui.h - 图形会话入口
 * ============================================================ */

#ifndef GUI_H
#define GUI_H

#include <stdint.h>

/* 进入完整图形会话：启动画面 -> 图形登录 -> 桌面。
 * 返回表示用户从桌面选择了 "Exit to Terminal"；
 * 重启/关机会直接复位或断电，不会返回。 */
void gui_main(void);

/* 启动方式：1 = 由 boot.mode=gui 直接启动（Windows 风格开机画面），
 * 0 = 用户在 TTY 里输入 gui（保留原有进度条启动画面）。 */
void gui_set_boot_start(int from_boot);

/* 请求下一帧整屏重绘。SLYZ 应用修改壁纸/头像后调用，
 * 否则局部脏矩形重绘只会刷新设置窗口，桌面背景保持旧图。 */
void gui_request_redraw_all(void);

/* SLYZ 的 win.open(title, w, h)：按应用请求的内容区尺寸调整窗口，
 * 自动居中并夹在可用桌面内。窗口尚未打开时同时完成打开与聚焦。 */
void gui_slyz_resize_window(int win, int w, int h);

/* 原生应用窗口（WIN_EXTERNAL）内容区的屏幕矩形。
 * 返回 1 = 窗口已打开且矩形有效，0 = 当前没有托管窗口。
 * 供 gui_pe.c 在"指令流模式"下把文字画进正确的内容区。 */
int gui_ext_content_bounds(int *x, int *y, int *w, int *h);

/* 按扩展名打开文件：.mp3 -> 媒体播放器，SLYZ 程序 -> 应用窗口，
 * 其他文本 -> 编辑器。返回占用的窗口 id，失败返回 -1。
 * 供 SLYZ 的 os.open() 与桌面/文件管理器共用。 */
int gui_open_file_path(const char *path);

/* 带启动参数的打开。通知的 launch 档用它把 (通知 id, 按钮索引)
 * 一并交给应用；arg 为 0 时与 gui_open_file_path 完全等价。 */
int gui_open_file_path_arg(const char *path, const char *arg);

/* GUI 独占键盘（IRQ1 屏蔽）期间，预装模块必须用这两个接口读键：
 * owned 返回当前是否由 GUI 独占，poll 直接轮询 8042 取一个字符。 */
int  gui_keyboard_owned(void);
char gui_keyboard_poll(void);

/* ============================================================
 * 外部窗口宿主
 * ------------------------------------------------------------
 * 原生预装模块（.slys）不直接改写全屏，而是注册为一个普通窗口：
 * GUI 负责标题栏、拖动、缩放、层级与脏区，模块只画自己的内容区。
 * 回调由应用提供，GUI 在对应时机调用。
 * ============================================================ */
typedef struct GuiExternalHost {
    /* 内容区坐标已由 GUI 提供；模块用相对坐标绘制。 */
    void (*render)(int x, int y, int w, int h);
    void (*key)(int key);              /* 原始键码（含 0xF1.. 特殊键） */
    void (*mouse)(int x, int y, int button);
    void (*close)(void);
    void (*resize)(int w, int h);
    /* 逐帧鼠标位置（x/y 为内容区局部坐标，in_window=0 表示已移出）。
     * 用于应用自绘 hover 与光标形状；为空表示不需要。 */
    void (*move)(int x, int y, int in_window, int down);
    /* 右键按下（内容区局部坐标）。 */
    void (*rclick)(int x, int y);
} GuiExternalHost;

/* 打开/关闭唯一的原生应用窗口。w/h 是建议的内容区尺寸。 */
int  gui_external_open(const char *title, int w, int h,
                       const GuiExternalHost *host);
void gui_external_close(void);
int  gui_external_is_open(void);

/* 原生应用窗口当前是否拥有焦点（PE 图形应用据此填 Win32 的
 * 前台/后台状态，用于标题栏与光标闪烁这类判断）。 */
int  gui_external_focused(void);

/* 供 SlysKernelApi 转发：坐标相对窗口内容区，自动裁剪。 */
void     gui_ext_fill_rect(int x, int y, int w, int h, uint32_t color);
int      gui_ext_draw_cell(int x, int y, int cw, int ch,
                           uint32_t cp, uint32_t fg);
void     gui_ext_draw_text(int x, int y, const char *s, uint32_t fg);
void     gui_ext_draw_frame(int x, int y, int w, int h, uint32_t color);
void     gui_ext_draw_line(int x0, int y0, int x1, int y1, uint32_t color);
uint32_t gui_ext_width(void);
uint32_t gui_ext_height(void);
void     gui_ext_invalidate(void);
void     gui_ext_request_close(void);

/* 图形会话是否在运行。shell 用它决定 runexe 加载带 user32 导入的
 * 程序时走"窗口托管"，还是直接拒绝（TTY 会话没有窗口系统）。 */
int      gui_session_active(void);

/* ---- 光标形状（SetCursor 的内核后端） ----
 * 应用只能选形状，不能自己画光标：桌面负责像素与热区，
 * 指针移出窗口时由宿主恢复箭头。 */
#define GUI_CURSOR_ARROW 0
#define GUI_CURSOR_IBEAM 1
#define GUI_CURSOR_HAND  2
#define GUI_CURSOR_WAIT  3
#define GUI_CURSOR_CROSS 4
#define GUI_CURSOR_SHAPES 5

void gui_cursor_set_shape(int shape);
int  gui_cursor_shape(void);

#endif /* GUI_H */
