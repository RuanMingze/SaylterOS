/* ============================================================
 * sgds_core.c - SGDS Core（完整提交路径）
 * ------------------------------------------------------------
 * Saylter Graphics Display Subsystem 的内核核心。规格见 docs/sgds.md。
 *
 * 本文件实现的东西，按调用顺序：
 *   1. 句柄表：DEV / CTX / ALLOC / QUEUE 四类，句柄 = 类型前缀 | (索引+1)
 *   2. VidMm：系统内存当显存（identity 映射，CPU VA == GPU VA）。
 *      启动时把两块扫描面（第一块与双缓冲后台块）包装成 allocation，
 *      不归堆管、不 kfree。
 *   3. 队列：提交环 + 围栏完成环，深度取 2 的幂（64..256）。
 *   4. 异步 worker：消费提交环、写完成环、推进 completed。
 *   5. 命令流执行器：FILL_RECT / COPY_RECT / WAIT_FENCE / SIGNAL_FENCE /
 *      EVENT，逐条做边界与对齐校验，未知 opcode 整条流拒绝。
 *   6. 围栏等待：timeout 0 只查询，否则真等待（yield + 计时）。
 *   7. SCANOUT_BIND / FLIP / PRESENT：绑定校验、扫描面同步、上屏、
 *      翻转序号与耗时统计。
 *
 * 并发模型：
 *   提交侧（系统调用 / shell）与 worker 是两个任务，但当前内核只在
 *   BSP 上执行任务代码（见 vm.c 的并发边界说明），因此这里用
 *   sched_irq_save/restore 关中断保护队列索引即可；不引入自旋锁，
 *   因为 AP 上根本没有会碰 SGDS 的代码。
 * ============================================================ */

#include <stdint.h>

#include "sgds.h"
#include "gpu.h"
#include "vbe.h"
#include "mem.h"
#include "sched.h"
#include "task.h"
#include "net.h"
#include "saylter_syscall.h"

extern int printk(const char *fmt, ...);

/* ------------------------------------------------------------
 * 容量与句柄编码
 * ------------------------------------------------------------ */

#define SGDS_DEV_MAX        1u
#define SGDS_CTX_MAX        16u
#define SGDS_ALLOC_MAX      64u
#define SGDS_QUEUE_MAX      16u

#define SGDS_HANDLE_DEV_BASE    0x11000000u
#define SGDS_HANDLE_CTX_BASE    0x22000000u
#define SGDS_HANDLE_ALLOC_BASE  0x33000000u
#define SGDS_HANDLE_QUEUE_BASE  0x44000000u
#define SGDS_HANDLE_BASE_MASK   0xFF000000u
#define SGDS_HANDLE_INDEX_MASK  0x00FFFFFFu

#define SGDS_QUEUE_DEPTH_DEFAULT 64u
#define SGDS_QUEUE_DEPTH_MIN     2u
#define SGDS_QUEUE_DEPTH_MAX     256u

/* 默认对齐：扫描面必须页对齐，virtio 是按 4KB 粒度 attach 的。 */
#define SGDS_DEFAULT_ALIGN       4096u

/* worker 空转时的兜底超时。丢失唤醒不会让队列永远停摆：最多等这么久
 * 就会重扫一遍提交环。1ms 与文档约定一致，也不至于空转烧 CPU。 */
#define SGDS_WORKER_IDLE_MS      1u

/* FLIP 里等待围栏的上限。ABI 的 FLIP 没有超时字段，但无限等待会让
 * 一个死掉的队列把整个桌面卡住；超过就明确报超时。 */
#define SGDS_FLIP_WAIT_TIMEOUT_MS 1000u

/* ------------------------------------------------------------
 * 表项
 * ------------------------------------------------------------ */

struct SgdsDevice {
    uint8_t  used;
    uint32_t adapter;
    uint32_t flags;
};

struct SgdsContext {
    uint8_t  used;
    uint32_t device;
    uint32_t engine;
    uint32_t flags;
};

struct SgdsAlloc {
    uint8_t  used;
    uint8_t  scanout;      /* 带 SGDS_ALLOC_SCANOUT */
    uint8_t  cpu_write;    /* 带 SGDS_ALLOC_CPU_WRITE */
    uint8_t  cpu_read;     /* 带 SGDS_ALLOC_CPU_READ */
    uint8_t  external;     /* 扫描面等外部内存：不归堆管、不 kfree */
    int32_t  slot;         /* GPU 扫描源 slot：-1 = 不是扫描面，0/1 = 槽位 */
    uint32_t bytes;        /* 可用字节数（从对齐后地址起算） */
    uint32_t align;
    void    *raw;          /* kmalloc 原始指针（external 时为 0） */
    uint32_t cpu_va;       /* 对齐后的 CPU 地址 */
    uint32_t gpu_va;       /* identity 映射：与 cpu_va 相同 */
};

struct SgdsSubmitEnt {
    uint32_t cmdbuf;
    uint32_t off;
    uint32_t bytes;
    uint64_t fence;
};

struct SgdsDoneEnt {
    uint64_t fence;
    int32_t  status;
};

struct SgdsQueue {
    uint8_t  used;
    uint32_t context;
    uint32_t depth;
    uint32_t priority;

    uint64_t submitted;    /* 已分配的最大围栏值 */
    uint64_t completed;    /* 已完成的最大围栏值 */
    uint64_t enqueued;     /* 已写入提交环的条目数（单调） */
    uint64_t executed;     /* 已从提交环取走的条目数（单调） */
    uint64_t done_count;   /* 已完成环写入的条目数（单调） */
    uint64_t events;       /* 该队列里 EVENT 指令的累计触发次数 */

    int32_t  last_status;  /* 最近一条命令流的执行结果 */

    struct SgdsSubmitEnt *ring;   /* depth 项，动态分配 */
    struct SgdsDoneEnt   *done;   /* depth 项，动态分配 */
};

struct SgdsScanout {
    uint8_t  used;
    uint8_t  bound;
    uint32_t allocation;
    uint32_t src_x;
    uint32_t src_y;
    uint32_t src_w;
    uint32_t src_h;
    uint32_t stride;       /* 扫描面行字节数（= mode_w * 4） */
    uint32_t mode_w;
    uint32_t mode_h;
};

/* ------------------------------------------------------------
 * 全局状态
 * ------------------------------------------------------------ */

static struct SgdsDevice  g_devs[SGDS_DEV_MAX];
static struct SgdsContext g_ctxs[SGDS_CTX_MAX];
static struct SgdsAlloc   g_allocs[SGDS_ALLOC_MAX];
static struct SgdsQueue   g_queues[SGDS_QUEUE_MAX];
static struct SgdsScanout g_scanouts[1];

static uint32_t g_resets;
static uint32_t g_timeouts;
static uint32_t g_fallbacks;
static uint32_t g_last_error;
static char     g_err[64];

static uint64_t g_submits;
static uint64_t g_flips;
static uint64_t g_presents;
static uint64_t g_submit_us;
static uint64_t g_flip_us;
static uint64_t g_waits_us;
static uint64_t g_events;
static uint64_t g_flip_seq;
static uint64_t g_exhausted;

static int      g_inited;
static int      g_worker_tid = -1;
static uint32_t g_worker_attempts;

/* ------------------------------------------------------------
 * 小工具
 * ------------------------------------------------------------ */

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

