/* ============================================================
 * gpu.c - Intel 核显 2D 后端（Gen6 / Gen7 / Gen7.5 / Gen8 / Gen9）
 * ------------------------------------------------------------
 * 目标与边界
 *   SaylterOS 的 GUI 目前由 CPU 逐像素画进 backbuffer，再用
 *   rep movsq 整块搬到 VBE 线性帧缓冲。CPU 在 1600x900 下已经
 *   吃满一个核，所以这里把"backbuffer -> 扫描面"的搬运交给
 *   GPU 的 BCS（Blitter Command Streamer，2D 引擎）。
 *
 * 覆盖代际
 *   Gen6   Sandy Bridge          0x0102 0x0106 0x010A 0x0112 ...
 *   Gen7   Ivy Bridge            0x0152 0x0156 0x015A 0x0162 ...
 *   Gen7.5 Haswell               0x0402 0x0412 0x0A16 0x0D26 ...
 *   Gen8   Broadwell             0x1602 0x1612 0x1622 0x162B ...
 *   Gen9   Skylake / Kaby Lake   0x1902 0x1916 0x5916 0x5926 ...
 *   Gen9.5 部分 Coffee Lake      0x3E91 0x3E92 0x3E96 0x3E9B
 *   设备 ID 全部取自 Linux i915 的 i915_pciids.h，不自己编。
 *
 * 只用公开资料实现
 *   - ring 寄存器：i915 的 intel_engine_regs.h。BCS0 基址
 *     0x22000，TAIL/HEAD/START/CTL 偏移 0x30/0x34/0x38/0x3C。
 *     该布局 Gen6 起未变，Gen7/8/9 可直接复用。
 *   - 2D 命令 XY_COLOR_BLT(0x54) / XY_SRC_COPY_BLT(0x53)：
 *     Intel 公开的 PRM 与 Mesa i915 驱动的 blit 序列。
 *     命令低 3 位是"DWord 长度 - 2"：6 dword 填 4，8 dword 填 6。
 *     这两条命令 Gen6 起格式一致。
 *   - 扫描面 GPU 地址：PIPEA/B/C_SURF 寄存器（0x7019C/0x7119C/
 *     0x7219C，i915 的 i9xx_plane_regs.h 标注 i965+ 通用），
 *     并用 GGTT 反查物理地址校验。
 *   - GGTT 表项位置、PTE 编码、forcewake 寄存器：逐条列在下面
 *     "代际相关的寄存器与编码"注释块里，每一条都写来源。
 *   没有内嵌任何闭源二进制，也没有复制厂商驱动代码。
 *
 * 失败即回退
 *   初始化分四段自测：GGTT 回读、离屏填充 + 拷贝、ring 前进、
 *   屏幕上 4x4 像素。任何一段失败、任何一次 ring 超时，都会把
 *   g_ready 清零并不再访问 GPU；vbe.c 会自然回到 CPU 路径。
 *   本文件里的每一步都只依赖"读回来对得上"，不依赖"应该没问题"。
 *
 * 并发边界
 *   GUI 的 swap 只在 BSP 上调用；这里另外用 g_busy 防止重入。
 *   AP 不接触 GPU 寄存器。
 * ============================================================ */

#include <stdint.h>
#include <emmintrin.h>
#include "gpu.h"
#include "virtio_gpu.h"
#include "vbe.h"
#include "io.h"
#include "mem.h"
#include "tty.h"

/* 单调微秒时钟（PIT 校准 TSC），基准测试计时用 */
extern uint32_t net_now_us(void);

/* 启动早期 tty 还没初始化，探测日志走串口 */
extern void kserial_puts(const char *s);
extern void kserial_hex32(uint32_t v);
extern void kserial_dec32(uint32_t v);

/* ============================================================
 * 常量
 * ============================================================ */

#define PCI_CFG_ADDR        0xCF8u
#define PCI_CFG_DATA        0xCFCu

#define INTEL_VENDOR        0x8086u
#define PCI_CLASS_DISPLAY   0x03u

/* ============================================================
 * 代际相关的寄存器与编码（每条都注明来源，仓库里不留"大概是"）
 * ------------------------------------------------------------
 * forcewake：GT 进入 RC6 后 ring 寄存器写会丢失，必须先请求唤醒。
 *   Gen6        set 0xA18C / ack 0x130090，普通写 bit0。
 *               来源：coreboot src/northbridge/intel/sandybridge/gma.c
 *                     u-boot drivers/video/ivybridge_igd.c
 *   Gen7 早期   set 0xA18C / ack 0x130090，普通写 bit0。
 *               来源：同上（u-boot 以 IVB_STEP_C0 为分界）
 *   Gen7 C0+    set 0xA188 / ack 0x130040，掩码写（高 16 位是掩码），
 *               请求前先置 ECOBUS(0xA180) bit5。
 *               来源：coreboot sandybridge/gma.c、u-boot ivybridge_igd.c
 *   Gen7.5/8/9  set 0xA188 / ack 0x130044（FORCEWAKE_ACK_HSW），掩码写。
 *               来源：coreboot haswell/gma.c、broadwell/gma.c；
 *                     Linux i915 gvt/reg.h FORCEWAKE_GT_GEN9_REG 0xA188；
 *                     i915 gt/intel_gt_regs.h FORCEWAKE_MT 0xA188。
 *   注意：Gen9 的 0xA188 是 GT 域（blitter 归属该域），并不是渲染域
 *   （渲染域是 0xA278 / ack 0x0D84），所以 Gen9 也必须用 0xA188。
 *
 * GGTT：表项起点 = GTTMMADR(BAR0) 长度的一半。
 *   来源：Intel HSW PRM Volume 12 GTTMMADR 条目
 *         "4MB combined: 2MB MMIO + 2MB GTT, GTTADR begins at 2MB"；
 *         Intel 6th Gen Datasheet：16MB combined，2MB MMIO + 6MB 保留
 *         + 8MB GTT。于是 Gen6/7/7.5 落在 +2MB，Gen8/9 落在 +8MB。
 *   这里不直接写死偏移，而是运行期用 PIPE_SURF 指向的 GPU 地址
 *   反查 GGTT，必须解出 VBE 帧缓冲的物理地址才采信（见 ggtt_locate）。
 *
 * PTE：
 *   Gen6/7   32 位：bit0 有效，bit11:4 存物理地址 39:32，
 *            bit2:1 = 01 表示 uncached。
 *            来源：i915 gt/intel_gtt.h GEN6_GTT_ADDR_ENCODE /
 *                  GEN6_PTE_UNCACHED / GEN6_PTE_VALID
 *   Gen7.5   32 位：bit0 有效，bit10:4 存物理地址 38:32，
 *            缓存位全 0 即 uncached。
 *            来源：同文件 HSW_GTT_ADDR_ENCODE / HSW_PTE_UNCACHED
 *   Gen8/9   64 位：bit0 有效，bit1 读写，bit7:3 为 PPAT，
 *            0x18(PWT|PCD) = uncached，物理地址 bit39:12。
 *            来源：同文件 GEN8_PAGE_PRESENT / GEN8_PAGE_RW / PPAT_UNCACHED
 * ============================================================ */

/* BCS0（blitter）ring 寄存器，Gen6 起布局不变 */
#define BCS_RING_BASE       0x00022000u
#define RING_TAIL           0x30u
#define RING_HEAD           0x34u
#define RING_START          0x38u
#define RING_CTL            0x3Cu

/* forcewake 寄存器与位定义 */
#define FW_GEN6_SET         0x000A18Cu
#define FW_GEN6_ACK         0x00130090u
#define FW_MT_SET           0x000A188u
#define FW_MT_ACK           0x00130040u
#define FW_ACK_HSW          0x00130044u
#define ECOBUS_REG          0x000A180u
#define ECOBUS_GT_WAKE      (1u << 5)
#define FW_KERNEL           0x00000001u
#define FW_TIMEOUT_CYCLES   125000000ull   /* 约 50ms @2.5GHz */

#define RING_CTL_SIZE(sz)   ((sz) - 4096u)
#define RING_NR_PAGES       0x001FF000u
#define RING_VALID          0x00000001u
#define RING_ADDR_MASK      0x001FFFFCu

/* 扫描面寄存器（pipe A/B/C） */
#define PIPE_A_SURF         0x0007019Cu
#define PIPE_B_SURF         0x0007119Cu
#define PIPE_C_SURF         0x0007219Cu

/* Gen8/9 的 GGTT PTE 标志（i915 gen8_pte_encode） */
#define PTE_PRESENT         0x0000000000000001ull
#define PTE_RW              0x0000000000000002ull
#define PTE_UC              0x0000000000000018ull   /* PWT|PCD -> PPAT=3 */
#define PTE_PHYS_MASK       0x000000FFFFFFF000ull

/* Gen6/7/7.5 的 32 位 GGTT PTE 标志 */
#define PTE6_VALID          0x00000001u
#define PTE6_UNCACHED       0x00000002u   /* bit2:1 = 01 */
#define PTE6_ADDR_MASK      0xFFFFF000u

/* 2D 命令长度字段 = dword 数 - 2 */
#define XY_COLOR_BLT_LEN    4u
#define XY_SRC_COPY_BLT_LEN 6u

#define GPU_RING_BYTES      65536u
#define GPU_RING_PAGES      (GPU_RING_BYTES / 4096u)

/* ring 等待上限：约 0.3 秒（2.5GHz 下 8 亿周期） */
#define GPU_TIMEOUT_CYCLES  800000000ull

#define IA32_PAT            0x00000277u
#define IA32_MTRRCAP        0x000000FEu
#define IA32_MTRR_DEF_TYPE  0x000002FFu
#define IA32_MTRR_PHYSBASE0 0x00000200u

#define PAGE_INVLPG(v)      __asm__ volatile ("invlpg (%0)" :: "r"((void *)(uintptr_t)(v)) : "memory")

/* ============================================================
 * 状态
 * ============================================================ */

static gpu_info_t g_info;
static int        g_ready;
static int        g_busy;
static volatile int g_disabled;

/* 当前选中的后端（GPU_BACKEND_*），gpu_init 时确定，运行期不变 */
static int        g_backend;

/* virtio 后端在降级时可能已经把扫描输出交还 VGA，此时 backbuffer
 * 的最新内容还没进 VGA 帧缓冲。这里记一个一次性请求，让 vbe 在
 * 下一帧做整屏 CPU 重画，避免屏幕上残留 GPU 时代的半帧内容。 */
static volatile int g_full_swap_request;

static uint32_t   g_mmio;          /* BAR0 物理/虚拟（恒等映射） */
static uint32_t   g_bar_bytes;     /* BAR0 实际长度，PCI BAR 探测得到 */
static uint8_t    g_gen;           /* GPU_GEN_*，PCI 探测时确定 */
static uint8_t    g_pte_bytes;     /* GGTT 表项宽度：4=Gen6~7.5，8=Gen8+ */
static uint32_t   g_ggtt_base;     /* GGTT 表在 BAR0 内的偏移 */
static uint32_t   g_ggtt_entries;  /* GGTT 表项数量 */
static uint32_t   g_ggtt_top;      /* 自顶向下分配的游标（不含） */
static uint32_t   g_surf[3];       /* PIPE_A/B/C_SURF 快照，用于定位 GGTT */
static uint32_t   g_fw_set;        /* 实际使用的 forcewake set 寄存器 */
static uint32_t   g_fw_ack;        /* 对应的 ack 寄存器 */
static int        g_fw_masked;     /* 1 = 掩码写（高 16 位是掩码） */

static uint32_t  *g_ring_mem;      /* CPU 侧 ring 指针（恒等映射） */
static uint32_t   g_ring_tail;     /* 下一次写入偏移 */

static uint32_t   g_scratch_a;     /* 自测页 A 物理地址 */
static uint32_t   g_scratch_b;
static uint32_t   g_scratch_va_a;
static uint32_t   g_scratch_va_b;
static int        g_fw_held;

/* ============================================================
 * 基础工具
 * ============================================================ */

/* 代际判断一律走显式比较：GPU_GEN_7_5 的数值是 75，
 * 直接写 g_gen >= GPU_GEN_8 会把 Haswell 误判成 Gen8 之后。 */
static int gpu_gen_wide_pte(uint8_t gen) {
    return gen == GPU_GEN_8 || gen == GPU_GEN_9;
}

static uint64_t gpu_rdmsr(uint32_t msr) {
    uint32_t lo, hi;
    __asm__ volatile ("rdmsr" : "=a"(lo), "=d"(hi) : "c"(msr));
    return ((uint64_t)hi << 32) | (uint64_t)lo;
}

static void gpu_wrmsr(uint32_t msr, uint64_t value) {
    uint32_t lo = (uint32_t)value;
    uint32_t hi = (uint32_t)(value >> 32);
    __asm__ volatile ("wrmsr" :: "c"(msr), "a"(lo), "d"(hi));
}

