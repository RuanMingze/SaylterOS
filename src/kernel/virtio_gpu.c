/* ============================================================
 * virtio_gpu.c - virtio-gpu 2D 后端（QEMU / KVM 虚拟机）
 * ------------------------------------------------------------
 * 目标
 *   SaylterOS 的 GUI 目前由 CPU 逐像素画进 backbuffer，再用
 *   SSE2 循环整块搬到 VBE 线性帧缓冲。在 QEMU/TCG 下这条路径
 *   的每一条访存指令都要经过模拟器，1600x900 已经明显吃紧。
 *   这里把"backbuffer -> 屏幕"的搬运交给 virtio-gpu 的 2D 命令：
 *   guest 只组织命令并等待 fence，真正的像素拷贝发生在宿主侧。
 *
 * 协议实现范围
 *   只走 virtio 1.0 modern PCI capability 路径（COMMON/NOTIFY/
 *   DEVICE/ISR 四组 virtio_pci_cap），只使用控制队列 queue 0，
 *   只发 6 条 2D 命令（GET_DISPLAY_INFO / RESOURCE_CREATE_2D /
 *   RESOURCE_ATTACH_BACKING / SET_SCANOUT / TRANSFER_TO_HOST_2D /
 *   RESOURCE_FLUSH）。不启用中断、不启用 Virgl、不处理光标。
 *
 * 失败即回退
 *   设备复位超时、特性协商失败、队列配置失败、命令超时、设备
 *   返回错误响应，任何一条都会把后端永久禁用。禁用前先尝试
 *   SET_SCANOUT(scanout 0, resource 0) 把扫描输出交还 virtio-vga
 *   的 VGA 兼容层，再由 gpu.c 通知 vbe 做一次整屏 CPU 重画。
 *
 * 并发边界
 *   GUI 的 swap 只在 BSP 上调用；这里用 g_busy 防止重入。AP 不
 *   接触设备寄存器。队列内存是静态 BSS，4KB 对齐，内核恒等映射
 *   下物理地址等于虚拟地址。
 * ============================================================ */

#include <stdint.h>
#include "virtio_gpu.h"
#include "gpu.h"
#include "vbe.h"
#include "io.h"
#include "tty.h"

/* 启动早期 tty 还没初始化，探测日志走串口 */
extern void kserial_puts(const char *s);
extern void kserial_hex32(uint32_t v);
extern void kserial_dec32(uint32_t v);

/* ============================================================
 * 常量
 * ============================================================ */

#define PCI_CFG_ADDR            0xCF8u
#define PCI_CFG_DATA            0xCFCu

#define VIRTIO_PCI_VENDOR       0x1AF4u
#define VIRTIO_ID_GPU           16u       /* 规范里的 GPU 设备类型号 */

/* QEMU 的 virtio-gpu PCI id：modern-only 是 0x1040 + 16 = 0x1050，
 * transitional 是 0x1000 + 16 = 0x1010（virtio-vga 走兼容层时使用
 * 后者）。只匹配这两个 id，避免把同厂商的 virtio-net（0x1041）、
 * virtio-rng（0x1044）当成 GPU。 */
#define VIRTIO_GPU_PCI_ID_MODERN     0x1050u
#define VIRTIO_GPU_PCI_ID_TRANSITION 0x1010u

#define VIRTIO_PCI_CAP_VNDR     0x09u
#define VIRTIO_PCI_CAP_COMMON   1u
#define VIRTIO_PCI_CAP_NOTIFY   2u
#define VIRTIO_PCI_CAP_ISR      3u
#define VIRTIO_PCI_CAP_DEVICE   4u

#define VIRTIO_STATUS_ACK       0x01u
#define VIRTIO_STATUS_DRIVER    0x02u
#define VIRTIO_STATUS_DRIVER_OK 0x04u
#define VIRTIO_STATUS_FEAT_OK   0x08u
#define VIRTIO_STATUS_FAILED    0x80u

/* 设备特性 bit 32：VIRTIO_F_VERSION_1 */
#define VIRTIO_F_VERSION_1_BIT  0u

/* virtio_pci_common_cfg 字段偏移（virtio 1.0 规范 4.1.4.3） */
#define VCC_DEV_FEATURE_SEL     0x00u
#define VCC_DEV_FEATURE         0x04u
#define VCC_DRV_FEATURE_SEL     0x08u
#define VCC_DRV_FEATURE         0x0Cu
#define VCC_MSIX_CONFIG         0x10u
#define VCC_NUM_QUEUES          0x12u
#define VCC_DEVICE_STATUS       0x14u
#define VCC_CONFIG_GENERATION   0x15u
#define VCC_QUEUE_SELECT        0x16u
#define VCC_QUEUE_SIZE          0x18u
#define VCC_QUEUE_MSIX_VECTOR   0x1Au
#define VCC_QUEUE_ENABLE        0x1Cu
#define VCC_QUEUE_NOTIFY_OFF    0x1Eu
#define VCC_QUEUE_DESC          0x20u
#define VCC_QUEUE_DRIVER        0x28u
#define VCC_QUEUE_DEVICE        0x30u

/* virtio-gpu 命令类型（virtio 1.0 GPU 设备规范） */
#define VGPU_CMD_GET_DISPLAY_INFO        0x0100u
#define VGPU_CMD_RESOURCE_CREATE_2D      0x0101u
#define VGPU_CMD_RESOURCE_UNREF          0x0102u
#define VGPU_CMD_SET_SCANOUT             0x0103u
#define VGPU_CMD_RESOURCE_FLUSH          0x0104u
#define VGPU_CMD_TRANSFER_TO_HOST_2D     0x0105u
#define VGPU_CMD_RESOURCE_ATTACH_BACKING 0x0106u
#define VGPU_CMD_RESOURCE_DETACH_BACKING 0x0107u

#define VGPU_RESP_OK_NODATA              0x1100u
#define VGPU_RESP_OK_DISPLAY_INFO        0x1101u
#define VGPU_RESP_ERR_UNSPEC             0x1200u
#define VGPU_RESP_ERR_OUT_OF_MEMORY      0x1201u
#define VGPU_RESP_ERR_INVALID_SCANOUT_ID 0x1202u
#define VGPU_RESP_ERR_INVALID_RESOURCE   0x1203u
#define VGPU_RESP_ERR_INVALID_CONTEXT    0x1204u
#define VGPU_RESP_ERR_INVALID_PARAMETER  0x1205u

/* 像素格式：VBE 32bpp 在 QEMU 下是 B,G,R,X 字节序 */
#define VGPU_FORMAT_B8G8R8X8_UNORM       2u

#define VGPU_FLAG_FENCE                  1u
#define VGPU_MAX_SCANOUTS                16u

/* 队列深度上限：同步提交只需要 2 个 descriptor，64 足够，
 * 也更省静态内存 */
#define VQ_MAX                           64u

/* 命令等待上限。QEMU 的 2D 后端是宿主 memcpy，正常几毫秒内
 * 完成；这里用 TSC 周期而不是 PIT 微秒时钟，避免依赖 PIT 是否
 * 被后续定时器重编程。阈值按 2–3GHz 折算约 130–200ms，只用于
 * 识别设备/队列真的坏了，正常路径远不会触及。 */
#define VGPU_TIMEOUT_CYCLES       400000000ull
#define VGPU_SHORT_TIMEOUT_CYCLES  40000000ull
#define VGPU_RESET_TIMEOUT_CYCLES 200000000ull

#define VRING_DESC_F_NEXT                1u
#define VRING_DESC_F_WRITE               2u

/* ============================================================
 * 协议结构
 * ------------------------------------------------------------
 * 所有字段都自然对齐（u32 在 4 字节、u64 在 8 字节边界），因此
 * 不需要 packed；末尾用 _Static_assert 钉死大小，防止编译器因
 * 对齐插入隐藏填充导致布局与规范不一致。
 * ============================================================ */

struct vgpu_ctrl_hdr {
    uint32_t type;
    uint32_t flags;
    uint64_t fence_id;
    uint32_t ctx_id;
    uint32_t padding;
};

struct vgpu_rect {
    uint32_t x;
    uint32_t y;
    uint32_t width;
    uint32_t height;
};

struct vgpu_display_one {
    struct vgpu_rect r;
    uint32_t enabled;
    uint32_t flags;
};

struct vgpu_resp_display_info {
    struct vgpu_ctrl_hdr hdr;
    struct vgpu_display_one pmodes[VGPU_MAX_SCANOUTS];
};

struct vgpu_resource_create_2d {
    struct vgpu_ctrl_hdr hdr;
    uint32_t resource_id;
    uint32_t format;
    uint32_t width;
    uint32_t height;
};

