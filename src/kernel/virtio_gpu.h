/* ============================================================
 * virtio_gpu.h - virtio-gpu 2D 后端（QEMU / KVM 虚拟机）
 * ------------------------------------------------------------
 * 只实现 virtio 1.0（modern PCI capability）路径下的 2D 命令：
 *   GET_DISPLAY_INFO -> RESOURCE_CREATE_2D -> RESOURCE_ATTACH_BACKING
 *   -> SET_SCANOUT -> 每帧 TRANSFER_TO_HOST_2D + RESOURCE_FLUSH
 *
 * 设计边界：
 *   - 单控制队列（queue 0），同步提交、同步回收（fence + 轮询）。
 *   - 不支持 Virgl / 3D / 光标命令 / 多 scanout。
 *   - 不接管中断：轮询 used ring，避免与现有 IDT 抢占式路径耦合。
 *   - 任何超时或错误响应都会把后端永久禁用，由 gpu.c 通知 vbe
 *     回到 CPU 路径；禁用前会尝试 SET_SCANOUT(id=0) 把扫描输出
 *     交还 VGA 兼容层，保证画面不留在最后一帧。
 *
 * 队列内存全部是 4KB 对齐的静态 BSS：内核恒等映射下物理地址等于
 * 虚拟地址，不需要依赖 kmalloc 的物理连续性。
 * ============================================================ */

#ifndef VIRTIO_GPU_H
#define VIRTIO_GPU_H

#include <stdint.h>

typedef struct {
    uint8_t  present;        /* PCI 上找到了 virtio-gpu 设备 */
    uint8_t  ready;          /* 队列/资源/scanout 全部就绪 */
    uint8_t  bus;
    uint8_t  slot;
    uint8_t  func;
    uint16_t vendor;
    uint16_t device;
    uint8_t  modern;         /* 解析到完整的 modern capability 组 */
    uint8_t  bar_index;      /* modern 配置所在的 BAR */
    uint32_t bar_base;       /* 该 BAR 的物理基址 */
    uint32_t common_phys;    /* common cfg 物理地址 */
    uint32_t notify_phys;    /* notify cfg 物理地址 */
    uint32_t device_phys;    /* device cfg 物理地址 */
    uint32_t isr_phys;       /* ISR cfg 物理地址 */
    uint32_t notify_mult;    /* notify_off_multiplier */
    uint32_t queue_size;     /* 协商后的控制队列深度 */
    uint32_t queue_notify_off;
    uint32_t resource_id;    /* 显示资源 id */
    uint32_t scanout_w;
    uint32_t scanout_h;
    uint32_t display_w;      /* GET_DISPLAY_INFO 报告的 scanout 0 */
    uint32_t display_h;
    uint32_t display_on;
    uint32_t scanout_active; /* 已经 SET_SCANOUT，显示由 GPU 接管 */
    uint32_t fences;         /* 成功回收的 fence 数 */
    uint32_t blits;          /* 成功的 transfer+flush 次数 */
    uint32_t bytes_copied;
    uint32_t timeouts;
    uint32_t timeout_streak; /* 连续超时次数：成功一次即清零，达到 3 才禁用 */
    uint32_t errors;
    uint32_t batch_flushes;  /* 批量提交次数（一次 notify 覆盖多条命令） */
    uint32_t batch_cmds;     /* 经批量通道下发的命令总数 */
    uint32_t feature_lo;     /* 设备特性低 32 位 */
    uint32_t feature_hi;     /* 设备特性高 32 位 */
    char     err[72];        /* 最近一次失败原因 */
} virtio_gpu_info_t;

/* 只做 PCI 探测与 capability 解析，不碰设备状态、不写串口屏幕。
 * 1 = 找到可用 modern virtio-gpu，0 = 没有。 */
int virtio_gpu_probe(void);

/* 完整初始化：设备复位 -> 特性协商 -> 控制队列 -> 资源创建/绑定。
 * 不在这里 SET_SCANOUT，避免把 TTY 阶段直接写在 VGA 帧缓冲上的
 * 输出切走；第一次 copy_rect 时才接管扫描输出。1 = 可用。 */
int virtio_gpu_start(void);

/* 后端是否可用（队列和资源均已就绪且未被禁用） */
int virtio_gpu_ready(void);

/* 搬运 backbuffer 的一个矩形到设备资源并刷新到屏幕。
 * 返回 0 成功；-1 超时（后端已被禁用）；-2 设备返回错误。
 *
 * 批处理模式：begin 之后本函数只把命令排入队列并立即返回 0，
 * 真正的 notify 与 fence 等待发生在 end。未 begin 时行为与
 * 逐条同步提交完全一致，调用方不需要关心是否处于批处理中。 */
int virtio_gpu_copy_rect(uint16_t x, uint16_t y, uint16_t w, uint16_t h);

/* 开启/结束一个批处理窗口。窗口内的多条 transfer/flush 共享一次
 * queue notify 与一次 fence 等待：桌面一帧常有十几个脏矩形，
 * 逐条同步提交会把每条的宿主往返延迟累加进帧预算。
 *
 * begin 在无后端或后端已禁用时是空操作，end 随后也是空操作；
 * end 返回 0 表示本批全部完成，-1/-2 表示失败（语义同 copy_rect）。 */
void virtio_gpu_batch_begin(void);
int  virtio_gpu_batch_end(void);

/* 异步结束：把本批命令 notify 出去后立即返回，不等设备完成。
 * 等待被推迟到下一次提交之前（vgpu_submit_guard）或显式
 * virtio_gpu_sync()，从而让宿主往返与 CPU 的下一帧工作重叠。
 * 返回 0 表示已提交，-1/-2 表示提交阶段就失败。 */
int  virtio_gpu_batch_end_async(void);

/* 等待所有异步提交完成并校验响应。返回 0 表示全部合法。 */
int  virtio_gpu_sync(void);

/* ---- 扫描源双缓冲 ----
 * slot 0 = 主资源（virtio 扫描输出默认指向的那块），
 * slot 1 = 第二块扫描面（后台块）。两块各自绑定了不同的物理内存，
 * 翻页只需要 SET_SCANOUT 切指针，不需要搬运像素。 */

/* 可用扫描源数量：1 = 只有主资源，2 = 支持交替翻页。 */
int  virtio_gpu_slot_count(void);

/* 当前扫描输出指向的 slot。 */
int  virtio_gpu_scanout_slot(void);

/* 把 slot 的矩形上传到宿主资源并刷新。
 * async = 1 时不等待设备完成（延迟隐藏），0 时同步等待。 */
int  virtio_gpu_slot_upload(int slot, uint16_t x, uint16_t y,
                            uint16_t w, uint16_t h, int async);

/* 把扫描输出切到指定 slot。async 语义同 slot_upload。 */
int  virtio_gpu_slot_switch(int slot, int async);

/* 整屏搬运 */
int virtio_gpu_copy_all(void);

/* 禁用后端：先尝试把扫描输出交还 VGA，再复位设备状态 */
void virtio_gpu_shutdown(void);

/* 扫描输出是否已经交给 GPU（此时 CPU 直写 LFB 不再显示） */
int virtio_gpu_scanout_active(void);

/* 状态快照 */
void virtio_gpu_get_info(virtio_gpu_info_t *out);

#endif /* VIRTIO_GPU_H */
