/* ============================================================
 * gui_osk.h - 嵌入式屏幕键盘（On-Screen Keyboard）
 * ------------------------------------------------------------
 * Mini 面向触控/无外接键盘的设备：屏幕右侧常驻一个小把手，
 * 点一下展开 QWERTY 软键盘，再点把手或按键收回。
 *
 * 键位产生的字符通过 gui_key_inject() 进入 GUI 键盘环形缓冲，
 * 与物理键盘走同一条分发路径，终端、编辑器、URL 输入框无需
 * 任何特殊处理。
 * ============================================================ */

#ifndef GUI_OSK_H
#define GUI_OSK_H

#include "ui.h"

/* 绘制把手与（展开时的）键盘面板。只在 Mini 构建里真正出图，
 * Home 构建是空实现，避免影响原有桌面交互。 */
void gui_osk_render(void);

/* 处理一次左键点击。返回 1 表示点击被屏幕键盘吃掉，
 * 调用方不要再把它转给窗口内容。 */
int gui_osk_click(int x, int y);

/* 当前是否展开（供主循环判断是否需要额外标脏）。 */
int gui_osk_visible(void);

/* 直接展开/收回，供快捷键或自动化测试使用。 */
void gui_osk_set_visible(int on);

/* 把手与面板的包围盒（Home 构建返回空矩形），
 * 供脏矩形计算使用。 */
ui_rect gui_osk_handle_rect(void);
ui_rect gui_osk_panel_rect(void);

#endif /* GUI_OSK_H */