struct vgpu_set_scanout {
    struct vgpu_ctrl_hdr hdr;
    struct vgpu_rect r;
    uint32_t scanout_id;
    uint32_t resource_id;
};

struct vgpu_mem_entry {
    uint64_t addr;
    uint32_t length;
    uint32_t padding;
};

struct vgpu_attach_backing {
    struct vgpu_ctrl_hdr hdr;
    uint32_t resource_id;
    uint32_t nr_entries;
};

struct vgpu_transfer_2d {
    struct vgpu_ctrl_hdr hdr;
    struct vgpu_rect r;
    uint64_t offset;
    uint32_t resource_id;
    uint32_t padding;
};

struct vgpu_resource_flush {
    struct vgpu_ctrl_hdr hdr;
    struct vgpu_rect r;
    uint32_t resource_id;
    uint32_t padding;
};

_Static_assert(sizeof(struct vgpu_ctrl_hdr) == 24, "virtio gpu ctrl hdr");
_Static_assert(sizeof(struct vgpu_rect) == 16, "virtio gpu rect");
_Static_assert(sizeof(struct vgpu_resource_create_2d) == 40, "create_2d");
_Static_assert(sizeof(struct vgpu_set_scanout) == 48, "set_scanout");
_Static_assert(sizeof(struct vgpu_mem_entry) == 16, "mem_entry");
_Static_assert(sizeof(struct vgpu_attach_backing) == 32, "attach_backing");
_Static_assert(sizeof(struct vgpu_transfer_2d) == 56, "transfer_2d");
_Static_assert(sizeof(struct vgpu_resource_flush) == 48, "resource_flush");
_Static_assert(sizeof(struct vgpu_resp_display_info) == 408, "display_info");

/* split virtqueue（virtio 1.0） */
struct vring_desc {
    uint64_t addr;
    uint32_t len;
    uint16_t flags;
    uint16_t next;
};

struct vring_used_elem {
    uint32_t id;
    uint32_t len;
};

struct vring_avail {
    uint16_t flags;
    uint16_t idx;
    uint16_t ring[VQ_MAX];
    uint16_t used_event;
};

struct vring_used {
    uint16_t flags;
    uint16_t idx;
    struct vring_used_elem ring[VQ_MAX];
    uint16_t avail_event;
};

_Static_assert(sizeof(struct vring_desc) == 16, "vring_desc");
_Static_assert(sizeof(struct vring_avail) == 6 + 2 * VQ_MAX, "vring_avail");
/* used ring 规范大小是 6 + 8*N；结构体末尾的 u16 avail_event 之后
 * 可能被编译器补齐到 4 字节边界，所以只要求"不小于"规范长度。 */
_Static_assert(sizeof(struct vring_used) >= 6 + 8 * VQ_MAX, "vring_used");

/* ============================================================
 * 状态
 * ============================================================ */

static virtio_gpu_info_t g_vg;
static int      g_ready;
static int      g_disabled;
static int      g_busy;

static volatile uint8_t *g_common;   /* common cfg 基址（MMIO） */
static volatile uint8_t *g_device;   /* device cfg 基址（MMIO） */
static uint32_t g_notify_base;       /* notify cfg 物理地址 */
static uint32_t g_queue_notify_off;
static uint64_t g_fence_seq;

/* 队列内存：全部 4KB 对齐的静态 BSS。内核恒等映射下虚拟地址就是
 * 物理地址，descriptor 里直接填这些地址即可。 */
static struct vring_desc  g_desc[VQ_MAX]  __attribute__((aligned(4096)));
static struct vring_avail g_avail         __attribute__((aligned(4096)));
static volatile struct vring_used g_used  __attribute__((aligned(4096)));
static uint8_t  g_cmd_buf[1024]           __attribute__((aligned(64)));
static uint8_t  g_resp_buf[1024]          __attribute__((aligned(64)));

/* ------------------------------------------------------------
 * 批处理窗口
 * ------------------------------------------------------------
 * 每条命令必须独占一份请求/响应缓冲：设备是异步读写这些内存的，
 * 共用会让后一条覆盖前一条，表现为"偶尔花屏"这种最难查的故障。
 * VGPU_BATCH_MAX 条命令占 2*N 个 descriptor，必须不超过 VQ_MAX。
 * ------------------------------------------------------------ */
#define VGPU_BATCH_MAX 32u

static uint8_t  g_batch_req[VGPU_BATCH_MAX][128]  __attribute__((aligned(64)));
static uint8_t  g_batch_resp[VGPU_BATCH_MAX][64]  __attribute__((aligned(64)));
static uint16_t g_batch_type[VGPU_BATCH_MAX];
static uint16_t g_batch_len[VGPU_BATCH_MAX];
static uint64_t g_batch_fence[VGPU_BATCH_MAX];
static uint32_t g_batch_count;
static int      g_batch_active;

/* ------------------------------------------------------------
 * 扫描源双缓冲
 * ------------------------------------------------------------
 * 两块扫描面各挂一个 resource：slot 0 = 主 resource（就是 gpu_start
 * 时 attach 的那块，virtio 的扫描输出默认指向它），slot 1 = 后台块。
 * 翻页只需要 SET_SCANOUT 切指针，不必把整帧从后台块搬回前台块。
 *
 * g_pending 记录"已提交但还没确认完成"的异步批次。异步提交的目的
 * 是把宿主往返等待从渲染关键路径上移走：一帧提交完立刻返回处理输入，
 * 真正的等待推迟到下一次提交之前（那时设备通常已经完成，等待≈0）。
 * ------------------------------------------------------------ */

#define VGPU_RESOURCE_SECOND  2u

static uint32_t g_slot_resource[2];   /* slot -> resource id，0 = 未注册 */
static int      g_scanout_slot;       /* 当前扫描输出指向的 slot */
static int      g_pending;
static uint32_t g_pending_n;
static uint16_t g_pending_base;

/* 前向声明：同步命令与批处理入队之前都要先确认"上一批已回收"，
 * 这两个函数的实现在批处理一节，但调用点在文件更靠前的位置。 */
static int vgpu_pending_wait(void);
static int vgpu_submit_guard(void);

/* ============================================================
 * 基础工具
 * ============================================================ */

static void vgpu_zero(void *dst, uint32_t bytes) {
    uint8_t *p = (uint8_t *)dst;
    for (uint32_t i = 0; i < bytes; i++) {
        p[i] = 0;
    }
}

static void vgpu_copy(void *dst, const void *src, uint32_t bytes) {
    uint8_t *d = (uint8_t *)dst;
    const uint8_t *s = (const uint8_t *)src;
    for (uint32_t i = 0; i < bytes; i++) {
        d[i] = s[i];
    }
}

static void vgpu_set_err(const char *text) {
    uint32_t i = 0;
    while (text[i] != '\0' && i + 1u < sizeof(g_vg.err)) {
        g_vg.err[i] = text[i];
        i++;
    }
    g_vg.err[i] = '\0';
}

static void vgpu_set_err_u32(const char *prefix, uint32_t value) {
    uint32_t i = 0;
    while (prefix[i] != '\0' && i + 8u < sizeof(g_vg.err)) {
        g_vg.err[i] = prefix[i];
        i++;
    }
    /* 8 位十六进制，手动写，避免依赖 printk 的格式化 */
    g_vg.err[i++] = '0';
    g_vg.err[i++] = 'x';
    for (int shift = 28; shift >= 0; shift -= 4) {
        uint32_t nib = (value >> (uint32_t)shift) & 0xFu;
        g_vg.err[i++] = (char)(nib < 10u ? ('0' + nib) : ('a' + nib - 10u));
    }
    g_vg.err[i] = '\0';
}

static void vgpu_clflush(const void *addr, uint32_t bytes) {
    uintptr_t p = (uintptr_t)addr & ~(uintptr_t)63u;
    uintptr_t end = (uintptr_t)addr + (uintptr_t)bytes;
    while (p < end) {
        __asm__ volatile ("clflush (%0)" :: "r"((void *)p) : "memory");
        p += 64u;
    }
}

static void vgpu_mfence(void) {
    __asm__ volatile ("mfence" ::: "memory");
}

static void vgpu_pause(void) {
    __asm__ volatile ("pause" ::: "memory");
}

static uint64_t vgpu_rdtsc(void) {
    uint32_t lo, hi;
    __asm__ volatile ("rdtsc" : "=a"(lo), "=d"(hi));
    return ((uint64_t)hi << 32) | (uint64_t)lo;
}

/* ============================================================
 * PCI 配置空间
 * ============================================================ */

static uint32_t vpci_read32(uint8_t bus, uint8_t slot, uint8_t func,
                            uint8_t off) {
    uint32_t addr = 0x80000000u |
                    ((uint32_t)bus << 16) |
                    ((uint32_t)slot << 11) |
                    ((uint32_t)func << 8) |
                    ((uint32_t)off & 0xFCu);
    outl(PCI_CFG_ADDR, addr);
    return inl(PCI_CFG_DATA);
}

