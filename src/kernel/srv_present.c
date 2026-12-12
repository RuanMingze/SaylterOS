/* ============================================================
 * srv_present.c - GUI 与 ring3 合成服务（cmpd）之间的桥
 * ------------------------------------------------------------
 * GUI 主循环在内核上下文里运行，不能直接依赖 svc_proto.h 的协议
 * 细节；这里把"注册 / 启动 / 握手 / 分批提交"收在一个小模块里：
 *
 *   gui_present_service_bringup()  由 gui_main 启动时调用一次
 *   gui_present_service_ready()    是否在线（每帧查询一次）
 *   gui_present_service_submit()   提交一帧的脏矩形，失败返回 0
 *
 * 提交失败（服务崩溃 / 超时）时返回 0，GUI 立即回退到内核自己的
 * dirty_swap_all，不会出现"服务挂了就不刷新"的黑屏。
 * ============================================================ */

#include <stdint.h>
#include <stddef.h>

#include "process.h"
#include "svc_proto.h"

extern int printk(const char *fmt, ...);

extern const unsigned char cmpd_blob[];
extern const unsigned char cmpd_blob_end[];

#define PRESENT_RECT_BYTES 16u
#define PRESENT_MAX_BATCH  (SVC_DATA_BYTES / PRESENT_RECT_BYTES)

static int g_ready;
static uint32_t g_seq;
static uint32_t g_frames;
static uint32_t g_failures;
static struct SvcMsg g_req;
static struct SvcMsg g_rep;

static void present_zero(void *dst, uint32_t n) {
    uint8_t *d = (uint8_t *)dst;
    for (uint32_t i = 0; i < n; i++) d[i] = 0;
}

int gui_present_service_ready(void) {
    return g_ready;
}

uint32_t gui_present_service_frames(void) {
    return g_frames;
}

uint32_t gui_present_service_failures(void) {
    return g_failures;
}

int gui_present_service_bringup(void) {
    uint32_t len;

    if (g_ready) return 1;
    if (!process_ready()) return 0;

    len = (uint32_t)(cmpd_blob_end - cmpd_blob);
    if (len == 0) return 0;

    if (process_service_register("cmpd", cmpd_blob, len, SAYLTER_CAP_GPU,
                                 PROC_SVC_MAX_RESTARTS) != 0) {
        return 0;
    }
    if (process_service_start("cmpd") != 0) {
        return 0;
    }

    for (int attempt = 0; attempt < 3; attempt++) {
        present_zero(&g_req, (uint32_t)sizeof(g_req));
        present_zero(&g_rep, (uint32_t)sizeof(g_rep));
        g_req.magic = SVC_MAGIC;
        g_req.version = SVC_VERSION;
        g_req.seq = ++g_seq;
        g_req.op = SVC_OP_PING;

        int n = process_service_rpc("cmpd", &g_req, (uint32_t)sizeof(g_req),
                                    &g_rep, (uint32_t)sizeof(g_rep), 1500);
        if (n >= 0 && g_rep.magic == SVC_MAGIC && g_rep.seq == g_req.seq &&
            g_rep.status >= 0) {
            g_ready = 1;
            printk("[GUI] compositor service online (cmpd)\n");
            return 1;
        }
    }

    process_service_stop("cmpd");
    printk("[GUI] cmpd handshake failed, kernel present path kept\n");
    return 0;
}

/* 提交一帧脏矩形。rects 是 int32[4] 扁平数组（x,y,w,h）。
 * 返回 1 = 服务已经提交；0 = 调用方应回退到内核呈现路径。 */
int gui_present_service_submit(const int *rects, int count) {
    int done = 0;

    if (!g_ready || !rects || count <= 0) return 0;

    while (done < count) {
        int batch = count - done;
        if (batch > (int)PRESENT_MAX_BATCH) batch = (int)PRESENT_MAX_BATCH;

        present_zero(&g_req, (uint32_t)sizeof(g_req));
        present_zero(&g_rep, (uint32_t)sizeof(g_rep));
        g_req.magic = SVC_MAGIC;
        g_req.version = SVC_VERSION;
        g_req.seq = ++g_seq;
        g_req.op = SVC_OP_FB_PRESENT;
        g_req.aux = (uint32_t)batch;

        const uint8_t *src = (const uint8_t *)(rects + done * 4);
        for (uint32_t i = 0; i < (uint32_t)batch * PRESENT_RECT_BYTES; i++) {
            g_req.u.data[i] = src[i];
        }

        int n = process_service_rpc("cmpd", &g_req, (uint32_t)sizeof(g_req),
                                    &g_rep, (uint32_t)sizeof(g_rep), 200);
        if (n < 0 || g_rep.magic != SVC_MAGIC || g_rep.seq != g_req.seq ||
            g_rep.status < 0) {
            g_failures++;
            return 0;
        }
        done += batch;
    }

    g_frames++;
    return 1;
}
