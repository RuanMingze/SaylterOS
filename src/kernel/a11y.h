/* ============================================================
 * a11y.h - 无障碍输入层（粘滞键 / 筛选键 / 鼠标键）
 * ------------------------------------------------------------
 * 对应 Windows 的三项经典辅助功能，但触发参数按本项目用户
 * 要求微调：
 *   - 连按 6 次 Shift      -> 询问是否启用粘滞键
 *   - 按住 Shift 7 秒      -> 询问是否启用筛选键
 *   - Alt + Shift + NumLock -> 切换鼠标键（小键盘控制指针）
 *
 * 这一层不改键盘映射，只在扫描码层面观察"按下 / 抬起"，
 * 再把修饰键锁存、击键过滤、指针位移交给上层消费：
 *   - keyboard.c  在字符输出前叠加修饰键锁存、挂起待确认的击键；
 *   - gui_core.c  每帧取鼠标键位移，合成到指针位置；
 *   - gui.c       每帧取确认请求，用自绘模态框询问用户。
 * ============================================================ */

#ifndef A11Y_H
#define A11Y_H

#include <stdint.h>

/* ---- 触发参数 ---- */
#define A11Y_SHIFT_TAP_COUNT   6u      /* 连按 6 次 Shift 开启粘滞键 */
#define A11Y_SHIFT_TAP_GAP_MS  2000u   /* 两次 Shift 之间最长间隔 */
#define A11Y_SHIFT_HOLD_MS     7000u   /* 按住 Shift 7 秒开启筛选键 */
#define A11Y_FILTER_DELAY_MS   50u     /* 筛选键：击键确认延迟 */

/* ---- 待处理事件（GUI 取走后弹确认框） ---- */
#define A11Y_EV_NONE    0
#define A11Y_EV_STICKY  1   /* 询问启用粘滞键 */
#define A11Y_EV_FILTER  2   /* 询问启用筛选键 */

/* 初始化：读 etc\a11y.cfg。幂等。 */
void a11y_init(void);

/* 当前开关状态 */
int  a11y_sticky(void);
int  a11y_filter(void);
int  a11y_mousekeys(void);

/* 开关（会写回 etc\a11y.cfg，需要 root 权限，内部自行切换 uid） */
void a11y_set_sticky(int on);
void a11y_set_filter(int on);
void a11y_set_mousekeys(int on);

/* 键盘层钩子：每个扫描码的按下 / 抬起各调用一次（code 已去掉 0x80）。
 * 内部完成：Shift 连击计数、长按计时、粘滞键锁存、鼠标键方向记录。
 * key_down 返回 1 表示该键已被无障碍层消费（例如 Alt+Shift+NumLock
 * 切换鼠标键时，NumLock 不应再翻转锁定状态），键盘层应直接返回 0。 */
int  a11y_key_down(uint8_t code, uint32_t now_ms);
void a11y_key_up(uint8_t code, uint32_t now_ms);

/* 粘滞键锁存状态：键盘层用它叠加到物理修饰键上。 */
int a11y_shift_latched(void);
int a11y_ctrl_latched(void);
int a11y_alt_latched(void);

/* 筛选键：把一次击键挂起（返回 1 = 本次不要输出）。
 * poll 在延迟到达后取出字符（返回 1 = 有字符可输出）。 */
int a11y_filter_hold(char ch, uint32_t now_ms);
int a11y_filter_poll(uint32_t now_ms, char *out);

/* 主循环每帧调用：处理长按检测与到期事件。 */
void a11y_tick(uint32_t now_ms);

/* 取待处理事件（取走即清空）。 */
int  a11y_take_event(void);

/* 鼠标键：返回本帧指针位移与按键边沿。
 * buttons：bit0 = 左键按下沿，bit1 = 左键抬起沿。 */
void a11y_mousekeys_tick(uint32_t now_ms, int *dx, int *dy, int *buttons);

/* 鼠标键是否正在接管小键盘（键盘层据此不产生字符）。 */
int a11y_mousekeys_captured(void);

/* 键盘缓冲被清空时调用：丢弃"按住"状态与挂起的击键，
 * 避免 GUI 接管键盘后残留一个永远按住的 Shift 或方向键。 */
void a11y_flush_keys(void);

#endif /* A11Y_H */