static uint64_t gpu_rdtsc(void) {
    uint32_t lo, hi;
    __asm__ volatile ("rdtsc" : "=a"(lo), "=d"(hi));
    return ((uint64_t)hi << 32) | (uint64_t)lo;
}

static void gpu_mfence(void) {
    __asm__ volatile ("mfence" ::: "memory");
}

static void gpu_wbinvd(void) {
    __asm__ volatile ("wbinvd" ::: "memory");
}

static int gpu_cpu_has_pat(void) {
    uint32_t a, b, c, d;
    __asm__ volatile ("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d)
                      : "a"(1u), "c"(0u));
    (void)a; (void)b; (void)c;
    return (d & (1u << 16)) != 0;
}

/* 把 [addr, addr+bytes) 涉及的每个 64 字节缓存行写回并失效。
 * 不在这里 mfence：批量刷新后由调用方统一加屏障。 */
static void gpu_clflush_range(const void *addr, uint32_t bytes) {
    uintptr_t p = (uintptr_t)addr & ~(uintptr_t)63u;
    uintptr_t end = (uintptr_t)addr + (uintptr_t)bytes;
    while (p < end) {
        __asm__ volatile ("clflush (%0)" :: "r"((void *)p) : "memory");
        p += 64u;
    }
}

/* ============================================================
 * MMIO / GGTT 访问
 * ============================================================ */

static uint32_t mmio_read(uint32_t off) {
    return *(volatile uint32_t *)(uintptr_t)(g_mmio + off);
}

static void mmio_write(uint32_t off, uint32_t value) {
    *(volatile uint32_t *)(uintptr_t)(g_mmio + off) = value;
}

/* 读出第 index 项原始 PTE（4 字节代际零扩展成 64 位，便于统一比较）。
 * 表项宽度由 g_pte_bytes 决定：Gen6~7.5 是 32 位，Gen8+ 是 64 位。 */
static uint64_t ggtt_read(uint32_t index) {
    uint32_t base = g_mmio + g_ggtt_base;
    if (g_pte_bytes == 4u) {
        return (uint64_t)(*(volatile uint32_t *)(uintptr_t)(base + index * 4u));
    }
    return *(volatile uint64_t *)(uintptr_t)(base + index * 8u);
}

static void ggtt_write(uint32_t index, uint64_t value) {
    uint32_t base = g_mmio + g_ggtt_base;
    if (g_pte_bytes == 4u) {
        *(volatile uint32_t *)(uintptr_t)(base + index * 4u) = (uint32_t)value;
        return;
    }
    *(volatile uint64_t *)(uintptr_t)(base + index * 8u) = value;
}

/* present 位跨代都是 bit0 */
static int ggtt_pte_present(uint64_t pte) {
    return (int)(pte & 1u);
}

/* 从 PTE 还原物理页帧（本内核只映射 4GB 以下，够用） */
static uint32_t ggtt_pte_phys(uint64_t pte) {
    if (g_pte_bytes == 4u) {
        return (uint32_t)(pte & PTE6_ADDR_MASK);
    }
    return (uint32_t)(pte & PTE_PHYS_MASK);
}

/* 按代际编码一个"指向 phys 的 uncached" PTE。
 * uncached 是刻意的：CPU 用 WB 写 backbuffer，提交前已经 clflush，
 * GPU 侧不再经过 LLC，读到的就是内存里的最新像素。 */
static uint64_t ggtt_pte_encode(uint32_t phys) {
    if (gpu_gen_wide_pte(g_gen)) {
        return ((uint64_t)phys & PTE_PHYS_MASK) |
               PTE_PRESENT | PTE_RW | PTE_UC;
    }
    if (g_gen == GPU_GEN_7_5) {
        /* Haswell：bit10:4 存物理地址 38:32，缓存位全 0 即 uncached */
        return (uint64_t)((phys & ~0xFFFu) |
                          (uint32_t)((phys >> 28) & 0x7F0u) |
                          PTE6_VALID);
    }
    /* Gen6/7：bit11:4 存物理地址 39:32，bit2:1 = 01 即 uncached */
    return (uint64_t)((phys & ~0xFFFu) |
                      (uint32_t)((phys >> 28) & 0xFF0u) |
                      PTE6_UNCACHED | PTE6_VALID);
}

/* ============================================================
 * forcewake
 * ------------------------------------------------------------
 * 按代际准备候选寄存器表，逐个尝试，谁的 ack 位亮起来就用谁。
 * 不猜 CPU 步进：Ivy Bridge 的早期步进与 C0 之后是两套机制，
 * 而 ack 位是硬件给的确定答案。
 * 成功返回 1 并一直持有到 gpu_shutdown；失败返回 0，仍然继续
 * 自测（有些固件本来就保持上电），由自测结果决定是否启用。
 * ============================================================ */

typedef struct {
    uint32_t set;
    uint32_t ack;
    uint8_t  masked;      /* 1 = 掩码写（高 16 位是掩码） */
    uint8_t  ecobus;      /* 1 = 请求前先置 ECOBUS bit5 */
} gpu_fw_cand_t;

/* Gen6：只有老式单寄存器 */
static const gpu_fw_cand_t g_fw_cand_gen6[] = {
    { FW_GEN6_SET, FW_GEN6_ACK, 0, 0 }
};

/* Gen7：C0 之后用 MT 机制，早期步进用老寄存器；顺序即优先级 */
static const gpu_fw_cand_t g_fw_cand_gen7[] = {
    { FW_MT_SET,   FW_MT_ACK,   1, 1 },
    { FW_GEN6_SET, FW_GEN6_ACK, 0, 0 }
};

/* Gen7.5 / Gen8 / Gen9：0xA188（GT 域）+ ack 0x130044 */
static const gpu_fw_cand_t g_fw_cand_late[] = {
    { FW_MT_SET, FW_ACK_HSW, 1, 0 }
};

static int gpu_fw_wait_ack(uint32_t ack_reg, uint32_t value) {
    uint64_t start = gpu_rdtsc();
    while ((mmio_read(ack_reg) & FW_KERNEL) != value) {
        if (gpu_rdtsc() - start > FW_TIMEOUT_CYCLES) {
            return 0;
        }
    }
    return 1;
}

static int gpu_fw_try(const gpu_fw_cand_t *c) {
    if (c->ecobus) {
        mmio_write(ECOBUS_REG, mmio_read(ECOBUS_REG) | ECOBUS_GT_WAKE);
    }

    if (c->masked) {
        mmio_write(c->set, FW_KERNEL | (FW_KERNEL << 16));
    } else {
        mmio_write(c->set, FW_KERNEL);
    }

    if (!gpu_fw_wait_ack(c->ack, FW_KERNEL)) {
        /* 失败就把刚写下去的请求撤掉，不给下一次尝试留半开的电源请求 */
        if (c->masked) {
            mmio_write(c->set, FW_KERNEL << 16);
        } else {
            mmio_write(c->set, mmio_read(c->set) & ~FW_KERNEL);
        }
        return 0;
    }

    g_fw_set = c->set;
    g_fw_ack = c->ack;
    g_fw_masked = c->masked ? 1 : 0;
    return 1;
}

static int gpu_forcewake_get(void) {
    const gpu_fw_cand_t *list = g_fw_cand_late;
    uint32_t count = sizeof(g_fw_cand_late) / sizeof(g_fw_cand_late[0]);

    if (g_gen == GPU_GEN_6) {
        list = g_fw_cand_gen6;
        count = sizeof(g_fw_cand_gen6) / sizeof(g_fw_cand_gen6[0]);
    } else if (g_gen == GPU_GEN_7) {
        list = g_fw_cand_gen7;
        count = sizeof(g_fw_cand_gen7) / sizeof(g_fw_cand_gen7[0]);
    }

    for (uint32_t i = 0; i < count; i++) {
        if (gpu_fw_try(&list[i])) {
            g_fw_held = 1;
            return 1;
        }
    }
    return 0;
}

static void gpu_forcewake_put(void) {
    if (!g_fw_held || g_fw_set == 0) {
        return;
    }

    if (g_fw_masked) {
        mmio_write(g_fw_set, FW_KERNEL << 16);
    } else {
        mmio_write(g_fw_set, mmio_read(g_fw_set) & ~FW_KERNEL);
    }

    /* 撤销后再等一次 ack 清零；超时也不再纠缠（已经是关机/降级路径） */
    (void)gpu_fw_wait_ack(g_fw_ack, 0);
    g_fw_held = 0;
}

/* ============================================================
 * PCI 配置空间
 * ============================================================ */

static uint32_t pci_read32(uint8_t bus, uint8_t slot, uint8_t func,
                           uint8_t off) {
    uint32_t addr = 0x80000000u |
                    ((uint32_t)bus << 16) |
                    ((uint32_t)slot << 11) |
                    ((uint32_t)func << 8) |
                    ((uint32_t)off & 0xFCu);
    outl(PCI_CFG_ADDR, addr);
    return inl(PCI_CFG_DATA);
}

static uint8_t pci_read8(uint8_t bus, uint8_t slot, uint8_t func,
                         uint8_t off) {
    uint32_t v = pci_read32(bus, slot, func, (uint8_t)(off & 0xFCu));
    return (uint8_t)((v >> ((off & 3u) * 8u)) & 0xFFu);
}

/* 读取一个 64 位内存 BAR；I/O BAR 或越界返回 0 */
static uint64_t pci_bar64(uint8_t bus, uint8_t slot, uint8_t func,
                          uint8_t off) {
    uint32_t lo = pci_read32(bus, slot, func, off);
    if (lo & 1u) {
        return 0;
    }
    uint64_t bar = (uint64_t)(lo & ~0x0Fu);
    uint32_t type = (lo >> 1) & 3u;
    if (type == 2u) {
        uint32_t hi = pci_read32(bus, slot, func, (uint8_t)(off + 4u));
        bar |= ((uint64_t)hi) << 32;
    }
    return bar;
}

/* 读 BAR 的实际长度：写全 1、读回掩码、再把原值写回去。
 * 返回 0 表示读不出来（I/O BAR 或设备不响应）。 */
static uint32_t pci_bar_size(uint8_t bus, uint8_t slot, uint8_t func,
                             uint8_t off) {
    uint32_t addr = 0x80000000u |
                    ((uint32_t)bus << 16) |
                    ((uint32_t)slot << 11) |
                    ((uint32_t)func << 8) |
                    ((uint32_t)off & 0xFCu);

    outl(PCI_CFG_ADDR, addr);
    uint32_t orig = inl(PCI_CFG_DATA);
    if (orig & 1u) {
        return 0;   /* I/O BAR，不是我们要的 */
    }

    outl(PCI_CFG_ADDR, addr);
    outl(PCI_CFG_DATA, 0xFFFFFFFFu);
    outl(PCI_CFG_ADDR, addr);
    uint32_t mask = inl(PCI_CFG_DATA);

    outl(PCI_CFG_ADDR, addr);
    outl(PCI_CFG_DATA, orig);

    if (mask == 0 || mask == 0xFFFFFFFFu) {
        return 0;
    }
    mask &= ~0x0Fu;
    if (mask == 0) {
        return 0;
    }
    return (~mask) + 1u;
}

/* 启动早期 tty 还没起来，kserial 的内容在没有串口的机器上看不到。
 * 这里把最近一条失败原因同时记进 g_info.err，事后用 gpu 命令能查。 */
static void gpu_note(const char *s) {
    uint32_t i = 0;
    kserial_puts("[gpu] ");
    kserial_puts(s);
    kserial_puts("\n");
    while (s[i] != '\0' && i + 1u < sizeof(g_info.err)) {
        g_info.err[i] = s[i];
        i++;
    }
    g_info.err[i] = '\0';
}

static void gpu_note_hex(const char *s, uint32_t value) {
    uint32_t i = 0;
    kserial_puts("[gpu] ");
    kserial_puts(s);
    kserial_puts(" ");
    kserial_hex32(value);
    kserial_puts("\n");
    while (s[i] != '\0' && i + 1u < sizeof(g_info.err) - 12u) {
        g_info.err[i] = s[i];
        i++;
    }
    /* 附一个 8 位十六进制，方便没有串口时在屏幕上读 */
    static const char hex[] = "0123456789ABCDEF";
    g_info.err[i++] = ' ';
    g_info.err[i++] = '0';
    g_info.err[i++] = 'x';
    for (int shift = 28; shift >= 0; shift -= 4) {
        g_info.err[i++] = hex[(value >> shift) & 0xFu];
    }
    g_info.err[i] = '\0';
}