static int32_t sgds_fail(int32_t code, const char *s) {
    g_last_error = (uint32_t)code;
    sgds_set_err(s);
    return code;
}

static int sgds_is_power_of_two(uint32_t v) {
    return (v != 0u) && ((v & (v - 1u)) == 0u);
}

/* ------------------------------------------------------------
 * 句柄编解码
 * ------------------------------------------------------------ */

static sgds_handle_t sgds_handle_make(uint32_t base, uint32_t index) {
    return (sgds_handle_t)(base | (index + 1u));
}

static int sgds_handle_parse(sgds_handle_t h, uint32_t base,
                             uint32_t count, uint32_t *index) {
    uint32_t n;

    if ((uint32_t)h == SGDS_HANDLE_INVALID) return 0;
    if (((uint32_t)h & SGDS_HANDLE_BASE_MASK) != base) return 0;
    n = (uint32_t)h & SGDS_HANDLE_INDEX_MASK;
    if (n == 0u || n > count) return 0;
    if (index) *index = n - 1u;
    return 1;
}

static struct SgdsDevice *sgds_dev_lookup(sgds_handle_t h) {
    uint32_t idx;

    if (!sgds_handle_parse(h, SGDS_HANDLE_DEV_BASE, SGDS_DEV_MAX, &idx)) return 0;
    if (!g_devs[idx].used) return 0;
    return &g_devs[idx];
}

static struct SgdsContext *sgds_ctx_lookup(sgds_handle_t h) {
    uint32_t idx;

    if (!sgds_handle_parse(h, SGDS_HANDLE_CTX_BASE, SGDS_CTX_MAX, &idx)) return 0;
    if (!g_ctxs[idx].used) return 0;
    return &g_ctxs[idx];
}

static struct SgdsAlloc *sgds_alloc_lookup_raw(sgds_handle_t h, uint32_t *out_idx) {
    uint32_t idx;

    if (!sgds_handle_parse(h, SGDS_HANDLE_ALLOC_BASE, SGDS_ALLOC_MAX, &idx)) return 0;
    if (!g_allocs[idx].used) return 0;
    if (out_idx) *out_idx = idx;
    return &g_allocs[idx];
}

static struct SgdsAlloc *sgds_alloc_lookup(sgds_handle_t h) {
    return sgds_alloc_lookup_raw(h, 0);
}

static struct SgdsQueue *sgds_queue_lookup(sgds_handle_t h) {
    uint32_t idx;

    if (!sgds_handle_parse(h, SGDS_HANDLE_QUEUE_BASE, SGDS_QUEUE_MAX, &idx)) return 0;
    if (!g_queues[idx].used) return 0;
    return &g_queues[idx];
}

static uint32_t sgds_count_used(int kind) {
    uint32_t n = 0;

    if (kind == 0) {
        for (uint32_t i = 0; i < SGDS_CTX_MAX; i++) if (g_ctxs[i].used) n++;
    } else if (kind == 1) {
        for (uint32_t i = 0; i < SGDS_ALLOC_MAX; i++) if (g_allocs[i].used) n++;
    } else {
        for (uint32_t i = 0; i < SGDS_QUEUE_MAX; i++) if (g_queues[i].used) n++;
    }
    return n;
}

/* ------------------------------------------------------------
 * 状态机（后端口径）
 * ------------------------------------------------------------ */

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

/* BLIT 引擎的可提交性由"有没有扫描面"决定：命令流执行器是 CPU 实现，
 * 没有 GPU 也能跑，但没有 VBE 帧缓冲就没有任何意义。
 * RENDER / COMPUTE / VIDEO 在 1.0 不声明（绑定时必须失败）。 */
uint32_t sgds_engine_mask(void) {
    if (!vbe_is_enabled()) return 0u;
    return SGDS_ENGINE_BIT(SGDS_ENGINE_BLIT);
}

int sgds_ready(void) {
    return (g_inited && sgds_engine_mask() != 0u) ? 1 : 0;
}

/* ------------------------------------------------------------
 * VidMm
 * ------------------------------------------------------------ */

/* 把一块外部物理区（扫描面）包装成 allocation。
 * 不归堆管：external = 1，free 时只清表项。
 * slot 是该物理区对应的 GPU 扫描源槽位（-1 表示后端不支持翻页）。 */
static void sgds_wrap_external(uint32_t table_slot, uint32_t phys,
                               uint32_t bytes, int32_t slot) {
    struct SgdsAlloc *a;

    if (table_slot >= SGDS_ALLOC_MAX || phys == 0u || bytes == 0u) return;

    a = &g_allocs[table_slot];
    sgds_zero(a, (uint32_t)sizeof(*a));
    a->used = 1;
    a->scanout = 1;
    a->cpu_write = 1;
    a->cpu_read = 1;
    a->external = 1;
    a->slot = slot;
    a->bytes = bytes;
    a->align = SGDS_DEFAULT_ALIGN;
    a->raw = 0;
    a->cpu_va = phys;
    a->gpu_va = phys;
}

int32_t sgds_alloc(struct sgds_alloc_desc *req) {
    uint32_t align;
    uint32_t slot;
    uint32_t addr;
    void *raw;
    struct SgdsAlloc *a;

    if (!req) return sgds_fail(SAYLTER_EINVAL, "null alloc request");
    if (req->size < (uint32_t)sizeof(*req)) {
        return sgds_fail(SAYLTER_EINVAL, "alloc desc size too small");
    }
    if (!sgds_dev_lookup(req->device)) {
        return sgds_fail(SAYLTER_EINVAL, "bad device handle");
    }
    if (req->kind != (uint32_t)SGDS_ALLOC_SYSTEM) {
        /* 1.0 没有本地显存：如实拒绝，不假装分配成功再返回一块系统内存。 */
        if (req->kind == (uint32_t)SGDS_ALLOC_LOCAL) {
            return sgds_fail(SAYLTER_ENOSPC, "no local video memory");
        }
        return sgds_fail(SAYLTER_EINVAL, "unknown alloc kind");
    }
    if (req->bytes == 0u) {
        return sgds_fail(SAYLTER_EINVAL, "alloc bytes is zero");
    }
    if (req->bytes > (64u * 1024u * 1024u)) {
        return sgds_fail(SAYLTER_EINVAL, "alloc too large");
    }

    align = req->align;
    if (align == 0u) align = SGDS_DEFAULT_ALIGN;
    if (!sgds_is_power_of_two(align) || align < 16u) {
        return sgds_fail(SAYLTER_EINVAL, "align must be power of two >= 16");
    }
    if (align > (1024u * 1024u)) {
        return sgds_fail(SAYLTER_EINVAL, "align larger than 1 MB");
    }
    if ((req->flags & SGDS_ALLOC_SCANOUT) && align < SGDS_DEFAULT_ALIGN) {
        return sgds_fail(SAYLTER_EINVAL, "scanout alloc must be page aligned");
    }

    for (slot = 0; slot < SGDS_ALLOC_MAX; slot++) {
        if (!g_allocs[slot].used) break;
    }
    if (slot >= SGDS_ALLOC_MAX) {
        return sgds_fail(SAYLTER_ENOSPC, "allocation table full");
    }

    /* 多要 align 字节用于向上取整：堆块本身不保证对齐。 */
    raw = kmalloc_tag(req->bytes + align, "sgds-alloc");
    if (!raw) {
        return sgds_fail(SAYLTER_ENOSPC, "out of system memory");
    }
    addr = (uint32_t)(uintptr_t)raw;
    addr = (addr + (align - 1u)) & ~(align - 1u);

    if ((req->flags & SGDS_ALLOC_SCANOUT) &&
        (addr & (SGDS_DEFAULT_ALIGN - 1u)) != 0u) {
        kfree(raw);
        return sgds_fail(SAYLTER_EINVAL, "scanout address not page aligned");
    }

    a = &g_allocs[slot];
    sgds_zero(a, (uint32_t)sizeof(*a));
    a->used = 1;
    a->scanout = (req->flags & SGDS_ALLOC_SCANOUT) ? 1 : 0;
    a->cpu_write = 1;
    /* 系统内存走 identity 映射，CPU 天然可读；CPU_READ 只是调用方
     * 声明意图，不改变映射方式。 */
    a->cpu_read = 1;
    a->external = 0;
    a->slot = -1;
    a->bytes = req->bytes;
    a->align = align;
    a->raw = raw;
    a->cpu_va = addr;
    a->gpu_va = addr;

    g_exhausted += req->bytes;

    req->out_handle = sgds_handle_make(SGDS_HANDLE_ALLOC_BASE, slot);
    req->out_gpu_va = a->gpu_va;
    req->out_cpu_va = a->cpu_va;
    return 0;
}

