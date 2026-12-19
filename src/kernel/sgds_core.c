/* ============================================================
 * sgds_core.c - SGDS Core
 * ------------------------------------------------------------
 * Saylter Graphics Display Subsystem 的内核核心。规格见 docs/sgds.md。
 *
 * 骨架阶段（Pre-1.0）只提供三件事：
 *   1. 启动时把 gpu.h 的后端状态镜像成 SGDS 状态机取值，并公告到串口；
 *   2. 为 SYS_SGDS_QUERY / SYS_SGDS_STATUS 提供快照；
 *   3. 提供可实测的降级入口 sgds_reset()。
 *
 * 提交路径（DEVICE_OPEN / CONTEXT / ALLOC / QUEUE / SUBMIT / FENCE_WAIT /
 * SCANOUT_BIND / FLIP）尚未实现，因此：
 *   - sgds_engine_mask() 恒为 0
 *   - sgds_ready() 恒为 0
 *   - 对应系统调用返回 SAYLTER_EIO
 *
 * 这不是占位符写法：调用方据此判断"必须走 SYS_FB_PRESENT 的 CPU 路径"。
 * 反过来，若这里返回 1 却没有真正的提交能力，才会让上层的判断全部失效。
 * ============================================================ */

#include <stdint.h>

#include "sgds.h"
#include "gpu.h"
#include "vbe.h"
#include "saylter_syscall.h"

extern int printk(const char *fmt, ...);

static uint32_t g_resets;
static uint32_t g_last_error;
static char     g_err[64];
static int      g_inited;

static void sgds_zero(void *dst, uint32_t n) {
    uint8_t *d = (uint8_t *)dst;
    for (uint32_t i = 0; i < n; i++) d[i] = 0;
}

static void sgds_copy_str(char *dst, uint32_t cap, const char *src) {
    uint32_t i = 0;

    if (!dst || cap == 0) return;
    if (src) {
        while (src[i] && (i + 1u) < cap) {
            dst[i] = src[i];
            i++;
        }
    }
    dst[i] = '\0';
}

static void sgds_set_err(const char *s) {
    sgds_copy_str(g_err, (uint32_t)sizeof(g_err), s);
}

/* gpu.h 的后端编号映射到 ABI 的后端编号。两套编号目前取值相同，
 * 但映射函数必须存在：ABI 的取值一旦发布就不能跟随 gpu.h 变化。
 *
 * 注意 present 必须先判：gpu.c 在探测失败时会把 present 清 0，但
 * backend 字段可能仍留着上一次尝试的值（Intel 默认值）。照抄那个
 * 字段会得到 "absent 却号称 Intel" 的自相矛盾输出。 */
static uint32_t sgds_backend_of(const gpu_info_t *gi) {
    if (!gi->present) return SGDS_BACKEND_NONE;
    switch (gi->backend) {
        case GPU_BACKEND_INTEL:  return SGDS_BACKEND_INTEL;
        case GPU_BACKEND_VIRTIO: return SGDS_BACKEND_VIRTIO;
        default:                 return SGDS_BACKEND_NONE;
    }
}

uint32_t sgds_state(void) {
    gpu_info_t gi;

    gpu_get_info(&gi);
    if (!gi.present) return SGDS_STATE_ABSENT;
    /* 超时计数大于 0 说明后端已被 gpu.c 永久禁用，属于降级而非未初始化 */
    if (gi.timeouts > 0) return SGDS_STATE_DEGRADED;
    if (!gi.ready) return SGDS_STATE_DISABLED;
    return SGDS_STATE_READY;
}

const char *sgds_state_name(uint32_t state) {
    switch (state) {
        case SGDS_STATE_ABSENT:     return "absent";
        case SGDS_STATE_DISABLED:   return "disabled";
        case SGDS_STATE_READY:      return "ready";
        case SGDS_STATE_DEGRADED:   return "degraded";
        case SGDS_STATE_RECOVERING: return "recovering";
        default:                    return "unknown";
    }
}

uint32_t sgds_engine_mask(void) {
    /* 骨架阶段没有任何引擎能接受命令流。BLIT 的搬运能力目前由
     * gpu_copy_rect() 直接提供，不经过 SGDS 提交路径，不能算进来。 */
    return 0u;
}

int sgds_ready(void) {
    return (g_inited && sgds_engine_mask() != 0u) ? 1 : 0;
}