static uint16_t vpci_read16(uint8_t bus, uint8_t slot, uint8_t func,
                            uint8_t off) {
    uint32_t v = vpci_read32(bus, slot, func, (uint8_t)(off & 0xFCu));
    return (uint16_t)((v >> ((off & 2u) * 8u)) & 0xFFFFu);
}

static uint8_t vpci_read8(uint8_t bus, uint8_t slot, uint8_t func,
                          uint8_t off) {
    uint32_t v = vpci_read32(bus, slot, func, (uint8_t)(off & 0xFCu));
    return (uint8_t)((v >> ((off & 3u) * 8u)) & 0xFFu);
}

static void vpci_write16(uint8_t bus, uint8_t slot, uint8_t func,
                         uint8_t off, uint16_t value) {
    uint32_t addr = 0x80000000u |
                    ((uint32_t)bus << 16) |
                    ((uint32_t)slot << 11) |
                    ((uint32_t)func << 8) |
                    ((uint32_t)off & 0xFCu);
    outl(PCI_CFG_ADDR, addr);
    uint32_t old = inl(PCI_CFG_DATA);
    uint32_t shift = (uint32_t)(off & 2u) * 8u;
    uint32_t mask = 0xFFFFu << shift;
    uint32_t merged = (old & ~mask) | (((uint32_t)value << shift) & mask);
    outl(PCI_CFG_DATA, merged);
}

/* 按 BAR 索引取物理基址。
 * 64 位 BAR 会占用两个寄存器，后面的索引要跳过一格；I/O BAR
 * 直接返回其 I/O 端口号（virtio modern 配置只会用 MMIO BAR）。 */
static uint64_t vpci_bar_base(uint8_t bus, uint8_t slot, uint8_t func,
                              uint8_t bar) {
    uint32_t i = 0;
    while (i < 6u) {
        uint32_t lo = vpci_read32(bus, slot, func,
                                  (uint8_t)(0x10u + i * 4u));
        if (i == bar) {
            if (lo & 1u) {
                return (uint64_t)(lo & 0xFFFFFFFCu);
            }
            uint64_t base = (uint64_t)(lo & 0xFFFFFFF0u);
            if (((lo >> 1) & 3u) == 2u && i + 1u < 6u) {
                uint32_t hi = vpci_read32(bus, slot, func,
                                          (uint8_t)(0x10u + (i + 1u) * 4u));
                base |= ((uint64_t)hi) << 32;
            }
            return base;
        }
        if (lo & 1u) {
            i += 1u;
        } else if (((lo >> 1) & 3u) == 2u) {
            i += 2u;
        } else {
            i += 1u;
        }
    }
    return 0;
}

/* ============================================================
 * capability 解析
 * ------------------------------------------------------------
 * 遍历 PCI capability 链，挑出 4 组 virtio vendor-specific cap。
 * 每一项给出 BAR 索引 + offset + length；这里把物理地址直接
 * 算出来（BAR 基址 + offset），并拒绝落在 4GB 以上的配置，
 * 因为内核只做 4GB 恒等映射。
 * ============================================================ */

static int vpci_walk_caps(uint8_t bus, uint8_t slot, uint8_t func,
                          uint32_t *common, uint32_t *notify,
                          uint32_t *device, uint32_t *isr,
                          uint32_t *notify_mult, uint8_t *bar_index) {
    uint16_t status = vpci_read16(bus, slot, func, 0x06u);
    if ((status & (1u << 4)) == 0) {
        return 0;
    }

    uint8_t pos = (uint8_t)(vpci_read8(bus, slot, func, 0x34u) & 0xFCu);
    int guard = 0;

    while (pos >= 0x40u && guard < 48) {
        guard++;
        uint8_t cap_id = vpci_read8(bus, slot, func, pos);
        uint8_t cap_next = vpci_read8(bus, slot, func, (uint8_t)(pos + 1u));

        if (cap_id == VIRTIO_PCI_CAP_VNDR) {
            uint8_t cfg_type = vpci_read8(bus, slot, func, (uint8_t)(pos + 3u));
            uint8_t bar = vpci_read8(bus, slot, func, (uint8_t)(pos + 4u));
            uint32_t cap_off = vpci_read32(bus, slot, func, (uint8_t)(pos + 8u));
            uint32_t cap_len = vpci_read32(bus, slot, func, (uint8_t)(pos + 12u));

            uint64_t bar_base = vpci_bar_base(bus, slot, func, bar);
            uint64_t phys64 = bar_base + (uint64_t)cap_off;

            /* 只接受 4GB 以下的 MMIO 配置；I/O BAR 直接拒绝 */
            if (bar_base != 0 && (bar_base & 1u) == 0 &&
                phys64 != 0 && phys64 + cap_len <= 0x100000000ull) {
                if (bar_index) {
                    *bar_index = bar;
                }
                switch (cfg_type) {
                case VIRTIO_PCI_CAP_COMMON:
                    *common = (uint32_t)phys64;
                    break;
                case VIRTIO_PCI_CAP_NOTIFY:
                    *notify = (uint32_t)phys64;
                    /* notify cap 在 16 字节结构后多一个 u32 乘数 */
                    if (cap_len >= 20u) {
                        *notify_mult = vpci_read32(bus, slot, func,
                                                   (uint8_t)(pos + 16u));
                    }
                    break;
                case VIRTIO_PCI_CAP_ISR:
                    *isr = (uint32_t)phys64;
                    break;
                case VIRTIO_PCI_CAP_DEVICE:
                    *device = (uint32_t)phys64;
                    break;
                default:
                    break;
                }
            }
        }

        if (cap_next == pos || cap_next < 0x40u) {
            break;
        }
        pos = (uint8_t)(cap_next & 0xFCu);
    }

    return (*common != 0 && *notify != 0 && *device != 0);
}

/* ============================================================
 * 设备寄存器访问（MMIO）
 * ============================================================ */

static uint8_t vgpu_status(void) {
    return *(volatile uint8_t *)(g_common + VCC_DEVICE_STATUS);
}

static void vgpu_status_write(uint8_t value) {
    *(volatile uint8_t *)(g_common + VCC_DEVICE_STATUS) = value;
}

static void vgpu_common_write16(uint32_t off, uint16_t value) {
    *(volatile uint16_t *)(g_common + off) = value;
}

static uint16_t vgpu_common_read16(uint32_t off) {
    return *(volatile uint16_t *)(g_common + off);
}

static void vgpu_common_write32(uint32_t off, uint32_t value) {
    *(volatile uint32_t *)(g_common + off) = value;
}

static uint32_t vgpu_common_read32(uint32_t off) {
    return *(volatile uint32_t *)(g_common + off);
}

static void vgpu_common_write64(uint32_t off, uint64_t value) {
    uint32_t lo = (uint32_t)value;
    uint32_t hi = (uint32_t)(value >> 32);
    /* 规范要求 64 位字段按两次 32 位写，低半部分先写 */
    *(volatile uint32_t *)(g_common + off) = lo;
    *(volatile uint32_t *)(g_common + off + 4u) = hi;
}

static void vgpu_notify_queue0(void) {
    uint32_t addr = g_notify_base +
                    g_queue_notify_off * g_vg.notify_mult;
    /* modern notify：写 16 位队列号（queue 0） */
    *(volatile uint16_t *)(uintptr_t)addr = 0u;
}

/* ============================================================
 * 队列
 * ============================================================ */

static void vq_reset_memory(uint32_t queue_size) {
    vgpu_zero(g_desc, sizeof(g_desc));
    vgpu_zero((void *)&g_avail, sizeof(g_avail));
    vgpu_zero((void *)(uintptr_t)&g_used, sizeof(g_used));
    (void)queue_size;
}

/* 提交一个"命令 + 响应"请求并同步等待 used ring 回收。
 *   返回 0 成功；-1 超时；-2 used 里的长度异常。 */