/* ============================================================
 * 设备名称表
 * ------------------------------------------------------------
 * 只列 Gen6 ~ Gen9.5 的核显。设备 ID 与代际的对应关系全部取自
 * Linux i915 的 i915_pciids.h（INTEL_SNB_IDS / IVB_IDS / HSW_IDS /
 * BDW_IDS / SKL_IDS / KBL_IDS / CFL_*），不自己编号段。
 * 不认识的 Intel 显示设备一律不启用 blitter：Gen11 及以后的
 * forcewake 域与 ring 语义不同，盲发命令有把引擎弄挂的风险。
 * ============================================================ */

typedef struct {
    uint16_t id;
    uint8_t  gen;
    const char *name;
} gpu_id_entry_t;

#define GPU_ID(id, gen, name) { (uint16_t)(id), (uint8_t)(gen), (name) }

static const gpu_id_entry_t g_gpu_ids[] = {
    /* ---- Gen6 Sandy Bridge ---- */
    GPU_ID(0x0102, GPU_GEN_6, "Intel HD Graphics 2000/3000 (Sandy Bridge)"),
    GPU_ID(0x0106, GPU_GEN_6, "Intel HD Graphics 2000/3000 (Sandy Bridge)"),
    GPU_ID(0x010A, GPU_GEN_6, "Intel HD Graphics 2000/3000 (Sandy Bridge)"),
    GPU_ID(0x0112, GPU_GEN_6, "Intel HD Graphics 2000/3000 (Sandy Bridge)"),
    GPU_ID(0x0116, GPU_GEN_6, "Intel HD Graphics 2000/3000 (Sandy Bridge)"),
    GPU_ID(0x0122, GPU_GEN_6, "Intel HD Graphics 2000/3000 (Sandy Bridge)"),
    GPU_ID(0x0126, GPU_GEN_6, "Intel HD Graphics 2000/3000 (Sandy Bridge)"),

    /* ---- Gen7 Ivy Bridge ---- */
    GPU_ID(0x0152, GPU_GEN_7, "Intel HD Graphics 2500/4000 (Ivy Bridge)"),
    GPU_ID(0x0156, GPU_GEN_7, "Intel HD Graphics 2500/4000 (Ivy Bridge)"),
    GPU_ID(0x015A, GPU_GEN_7, "Intel HD Graphics 2500/4000 (Ivy Bridge)"),
    GPU_ID(0x0162, GPU_GEN_7, "Intel HD Graphics 2500/4000 (Ivy Bridge)"),
    GPU_ID(0x0166, GPU_GEN_7, "Intel HD Graphics 2500/4000 (Ivy Bridge)"),
    GPU_ID(0x016A, GPU_GEN_7, "Intel HD Graphics 2500/4000 (Ivy Bridge)"),

    /* ---- Gen7.5 Haswell ---- */
    GPU_ID(0x0402, GPU_GEN_7_5, "Intel HD Graphics 4200-5200 (Haswell)"),
    GPU_ID(0x0406, GPU_GEN_7_5, "Intel HD Graphics 4200-5200 (Haswell)"),
    GPU_ID(0x040A, GPU_GEN_7_5, "Intel HD Graphics 4200-5200 (Haswell)"),
    GPU_ID(0x040B, GPU_GEN_7_5, "Intel HD Graphics 4200-5200 (Haswell)"),
    GPU_ID(0x040E, GPU_GEN_7_5, "Intel HD Graphics 4200-5200 (Haswell)"),
    GPU_ID(0x0412, GPU_GEN_7_5, "Intel HD Graphics 4200-5200 (Haswell)"),
    GPU_ID(0x0416, GPU_GEN_7_5, "Intel HD Graphics 4200-5200 (Haswell)"),
    GPU_ID(0x041A, GPU_GEN_7_5, "Intel HD Graphics 4200-5200 (Haswell)"),
    GPU_ID(0x041B, GPU_GEN_7_5, "Intel HD Graphics 4200-5200 (Haswell)"),
    GPU_ID(0x041E, GPU_GEN_7_5, "Intel HD Graphics 4200-5200 (Haswell)"),
    GPU_ID(0x0422, GPU_GEN_7_5, "Intel HD Graphics 4200-5200 (Haswell)"),
    GPU_ID(0x0426, GPU_GEN_7_5, "Intel HD Graphics 4200-5200 (Haswell)"),
    GPU_ID(0x042A, GPU_GEN_7_5, "Intel HD Graphics 4200-5200 (Haswell)"),
    GPU_ID(0x042B, GPU_GEN_7_5, "Intel HD Graphics 4200-5200 (Haswell)"),
    GPU_ID(0x042E, GPU_GEN_7_5, "Intel HD Graphics 4200-5200 (Haswell)"),
    GPU_ID(0x0A02, GPU_GEN_7_5, "Intel HD Graphics 4200-5200 (Haswell)"),
    GPU_ID(0x0A06, GPU_GEN_7_5, "Intel HD Graphics 4200-5200 (Haswell)"),
    GPU_ID(0x0A0A, GPU_GEN_7_5, "Intel HD Graphics 4200-5200 (Haswell)"),
    GPU_ID(0x0A0B, GPU_GEN_7_5, "Intel HD Graphics 4200-5200 (Haswell)"),
    GPU_ID(0x0A0E, GPU_GEN_7_5, "Intel HD Graphics 4200-5200 (Haswell)"),
    GPU_ID(0x0A12, GPU_GEN_7_5, "Intel HD Graphics 4200-5200 (Haswell)"),
    GPU_ID(0x0A16, GPU_GEN_7_5, "Intel HD Graphics 4200-5200 (Haswell)"),
    GPU_ID(0x0A1A, GPU_GEN_7_5, "Intel HD Graphics 4200-5200 (Haswell)"),
    GPU_ID(0x0A1B, GPU_GEN_7_5, "Intel HD Graphics 4200-5200 (Haswell)"),
    GPU_ID(0x0A1E, GPU_GEN_7_5, "Intel HD Graphics 4200-5200 (Haswell)"),
    GPU_ID(0x0A22, GPU_GEN_7_5, "Intel HD Graphics 4200-5200 (Haswell)"),
    GPU_ID(0x0A26, GPU_GEN_7_5, "Intel HD Graphics 4200-5200 (Haswell)"),
    GPU_ID(0x0A2A, GPU_GEN_7_5, "Intel HD Graphics 4200-5200 (Haswell)"),
    GPU_ID(0x0A2B, GPU_GEN_7_5, "Intel HD Graphics 4200-5200 (Haswell)"),
    GPU_ID(0x0A2E, GPU_GEN_7_5, "Intel HD Graphics 4200-5200 (Haswell)"),
    GPU_ID(0x0C02, GPU_GEN_7_5, "Intel HD Graphics 4200-5200 (Haswell)"),
    GPU_ID(0x0C06, GPU_GEN_7_5, "Intel HD Graphics 4200-5200 (Haswell)"),
    GPU_ID(0x0C0A, GPU_GEN_7_5, "Intel HD Graphics 4200-5200 (Haswell)"),
    GPU_ID(0x0C0B, GPU_GEN_7_5, "Intel HD Graphics 4200-5200 (Haswell)"),
    GPU_ID(0x0C0E, GPU_GEN_7_5, "Intel HD Graphics 4200-5200 (Haswell)"),
    GPU_ID(0x0C12, GPU_GEN_7_5, "Intel HD Graphics 4200-5200 (Haswell)"),
    GPU_ID(0x0C16, GPU_GEN_7_5, "Intel HD Graphics 4200-5200 (Haswell)"),
    GPU_ID(0x0C1A, GPU_GEN_7_5, "Intel HD Graphics 4200-5200 (Haswell)"),
    GPU_ID(0x0C1B, GPU_GEN_7_5, "Intel HD Graphics 4200-5200 (Haswell)"),
    GPU_ID(0x0C1E, GPU_GEN_7_5, "Intel HD Graphics 4200-5200 (Haswell)"),
    GPU_ID(0x0C22, GPU_GEN_7_5, "Intel HD Graphics 4200-5200 (Haswell)"),
    GPU_ID(0x0C26, GPU_GEN_7_5, "Intel HD Graphics 4200-5200 (Haswell)"),
    GPU_ID(0x0C2A, GPU_GEN_7_5, "Intel HD Graphics 4200-5200 (Haswell)"),
    GPU_ID(0x0C2B, GPU_GEN_7_5, "Intel HD Graphics 4200-5200 (Haswell)"),
    GPU_ID(0x0C2E, GPU_GEN_7_5, "Intel HD Graphics 4200-5200 (Haswell)"),
    GPU_ID(0x0D02, GPU_GEN_7_5, "Intel HD Graphics 4200-5200 (Haswell)"),
    GPU_ID(0x0D06, GPU_GEN_7_5, "Intel HD Graphics 4200-5200 (Haswell)"),
    GPU_ID(0x0D0A, GPU_GEN_7_5, "Intel HD Graphics 4200-5200 (Haswell)"),
    GPU_ID(0x0D0B, GPU_GEN_7_5, "Intel HD Graphics 4200-5200 (Haswell)"),
    GPU_ID(0x0D0E, GPU_GEN_7_5, "Intel HD Graphics 4200-5200 (Haswell)"),
    GPU_ID(0x0D12, GPU_GEN_7_5, "Intel HD Graphics 4200-5200 (Haswell)"),
    GPU_ID(0x0D16, GPU_GEN_7_5, "Intel HD Graphics 4200-5200 (Haswell)"),
    GPU_ID(0x0D1A, GPU_GEN_7_5, "Intel HD Graphics 4200-5200 (Haswell)"),
    GPU_ID(0x0D1B, GPU_GEN_7_5, "Intel HD Graphics 4200-5200 (Haswell)"),
    GPU_ID(0x0D1E, GPU_GEN_7_5, "Intel HD Graphics 4200-5200 (Haswell)"),
    GPU_ID(0x0D22, GPU_GEN_7_5, "Intel HD Graphics 4200-5200 (Haswell)"),
    GPU_ID(0x0D26, GPU_GEN_7_5, "Intel HD Graphics 4200-5200 (Haswell)"),
    GPU_ID(0x0D2A, GPU_GEN_7_5, "Intel HD Graphics 4200-5200 (Haswell)"),
    GPU_ID(0x0D2B, GPU_GEN_7_5, "Intel HD Graphics 4200-5200 (Haswell)"),
    GPU_ID(0x0D2E, GPU_GEN_7_5, "Intel HD Graphics 4200-5200 (Haswell)"),

    /* ---- Gen8 Broadwell ---- */
    GPU_ID(0x1602, GPU_GEN_8, "Intel HD/Iris Graphics (Broadwell)"),
    GPU_ID(0x1606, GPU_GEN_8, "Intel HD/Iris Graphics (Broadwell)"),
    GPU_ID(0x160A, GPU_GEN_8, "Intel HD/Iris Graphics (Broadwell)"),
    GPU_ID(0x160B, GPU_GEN_8, "Intel HD/Iris Graphics (Broadwell)"),
    GPU_ID(0x160D, GPU_GEN_8, "Intel HD/Iris Graphics (Broadwell)"),
    GPU_ID(0x160E, GPU_GEN_8, "Intel HD/Iris Graphics (Broadwell)"),
    GPU_ID(0x1612, GPU_GEN_8, "Intel HD/Iris Graphics (Broadwell)"),
    GPU_ID(0x1616, GPU_GEN_8, "Intel HD/Iris Graphics (Broadwell)"),
    GPU_ID(0x161A, GPU_GEN_8, "Intel HD/Iris Graphics (Broadwell)"),
    GPU_ID(0x161B, GPU_GEN_8, "Intel HD/Iris Graphics (Broadwell)"),
    GPU_ID(0x161D, GPU_GEN_8, "Intel HD/Iris Graphics (Broadwell)"),
    GPU_ID(0x161E, GPU_GEN_8, "Intel HD/Iris Graphics (Broadwell)"),
    GPU_ID(0x1622, GPU_GEN_8, "Intel HD/Iris Graphics (Broadwell)"),
    GPU_ID(0x1626, GPU_GEN_8, "Intel HD/Iris Graphics (Broadwell)"),
    GPU_ID(0x162A, GPU_GEN_8, "Intel HD/Iris Graphics (Broadwell)"),
    GPU_ID(0x162B, GPU_GEN_8, "Intel HD/Iris Graphics (Broadwell)"),
    GPU_ID(0x162D, GPU_GEN_8, "Intel HD/Iris Graphics (Broadwell)"),
    GPU_ID(0x162E, GPU_GEN_8, "Intel HD/Iris Graphics (Broadwell)"),

    /* ---- Gen9 Skylake ---- */
    GPU_ID(0x1902, GPU_GEN_9, "Intel HD Graphics 510-580 (Skylake)"),
    GPU_ID(0x1906, GPU_GEN_9, "Intel HD Graphics 510-580 (Skylake)"),
    GPU_ID(0x190A, GPU_GEN_9, "Intel HD Graphics 510-580 (Skylake)"),
    GPU_ID(0x190B, GPU_GEN_9, "Intel HD Graphics 510-580 (Skylake)"),
    GPU_ID(0x190E, GPU_GEN_9, "Intel HD Graphics 510-580 (Skylake)"),
    GPU_ID(0x1912, GPU_GEN_9, "Intel HD Graphics 510-580 (Skylake)"),
    GPU_ID(0x1913, GPU_GEN_9, "Intel HD Graphics 510-580 (Skylake)"),
    GPU_ID(0x1915, GPU_GEN_9, "Intel HD Graphics 510-580 (Skylake)"),
    GPU_ID(0x1916, GPU_GEN_9, "Intel HD Graphics 510-580 (Skylake)"),
    GPU_ID(0x1917, GPU_GEN_9, "Intel HD Graphics 510-580 (Skylake)"),
    GPU_ID(0x191A, GPU_GEN_9, "Intel HD Graphics 510-580 (Skylake)"),
    GPU_ID(0x191B, GPU_GEN_9, "Intel HD Graphics 510-580 (Skylake)"),
    GPU_ID(0x191D, GPU_GEN_9, "Intel HD Graphics 510-580 (Skylake)"),
    GPU_ID(0x191E, GPU_GEN_9, "Intel HD Graphics 510-580 (Skylake)"),
    GPU_ID(0x1921, GPU_GEN_9, "Intel HD Graphics 510-580 (Skylake)"),
    GPU_ID(0x1923, GPU_GEN_9, "Intel HD Graphics 510-580 (Skylake)"),
    GPU_ID(0x1926, GPU_GEN_9, "Intel HD Graphics 510-580 (Skylake)"),
    GPU_ID(0x1927, GPU_GEN_9, "Intel HD Graphics 510-580 (Skylake)"),
    GPU_ID(0x192A, GPU_GEN_9, "Intel HD Graphics 510-580 (Skylake)"),
    GPU_ID(0x192B, GPU_GEN_9, "Intel HD Graphics 510-580 (Skylake)"),
    GPU_ID(0x192D, GPU_GEN_9, "Intel HD Graphics 510-580 (Skylake)"),
    GPU_ID(0x1932, GPU_GEN_9, "Intel HD Graphics 510-580 (Skylake)"),
    GPU_ID(0x193A, GPU_GEN_9, "Intel HD Graphics 510-580 (Skylake)"),
    GPU_ID(0x193B, GPU_GEN_9, "Intel HD Graphics 510-580 (Skylake)"),
    GPU_ID(0x193D, GPU_GEN_9, "Intel HD Graphics 510-580 (Skylake)"),

    /* ---- Gen9 Kaby Lake / Amber Lake ---- */
    GPU_ID(0x5902, GPU_GEN_9, "Intel HD/UHD Graphics 6xx (Kaby Lake)"),
    GPU_ID(0x5906, GPU_GEN_9, "Intel HD/UHD Graphics 6xx (Kaby Lake)"),
    GPU_ID(0x5908, GPU_GEN_9, "Intel HD/UHD Graphics 6xx (Kaby Lake)"),
    GPU_ID(0x590A, GPU_GEN_9, "Intel HD/UHD Graphics 6xx (Kaby Lake)"),
    GPU_ID(0x590B, GPU_GEN_9, "Intel HD/UHD Graphics 6xx (Kaby Lake)"),
    GPU_ID(0x590E, GPU_GEN_9, "Intel HD/UHD Graphics 6xx (Kaby Lake)"),
    GPU_ID(0x5912, GPU_GEN_9, "Intel HD/UHD Graphics 6xx (Kaby Lake)"),
    GPU_ID(0x5913, GPU_GEN_9, "Intel HD/UHD Graphics 6xx (Kaby Lake)"),
    GPU_ID(0x5915, GPU_GEN_9, "Intel HD/UHD Graphics 6xx (Kaby Lake)"),
    GPU_ID(0x5916, GPU_GEN_9, "Intel HD/UHD Graphics 6xx (Kaby Lake)"),
    GPU_ID(0x5917, GPU_GEN_9, "Intel HD/UHD Graphics 6xx (Kaby Lake)"),
    GPU_ID(0x591A, GPU_GEN_9, "Intel HD/UHD Graphics 6xx (Kaby Lake)"),
    GPU_ID(0x591B, GPU_GEN_9, "Intel HD/UHD Graphics 6xx (Kaby Lake)"),
    GPU_ID(0x591C, GPU_GEN_9, "Intel HD/UHD Graphics 6xx (Kaby Lake)"),
    GPU_ID(0x591D, GPU_GEN_9, "Intel HD/UHD Graphics 6xx (Kaby Lake)"),
    GPU_ID(0x591E, GPU_GEN_9, "Intel HD/UHD Graphics 6xx (Kaby Lake)"),
    GPU_ID(0x5921, GPU_GEN_9, "Intel HD/UHD Graphics 6xx (Kaby Lake)"),
    GPU_ID(0x5923, GPU_GEN_9, "Intel HD/UHD Graphics 6xx (Kaby Lake)"),
    GPU_ID(0x5926, GPU_GEN_9, "Intel HD/UHD Graphics 6xx (Kaby Lake)"),
    GPU_ID(0x5927, GPU_GEN_9, "Intel HD/UHD Graphics 6xx (Kaby Lake)"),
    GPU_ID(0x593B, GPU_GEN_9, "Intel HD/UHD Graphics 6xx (Kaby Lake)"),
    GPU_ID(0x87C0, GPU_GEN_9, "Intel HD/UHD Graphics 6xx (Kaby Lake)"),

    /* ---- Gen9.5 Coffee Lake（只收已核对过的 ID） ---- */
    GPU_ID(0x3E91, GPU_GEN_9, "Intel UHD Graphics 630 (Coffee Lake)"),
    GPU_ID(0x3E92, GPU_GEN_9, "Intel UHD Graphics 630 (Coffee Lake)"),
    GPU_ID(0x3E94, GPU_GEN_9, "Intel UHD Graphics 630 (Coffee Lake)"),
    GPU_ID(0x3E96, GPU_GEN_9, "Intel UHD Graphics 630 (Coffee Lake)"),
    GPU_ID(0x3E9B, GPU_GEN_9, "Intel UHD Graphics 630 (Coffee Lake)"),
    GPU_ID(0x87CA, GPU_GEN_9, "Intel UHD Graphics 630 (Coffee Lake)")
};