/* 有没有未执行的提交还引用这块内存。释放前必须查：提交环里存的是
 * 句柄，句柄失效后再执行会解引用到别人的缓冲。 */
static int sgds_alloc_in_flight(sgds_handle_t handle) {
    for (uint32_t qi = 0; qi < SGDS_QUEUE_MAX; qi++) {
        struct SgdsQueue *q = &g_queues[qi];

        if (!q->used || !q->ring) continue;
        if (q->executed >= q->enqueued) continue;
        for (uint64_t s = q->executed; s < q->enqueued; s++) {
            if (q->ring[(uint32_t)(s % q->depth)].cmdbuf == (uint32_t)handle) {
                return 1;
            }
        }
    }
    return 0;
}

int32_t sgds_free(sgds_handle_t alloc) {
    struct SgdsAlloc *a = sgds_alloc_lookup(alloc);

    if (!a) return sgds_fail(SAYLTER_EINVAL, "bad allocation handle");
    if (a->external) {
        return sgds_fail(SAYLTER_EPERM, "external scanout buffer cannot be freed");
    }
    if (sgds_alloc_in_flight(alloc)) {
        return sgds_fail(SAYLTER_EBUSY, "allocation still referenced by a submit");
    }

    if (a->raw) kfree(a->raw);
    if (g_exhausted >= a->bytes) g_exhausted -= a->bytes;
    else g_exhausted = 0;
    sgds_zero(a, (uint32_t)sizeof(*a));
    return 0;
}

/* ------------------------------------------------------------
 * 设备与上下文
 * ------------------------------------------------------------ */

int32_t sgds_device_open(struct sgds_device_open *req) {
    uint32_t i;

    if (!req) return sgds_fail(SAYLTER_EINVAL, "null device request");
    if (req->size < (uint32_t)sizeof(*req)) {
        return sgds_fail(SAYLTER_EINVAL, "device desc size too small");
    }
    if (req->flags != 0u) {
        return sgds_fail(SAYLTER_EINVAL, "device flags must be zero");
    }
    if (!vbe_is_enabled()) {
        return sgds_fail(SAYLTER_ENOENT, "no display adapter");
    }
    if (req->adapter_index != 0u) {
        return sgds_fail(SAYLTER_ENOENT, "only adapter 0 exists");
    }

    /* 打开是幂等的：单适配器场景下重复打开返回同一个句柄，
     * 不会因为句柄表只有一格而让第二个调用者永久失败。 */
    for (i = 0; i < SGDS_DEV_MAX; i++) {
        if (g_devs[i].used && g_devs[i].adapter == req->adapter_index) {
            req->out_handle = sgds_handle_make(SGDS_HANDLE_DEV_BASE, i);
            return 0;
        }
    }
    for (i = 0; i < SGDS_DEV_MAX; i++) {
        if (!g_devs[i].used) break;
    }
    if (i >= SGDS_DEV_MAX) {
        return sgds_fail(SAYLTER_ENOSPC, "device table full");
    }

    sgds_zero(&g_devs[i], (uint32_t)sizeof(g_devs[i]));
    g_devs[i].used = 1;
    g_devs[i].adapter = req->adapter_index;
    g_devs[i].flags = 0;
    req->out_handle = sgds_handle_make(SGDS_HANDLE_DEV_BASE, i);
    return 0;
}

int32_t sgds_device_close(sgds_handle_t device) {
    struct SgdsDevice *d = sgds_dev_lookup(device);
    struct SgdsContext *ctx;

    if (!d) return sgds_fail(SAYLTER_EINVAL, "bad device handle");

    /* 还有上下文挂在设备上时拒绝关闭：否则那些上下文会引用一个
     * 已失效的 device 句柄，下一次 ALLOC/QUEUE_CREATE 才报错，
     * 现场已经离原因很远了。 */
    for (uint32_t i = 0; i < SGDS_CTX_MAX; i++) {
        ctx = &g_ctxs[i];
        if (!ctx->used) continue;
        if (ctx->device == (uint32_t)device) {
            return sgds_fail(SAYLTER_EBUSY, "contexts still attached to device");
        }
    }
    sgds_zero(d, (uint32_t)sizeof(*d));
    return 0;
}

int32_t sgds_context_create(struct sgds_context_desc *req) {
    struct SgdsContext *c;
    uint32_t i;

    if (!req) return sgds_fail(SAYLTER_EINVAL, "null context request");
    if (req->size < (uint32_t)sizeof(*req)) {
        return sgds_fail(SAYLTER_EINVAL, "context desc size too small");
    }
    if (!sgds_dev_lookup(req->device)) {
        return sgds_fail(SAYLTER_EINVAL, "bad device handle");
    }
    if (req->engine >= (uint32_t)SGDS_ENGINE_COUNT) {
        return sgds_fail(SAYLTER_EINVAL, "unknown engine");
    }
    /* 1.0 只实现 BLIT：别的引擎必须明确失败，不能返回成功再让提交
     * 路径去猜该走哪条通道。 */
    if (req->engine != (uint32_t)SGDS_ENGINE_BLIT) {
        return sgds_fail(SAYLTER_EIO, "engine not implemented in ABI 1.0");
    }
    if (!(sgds_engine_mask() & SGDS_ENGINE_BIT(req->engine))) {
        return sgds_fail(SAYLTER_EIO, "engine not available");
    }
    if (req->flags & ~(uint32_t)SGDS_CTX_LOW_LATENCY) {
        return sgds_fail(SAYLTER_EINVAL, "unknown context flags");
    }

    for (i = 0; i < SGDS_CTX_MAX; i++) {
        if (!g_ctxs[i].used) break;
    }
    if (i >= SGDS_CTX_MAX) {
        return sgds_fail(SAYLTER_ENOSPC, "context table full");
    }

    c = &g_ctxs[i];
    sgds_zero(c, (uint32_t)sizeof(*c));
    c->used = 1;
    c->device = req->device;
    c->engine = req->engine;
    c->flags = req->flags;
    req->out_handle = sgds_handle_make(SGDS_HANDLE_CTX_BASE, i);
    return 0;
}