static int vq_submit(const void *req, uint32_t req_len,
                     uint64_t timeout_cycles) {
    if (req_len == 0 || req_len > sizeof(g_cmd_buf)) {
        return -2;
    }

    vgpu_copy(g_cmd_buf, req, req_len);
    vgpu_zero(g_resp_buf, sizeof(g_resp_buf));

    uint16_t avail_index = g_avail.idx;
    uint16_t slot = (uint16_t)(avail_index % g_vg.queue_size);

    g_desc[0].addr = (uint64_t)(uintptr_t)g_cmd_buf;
    g_desc[0].len = req_len;
    g_desc[0].flags = VRING_DESC_F_NEXT;
    g_desc[0].next = 1;
    g_desc[1].addr = (uint64_t)(uintptr_t)g_resp_buf;
    g_desc[1].len = (uint32_t)sizeof(g_resp_buf);
    g_desc[1].flags = VRING_DESC_F_WRITE;
    g_desc[1].next = 0;

    g_avail.ring[slot] = 0;

    /* 设备通过普通内存读描述符和命令：先刷回内存再发布 avail.idx */
    vgpu_clflush(g_desc, sizeof(g_desc));
    vgpu_clflush(g_cmd_buf, req_len);
    vgpu_mfence();

    g_avail.idx = (uint16_t)(avail_index + 1u);
    vgpu_clflush((void *)&g_avail, sizeof(g_avail));
    vgpu_mfence();

    vgpu_notify_queue0();

    uint16_t want = (uint16_t)(avail_index + 1u);
    uint64_t start = vgpu_rdtsc();

    for (;;) {
        vgpu_mfence();
        if (g_used.idx == want) {
            break;
        }
        if (vgpu_rdtsc() - start > timeout_cycles) {
            return -1;
        }
        vgpu_pause();
    }

    vgpu_mfence();
    return 0;
}

/* 读取响应头（设备写内存，用 volatile 指针逐字段取）。
 * 批处理时每条命令有各自的响应缓冲，所以这里带一个缓冲区参数。 */
static struct vgpu_ctrl_hdr vq_resp_hdr_from(const void *buf) {
    volatile struct vgpu_ctrl_hdr *p =
        (volatile struct vgpu_ctrl_hdr *)(void *)buf;
    struct vgpu_ctrl_hdr h;
    h.type = p->type;
    h.flags = p->flags;
    h.fence_id = p->fence_id;
    h.ctx_id = p->ctx_id;
    h.padding = p->padding;
    return h;
}

static struct vgpu_ctrl_hdr vq_resp_hdr(void) {
    return vq_resp_hdr_from(g_resp_buf);
}

/* 下发一条带 fence 的 GPU 命令。
 *   返回 0 成功；-1 超时；-2 响应类型/fence 不匹配。 */
static int vgpu_cmd(void *req, uint32_t len, uint32_t expect,
                    uint64_t timeout_cycles) {
    struct vgpu_ctrl_hdr *h = (struct vgpu_ctrl_hdr *)req;
    uint64_t fence;

    /* 上一批异步提交还没回收时先等完：请求/响应缓冲是共用的，
     * 覆盖它会让设备把旧响应写成新请求的结果。 */
    if (vgpu_submit_guard() != 0) {
        vgpu_set_err("previous batch failed");
        return -3;
    }

    fence = ++g_fence_seq;

    h->flags = VGPU_FLAG_FENCE;
    h->fence_id = fence;
    h->ctx_id = 0;
    h->padding = 0;

    int rc = vq_submit(req, len, timeout_cycles);
    if (rc != 0) {
        vgpu_set_err("command timeout");
        return -1;
    }

    struct vgpu_ctrl_hdr rh = vq_resp_hdr();
    if (rh.fence_id != fence) {
        vgpu_set_err("fence mismatch");
        return -2;
    }
    if (rh.type != expect) {
        vgpu_set_err_u32("device response ", rh.type);
        return -2;
    }

    g_vg.fences++;
    return 0;
}

/* ============================================================
 * 设备初始化
 * ============================================================ */

/* 设备复位：写 status=0 并等待设备确认。
 * 超时不代表设备一定坏（有些实现清 status 很快），继续走后续
 * 步骤，由特性协商和命令结果决定。 */
static void vgpu_reset(uint64_t timeout_cycles) {
    vgpu_status_write(0);
    uint64_t start = vgpu_rdtsc();
    while (vgpu_status() != 0) {
        if (vgpu_rdtsc() - start > timeout_cycles) {
            return;
        }
        vgpu_pause();
    }
}

static int vgpu_negotiate_features(void) {
    vgpu_status_write((uint8_t)(vgpu_status() | VIRTIO_STATUS_ACK));
    vgpu_status_write((uint8_t)(vgpu_status() | VIRTIO_STATUS_DRIVER));

    vgpu_common_write32(VCC_DEV_FEATURE_SEL, 0u);
    uint32_t feat_lo = vgpu_common_read32(VCC_DEV_FEATURE);
    vgpu_common_write32(VCC_DEV_FEATURE_SEL, 1u);
    uint32_t feat_hi = vgpu_common_read32(VCC_DEV_FEATURE);

    g_vg.feature_lo = feat_lo;
    g_vg.feature_hi = feat_hi;

    /* 必须支持 VIRTIO_F_VERSION_1，否则不是可用的 modern 设备 */
    if ((feat_hi & (1u << VIRTIO_F_VERSION_1_BIT)) == 0) {
        vgpu_set_err("device lacks VIRTIO_F_VERSION_1");
        vgpu_status_write((uint8_t)(vgpu_status() | VIRTIO_STATUS_FAILED));
        return 0;
    }

    /* 只声明我们需要的特性：VERSION_1。其余全部清零，
     * 避免设备启用我们没实现的可选路径（如 EVENT_IDX）。 */
    vgpu_common_write32(VCC_DRV_FEATURE_SEL, 0u);
    vgpu_common_write32(VCC_DRV_FEATURE, 0u);
    vgpu_common_write32(VCC_DRV_FEATURE_SEL, 1u);
    vgpu_common_write32(VCC_DRV_FEATURE, (1u << VIRTIO_F_VERSION_1_BIT));

    vgpu_status_write((uint8_t)(vgpu_status() | VIRTIO_STATUS_FEAT_OK));
    if ((vgpu_status() & VIRTIO_STATUS_FEAT_OK) == 0) {
        vgpu_set_err("FEATURES_OK rejected");
        vgpu_status_write((uint8_t)(vgpu_status() | VIRTIO_STATUS_FAILED));
        return 0;
    }
    return 1;
}

static int vgpu_setup_queue0(void) {
    uint16_t num_queues = vgpu_common_read16(VCC_NUM_QUEUES);
    if (num_queues == 0) {
        vgpu_set_err("device exposes no queues");
        return 0;
    }

    vgpu_common_write16(VCC_QUEUE_SELECT, 0u);

    uint16_t max_size = vgpu_common_read16(VCC_QUEUE_SIZE);
    if (max_size == 0) {
        vgpu_set_err("control queue size is 0");
        return 0;
    }

    uint16_t size = max_size;
    if (size > VQ_MAX) {
        size = VQ_MAX;
    }

    vgpu_common_write16(VCC_QUEUE_SIZE, size);
    g_vg.queue_size = size;

    vq_reset_memory(size);

    vgpu_common_write64(VCC_QUEUE_DESC, (uint64_t)(uintptr_t)g_desc);
    vgpu_common_write64(VCC_QUEUE_DRIVER, (uint64_t)(uintptr_t)&g_avail);
    vgpu_common_write64(VCC_QUEUE_DEVICE, (uint64_t)(uintptr_t)&g_used);

    vgpu_common_write16(VCC_QUEUE_MSIX_VECTOR, 0xFFFFu);
    vgpu_common_write16(VCC_QUEUE_ENABLE, 1u);

    if (vgpu_common_read16(VCC_QUEUE_ENABLE) != 1u) {
        vgpu_set_err("queue enable failed");
        return 0;
    }

    g_queue_notify_off = vgpu_common_read16(VCC_QUEUE_NOTIFY_OFF);
    g_vg.queue_notify_off = g_queue_notify_off;
    return 1;
}

/* ============================================================
 * 2D 命令序列
 * ============================================================ */

static int vgpu_get_display_info(void) {
    struct vgpu_ctrl_hdr req;
    vgpu_zero(&req, sizeof(req));
    req.type = VGPU_CMD_GET_DISPLAY_INFO;

    int rc = vgpu_cmd(&req, sizeof(req), VGPU_RESP_OK_DISPLAY_INFO,
                      VGPU_TIMEOUT_CYCLES);
    if (rc != 0) {
        return rc;
    }

    volatile struct vgpu_resp_display_info *info =
        (volatile struct vgpu_resp_display_info *)(void *)g_resp_buf;

    g_vg.display_w = info->pmodes[0].r.width;
    g_vg.display_h = info->pmodes[0].r.height;
    g_vg.display_on = info->pmodes[0].enabled;
    return 0;
}

static int vgpu_create_resource(uint32_t resource_id, uint32_t width,
                                uint32_t height) {
    struct vgpu_resource_create_2d req;
    vgpu_zero(&req, sizeof(req));
    req.hdr.type = VGPU_CMD_RESOURCE_CREATE_2D;
    req.resource_id = resource_id;
    req.format = VGPU_FORMAT_B8G8R8X8_UNORM;
    req.width = width;
    req.height = height;

    return vgpu_cmd(&req, sizeof(req), VGPU_RESP_OK_NODATA,
                    VGPU_TIMEOUT_CYCLES);
}