static const gpu_id_entry_t *gpu_id_lookup(uint16_t id) {
    uint32_t count = (uint32_t)(sizeof(g_gpu_ids) / sizeof(g_gpu_ids[0]));
    for (uint32_t i = 0; i < count; i++) {
        if (g_gpu_ids[i].id == id) {
            return &g_gpu_ids[i];
        }
    }
    return 0;
}

const char *gpu_gen_label(uint8_t gen) {
    switch (gen) {
    case GPU_GEN_6:   return "6";
    case GPU_GEN_7:   return "7";
    case GPU_GEN_7_5: return "7.5";
    case GPU_GEN_8:   return "8";
    case GPU_GEN_9:   return "9";
    default:          return "n/a";
    }
}

/* ============================================================
 * MTRR 诊断（只读）
 * ------------------------------------------------------------
 * 不做任何 MTRR 修改。只把 LFB 区间当前的有效内存类型算出来，
 * 用于解释"为什么 PAT 的 WC 可能不生效"。类型编码：
 * 0=UC, 1=WC, 4=WT, 6=WB。
 * ============================================================ */

static uint32_t mtrr_decode_size(uint64_t mask) {
    uint64_t m = mask & 0x0000000FFFFFF000ull;
    if (m == 0) {
        return 0;
    }
    uint32_t low = (uint32_t)(m & 0xFFFFFFFFu);
    if (low == 0) {
        return 0;   /* 覆盖 4GB 以上，本机不会用到 */
    }
    uint32_t lsb = (uint32_t)__builtin_ctz(low);
    if (lsb < 12u || lsb >= 32u) {
        return 0;
    }
    return 1u << lsb;
}

static int mtrr_type_for(uint32_t phys) {
    uint64_t cap = gpu_rdmsr(IA32_MTRRCAP);
    uint32_t count = (uint32_t)(cap & 0xFFu);
    if (count > 16u) {
        count = 16u;
    }

    int result = -1;

    for (uint32_t i = 0; i < count; i++) {
        uint64_t base_msr = gpu_rdmsr(IA32_MTRR_PHYSBASE0 + i * 2u);
        uint64_t mask_msr = gpu_rdmsr(IA32_MTRR_PHYSBASE0 + i * 2u + 1u);

        if ((mask_msr & (1ull << 11)) == 0) {
            continue;   /* 该项未启用 */
        }

        uint32_t type = (uint32_t)(base_msr & 0xFFu);
        uint32_t base = (uint32_t)(base_msr & 0xFFFFF000u);
        uint32_t size = mtrr_decode_size(mask_msr);
        if (size == 0) {
            continue;
        }
        if (phys < base || phys - base >= size) {
            continue;
        }

        if (type == 0u) {           /* UC 优先级最高 */
            return 0;
        }
        if (type == 4u && result != 0) {
            result = 4;
        } else if (type == 1u && result != 0 && result != 4) {
            result = 1;
        } else if (type == 6u && result < 0) {
            result = 6;
        }
    }

    if (result < 0) {
        uint64_t def = gpu_rdmsr(IA32_MTRR_DEF_TYPE);
        result = (int)(def & 0x7u);
    }
    return result;
}

/* ============================================================
 * 页表缓存属性
 * ------------------------------------------------------------
 * 4GB 恒等映射使用 2MB 大页，PD 基址 0x72000，每个 PDPT 项
 * 一张 4KB 的 PD。这里只改覆盖目标物理区间的 PD 项：
 *   MMIO：PAT=0, PCD=1, PWT=1 -> 索引 3 -> UC
 *   LFB ：PAT=1, PCD=0, PWT=0 -> 索引 4 -> WC（需要先改 PAT MSR）
 * 修改后对每个 2MB 区间 invlpg，最后 wbinvd 一次。
 * ============================================================ */

static void gpu_set_range_cache(uint32_t phys, uint32_t bytes,
                                uint32_t pat_bit, uint32_t pcd, uint32_t pwt) {
    uint32_t start = phys & ~0x1FFFFFu;

    /* 用 64 位算尾部，避免 BAR 贴近 4GB 时 32 位回绕成 0 导致整段漏设 */
    uint64_t end64 = ((uint64_t)phys + (uint64_t)bytes + 0x1FFFFFull) &
                     ~0x1FFFFFull;
    if (end64 > 0x100000000ull) {
        end64 = 0x100000000ull;
    }

    for (uint64_t p = (uint64_t)start; p < end64; p += 0x200000ull) {
        uint32_t pdpt = (uint32_t)((p >> 30) & 3u);
        uint32_t pdi = (uint32_t)((p >> 21) & 0x1FFu);
        uint64_t *pd = (uint64_t *)(uintptr_t)(0x72000u + pdpt * 4096u);
        uint64_t entry = pd[pdi];

        /* 只处理 present 且 PS=1 的 2MB 大页 */
        if ((entry & 0x81ull) != 0x81ull) {
            continue;
        }

        entry &= ~((1ull << 3) | (1ull << 4) | (1ull << 12));
        entry |= ((uint64_t)pwt << 3);
        entry |= ((uint64_t)pcd << 4);
        entry |= ((uint64_t)pat_bit << 12);
        pd[pdi] = entry;
        PAGE_INVLPG((uint32_t)p);
    }
}

/* ============================================================
 * 扫描面 GPU 地址与 GGTT 表定位
 * ------------------------------------------------------------
 * PIPEx_SURF 里存的是 GGTT 地址。读出后反查 GGTT[va>>12] 的
 * 物理地址，必须和 VBE 报告的 framebuffer 一致才采信。
 *
 * GTTADR 在 BAR0 内的偏移按代际是"BAR 长度的一半"：
 *   Gen6/7/7.5  BAR 4MB -> +2MB
 *   Gen8/9      BAR 16MB -> +8MB
 * 但固件可能给一个缩水的 BAR，所以这里不写死偏移，而是把
 * 几个候选起点挨个试，用"PIPE_SURF 能不能解出 VBE 帧缓冲"
 * 作为唯一判据——能解出来就证明表项宽度、偏移都对了。
 * ============================================================ */

static int ggtt_matches(uint32_t gpu_va, uint32_t phys) {
    if (gpu_va == 0 || g_ggtt_entries == 0) {
        return 0;
    }
    uint32_t index = gpu_va >> 12;
    if (index >= g_ggtt_entries) {
        return 0;
    }
    uint64_t pte = ggtt_read(index);
    if (!ggtt_pte_present(pte)) {
        return 0;
    }
    return ggtt_pte_phys(pte) == (phys & 0xFFFFF000u);
}

