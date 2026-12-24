/* ============================================================
 * sgds.h - SGDS（Saylter Graphics Display Subsystem）ABI
 * ------------------------------------------------------------
 * 本头文件是 SGDS 唯一的内核/用户态契约。结构体字段顺序一经发布
 * 即冻结：新增字段只能追加到尾部，调用方与实现方都靠 size 字段
 * 协商，禁止重排、禁止复用已删除字段的位置。
 *
 * 规格真源：docs/sgds.md
 * ABI 版本：SGDS_ABI_VERSION（主版本变更视为不兼容）
 *
 * 命名免责（随本文件一起发布，不得删改）：
 *   SGDS 是 SaylterOS 的 GPU 驱动模型与显示子系统，全称
 *   Saylter Graphics Display Subsystem。它不是 GNOME Display
 *   Manager 的加强版，不是 Super GNOME Display Manager（SGDM），
 *   与 Linux 上任何名为 GDM、SDDM 的登录管理器没有任何关系，
 *   也与联合国可持续发展目标（SDGs）无关。名字中的 Display 指
 *   显示输出管道（scanout / 模式集 / 翻转），不是登录界面。
 *
 * 分层：
 *   用户态 libsgds（尚未实现） ── SYS_SGDS_* ── SGDS Core（内核）
 *   SGDS Core ── 后端表 ── gpu.h（virtio-gpu / Intel / none）
 * ============================================================ */

#ifndef SGDS_H
#define SGDS_H

#include <stdint.h>

/* ------------------------------------------------------------
 * 版本
 * ------------------------------------------------------------ */

#define SGDS_ABI_VERSION   0x00010000u   /* 1.0：主版本.次版本 各 16 位 */

/* ------------------------------------------------------------
 * 句柄
 * ------------------------------------------------------------
 * 句柄由内核分配，0 恒表示"无效"。用户态不得自行构造句柄，
 * 也不得跨进程传递（1.0 不支持句柄复制）。
 * ------------------------------------------------------------ */

typedef uint32_t sgds_handle_t;

#define SGDS_HANDLE_INVALID  0u

/* sgds_flip.wait_queue 用该值表示"不等待任何围栏，立即翻转" */
#define SGDS_QUEUE_NONE      0xFFFFFFFFu

/* ------------------------------------------------------------
 * 后端
 * ------------------------------------------------------------ */

enum sgds_backend {
    SGDS_BACKEND_NONE   = 0,   /* 无 GPU，全部走 CPU 软件光栅化 */
    SGDS_BACKEND_INTEL  = 1,   /* Intel 核显 Gen6~Gen9，GGTT + BCS */
    SGDS_BACKEND_VIRTIO = 2    /* virtio-gpu，virtqueue */
};

/* ------------------------------------------------------------
 * 状态机
 * ------------------------------------------------------------
 * ABSENT     探测不到受支持的显示设备
 * DISABLED   探测到但初始化/自测失败，或已被永久禁用
 * READY      后端就绪；注意这只表示后端可用，不代表提交路径已实现
 * DEGRADED   运行期超时或连续错误后被降级，热路径全部走 CPU
 * RECOVERING 正在复位，热路径全部走 CPU
 * ------------------------------------------------------------ */

enum sgds_state {
    SGDS_STATE_ABSENT     = 0,
    SGDS_STATE_DISABLED   = 1,
    SGDS_STATE_READY      = 2,
    SGDS_STATE_DEGRADED   = 3,
    SGDS_STATE_RECOVERING = 4
};

/* ------------------------------------------------------------
 * 引擎
 * ------------------------------------------------------------
 * 1.0 只实现 BLIT。RENDER / COMPUTE / VIDEO 仅占位：把 context 绑定到
 * 它们必须返回 SAYLTER_EIO 并在 err 里写明，禁止返回成功。
 * ------------------------------------------------------------ */

enum sgds_engine {
    SGDS_ENGINE_BLIT    = 0,
    SGDS_ENGINE_RENDER  = 1,
    SGDS_ENGINE_COMPUTE = 2,
    SGDS_ENGINE_VIDEO   = 3,
    SGDS_ENGINE_COUNT   = 4
};

