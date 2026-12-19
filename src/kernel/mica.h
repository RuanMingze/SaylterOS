/* ============================================================
 * mica.h - SaylterOS 材质系统（类 Windows 11 Mica）
 * ------------------------------------------------------------
 * 设计取舍（为什么是"壁纸模糊"而不是实时光栅模糊）：
 *
 *   Windows 11 的 Mica 采样对象是**桌面壁纸**，不是窗口背后的实时
 *   内容（那是 Acrylic 的做法）。壁纸只在切换时变化，因此模糊结果
 *   可以常驻内存，每帧只剩"按屏幕坐标采样 + 与主题色混合"。
 *
 *   本项目的 GPU 后端（Intel BCS / virtio-gpu）只有 blit 与 fence，
 *   没有可编程着色器，模糊只能在 CPU 侧算。如果每帧对窗口背后的
 *   实时像素做模糊，拖动窗口时会把整帧预算烧在 60 万像素的多 pass
 *   卷积上；而壁纸模糊是一次性成本，移动窗口只是换采样坐标。
 *
 * 数据结构：
 *   g_mat  —— 屏幕的 1/4 降采样模糊图（RGB888 打包在 uint32 里）。
 *             1920x1080 时约 480x270 = 518KB，走 image_alloc_buffer
 *             的帧池，不进内核堆。
 *   g_row  —— 一行合成缓冲，合成后交给 vbe_blit_argb 覆盖上屏，
 *             这样每个像素只做一次裁剪判断，而不是每次 vbe_put_pixel。
 *
 * 可用条件（三者同时成立才启用）：
 *   1. etc\system.cfg 的 mica=on（默认开，设置应用可关）；
 *   2. GPU 后端可用（gpu_ready()）——无硬件加速时禁用，回退纯色 UI；
 *   3. 壁纸缓存可用且材质图已成功生成（分配失败同样回退）。
 *
 * 降级语义：mica_available() 返回 0 时，所有 mica_* 绘制函数都是
 * 空操作；ui_round_panel_glass() 会退回原有的不透明 ui_round_panel，
 * 因此调用方不需要写分支。
 * ============================================================ */

#ifndef MICA_H
#define MICA_H

#include <stdint.h>
#include "ui.h"

/* 材质状态（诊断与设置页展示用） */
enum {
    MICA_STATE_OFF      = 0,   /* 配置关闭 */
    MICA_STATE_NO_GPU   = 1,   /* GPU 后端不可用，已禁用 */
    MICA_STATE_NO_WALL  = 2,   /* 壁纸缓存不可用（渐变桌面） */
    MICA_STATE_NO_MEM   = 3,   /* 材质缓冲分配失败 */
    MICA_STATE_READY    = 4
};

/* GUI 启动时调用一次：读配置 + 探测 GPU + 预分配行缓冲。
 * 必须在 gW/gH 已确定、gpu_start() 已完成之后调用。 */
void mica_init(void);

/* 壁纸变化后重建材质图。内部用像素指纹比较，重复调用是廉价的：
 * gui_background() 每次重绘都会调用它，只有真正换壁纸才重算。 */
void mica_refresh(void);

/* 1 = 材质可用；0 = 已禁用（调用方走纯色回退）。 */
int  mica_available(void);

/* 当前状态（MICA_STATE_*）。 */
int  mica_state(void);

/* 配置开关。切换后立即重建/释放材质，GUI 下一次重绘即生效。 */
void mica_set_enabled(int on);
int  mica_enabled_config(void);

/* 把材质按 tint/alpha 混合进圆角矩形 r。
 * 不可用时什么都不做；裁剪交给 vbe_blit_argb 的全局裁剪。
 *   tint  : 主题色（不透明色值）
 *   alpha : 0..255，越大越接近 tint，越小越透出壁纸
 * 顶部会叠一条 1px 高光，模拟玻璃边缘。 */
void mica_fill_round(ui_rect r, int radius, uint32_t tint, uint8_t alpha);

/* 材质图尺寸与统计（诊断用）。 */
void mica_get_stats(int *mat_w, int *mat_h,
                    uint32_t *pixels, uint32_t *us_total);

#endif /* MICA_H */