/* 在给定表起点下，检查三个 pipe 的扫描面能不能对上帧缓冲 */
static int ggtt_table_usable(uint32_t base, uint32_t phys) {
    if (base + 4096u > g_bar_bytes) {
        return 0;
    }
    g_ggtt_base = base;
    for (int i = 0; i < 3; i++) {
        if (g_surf[i] && ggtt_matches(g_surf[i], phys)) {
            return 1;
        }
    }
    return 0;
}

/* 逐个候选起点验证；成功返回 1，并把 g_ggtt_base 定为验证通过的那个 */
static int ggtt_locate(uint32_t phys) {
    uint32_t half = g_bar_bytes / 2u;
    uint32_t cand[4];
    uint32_t count = 0;

    cand[count++] = half;             /* 官方切分：BAR 的一半 */
    if (gpu_gen_wide_pte(g_gen)) {
        cand[count++] = 0x00800000u;  /* Gen8/9 的 16MB BAR 切分点 */
    } else {
        cand[count++] = 0x00200000u;  /* Gen6~7.5 的 4MB BAR 切分点 */
    }
    cand[count++] = 0x00000000u;
    cand[count++] = gpu_gen_wide_pte(g_gen) ? 0x00200000u : 0x00800000u;

    for (uint32_t i = 0; i < count; i++) {
        if (i > 0 && cand[i] == cand[0]) {
            continue;
        }
        if (ggtt_table_usable(cand[i], phys)) {
            /* 表区可能比"BAR 的一半"小（固件缩水），按实际剩余空间收敛项数 */
            uint32_t avail = (g_bar_bytes - g_ggtt_base) / g_pte_bytes;
            if (avail != 0 && g_ggtt_entries > avail) {
                g_ggtt_entries = avail;
            }
            return 1;
        }
    }
    g_ggtt_base = half;
    return 0;
}

static uint32_t gpu_find_lfb_va(uint32_t phys) {
    for (int i = 0; i < 3; i++) {
        if (g_surf[i] && ggtt_matches(g_surf[i], phys)) {
            return g_surf[i] & 0xFFFFF000u;
        }
    }

    uint32_t guess = phys & 0xFFFFF000u;
    if (ggtt_matches(guess, phys)) {
        return guess;
    }

    /* 扫描前 512MB GGTT；只做一次，失败就回退。
     * Gen6/7 的表项只有 32 位，扫描步进同样是"每项一个 GPU 页"。 */
    uint32_t limit = g_ggtt_entries;
    if (limit > 0x00020000u) {
        limit = 0x00020000u;
    }
    for (uint32_t i = 1; i < limit; i++) {
        uint64_t pte = ggtt_read(i);
        if (!ggtt_pte_present(pte)) {
            continue;
        }
        if (ggtt_pte_phys(pte) == (phys & 0xFFFFF000u)) {
            return i << 12;
        }
    }
    return 0;
}

/* ============================================================
 * GGTT 分配
 * ------------------------------------------------------------
 * 自顶向下找空段。BIOS 通常把 stolen/framebuffer 放在低位 GPU
 * 地址，尾部基本是空的；即使撞上已占用项也会跳过，不会覆盖别人
 * 的映射。Gen7 的 GGTT 只有 2GB（512K 项），所以不能用固定
 * "从 2GB 开始"的老做法。
 * ============================================================ */

static int ggtt_alloc(uint32_t pages, uint32_t *out_index) {
    if (pages == 0 || pages > g_ggtt_entries) {
        return 0;
    }

    uint32_t top = g_ggtt_top;
    if (top > g_ggtt_entries) {
        top = g_ggtt_entries;
    }

    while (top >= pages) {
        uint32_t start = top - pages;
        uint32_t k = 0;
        while (k < pages && !ggtt_pte_present(ggtt_read(start + k))) {
            k++;
        }
        if (k == pages) {
            g_ggtt_top = start;
            *out_index = start;
            return 1;
        }
        /* start + k 是这一段里第一个被占用的表项，从它开始继续往下找 */
        top = start + k;
    }
    return 0;
}

static void ggtt_map(uint32_t index, uint32_t phys, uint32_t pages) {
    for (uint32_t k = 0; k < pages; k++) {
        ggtt_write(index + k, ggtt_pte_encode(phys + k * 4096u));
    }
}

static void ggtt_unmap(uint32_t index, uint32_t pages) {
    for (uint32_t k = 0; k < pages; k++) {
        ggtt_write(index + k, 0);
    }
}

/* 写进去再读回来，确认 GGTT 这一段真的可写、编码没被吞掉 */
static int ggtt_verify(uint32_t index, uint32_t phys, uint32_t pages) {
    if (pages == 0) {
        return 1;
    }
    for (uint32_t k = 0; k < pages; k++) {
        uint64_t want = ggtt_pte_encode(phys + k * 4096u);
        uint64_t got = ggtt_read(index + k);
        if (g_pte_bytes == 4u) {
            if ((uint32_t)got != (uint32_t)want) {
                return 0;
            }
        } else if (got != want) {
            return 0;
        }
        if (ggtt_pte_phys(got) != ((phys + k * 4096u) & 0xFFFFF000u)) {
            return 0;
        }
    }
    return 1;
}

/* ============================================================
 * BCS ring
 * ============================================================ */

static uint32_t ring_head(void) {
    return mmio_read(BCS_RING_BASE + RING_HEAD) & RING_ADDR_MASK;
}

static int ring_wait_idle(uint64_t timeout) {
    uint64_t start = gpu_rdtsc();
    for (;;) {
        if (ring_head() == (g_ring_tail & RING_ADDR_MASK)) {
            return 1;
        }
        if (gpu_rdtsc() - start > timeout) {
            return 0;
        }
    }
}

static int ring_setup(uint32_t ring_va) {
    /* 先停 ring，再写地址与 CTL；HEAD 归零后再使能 */
    mmio_write(BCS_RING_BASE + RING_CTL, 0);
    mmio_write(BCS_RING_BASE + RING_START, ring_va);
    mmio_write(BCS_RING_BASE + RING_HEAD, 0);
    mmio_write(BCS_RING_BASE + RING_TAIL, 0);

    uint32_t ctl = (RING_CTL_SIZE(GPU_RING_BYTES) & RING_NR_PAGES) | RING_VALID;
    mmio_write(BCS_RING_BASE + RING_CTL, ctl);

    /* 有些固件会让 HEAD 停在非零位置，读回来对齐一次 */
    uint32_t head = ring_head();
    g_ring_tail = head & RING_ADDR_MASK;
    mmio_write(BCS_RING_BASE + RING_TAIL, g_ring_tail);
    return 1;
}

static void ring_stop(void) {
    if (g_mmio != 0) {
        mmio_write(BCS_RING_BASE + RING_CTL, 0);
    }
}

/* 提交一批 dword：处理回绕、写回缓存、推进 TAIL、等待 RETIRE */
static int ring_submit(const uint32_t *dw, uint32_t count) {
    if (g_ring_mem == 0 || count == 0 || count > 64u) {
        return 0;
    }

    uint32_t bytes = count * 4u;
    uint32_t head = ring_head();
    uint32_t tail = g_ring_tail & RING_ADDR_MASK;
    uint32_t used = (tail >= head) ? (tail - head)
                                   : (GPU_RING_BYTES - head + tail);

    if (GPU_RING_BYTES - used - 8u < bytes) {
        if (!ring_wait_idle(GPU_TIMEOUT_CYCLES)) {
            return 0;
        }
    }

    /* 命令不能跨过 ring 尾部：用 MI_NOOP 填满剩余空间再回绕 */
    if (tail + bytes > GPU_RING_BYTES) {
        uint32_t pad_dwords = (GPU_RING_BYTES - tail) / 4u;
        uint32_t *pad = g_ring_mem + (tail >> 2);
        for (uint32_t i = 0; i < pad_dwords; i++) {
            pad[i] = 0;
        }
        gpu_clflush_range(pad, pad_dwords * 4u);
        tail = 0;
    }

    uint32_t *dst = g_ring_mem + (tail >> 2);
    for (uint32_t i = 0; i < count; i++) {
        dst[i] = dw[i];
    }

    gpu_clflush_range(dst, bytes);
    gpu_mfence();

    g_ring_tail = tail + bytes;
    if (g_ring_tail >= GPU_RING_BYTES) {
        g_ring_tail = 0;
    }

    mmio_write(BCS_RING_BASE + RING_TAIL, g_ring_tail);
    gpu_mfence();

    if (!ring_wait_idle(GPU_TIMEOUT_CYCLES)) {
        return 0;
    }
    return 1;
}

/* ============================================================
 * 2D 命令构造与下发
 * ============================================================ */

static uint32_t build_color_blt(uint32_t *out, uint32_t dst_va,
                                uint32_t pitch, int x, int y,
                                int w, int h, uint32_t color) {
    /* XY_COLOR_BLT：6 dword，长度字段 4，ROP=0xF0(PATCOPY) */
    uint32_t cmd = (2u << 29) | (0x54u << 22) | XY_COLOR_BLT_LEN |
                   (1u << 20) | (1u << 21);
    uint32_t br13 = (pitch & 0xFFFFu) | (0xF0u << 16) |
                    (1u << 24) | (1u << 25);

    out[0] = cmd;
    out[1] = br13;
    out[2] = ((uint32_t)y << 16) | (uint32_t)x;
    out[3] = ((uint32_t)(y + h) << 16) | (uint32_t)(x + w);
    out[4] = dst_va;
    out[5] = color;
    return 6u;
}

static uint32_t build_copy_blt(uint32_t *out,
                               uint32_t dst_va, uint32_t dst_pitch,
                               int dx, int dy,
                               uint32_t src_va, uint32_t src_pitch,
                               int sx, int sy, int w, int h) {
    /* XY_SRC_COPY_BLT：8 dword，长度字段 6，ROP=0xCC(SRCCOPY) */
    uint32_t cmd = (2u << 29) | (0x53u << 22) | XY_SRC_COPY_BLT_LEN |
                   (1u << 20) | (1u << 21);
    uint32_t br13 = (dst_pitch & 0xFFFFu) | (0xCCu << 16) |
                    (1u << 24) | (1u << 25);

    out[0] = cmd;
    out[1] = br13;
    out[2] = ((uint32_t)dy << 16) | (uint32_t)dx;
    out[3] = ((uint32_t)(dy + h) << 16) | (uint32_t)(dx + w);
    out[4] = dst_va;
    out[5] = ((uint32_t)sy << 16) | (uint32_t)sx;
    out[6] = src_pitch & 0xFFFFu;
    out[7] = src_va;
    return 8u;
}

/* ============================================================
 * 自测
 * ============================================================ */

/* 离屏填充 + 拷贝：不碰屏幕，验证 GGTT 映射、ring、两条命令 */
static int gpu_selftest_offscreen(void) {
    volatile uint32_t *a = (volatile uint32_t *)(uintptr_t)g_scratch_a;
    volatile uint32_t *b = (volatile uint32_t *)(uintptr_t)g_scratch_b;
    uint32_t cmd[8];

    for (uint32_t i = 0; i < 1024u; i++) {
        a[i] = 0;
        b[i] = 0;
    }
    gpu_clflush_range((void *)(uintptr_t)g_scratch_a, 4096);
    gpu_clflush_range((void *)(uintptr_t)g_scratch_b, 4096);
    gpu_mfence();

    /* 1) 用 GPU 往 A 里填 32x32 品红，pitch=128 */
    uint32_t n = build_color_blt(cmd, g_scratch_va_a, 128u,
                                 0, 0, 32, 32, 0x00FF00FFu);
    if (!ring_submit(cmd, n)) {
        return 0;
    }
    gpu_mfence();

    if (a[0] != 0x00FF00FFu) return 0;
    if (a[31] != 0x00FF00FFu) return 0;
    if (a[32] != 0x00000000u) return 0;

    /* 2) A -> B 拷贝，验证 XY_SRC_COPY_BLT */
    gpu_clflush_range((void *)(uintptr_t)g_scratch_a, 4096);
    gpu_clflush_range((void *)(uintptr_t)g_scratch_b, 4096);
    gpu_mfence();

    n = build_copy_blt(cmd, g_scratch_va_b, 128u, 0, 0,
                       g_scratch_va_a, 128u, 0, 0, 32, 32);
    if (!ring_submit(cmd, n)) {
        return 0;
    }
    gpu_mfence();

    if (b[0] != 0x00FF00FFu) return 0;
    if (b[31] != 0x00FF00FFu) return 0;
    if (b[32] != 0x00000000u) return 0;

    return 1;
}

/* 屏幕上 4x4：验证 PIPEx_SURF 推导出的 LFB GPU 地址确实指向
 * VBE 扫描面，并且扫描面是线性布局。保存/恢复原像素，闪烁不可见。 */