#define SGDS_ENGINE_BIT(e)  (1u << (uint32_t)(e))

/* ------------------------------------------------------------
 * 显存分配
 * ------------------------------------------------------------ */

enum sgds_alloc_kind {
    SGDS_ALLOC_SYSTEM = 0,   /* 系统内存 + GPU 映射，1.0 唯一可用类型 */
    SGDS_ALLOC_LOCAL  = 1    /* 本地显存，1.0 只报告容量，不实际分配 */
};

/* 驻留状态：1.0 全常驻，EVICTED 仅为 2.0 预留的取值 */
enum sgds_residency {
    SGDS_RESIDENCY_RESIDENT = 0,
    SGDS_RESIDENCY_EVICTED  = 1
};

/* 分配标志 */
#define SGDS_ALLOC_SCANOUT      (1u << 0)   /* 可作为扫描输出源 */
#define SGDS_ALLOC_CPU_WRITE    (1u << 1)   /* 需要 CPU 可写映射 */
#define SGDS_ALLOC_CPU_READ     (1u << 2)   /* 需要 CPU 可读回 */

/* 上下文标志 */
#define SGDS_CTX_LOW_LATENCY    (1u << 0)   /* 提交后立即通知，不批量 */

/* ------------------------------------------------------------
 * 结构体
 * ------------------------------------------------------------
 * 全部 packed：用户态与内核的编译选项不同（-O0 / -O2 与不同对齐
 * 假设），packed 让布局只由字段顺序决定，不依赖 ABI 对齐规则。
 * 代价是非对齐访问，x86_64 允许，且这些结构只在低频调用上使用。
 * ------------------------------------------------------------ */

struct sgds_query {
    uint32_t abi_version;      /* 出参：内核实现的 ABI 版本 */
    uint32_t adapter_count;    /* 出参：可用适配器数量（0 或 1） */
    uint32_t backend;          /* 出参：sgds_backend */
    uint32_t engines;          /* 出参：引擎位图，bit(n) 对应 sgds_engine n */
    uint32_t local_bytes;      /* 出参：本地显存容量，0 表示没有 */
    uint32_t system_bytes;     /* 出参：可用于 GPU 的系统内存容量 */
    uint32_t exhausted_bytes;  /* 出参：已分配字节 */
    uint32_t scanout_count;    /* 出参：扫描输出数量 */
    uint32_t scanout_w;        /* 出参：当前模式宽 */
    uint32_t scanout_h;        /* 出参：当前模式高 */
    uint32_t scanout_format;   /* 出参：0 = B8G8R8A8 */
    uint32_t state;            /* 出参：sgds_state */
    char     backend_name[24]; /* 出参：后端名，NUL 结尾 */
    char     err[64];          /* 出参：最近一次失败原因，NUL 结尾 */
} __attribute__((packed));

struct sgds_device_open {
    uint32_t size;             /* 入参：本结构体字节数 */
    uint32_t adapter_index;    /* 入参：0 起 */
    uint32_t flags;            /* 入参：保留，必须为 0 */
    uint32_t out_handle;       /* 出参：device 句柄 */
} __attribute__((packed));

struct sgds_context_desc {
    uint32_t size;
    uint32_t device;           /* 入参：device 句柄 */
    uint32_t engine;           /* 入参：sgds_engine */
    uint32_t flags;            /* 入参：SGDS_CTX_* 位 */
    uint32_t out_handle;       /* 出参：context 句柄 */
} __attribute__((packed));

struct sgds_alloc_desc {
    uint32_t size;
    uint32_t device;
    uint32_t kind;             /* 入参：sgds_alloc_kind */
    uint32_t bytes;            /* 入参：非零，按 align 对齐 */
    uint32_t align;            /* 入参：0 = 默认 4096，否则必须是 2 的幂 */
    uint32_t flags;            /* 入参：SGDS_ALLOC_* 位 */
    uint32_t out_handle;       /* 出参：allocation 句柄 */
    uint32_t out_gpu_va;       /* 出参：命令流引用的 GPU 虚拟地址 */
    uint32_t out_cpu_va;       /* 出参：CPU 可写映射地址，不可映射时为 0 */
} __attribute__((packed));

