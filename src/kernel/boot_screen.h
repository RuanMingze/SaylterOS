/* ============================================================
 * boot_screen.h - 启动阶段画面（Logo 点阵 + 进度条）
 * ============================================================ */

#ifndef SAYLTER_BOOT_SCREEN_H
#define SAYLTER_BOOT_SCREEN_H

#ifdef __cplusplus
extern "C" {
#endif

/* 更新启动画面：阶段文字 + 0..100 进度。
 * VBE 不可用时直接返回，不干扰 80x25 文本模式。 */
void boot_screen_stage(const char *label, int percent);

#ifdef __cplusplus
}
#endif

#endif /* SAYLTER_BOOT_SCREEN_H */
