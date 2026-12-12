/* ============================================================
 * sfont.h - 预烘多尺寸平滑位图字体（SLYFSF01）
 * ------------------------------------------------------------
 * SlyerType 在运行时解析 TrueType 轮廓，质量最好但每字符都要
 * 光栅化/查缓存；关闭平滑时原来的 16×32 点阵只有 1 bit，必然锯齿。
 *
 * 本模块提供第三条路径：构建期用 FreeType 把 Ubuntu Mono 烘成
 * 8 位覆盖率（Alpha）位图，一份文件里含多个字号，内核启动时整份
 * 读入内核堆，绘制时只做覆盖率混合。效果接近 SlyerType，开销
 * 固定且可预测，不需要轮廓解析。
 *
 * 文件格式见 tools/bakefont.py 与 sfont.c 顶部说明。
 * ============================================================ */

#ifndef SFONT_H
#define SFONT_H

#include <stdint.h>

/* 系统盘里的默认位置：与 TTF 同目录，便于统一管理。 */
#define SFONT_DEFAULT_PATH "system\\fonts\\UbuntuMono-Smooth.sfont"

/* 加载并解析字体文件。成功返回 1；文件缺失/格式错误/内存不足
 * 返回 0，调用方保持原有的点阵回退路径。重复调用无副作用。 */
int sfont_init(const char *path);

/* 字体是否已经成功加载。 */
int sfont_ready(void);

/* 状态字符串（用于 shell / 启动日志）。 */
const char *sfont_status(void);

/* 已加载的字号数量。 */
int sfont_size_count(void);

/* 是否含指定单元格尺寸（像素）。 */
int sfont_has_size(int cell_w, int cell_h);

/* 是否覆盖该码位（任一已加载字号）。 */
int sfont_covers(uint32_t cp);

/* 取精确尺寸的字形掩码：cell_w*cell_h 字节，逐行存放，
 * stride = cell_w。尺寸不存在或码位不覆盖时返回 0。 */
const uint8_t *sfont_glyph(int cell_w, int cell_h, uint32_t cp);

/* 直写帧缓冲（终端用）：以 bg 填满整格再叠加覆盖率，
 * 因此可以覆盖旧字符。返回 1 表示已绘制，0 表示本模块不处理。 */
int sfont_draw_fb_px(int x, int y, int cell_w, int cell_h,
                     uint32_t cp, uint32_t fg, uint32_t bg);

/* 写 backbuffer（GUI 用）。语义同上。 */
int sfont_draw_buf_px(int x, int y, int cell_w, int cell_h,
                      uint32_t cp, uint32_t fg, uint32_t bg);

/* 常驻内存字节数（整份文件）。 */
uint32_t sfont_bytes(void);

#endif /* SFONT_H */