static int vgpu_attach_backing(uint32_t resource_id, uint32_t phys,
                               uint32_t bytes) {
    struct {
        struct vgpu_attach_backing hdr;
        struct vgpu_mem_entry entry;
    } req;

    vgpu_zero(&req, sizeof(req));
    req.hdr.hdr.type = VGPU_CMD_RESOURCE_ATTACH_BACKING;
    req.hdr.resource_id = resource_id;
    req.hdr.nr_entries = 1u;
    req.entry.addr = (uint64_t)phys;
    req.entry.length = bytes;
    req.entry.padding = 0;

    return vgpu_cmd(&req, sizeof(req), VGPU_RESP_OK_NODATA,
                    VGPU_TIMEOUT_CYCLES);
}

/* 命令构造与提交分开：批处理需要"只构造、稍后统一提交"，
 * 逐条路径需要"构造完立刻提交"，两边共用同一份构造逻辑，
 * 避免 offset 计算这类细节出现两份互相漂移的实现。
 *
 * resource_id 必须显式传入而不是读全局：双缓冲下图形栈有两块扫描面
 * （各自对应一个 resource），上传哪一块由调用方决定，用全局变量会在
 * 翻页时把这一帧传到上一块的资源里，表现为画面停在上一帧。 */
static void vgpu_build_transfer(struct vgpu_transfer_2d *req,
                                uint32_t resource_id,
                                uint32_t x, uint32_t y,
                                uint32_t w, uint32_t h) {
    vgpu_zero(req, (uint32_t)sizeof(*req));
    req->hdr.type = VGPU_CMD_TRANSFER_TO_HOST_2D;
    req->r.x = x;
    req->r.y = y;
    req->r.width = w;
    req->r.height = h;
    req->offset = (uint64_t)y * (uint64_t)g_vg.scanout_w * 4ull +
                  (uint64_t)x * 4ull;
    req->resource_id = resource_id;
}

static void vgpu_build_flush(struct vgpu_resource_flush *req,
                             uint32_t resource_id,
                             uint32_t x, uint32_t y,
                             uint32_t w, uint32_t h) {
    vgpu_zero(req, (uint32_t)sizeof(*req));
    req->hdr.type = VGPU_CMD_RESOURCE_FLUSH;
    req->r.x = x;
    req->r.y = y;
    req->r.width = w;
    req->r.height = h;
    req->resource_id = resource_id;
}

/* 把 backbuffer 的一段矩形传到宿主资源。
 * offset 是相对资源起点的字节偏移，资源 pitch 固定为 width*4。 */
static int vgpu_transfer_rect(uint32_t resource_id,
                              uint32_t x, uint32_t y, uint32_t w, uint32_t h,
                              uint64_t timeout_cycles) {
    struct vgpu_transfer_2d req;

    vgpu_build_transfer(&req, resource_id, x, y, w, h);
    return vgpu_cmd(&req, (uint32_t)sizeof(req), VGPU_RESP_OK_NODATA,
                    timeout_cycles);
}

static int vgpu_flush_rect(uint32_t resource_id,
                           uint32_t x, uint32_t y, uint32_t w, uint32_t h,
                           uint64_t timeout_cycles) {
    struct vgpu_resource_flush req;

    vgpu_build_flush(&req, resource_id, x, y, w, h);
    return vgpu_cmd(&req, (uint32_t)sizeof(req), VGPU_RESP_OK_NODATA,
                    timeout_cycles);
}

static int vgpu_set_scanout(uint32_t scanout_id, uint32_t resource_id,
                            uint32_t x, uint32_t y, uint32_t w, uint32_t h,
                            uint64_t timeout_cycles) {
    struct vgpu_set_scanout req;
    vgpu_zero(&req, sizeof(req));
    req.hdr.type = VGPU_CMD_SET_SCANOUT;
    req.r.x = x;
    req.r.y = y;
    req.r.width = w;
    req.r.height = h;
    req.scanout_id = scanout_id;
    req.resource_id = resource_id;

    return vgpu_cmd(&req, sizeof(req), VGPU_RESP_OK_NODATA, timeout_cycles);
}

/* 第一次呈现时把扫描输出交给 GPU：先整屏 transfer，再 SET_SCANOUT，
 * 最后 flush 一次，保证屏幕立刻显示当前 backbuffer 而不是旧内容。 */
static int vgpu_take_scanout(void) {
    uint32_t w = g_vg.scanout_w;
    uint32_t h = g_vg.scanout_h;

    if (vgpu_transfer_rect(g_vg.resource_id, 0, 0, w, h,
                          VGPU_TIMEOUT_CYCLES) != 0) {
        return -1;
    }
    if (vgpu_set_scanout(0, g_vg.resource_id, 0, 0, w, h,
                         VGPU_TIMEOUT_CYCLES) != 0) {
        return -1;
    }

    /* SET_SCANOUT 一旦被设备接受，显示就已经切到 GPU 资源。
     * 从这里开始，后续任何失败都必须走 release 把扫描输出交还
     * VGA，否则屏幕会停在半帧内容上。 */
    g_vg.scanout_active = 1;

    if (vgpu_flush_rect(g_vg.resource_id, 0, 0, w, h,
                        VGPU_TIMEOUT_CYCLES) != 0) {
        return -1;
    }

    return 0;
}

/* ============================================================
 * 失败善后
 * ============================================================ */

/* 把扫描输出交还 virtio-vga 的 VGA 兼容层。
 * QEMU 收到 resource_id=0 的 SET_SCANOUT 会切回 legacy VGA 模式，
 * 之后 vbe 的 CPU 路径写 VGA 帧缓冲就能重新显示。 */
static void vgpu_release_scanout(void) {
    if (!g_vg.scanout_active || g_common == 0) {
        return;
    }
    if (vgpu_set_scanout(0, 0, 0, 0, 0, 0, VGPU_SHORT_TIMEOUT_CYCLES) != 0) {
        vgpu_set_err("scanout release failed");
    }
    g_vg.scanout_active = 0;
}

static void vgpu_fail(const char *reason) {
    g_disabled = 1;
    g_ready = 0;
    g_vg.ready = 0;
    if (reason) {
        vgpu_set_err(reason);
    }
    vgpu_release_scanout();
    if (g_common != 0) {
        vgpu_status_write((uint8_t)(vgpu_status() | VIRTIO_STATUS_FAILED));
        vgpu_status_write(0);
    }
}

/* ============================================================
 * 失败记账
 * ------------------------------------------------------------
 * 逐条提交与批量提交共用同一套判定：单次超时只让这一帧走 CPU
 * 补画，连续 3 次才判定设备失联。依据见 docs/live-progress.md 19.9：
 * 实测超时后设备往往已经补齐 used，只是超出了 guest 的等待预算。
 * ============================================================ */

static int vgpu_note_failure(int rc) {
    if (rc == -1) {
        g_vg.timeouts++;
        g_vg.timeout_streak++;
        kserial_puts("[VGPU] timeout streak=");
        kserial_dec32(g_vg.timeout_streak);
        kserial_puts(" fence=");
        kserial_hex32((uint32_t)g_fence_seq);
        kserial_puts(" used=");
        kserial_hex32((uint32_t)g_used.idx);
        kserial_puts(" avail=");
        kserial_hex32((uint32_t)g_avail.idx);
        kserial_puts("\n");
        if (g_vg.timeout_streak >= 3u) {
            vgpu_set_err("transfer/flush timeout x3");
            vgpu_fail((const char *)0);
        } else {
            vgpu_set_err("transfer/flush timeout (transient)");
        }
    } else {
        g_vg.errors++;
        /* 调用方已经把具体原因（响应类型、fence、序号）写进 err，
         * 这里传空指针保留它。覆盖成一句 "rejected" 等于把唯一的
         * 线索擦掉，下次还得从头查。 */
        vgpu_fail((const char *)0);
    }
    return rc;
}

/* ============================================================
 * 批处理
 * ------------------------------------------------------------
 * 一帧通常有十几个脏矩形。逐条提交时每条都要一次 queue notify 加
 * 一次宿主往返等待，延迟按矩形数量线性累加；批量提交把 N 条命令
 * 压进 avail ring，只 notify 一次，再等 used.idx 前进 N（设备按提交
 * 顺序处理，最后一条完成即全部完成）。
 *
 * 安全性：每条命令独占请求/响应缓冲，设备异步读写不会互相覆盖；
 * avail ring 的槽位在上一批完全回收后才会被复用，因为每批都同步
 * 等到 used 前进才返回。
 * ============================================================ */

void virtio_gpu_batch_begin(void) {
    if (!g_ready) return;
    g_batch_active = 1;
    g_batch_count = 0;
}

