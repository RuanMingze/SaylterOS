/* ============================================================
 * cmpd.c - ring3 图形合成服务（Track 01）
 * ------------------------------------------------------------
 * 图形栈的分工：
 *
 *   内核 GUI（gui_dwm）  场景树、窗口布局、像素渲染、脏矩形收集
 *   cmpd（本服务）       合成器：裁剪到屏幕、丢弃空矩形、合并相邻矩形，
 *                        再通过 SYS_FB_PRESENT 提交到显存
 *   内核 vbe            真正的后缓冲 -> 显存搬运（必须在内核，因为
 *                        后缓冲属于 GUI 内核上下文）
 *
 * 为什么把"裁剪与合并"放 ring3：
 *   脏矩形是 GUI 每帧都要处理的高频数据，一旦合成策略（阴影扩张、
 *   圆角裁剪、光标区域合并）变得复杂，把它隔离到用户态服务可以
 *   避免一次空指针把整个图形会话打崩；同时合成器崩溃只会丢一帧，
 *   守护进程 600ms 内重启，GUI 自动退回内核对齐的呈现路径。
 *
 * 协议：SVC_OP_FB_PRESENT，u.data 是 int32[4] 数组（x,y,w,h），
 * aux 是矩形数量。一次消息最多 29 个矩形，GUI 侧会分批。
 * ============================================================ */

#include <stdint.h>
#include <stddef.h>

#include "saylter_syscall.h"
#include "svc_proto.h"

#define CMPD_MAX_RECTS  (SVC_DATA_BYTES / 16u)

static inline uint64_t cmpd_sys(uint64_t nr, uint64_t a, uint64_t b, uint64_t c) {
    register uint64_t rax __asm__("rax") = nr;
    register uint64_t rdi __asm__("rdi") = a;
    register uint64_t rsi __asm__("rsi") = b;
    register uint64_t rdx __asm__("rdx") = c;

    __asm__ volatile ("int $0x80"
                      : "+r"(rax)
                      : "r"(rdi), "r"(rsi), "r"(rdx)
                      : "rcx", "r11", "memory");
    return rax;
}

static void cmpd_exit(int code) {
    cmpd_sys(SYS_EXIT, (uint64_t)(int64_t)code, 0, 0);
    for (;;) {
        __asm__ volatile ("pause");
    }
}

static void cmpd_memset(void *dst, uint8_t v, uint32_t n) {
    uint8_t *d = (uint8_t *)dst;
    for (uint32_t i = 0; i < n; i++) d[i] = v;
}

static int32_t g_merged[CMPD_MAX_RECTS * 4];
static uint32_t g_width;
static uint32_t g_height;
static int g_ready;
static uint32_t g_frames;
static uint32_t g_submitted;

/* 裁剪矩形到屏幕范围；返回 1 = 仍然有效。 */
static int clip_rect(int32_t *r) {
    int32_t x0 = r[0];
    int32_t y0 = r[1];
    int32_t x1 = r[0] + r[2];
    int32_t y1 = r[1] + r[3];

    if (r[2] <= 0 || r[3] <= 0) return 0;

    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 > (int32_t)g_width) x1 = (int32_t)g_width;
    if (y1 > (int32_t)g_height) y1 = (int32_t)g_height;
    if (x1 <= x0 || y1 <= y0) return 0;

    r[0] = x0;
    r[1] = y0;
    r[2] = x1 - x0;
    r[3] = y1 - y0;
    return 1;
}

/* 两个矩形是否有重叠（含 1 像素贴边）。 */
static int rects_touch(const int32_t *a, const int32_t *b) {
    return !(a[0] + a[2] < b[0] || b[0] + b[2] < a[0] ||
             a[1] + a[3] < b[1] || b[1] + b[3] < a[1]);
}

static void rect_union(int32_t *a, const int32_t *b) {
    int32_t x1 = a[0] + a[2];
    int32_t y1 = a[1] + a[3];
    int32_t bx1 = b[0] + b[2];
    int32_t by1 = b[1] + b[3];

    if (b[0] < a[0]) a[0] = b[0];
    if (b[1] < a[1]) a[1] = b[1];
    if (bx1 > x1) x1 = bx1;
    if (by1 > y1) y1 = by1;
    a[2] = x1 - a[0];
    a[3] = y1 - a[1];
}

