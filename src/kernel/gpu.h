/* ============================================================
 * gpu.h - 2D GPU 后端（多后端统一接口）
 * ------------------------------------------------------------
 * 对外只暴露"能不能用"和"搬运一个矩形"，调用方（vbe.c）在
 * 每次尝试后都能回退到 CPU 路径，所以这里的每一个返回值都是
 * 可判定的：0 = 成功，-1 = 不可用/超时/被禁用。
 *
 * 后端优先级：
 *   1) virtio-gpu（QEMU/KVM 虚拟机，PCI modern capability）
 *   2) Intel 核显 Gen6~Gen9（裸金属，GGTT + BCS blitter）
 *   3) 无（CPU 渲染，系统功能完整）
 *
 * 初始化分两段：
 *   gpu_init()  : 在 vbe_init() 之后、tty_init() 之前调用。
 *                 只做 PCI 探测与后端选择。失败不打印屏幕。
 *   gpu_start() : 在 tty_init() 之后调用。配置队列/引擎并跑
 *                 自测。任何一步失败都会把后端永久禁用。
 * ============================================================ */

#ifndef GPU_H
#define GPU_H

#include <stdint.h>

/* 后端标识，gpu_info_t.backend 的取值 */
enum {
    GPU_BACKEND_NONE   = 0,
    GPU_BACKEND_INTEL  = 1,
    GPU_BACKEND_VIRTIO = 2
};

/* Intel 核显代际编号，gpu_info_t.gen 的取值。
 * Gen7.5（Haswell）用 75 表示，避免"7.5 到底算 7 还是 8"的歧义；
 * 判断大小关系时请用显式比较，不要依赖 75 的数值大小。 */
enum {
    GPU_GEN_UNKNOWN = 0,
    GPU_GEN_6       = 6,
    GPU_GEN_7       = 7,
    GPU_GEN_7_5     = 75,
    GPU_GEN_8       = 8,
    GPU_GEN_9       = 9
};

typedef struct {
    uint8_t  present;        /* 探测到受支持的显示设备 */
    uint8_t  ready;          /* 后端自测通过，可以下发命令 */
    uint8_t  backend;        /* GPU_BACKEND_* */
    uint8_t  gen;            /* Intel 代际（GPU_GEN_*），virtio 下为 0 */
    uint8_t  pte_bytes;      /* GGTT 表项宽度：4=Gen6~7.5，8=Gen8+ */
    uint8_t  bus;
    uint8_t  slot;
    uint8_t  func;
    uint16_t vendor;
    uint16_t device;
    uint32_t mmio_phys;      /* Intel BAR0 / virtio modern BAR 基址 */
    uint32_t bar_bytes;      /* Intel BAR0 实际长度 */
    uint32_t ggtt_base;      /* GGTT 表在 BAR0 内的偏移 */
    uint32_t ggtt_entries;   /* GGTT 表项数量 */
    uint32_t fw_set;         /* 实际使用的 forcewake set 寄存器 */
    uint32_t fw_ack;         /* 对应的 ack 寄存器 */
    uint32_t lfb_phys;       /* VBE 扫描面物理地址 */
    uint32_t lfb_gpu_va;     /* 扫描面在 GGTT 中的 GPU 地址（Intel） */
    uint32_t bb_gpu_va;      /* backbuffer 在 GGTT 中的 GPU 地址（Intel） */
    uint32_t bb_pages;       /* backbuffer 映射页数（Intel） */
    uint32_t ring_gpu_va;    /* BCS ring 的 GPU 地址（Intel） */
    uint32_t ring_size;      /* BCS ring 字节数（Intel） */
    uint32_t blits;          /* 成功下发的 2D 命令次数 */
    uint32_t bytes_copied;   /* 累计 GPU 搬运字节数 */
    uint32_t timeouts;       /* 超时次数（>0 说明后端已被禁用） */
    int      mtrr_type;      /* LFB 区间在 MTRR 中的有效类型（诊断用） */
    int      pat_ok;         /* CPU 支持 PAT */
    int      wc_enabled;     /* LFB 已成功标记为写合并 */

    /* ---- virtio-gpu 专用诊断字段 ---- */
    uint32_t vq_size;        /* 协商后的控制队列深度 */
    uint32_t vq_notify_off;  /* 队列通知偏移（乘 notify_mult 后才是字节偏移） */
    uint32_t vq_notify_mult; /* notify_off_multiplier */
    uint32_t vq_common;      /* common cfg 物理地址 */
    uint32_t vq_notify;      /* notify cfg 物理地址 */
    uint32_t vq_device;      /* device cfg 物理地址 */
    uint32_t vq_isr;         /* ISR cfg 物理地址 */
    uint32_t resource_id;    /* 显示资源 id（1） */
    uint32_t scanout_w;      /* 扫描输出宽 */
    uint32_t scanout_h;      /* 扫描输出高 */
    uint32_t display_w;      /* 设备报告的显示宽 */
    uint32_t display_h;      /* 设备报告的显示高 */
    uint32_t display_on;     /* 设备报告的 scanout 0 是否启用 */
    uint32_t fences;         /* 成功回收的 fence 数 */
    uint32_t batch_flushes;  /* 批量提交次数：实际渲染走批处理的直接证据 */
    uint32_t batch_cmds;     /* 经批量通道下发的命令总数 */
    uint32_t errors;         /* 设备返回错误响应的次数 */
    char     err[72];        /* 最近一次失败原因（ASCII，可安全打印） */
} gpu_info_t;

