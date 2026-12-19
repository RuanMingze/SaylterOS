/* ============================================================
 * ico.h - Windows ICO 图标解码
 * ------------------------------------------------------------
 * 支持两类载荷：
 *   1. 传统 DIB（BITMAPINFOHEADER + 调色板 + 像素 + AND 掩码），
 *      位深 1/4/8/24/32；
 *   2. Vista 之后的内嵌 PNG（条目数据以 PNG 签名开头）。
 *
 * 多尺寸容器按"面积最大"挑一张解码，不缓存全部条目：图标在任务栏
 * 只用一种尺寸，把所有档都解出来只会把帧池吃掉。
 * ============================================================ */

#ifndef ICO_H
#define ICO_H

#include <stdint.h>

#include "imgcodec.h"

/* ICO 容器上限，防御畸形文件。 */
#define ICO_MAX_ENTRIES   32
#define ICO_MAX_DIMENSION 512

/* 是否 ICO/CUR 容器（只看 ICONDIR 头）。 */
int ico_is(const uint8_t *data, int size);

/* 挑面积最大的条目下标；失败返回 -1。 */
int ico_best_index(const uint8_t *data, int size);

/* 解码指定条目；成功返回 1，像素由 img_alloc 分配。 */
int ico_decode_index(const uint8_t *data, int size, int index, ImgBitmap *out);

/* 挑最大条目并解码。 */
int ico_decode_best(const uint8_t *data, int size, ImgBitmap *out);

#endif /* ICO_H */