static int gpu_selftest_display(void) {
    if (!vbe_is_enabled() || g_info.lfb_gpu_va == 0) {
        return 0;
    }

    volatile uint32_t *fb = (volatile uint32_t *)(uintptr_t)g_info.lfb_phys;
    uint32_t stride = vbe_current.pitch / 4u;
    uint32_t save[4][4];

    for (int r = 0; r < 4; r++) {
        for (int c = 0; c < 4; c++) {
            save[r][c] = fb[(uint32_t)r * stride + (uint32_t)c];
        }
    }
    gpu_clflush_range((void *)fb, 4u * vbe_current.pitch);
    gpu_mfence();

    uint32_t cmd[8];
    uint32_t n = build_color_blt(cmd, g_info.lfb_gpu_va, vbe_current.pitch,
                                 0, 0, 4, 4, 0x00FF00FFu);
    if (!ring_submit(cmd, n)) {
        return 0;
    }
    gpu_mfence();

    uint32_t got = fb[0];

    for (int r = 0; r < 4; r++) {
        for (int c = 0; c < 4; c++) {
            fb[(uint32_t)r * stride + (uint32_t)c] = save[r][c];
        }
    }
    gpu_clflush_range((void *)fb, 4u * vbe_current.pitch);
    gpu_mfence();

    return (got == 0x00FF00FFu) ? 1 : 0;
}

/* ============================================================
 * 初始化：硬件探测 + 缓存属性 + 扫描面地址
 * ============================================================ */

int gpu_init(void) {
    g_ready = 0;
    g_busy = 0;
    g_disabled = 0;
    g_mmio = 0;
    g_backend = GPU_BACKEND_NONE;
    g_full_swap_request = 0;
    g_gen = GPU_GEN_UNKNOWN;
    g_pte_bytes = 0;
    g_bar_bytes = 0;
    g_ggtt_base = 0;
    g_ggtt_entries = 0;
    g_ggtt_top = 0;
    g_fw_set = 0;
    g_fw_ack = 0;
    g_fw_masked = 0;
    for (uint32_t i = 0; i < 3u; i++) {
        g_surf[i] = 0;
    }

    /* 整个信息结构先清零，避免任何诊断字段带着上一轮（或随机）
     * 内容被 gpu 命令打印出来。 */
    {
        uint8_t *raw = (uint8_t *)&g_info;
        for (uint32_t i = 0; i < sizeof(g_info); i++) {
            raw[i] = 0;
        }
    }
    g_info.mtrr_type = -1;

    if (!vbe_is_enabled()) {
        return 0;
    }

    /* ---- 第一优先级：virtio-gpu（QEMU / KVM 虚拟机） ----
     * 只有现代 PCI capability 完整、device_type 为 GPU 的设备才会
     * 被选中。探测失败时静默落到 Intel 路径，不影响裸金属。 ---- */
    if (virtio_gpu_probe()) {
        virtio_gpu_info_t vi;
        virtio_gpu_get_info(&vi);

        g_backend = GPU_BACKEND_VIRTIO;
        g_info.present = 1;
        g_info.backend = GPU_BACKEND_VIRTIO;
        g_info.bus = vi.bus;
        g_info.slot = vi.slot;
        g_info.func = vi.func;
        g_info.vendor = vi.vendor;
        g_info.device = vi.device;
        g_info.mmio_phys = vi.bar_base;
        g_info.lfb_phys = vbe_current.framebuffer;
        g_info.vq_size = vi.queue_size;
        g_info.vq_notify_mult = vi.notify_mult;
        g_info.vq_common = vi.common_phys;
        g_info.vq_notify = vi.notify_phys;
        g_info.vq_device = vi.device_phys;
        g_info.vq_isr = vi.isr_phys;
        g_info.resource_id = vi.resource_id;
        g_info.scanout_w = vbe_current.width;
        g_info.scanout_h = vbe_current.height;
        g_info.pat_ok = gpu_cpu_has_pat();

        kserial_puts("[gpu] virtio-gpu selected (QEMU 2D backend)\n");
        return 1;
    }

    /* ---- 第二优先级：Intel 核显 Gen6~Gen9（裸金属） ---- */
    g_backend = GPU_BACKEND_INTEL;
    g_info.backend = GPU_BACKEND_INTEL;

    /* ---- PCI 扫描：优先找受支持的 Intel 显示控制器；同时记录
     * NVIDIA 等其它显示设备，便于 systeminfo 显示，但不尝试加速。 ---- */
    uint8_t found_slot = 0xFF, found_func = 0xFF;
    uint16_t found_dev = 0;
    uint16_t found_vendor = 0;
    uint16_t other_vendor = 0, other_dev = 0;
    const gpu_id_entry_t *entry = 0;

    for (uint8_t slot = 0; slot < 32 && found_slot == 0xFF; slot++) {
        uint32_t id = pci_read32(0, slot, 0, 0x00);
        if (id == 0xFFFFFFFFu) {
            continue;
        }
        uint8_t header = pci_read8(0, slot, 0, 0x0E);
        uint8_t funcs = (header & 0x80u) ? 8u : 1u;
        for (uint8_t fn = 0; fn < funcs; fn++) {
            uint32_t cfg = pci_read32(0, slot, fn, 0x00);
            if (cfg == 0xFFFFFFFFu) {
                continue;
            }
            uint16_t vendor = (uint16_t)(cfg & 0xFFFFu);
            uint16_t device = (uint16_t)(cfg >> 16);
            uint8_t cls = pci_read8(0, slot, fn, 0x0B);
            if (cls != PCI_CLASS_DISPLAY) {
                continue;
            }
            if (vendor != INTEL_VENDOR) {
                /* NVIDIA（10DE）等：只做显示识别，没有 2D 后端。 */
                if (!other_dev) {
                    other_vendor = vendor;
                    other_dev = device;
                }
                continue;
            }
            entry = gpu_id_lookup(device);
            if (entry == 0) {
                gpu_note_hex("unsupported Intel display device", device);
                return 0;
            }
            found_slot = slot;
            found_func = fn;
            found_dev = device;
            found_vendor = vendor;
            break;
        }
    }

    if (found_slot == 0xFF) {
        if (other_dev) {
            g_info.vendor = other_vendor;
            g_info.device = other_dev;
            g_info.present = 0;
            g_info.ready = 0;
            kserial_puts("[gpu] display device ");
            kserial_hex32(((uint32_t)other_vendor << 16) | other_dev);
            kserial_puts(" (no 2D backend, using VBE framebuffer)\n");
        } else {
            kserial_puts("[gpu] no Intel display controller on bus 0\n");
        }
        return 0;
    }

    g_gen = entry->gen;
    g_pte_bytes = gpu_gen_wide_pte(g_gen) ? 8u : 4u;
    g_info.gen = entry->gen;
    g_info.pte_bytes = g_pte_bytes;

    uint64_t bar0 = pci_bar64(0, found_slot, found_func, 0x10);
    uint64_t bar2 = pci_bar64(0, found_slot, found_func, 0x18);
    uint32_t bar_bytes = pci_bar_size(0, found_slot, found_func, 0x10);

    g_info.bus = 0;
    g_info.slot = found_slot;
    g_info.func = found_func;
    g_info.vendor = found_vendor;
    g_info.device = found_dev;
    g_info.mmio_phys = (uint32_t)bar0;
    g_info.lfb_phys = vbe_current.framebuffer;

    kserial_puts("[gpu] found ");
    kserial_puts(entry->name);
    kserial_puts(" gen=");
    kserial_puts(gpu_gen_label(entry->gen));
    kserial_puts(" mmio=");
    kserial_hex32((uint32_t)bar0);
    kserial_puts(" bar_bytes=");
    kserial_hex32(bar_bytes);
    kserial_puts(" bar2=");
    kserial_hex32((uint32_t)bar2);
    kserial_puts(" vbe_fb=");
    kserial_hex32(vbe_current.framebuffer);
    kserial_puts("\n");

    /* 4GB 恒等映射之外无法访问：两段 BAR 必须都在 4GB 以下 */
    if (bar0 == 0 || bar0 >= 0x100000000ull ||
        vbe_current.framebuffer == 0 ||
        vbe_current.framebuffer >= 0x100000000u) {
        gpu_note("BAR above 4GB, unsupported");
        return 0;
    }

    /* BAR 长度必须是 2 的幂；读不到时按代际默认值兜底并在日志写明 */
    if (bar_bytes < 0x00100000u ||
        (bar_bytes & (bar_bytes - 1u)) != 0u) {
        bar_bytes = gpu_gen_wide_pte(g_gen) ? 0x01000000u : 0x00400000u;
        gpu_note_hex("BAR size unreadable, assume", bar_bytes);
    }

    g_bar_bytes = bar_bytes;
    g_info.bar_bytes = bar_bytes;
    g_mmio = (uint32_t)bar0;
    g_info.present = 1;

    /* ---- 缓存类型：MMIO -> UC，LFB -> WC（PAT 支持时） ---- */
    g_info.pat_ok = gpu_cpu_has_pat();
    gpu_wbinvd();

    if (g_info.pat_ok) {
        uint64_t pat = gpu_rdmsr(IA32_PAT);
        /* PAT4（bit39:32）设为 WC(01)，其余索引保持固件默认 */
        pat = (pat & ~(0xFFull << 32)) | (0x01ull << 32);
        gpu_wrmsr(IA32_PAT, pat);

        uint32_t lfb_bytes = (uint32_t)vbe_current.pitch * vbe_current.height;
        gpu_set_range_cache(vbe_current.framebuffer, lfb_bytes, 1u, 0u, 0u);
        g_info.wc_enabled = 1;
    }

    gpu_set_range_cache((uint32_t)bar0, bar_bytes, 0u, 1u, 1u);

    gpu_wbinvd();

    g_info.mtrr_type = mtrr_type_for(vbe_current.framebuffer);

    kserial_puts("[gpu] mtrr=");
    kserial_dec32((uint32_t)g_info.mtrr_type);
    kserial_puts(" pat=");
    kserial_dec32((uint32_t)g_info.pat_ok);
    kserial_puts("\n");

    /* ---- GGTT 表：起点默认取 BAR 的一半，表项数量按表区/表项宽度算 ---- */
    g_ggtt_base = bar_bytes / 2u;
    g_ggtt_entries = (bar_bytes / 2u) / g_pte_bytes;

    /* Gen6/7 的 GMCH 控制寄存器（PCI 0x50 bit9:8）会声明固件实际
     * 分配的 GTT 大小（单位 MB）。取声明值与 BAR 切分值的较小者，
     * 避免把表项写到表区之外。Gen7.5 起没有这个字段。 */
    if (g_gen == GPU_GEN_6 || g_gen == GPU_GEN_7) {
        uint32_t gmch = pci_read32(0, 0, 0, 0x50);
        uint32_t ggms = (gmch >> 8) & 3u;
        if (ggms != 0) {
            uint32_t entries = (ggms << 20) / g_pte_bytes;
            if (entries != 0 && entries < g_ggtt_entries) {
                g_ggtt_entries = entries;
            }
        }
    }
    if (g_ggtt_entries == 0) {
        gpu_note("GGTT is empty, unsupported");
        g_info.present = 0;
        g_mmio = 0;
        return 0;
    }
    g_ggtt_top = g_ggtt_entries;

    kserial_puts("[gpu] ggtt base=");
    kserial_hex32(g_ggtt_base);
    kserial_puts(" entries=");
    kserial_dec32(g_ggtt_entries);
    kserial_puts(" pte_bytes=");
    kserial_dec32((uint32_t)g_pte_bytes);
    kserial_puts("\n");

    /* ---- 扫描面快照 + GGTT 表定位 ---- */
    g_surf[0] = mmio_read(PIPE_A_SURF) & 0xFFFFF000u;
    g_surf[1] = mmio_read(PIPE_B_SURF) & 0xFFFFF000u;
    g_surf[2] = mmio_read(PIPE_C_SURF) & 0xFFFFF000u;

    if (!ggtt_locate(vbe_current.framebuffer)) {
        gpu_note("GGTT table layout does not match scanout surface");
        g_info.present = 0;
        g_mmio = 0;
        return 0;
    }

    g_info.ggtt_base = g_ggtt_base;
    g_info.ggtt_entries = g_ggtt_entries;

    /* ---- 扫描面 GPU 地址 ---- */
    g_info.lfb_gpu_va = gpu_find_lfb_va(vbe_current.framebuffer);
    if (g_info.lfb_gpu_va == 0) {
        gpu_note("cannot resolve scanout GGTT address");
        g_info.present = 0;
        g_mmio = 0;
        return 0;
    }

    kserial_puts("[gpu] lfb_gpu_va=");
    kserial_hex32(g_info.lfb_gpu_va);
    kserial_puts("\n");

    return 1;
}