struct sgds_queue_desc {
    uint32_t size;
    uint32_t context;          /* 入参：context 句柄 */
    uint32_t depth;            /* 入参：请求深度，内核可下调 */
    uint32_t priority;         /* 入参：0..3，越大越高，1.0 只记录 */
    uint32_t out_handle;       /* 出参：queue 句柄 */
    uint32_t out_depth;        /* 出参：实际深度 */
} __attribute__((packed));

struct sgds_submit {
    uint32_t size;
    uint32_t queue;            /* 入参 */
    uint32_t cmdbuf;           /* 入参：allocation 句柄，内含命令流 */
    uint32_t cmd_offset;       /* 入参：命令流在 allocation 内的字节偏移 */
    uint32_t cmd_bytes;        /* 入参：命令流字节数，必须 8 对齐 */
    uint32_t fence_out;        /* 出参：本次提交的围栏值（低 32 位） */
    uint64_t fence_out64;      /* 出参：完整围栏值 */
} __attribute__((packed));

struct sgds_fence_wait {
    uint32_t size;
    uint32_t queue;
    uint32_t pad;              /* 保留，必须为 0 */
    uint32_t timeout_ms;       /* 入参：0 = 只查询不等待 */
    uint64_t fence;            /* 入参：等待该值及以下全部完成 */
    uint64_t completed_out;    /* 出参：实际已完成值 */
} __attribute__((packed));

struct sgds_scanout_bind {
    uint32_t size;
    uint32_t scanout_id;       /* 入参：0 起，1.0 仅 0 */
    uint32_t allocation;       /* 入参：必须是 SGDS_ALLOC_SCANOUT */
    uint32_t src_x;
    uint32_t src_y;
    uint32_t src_w;
    uint32_t src_h;
    uint32_t mode_w;
    uint32_t mode_h;
    uint32_t format;           /* 入参：0 = B8G8R8A8 */
    uint32_t flags;            /* 入参：保留，必须为 0 */
} __attribute__((packed));

struct sgds_flip {
    uint32_t size;
    uint32_t scanout_id;
    uint32_t allocation;
    uint32_t wait_queue;       /* 入参：SGDS_QUEUE_NONE = 不等待 */
    uint32_t pad;              /* 保留，必须为 0 */
    uint64_t wait_fence;       /* 入参：等到该值再翻转 */
    uint64_t flip_seq_out;     /* 出参：翻转序号 */
} __attribute__((packed));

struct sgds_status {
    uint32_t size;
    uint32_t state;            /* 出参：sgds_state */
    uint32_t queues;           /* 出参：活跃队列数 */
    uint32_t contexts;         /* 出参：活跃上下文数 */
    uint32_t allocs;           /* 出参：活跃分配数 */
    uint64_t submits;          /* 出参：累计提交次数 */
    uint64_t flips;            /* 出参：累计翻转次数 */
    uint64_t submit_us;        /* 出参：提交路径累计微秒 */
    uint64_t flip_us;          /* 出参：翻转路径累计微秒 */
    uint64_t waits_us;         /* 出参：围栏等待累计微秒 */
    uint32_t timeouts;         /* 出参：超时次数 */
    uint32_t resets;           /* 出参：复位次数 */
    uint32_t fallbacks;        /* 出参：降级到 CPU 的帧数 */
    uint32_t last_error;       /* 出参：最近错误码（0 = 无） */
    char     err[64];          /* 出参：最近一次失败原因，NUL 结尾 */
} __attribute__((packed));

/* ------------------------------------------------------------
 * 命令流（SCS，SGDS Command Stream）
 * ------------------------------------------------------------
 * 每条命令 8 字节对齐：opcode(u16) + flags(u16) + size(u32)，随后
 * payload。所有地址字段都是"allocation 句柄"，不是物理地址——用户态
 * 拿不到物理地址，这是安全边界，不是设计遗漏。
 * ------------------------------------------------------------ */