void sgds_core_init(void) {
    gpu_info_t gi;
    uint32_t st;
    const char *bn;

    gpu_get_info(&gi);
    g_inited = 1;
    st = sgds_state();
    /* 无 GPU 时 gpu_type_name() 会回落到 "Intel Graphics"，那是探测默认值
     * 而不是实情，公告里必须说 none。 */
    bn = (sgds_backend_of(&gi) == SGDS_BACKEND_NONE) ? "none" : gpu_type_name();

    printk("[SGDS] core init: abi=%u.%u backend=%s state=%s\n",
           (unsigned)(SGDS_ABI_VERSION >> 16),
           (unsigned)(SGDS_ABI_VERSION & 0xFFFFu),
           bn, sgds_state_name(st));

    if (st == SGDS_STATE_ABSENT) {
        printk("[SGDS] no adapter, CPU rendering only\n");
    } else if (st == SGDS_STATE_DISABLED || st == SGDS_STATE_DEGRADED) {
        printk("[SGDS] backend not usable: %s\n",
               gi.err[0] ? gi.err : "unknown");
    }

    printk("[SGDS] submit path not implemented (skeleton), engine mask=0x%x\n",
           (unsigned)sgds_engine_mask());
}

void sgds_query(struct sgds_query *out) {
    gpu_info_t gi;
    int fb_on;

    if (!out) return;
    sgds_zero(out, (uint32_t)sizeof(*out));

    gpu_get_info(&gi);
    fb_on = vbe_is_enabled() ? 1 : 0;

    out->abi_version = SGDS_ABI_VERSION;
    out->adapter_count = gi.present ? 1u : 0u;
    out->backend = sgds_backend_of(&gi);
    out->engines = sgds_engine_mask();
    /* 1.0 骨架没有 VidMm：显存容量与已用量如实报 0，不编造数字。 */
    out->local_bytes = 0;
    out->system_bytes = 0;
    out->exhausted_bytes = 0;
    out->scanout_count = fb_on ? 1u : 0u;
    if (fb_on) {
        out->scanout_w = vbe_current.width;
        out->scanout_h = vbe_current.height;
    } else {
        out->scanout_w = 0;
        out->scanout_h = 0;
    }
    out->scanout_format = 0;
    out->state = sgds_state();

    if (out->backend == SGDS_BACKEND_NONE) {
        sgds_copy_str(out->backend_name, (uint32_t)sizeof(out->backend_name),
                      "none");
    } else {
        sgds_copy_str(out->backend_name, (uint32_t)sizeof(out->backend_name),
                      gpu_type_name());
    }

    if (gi.err[0]) {
        sgds_copy_str(out->err, (uint32_t)sizeof(out->err), gi.err);
    } else if (g_err[0]) {
        sgds_copy_str(out->err, (uint32_t)sizeof(out->err), g_err);
    }
}

void sgds_status(struct sgds_status *out) {
    gpu_info_t gi;

    if (!out) return;
    sgds_zero(out, (uint32_t)sizeof(*out));

    gpu_get_info(&gi);

    out->size = (uint32_t)sizeof(*out);
    out->state = sgds_state();
    /* 队列/上下文/分配计数在提交路径实现之前恒为 0 */
    out->queues = 0;
    out->contexts = 0;
    out->allocs = 0;
    out->submits = 0;
    out->flips = 0;
    out->submit_us = 0;
    out->flip_us = 0;
    out->waits_us = 0;
    out->timeouts = gi.timeouts;
    out->resets = g_resets;
    out->fallbacks = 0;
    out->last_error = g_last_error;

    if (gi.err[0]) {
        sgds_copy_str(out->err, (uint32_t)sizeof(out->err), gi.err);
    } else if (g_err[0]) {
        sgds_copy_str(out->err, (uint32_t)sizeof(out->err), g_err);
    }
}

int32_t sgds_reset(uint32_t engines, uint32_t flags) {
    gpu_info_t gi;

    if (flags != 0) {
        sgds_set_err("reset flags must be 0");
        g_last_error = (uint32_t)(int32_t)SAYLTER_EINVAL;
        return SAYLTER_EINVAL;
    }

    /* engines = 0 表示全部引擎。骨架只声明 BLIT 属于本子系统，
     * 掩码里出现别的位说明调用方与实现已经脱节，直接拒绝比猜测安全。 */
    if (engines & ~(uint32_t)SGDS_ENGINE_BIT(SGDS_ENGINE_BLIT)) {
        sgds_set_err("unknown engine mask");
        g_last_error = (uint32_t)(int32_t)SAYLTER_EINVAL;
        return SAYLTER_EINVAL;
    }

    gpu_get_info(&gi);
    if (!gi.present) {
        sgds_set_err("no adapter");
        g_last_error = (uint32_t)(int32_t)SAYLTER_ENOENT;
        return SAYLTER_ENOENT;
    }
    if (!gi.ready) {
        sgds_set_err("backend already disabled");
        g_last_error = (uint32_t)(int32_t)SAYLTER_EIO;
        return SAYLTER_EIO;
    }

    /* 骨架阶段的复位语义：拆解后端并降级到 CPU，重建留给 2.0。
     * 之所以敢在这里拆，是因为 gpu.h 的降级路径已经验证过画面不花
     * （virtio 后端会先归还 scanout，再整屏 CPU 重画）。 */
    gpu_shutdown();
    g_resets++;
    sgds_set_err("backend torn down; rebuild deferred to 2.0");
    printk("[SGDS] reset: backend torn down, CPU rendering takes over\n");
    return 0;
}