int32_t sgds_context_destroy(sgds_handle_t context) {
    struct SgdsContext *c = sgds_ctx_lookup(context);

    if (!c) return sgds_fail(SAYLTER_EINVAL, "bad context handle");
    for (uint32_t i = 0; i < SGDS_QUEUE_MAX; i++) {
        if (g_queues[i].used && g_queues[i].context == (uint32_t)context) {
            return sgds_fail(SAYLTER_EBUSY, "queues still attached to context");
        }
    }
    sgds_zero(c, (uint32_t)sizeof(*c));
    return 0;
}

/* ------------------------------------------------------------
 * 命令流执行器
 * ------------------------------------------------------------ */

static int32_t sgds_exec_fill(const struct sgds_cmd_fill_rect *cmd,
                              uint32_t cmd_size) {
    struct SgdsAlloc *dst;
    uint32_t stride;
    uint64_t row_bytes;
    uint64_t end;
    uint8_t *base;
    uint32_t *line;

    if (cmd_size != (uint32_t)sizeof(*cmd)) {
        return sgds_fail(SAYLTER_EINVAL, "fill_rect size mismatch");
    }
    dst = sgds_alloc_lookup(cmd->dst);
    if (!dst) return sgds_fail(SAYLTER_EINVAL, "fill_rect bad dst handle");
    if (!dst->cpu_write) {
        return sgds_fail(SAYLTER_EACCES, "fill_rect dst not CPU writable");
    }
    if (cmd->w == 0u || cmd->h == 0u) {
        /* 空矩形是合法的裁剪结果，不算错误。 */
        return 0;
    }
    if (cmd->w > SGDS_MAX_RECT_DIM || cmd->h > SGDS_MAX_RECT_DIM) {
        return sgds_fail(SAYLTER_EINVAL, "fill_rect dimension too large");
    }
    if (cmd->stride < cmd->w * 4u) {
        return sgds_fail(SAYLTER_EINVAL, "fill_rect stride smaller than width");
    }

    row_bytes = (uint64_t)cmd->w * 4u;
    end = (uint64_t)cmd->dst_off + (uint64_t)cmd->y * cmd->stride +
          (uint64_t)cmd->x * 4u + row_bytes;
    if (end > (uint64_t)dst->bytes) {
        return sgds_fail(SAYLTER_EINVAL, "fill_rect writes out of bounds");
    }

    base = (uint8_t *)(uintptr_t)dst->cpu_va;
    for (uint32_t row = 0; row < cmd->h; row++) {
        uint64_t off = (uint64_t)cmd->dst_off +
                       (uint64_t)(cmd->y + row) * cmd->stride +
                       (uint64_t)cmd->x * 4u;

        line = (uint32_t *)(void *)(base + off);
        for (uint32_t i = 0; i < cmd->w; i++) line[i] = cmd->color;
    }
    return 0;
}

static int32_t sgds_exec_copy(const struct sgds_cmd_copy_rect *cmd,
                              uint32_t cmd_size) {
    struct SgdsAlloc *src;
    struct SgdsAlloc *dst;
    uint64_t row_bytes;
    uint64_t src_end;
    uint64_t dst_end;
    uint8_t *src_base;
    uint8_t *dst_base;

    if (cmd_size != (uint32_t)sizeof(*cmd)) {
        return sgds_fail(SAYLTER_EINVAL, "copy_rect size mismatch");
    }
    src = sgds_alloc_lookup(cmd->src);
    if (!src) return sgds_fail(SAYLTER_EINVAL, "copy_rect bad src handle");
    dst = sgds_alloc_lookup(cmd->dst);
    if (!dst) return sgds_fail(SAYLTER_EINVAL, "copy_rect bad dst handle");
    if (!src->cpu_read) {
        return sgds_fail(SAYLTER_EACCES, "copy_rect src not CPU readable");
    }
    if (!dst->cpu_write) {
        return sgds_fail(SAYLTER_EACCES, "copy_rect dst not CPU writable");
    }
    if (cmd->w == 0u || cmd->h == 0u) {
        return 0;
    }
    if (cmd->w > SGDS_MAX_RECT_DIM || cmd->h > SGDS_MAX_RECT_DIM) {
        return sgds_fail(SAYLTER_EINVAL, "copy_rect dimension too large");
    }
    if (cmd->src_stride < cmd->w * 4u) {
        return sgds_fail(SAYLTER_EINVAL, "copy_rect src stride too small");
    }
    if (cmd->dst_stride < cmd->w * 4u) {
        return sgds_fail(SAYLTER_EINVAL, "copy_rect dst stride too small");
    }

    row_bytes = (uint64_t)cmd->w * 4u;
    src_end = (uint64_t)cmd->src_off + (uint64_t)cmd->y * cmd->src_stride +
              (uint64_t)cmd->x * 4u + row_bytes;
    dst_end = (uint64_t)cmd->dst_off + (uint64_t)cmd->y * cmd->dst_stride +
              (uint64_t)cmd->x * 4u + row_bytes;
    if (src_end > (uint64_t)src->bytes) {
        return sgds_fail(SAYLTER_EINVAL, "copy_rect reads out of bounds");
    }
    if (dst_end > (uint64_t)dst->bytes) {
        return sgds_fail(SAYLTER_EINVAL, "copy_rect writes out of bounds");
    }

    src_base = (uint8_t *)(uintptr_t)src->cpu_va;
    dst_base = (uint8_t *)(uintptr_t)dst->cpu_va;
    for (uint32_t row = 0; row < cmd->h; row++) {
        uint8_t *s = src_base + (uint64_t)cmd->src_off +
                     (uint64_t)(cmd->y + row) * cmd->src_stride +
                     (uint64_t)cmd->x * 4u;
        uint8_t *d = dst_base + (uint64_t)cmd->dst_off +
                     (uint64_t)(cmd->y + row) * cmd->dst_stride +
                     (uint64_t)cmd->x * 4u;
        uint32_t n = (uint32_t)row_bytes;

        /* 允许源与目标重叠（同一块缓冲内搬移窗口），所以逐字节
         * 按方向拷贝，不用 memcpy 的前向假设。 */
        if (d <= s) {
            for (uint32_t i = 0; i < n; i++) d[i] = s[i];
        } else if (d > s) {
            for (uint32_t i = n; i > 0u; i--) d[i - 1u] = s[i - 1u];
        }
    }
    return 0;
}

