/* ============================================================
 * img_src.c - 远程镜像按需读取（HTTP Range + 窗口缓存）
 * ============================================================ */

#include <stdint.h>
#include "img_src.h"
#include "net.h"

static void img_zero(void *dst, uint32_t n) {
    uint8_t *p = (uint8_t *)dst;
    for (uint32_t i = 0; i < n; i++) p[i] = 0;
}

static void img_copy(void *dst, const void *src, uint32_t n) {
    uint8_t *d = (uint8_t *)dst;
    const uint8_t *s = (const uint8_t *)src;
    for (uint32_t i = 0; i < n; i++) d[i] = s[i];
}

static int img_copy_url(char *dst, uint32_t cap, const char *src) {
    if (!dst || cap == 0) return 0;
    uint32_t i = 0;
    while (src && src[i] && i + 1 < cap) {
        dst[i] = src[i];
        i++;
    }
    dst[i] = '\0';
    return src && src[0] && i > 0;
}

int img_src_open(struct ImgSrc *src, const char *url) {
    if (!src || !url || !url[0]) return NET_HTTP_ERR_CONNECT;

    img_zero(src, (uint32_t)sizeof(*src));
    if (!img_copy_url(src->url, (uint32_t)sizeof(src->url), url)) {
        return NET_HTTP_ERR_CONNECT;
    }

    int status = 0;
    uint32_t total = 0;
    int n = net_http_get_range(src->url, 0u, 512u,
                               src->io, (int)sizeof(src->io),
                               &status, &total, 0);
    if (n <= 0) {
        if (status == 200) return NET_HTTP_ERR_RANGE;
        return n < 0 ? n : NET_HTTP_ERR_CONNECT;
    }
    if (status == 200) return NET_HTTP_ERR_RANGE;
    if (status != 206 || total == 0) return NET_HTTP_ERR_RANGE;
    if (total < 512u) return NET_HTTP_ERR_RANGE;

    img_copy(src->win, src->io, (uint32_t)n);
    src->win_off = 0;
    src->win_len = (uint32_t)n;
    src->win_valid = 1;
    src->total = total;
    src->ready = 1;
    return 0;
}

void img_src_close(struct ImgSrc *src) {
    if (!src) return;
    src->ready = 0;
    src->win_valid = 0;
    src->win_len = 0;
    src->win_off = 0;
    src->total = 0;
}

uint32_t img_src_size(const struct ImgSrc *src) {
    return src ? src->total : 0;
}

/* 拉取一个窗口。成功返回窗口实际长度，失败返回 -1。 */
static int img_fetch_window(struct ImgSrc *src, uint32_t win_off) {
    uint32_t want = src->total - win_off;
    if (want > IMG_SRC_WINDOW_BYTES) want = IMG_SRC_WINDOW_BYTES;

    int status = 0;
    uint32_t total = 0;
    int got = -1;

    for (int retry = 0; retry < 3; retry++) {
        got = net_http_get_range(src->url, win_off, want,
                                 src->io, (int)sizeof(src->io),
                                 &status, &total, 0);
        if (got > 0 && status == 206) break;
        if (got == NET_HTTP_ERR_RANGE) return -1;
        if (got == NET_HTTP_ERR_TLS_VERIFY) return -1;
    }

    if (got <= 0 || status != 206) return -1;
    if ((uint32_t)got > want) got = (int)want;

    img_copy(src->win, src->io, (uint32_t)got);
    src->win_off = win_off;
    src->win_len = (uint32_t)got;
    src->win_valid = 1;
    return got;
}

int img_src_read(struct ImgSrc *src, uint32_t off, void *buf, uint32_t len) {
    if (!src || !src->ready || !buf || len == 0) return 0;

    uint8_t *dst = (uint8_t *)buf;
    while (len > 0) {
        if (off >= src->total) return 0;

        uint32_t win_off = off & ~(IMG_SRC_WINDOW_BYTES - 1u);

        /* 命中必须同时满足：窗口起点一致，且请求偏移落在已缓存
         * 长度之内。探测阶段只缓存了 512 字节，不能当成整个 64KB
         * 窗口，否则后续读取会误判命中并返回失败。 */
        int hit = src->win_valid &&
                  src->win_off == win_off &&
                  off < src->win_off + src->win_len;

        if (!hit) {
            src->win_valid = 0;
            if (img_fetch_window(src, win_off) < 0) return 0;
        }

        uint32_t rel = off - src->win_off;
        if (rel >= src->win_len) return 0;

        uint32_t take = src->win_len - rel;
        if (take > len) take = len;

        img_copy(dst, src->win + rel, take);
        dst += take;
        off += take;
        len -= take;
    }
    return 1;
}