enum sgds_opcode {
    SGDS_OP_NOP          = 0x0000,
    SGDS_OP_FILL_RECT    = 0x0001,
    SGDS_OP_COPY_RECT    = 0x0002,
    SGDS_OP_WAIT_FENCE   = 0x0003,
    SGDS_OP_SIGNAL_FENCE = 0x0004,
    SGDS_OP_EVENT        = 0x0005
    /* 0x0006 起保留给 2.0 的 3D 与计算，1.0 遇到必须整条流拒绝 */
};

struct sgds_cmd_hdr {
    uint16_t opcode;
    uint16_t flags;
    uint32_t size;             /* 含头部，8 对齐 */
} __attribute__((packed));

struct sgds_cmd_fill_rect {
    struct sgds_cmd_hdr hdr;   /* hdr.size = 8 + 32 */
    uint32_t dst;              /* allocation 句柄 */
    uint32_t dst_off;          /* 起始字节偏移 */
    uint32_t stride;           /* 行字节数 */
    uint32_t x;
    uint32_t y;
    uint32_t w;
    uint32_t h;
    uint32_t color;            /* B8G8R8A8 */
} __attribute__((packed));

struct sgds_cmd_copy_rect {
    struct sgds_cmd_hdr hdr;   /* hdr.size = 8 + 40 = 48 */
    uint32_t src;
    uint32_t src_off;
    uint32_t src_stride;
    uint32_t dst;
    uint32_t dst_off;
    uint32_t dst_stride;
    uint32_t x;
    uint32_t y;
    uint32_t w;
    uint32_t h;
} __attribute__((packed));

struct sgds_cmd_wait_fence {
    struct sgds_cmd_hdr hdr;   /* hdr.size = 8 + 16 = 24 */
    uint32_t queue;
    uint32_t pad;              /* 保留，必须为 0 */
    uint64_t fence;
} __attribute__((packed));

struct sgds_cmd_signal_fence {
    struct sgds_cmd_hdr hdr;   /* hdr.size = 8 + 8 = 16 */
    uint64_t value;
} __attribute__((packed));

struct sgds_cmd_event {
    struct sgds_cmd_hdr hdr;   /* hdr.size = 8 + 8 = 16 */
    uint32_t tag;
    uint32_t pad;              /* 保留，必须为 0：把命令补齐到 8 字节边界 */
} __attribute__((packed));

/* 1.0 的单条命令流上限。64 KiB 足以容纳一帧的全部脏矩形，
 * 又小到可以被静态缓冲区接住，不需要动态分配。 */
#define SGDS_CMDBUF_MAX_BYTES   65536u

/* 单条命令允许的最大边长（与 GUI 分辨率上限一致） */
#define SGDS_MAX_RECT_DIM       16384u

/* 提交路径内部允许的最长自旋（微秒）。超过即返回，交调用方用围栏等；
 * 桌面单帧预算 16.6ms，提交里卡 5ms 等于帧率腰斩。 */
#define SGDS_SUBMIT_SPIN_US     200u

/* 连续多少次超时判定为需要复位 */
#define SGDS_TIMEOUT_STREAK_MAX 3u

/* ------------------------------------------------------------
 * 内核侧接口
 * ------------------------------------------------------------
 * 下面这些符号只在核内可见（用户态用 SYS_SGDS_* 系统调用）。
 * 内核内置客户端（gui.c / cmpd 的内核侧桥）直接调用它们，语义必须
 * 与系统调用完全一致——两套语义是 bug 温床，见 docs/sgds.md 4.1。
 * ------------------------------------------------------------ */

/* 启动时调用一次：必须在 gpu_start() 与 tty 初始化之后。gpu_start 之前
 * 后端尚未自测，状态机只会读出 disabled，那是假象。只做状态镜像与串口
 * 公告，不碰硬件。 */
void sgds_core_init(void);

/* 提交路径是否可用。骨架阶段恒为 0：后端可用不代表命令流可用，
 * 调用方必须据此决定走 SYS_FB_PRESENT 还是 SYS_SGDS_SUBMIT。 */
int sgds_ready(void);