static int32_t sgds_exec_stream(struct SgdsQueue *q, uint32_t cmdbuf,
                                uint32_t off, uint32_t bytes) {
    struct SgdsAlloc *buf;
    const uint8_t *base;
    uint32_t pos;

    buf = sgds_alloc_lookup(cmdbuf);
    if (!buf) return sgds_fail(SAYLTER_EINVAL, "cmd buffer freed before execution");
    if (!buf->cpu_read) {
        return sgds_fail(SAYLTER_EACCES, "cmd buffer not CPU readable");
    }

    /* 清掉上一次的错误文案：失败时下面的具体原因才有意义，
     * 否则诊断输出会一直挂着一条早已无关的旧消息。 */
    g_err[0] = '\0';

    base = (const uint8_t *)(uintptr_t)(buf->cpu_va + off);
    pos = 0;
    while (pos < bytes) {
        const struct sgds_cmd_hdr *hdr;
        uint32_t size;
        int32_t st;

        if (bytes - pos < 8u) {
            return sgds_fail(SAYLTER_EINVAL, "truncated command header");
        }
        hdr = (const struct sgds_cmd_hdr *)(const void *)(base + pos);
        size = hdr->size;
        if (size < 8u || (size & 7u) != 0u) {
            return sgds_fail(SAYLTER_EINVAL, "command size not 8-byte aligned");
        }
        if (size > bytes - pos) {
            return sgds_fail(SAYLTER_EINVAL, "command overruns stream");
        }

        switch (hdr->opcode) {
            case SGDS_OP_NOP:
                if (size != 8u) {
                    return sgds_fail(SAYLTER_EINVAL, "nop size mismatch");
                }
                st = 0;
                break;

            case SGDS_OP_FILL_RECT:
                st = sgds_exec_fill((const struct sgds_cmd_fill_rect *)(const void *)hdr,
                                    size);
                break;

            case SGDS_OP_COPY_RECT:
                st = sgds_exec_copy((const struct sgds_cmd_copy_rect *)(const void *)hdr,
                                    size);
                break;

            case SGDS_OP_WAIT_FENCE: {
                const struct sgds_cmd_wait_fence *w =
                    (const struct sgds_cmd_wait_fence *)(const void *)hdr;
                struct SgdsQueue *target;

                if (size != (uint32_t)sizeof(*w)) {
                    return sgds_fail(SAYLTER_EINVAL, "wait_fence size mismatch");
                }
                if (w->pad != 0u) {
                    return sgds_fail(SAYLTER_EINVAL, "wait_fence pad must be zero");
                }
                target = sgds_queue_lookup(w->queue);
                if (!target) {
                    return sgds_fail(SAYLTER_EINVAL, "wait_fence bad queue handle");
                }
                /* 执行器里不许无限阻塞：等待"尚未提交"的围栏属于提交侧
                 * 的责任，执行器只判断当前是否已经满足。 */
                if (target->completed < w->fence) {
                    return sgds_fail(SAYLTER_ETIMEDOUT,
                                     "wait_fence target not completed");
                }
                st = 0;
                break;
            }

            case SGDS_OP_SIGNAL_FENCE: {
                const struct sgds_cmd_signal_fence *s =
                    (const struct sgds_cmd_signal_fence *)(const void *)hdr;

                if (size != (uint32_t)sizeof(*s)) {
                    return sgds_fail(SAYLTER_EINVAL, "signal_fence size mismatch");
                }
                if (q->completed < s->value) q->completed = s->value;
                st = 0;
                break;
            }

            case SGDS_OP_EVENT: {
                const struct sgds_cmd_event *e =
                    (const struct sgds_cmd_event *)(const void *)hdr;

                if (size != (uint32_t)sizeof(*e)) {
                    return sgds_fail(SAYLTER_EINVAL, "event size mismatch");
                }
                if (e->pad != 0u) {
                    return sgds_fail(SAYLTER_EINVAL, "event pad must be zero");
                }
                q->events++;
                g_events++;
                st = 0;
                break;
            }

            default:
                /* 未知 opcode 必须整条流拒绝：跳过它等于静默丢命令，
                 * 上层会以为画面已经更新。 */
                return sgds_fail(SAYLTER_EINVAL, "unknown command opcode");
        }

        if (st != 0) return st;
        pos += size;
    }
    return 0;
}

/* ------------------------------------------------------------
 * worker 与队列推进
 * ------------------------------------------------------------ */

static int sgds_drain_queues(void) {
    int did = 0;
    uint32_t burst = 0;

    for (uint32_t qi = 0; qi < SGDS_QUEUE_MAX; qi++) {
        struct SgdsQueue *q = &g_queues[qi];

        for (;;) {
            struct SgdsSubmitEnt ent;
            uint64_t flags;
            int have = 0;
            uint32_t t0;
            int32_t st;

            flags = sched_irq_save();
            if (q->used && q->ring && q->executed < q->enqueued) {
                ent = q->ring[(uint32_t)(q->executed % q->depth)];
                q->executed++;
                have = 1;
            }
            sched_irq_restore(flags);
            if (!have) break;

            t0 = net_now_us();
            st = sgds_exec_stream(q, ent.cmdbuf, ent.off, ent.bytes);

            flags = sched_irq_save();
            q->done[(uint32_t)(q->done_count % q->depth)].fence = ent.fence;
            q->done[(uint32_t)(q->done_count % q->depth)].status = st;
            q->done_count++;
            q->last_status = st;
            if (q->completed < ent.fence) q->completed = ent.fence;
            g_submit_us += (uint64_t)(net_now_us() - t0);
            sched_irq_restore(flags);

            if (st < 0) {
                /* 保留执行器给出的具体原因，不再覆盖成一句通用文案：
                 * "command stream failed" 这种输出对定位毫无帮助。 */
                g_last_error = (uint32_t)st;
                printk("[SGDS] queue %u fence %u failed: status=%d (%s)\n",
                       (unsigned)qi, (unsigned)(uint32_t)ent.fence, (int)st,
                       g_err[0] ? g_err : "no detail");
            }

            did = 1;

            /* 每执行 8 条让出一次：命令流是 CPU 密集型的，独占下去
             * 会让提交侧拿不到时间片，围栏等待者只能干等到超时。 */
            burst++;
            if ((burst & 7u) == 0u) task_yield();
        }
    }
    return did;
}

static void sgds_worker(void) {
    for (;;) {
        int did = sgds_drain_queues();

        if (!did) {
            sched_block(SCHED_WAIT_EVENT, SGDS_WORKER_IDLE_MS);
        }
    }
}

/* 拉起 worker。启动期任务系统可能还没就绪，所以这里允许失败：
 * submit 会在没有 worker 时自己同步执行，功能不受影响，只是少了异步。 */
static void sgds_worker_ensure(void) {
    if (g_worker_tid >= 0) return;
    if (g_worker_attempts >= 4u) return;

    g_worker_attempts++;
    g_worker_tid = task_spawn("sgds-q", sgds_worker, TASK_QUOTA_DEFAULT);
    if (g_worker_tid >= 0) {
        printk("[SGDS] worker task %d started\n", g_worker_tid);
    }
}

/* ------------------------------------------------------------
 * 队列
 * ------------------------------------------------------------ */

static uint32_t sgds_queue_depth(uint32_t requested) {
    uint32_t depth = requested;

    if (depth == 0u) depth = SGDS_QUEUE_DEPTH_DEFAULT;
    if (depth < SGDS_QUEUE_DEPTH_MIN) depth = SGDS_QUEUE_DEPTH_MIN;
    if (depth > SGDS_QUEUE_DEPTH_MAX) depth = SGDS_QUEUE_DEPTH_MAX;

    /* 向下取到 2 的幂：索引用 & (depth-1) 的前提。 */
    while ((depth & (depth - 1u)) != 0u) depth &= depth - 1u;
    if (depth < SGDS_QUEUE_DEPTH_MIN) depth = SGDS_QUEUE_DEPTH_MIN;
    return depth;
}