/* ============================================================
 * Intel 后端的统一失败出口
 * ------------------------------------------------------------
 * 停 ring、放掉 forcewake、撤掉 GGTT 映射，把原因打到屏幕并记进
 * g_info.err，然后永久回 CPU。所有失败分支都走这里，保证不会
 * 出现"某条路径忘了撤映射/忘了放 forcewake"的半死状态。
 * ============================================================ */

static int gpu_intel_fail(const char *reason,
                          uint32_t ring_index, uint32_t scratch_index,
                          uint32_t bb_index, uint32_t bb_pages,
                          int mapped) {
    g_info.errors++;
    printk("[GPU] %s, fallback to CPU\n", reason);
    gpu_note(reason);

    ring_stop();
    gpu_forcewake_put();

    if (mapped) {
        ggtt_unmap(ring_index, GPU_RING_PAGES);
        ggtt_unmap(scratch_index, 2u);
        if (bb_pages != 0) {
            ggtt_unmap(bb_index, bb_pages);
        }
    }

    g_info.ring_gpu_va = 0;
    g_info.ring_size = 0;
    g_info.bb_gpu_va = 0;
    g_info.bb_pages = 0;
    g_ready = 0;
    g_disabled = 1;
    g_info.ready = 0;
    return 0;
}

/* ============================================================
 * gpu_start：GGTT 映射 / ring / 自测
 * ============================================================ */

int gpu_start(void) {
    if (g_backend == GPU_BACKEND_VIRTIO) {
        if (virtio_gpu_start()) {
            g_ready = 1;
            g_info.ready = 1;
            return 1;
        }

        /* 后端启动失败：永久回到 CPU，保留失败原因供 gpu 命令查询 */
        {
            virtio_gpu_info_t vi;
            virtio_gpu_get_info(&vi);
            uint32_t i = 0;
            while (vi.err[i] != '\0' && i + 1u < sizeof(g_info.err)) {
                g_info.err[i] = vi.err[i];
                i++;
            }
            g_info.err[i] = '\0';
        }
        g_backend = GPU_BACKEND_NONE;
        g_info.backend = GPU_BACKEND_NONE;
        g_info.present = 0;
        g_info.ready = 0;
        printk("[GPU] virtio-gpu unavailable, using CPU rendering\n");
        return 0;
    }

    if (!g_info.present || g_mmio == 0) {
        return 0;
    }
    if (g_ready) {
        return 1;
    }

    /* GGTT 自顶向下分配：BIOS 通常把 stolen/framebuffer 放在低位 GPU 地址 */
    g_ggtt_top = g_ggtt_entries;

    /* ---- 请求 forcewake ----
     * GT 进入 RC6 后 ring 寄存器写会被吞掉，必须先把它叫醒。
     * 失败不代表硬件一定不可用（有的固件一直保持上电），继续跑自测，
     * 由自测结果决定去留。 */
    int fw_ok = gpu_forcewake_get();
    if (fw_ok) {
        printk("[GPU] gen %s forcewake ack ok (set %x ack %x)\n",
               gpu_gen_label(g_gen), g_fw_set, g_fw_ack);
    } else {
        printk("[GPU] gen %s forcewake no ack, trying self-test anyway\n",
               gpu_gen_label(g_gen));
    }

    /* ---- ring 内存：64KB，页对齐（恒等映射下物理=虚拟） ---- */
    void *ring_raw = kmalloc_tag(GPU_RING_BYTES + 8192u, "gpu");
    if (ring_raw == 0) {
        return gpu_intel_fail("ring allocation failed", 0, 0, 0, 0, 0);
    }
    uintptr_t ring_ptr = ((uintptr_t)ring_raw + 4095u) & ~(uintptr_t)4095u;
    g_ring_mem = (uint32_t *)ring_ptr;
    for (uint32_t i = 0; i < GPU_RING_BYTES / 4u; i++) {
        g_ring_mem[i] = 0;
    }
    gpu_clflush_range(g_ring_mem, GPU_RING_BYTES);

    /* ---- 自测页：两页，pitch=128 的 32x32 表面 ----
     * kmalloc 只保证 8 字节对齐，页对齐最多浪费 4088 字节，
     * 因此按 8192 + 4096 申请，保证对齐后仍有两整页可用。 */
    void *scratch_raw = kmalloc_tag(8192u + 4096u, "gpu");
    if (scratch_raw == 0) {
        return gpu_intel_fail("scratch allocation failed", 0, 0, 0, 0, 0);
    }
    uintptr_t scratch_ptr = ((uintptr_t)scratch_raw + 4095u) & ~(uintptr_t)4095u;
    g_scratch_a = (uint32_t)scratch_ptr;
    g_scratch_b = (uint32_t)(scratch_ptr + 4096u);

    /* ---- 分配 GGTT 项 ---- */
    uint32_t ring_index = 0;
    uint32_t scratch_index = 0;
    uint32_t bb_index = 0;
    uint32_t bb_pages = 0;

    if (!ggtt_alloc(GPU_RING_PAGES, &ring_index)) {
        return gpu_intel_fail("no GGTT run for ring", 0, 0, 0, 0, 0);
    }
    if (!ggtt_alloc(2u, &scratch_index)) {
        return gpu_intel_fail("no GGTT run for scratch", 0, 0, 0, 0, 0);
    }

    uint32_t bb_phys = vbe_backbuffer_phys();
    uint32_t bb_bytes = vbe_backbuffer_bytes();
    if (bb_phys != 0 && bb_bytes != 0) {
        bb_pages = (bb_bytes + 4095u) / 4096u;
        if (bb_pages > 4096u) {
            bb_pages = 0;
        }
    }

    if (bb_pages != 0) {
        if (!ggtt_alloc(bb_pages, &bb_index)) {
            return gpu_intel_fail("no GGTT run for backbuffer",
                                  ring_index, scratch_index, 0, 0, 0);
        }
    }

    ggtt_map(ring_index, (uint32_t)ring_ptr, GPU_RING_PAGES);
    ggtt_map(scratch_index, g_scratch_a, 2u);
    if (bb_pages != 0) {
        ggtt_map(bb_index, bb_phys, bb_pages);
    }

    /* ---- GGTT 回读自测：写进去的表项必须原样读回来 ----
     * 这一步同时验证"表项宽度、PTE 编码、表区可写"三件事。 */
    if (!ggtt_verify(ring_index, (uint32_t)ring_ptr, GPU_RING_PAGES) ||
        !ggtt_verify(scratch_index, g_scratch_a, 2u) ||
        (bb_pages != 0 && !ggtt_verify(bb_index, bb_phys, bb_pages))) {
        return gpu_intel_fail("GGTT write/readback mismatch",
                              ring_index, scratch_index, bb_index, bb_pages, 1);
    }
    printk("[GPU] GGTT readback ok (ring %u pages @ %x, pte %u bytes)\n",
           GPU_RING_PAGES, ring_index << 12, (unsigned int)g_pte_bytes);

    g_scratch_va_a = scratch_index << 12;
    g_scratch_va_b = (scratch_index + 1u) << 12;
    g_info.ring_gpu_va = ring_index << 12;
    g_info.ring_size = GPU_RING_BYTES;
    g_info.bb_gpu_va = bb_pages ? (bb_index << 12) : 0;
    g_info.bb_pages = bb_pages;

    /* ---- 启动 ring ---- */
    ring_setup(g_info.ring_gpu_va);

    /* ---- ring 前进检查：两条 MI_NOOP（全 0，共 8 字节）不产生副作用，
     * HEAD 追上 TAIL 说明 ring 真的在跑。这里刻意用 8 字节而不是 4 字节：
     * Gen6 起命令流要求 8 字节对齐，留一个 4 字节的洞会让后面第一条
     * 真正的 blit 命令落在非对齐位置。 ---- */
    {
        uint32_t noop[2] = { 0u, 0u };
        if (!ring_submit(noop, 2u)) {
            return gpu_intel_fail("BCS ring does not advance",
                                  ring_index, scratch_index, bb_index, bb_pages, 1);
        }
    }
    printk("[GPU] BCS ring advancing (HEAD caught TAIL)\n");

    /* ---- 自测 ---- */
    if (!gpu_selftest_offscreen()) {
        return gpu_intel_fail("offscreen blitter self-test FAILED",
                              ring_index, scratch_index, bb_index, bb_pages, 1);
    }
    printk("[GPU] offscreen self-test passed (fill + copy)\n");

    if (!gpu_selftest_display()) {
        return gpu_intel_fail("display self-test FAILED",
                              ring_index, scratch_index, bb_index, bb_pages, 1);
    }
    printk("[GPU] display self-test passed (LFB %x linear)\n",
           g_info.lfb_gpu_va);

    g_ready = 1;
    g_info.ready = 1;

    printk("[GPU] %s ready: gen %s, %ux%u %ubpp, ring %u KB @ %x, "
           "backbuffer %u pages @ %x\n",
           gpu_type_name(), gpu_gen_label(g_gen),
           vbe_current.width, vbe_current.height, vbe_current.bpp,
           GPU_RING_BYTES / 1024u, g_info.ring_gpu_va,
           g_info.bb_pages, g_info.bb_gpu_va);
    printk("[GPU] blitter acceleration ENABLED (CPU fallback armed)\n");

    return 1;
}

/* ============================================================
 * 对外查询
 * ============================================================ */

/* 把一段 ASCII 文本安全地拷进定长字段（保证结尾 0） */
static void gpu_copy_text(char *dst, uint32_t cap, const char *src) {
    if (cap == 0) {
        return;
    }
    uint32_t i = 0;
    while (src[i] != '\0' && i + 1u < cap) {
        dst[i] = src[i];
        i++;
    }
    dst[i] = '\0';
}

int gpu_ready(void) {
    if (!g_ready || g_disabled) {
        return 0;
    }
    if (g_backend == GPU_BACKEND_VIRTIO) {
        return virtio_gpu_ready();
    }
    return 1;
}

void gpu_get_info(gpu_info_t *out) {
    if (!out) {
        return;
    }

    /* virtio 后端的计数器在驱动内部更新，这里做一次快照合并，
     * 保证 gpu 命令看到的是最新值。 */
    if (g_backend == GPU_BACKEND_VIRTIO) {
        virtio_gpu_info_t vi;
        virtio_gpu_get_info(&vi);

        g_info.ready = vi.ready;
        g_info.blits = vi.blits;
        g_info.bytes_copied = vi.bytes_copied;
        g_info.timeouts = vi.timeouts;
        g_info.errors = vi.errors;
        g_info.fences = vi.fences;
        g_info.batch_flushes = vi.batch_flushes;
        g_info.batch_cmds = vi.batch_cmds;
        g_info.vq_size = vi.queue_size;
        g_info.vq_notify_off = vi.queue_notify_off;
        g_info.vq_notify_mult = vi.notify_mult;
        g_info.resource_id = vi.resource_id;
        g_info.scanout_w = vi.scanout_w;
        g_info.scanout_h = vi.scanout_h;
        g_info.display_w = vi.display_w;
        g_info.display_h = vi.display_h;
        g_info.display_on = vi.display_on;
        gpu_copy_text(g_info.err, sizeof(g_info.err), vi.err);
    }

    *out = g_info;
}

const char *gpu_type_name(void) {
    if (g_backend == GPU_BACKEND_VIRTIO) {
        return "VirtIO GPU 2D (QEMU)";
    }
    if (g_info.vendor == 0x10DEu) {
        switch (g_info.device) {
        case 0x134Du: return "NVIDIA GeForce 940MX (display only)";
        case 0x1340u: return "NVIDIA GeForce 940M (display only)";
        case 0x104Au: return "NVIDIA GeForce GT 610 (display only)";
        default:      return "NVIDIA display device (display only)";
        }
    }
    const gpu_id_entry_t *entry = gpu_id_lookup(g_info.device);
    return entry ? entry->name : "Intel Graphics";
}

/* ============================================================
 * 搬运
 * ============================================================ */

/* virtio 后端被它自己禁用后的统一收尾：同步状态、请求一次整屏 CPU
 * 重画、把原因转存到 g_info.err 供 sgds 查询。copy_rect 与 batch_end
 * 两条路径共用，避免其中一条漏掉某一步。 */
static int gpu_virtio_disable(void) {
    g_full_swap_request = 1;
    g_ready = 0;
    g_disabled = 1;
    g_info.ready = 0;
    /* 降级必须留证据：只打一句 "disabled" 会让下次排查从零开始。
     * virtio 侧已经把具体原因写进它自己的 err，这里必须转存并打印，
     * 否则超时与设备拒绝看起来一模一样。 */
    {
        virtio_gpu_info_t vi;
        virtio_gpu_get_info(&vi);
        if (vi.err[0]) {
            gpu_copy_text(g_info.err, (uint32_t)sizeof(g_info.err), vi.err);
        } else {
            gpu_copy_text(g_info.err, (uint32_t)sizeof(g_info.err),
                          "virtio backend disabled");
        }
        printk("[GPU] virtio backend disabled, CPU fallback"
               " (reason: %s, timeout=%u error=%u)\n",
               g_info.err, (unsigned)vi.timeouts, (unsigned)vi.errors);
    }
    return -1;
}