/* 单条基准测试的统计结果 */
typedef struct {
    uint32_t frames;         /* 实际完成的帧数 */
    uint32_t total_us;       /* 总耗时（微秒） */
    uint32_t min_us;         /* 单帧最小耗时 */
    uint32_t max_us;         /* 单帧最大耗时 */
    uint32_t hit;            /* 走目标路径的帧数 */
    uint32_t fallback;       /* 目标路径失败、落到 CPU 的帧数 */
} gpu_bench_result_t;

/* 探测硬件并选择后端；1 = 找到可用后端，0 = 没有 */
int gpu_init(void);

/* 初始化队列/引擎/自测；1 = 可用，0 = 回退 CPU */
int gpu_start(void);

/* 后端当前是否可用（热路径每次都会问） */
int gpu_ready(void);

/* 查询状态快照 */
void gpu_get_info(gpu_info_t *out);

/* 把 backbuffer 的 (x,y,w,h) 搬到扫描面同一位置。
 * 返回 0 成功，-1 表示不可用或失败（调用方必须走 CPU 路径）。 */
int gpu_copy_rect(uint16_t x, uint16_t y, uint16_t w, uint16_t h);

/* 整屏搬运 */
int gpu_copy_all(void);

/* ------------------------------------------------------------
 * 批处理窗口
 * ------------------------------------------------------------
 * 一帧内的多个脏矩形如果逐条提交，每条都要一次 queue notify 与一次
 * 宿主往返等待，延迟按矩形数线性累加。begin 之后的 copy_rect 只入队，
 * end 时一次性提交并只等最后一条 fence。
 *
 * 未调用 begin 时 copy_rect 保持逐条同步语义，所以没接入批处理的路径
 * 行为完全不变——漏接只是不享受优化，不会出现"画面不更新"。
 * 无 GPU 后端时两者都是空操作。
 * ------------------------------------------------------------ */
void gpu_batch_begin(void);
void gpu_batch_end(void);

/* 异步批处理：只 notify，不等宿主往返。等待被推迟到下一次提交前
 * （内部守门）或 gpu_sync()。用于把呈现延迟从关键路径上拿走。 */
void gpu_batch_end_async(void);
int  gpu_sync(void);

/* ------------------------------------------------------------
 * 扫描源双缓冲（仅 virtio 后端支持）
 * ------------------------------------------------------------
 * 两块扫描面各绑一个 device resource，翻页只切指针、不搬像素。
 * 其它后端返回：slots=1、switch=-1、upload=-1，调用方据此回退。
 * ------------------------------------------------------------ */
int  gpu_scanout_slots(void);
int  gpu_scanout_slot_index(void);
int  gpu_scanout_switch_slot(int slot, int async);
int  gpu_scanout_upload_slot(int slot, uint16_t x, uint16_t y,
                             uint16_t w, uint16_t h, int async);

/* 永久关闭后端（超时/自测失败后内部也会调用） */
void gpu_shutdown(void);

/* 型号名（静态字符串，可安全打印） */
const char *gpu_type_name(void);

/* 代际标签："6" / "7" / "7.5" / "8" / "9" / "n/a"（静态字符串） */
const char *gpu_gen_label(uint8_t gen);

/* ------------------------------------------------------------
 * 降级善后
 * ------------------------------------------------------------
 * virtio-gpu 一旦 SET_SCANOUT，VGA 兼容层的输出就不再被显示，
 * CPU 回退必须先把扫描输出交还 VGA。后端失败时内部会发
 * SET_SCANOUT(id=0)，并把 "需要一次整屏 CPU 重画" 记下来；
 * vbe_swap_rect 在下一帧取走这个请求，整屏刷新，避免残留花屏。
 * 返回 1 表示本次调用取到了请求（已清零），0 表示没有。 */
int gpu_take_full_swap_request(void);

/* 把一段 MMIO 区间标成 UC（未缓存）。virtio 后端在访问 BAR 之前
 * 调用；Intel 后端内部也复用同一套 PAT/MTRR 逻辑。 */
void gpu_mark_mmio_uncached(uint32_t phys, uint32_t bytes);

/* ------------------------------------------------------------
 * 扫描输出状态
 * ------------------------------------------------------------
 * virtio-vga 一旦 SET_SCANOUT 就永久离开 VGA 兼容模式，CPU 直写
 * LFB 不再显示。vbe 需要据此把"终端直写 LFB"切换成"写 backbuffer
 * + GPU 上屏"。Intel 后端没有这个概念，恒为 0。 */
int gpu_scanout_active(void);

/* ------------------------------------------------------------
 * 基准测试
 * ------------------------------------------------------------
 * 对同一块 1600x900 全屏区域跑 frames 次搬运：
 *   use_gpu = 1：调用 GPU 后端（失败时落到 CPU 并计 fallback）
 *   use_gpu = 0：纯 CPU 拷贝（SSE2），作为对照
 * 返回 0 表示测试完成并填入 out；-1 表示参数非法或没有可用 VBE。 */
int gpu_bench(int use_gpu, int frames, gpu_bench_result_t *out);

/* ------------------------------------------------------------
 * 多脏矩形批处理基准
 * ------------------------------------------------------------
 * 同一帧内绘制 rects 个矩形，跑两遍：
 *   plain   ：逐条同步提交（每条一次 notify + 一次 fence 等待）
 *   batched ：gpu_batch_begin/end 包裹，整帧一次 notify、一次等待
 * 返回 0 表示完成并填入两个结果；-1 表示无 virtio 后端或参数非法。
 * 这个基准存在的意义就是证明批处理到底省了多少，不接受"感觉快了"。 */
int gpu_bench_batch(int frames, int rects,
                    gpu_bench_result_t *plain, gpu_bench_result_t *batched);

#endif /* GPU_H */