int32_t sgds_queue_create(struct sgds_queue_desc *req) {
    struct SgdsQueue *q;
    uint32_t depth;
    uint32_t slot;
    struct SgdsSubmitEnt *ring;
    struct SgdsDoneEnt *done;

    if (!req) return sgds_fail(SAYLTER_EINVAL, "null queue request");
    if (req->size < (uint32_t)sizeof(*req)) {
        return sgds_fail(SAYLTER_EINVAL, "queue desc size too small");
    }
    if (!sgds_ctx_lookup(req->context)) {
        return sgds_fail(SAYLTER_EINVAL, "bad context handle");
    }
    if (req->priority > 3u) {
        return sgds_fail(SAYLTER_EINVAL, "priority must be 0..3");
    }

    for (slot = 0; slot < SGDS_QUEUE_MAX; slot++) {
        if (!g_queues[slot].used) break;
    }
    if (slot >= SGDS_QUEUE_MAX) {
        return sgds_fail(SAYLTER_ENOSPC, "queue table full");
    }

    depth = sgds_queue_depth(req->depth);
    ring = (struct SgdsSubmitEnt *)kmalloc_tag(
        depth * (uint32_t)sizeof(struct SgdsSubmitEnt), "sgds-ring");
    done = (struct SgdsDoneEnt *)kmalloc_tag(
        depth * (uint32_t)sizeof(struct SgdsDoneEnt), "sgds-done");
    if (!ring || !done) {
        if (ring) kfree(ring);
        if (done) kfree(done);
        return sgds_fail(SAYLTER_ENOSPC, "out of memory for queue rings");
    }
    sgds_zero(ring, depth * (uint32_t)sizeof(struct SgdsSubmitEnt));
    sgds_zero(done, depth * (uint32_t)sizeof(struct SgdsDoneEnt));

    q = &g_queues[slot];
    sgds_zero(q, (uint32_t)sizeof(*q));
    q->used = 1;
    q->context = req->context;
    q->depth = depth;
    q->priority = req->priority;
    q->last_status = 0;
    q->ring = ring;
    q->done = done;

    req->out_handle = sgds_handle_make(SGDS_HANDLE_QUEUE_BASE, slot);
    req->out_depth = depth;
    sgds_worker_ensure();
    return 0;
}

int32_t sgds_queue_destroy(sgds_handle_t queue) {
    struct SgdsQueue *q = sgds_queue_lookup(queue);

    if (!q) return sgds_fail(SAYLTER_EINVAL, "bad queue handle");

    /* 先把已经提交的工作跑完，再销毁：直接丢弃会让调用方等一个
     * 永远不会完成的围栏。 */
    if (q->executed < q->enqueued) {
        (void)sgds_drain_queues();
    }

    if (q->ring) kfree(q->ring);
    if (q->done) kfree(q->done);
    sgds_zero(q, (uint32_t)sizeof(*q));
    return 0;
}

int32_t sgds_submit(struct sgds_submit *req) {
    struct SgdsQueue *q;
    struct SgdsAlloc *buf;
    uint64_t end;
    uint64_t flags;
    uint64_t fence;
    uint32_t slot;

    if (!req) return sgds_fail(SAYLTER_EINVAL, "null submit request");
    if (req->size < (uint32_t)sizeof(*req)) {
        return sgds_fail(SAYLTER_EINVAL, "submit desc size too small");
    }
    q = sgds_queue_lookup(req->queue);
    if (!q) return sgds_fail(SAYLTER_EINVAL, "bad queue handle");
    buf = sgds_alloc_lookup(req->cmdbuf);
    if (!buf) return sgds_fail(SAYLTER_EINVAL, "bad command buffer handle");
    if (req->cmd_bytes == 0u) {
        return sgds_fail(SAYLTER_EINVAL, "empty command stream");
    }
    if ((req->cmd_bytes & 7u) != 0u) {
        return sgds_fail(SAYLTER_EINVAL, "command stream not 8-byte aligned");
    }
    if (req->cmd_bytes > SGDS_CMDBUF_MAX_BYTES) {
        return sgds_fail(SAYLTER_EINVAL, "command stream too large");
    }
    end = (uint64_t)req->cmd_offset + (uint64_t)req->cmd_bytes;
    if (end > (uint64_t)buf->bytes) {
        return sgds_fail(SAYLTER_EINVAL, "command stream out of allocation");
    }

    flags = sched_irq_save();
    if (q->enqueued - q->executed >= (uint64_t)q->depth) {
        sched_irq_restore(flags);
        return sgds_fail(SAYLTER_EBUSY, "submit ring full");
    }
    fence = ++q->submitted;
    slot = (uint32_t)(q->enqueued % q->depth);
    q->ring[slot].cmdbuf = req->cmdbuf;
    q->ring[slot].off = req->cmd_offset;
    q->ring[slot].bytes = req->cmd_bytes;
    q->ring[slot].fence = fence;
    q->enqueued++;
    g_submits++;
    sched_irq_restore(flags);

    req->fence_out = (uint32_t)fence;
    req->fence_out64 = fence;

    /* 异步优先：唤醒 worker 后立刻返回围栏值。worker 不存在时在
     * 调用上下文同步执行，保证围栏一定会有进展。 */
    if (g_worker_tid >= 0) {
        sched_wake(g_worker_tid);
    } else {
        sgds_worker_ensure();
        if (g_worker_tid < 0) {
            (void)sgds_drain_queues();
        } else {
            sched_wake(g_worker_tid);
        }
    }
    return 0;
}

/* ------------------------------------------------------------
 * 围栏
 * ------------------------------------------------------------ */

static uint64_t sgds_queue_completed(sgds_handle_t queue) {
    struct SgdsQueue *q = sgds_queue_lookup(queue);
    uint64_t v;
    uint64_t flags;

    if (!q) return 0;
    flags = sched_irq_save();
    v = q->completed;
    sched_irq_restore(flags);
    return v;
}

/* 内部等待：返回 0 = 已满足，SAYLTER_ETIMEDOUT = 超时。 */
static int32_t sgds_wait_value(struct SgdsQueue *q, uint64_t fence,
                               uint32_t timeout_ms) {
    uint32_t start;
    uint64_t elapsed;

    start = net_now_us();
    for (;;) {
        uint64_t flags = sched_irq_save();
        uint64_t done = q->completed;
        sched_irq_restore(flags);

        if (done >= fence) {
            g_waits_us += (uint64_t)(net_now_us() - start);
            return 0;
        }

        elapsed = (uint64_t)(net_now_us() - start);
        if (elapsed >= (uint64_t)timeout_ms * 1000ull) {
            g_waits_us += elapsed;
            g_timeouts++;
            return sgds_fail(SAYLTER_ETIMEDOUT, "fence wait timed out");
        }

        /* 让 worker 有机会跑。这里不能用 sched_block：等待方可能
         * 就是 worker 自己（destroy 时的 drain），阻塞会死锁。 */
        task_yield();
    }
}