/* expect 是该命令期望的响应类型（例如 VGPU_RESP_OK_NODATA），
 * 不是命令类型。设备回的是响应头，校验时只能拿响应类型相比；
 * 早期版本这里存过命令类型，结果设备明明一切正常却被判成拒绝。 */
static int vgpu_batch_push(uint32_t expect, const void *req, uint32_t len) {
    uint32_t i;
    uint64_t fence;
    struct vgpu_ctrl_hdr *h;

    if (vgpu_submit_guard() != 0) {
        return -1;
    }
    if (len == 0 || len > sizeof(g_batch_req[0])) {
        return -1;
    }
    if (g_batch_count >= VGPU_BATCH_MAX) {
        return -1;
    }

    i = g_batch_count;
    fence = ++g_fence_seq;

    vgpu_copy(g_batch_req[i], req, len);
    vgpu_zero(g_batch_resp[i], (uint32_t)sizeof(g_batch_resp[i]));

    h = (struct vgpu_ctrl_hdr *)(void *)g_batch_req[i];
    h->flags = VGPU_FLAG_FENCE;
    h->fence_id = fence;
    h->ctx_id = 0;
    h->padding = 0;

    g_batch_type[i] = (uint16_t)expect;
    g_batch_len[i] = (uint16_t)len;
    g_batch_fence[i] = fence;
    g_batch_count = i + 1u;
    return 0;
}

/* 校验一批响应：fence 必须逐条对上，类型必须是期望的响应码。 */
static int vgpu_batch_validate(uint32_t n) {
    for (uint32_t i = 0; i < n; i++) {
        struct vgpu_ctrl_hdr rh = vq_resp_hdr_from(g_batch_resp[i]);

        if (rh.fence_id != g_batch_fence[i]) {
            kserial_puts("[VGPU] batch fence mismatch idx=");
            kserial_dec32(i);
            kserial_puts(" want=");
            kserial_hex32((uint32_t)g_batch_fence[i]);
            kserial_puts(" got=");
            kserial_hex32((uint32_t)rh.fence_id);
            kserial_puts("\n");
            vgpu_set_err("batch fence mismatch");
            return -2;
        }
        if (rh.type != (uint32_t)g_batch_type[i]) {
            kserial_puts("[VGPU] batch reject idx=");
            kserial_dec32(i);
            kserial_puts(" want=");
            kserial_hex32((uint32_t)g_batch_type[i]);
            kserial_puts(" got=");
            kserial_hex32(rh.type);
            kserial_puts(" fence=");
            kserial_hex32((uint32_t)rh.fence_id);
            kserial_puts("\n");
            vgpu_set_err_u32("batch response ", rh.type);
            return vgpu_note_failure(-2);
        }
    }
    g_vg.fences += n;
    return 0;
}

/* 把当前批次压进 avail ring 并 notify。
 *   wait = 1：提交后立刻等设备完成并校验（同步语义）
 *   wait = 0：只提交，把等待留给 vgpu_pending_wait()；调用方可以继续
 *             处理输入，宿主往返延迟与 CPU 工作重叠
 * 两种模式都保证：同一时刻最多只有一批在途，描述符与请求缓冲不会被
 * 下一批覆盖（异步批次的提交由 vgpu_submit_guard 兜住）。 */
static int vgpu_batch_submit(int wait) {
    uint32_t n = g_batch_count;
    uint16_t base;
    uint64_t start;
    uint32_t i;

    if (n == 0) return 0;
    if (!g_ready || g_vg.queue_size == 0) {
        g_batch_count = 0;
        return -1;
    }

    base = g_avail.idx;

    for (i = 0; i < n; i++) {
        uint32_t head = i * 2u;

        g_desc[head].addr = (uint64_t)(uintptr_t)g_batch_req[i];
        g_desc[head].len = (uint32_t)g_batch_len[i];
        g_desc[head].flags = VRING_DESC_F_NEXT;
        g_desc[head].next = (uint16_t)(head + 1u);

        g_desc[head + 1u].addr = (uint64_t)(uintptr_t)g_batch_resp[i];
        g_desc[head + 1u].len = (uint32_t)sizeof(g_batch_resp[i]);
        g_desc[head + 1u].flags = VRING_DESC_F_WRITE;
        g_desc[head + 1u].next = 0;

        g_avail.ring[(uint32_t)(base + i) % g_vg.queue_size] = (uint16_t)head;
    }

    vgpu_clflush(g_desc, n * 2u * (uint32_t)sizeof(struct vring_desc));
    for (i = 0; i < n; i++) {
        vgpu_clflush(g_batch_req[i], (uint32_t)g_batch_len[i]);
    }
    vgpu_mfence();

    g_avail.idx = (uint16_t)(base + n);
    vgpu_clflush((void *)&g_avail, (uint32_t)sizeof(g_avail));
    vgpu_mfence();

    vgpu_notify_queue0();

    g_vg.batch_flushes++;
    g_vg.batch_cmds += n;
    g_batch_count = 0;

    if (!wait) {
        g_pending = 1;
        g_pending_n = n;
        g_pending_base = base;
        return 0;
    }

    start = vgpu_rdtsc();
    for (;;) {
        vgpu_mfence();
        if (g_used.idx == (uint16_t)(base + n)) {
            break;
        }
        if (vgpu_rdtsc() - start > VGPU_TIMEOUT_CYCLES) {
            return vgpu_note_failure(-1);
        }
        vgpu_pause();
    }

    vgpu_mfence();

    int rc = vgpu_batch_validate(n);
    if (rc == 0) {
        g_vg.timeout_streak = 0;
        /* 第一次批量提交留一条串口证据：批处理不是只在基准命令里跑通，
         * 真实渲染路径（dirty_swap_all / SYS_FB_PRESENT）确实在用它。 */
        if (g_vg.batch_flushes == 1u) {
            kserial_puts("[VGPU] batch path active, first batch cmds=");
            kserial_dec32(n);
            kserial_puts("\n");
        }
    }
    return rc;
}

/* 等待在途的异步批次。返回 0 表示全部完成且响应合法。 */
static int vgpu_pending_wait(void) {
    uint64_t start;

    if (!g_pending) return 0;

    start = vgpu_rdtsc();
    for (;;) {
        vgpu_mfence();
        if (g_used.idx == (uint16_t)(g_pending_base + g_pending_n)) {
            break;
        }
        if (vgpu_rdtsc() - start > VGPU_TIMEOUT_CYCLES) {
            g_pending = 0;
            g_vg.timeout_streak++;
            return vgpu_note_failure(-1);
        }
        vgpu_pause();
    }

    vgpu_mfence();
    {
        uint32_t n = g_pending_n;

        g_pending = 0;
        g_vg.timeout_streak = 0;
        return vgpu_batch_validate(n);
    }
}

/* 任何新提交之前的守门：上一批还在途就先等完。
 * 没有这一步，第二批会覆盖第一批仍在被设备读取的请求/响应缓冲。 */
static int vgpu_submit_guard(void) {
    if (!g_pending) return 0;
    return vgpu_pending_wait();
}

int virtio_gpu_sync(void) {
    if (!virtio_gpu_ready()) return -1;
    return vgpu_pending_wait();
}

int virtio_gpu_batch_end_async(void) {
    if (!g_batch_active) return 0;
    g_batch_active = 0;
    return vgpu_batch_submit(0);
}

int virtio_gpu_batch_end(void) {
    if (!g_batch_active) {
        return vgpu_pending_wait();
    }
    g_batch_active = 0;
    return vgpu_batch_submit(1);
}

/* ============================================================
 * 探测
 * ============================================================ */