static int32_t g_merged[CMPD_MAX_RECTS * 4];

/* 裁剪 + 合并：先全部裁剪，再两两合并直到稳定。合并只减少提交
 * 次数，不会改变最终可见像素（并集覆盖原矩形）。 */
static uint32_t compose(const int32_t *in, uint32_t n) {
    uint32_t m = 0;

    for (uint32_t i = 0; i < n; i++) {
        int32_t r[4];
        r[0] = in[i * 4u + 0];
        r[1] = in[i * 4u + 1];
        r[2] = in[i * 4u + 2];
        r[3] = in[i * 4u + 3];
        if (!clip_rect(r)) continue;

        /* 与已接受的矩形合并（单遍，最多 CMPD_MAX_RECTS 个）。 */
        int merged = 0;
        for (uint32_t k = 0; k < m; k++) {
            if (rects_touch(&g_merged[k * 4u], r)) {
                rect_union(&g_merged[k * 4u], r);
                merged = 1;
                break;
            }
        }
        if (!merged) {
            g_merged[m * 4u + 0] = r[0];
            g_merged[m * 4u + 1] = r[1];
            g_merged[m * 4u + 2] = r[2];
            g_merged[m * 4u + 3] = r[3];
            m++;
        }
    }
    return m;
}

static void cmpd_dispatch(struct SvcMsg *req, struct SvcMsg *rep) {
    rep->magic = SVC_MAGIC;
    rep->version = SVC_VERSION;
    rep->seq = req->seq;
    rep->op = req->op;
    rep->status = 0;
    rep->aux = 0;
    rep->aux2 = 0;

    if (req->magic != SVC_MAGIC || req->version != SVC_VERSION) {
        rep->status = SAYLTER_EINVAL;
        return;
    }

    if (req->op == SVC_OP_PING) {
        rep->aux = SVC_VERSION;
        rep->aux2 = g_ready ? 1u : 0u;
        return;
    }

    if (req->op != SVC_OP_FB_PRESENT) {
        rep->status = SAYLTER_EINVAL;
        return;
    }

    uint32_t n = req->aux;
    if (n > CMPD_MAX_RECTS) n = CMPD_MAX_RECTS;
    if (!g_ready) {
        rep->status = SAYLTER_EIO;
        return;
    }

    const int32_t *in = (const int32_t *)req->u.data;
    uint32_t m = compose(in, n);

    if (m > 0) {
        int64_t r = (int64_t)cmpd_sys(SYS_FB_PRESENT,
                                      (uint64_t)(uintptr_t)g_merged,
                                      (uint64_t)m, 0);
        if (r < 0) {
            rep->status = SAYLTER_EIO;
            return;
        }
        g_submitted += m;
    }

    g_frames++;
    rep->aux = m;
    rep->status = 0;
}

void _start(void) __attribute__((section(".text._start"), noreturn));

void _start(void) {
    struct SaylterFbInfo fb;
    struct SaylterMsg inbox;
    struct SvcMsg reply;
    int port;

    cmpd_memset(&fb, 0, (uint32_t)sizeof(fb));
    if ((int64_t)cmpd_sys(SYS_FB_MAP, (uint64_t)(uintptr_t)&fb, 0, 0) == 0 &&
        fb.width > 0 && fb.height > 0) {
        g_width = fb.width;
        g_height = fb.height;
        g_ready = 1;
    }

    port = (int)(int64_t)cmpd_sys(SYS_PORT_OPEN, 0, 0, 0);
    if (port < 0) cmpd_exit(1);

    for (;;) {
        int64_t got = (int64_t)cmpd_sys(SYS_PORT_RECV,
                                       (uint64_t)(uintptr_t)&inbox,
                                       (uint64_t)sizeof(inbox), 0);
        if (got == 1) {
            struct SvcMsg *req = (struct SvcMsg *)inbox.data;

            cmpd_dispatch(req, &reply);
            cmpd_sys(SYS_PORT_SEND, inbox.from, (uint64_t)(uintptr_t)&reply,
                     (uint64_t)sizeof(reply));
        }

        cmpd_sys(SYS_YIELD, 0, 0, 0);
    }
}