/* 当前状态（sgds_state），供内核内部与 shell 使用 */
uint32_t sgds_state(void);

/* 状态名（静态字符串，可安全打印） */
const char *sgds_state_name(uint32_t state);

/* 引擎位图：当前可提交的引擎，骨架阶段为 0 */
uint32_t sgds_engine_mask(void);

/* 填充状态快照（不涉及用户态地址，内核可直接调用） */
void sgds_query(struct sgds_query *out);
void sgds_status(struct sgds_status *out);

/* 复位指定引擎（engines = 0 表示全部）。返回 0 或负的 SAYLTER_E*。
 * 1.0 骨架阶段只做拆解并降级，重建留给 2.0。 */
int32_t sgds_reset(uint32_t engines, uint32_t flags);

/* ------------------------------------------------------------
 * 提交路径（内核内置客户端与系统调用共用同一套实现）
 * ------------------------------------------------------------
 * 这些函数的参数都是内核指针，语义与 SYS_SGDS_* 完全一致。
 * 门面层（process.c）只负责把用户态结构体拷进来，不再各自
 * 复述一遍校验逻辑——两套语义是 bug 温床。
 * ------------------------------------------------------------ */

int32_t sgds_device_open(struct sgds_device_open *req);
int32_t sgds_device_close(sgds_handle_t device);
int32_t sgds_context_create(struct sgds_context_desc *req);
int32_t sgds_context_destroy(sgds_handle_t context);
int32_t sgds_alloc(struct sgds_alloc_desc *req);
int32_t sgds_free(sgds_handle_t alloc);
int32_t sgds_queue_create(struct sgds_queue_desc *req);
int32_t sgds_queue_destroy(sgds_handle_t queue);
int32_t sgds_submit(struct sgds_submit *req);
int32_t sgds_fence_wait(struct sgds_fence_wait *req);
int32_t sgds_scanout_bind(struct sgds_scanout_bind *req);
int32_t sgds_flip(struct sgds_flip *req);

/* ------------------------------------------------------------
 * 内核内置客户端的取用入口
 * ------------------------------------------------------------
 * 桌面合成器不该自己构造句柄，也不该知道第一/第二块扫描面分别
 * 是哪块物理内存：给它句柄和步长，让它只关心"这帧画到哪、翻哪块"。
 * ------------------------------------------------------------ */

/* 第 index 块（0/1）扫描面包装出来的 allocation 句柄；不可用返回 0。 */
sgds_handle_t sgds_scanout_alloc(uint32_t index);

/* 扫描面的行字节数（与当前模式 pitch 一致）；不可用返回 0。 */
uint32_t sgds_scanout_stride(void);

/* allocation 的 CPU 可写地址（identity 映射下与 GPU VA 相同）。
 * 只给内核内置客户端与自测用；系统调用不暴露它——用户态拿不到
 * 内核虚拟地址，这是安全边界。无效句柄返回 0。 */
uint32_t sgds_alloc_va(sgds_handle_t alloc);

/* 命令流里 EVENT 指令的累计触发次数（诊断用）。 */
uint64_t sgds_event_count(void);

/* vbe_swap 自动接管呈现的累计次数（与显式 FLIP 的 flips 分开计）。 */
uint64_t sgds_present_count(void);

/* ------------------------------------------------------------
 * 呈现接入
 * ------------------------------------------------------------
 * 桌面/TTY 的整屏呈现优先走这里：内部就是"把当前扫描源 FLIP 出去"。
 * 返回 1 表示 SGDS 已完成本次呈现（调用方不要再自己 blit）；
 * 返回 0 表示 SGDS 未就绪，调用方按原路径处理。
 *
 * 有这一层的原因：桌面不该知道 FLIP 是 GPU transfer 还是 CPU 拷贝，
 * 也不该在每次呈现时分叉判断；把"怎么上屏"收敛到 SGDS 一个入口，
 * 换后端时只改这里。
 */
int sgds_present(void);

/* 最近一次 FLIP 的扫描源尺寸与格式是否与当前模式一致（诊断用） */
int sgds_scanout_ready(void);

#endif /* SGDS_H */
