/* ============================================================
 * rcd_screen.h - 远程控制画面采集接口
 * ============================================================ */

#ifndef SAYLTER_RCD_SCREEN_H
#define SAYLTER_RCD_SCREEN_H

#include <stdint.h>
#include "remote_proto.h"

struct RcdScreen {
    const uint8_t *fb;          /* backbuffer 只读映射 */
    uint32_t src_w;
    uint32_t src_h;
    uint32_t src_pitch;

    uint32_t *sx;               /* 目标 X -> 源 X */
    uint32_t *sy;               /* 目标 Y -> 源 Y */

    uint8_t  *tile_buf;         /* 32x32x4 像素暂存 */
    uint8_t  *enc_buf;          /* RLE 暂存 */
    uint32_t tile_hash[RRP_TILE_COUNT];
};

/* 映射屏幕并分配缓冲。成功返回 1。 */
int screen_init(struct RcdScreen *s);

/* 清空差分状态，下一次采集视为全量帧。 */
void screen_begin_full(struct RcdScreen *s);
void screen_invalidate_all(struct RcdScreen *s);

void screen_zero(struct RcdScreen *s);

/* 采集一个 tile。
 * 返回 >0 = 编码长度（写入 out）；0 = 没有变化或索引非法。 */
uint32_t screen_tile(struct RcdScreen *s, uint32_t idx,
                     uint8_t *out, uint32_t cap);

#endif /* SAYLTER_RCD_SCREEN_H */
