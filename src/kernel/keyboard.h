#ifndef KEYBOARD_H
#define KEYBOARD_H

#include <stdint.h>

void kb_set_leds(uint8_t mask);
void kb_set_led_state(uint8_t caps_lock, uint8_t num_lock, uint8_t scroll_lock);
char kb_read_char(void);
char scancode_to_char(uint8_t sc);

/* 事件化输入（TTY Slyz3 宿主使用）：每读到一个字符后立刻取
 * 扫描码与修饰键位图，两者描述同一次按键。位定义见
 * slyz.h 的 SLE_KEY_MOD_*。 */
uint8_t kb_last_scancode(void);
uint8_t kb_modifier_state(void);

/* GUI 独占键盘时的 USB 兜底路径：只做"取码 + 字符转换"，不做
 * 筛选键延迟。GUI 的 gui_keyboard_poll 会在最外层统一做过滤，
 * 这里再过滤一次会让同一字符被挂起两次（表现为丢字/重字）。 */
char kb_read_char_plain(void);
uint8_t kb_caps_locked(void);
uint8_t kb_num_locked(void);

/* 剪贴板快捷键的专用键码。
 *
 * 为什么用专用键码而不是控制字符：Ctrl+C 已经是"中断当前命令"，
 * 若把 Ctrl+Shift+C 也翻译成 0x03，用户一复制就会取消命令行；
 * 而 Shift+Ins / Ctrl+Ins 在老终端里根本不对应任何控制字符。
 *
 * 绑定关系（两套都支持，照顾不同习惯）：
 *   Ctrl+Shift+C / Ctrl+Ins  ->  KB_KEY_COPY
 *   Ctrl+Shift+V / Shift+Ins ->  KB_KEY_PASTE
 *
 * 取值 0xFA / 0xFC 避开已占用的 0xF0..0xF9（编辑键）与
 * 0xFB（Print Screen）、0xFD（Alt+F4）、0xFE（Ctrl+Space）。
 */
#define KB_KEY_COPY  ((char)0xFA)
#define KB_KEY_PASTE ((char)0xFC)

/* 丢弃环形缓冲里的全部待处理扫描码，并复位 Shift/Ctrl/扩展前缀。
 * GUI 会话接管键盘前调用，避免 TTY 阶段残留的按键在登录页重复出现。 */
void kb_flush(void);

#endif
