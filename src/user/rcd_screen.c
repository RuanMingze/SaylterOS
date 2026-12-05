/* ============================================================
 * rcd_screen.c - 远程控制画面采集、缩放与差分编码
 * ------------------------------------------------------------
 * 数据来源是 VBE backbuffer（GUI 每帧合成结果），通过
 * SYS_SCREEN_MAP 只读映射进被控端进程：
 *   - 不读 LFB，避免撕裂；
 *   - 任意源分辨率按最近邻缩放到 1280x720；
 *   - 按 32x32 tile 计算 FNV-1a 哈希，只发送变化的 tile；
 *   - 每个 tile 用 RLE 压缩，纯色块通常只剩 7 字节。
 *
 * 像素字节序：B,G,R,A（VBE 32bpp 小端），客户端按同样的顺序解释。
 * ============================================================ */

#include "rcd_screen.h"
#include "ring3_lib.h"

/* 最近邻采样表：目标坐标 -> 源坐标。表在 screen_init 时建立。 */
static int screen_build_tables(struct RcdScreen *s) {
    s->sx = (uint32_t *)heap_alloc(RRP_FRAME_WIDTH * sizeof(uint32_t));
    s->sy = (uint32_t *)heap_alloc(RRP_TILE_ROWS * RRP_TILE_SIZE * sizeof(uint32_t));
    if (!s->sx || !s->sy) return 0;

    for (uint32_t x = 0; x < RRP_FRAME_WIDTH; x++) {
        s->sx[x] = (uint32_t)(((uint64_t)x * s->src_w) / RRP_FRAME_WIDTH);
    }
    uint32_t rows = RRP_TILE_ROWS * RRP_TILE_SIZE;   /* 736 */
    for (uint32_t y = 0; y < rows; y++) {
        s->sy[y] = (uint32_t)(((uint64_t)y * s->src_h) / RRP_FRAME_HEIGHT);
    }
    return 1;
}

int screen_init(struct RcdScreen *s) {
    screen_zero(s);

    struct SaylterFbInfo info;
    if ((long)sys_call3(SYS_SCREEN_MAP, (long)(uintptr_t)&info, 0, 0) != 0) {
        svc_log("[rcd] screen map failed\n");
        return 0;
    }
    if (info.bpp != 32 || info.width == 0 || info.height == 0 ||
        info.pitch < info.width * 4u) {
        svc_log("[rcd] unsupported framebuffer geometry\n");
        return 0;
    }

    s->fb = (const uint8_t *)(uintptr_t)info.va;
    s->src_w = info.width;
    s->src_h = info.height;
    s->src_pitch = info.pitch;

    s->tile_buf = (uint8_t *)heap_alloc(RRP_TILE_RAW_BYTES);
    s->enc_buf = (uint8_t *)heap_alloc(RRP_TILE_MAX_BYTES);
    if (!s->tile_buf || !s->enc_buf) return 0;
    if (!screen_build_tables(s)) return 0;

    screen_invalidate_all(s);
    return 1;
}

void screen_invalidate_all(struct RcdScreen *s) {
    for (uint32_t i = 0; i < RRP_TILE_COUNT; i++) {
        s->tile_hash[i] = 0xFFFFFFFFu;
    }
}

void screen_zero(struct RcdScreen *s) {
    m_zero(s, (uint32_t)sizeof(*s));
}

/* 采样一个目标像素。越界（最后一行 tile 的 720..735）返回 0。 */
static uint32_t screen_pixel(const struct RcdScreen *s, uint32_t tx, uint32_t ty) {
    if (tx >= RRP_FRAME_WIDTH || ty >= RRP_FRAME_HEIGHT) return 0;
    uint32_t sx = s->sx[tx];
    uint32_t sy = s->sy[ty];
    if (sx >= s->src_w) sx = s->src_w - 1;
    if (sy >= s->src_h) sy = s->src_h - 1;
    const uint8_t *p = s->fb + (uint64_t)sy * s->src_pitch + (uint64_t)sx * 4u;
    uint32_t v;
    m_copy(&v, p, 4);
    return v;
}

/* 填充一个 tile 的 32x32 BGRA 像素，并计算 FNV-1a 哈希。 */
static uint32_t screen_fill_tile(struct RcdScreen *s, uint32_t idx) {
    uint32_t ox = 0, oy = 0;
    rrp_tile_origin(idx, &ox, &oy);

    uint32_t hash = 2166136261u;
    uint32_t p = 0;
    for (uint32_t row = 0; row < RRP_TILE_SIZE; row++) {
        for (uint32_t col = 0; col < RRP_TILE_SIZE; col++) {
            uint32_t v = screen_pixel(s, ox + col, oy + row);
            m_copy(s->tile_buf + p, &v, 4);
            p += 4;
            hash ^= v;
            hash *= 16777619u;
        }
    }
    return hash;
}

/* RLE：每个 run 是 uint16 像素数 + uint32 BGRA。
 * 超过 RAW 上限时退回原图。返回编码后的总字节数（含 1 字节模式）。 */
static uint32_t screen_encode(const struct RcdScreen *s,
                              uint8_t *out, uint32_t cap) {
    if (cap < 1u + RRP_TILE_RAW_BYTES) return 0;

    uint8_t *rle = s->enc_buf;
    uint32_t n = 0;
    rle[n++] = RRP_TILE_RLE;

    uint32_t i = 0;
    while (i < RRP_TILE_SIZE * RRP_TILE_SIZE) {
        uint32_t color;
        m_copy(&color, s->tile_buf + i * 4u, 4);
        uint32_t run = 1;
        while (i + run < RRP_TILE_SIZE * RRP_TILE_SIZE) {
            uint32_t next;
            m_copy(&next, s->tile_buf + (i + run) * 4u, 4);
            if (next != color) break;
            run++;
        }
        if (n + RRP_RLE_RUN_BYTES > RRP_TILE_MAX_BYTES) {
            /* 压缩没有收益：整块原样发送。 */
            out[0] = RRP_TILE_RAW;
            m_copy(out + 1, s->tile_buf, RRP_TILE_RAW_BYTES);
            return 1u + RRP_TILE_RAW_BYTES;
        }
        rrp_wr16(rle + n, (uint16_t)run); n += 2;
        m_copy(rle + n, &color, 4); n += 4;
        i += run;
    }

    if (n >= 1u + RRP_TILE_RAW_BYTES) {
        out[0] = RRP_TILE_RAW;
        m_copy(out + 1, s->tile_buf, RRP_TILE_RAW_BYTES);
        return 1u + RRP_TILE_RAW_BYTES;
    }
    m_copy(out, rle, n);
    return n;
}

/* 采集一个 tile。
 * 返回 >0 = 编码长度（数据写入 out）；0 = 这个 tile 没有变化。 */
uint32_t screen_tile(struct RcdScreen *s, uint32_t idx,
                     uint8_t *out, uint32_t cap) {
    if (!rrp_tile_valid(idx)) return 0;
    uint32_t hash = screen_fill_tile(s, idx);
    if (hash == s->tile_hash[idx]) return 0;
    s->tile_hash[idx] = hash;
    return screen_encode(s, out, cap);
}

/* 首帧准备：清空哈希表，让下一次 screen_tile 必然返回数据。 */
void screen_begin_full(struct RcdScreen *s) {
    screen_invalidate_all(s);
}