int virtio_gpu_probe(void) {
    g_vg.present = 0;
    g_vg.ready = 0;
    g_vg.modern = 0;
    g_vg.err[0] = '\0';

    for (uint8_t slot = 0; slot < 32u; slot++) {
        uint32_t id = vpci_read32(0, slot, 0, 0x00u);
        if (id == 0xFFFFFFFFu) {
            continue;
        }

        uint8_t header = vpci_read8(0, slot, 0, 0x0Eu);
        uint8_t funcs = (header & 0x80u) ? 8u : 1u;

        for (uint8_t fn = 0; fn < funcs; fn++) {
            uint32_t cfg = vpci_read32(0, slot, fn, 0x00u);
            if (cfg == 0xFFFFFFFFu) {
                continue;
            }

            uint16_t vendor = (uint16_t)(cfg & 0xFFFFu);
            uint16_t device = (uint16_t)(cfg >> 16);
            if (vendor != VIRTIO_PCI_VENDOR) {
                continue;
            }

            /* 精确匹配 GPU 的 PCI id，避开同厂商其它 virtio 设备 */
            if (device != VIRTIO_GPU_PCI_ID_MODERN &&
                device != VIRTIO_GPU_PCI_ID_TRANSITION) {
                continue;
            }

            uint32_t common = 0, notify = 0, device_cfg = 0, isr = 0;
            uint32_t notify_mult = 0;
            uint8_t bar_index = 0;
            int caps_ok = vpci_walk_caps(0, slot, fn, &common, &notify,
                                         &device_cfg, &isr, &notify_mult,
                                         &bar_index);

            /* 没有完整的 modern 配置（只有 legacy I/O BAR）时跳过 */
            if (!caps_ok) {
                kserial_puts("[VIRTIO] 1af4:");
                kserial_hex32(device);
                kserial_puts(" has no modern cap set (legacy only), skip\n");
                continue;
            }

            uint64_t bar_base = vpci_bar_base(0, slot, fn, bar_index);

            g_vg.present = 1;
            g_vg.modern = 1;
            g_vg.bus = 0;
            g_vg.slot = slot;
            g_vg.func = fn;
            g_vg.vendor = vendor;
            g_vg.device = device;
            g_vg.bar_index = bar_index;
            g_vg.bar_base = (uint32_t)bar_base;
            g_vg.common_phys = common;
            g_vg.notify_phys = notify;
            g_vg.device_phys = device_cfg;
            g_vg.isr_phys = isr;
            g_vg.notify_mult = notify_mult;
            g_vg.resource_id = 1u;

            kserial_puts("[VIRTIO] gpu 1af4:");
            kserial_hex32(device);
            kserial_puts(" at 00:");
            kserial_hex32(((uint32_t)slot << 8) | fn);
            kserial_puts(" bar");
            kserial_dec32(bar_index);
            kserial_puts("=");
            kserial_hex32((uint32_t)bar_base);
            kserial_puts("\n[VIRTIO] common=");
            kserial_hex32(common);
            kserial_puts(" notify=");
            kserial_hex32(notify);
            kserial_puts(" device=");
            kserial_hex32(device_cfg);
            kserial_puts(" isr=");
            kserial_hex32(isr);
            kserial_puts(" mult=");
            kserial_dec32(notify_mult);
            kserial_puts("\n");
            return 1;
        }
    }

    return 0;
}

/* ============================================================
 * 启动
 * ============================================================ */

int virtio_gpu_start(void) {
    if (!g_vg.present) {
        return 0;
    }
    if (!vbe_is_enabled()) {
        vgpu_set_err("no VBE framebuffer");
        return 0;
    }
    if (vbe_current.bpp != 32u) {
        vgpu_set_err("VBE is not 32bpp");
        return 0;
    }

    uint32_t width = vbe_current.width;
    uint32_t height = vbe_current.height;
    uint32_t stride = vbe_backbuffer_stride();
    uint32_t bb_phys = vbe_backbuffer_phys();
    uint32_t bb_bytes = vbe_backbuffer_bytes();

    if (bb_phys == 0 || bb_bytes == 0 || stride == 0) {
        vgpu_set_err("backbuffer unavailable");
        return 0;
    }

    /* virtio 2D 资源的 pitch 固定为 width*4；backbuffer 步长必须
     * 完全一致，否则 attach 后设备会按错误跨度读取，画面错位。 */
    if (stride != width * 4u) {
        printk("[VGPU] backbuffer stride %u != width*4 %u, CPU rendering\n",
               (unsigned int)stride, (unsigned int)(width * 4u));
        vgpu_set_err("backbuffer stride mismatch");
        return 0;
    }

    g_common = (volatile uint8_t *)(uintptr_t)g_vg.common_phys;
    g_device = (volatile uint8_t *)(uintptr_t)g_vg.device_phys;
    g_notify_base = g_vg.notify_phys;

    /* BAR 是 MMIO：先把覆盖 common/notify/device/isr 的 2MB 区间
     * 标成 UC，避免 CPU 把设备寄存器读进普通缓存行。 */
    gpu_mark_mmio_uncached(g_vg.common_phys, 0x1000u);
    if ((g_vg.notify_phys & ~0x1FFFFFu) != (g_vg.common_phys & ~0x1FFFFFu)) {
        gpu_mark_mmio_uncached(g_vg.notify_phys, 0x1000u);
    }
    if ((g_vg.device_phys & ~0x1FFFFFu) != (g_vg.common_phys & ~0x1FFFFFu)) {
        gpu_mark_mmio_uncached(g_vg.device_phys, 0x1000u);
    }

    g_disabled = 0;
    g_ready = 0;
    g_busy = 0;
    g_fence_seq = 0;
    g_slot_resource[0] = g_vg.resource_id;
    g_slot_resource[1] = 0;
    g_scanout_slot = 0;
    g_pending = 0;
    g_batch_count = 0;
    g_batch_active = 0;
    g_vg.scanout_w = width;
    g_vg.scanout_h = height;
    g_vg.scanout_active = 0;

    vgpu_reset(VGPU_RESET_TIMEOUT_CYCLES);

    if (!vgpu_negotiate_features()) {
        printk("[VGPU] feature negotiation failed: %s\n", g_vg.err);
        vgpu_status_write(0);
        return 0;
    }

    if (!vgpu_setup_queue0()) {
        printk("[VGPU] queue setup failed: %s\n", g_vg.err);
        vgpu_status_write((uint8_t)(vgpu_status() | VIRTIO_STATUS_FAILED));
        vgpu_status_write(0);
        return 0;
    }

    vgpu_status_write((uint8_t)(vgpu_status() | VIRTIO_STATUS_DRIVER_OK));

    if (vgpu_get_display_info() != 0) {
        printk("[VGPU] GET_DISPLAY_INFO failed: %s\n", g_vg.err);
        vgpu_fail("display info failed");
        return 0;
    }

    if (g_vg.display_w != 0 && g_vg.display_h != 0 &&
        (g_vg.display_w != width || g_vg.display_h != height)) {
        printk("[VGPU] display %ux%u differs from VBE %ux%u (continuing)\n",
               (unsigned int)g_vg.display_w, (unsigned int)g_vg.display_h,
               (unsigned int)width, (unsigned int)height);
    }

    if (vgpu_create_resource(g_vg.resource_id, width, height) != 0) {
        printk("[VGPU] RESOURCE_CREATE_2D failed: %s\n", g_vg.err);
        vgpu_fail("resource create failed");
        return 0;
    }

    if (vgpu_attach_backing(g_vg.resource_id, bb_phys, bb_bytes) != 0) {
        printk("[VGPU] RESOURCE_ATTACH_BACKING failed: %s\n", g_vg.err);
        vgpu_fail("attach backing failed");
        return 0;
    }

    /* 双缓冲第二块：给后台块也建一个 resource 并挂上它的物理内存。
     * 有了它，翻页只是切换扫描源指针，不需要把整帧从后台块拷到
     * 前台块——这是唯一能真正省掉每帧 5.6MB 搬运的做法。 */
    {
        uint32_t second = vbe_second_buffer_phys();

        if (second != 0) {
            if (vgpu_create_resource(VGPU_RESOURCE_SECOND, width, height) == 0 &&
                vgpu_attach_backing(VGPU_RESOURCE_SECOND, second, bb_bytes) == 0) {
                g_slot_resource[1] = VGPU_RESOURCE_SECOND;
                printk("[VGPU] second resource %u attached at 0x%x "
                       "(flip capable)\n",
                       (unsigned)VGPU_RESOURCE_SECOND, (unsigned)second);
            } else {
                printk("[VGPU] second resource attach failed: %s\n", g_vg.err);
            }
        }
    }

    g_ready = 1;
    g_vg.ready = 1;

    printk("[VGPU] %ux%u resource %u attached, queue %u, "
           "common %x notify %x\n",
           (unsigned int)width, (unsigned int)height,
           (unsigned int)g_vg.resource_id, (unsigned int)g_vg.queue_size,
           (unsigned int)g_vg.common_phys, (unsigned int)g_vg.notify_phys);
    printk("[VGPU] 2D command queue ready (scanout will be taken on "
           "first present)\n");
    return 1;
}

/* ============================================================
 * 呈现
 * ============================================================ */

int virtio_gpu_ready(void) {
    return g_ready && !g_disabled;
}

void virtio_gpu_get_info(virtio_gpu_info_t *out) {
    if (out) {
        *out = g_vg;
    }
}