int32_t sgds_fence_wait(struct sgds_fence_wait *req) {
    struct SgdsQueue *q;
    uint64_t flags;
    uint64_t done;

    if (!req) return sgds_fail(SAYLTER_EINVAL, "null fence request");
    if (req->size < (uint32_t)sizeof(*req)) {
        return sgds_fail(SAYLTER_EINVAL, "fence desc size too small");
    }
    if (req->pad != 0u) {
        return sgds_fail(SAYLTER_EINVAL, "fence pad must be zero");
    }
    q = sgds_queue_lookup(req->queue);
    if (!q) return sgds_fail(SAYLTER_EINVAL, "bad queue handle");

    if (req->timeout_ms == 0u) {
        req->completed_out = sgds_queue_completed(req->queue);
        return 0;
    }

    (void)sgds_wait_value(q, req->fence, req->timeout_ms);

    flags = sched_irq_save();
    done = q->completed;
    sched_irq_restore(flags);
    req->completed_out = done;

    if (done < req->fence) return SAYLTER_ETIMEDOUT;
    return 0;
}

/* ------------------------------------------------------------
 * 扫描输出
 * ------------------------------------------------------------ */

int32_t sgds_scanout_bind(struct sgds_scanout_bind *req) {
    struct SgdsAlloc *a;
    struct SgdsScanout *s;
    uint64_t need;

    if (!req) return sgds_fail(SAYLTER_EINVAL, "null scanout bind request");
    if (req->size < (uint32_t)sizeof(*req)) {
        return sgds_fail(SAYLTER_EINVAL, "scanout bind desc size too small");
    }
    if (req->scanout_id != 0u) {
        return sgds_fail(SAYLTER_EINVAL, "only scanout 0 exists");
    }
    if (req->format != 0u) {
        return sgds_fail(SAYLTER_EINVAL, "only B8G8R8A8 is supported");
    }
    if (req->flags != 0u) {
        return sgds_fail(SAYLTER_EINVAL, "scanout flags must be zero");
    }
    if (!vbe_is_enabled()) {
        return sgds_fail(SAYLTER_EIO, "no framebuffer");
    }
    a = sgds_alloc_lookup(req->allocation);
    if (!a) return sgds_fail(SAYLTER_EINVAL, "bad scanout allocation handle");
    if (!a->scanout) {
        return sgds_fail(SAYLTER_EINVAL, "allocation is not SGDS_ALLOC_SCANOUT");
    }

    /* 1.0 不改模式：请求的模式必须与当前 VBE 模式一致。假装设置成功
     * 会让调用方按错误的分辨率排版。 */
    if (req->mode_w != (uint32_t)vbe_current.width ||
        req->mode_h != (uint32_t)vbe_current.height) {
        return sgds_fail(SAYLTER_EINVAL, "mode change is not supported in 1.0");
    }
    /* 带行填充的扫描面在这里没有 stride 字段可表达，明确拒绝而不是
     * 猜一个宽度。 */
    if ((uint32_t)vbe_current.pitch != req->mode_w * 4u) {
        return sgds_fail(SAYLTER_EINVAL, "padded scanout pitch is not supported");
    }
    if (req->src_w == 0u || req->src_h == 0u) {
        return sgds_fail(SAYLTER_EINVAL, "scanout source rect is empty");
    }
    if (req->src_x + req->src_w > req->mode_w ||
        req->src_y + req->src_h > req->mode_h) {
        return sgds_fail(SAYLTER_EINVAL, "scanout source rect outside mode");
    }

    need = (uint64_t)req->mode_w * (uint64_t)req->mode_h * 4ull;
    if ((uint64_t)a->bytes < need) {
        return sgds_fail(SAYLTER_EINVAL, "allocation smaller than one frame");
    }

    s = &g_scanouts[0];
    s->used = 1;
    s->bound = 1;
    s->allocation = req->allocation;
    s->src_x = req->src_x;
    s->src_y = req->src_y;
    s->src_w = req->src_w;
    s->src_h = req->src_h;
    s->stride = req->mode_w * 4u;
    s->mode_w = req->mode_w;
    s->mode_h = req->mode_h;
    return 0;
}

int32_t sgds_flip(struct sgds_flip *req) {
    struct SgdsScanout *s;
    struct SgdsAlloc *a;
    uint32_t scan_phys;
    uint32_t scan_stride;
    uint32_t start;
    uint8_t *src_base;
    uint8_t *dst_base;

    if (!req) return sgds_fail(SAYLTER_EINVAL, "null flip request");
    if (req->size < (uint32_t)sizeof(*req)) {
        return sgds_fail(SAYLTER_EINVAL, "flip desc size too small");
    }
    if (req->scanout_id != 0u) {
        return sgds_fail(SAYLTER_EINVAL, "only scanout 0 exists");
    }
    if (req->pad != 0u) {
        return sgds_fail(SAYLTER_EINVAL, "flip pad must be zero");
    }
    if (!vbe_is_enabled()) {
        return sgds_fail(SAYLTER_EIO, "no framebuffer");
    }

    s = &g_scanouts[0];
    if (!s->used || !s->bound) {
        return sgds_fail(SAYLTER_EINVAL, "scanout 0 is not bound");
    }
    if (req->allocation != s->allocation) {
        return sgds_fail(SAYLTER_EINVAL, "allocation is not the bound scanout");
    }
    a = sgds_alloc_lookup(req->allocation);
    if (!a) return sgds_fail(SAYLTER_EINVAL, "bad flip allocation handle");

    /* 可选的围栏等待：先把"这一帧依赖的上一次提交"等完再翻。 */
    if (req->wait_queue != SGDS_QUEUE_NONE) {
        struct SgdsQueue *wq = sgds_queue_lookup(req->wait_queue);

        if (!wq) return sgds_fail(SAYLTER_EINVAL, "bad wait queue handle");
        if (req->wait_fence != 0ull) {
            int32_t rc = sgds_wait_value(wq, req->wait_fence,
                                         SGDS_FLIP_WAIT_TIMEOUT_MS);
            if (rc != 0) return rc;
        }
    }

    start = net_now_us();

    /* 首选：后端有两块 resource 时，把该 slot 的整帧上传到宿主，
     * 再把扫描输出切过去。这是零搬运翻页——不再把整帧从后台块
     * 拷回前台块，也不再用 CPU 同步两块内存。 */
    if (a->slot >= 0 && gpu_scanout_slots() == 2) {
        if (gpu_scanout_upload_slot(a->slot, 0, 0,
                                    (uint16_t)vbe_current.width,
                                    (uint16_t)vbe_current.height, 1) == 0 &&
            gpu_scanout_switch_slot(a->slot, 1) == 0) {
            /* 队列保序：设备会先传完这一帧、再切扫描输出，所以这里
             * 不等宿主往返。等待被推迟到下一次提交之前，与 CPU 的
             * 下一帧工作重叠——这正是"不跟手"要解决的地方。 */
            req->flip_seq_out = ++g_flip_seq;
            g_flips++;
            g_flip_us += (uint64_t)(net_now_us() - start);
            return 0;
        }
        /* 上传/切换失败：继续走下面的 CPU 同步路径，画面不花。 */
    }

    scan_phys = vbe_backbuffer_phys();
    scan_stride = (uint32_t)vbe_current.pitch;
    if (scan_phys == 0u || scan_stride != s->stride) {
        return sgds_fail(SAYLTER_EIO, "scanout geometry changed");
    }

    src_base = (uint8_t *)(uintptr_t)a->cpu_va;
    dst_base = (uint8_t *)(uintptr_t)scan_phys;

    /* 把绑定矩形同步到扫描源。源就是扫描源本身时跳过——这才是
     * 双缓冲交替翻转的零拷贝路径。 */
    if (a->cpu_va != scan_phys) {
        for (uint32_t row = 0; row < s->src_h; row++) {
            uint8_t *d = dst_base + (uint32_t)(s->src_y + row) * scan_stride +
                         s->src_x * 4u;
            const uint8_t *p = src_base + (uint32_t)(s->src_y + row) * s->stride +
                               s->src_x * 4u;
            uint32_t n = s->src_w * 4u;

            for (uint32_t i = 0; i < n; i++) d[i] = p[i];
        }
    }

    vbe_present_scanout();

    req->flip_seq_out = ++g_flip_seq;
    g_flips++;
    g_flip_us += (uint64_t)(net_now_us() - start);
    return 0;
}