void gpu_batch_begin(void) {
    if (g_backend == GPU_BACKEND_VIRTIO && gpu_ready()) {
        virtio_gpu_batch_begin();
    }
}

void gpu_batch_end(void) {
    int rc;

    if (g_backend != GPU_BACKEND_VIRTIO || !g_ready) return;

    rc = virtio_gpu_batch_end();
    if (rc == 0) return;
    /* 后端仍报 ready：本次只是超时/被拒，这一帧交给 CPU 补画 */
    if (virtio_gpu_ready()) return;
    (void)gpu_virtio_disable();
}

void gpu_batch_end_async(void) {
    int rc;

    if (g_backend != GPU_BACKEND_VIRTIO || !g_ready) return;

    rc = virtio_gpu_batch_end_async();
    if (rc == 0) return;
    if (virtio_gpu_ready()) return;
    (void)gpu_virtio_disable();
}

int gpu_sync(void) {
    if (g_backend != GPU_BACKEND_VIRTIO || !g_ready) return 0;
    return virtio_gpu_sync();
}

int gpu_scanout_slots(void) {
    if (g_backend != GPU_BACKEND_VIRTIO || !gpu_ready()) return 1;
    return virtio_gpu_slot_count();
}

int gpu_scanout_slot_index(void) {
    if (g_backend != GPU_BACKEND_VIRTIO || !gpu_ready()) return 0;
    return virtio_gpu_scanout_slot();
}

int gpu_scanout_switch_slot(int slot, int async) {
    if (g_backend != GPU_BACKEND_VIRTIO || !gpu_ready()) return -1;
    return virtio_gpu_slot_switch(slot, async);
}

int gpu_scanout_upload_slot(int slot, uint16_t x, uint16_t y,
                            uint16_t w, uint16_t h, int async) {
    if (g_backend != GPU_BACKEND_VIRTIO || !gpu_ready()) return -1;
    return virtio_gpu_slot_upload(slot, x, y, w, h, async);
}

int gpu_copy_rect(uint16_t x, uint16_t y, uint16_t w, uint16_t h) {
    if (!gpu_ready() || g_busy) {
        return -1;
    }

    if (g_backend == GPU_BACKEND_VIRTIO) {
        int rc = virtio_gpu_copy_rect(x, y, w, h);
        if (rc == 0) {
            return 0;
        }

        /* 后端仍报告 ready：本次只是被拒绝（重入或越界），
         * 不是设备故障，让 vbe 用 CPU 画这一帧即可，不降级。 */
        if (virtio_gpu_ready()) {
            return -1;
        }

        /* virtio 后端内部已经把自身永久禁用，并把扫描输出交还
         * VGA。统一收尾会同步状态、请求一次整屏 CPU 重画，保证屏幕上
         * 不残留 GPU 时代的半帧内容。 */
        return gpu_virtio_disable();
    }

    if (g_info.bb_gpu_va == 0 || g_info.lfb_gpu_va == 0) {
        return -1;
    }
    if (w == 0 || h == 0) {
        return -1;
    }
    if ((uint32_t)x + w > vbe_current.width ||
        (uint32_t)y + h > vbe_current.height) {
        return -1;
    }

    g_busy = 1;

    /* GPU 通过 GGTT 读 backbuffer，读之前必须把 CPU 的 WB 行刷回内存 */
    uint32_t stride = vbe_backbuffer_stride();
    const uint8_t *base = (const uint8_t *)(uintptr_t)vbe_backbuffer_phys();

    if (x == 0 && w * 4u >= stride) {
        gpu_clflush_range(base + (uint32_t)y * stride, h * stride);
    } else {
        for (uint32_t row = 0; row < h; row++) {
            gpu_clflush_range(base + ((uint32_t)y + row) * stride + (uint32_t)x * 4u,
                              (uint32_t)w * 4u);
        }
    }
    gpu_mfence();

    uint32_t cmd[8];
    uint32_t n = build_copy_blt(cmd,
                                g_info.lfb_gpu_va, vbe_current.pitch,
                                x, y,
                                g_info.bb_gpu_va, stride,
                                x, y, w, h);

    int ok = ring_submit(cmd, n);
    if (!ok) {
        g_info.timeouts++;
        g_ready = 0;
        g_disabled = 1;
        g_info.ready = 0;
        ring_stop();
        g_busy = 0;
        return -1;
    }

    g_info.blits++;
    g_info.bytes_copied += (uint32_t)w * (uint32_t)h * 4u;
    g_busy = 0;
    return 0;
}

int gpu_copy_all(void) {
    if (!gpu_ready()) {
        return -1;
    }
    return gpu_copy_rect(0, 0, vbe_current.width, vbe_current.height);
}

void gpu_shutdown(void) {
    if (g_backend == GPU_BACKEND_VIRTIO) {
        virtio_gpu_shutdown();
        g_full_swap_request = 1;
        g_ready = 0;
        g_disabled = 1;
        g_info.ready = 0;
        return;
    }

    if (g_mmio != 0) {
        ring_stop();
        gpu_forcewake_put();
    }
    g_ready = 0;
    g_disabled = 1;
    g_info.ready = 0;
}

/* ============================================================
 * 降级善后：一次性整屏重画请求
 * ============================================================ */

int gpu_take_full_swap_request(void) {
    if (g_full_swap_request == 0) {
        return 0;
    }
    g_full_swap_request = 0;
    return 1;
}

/* ============================================================
 * MMIO 缓存属性
 * ------------------------------------------------------------
 * virtio 后端在访问 BAR 前调用。内部复用 Intel 后端的页表属性
 * 逻辑：PAT=0, PCD=1, PWT=1 -> 索引 3 -> UC（固件默认 PAT[3]）。
 * ============================================================ */

void gpu_mark_mmio_uncached(uint32_t phys, uint32_t bytes) {
    if (phys == 0 || bytes == 0) {
        return;
    }
    gpu_set_range_cache(phys, bytes, 0u, 1u, 1u);
    gpu_wbinvd();
}

/* 扫描输出是否已经由 GPU 接管。virtio-vga 一旦 SET_SCANOUT 就
 * 永久离开 VGA 模式，vbe 需要据此切换终端呈现路径；Intel 后端
 * 始终保持 VBE 扫描面，CPU 写 LFB 仍然有效，返回 0。 */
int gpu_scanout_active(void) {
    if (g_backend == GPU_BACKEND_VIRTIO) {
        return virtio_gpu_scanout_active();
    }
    return 0;
}

/* ============================================================
 * 基准测试
 * ------------------------------------------------------------
 * 对同一块区域跑 frames 次搬运，比较 GPU 与 CPU 两条路径：
 *   use_gpu = 1：调用当前后端；失败时落到下面的 SSE2 拷贝并
 *                计入 fallback（这也是真实降级路径的开销）
 *   use_gpu = 0：纯 CPU 拷贝，作为对照基线
 * 两条路径的目标地址、尺寸、循环结构完全一致，避免测出偏差。
 * ============================================================ */

static void gpu_cpu_blit_full(void) {
    volatile uint32_t *fb32 =
        (volatile uint32_t *)(uintptr_t)vbe_current.framebuffer;
    const uint32_t *src = (const uint32_t *)(uintptr_t)vbe_backbuffer_phys();
    uint32_t lfb_stride = vbe_current.pitch / 4u;
    uint32_t bb_stride = vbe_backbuffer_stride() / 4u;
    uint32_t width = vbe_current.width;
    uint32_t height = vbe_current.height;

    if (lfb_stride == bb_stride) {
        uint32_t dwords = bb_stride * height;
        uint8_t *d = (uint8_t *)(uintptr_t)fb32;
        const uint8_t *s = (const uint8_t *)src;
        uint32_t bytes = dwords * 4u;
        uint32_t i = 0;
        for (; i + 16u <= bytes; i += 16u) {
            __m128i v = _mm_loadu_si128((const __m128i *)(const void *)(s + i));
            _mm_storeu_si128((__m128i *)(void *)(d + i), v);
        }
        for (; i + 4u <= bytes; i += 4u) {
            *(uint32_t *)(void *)(d + i) = *(const uint32_t *)(const void *)(s + i);
        }
        return;
    }

    for (uint32_t y = 0; y < height; y++) {
        const uint32_t *s = src + y * bb_stride;
        volatile uint32_t *d = fb32 + y * lfb_stride;
        for (uint32_t x = 0; x < width; x++) {
            d[x] = s[x];
        }
    }
}

int gpu_bench(int use_gpu, int frames, gpu_bench_result_t *out) {
    if (!out || frames <= 0 || !vbe_is_enabled()) {
        return -1;
    }

    uint32_t total = 0;
    uint32_t min_us = 0xFFFFFFFFu;
    uint32_t max_us = 0;
    uint32_t hit = 0;
    uint32_t fallback = 0;
    int done = 0;

    for (int i = 0; i < frames; i++) {
        uint32_t start = net_now_us();
        int ok = -1;

        if (use_gpu) {
            ok = gpu_copy_rect(0, 0, vbe_current.width, vbe_current.height);
        }
        if (ok != 0) {
            gpu_cpu_blit_full();
            fallback++;
        } else {
            hit++;
        }

        uint32_t elapsed = net_now_us() - start;
        total += elapsed;
        if (elapsed < min_us) {
            min_us = elapsed;
        }
        if (elapsed > max_us) {
            max_us = elapsed;
        }
        done++;
    }

    out->frames = (uint32_t)done;
    out->total_us = total;
    out->min_us = (min_us == 0xFFFFFFFFu) ? 0u : min_us;
    out->max_us = max_us;
    out->hit = hit;
    out->fallback = fallback;
    return 0;
}

/* 基准用的矩形布局：在屏幕上按网格均匀铺开，互不重叠，保证每次
 * transfer 的字节量与调用顺序都可复现。 */
static void gpu_bench_rect_at(int i, int total,
                              int *x, int *y, int *w, int *h) {
    int cols = 4;
    int rows;
    int cw;
    int ch;

    if (cols > total) cols = total;
    if (cols < 1) cols = 1;
    rows = (total + cols - 1) / cols;

    cw = (int)vbe_current.width / cols;
    ch = (int)vbe_current.height / (rows > 0 ? rows : 1);

    *w = cw / 2;
    *h = ch / 2;
    if (*w < 16) *w = 16;
    if (*h < 16) *h = 16;

    *x = (i % cols) * cw + cw / 4;
    *y = (i / cols) * ch + ch / 4;

    if (*x + *w > (int)vbe_current.width) {
        *x = (int)vbe_current.width - *w;
    }
    if (*y + *h > (int)vbe_current.height) {
        *y = (int)vbe_current.height - *h;
    }
}

int gpu_bench_batch(int frames, int rects,
                    gpu_bench_result_t *plain, gpu_bench_result_t *batched) {
    if (!plain || !batched || frames <= 0 || rects <= 0 || rects > 16) {
        return -1;
    }
    if (!vbe_is_enabled() || !gpu_ready()) {
        return -1;
    }
    if (g_backend != GPU_BACKEND_VIRTIO) {
        return -1;
    }

    for (int pass = 0; pass < 2; pass++) {
        int use_batch = (pass == 1) ? 1 : 0;
        gpu_bench_result_t *r = use_batch ? batched : plain;
        uint32_t total = 0;
        uint32_t min_us = 0xFFFFFFFFu;
        uint32_t max_us = 0;
        uint32_t hit = 0;
        uint32_t fallback = 0;
        int done = 0;

        for (int f = 0; f < frames; f++) {
            uint32_t start = net_now_us();
            int ok = 1;

            if (use_batch) {
                gpu_batch_begin();
            }

            for (int i = 0; i < rects; i++) {
                int x, y, w, h;
                gpu_bench_rect_at(i, rects, &x, &y, &w, &h);
                if (gpu_copy_rect((uint16_t)x, (uint16_t)y,
                                  (uint16_t)w, (uint16_t)h) != 0) {
                    ok = 0;
                }
            }

            if (use_batch) {
                gpu_batch_end();
                if (!gpu_ready()) ok = 0;
            }

            uint32_t elapsed = net_now_us() - start;
            total += elapsed;
            if (elapsed < min_us) min_us = elapsed;
            if (elapsed > max_us) max_us = elapsed;
            if (ok) hit++; else fallback++;
            done++;

            /* 后端在跑基准期间被禁用就没必要继续了 */
            if (!gpu_ready()) break;
        }

        r->frames = (uint32_t)done;
        r->total_us = total;
        r->min_us = (min_us == 0xFFFFFFFFu) ? 0u : min_us;
        r->max_us = max_us;
        r->hit = hit;
        r->fallback = fallback;
    }

    return 0;
}