int virtio_gpu_copy_rect(uint16_t x, uint16_t y, uint16_t w, uint16_t h) {
    if (!virtio_gpu_ready()) {
        return -1;
    }
    if (w == 0 || h == 0) {
        return -1;
    }
    if ((uint32_t)x + w > g_vg.scanout_w ||
        (uint32_t)y + h > g_vg.scanout_h) {
        return -1;
    }
    if (g_busy) {
        return -1;
    }

    g_busy = 1;

    if (!g_vg.scanout_active) {
        int rc = vgpu_take_scanout();
        if (rc != 0) {
            /* 首次接管失败：设备/队列不可用，直接禁用并回退 */
            g_vg.timeouts++;
            vgpu_fail("scanout takeover failed");
            g_busy = 0;
            return -1;
        }
    }

    /* 批处理窗口内只排队、不提交：真正的 notify 与 fence 等待发生在
     * virtio_gpu_batch_end()。一条 copy_rect 对应 transfer + flush 两条
     * 命令，所以入队前要确认还有两个空位。 */
    if (g_batch_active) {
        struct vgpu_transfer_2d tr;
        struct vgpu_resource_flush fl;

        if (g_batch_count + 2u > VGPU_BATCH_MAX) {
            int frc = vgpu_batch_submit(1);
            if (frc != 0) {
                g_busy = 0;
                return frc;
            }
        }

        vgpu_build_transfer(&tr, g_vg.resource_id, x, y, w, h);
        vgpu_build_flush(&fl, g_vg.resource_id, x, y, w, h);

        if (vgpu_batch_push(VGPU_RESP_OK_NODATA, &tr,
                            (uint32_t)sizeof(tr)) != 0 ||
            vgpu_batch_push(VGPU_RESP_OK_NODATA, &fl,
                            (uint32_t)sizeof(fl)) != 0) {
            g_busy = 0;
            return -2;
        }

        g_busy = 0;
        return 0;
    }

    int rc = vgpu_transfer_rect(g_vg.resource_id, x, y, w, h,
                                VGPU_TIMEOUT_CYCLES);
    if (rc == 0) {
        rc = vgpu_flush_rect(g_vg.resource_id, x, y, w, h,
                             VGPU_TIMEOUT_CYCLES);
    }

    if (rc != 0) {
        if (rc == -1) {
            g_vg.timeouts++;
            g_vg.timeout_streak++;
            /* 单次超时多半是宿主一时繁忙（SET_SCANOUT 之后的 resize、
             * 调度抖动、宿主线程被抢），此时设备往往在下一帧就补上
             * used，没必要把整个后端打死。这一帧返回 -1，vbe 会用 CPU
             * 重画同一矩形，画面不花。
             * 连续 3 次才判定设备失联，与 GPU-INTEGRATION 3.3 的口径一致。 */
            kserial_puts("[VGPU] timeout streak=");
            kserial_dec32(g_vg.timeout_streak);
            kserial_puts(" fence=");
            kserial_hex32((uint32_t)g_fence_seq);
            kserial_puts(" used=");
            kserial_hex32((uint32_t)g_used.idx);
            kserial_puts(" avail=");
            kserial_hex32((uint32_t)g_avail.idx);
            kserial_puts("\n");
            if (g_vg.timeout_streak >= 3u) {
                vgpu_fail("transfer/flush timeout x3");
            } else {
                vgpu_set_err("transfer/flush timeout (transient)");
            }
        } else {
            g_vg.errors++;
            vgpu_fail("transfer/flush rejected");
        }
        g_busy = 0;
        return rc;
    }

    g_vg.timeout_streak = 0;
    g_vg.blits++;
    g_vg.bytes_copied += (uint32_t)w * (uint32_t)h * 4u;
    g_busy = 0;
    return 0;
}

int virtio_gpu_copy_all(void) {
    if (!virtio_gpu_ready()) {
        return -1;
    }
    return virtio_gpu_copy_rect(0, 0, (uint16_t)g_vg.scanout_w,
                                (uint16_t)g_vg.scanout_h);
}

/* ============================================================
 * 扫描源双缓冲
 * ============================================================ */

int virtio_gpu_slot_count(void) {
    if (!virtio_gpu_ready()) return 0;
    return (g_slot_resource[1] != 0u) ? 2 : 1;
}

int virtio_gpu_scanout_slot(void) {
    return g_scanout_slot;
}

int virtio_gpu_slot_switch(int slot, int async) {
    struct vgpu_set_scanout req;
    uint32_t res;
    int rc;

    if (!virtio_gpu_ready()) return -1;
    if (slot < 0 || slot > 1) return -1;
    res = g_slot_resource[slot];
    if (res == 0u) return -1;

    if (!g_vg.scanout_active) {
        /* 首次接管：先把主资源整屏传上去再 SET_SCANOUT。
         * 之后才有"两块互相切"这回事。 */
        if (vgpu_take_scanout() != 0) return -1;
        if (slot == 0) return 0;
    }
    if (g_scanout_slot == slot) return 0;
    if (g_busy) return -1;

    g_busy = 1;

    vgpu_zero(&req, sizeof(req));
    req.hdr.type = VGPU_CMD_SET_SCANOUT;
    req.r.x = 0;
    req.r.y = 0;
    req.r.width = g_vg.scanout_w;
    req.r.height = g_vg.scanout_h;
    req.scanout_id = 0;
    req.resource_id = res;

    rc = vgpu_batch_push(VGPU_RESP_OK_NODATA, &req, (uint32_t)sizeof(req));
    if (rc == 0) {
        g_scanout_slot = slot;
        if (!g_batch_active) {
            rc = vgpu_batch_submit(async ? 0 : 1);
        }
    }

    g_busy = 0;
    return rc;
}

int virtio_gpu_slot_upload(int slot, uint16_t x, uint16_t y,
                           uint16_t w, uint16_t h, int async) {
    struct vgpu_transfer_2d tr;
    struct vgpu_resource_flush fl;
    uint32_t res;
    int rc;

    if (!virtio_gpu_ready()) return -1;
    if (slot < 0 || slot > 1) return -1;
    res = g_slot_resource[slot];
    if (res == 0u) return -1;
    if (w == 0 || h == 0) return -1;
    if ((uint32_t)x + w > g_vg.scanout_w ||
        (uint32_t)y + h > g_vg.scanout_h) {
        return -1;
    }
    if (g_busy) return -1;

    g_busy = 1;

    if (!g_vg.scanout_active) {
        if (vgpu_take_scanout() != 0) {
            g_busy = 0;
            return -1;
        }
    }

    /* 上传源必须是 CPU 刚写完的那块：直接把写合并缓存刷回内存，
     * 否则设备读到的是旧行。 */
    {
        const uint8_t *base = (const uint8_t *)(uintptr_t)
            ((slot == 0) ? vbe_backbuffer_phys() : vbe_second_buffer_phys());
        uint32_t stride = vbe_backbuffer_stride();

        if (base != 0 && stride != 0) {
            if (x == 0 && (uint32_t)w * 4u >= stride) {
                vgpu_clflush(base + (uint32_t)y * stride, (uint32_t)h * stride);
            } else {
                for (uint32_t row = 0; row < h; row++) {
                    vgpu_clflush(base + ((uint32_t)y + row) * stride +
                                 (uint32_t)x * 4u, (uint32_t)w * 4u);
                }
            }
            vgpu_mfence();
        }
    }

    if (g_batch_count + 2u > VGPU_BATCH_MAX) {
        rc = vgpu_batch_submit(1);
        if (rc != 0) {
            g_busy = 0;
            return rc;
        }
    }

    vgpu_build_transfer(&tr, res, x, y, w, h);
    vgpu_build_flush(&fl, res, x, y, w, h);

    if (vgpu_batch_push(VGPU_RESP_OK_NODATA, &tr, (uint32_t)sizeof(tr)) != 0 ||
        vgpu_batch_push(VGPU_RESP_OK_NODATA, &fl, (uint32_t)sizeof(fl)) != 0) {
        g_busy = 0;
        return -2;
    }

    if (!g_batch_active) {
        rc = vgpu_batch_submit(async ? 0 : 1);
        g_busy = 0;
        return rc;
    }

    g_busy = 0;
    return 0;
}

void virtio_gpu_shutdown(void) {
    if (!g_vg.present) {
        return;
    }
    if (g_common != 0 && !g_disabled) {
        vgpu_release_scanout();
        vgpu_status_write((uint8_t)(vgpu_status() | VIRTIO_STATUS_FAILED));
        vgpu_status_write(0);
    }
    g_disabled = 1;
    g_ready = 0;
    g_vg.ready = 0;
    g_vg.scanout_active = 0;
    /* 队列已不可用：在途状态必须清空，否则后续提交会永远卡在
     * "等上一批回收"上（那个批次已经不可能被设备确认了）。 */
    g_pending = 0;
    g_batch_count = 0;
    g_batch_active = 0;
    g_scanout_slot = 0;
    g_slot_resource[1] = 0;
}

int virtio_gpu_scanout_active(void) {
    return (g_ready && !g_disabled && g_vg.scanout_active) ? 1 : 0;
}