int sgds_present(void) {
    uint32_t start;

    if (!g_inited) return 0;
    if (!vbe_is_enabled()) return 0;
    if (!g_scanouts[0].used) return 0;

    start = net_now_us();

    /* 扫描面的内容必须来自当前 CPU 绘制目标：桌面可能已经切换了
     * 后台块而没重新绑定，按绘制目标同步才不会把上一帧搬上屏。 */
    vbe_sync_backbuffer();
    vbe_present_scanout();

    g_presents++;
    g_flip_us += (uint64_t)(net_now_us() - start);
    return 1;
}

int sgds_scanout_ready(void) {
    struct SgdsScanout *s = &g_scanouts[0];

    if (!vbe_is_enabled()) return 0;
    if (!s->used || !s->bound) return 0;
    if (s->mode_w != (uint32_t)vbe_current.width) return 0;
    if (s->mode_h != (uint32_t)vbe_current.height) return 0;
    if (s->stride != (uint32_t)vbe_current.pitch) return 0;
    return 1;
}

sgds_handle_t sgds_scanout_alloc(uint32_t index) {
    if (index == 0u) {
        if (!g_allocs[0].used || !g_allocs[0].external) return 0;
        return sgds_handle_make(SGDS_HANDLE_ALLOC_BASE, 0);
    }
    if (index == 1u) {
        if (!g_allocs[1].used || !g_allocs[1].external) return 0;
        return sgds_handle_make(SGDS_HANDLE_ALLOC_BASE, 1);
    }
    return 0;
}

uint32_t sgds_scanout_stride(void) {
    if (!vbe_is_enabled()) return 0;
    return (uint32_t)vbe_current.pitch;
}

uint32_t sgds_alloc_va(sgds_handle_t alloc) {
    struct SgdsAlloc *a = sgds_alloc_lookup(alloc);

    if (!a) return 0;
    return a->cpu_va;
}

uint64_t sgds_event_count(void) {
    return g_events;
}

uint64_t sgds_present_count(void) {
    return g_presents;
}

/* ------------------------------------------------------------
 * 查询与统计
 * ------------------------------------------------------------ */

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
    /* 1.0 没有本地显存；system_bytes 报"此刻还能分配多少"，
     * exhausted_bytes 报 VidMm 累计出去的字节数。 */
    out->local_bytes = 0;
    out->system_bytes = mem_free_bytes();
    out->exhausted_bytes = (uint32_t)g_exhausted;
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
    out->queues = sgds_count_used(2);
    out->contexts = sgds_count_used(0);
    out->allocs = sgds_count_used(1);
    out->submits = g_submits;
    out->flips = g_flips;
    out->submit_us = g_submit_us;
    out->flip_us = g_flip_us;
    out->waits_us = g_waits_us;
    out->timeouts = g_timeouts + gi.timeouts;
    out->resets = g_resets;
    out->fallbacks = g_fallbacks;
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

    /* engines = 0 表示全部引擎。1.0 只有 BLIT 属于本子系统，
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

    /* 复位语义：丢弃所有未执行的提交（它们的围栏立刻判为完成但状态
     * 记为错误），再拆解后端。丢命令必须显式记录，不能让调用方
     * 以为那一帧已经画上去了。 */
    for (uint32_t i = 0; i < SGDS_QUEUE_MAX; i++) {
        struct SgdsQueue *q = &g_queues[i];
        uint64_t flags_now;

        if (!q->used) continue;
        flags_now = sched_irq_save();
        q->executed = q->enqueued;
        q->completed = q->submitted;
        q->last_status = SAYLTER_EIO;
        sched_irq_restore(flags_now);
    }
    g_fallbacks++;

    gpu_shutdown();
    g_resets++;
    sgds_set_err("backend torn down; rebuild deferred to 2.0");
    printk("[SGDS] reset: backend torn down, CPU rendering takes over\n");
    return 0;
}

/* ------------------------------------------------------------
 * 启动
 * ------------------------------------------------------------ */

void sgds_core_init(void) {
    gpu_info_t gi;
    uint32_t st;
    const char *bn;
    uint32_t frame_bytes;
    uint32_t second;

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

    /* 扫描面包装成 allocation 槽 0/1。槽 0 就是 GPU resource 挂靠的
     * 那一段，桌面零配置即可 FLIP；槽 1 是双缓冲的后台块。
     * slot 只在 virtio 后端注册了两块 resource 时才有意义，否则
     * 保持 -1，FLIP 走 CPU 同步路径。 */
    frame_bytes = 0;
    if (vbe_is_enabled()) {
        int slots = gpu_scanout_slots();

        frame_bytes = (uint32_t)vbe_current.pitch * (uint32_t)vbe_current.height;
        sgds_wrap_external(0, vbe_backbuffer_phys(), frame_bytes,
                           (slots >= 1) ? 0 : -1);

        second = vbe_second_buffer_phys();
        if (second != 0u) {
            sgds_wrap_external(1, second, frame_bytes,
                               (slots >= 2) ? 1 : -1);
            printk("[SGDS] double buffer: front 0x%x back 0x%x (%u KB each, "
                   "gpu slots %d)\n",
                   (unsigned)vbe_backbuffer_phys(), (unsigned)second,
                   (unsigned)(frame_bytes / 1024u), slots);
        } else {
            /* 预留区装不下两块：如实告知只有单缓冲，双缓冲路径必须
             * 由调用方放弃，不能假装第二块存在。 */
            printk("[SGDS] single buffer only: 12 MB scanout arena too small "
                   "for two %u KB frames\n", (unsigned)(frame_bytes / 1024u));
        }

        /* 预绑定 scanout 0（全屏），让最先拿到句柄的客户端不必先
         * 做一次绑定就能翻转。 */
        g_scanouts[0].used = 1;
        g_scanouts[0].bound = 1;
        g_scanouts[0].allocation = sgds_handle_make(SGDS_HANDLE_ALLOC_BASE, 0);
        g_scanouts[0].src_x = 0;
        g_scanouts[0].src_y = 0;
        g_scanouts[0].src_w = vbe_current.width;
        g_scanouts[0].src_h = vbe_current.height;
        g_scanouts[0].stride = (uint32_t)vbe_current.pitch;
        g_scanouts[0].mode_w = vbe_current.width;
        g_scanouts[0].mode_h = vbe_current.height;
    }

    printk("[SGDS] submit path ready: engine mask=0x%x, frame=%u KB\n",
           (unsigned)sgds_engine_mask(), (unsigned)(frame_bytes / 1024u));

    sgds_worker_ensure();
}
