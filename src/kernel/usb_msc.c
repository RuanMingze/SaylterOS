/* ============================================================
 * usb_msc.c - xHCI + USB Mass Storage (Bulk-Only Transport)
 * ------------------------------------------------------------
 * 目标：让 SaylterOS 直接从 U 盘读写 SlyzFS，不再依赖 0x1F0 的
 * ATA PIO。
 *
 * 实现范围
 *   - xHCI（USB 3.0 主机控制器）PCI 探测与 MMIO 初始化；
 *   - 根端口复位、Enable Slot、Address Device、Configure Endpoint；
 *   - 设备/配置描述符解析，只接受 Mass Storage / SCSI / BOT
 *     （bInterfaceClass=8, SubClass=6, Protocol=0x50）；
 *   - Bulk-Only Transport 的 CBW/CSW 与 SCSI 命令：
 *     INQUIRY / TEST UNIT READY / READ CAPACITY(10|16) /
 *     READ(10) / WRITE(10)；
 *   - 轮询事件环，不依赖中断，避免和现有 IRQ 路由耦合。
 *
 * 边界
 *   - 只处理直接挂在根端口上的设备（route string = 0），
 *     不做 USB Hub 级联；
 *   - 只支持 512 字节逻辑块；
 *   - 初始化失败时 present() 返回 0，blk.c 自动回退 ATA。
 *
 * 并发
 *   所有传输串行化，调用方（文件系统）本身也是单线程的顺序访问。
 * ============================================================ */

#include <stdint.h>
#include "usb_msc.h"
#include "io.h"
#include "tty.h"

/* ============================================================
 * 驱动日志开关
 * ------------------------------------------------------------
 * 引导阶段这些 [USB]/[KBD]/[MOUSE] 日志必须留在屏幕上：没有串口的
 * 机器上，它们是判断"卡在控制器复位、还是设备枚举、还是 SCSI 探测"
 * 的唯一线索。
 *
 * 但进入 TTY 会话之后就不一样了：USB 鼠标/键盘是懒探测并按间隔
 * 重试的，日志会在用户正在编辑命令行时插进屏幕，把提示符和已经
 * 输入的字符一起冲掉 —— 输入看着像"没生效"，实际是被日志覆盖了。
 * 所以 shell 接管终端后调用 usb_set_quiet(1)，之后驱动日志只丢弃；
 * 主动查询类输出（usb_msc_diag / systeminfo）不走这个宏，始终可见。
 * ============================================================ */
static int g_usb_quiet;

void usb_set_quiet(int quiet) {
    g_usb_quiet = quiet ? 1 : 0;
}

int usb_quiet(void) {
    return g_usb_quiet;
}

#define USB_PRINTK(...) \
    do { if (!g_usb_quiet) printk(__VA_ARGS__); } while (0)

/* ============================================================
 * 常量
 * ============================================================ */

#define USB_TIMEOUT_INIT   2500000000ull   /* ~1s @2.5GHz */
#define USB_TIMEOUT_XFER    800000000ull   /* ~0.3s */

#define MSC_SIG_LBA        6144u

#define TRB_COUNT          256u
#define TRB_BYTES          (TRB_COUNT * 16u)

/* xHCI 寄存器偏移 */
#define XHCI_CAPLENGTH     0x00u
#define XHCI_HCSPARAMS1    0x04u
#define XHCI_HCSPARAMS2    0x08u
#define XHCI_HCCPARAMS1    0x10u
#define XHCI_DBOFF         0x14u
#define XHCI_RTSOFF        0x18u

#define OP_USBCMD          0x00u
#define OP_USBSTS          0x04u
#define OP_PAGESIZE        0x08u
#define OP_CRCR            0x18u
#define OP_DCBAAP          0x30u
#define OP_CONFIG          0x38u
#define OP_PORTS           0x400u

#define RT_IMAN            0x20u
#define RT_IMOD            0x24u
#define RT_ERSTSZ          0x28u
#define RT_ERSTBA          0x30u
#define RT_ERDP            0x38u

/* TRB 标志 */
#define TRB_C              (1u << 0)
#define TRB_TC             (1u << 1)
#define TRB_IOC            (1u << 5)
#define TRB_IDT            (1u << 6)
#define TRB_DIR_IN         (1u << 16)
#define TRB_TYPE(t)        ((uint32_t)(t) << 10)

#define TRB_NORMAL         1u
#define TRB_SETUP          2u
#define TRB_DATA           3u
#define TRB_STATUS         4u
#define TRB_LINK           6u
#define TRB_ENABLE_SLOT    9u
#define TRB_DISABLE_SLOT   10u
#define TRB_ADDRESS_DEV    11u
#define TRB_CONFIGURE_EP   12u
#define TRB_EVT_TRANSFER   32u
#define TRB_EVT_CMD        33u

/* USB 描述符类型 */
#define DESC_DEVICE        1u
#define DESC_CONFIG        2u
#define DESC_INTERFACE     4u
#define DESC_ENDPOINT      5u

/* ============================================================
 * 静态 DMA 内存（恒等映射，虚拟地址 == 物理地址）
 * ============================================================ */

struct __attribute__((packed)) XhciTrb {
    uint32_t dw0;
    uint32_t dw1;
    uint32_t dw2;
    uint32_t dw3;
};

struct __attribute__((packed)) XhciErstEntry {
    uint64_t base;
    uint32_t size;
    uint32_t reserved;
};

static uint8_t  g_cmd_mem[TRB_BYTES]    __attribute__((aligned(4096)));
static uint8_t  g_evt_mem[TRB_BYTES]    __attribute__((aligned(4096)));
static uint8_t  g_ep0_mem[TRB_BYTES]    __attribute__((aligned(4096)));
static uint8_t  g_bin_mem[TRB_BYTES]    __attribute__((aligned(4096)));
static uint8_t  g_bout_mem[TRB_BYTES]   __attribute__((aligned(4096)));
static uint8_t  g_dcbaa[4096]           __attribute__((aligned(4096)));
static uint8_t  g_dev_ctx[4096]         __attribute__((aligned(4096)));
static uint8_t  g_in_ctx[4096]          __attribute__((aligned(4096)));
static uint8_t  g_xfer_buf[32768]      __attribute__((aligned(4096)));
static uint8_t  g_desc[1024]            __attribute__((aligned(64)));
static uint8_t  g_cbw[64]               __attribute__((aligned(64)));
static uint8_t  g_csw[64]               __attribute__((aligned(64)));
static uint8_t  g_verify_buf[512]       __attribute__((aligned(64)));
static struct XhciErstEntry g_erst      __attribute__((aligned(64)));

/* ============================================================
 * 运行状态
 * ============================================================ */

struct XhciRing {
    struct XhciTrb *trbs;
    uint32_t        enq;
    uint8_t         cycle;
    uint32_t        base_lo;
    uint32_t        base_hi;
};

static struct XhciRing g_cmd;
static struct XhciRing g_ep0;
static struct XhciRing g_bin;
static struct XhciRing g_bout;

static uint64_t g_mmio;    /* BAR 可能落在 4GB 以上（q35 的 64 位窗口） */
static uint32_t g_caplen;
static uint64_t g_op;
static uint64_t g_db;
static uint64_t g_rt;
static uint32_t g_max_slots;
static uint32_t g_max_ports;

static uint32_t g_evt_deq;
static uint8_t  g_evt_cycle;

static uint32_t g_slot;
static uint32_t g_dci_in;
static uint32_t g_dci_out;
static uint32_t g_mps_in;
static uint32_t g_mps_out;

static uint32_t g_total_sectors;
static uint32_t g_tag;
static uint32_t g_read_sectors;
static uint32_t g_write_sectors;
static int      g_state;          /* 0 未试，1 可用，2 已失败 */
static int      g_try_count;      /* 初始化尝试次数（上限 4） */
static char     g_name[32];

/* ---- 诊断状态（systeminfo 输出，真机排查用） ---- */
static int      g_diag_phase;      /* 0=未探测 1=就绪 2=init失败 3=无存储 4=无控制器 */
static int      g_diag_bus = -1;
static int      g_diag_slot = -1;
static int      g_diag_fn = -1;
static uint64_t g_diag_bar;
static int      g_diag_legacy;     /* 0=无能力 1=已接管/无需 2=BIOS未释放 */
static uint32_t g_diag_conn;       /* bit p 置位表示端口 p 有设备 */
static uint32_t g_diag_speed[64];  /* 端口 p 的速度码 */

/* Supported Protocol 解析结果：bit p 置位表示端口 p 属于 USB3 协议。
 * USB3 端口在 BIOS 移交后可能停在 Disabled/U3，需要 OS 写 PLS=RxDetect
 * 才能检测 SuperSpeed 设备；USB2 端口不支持 RxDetect，绝不能误写。 */
static uint32_t g_usb3_mask;

/* HCRST 之前的端口快照。
 * Legacy BIOS 从 U 盘启动时，U 盘端口在 BIOS 眼里一定是 CCS=1、
 * PED=1；如果 OS 做 HCRST 之后该端口变成 CCS=0，就说明复位/接管
 * 过程把 BIOS 的端口状态弄丢了，需要改策略（保留端口状态）。 */
static uint32_t g_pre_conn;          /* HCRST 前 CCS=1 的端口位图 */
static uint32_t g_pre_portsc[32];    /* HCRST 前每个端口的 PortSC */
static uint8_t  g_bios_slot_port[65];/* BIOS DCBAA 里 slot -> 根端口映射 */

static const char *g_last_fail = "none";

#define USB_FAIL(msg) do { g_last_fail = (msg); } while (0)

/* ---- 控制器共享状态 ---- */
static int      g_ctrl_ready;     /* xHCI 已初始化（MSC 或键盘） */
static uint32_t g_msc_port;       /* MSC 占用的根端口（0 = 无） */

/* ---- USB HID 启动键盘（独立槽位） ---- */
static uint8_t  g_kbd_ep0_mem[TRB_BYTES]  __attribute__((aligned(4096)));
static uint8_t  g_kbd_in_mem[TRB_BYTES]   __attribute__((aligned(4096)));
static uint8_t  g_kbd_dev_ctx[4096]       __attribute__((aligned(4096)));
static uint8_t  g_kbd_report[64]          __attribute__((aligned(64)));
static struct XhciRing g_kbd_ep0;
static struct XhciRing g_kbd_in;
static uint32_t g_kbd_slot;
static uint32_t g_kbd_dci;
static uint32_t g_kbd_mps;
static uint32_t g_kbd_interval;
static int      g_kbd_ready;
static int      g_kbd_pending;
static int      g_kbd_tried;
static uint64_t g_kbd_last_try;
static uint32_t g_kbd_port;       /* 键盘占用的根端口 */
static uint32_t g_kbd_fail_mask;  /* 已确认不是键盘的端口 */
static int      g_kbd_have_report;/* 本轮事件泵里收到过键盘报告 */

/* ---- USB HID 启动鼠标（与键盘共用控制器，独立槽位） ---- */
static uint32_t g_mouse_port;     /* 鼠标占用的根端口（0 = 无） */
static int      g_mouse_ready;    /* 对外可见的鼠标就绪标志 */
static int      g_mouse_have_report;
static int      g_mouse_pending;
static int      g_hid_slots_cleared; /* BIOS 遗留槽位只清一次 */
static int      hid_pump(void);   /* 事件环统一泵：按槽位分派给键盘/鼠标 */

/* ============================================================
 * 基础工具
 * ============================================================ */

static void u_memset(void *dst, uint8_t v, uint32_t n) {
    uint8_t *d = (uint8_t *)dst;
    for (uint32_t i = 0; i < n; i++) d[i] = v;
}

static void u_memcpy(void *dst, const void *src, uint32_t n) {
    uint8_t *d = (uint8_t *)dst;
    const uint8_t *s = (const uint8_t *)src;
    for (uint32_t i = 0; i < n; i++) d[i] = s[i];
}

static uint64_t u_rdtsc(void) {
    uint32_t lo, hi;
    __asm__ volatile ("rdtsc" : "=a"(lo), "=d"(hi));
    return ((uint64_t)hi << 32) | (uint64_t)lo;
}

static uint32_t u_rd32(const void *p) {
    const volatile uint8_t *b = (const volatile uint8_t *)p;
    return (uint32_t)b[0] | ((uint32_t)b[1] << 8) |
           ((uint32_t)b[2] << 16) | ((uint32_t)b[3] << 24);
}

static void u_wr32(void *p, uint32_t v) {
    volatile uint8_t *b = (volatile uint8_t *)p;
    b[0] = (uint8_t)v;
    b[1] = (uint8_t)(v >> 8);
    b[2] = (uint8_t)(v >> 16);
    b[3] = (uint8_t)(v >> 24);
}

static uint32_t rd32(uint64_t addr) {
    return *(volatile uint32_t *)(uintptr_t)addr;
}

static void wr32(uint64_t addr, uint32_t value) {
    *(volatile uint32_t *)(uintptr_t)addr = value;
}

static uint64_t rd64(uint64_t addr) {
    return *(volatile uint64_t *)(uintptr_t)addr;
}

static void wr64(uint64_t addr, uint64_t value) {
    *(volatile uint64_t *)(uintptr_t)addr = value;
}
/* ============================================================
 * MMIO 缓存类型：标记为 UC
 * ------------------------------------------------------------
 * xHCI 的 BAR 必须按 uncached 访问，否则写合并/乱序会让寄存器
 * 读写失效。使用 2MB 大页的 PWT|PCD（PAT 索引 3 = UC），不依赖
 * PAT MSR 的当前配置。
 * ============================================================ */

/* ============================================================
 * DMA 缓存维护
 * ------------------------------------------------------------
 * xHCI 读 ring / 输入上下文 / 数据缓冲时不会 snoop CPU 缓存。
 * 所有交给控制器的 WB 内存必须先 clflush 写回；IN 传输前也要
 * 先失效，避免旧的脏行在 DMA 之后被写回覆盖设备数据。
 * ============================================================ */

static void cache_flush_range(const void *addr, uint32_t bytes) {
    uintptr_t p = (uintptr_t)addr & ~(uintptr_t)63u;
    uintptr_t end = (uintptr_t)addr + (uintptr_t)bytes;
    while (p < end) {
        __asm__ volatile ("clflush (%0)" :: "r"((void *)p) : "memory");
        p += 64u;
    }
    __asm__ volatile ("mfence" ::: "memory");
}

static void flush_ring(struct XhciRing *ring) {
    cache_flush_range(ring->trbs, TRB_BYTES);
}

static void mark_mmio_uc(uint32_t phys, uint32_t bytes) {    uint32_t start = phys & ~0x1FFFFFu;
    uint64_t end = ((uint64_t)phys + bytes + 0x1FFFFFull) & ~0x1FFFFFull;
    if (end > 0x100000000ull) {
        end = 0x100000000ull;
    }

    for (uint64_t p = start; p < end; p += 0x200000ull) {
        uint32_t pdpt = (uint32_t)((p >> 30) & 3u);
        uint32_t pdi = (uint32_t)((p >> 21) & 0x1FFu);
        uint64_t *pd = (uint64_t *)(uintptr_t)(0x72000u + pdpt * 4096u);
        uint64_t entry = pd[pdi];
        if ((entry & 0x81ull) != 0x81ull) {
            continue;
        }
        entry &= ~((1ull << 3) | (1ull << 4) | (1ull << 12));
        entry |= (1ull << 3) | (1ull << 4);   /* PWT | PCD -> UC */
        pd[pdi] = entry;
        __asm__ volatile ("invlpg (%0)" :: "r"((void *)(uintptr_t)p) : "memory");
    }
}

/* ============================================================
 * 4GB 以上的 BAR 映射
 * ------------------------------------------------------------
 * 内核只建了 0..4GB 的恒等映射（PML4[0] -> PDPT -> 4 张 PD）。
 * q35 会把 qemu-xhci 的 64 位 BAR 放到 0xC000000000 这类高端
 * 地址，直接访问会缺页。这里按需补一层 PML4/PDPT/PD，把 BAR
 * 所在的 2MB 页映射成 UC（PWT|PCD，PAT 索引 3）。
 *
 * 只支持一个高端区域（xHCI 用到的就一个 2MB 页）；vm.c 只处理
 * PDPT 索引 0..3，新增的高端表项不会被它碰到。
 * ============================================================ */

static uint8_t g_hi_pdpt[4096] __attribute__((aligned(4096)));
static uint8_t g_hi_pd[4096]   __attribute__((aligned(4096)));
static int     g_hi_pml4_idx = -1;
static int     g_hi_pdpt_idx = -1;

static int map_high_mmio_uc(uint64_t phys) {
    uint64_t base = phys & ~0x1FFFFFull;
    uint32_t pml4_idx = (uint32_t)((base >> 39) & 0x1FFull);
    uint32_t pdpt_idx = (uint32_t)((base >> 30) & 0x1FFull);
    uint32_t pd_idx   = (uint32_t)((base >> 21) & 0x1FFull);
    uint64_t *pml4 = (uint64_t *)(uintptr_t)0x70000ull;
    uint64_t *pdpt = (uint64_t *)(uintptr_t)0x71000ull;

    if (pml4_idx != 0) {
        if (g_hi_pml4_idx < 0) {
            pml4[pml4_idx] = (uint64_t)(uintptr_t)g_hi_pdpt | 0x03ull;
            g_hi_pml4_idx = (int)pml4_idx;
        } else if (g_hi_pml4_idx != (int)pml4_idx) {
            return 0;
        }
        pdpt = (uint64_t *)(uintptr_t)g_hi_pdpt;
    }

    if (g_hi_pdpt_idx < 0) {
        pdpt[pdpt_idx] = (uint64_t)(uintptr_t)g_hi_pd | 0x03ull;
        g_hi_pdpt_idx = (int)pdpt_idx;
    } else if (g_hi_pdpt_idx != (int)pdpt_idx) {
        return 0;
    }

    /* PS=1 的 2MB 页：P|RW|PWT|PCD */
    ((uint64_t *)(uintptr_t)g_hi_pd)[pd_idx] =
        base | (1ull << 7) | (1ull << 3) | (1ull << 4) | 0x03ull;

    __asm__ volatile ("mfence" ::: "memory");
    __asm__ volatile ("invlpg (%0)" :: "r"((void *)(uintptr_t)base) : "memory");
    return 1;
}

/* ============================================================
 * PCI
 * ============================================================ */

static uint32_t pci_read32(uint8_t bus, uint8_t slot, uint8_t func, uint8_t off) {
    uint32_t addr = 0x80000000u |
                    ((uint32_t)bus << 16) |
                    ((uint32_t)slot << 11) |
                    ((uint32_t)func << 8) |
                    ((uint32_t)off & 0xFCu);
    outl(0xCF8, addr);
    return inl(0xCFC);
}

static uint16_t pci_read16(uint8_t bus, uint8_t slot, uint8_t func, uint8_t off) {
    uint32_t v = pci_read32(bus, slot, func, (uint8_t)(off & 0xFCu));
    return (uint16_t)((v >> ((off & 2u) * 8u)) & 0xFFFFu);
}

static uint8_t pci_read8(uint8_t bus, uint8_t slot, uint8_t func, uint8_t off) {
    uint32_t v = pci_read32(bus, slot, func, (uint8_t)(off & 0xFCu));
    return (uint8_t)((v >> ((off & 3u) * 8u)) & 0xFFu);
}

static void pci_write16(uint8_t bus, uint8_t slot, uint8_t func,
                        uint8_t off, uint16_t value) {
    uint32_t addr = 0x80000000u |
                    ((uint32_t)bus << 16) |
                    ((uint32_t)slot << 11) |
                    ((uint32_t)func << 8) |
                    ((uint32_t)off & 0xFCu);
    outl(0xCF8, addr);
    outw((uint16_t)(0xCFC + (off & 2u)), value);
}

static uint64_t pci_bar64(uint8_t bus, uint8_t slot, uint8_t func, uint8_t off) {
    uint32_t lo = pci_read32(bus, slot, func, off);
    if (lo & 1u) {
        return 0;
    }
    uint64_t bar = (uint64_t)(lo & ~0x0Fu);
    if (((lo >> 1) & 3u) == 2u) {
        uint32_t hi = pci_read32(bus, slot, func, (uint8_t)(off + 4u));
        bar |= ((uint64_t)hi) << 32;
    }
    return bar;
}

/* ============================================================
 * TRB 环
 * ============================================================ */

static void ring_init(struct XhciRing *ring, void *mem) {
    ring->trbs = (struct XhciTrb *)mem;
    ring->enq = 0;
    ring->cycle = 1;
    ring->base_lo = (uint32_t)(uintptr_t)mem;
    ring->base_hi = (uint32_t)(((uint64_t)(uintptr_t)mem) >> 32);
    u_memset(mem, 0, TRB_BYTES);
}

static void ring_push(struct XhciRing *ring, uint32_t dw0, uint32_t dw1,
                      uint32_t dw2, uint32_t type_flags) {
    if (ring->enq >= TRB_COUNT - 1u) {
        struct XhciTrb *link = &ring->trbs[TRB_COUNT - 1u];
        link->dw0 = ring->base_lo;
        link->dw1 = ring->base_hi;
        link->dw2 = 0;
        link->dw3 = TRB_TYPE(TRB_LINK) | TRB_TC | (uint32_t)(ring->cycle & 1u);
        ring->enq = 0;
        ring->cycle ^= 1u;
    }

    struct XhciTrb *t = &ring->trbs[ring->enq];
    t->dw0 = dw0;
    t->dw1 = dw1;
    t->dw2 = dw2;
    t->dw3 = type_flags | (uint32_t)(ring->cycle & 1u);
    ring->enq++;
}

static void doorbell(uint32_t slot, uint32_t target) {
    wr32(g_db + slot * 4u, target);
}

/* ============================================================
 * 事件环
 * ============================================================ */

static int event_wait(uint32_t want_type, uint32_t want_ep,
                      uint32_t *out_dw2, uint32_t *out_dw3,
                      uint64_t timeout) {
    uint64_t start = u_rdtsc();

    for (;;) {
        struct XhciTrb *t = &((struct XhciTrb *)(void *)g_evt_mem)[g_evt_deq];
        uint32_t dw3 = t->dw3;

        if ((dw3 & 1u) == (uint32_t)(g_evt_cycle & 1u)) {
            uint32_t type = (dw3 >> 10) & 0x3Fu;
            uint32_t ep = (dw3 >> 24) & 0xFFu;
            uint32_t ep16 = (dw3 >> 16) & 0xFFu;
            uint32_t dw2 = t->dw2;

            g_evt_deq++;
            if (g_evt_deq >= TRB_COUNT) {
                g_evt_deq = 0;
                g_evt_cycle ^= 1u;
            }
            wr64(g_rt + RT_ERDP,
                 ((uint64_t)(uintptr_t)g_evt_mem) +
                 (uint64_t)g_evt_deq * 16ull + 8ull);

            /* 规范把 Endpoint ID 放在 bits 31:24；部分实现（QEMU）
             * 放在 bits 23:16。两个位置都接受，避免漏掉传输完成。 */
            if (type == want_type &&
                (want_ep == 0xFFFFFFFFu || ep == want_ep || ep16 == want_ep)) {
                if (out_dw2) *out_dw2 = dw2;
                if (out_dw3) *out_dw3 = dw3;
                return 1;
            }
            continue;
        }

        if (u_rdtsc() - start > timeout) {
            struct XhciTrb *e =
                &((struct XhciTrb *)(void *)g_evt_mem)[g_evt_deq];
            USB_PRINTK("[USB] evt timeout type=%u ep=%u deq=%u cyc=%u raw=%x %x %x %x\n",
                   want_type, want_ep, g_evt_deq,
                   (unsigned int)g_evt_cycle,
                   e->dw0, e->dw1, e->dw2, e->dw3);
            for (uint32_t i = 0; i < 12u; i++) {
                struct XhciTrb *q =
                    &((struct XhciTrb *)(void *)g_evt_mem)[i];
                USB_PRINTK("  E%u=%x,%x", i, q->dw2, q->dw3);
            }
            USB_PRINTK("\n");
            return 0;
        }
    }
}

/* 非阻塞取出一个事件（供 USB 键盘轮询使用）。同时会推进 ERDP。 */
static int event_poll_one(uint32_t *out_type, uint32_t *out_ep,
                          uint32_t *out_dw2, uint32_t *out_dw3) {
    struct XhciTrb *t = &((struct XhciTrb *)(void *)g_evt_mem)[g_evt_deq];

    if ((t->dw3 & 1u) != (uint32_t)(g_evt_cycle & 1u)) return 0;

    g_evt_deq++;
    if (g_evt_deq >= TRB_COUNT) {
        g_evt_deq = 0;
        g_evt_cycle ^= 1u;
    }
    wr64(g_rt + RT_ERDP,
         ((uint64_t)(uintptr_t)g_evt_mem) +
         (uint64_t)g_evt_deq * 16ull + 8ull);

    if (out_type) *out_type = (t->dw3 >> 10) & 0x3Fu;
    if (out_ep)   *out_ep   = (t->dw3 >> 24) & 0xFFu;
    if (out_dw2)  *out_dw2  = t->dw2;
    if (out_dw3)  *out_dw3  = t->dw3;
    return 1;
}

/* 跳过 HCRST 时，BIOS 已经占用了若干 slot（QEMU/SeaBIOS 是 slot 1）。
 * 不先释放，Enable Slot 拿到的新 slot 去 Address Device 会返回
 * CC=5（TRB Error，端口已归属旧 slot）。这里把所有 slot 发一遍
 * Disable Slot，然后一次性抽干完成事件。 */
static void disable_existing_slots(void) {
    uint32_t n = g_max_slots;
    if (n > 64u) n = 64u;

    for (uint32_t s = 1; s <= n; s++) {
        ring_push(&g_cmd, 0, 0, 0,
                  TRB_TYPE(TRB_DISABLE_SLOT) | (s << 24));
    }
    flush_ring(&g_cmd);
    doorbell(0, 0);

    uint32_t got = 0;
    uint64_t t0 = u_rdtsc();
    while (got < n && (u_rdtsc() - t0) < 500000000ull) {
        uint32_t dw2 = 0, dw3 = 0;
        if (!event_wait(TRB_EVT_CMD, 0xFFFFFFFFu, &dw2, &dw3,
                        20000000ull)) {
            break;
        }
        got++;
    }
    USB_PRINTK("[USB] disable slots: drained %u event(s)\n", got);
}

static int wait_bits_clear(uint64_t addr, uint32_t mask, uint64_t timeout) {
    uint64_t start = u_rdtsc();
    while (rd32(addr) & mask) {
        if (u_rdtsc() - start > timeout) {
            return 0;
        }
    }
    return 1;
}

static int wait_bits_set(uint64_t addr, uint32_t mask, uint64_t timeout) {
    uint64_t start = u_rdtsc();
    while ((rd32(addr) & mask) != mask) {
        if (u_rdtsc() - start > timeout) {
            return 0;
        }
    }
    return 1;
}

/* ============================================================
 * 控制传输
 * ============================================================ */

static int control_transfer(uint8_t bm, uint8_t br, uint16_t wvalue,
                            uint16_t windex, void *buf, uint16_t len, int in) {
    ring_push(&g_ep0,
              (uint32_t)bm | ((uint32_t)br << 8) | ((uint32_t)wvalue << 16),
              (uint32_t)windex | ((uint32_t)len << 16),
              8u,
              TRB_TYPE(TRB_SETUP) | TRB_IDT);

    if (len != 0) {
        uint32_t addr = (uint32_t)(uintptr_t)buf;
        ring_push(&g_ep0, addr,
                  (uint32_t)(((uint64_t)(uintptr_t)buf) >> 32),
                  (uint32_t)len,
                  TRB_TYPE(TRB_DATA) | (in ? TRB_DIR_IN : 0u));
    }

    uint32_t status_dir = (len != 0 && in) ? 0u : TRB_DIR_IN;
    ring_push(&g_ep0, 0, 0, 0,
              TRB_TYPE(TRB_STATUS) | status_dir | TRB_IOC);

    flush_ring(&g_ep0);
    if (len != 0) {
        cache_flush_range(buf, len);
    }

    doorbell(g_slot, 1);

    uint32_t dw2 = 0, dw3 = 0;
    if (!event_wait(TRB_EVT_TRANSFER, 1u, &dw2, &dw3, USB_TIMEOUT_XFER)) {
        return 0;
    }
    if (len != 0) {
        cache_flush_range(buf, len);
    }
    uint32_t cc = (dw2 >> 24) & 0xFFu;
    return (cc == 1u || cc == 13u);
}

/* ============================================================
 * Bulk 传输
 * ============================================================ */

static int bulk_transfer(uint32_t dci, void *buf, uint32_t len, int in) {
    struct XhciRing *ring = in ? &g_bin : &g_bout;

    ring_push(ring,
              (uint32_t)(uintptr_t)buf,
              (uint32_t)(((uint64_t)(uintptr_t)buf) >> 32),
              len,
              TRB_TYPE(TRB_NORMAL) | TRB_IOC);

    flush_ring(ring);
    cache_flush_range(buf, len);

    doorbell(g_slot, dci);

    uint32_t dw2 = 0, dw3 = 0;
    if (!event_wait(TRB_EVT_TRANSFER, dci, &dw2, &dw3, USB_TIMEOUT_XFER)) {
        cache_flush_range(g_dev_ctx, sizeof(g_dev_ctx));
        uint32_t *dc = (uint32_t *)(void *)g_dev_ctx;
        USB_PRINTK("[USB] bulk timeout dci=%u len=%u in=%u sts=0x%x epdeq=%x:%x\n",
               dci, len, in, (unsigned int)rd32(g_op + OP_USBSTS),
               dc[dci * 8u + 3u], dc[dci * 8u + 2u]);
        return 0;
    }
    cache_flush_range(buf, len);
    uint32_t cc = (dw2 >> 24) & 0xFFu;
    if (cc != 1u && cc != 13u) {
        USB_PRINTK("[USB] bulk cc=%u dci=%u len=%u in=%u\n", cc, dci, len, in);
    }
    return (cc == 1u || cc == 13u);
}

/* ============================================================
 * BOT（Bulk-Only Transport）
 * ============================================================ */

static int bot_command(const uint8_t *cb, uint32_t cb_len,
                       void *data, uint32_t data_len, int data_in) {
    u_memset(g_cbw, 0, 31);
    u_wr32(g_cbw + 0,  0x43425355u);          /* "USBC" */
    g_tag++;
    u_wr32(g_cbw + 4,  g_tag);
    u_wr32(g_cbw + 8,  data_len);
    g_cbw[12] = (uint8_t)(data_in ? 0x80 : 0x00);
    g_cbw[13] = 0;
    g_cbw[14] = (uint8_t)cb_len;
    for (uint32_t i = 0; i < cb_len && i < 16u; i++) {
        g_cbw[15 + i] = cb[i];
    }

    if (!bulk_transfer(g_dci_out, g_cbw, 31u, 0)) {
        USB_PRINTK("[USB] bot: CBW stage failed\n");
        return 0;
    }

    if (data_len != 0) {
        if (!bulk_transfer(data_in ? g_dci_in : g_dci_out,
                           data, data_len, data_in)) {
            USB_PRINTK("[USB] bot: data stage failed (in=%u len=%u)\n",
                   (unsigned int)data_in, data_len);
            return 0;
        }
    }

    if (!bulk_transfer(g_dci_in, g_csw, 13u, 1)) {
        USB_PRINTK("[USB] bot: CSW stage failed\n");
        return 0;
    }

    if (u_rd32(g_csw + 0) != 0x53425355u) {   /* "USBS" */
        USB_PRINTK("[USB] bad CSW sig=0x%x tag=%u\n",
               u_rd32(g_csw + 0), u_rd32(g_csw + 4));
        return 0;
    }
    if (u_rd32(g_csw + 4) != g_tag) {
        USB_PRINTK("[USB] CSW tag mismatch %u != %u\n",
               u_rd32(g_csw + 4), g_tag);
        return 0;
    }
    if (g_csw[12] != 0u) {
        USB_PRINTK("[USB] CSW status=%u\n", (unsigned int)g_csw[12]);
        return 0;
    }
    return 1;
}

/* ============================================================
 * 控制器初始化
 * ============================================================ */

/* ============================================================
 * xHCI Legacy Support Hand-Off
 * ------------------------------------------------------------
 * Legacy BIOS 通过 xHCI 扩展能力中的 USB Legacy Support（ID 1）
 * 保留控制器所有权。只要 BIOS-owned semaphore 还置位，BIOS 的
 * SMM 就可能拦截 MMIO / 复位端口，OS 的任何复位和枚举都会失败。
 *
 * 流程与 EHCI 相同：置 OS-owned，等待 BIOS-owned 清零（规范建议
 * 1 秒），然后关闭 USBLEGCTLSTS 低 16 位的 SMI 使能。BIOS 不释放
 * （"xHCI Hand-off" 关闭）时与 Linux 一致：打印警告后强制继续，
 * 由后续 HCRST 是否超时来决定能否真正使用控制器。
 *
 * xECP 指针在 HCCPARAMS1 的 bits 16..31，单位 dword；
 * 每个扩展能力第一个 DWORD 的 bit 8..15 是下一个能力的 dword 偏移。
 * ============================================================ */

static int xhci_legacy_handoff(uint64_t base) {
    uint32_t hcc1 = rd32(base + XHCI_HCCPARAMS1);
    uint32_t xecp = (hcc1 >> 16) & 0xFFFFu;

    USB_PRINTK("[USB] xHCI hcc1=0x%x xecp=%u\n",
           (unsigned int)hcc1, (unsigned int)xecp);

    if (xecp == 0u) {
        USB_PRINTK("[USB] xHCI legacy: no xECP, firmware declares no handoff\n");
        return 0;
    }

    uint64_t off = (uint64_t)xecp * 4ull;
    for (int guard = 0; guard < 64; guard++) {
        uint32_t cap = rd32(base + off);
        uint32_t id = cap & 0xFFu;
        uint32_t next = (cap >> 8) & 0xFFu;

        USB_PRINTK("[USB] xECP off=0x%x id=%u next=%u cap=0x%x\n",
               (unsigned int)off, (unsigned int)id, (unsigned int)next,
               (unsigned int)cap);

        if (id == 1u) {
            uint32_t v = cap;
            int bios_owned = (int)((v >> 16) & 1u);
            int os_owned = (int)((v >> 24) & 1u);

            USB_PRINTK("[USB] xHCI legacy cap@0x%x bios=%d os=%d\n",
                   (unsigned int)off, bios_owned, os_owned);

            if (os_owned) {
                return 1;
            }

            if (bios_owned) {
                wr32(base + off, v | (1u << 24));

                uint64_t start = u_rdtsc();
                while ((rd32(base + off) & (1u << 16)) != 0u) {
                    if (u_rdtsc() - start > USB_TIMEOUT_INIT) {
                        USB_PRINTK("[USB] xHCI BIOS handoff timeout\n");
                        return 2;
                    }
                }
                USB_PRINTK("[USB] xHCI BIOS handoff complete\n");
            }

            return 1;
        }

        if (next == 0u) {
            break;
        }
        off = (uint64_t)next * 4ull;
    }

    USB_PRINTK("[USB] xHCI legacy: USBLEGSUP absent, no handoff needed\n");
    return 1;
}

/* ============================================================
 * Supported Protocol 解析
 * ------------------------------------------------------------
 * xECP 里 Capability ID 2 描述一组端口的协议：
 *   DWORD0 bits24..31 = 协议大版本（0x02=USB2，0x03=USB3）
 *   DWORD2 bits0..7   = 起始端口号，bits8..15 = 端口数量
 * USB3 端口在 BIOS 移交后可能停在 Disabled/U3，端口状态机不会
 * 主动探测设备；必须由 OS 写 PLS=RxDetect 才能看到 SuperSpeed
 * 设备（USB2 设备会落到同一物理口的 USB2 逻辑端口上）。
 * ============================================================ */

static void xhci_parse_protocols(void) {
    uint32_t hcc1 = rd32(g_mmio + XHCI_HCCPARAMS1);
    uint32_t xecp = (hcc1 >> 16) & 0xFFFFu;

    g_usb3_mask = 0;

    if (xecp == 0u) {
        USB_PRINTK("[USB] proto: no xECP (hcc1=0x%x)\n", (unsigned int)hcc1);
        return;
    }

    uint64_t off = (uint64_t)xecp * 4ull;
    for (int guard = 0; guard < 64; guard++) {
        uint32_t cap = rd32(g_mmio + off);
        uint32_t id = cap & 0xFFu;
        uint32_t next = (cap >> 8) & 0xFFu;
        uint32_t rev = (cap >> 24) & 0xFFu;

        if (id == 2u) {
            uint32_t d3 = rd32(g_mmio + off + 8u);
            uint32_t first = d3 & 0xFFu;
            uint32_t count = (d3 >> 8) & 0xFFu;

            if (count > 0u) {
                USB_PRINTK("[USB] proto rev=%u ports %u..%u\n",
                       (unsigned int)rev, (unsigned int)first,
                       (unsigned int)(first + count - 1u));
            }
            if (rev == 3u) {
                for (uint32_t p = first;
                     p < first + count && p < 32u; p++) {
                    if (p >= 1u) {
                        g_usb3_mask |= (1u << p);
                    }
                }
            }
        }

        if (next == 0u) {
            break;
        }
        off = (uint64_t)next * 4ull;
    }
}

static int find_xhci(void) {
    for (uint32_t bus = 0; bus < 256u; bus++) {
        for (uint8_t slot = 0; slot < 32; slot++) {
            uint32_t id = pci_read32((uint8_t)bus, slot, 0, 0x00);
            if (id == 0xFFFFFFFFu) {
                continue;
            }
            uint8_t header = pci_read8((uint8_t)bus, slot, 0, 0x0E);
            uint8_t funcs = (header & 0x80u) ? 8u : 1u;

            for (uint8_t fn = 0; fn < funcs; fn++) {
                uint32_t cfg = pci_read32((uint8_t)bus, slot, fn, 0x00);
                if (cfg == 0xFFFFFFFFu) {
                    continue;
                }
                uint8_t prog = pci_read8((uint8_t)bus, slot, fn, 0x09);
                uint8_t sub  = pci_read8((uint8_t)bus, slot, fn, 0x0A);
                uint8_t cls  = pci_read8((uint8_t)bus, slot, fn, 0x0B);

                if (cls != 0x0Cu || sub != 0x03u || prog != 0x30u) {
                    continue;
                }

                uint64_t bar = pci_bar64((uint8_t)bus, slot, fn, 0x10);
                if (bar == 0) {
                    continue;   /* 该功能没有可用的 MMIO BAR */
                }

                uint16_t cmd = pci_read16((uint8_t)bus, slot, fn, 0x04);
                pci_write16((uint8_t)bus, slot, fn, 0x04,
                            (uint16_t)(cmd | 0x0006u));   /* MEM | MASTER */

                if (bar >= 0x100000000ull) {
                    if (!map_high_mmio_uc(bar)) {
                        USB_PRINTK("[USB] xHCI BAR0 hi=0x%x lo=0x%x cannot map\n",
                               (unsigned int)(bar >> 32), (unsigned int)bar);
                        continue;
                    }
                } else {
                    mark_mmio_uc((uint32_t)bar, 64u * 1024u);
                }
                g_mmio = bar;
                USB_PRINTK("[USB] xHCI bus=%u slot=%u fn=%u BAR0 hi=0x%x lo=0x%x\n",
                       (unsigned int)bus, (unsigned int)slot,
                       (unsigned int)fn,
                       (unsigned int)(bar >> 32), (unsigned int)bar);

                /* 必须在读取 CAPLENGTH 之后、任何 HCRST 之前完成接管。
                 * 读取 MMIO 只依赖 BAR，不会触发 SMI 竞争。 */
                g_diag_legacy = xhci_legacy_handoff(bar);
                g_diag_bus = (int)bus;
                g_diag_slot = (int)slot;
                g_diag_fn = (int)fn;
                g_diag_bar = bar;
                return 1;
            }
        }
    }
    return 0;
}

static int controller_init(void) {
    if (g_diag_legacy == 2) {
        USB_PRINTK("[USB] firmware keeps ownership, refuse to touch xHCI\n");
        USB_FAIL("firmware still owns xHCI");
        return 0;
    }

    uint32_t cap = rd32(g_mmio + XHCI_CAPLENGTH);
    g_caplen = cap & 0xFFu;
    g_op = g_mmio + g_caplen;

    /* 在端口状态机启动前解析协议，确定哪些端口是 USB3。 */
    xhci_parse_protocols();

    uint32_t hcs1 = rd32(g_mmio + XHCI_HCSPARAMS1);
    g_max_slots = hcs1 & 0xFFu;
    g_max_ports = (hcs1 >> 24) & 0xFFu;
    if (g_max_slots == 0) {
        USB_PRINTK("[USB] no slots (hcs1=0x%x)\n", hcs1);
        return 0;
    }
    if (g_max_slots > 64u) {
        g_max_slots = 64u;
    }

    USB_PRINTK("[USB] cap=0x%x slots=%u ports=%u\n",
           cap, g_max_slots, g_max_ports);
    if (g_max_ports == 0) {
        return 0;
    }

    uint32_t dboff = rd32(g_mmio + XHCI_DBOFF) & ~0x3u;
    uint32_t rtsoff = rd32(g_mmio + XHCI_RTSOFF) & ~0x1Fu;
    g_db = g_mmio + dboff;
    g_rt = g_mmio + rtsoff;

    /* 在停控制器/复位之前抓一份 BIOS 留下的端口快照。
     * 这是判断"U 盘端口是不是被 HCRST 弄丢"的唯一依据：BIOS 能从
     * U 盘启动，说明那个端口此刻至少有 CCS=1（通常还有 PED=1）。 */
    g_pre_conn = 0;
    for (uint32_t p = 1; p <= g_max_ports && p < 32u; p++) {
        uint32_t v = rd32(g_op + OP_PORTS + (p - 1u) * 0x10u);
        g_pre_portsc[p] = v;
        if (v & 1u) {
            g_pre_conn |= (1u << p);
        }
    }
    USB_PRINTK("[USB] pre-reset conn=0x%x\n", g_pre_conn);

    /* 在覆盖 DCBAA 之前，读 BIOS 留下的设备上下文，建立
     * slot -> 根端口 的精确映射。BIOS 的 DCBAA 指向它自己的
     * 设备上下文数组；Slot Context.dword1[16:23] 就是根端口号。
     * 有了这张表，接管时就能复用"正好属于该端口"的 slot，
     * 不会把别的设备错绑到当前端口。 */
    u_memset(g_bios_slot_port, 0, sizeof(g_bios_slot_port));
    {
        uint64_t old_dcbaap = rd64(g_op + OP_DCBAAP);
        if (old_dcbaap != 0 && old_dcbaap < 0x100000000ull) {
            uint64_t *old = (uint64_t *)(uintptr_t)old_dcbaap;
            for (uint32_t s = 1; s <= g_max_slots && s < 65u; s++) {
                uint64_t ctx = old[s];
                if (ctx == 0 || ctx >= 0x100000000ull || (ctx & 0x3Fu)) {
                    continue;
                }
                uint32_t d0 = *(volatile uint32_t *)(uintptr_t)ctx;
                uint32_t d1 = *(volatile uint32_t *)(uintptr_t)(ctx + 4u);
                uint32_t d3 = *(volatile uint32_t *)(uintptr_t)(ctx + 12u);
                uint32_t port = (d1 >> 16) & 0xFFu;
                uint32_t speed = (d0 >> 20) & 0xFu;
                uint32_t state = (d3 >> 27) & 0x1Fu;
                /* 只接受"看起来像真的设备上下文"的条目：
                 * Slot State 1..3（Enabled/Addressed/Configured）、
                 * Speed 1..4、端口号在范围内。内存被复用时这些
                 * 字段通常是垃圾，直接丢弃比错绑设备安全。 */
                if (state < 1u || state > 3u) {
                    continue;
                }
                if (speed < 1u || speed > 4u) {
                    continue;
                }
                if (port >= 1u && port <= g_max_ports) {
                    g_bios_slot_port[s] = (uint8_t)port;
                }
            }
            for (uint32_t s = 1; s <= g_max_slots && s < 65u; s++) {
                if (g_bios_slot_port[s]) {
                    USB_PRINTK("[USB] bios slot%u -> port%u\n",
                           s, (unsigned int)g_bios_slot_port[s]);
                }
            }
        }
    }

    /* 先停控制器：HCH（USBSTS.bit0）置位才表示已停止。
     * BIOS 从 U 盘启动后控制器可能仍有活动端口/未完成传输，
     * halt 可能超过 1 秒。这里不能直接放弃：紧随其后的 HCRST
     * 会强制复位整个控制器，能把它从 BIOS 留下的状态里救回来。
     * Linux 的 xhci 驱动同样在 halt 超时后继续复位流程。 */
    if ((rd32(g_op + OP_USBSTS) & 1u) == 0) {
        wr32(g_op + OP_USBCMD, rd32(g_op + OP_USBCMD) & ~1u);
        if (!wait_bits_set(g_op + OP_USBSTS, 1u, USB_TIMEOUT_INIT)) {
            USB_PRINTK("[USB] halt timeout sts=0x%x, forcing reset\n",
                   rd32(g_op + OP_USBSTS));
        }
    }

    /* 不再做 HCRST。
     * 2026-11-29 真机证据（昭阳 K42-80，Insyde BIOS，legacy=none）：
     *   pre-rst : p3=E03  -> CCS=1 PED=1 PLS=0 speed=3 (High Speed)
     *   HCRST 后 : p3=206E1 -> CCS=1 PED=0 PLS=7 Polling speed=1
     * 即 BIOS 已经把 U 盘端口置为 Enabled，HCRST 反而把它打回 Polling，
     * 之后对任何端口发起 PR 都无法再进入 Enabled（p2/p5/p7 同样）。
     * 因此保留 BIOS 的端口状态，只重建控制器内部环。 */
    USB_PRINTK("[USB] skip HCRST, adopt BIOS port state\n");
    if ((rd32(g_op + OP_USBSTS) & (1u << 11)) != 0u) {
        /* CNR：控制器尚未 ready 时不能写 DCBAA/CRCR，等一小会。 */
        (void)wait_bits_clear(g_op + OP_USBSTS, 1u << 11, USB_TIMEOUT_INIT);
    }

    /* 4KB 页 */
    wr32(g_op + OP_PAGESIZE, 1u);

    /* 槽位数量 */
    wr32(g_op + OP_CONFIG, g_max_slots);

    /* 设备上下文基址数组 */
    u_memset(g_dcbaa, 0, sizeof(g_dcbaa));
    wr64(g_op + OP_DCBAAP, (uint64_t)(uintptr_t)g_dcbaa);

    /* 命令环 */
    ring_init(&g_cmd, g_cmd_mem);
    wr64(g_op + OP_CRCR, ((uint64_t)(uintptr_t)g_cmd_mem) | 1ull);

    /* 事件环 */
    u_memset(g_evt_mem, 0, sizeof(g_evt_mem));
    g_evt_deq = 0;
    g_evt_cycle = 1;
    u_memset(&g_erst, 0, sizeof(g_erst));
    g_erst.base = (uint64_t)(uintptr_t)g_evt_mem;
    g_erst.size = TRB_COUNT;
    wr32(g_rt + RT_ERSTSZ, 1u);
    wr64(g_rt + RT_ERSTBA, (uint64_t)(uintptr_t)&g_erst);
    wr64(g_rt + RT_ERDP, (uint64_t)(uintptr_t)g_evt_mem);

    /* 启动 */
    wr32(g_op + OP_USBCMD, rd32(g_op + OP_USBCMD) | 0x1u | 0x4u);
    if (!wait_bits_clear(g_op + OP_USBSTS, 1u, USB_TIMEOUT_INIT)) {
        USB_PRINTK("[USB] run timeout sts=0x%x\n", rd32(g_op + OP_USBSTS));
        return 0;
    }

    /* 不在这里拆 slot：真机上 Disable Slot 可能把端口一起打掉。
     * 枚举时先尝试沿用 BIOS 的 slot（非破坏性），失败再统一拆。 */

    /* 只给尚未上电的端口补一次 PP，已经上电的端口一个字节都不写。
     * Run/Stop 重新置位后端口状态机会自己走 RxDetect/Polling，
     * 此时对 PortSC 的多余写入会打断采样，反而让端口停在中间态。 */
    g_diag_conn = 0;
    for (uint32_t p = 1; p <= g_max_ports; p++) {
        uint64_t addr = g_op + OP_PORTS + (p - 1u) * 0x10u;
        uint32_t v = rd32(addr);

        if ((v & (1u << 9)) == 0u) {
            wr32(addr, (v & ~0x00FF0000u) | (1u << 9));
        }
    }

    /* 控制器 Run 后端口状态机需要一点时间更新 CCS。 */
    {
        uint64_t t0 = u_rdtsc();
        while (u_rdtsc() - t0 < 200000000ull) {
            __asm__ volatile ("pause");
        }
    }

    /* 上电/检测完成后再记录连接状态，diag 与枚举都以这份为准。 */
    for (uint32_t p = 1; p <= g_max_ports; p++) {
        uint64_t addr = g_op + OP_PORTS + (p - 1u) * 0x10u;
        uint32_t v = rd32(addr);
        if ((v & 1u) && p < 64u) {
            g_diag_conn |= (1u << p);
            g_diag_speed[p] = (v >> 10) & 0xFu;
        }
    }

    USB_PRINTK("[USB] ring=0x%x dcbaap=0x%x erdp=0x%x\n",
           (unsigned int)rd32(g_op + OP_CRCR),
           (unsigned int)rd32(g_op + OP_DCBAAP),
           (unsigned int)rd32(g_rt + RT_ERDP));

    return 1;
}

static int port_reset(uint32_t port) {
    uint64_t addr = g_op + OP_PORTS + (port - 1u) * 0x10u;
    uint32_t v = rd32(addr);
    uint32_t before = v;
    uint32_t chg = 0x00FF0000u;

    if ((v & 1u) == 0u) {
        return 0;
    }

    USB_PRINTK("[USB] port%u reset enter portsc=0x%x pls=%u ped=%u ccs=%u "
           "speed=%u usb3=%u\n",
           port, v, (unsigned int)((v >> 5) & 0xFu),
           (unsigned int)((v >> 1) & 1u), (unsigned int)(v & 1u),
           (unsigned int)((v >> 10) & 0xFu),
           (unsigned int)((g_usb3_mask >> port) & 1u));

    if (v & chg) {
        wr32(addr, (v & chg) | (1u << 9));
    }

    v = rd32(addr);
    v = (v & ~chg) | (1u << 9) | (1u << 4);
    wr32(addr, v);

    uint32_t after = rd32(addr);
    USB_PRINTK("[USB] port%u PR written portsc=0x%x pls=%u ped=%u "
           "prc=%u plc=%u\n",
           port, after, (unsigned int)((after >> 5) & 0xFu),
           (unsigned int)((after >> 1) & 1u),
           (unsigned int)((after >> 20) & 1u),
           (unsigned int)((after >> 21) & 1u));

    uint64_t start = u_rdtsc();
    for (;;) {
        v = rd32(addr);
        if (v & (1u << 20)) {
            wr32(addr, (1u << 20) | (1u << 9));
            break;
        }
        if (((v & (1u << 4)) == 0u) && (v & 2u)) {
            break;
        }
        if (u_rdtsc() - start > USB_TIMEOUT_INIT) {
            USB_PRINTK("[USB] port%u reset timeout before=0x%x now=0x%x "
                   "pls=%u ped=%u prc=%u plc=%u\n",
                   port, before, v, (unsigned int)((v >> 5) & 0xFu),
                   (unsigned int)((v >> 1) & 1u),
                   (unsigned int)((v >> 20) & 1u),
                   (unsigned int)((v >> 21) & 1u));
            return 0;
        }
    }

    start = u_rdtsc();
    for (;;) {
        v = rd32(addr);
        if ((v & 1u) && (v & 2u)) {
            USB_PRINTK("[USB] port%u reset ok portsc=0x%x speed=%u pls=%u\n",
                   port, v, (unsigned int)((v >> 10) & 0xFu),
                   (unsigned int)((v >> 5) & 0xFu));
            return 1;
        }
        if (u_rdtsc() - start > USB_TIMEOUT_INIT) {
            USB_PRINTK("[USB] port%u not enabled portsc=0x%x pls=%u "
                   "ped=%u prc=%u plc=%u\n",
                   port, v, (unsigned int)((v >> 5) & 0xFu),
                   (unsigned int)((v >> 1) & 1u),
                   (unsigned int)((v >> 20) & 1u),
                   (unsigned int)((v >> 21) & 1u));
            return 0;
        }
    }
}

/* ============================================================
 * 枚举
 * ============================================================ */

static int scsi_probe(void);

static int enable_slot(uint32_t *slot_out) {
    ring_push(&g_cmd, 0, 0, 0, TRB_TYPE(TRB_ENABLE_SLOT));
    flush_ring(&g_cmd);
    doorbell(0, 0);

    uint32_t dw2 = 0, dw3 = 0;
    if (!event_wait(TRB_EVT_CMD, 0xFFFFFFFFu, &dw2, &dw3, USB_TIMEOUT_INIT)) {
        struct XhciTrb *e =
            &((struct XhciTrb *)(void *)g_evt_mem)[g_evt_deq];
        USB_PRINTK("[USB] enable slot timeout evt=%x %x %x %x deq=%u cyc=%u sts=%x\n",
               e->dw0, e->dw1, e->dw2, e->dw3,
               g_evt_deq, g_evt_cycle,
               (unsigned int)rd32(g_op + OP_USBSTS));
        return 0;
    }
    if (((dw2 >> 24) & 0xFFu) != 1u) {
        USB_PRINTK("[USB] enable slot cc=%u\n", (unsigned int)((dw2 >> 24) & 0xFFu));
        return 0;
    }
    uint32_t slot = (dw3 >> 24) & 0xFFu;
    if (slot == 0 || slot > g_max_slots) {
        return 0;
    }
    *slot_out = slot;
    return 1;
}

static int address_device(uint32_t slot, uint32_t port, uint32_t speed) {
    u_memset(g_dev_ctx, 0, sizeof(g_dev_ctx));
    ((uint64_t *)(void *)g_dcbaa)[slot] = (uint64_t)(uintptr_t)g_dev_ctx;

    u_memset(g_in_ctx, 0, sizeof(g_in_ctx));
    uint32_t *ictx = (uint32_t *)(void *)g_in_ctx;

    ictx[1] = (1u << 0) | (1u << 1);    /* slot + EP0 */

    uint32_t *slotc = ictx + 8;          /* offset 32 */
    slotc[0] = (speed << 20) | (1u << 27);
    slotc[1] = (port << 16);

    uint32_t mps = (speed == 4u) ? 512u : (speed == 3u ? 64u : 8u);
    uint32_t *ep0 = ictx + 16;           /* offset 64 */
    ep0[1] = (mps << 16) | (3u << 1) | (4u << 3);
    ep0[2] = ((uint32_t)(uintptr_t)g_ep0_mem) | 1u;
    ep0[3] = (uint32_t)(((uint64_t)(uintptr_t)g_ep0_mem) >> 32);
    ep0[4] = 8u << 16;

    ring_init(&g_ep0, g_ep0_mem);

    ring_push(&g_cmd,
              (uint32_t)(uintptr_t)g_in_ctx,
              (uint32_t)(((uint64_t)(uintptr_t)g_in_ctx) >> 32),
              0,
              TRB_TYPE(TRB_ADDRESS_DEV) | (slot << 24));
    cache_flush_range(g_in_ctx, sizeof(g_in_ctx));
    cache_flush_range(g_dcbaa, sizeof(g_dcbaa));
    flush_ring(&g_cmd);
    doorbell(0, 0);

    uint32_t dw2 = 0, dw3 = 0;
    if (!event_wait(TRB_EVT_CMD, 0xFFFFFFFFu, &dw2, &dw3, USB_TIMEOUT_INIT)) {
        USB_PRINTK("[USB] address dev: no event\n");
        return 0;
    }
    uint32_t cc = (dw2 >> 24) & 0xFFu;
    if (cc != 1u) {
        USB_PRINTK("[USB] address dev cc=%u slot=%u dw3=0x%x\n",
               cc, slot, dw3);
        return 0;
    }
    return 1;
}

static int configure_endpoints(uint32_t slot, uint32_t port, uint32_t speed) {
    u_memset(g_in_ctx, 0, sizeof(g_in_ctx));
    uint32_t *ictx = (uint32_t *)(void *)g_in_ctx;

    ictx[1] = (1u << 0) |
              (1u << g_dci_in) |
              (1u << g_dci_out);

    uint32_t entries = (g_dci_in > g_dci_out) ? g_dci_in : g_dci_out;
    uint32_t *slotc = ictx + 8;
    slotc[0] = (speed << 20) | (entries << 27);
    slotc[1] = (port << 16);

    uint32_t *ep_out = ictx + (g_dci_out + 1u) * 8u;
    ep_out[0] = 0;
    ep_out[1] = (g_mps_out << 16) | (3u << 1) | (2u << 3);
    ep_out[2] = ((uint32_t)(uintptr_t)g_bout_mem) | 1u;
    ep_out[3] = (uint32_t)(((uint64_t)(uintptr_t)g_bout_mem) >> 32);
    ep_out[4] = g_mps_out << 16;

    uint32_t *ep_in = ictx + (g_dci_in + 1u) * 8u;
    ep_in[0] = 0;
    ep_in[1] = (g_mps_in << 16) | (3u << 1) | (6u << 3);
    ep_in[2] = ((uint32_t)(uintptr_t)g_bin_mem) | 1u;
    ep_in[3] = (uint32_t)(((uint64_t)(uintptr_t)g_bin_mem) >> 32);
    ep_in[4] = g_mps_in << 16;

    ring_init(&g_bin, g_bin_mem);
    ring_init(&g_bout, g_bout_mem);

    ring_push(&g_cmd,
              (uint32_t)(uintptr_t)g_in_ctx,
              (uint32_t)(((uint64_t)(uintptr_t)g_in_ctx) >> 32),
              0,
              TRB_TYPE(TRB_CONFIGURE_EP) | (slot << 24));
    cache_flush_range(g_in_ctx, sizeof(g_in_ctx));
    flush_ring(&g_cmd);
    doorbell(0, 0);

    uint32_t dw2 = 0, dw3 = 0;
    if (!event_wait(TRB_EVT_CMD, 0xFFFFFFFFu, &dw2, &dw3, USB_TIMEOUT_INIT)) {
        return 0;
    }
    uint32_t cc = (dw2 >> 24) & 0xFFu;
    if (cc != 1u) {
        USB_PRINTK("[USB] configure ep cc=%u\n", cc);
        return 0;
    }

    /* 读回设备上下文，确认端点状态（0=Disabled, 1=Running） */
    cache_flush_range(g_dev_ctx, sizeof(g_dev_ctx));
    uint32_t *dc = (uint32_t *)(void *)g_dev_ctx;
    USB_PRINTK("[USB] slot=%u configured, ep IN=%u OUT=%u state=%u/%u\n",
           g_slot, g_dci_in, g_dci_out,
           dc[g_dci_in * 8u] & 7u, dc[g_dci_out * 8u] & 7u);
    return 1;
}

static int parse_config(uint32_t *mps_in, uint32_t *mps_out,
                        uint32_t *dci_in, uint32_t *dci_out) {
    uint32_t total = 0;
    uint32_t got = 0;

    if (!control_transfer(0x80, 6, (DESC_CONFIG << 8), 0,
                          g_desc, 9, 1)) {
        return 0;
    }
    total = (uint32_t)g_desc[2] | ((uint32_t)g_desc[3] << 8);
    if (total < 9u || total > sizeof(g_desc)) {
        return 0;
    }
    if (!control_transfer(0x80, 6, (DESC_CONFIG << 8), 0,
                          g_desc, (uint16_t)total, 1)) {
        return 0;
    }
    got = total;

    int msc = 0;
    uint32_t in_addr = 0, out_addr = 0;
    uint32_t in_mps = 0, out_mps = 0;

    uint32_t i = 0;
    while (i + 2u <= got) {
        uint32_t len = g_desc[i];
        uint32_t type = g_desc[i + 1];
        if (len < 2u || i + len > got) {
            break;
        }
        if (type == DESC_INTERFACE && len >= 9u) {
            uint8_t cls = g_desc[i + 5];
            uint8_t sub = g_desc[i + 6];
            uint8_t proto = g_desc[i + 7];
            msc = (cls == 8u && sub == 6u && proto == 0x50u);
        } else if (type == DESC_ENDPOINT && len >= 7u && msc) {
            uint8_t addr = g_desc[i + 2];
            uint8_t attr = g_desc[i + 3];
            uint32_t mps = (uint32_t)g_desc[i + 4] |
                           ((uint32_t)g_desc[i + 5] << 8);
            mps &= 0x7FFu;

            if ((attr & 3u) == 2u) {
                if (addr & 0x80u) {
                    in_addr = addr;
                    in_mps = mps;
                } else {
                    out_addr = addr;
                    out_mps = mps;
                }
            }
        }
        i += len;
    }

    if (!msc || in_addr == 0 || out_addr == 0) {
        return 0;
    }

    USB_PRINTK("[USB] ep addr in=0x%x out=0x%x\n", in_addr, out_addr);

    *dci_in = ((in_addr & 0x0Fu) << 1) | 1u;
    *dci_out = (out_addr & 0x0Fu) << 1;
    *mps_in = in_mps ? in_mps : 512u;
    *mps_out = out_mps ? out_mps : 512u;
    return 1;
}

/* ============================================================
 * SCSI
 * ============================================================ */

static int scsi_probe(void) {
    uint8_t cb[16];

    /* INQUIRY */
    u_memset(cb, 0, sizeof(cb));
    cb[0] = 0x12;
    cb[4] = 36;

    uint8_t *inq = g_xfer_buf;
    if (!bot_command(cb, 6, inq, 36, 1)) {
        USB_PRINTK("[USB] INQUIRY failed\n");
        return 0;
    }

    /* vendor[8] + product[16] */
    uint32_t n = 0;
    for (uint32_t i = 8; i < 16 && n < sizeof(g_name) - 1u; i++) {
        g_name[n++] = (char)inq[i];
    }
    g_name[n++] = ' ';
    for (uint32_t i = 16; i < 32 && n < sizeof(g_name) - 1u; i++) {
        g_name[n++] = (char)inq[i];
    }
    while (n > 0 && (g_name[n - 1] == ' ' || g_name[n - 1] == 0)) {
        n--;
    }
    g_name[n] = 0;

    /* TEST UNIT READY */
    u_memset(cb, 0, sizeof(cb));
    cb[0] = 0x00;
    if (!bot_command(cb, 6, 0, 0, 0)) {
        return 0;
    }

    /* READ CAPACITY(10) */
    u_memset(cb, 0, sizeof(cb));
    cb[0] = 0x25;

    uint8_t *cap = g_xfer_buf;
    if (bot_command(cb, 10, cap, 8, 1)) {
        uint32_t last = ((uint32_t)cap[0] << 24) | ((uint32_t)cap[1] << 16) |
                        ((uint32_t)cap[2] << 8) | (uint32_t)cap[3];
        uint32_t bs = ((uint32_t)cap[4] << 24) | ((uint32_t)cap[5] << 16) |
                      ((uint32_t)cap[6] << 8) | (uint32_t)cap[7];
        if (bs != 512u) {
            return 0;
        }
        if (last != 0xFFFFFFFFu) {
            g_total_sectors = last + 1u;
            return 1;
        }
    }

    /* READ CAPACITY(16) */
    u_memset(cb, 0, sizeof(cb));
    cb[0] = 0x9E;
    cb[1] = 0x10;

    uint8_t *cap16 = g_xfer_buf;
    if (!bot_command(cb, 16, cap16, 32, 1)) {
        return 0;
    }
    uint32_t last = ((uint32_t)cap16[4] << 24) | ((uint32_t)cap16[5] << 16) |
                    ((uint32_t)cap16[6] << 8) | (uint32_t)cap16[7];
    uint32_t bs = ((uint32_t)cap16[8] << 24) | ((uint32_t)cap16[9] << 16) |
                  ((uint32_t)cap16[10] << 8) | (uint32_t)cap16[11];
    if (bs != 512u) {
        return 0;
    }
    g_total_sectors = last + 1u;
    return 1;
}

/* ============================================================
 * 对外初始化
 * ============================================================ */

/* 尝试一个根端口：复位、寻址、读描述符、确认 BOT/SCSI 后再配置。 */
static int enumerate_port(uint32_t port) {
    uint32_t portsc = rd32(g_op + OP_PORTS + (port - 1u) * 0x10u);
    uint32_t speed = (portsc >> 10) & 0xFu;

    if ((portsc & 2u) == 0u) {
        /* 端口未被 BIOS 使能，才需要自己复位。 */
        if (!port_reset(port)) {
            USB_PRINTK("[USB] port %u reset failed\n", port);
            USB_FAIL("port reset failed");
            return 0;
        }
        portsc = rd32(g_op + OP_PORTS + (port - 1u) * 0x10u);
        speed = (portsc >> 10) & 0xFu;
    } else {
        /* 端口已被 BIOS 使能（PED=1）：直接接管，不再复位。
         * 真机上对已使能的 USB2 端口做 PR 反而会把它打回 Polling。 */
        USB_PRINTK("[USB] port%u adopt enabled portsc=0x%x speed=%u\n",
               port, portsc, speed);
    }
    USB_PRINTK("[USB] device on port %u speed=%u\n", port, speed);

    uint32_t slot = 0;
    int addressed = 0;

    /* 阶段 1（非破坏性）：复用 BIOS DCBAA 里正好属于该端口的 slot。
     * 不用盲目扫 slot，避免把别的设备（摄像头/蓝牙）错绑到这个端口。 */
    for (uint32_t s = 1; s <= g_max_slots && s < 65u && !addressed; s++) {
        if (g_bios_slot_port[s] != port) {
            continue;
        }
        if (address_device(s, port, speed)) {
            slot = s;
            addressed = 1;
            USB_PRINTK("[USB] addressed port%u via bios slot %u\n", port, s);
        } else {
            USB_PRINTK("[USB] bios slot%u (port%u) address failed\n", s, port);
        }
    }

    /* 阶段 2（破坏性兜底）：全部 Disable Slot 后重新 Enable。 */
    if (!addressed) {
        disable_existing_slots();
        if (!enable_slot(&slot)) {
            USB_PRINTK("[USB] enable slot failed\n");
            USB_FAIL("enable slot failed");
            return 0;
        }
        if (!address_device(slot, port, speed)) {
            USB_PRINTK("[USB] address device failed\n");
            USB_FAIL("address device failed");
            return 0;
        }
    }
    g_slot = slot;

    /* GET_DESCRIPTOR(DEVICE) */
    if (!control_transfer(0x80, 6, (DESC_DEVICE << 8), 0,
                          g_desc, 18, 1)) {
        USB_PRINTK("[USB] get device descriptor failed\n");
        USB_FAIL("get device descriptor failed");
        return 0;
    }
    if (g_desc[7] < 8u) {
        USB_PRINTK("[USB] bad bMaxPacketSize0=%u\n", (unsigned int)g_desc[7]);
        return 0;
    }
    USB_PRINTK("[USB] device %x:%x\n",
           (unsigned int)(g_desc[8] | ((uint32_t)g_desc[9] << 8)),
           (unsigned int)(g_desc[10] | ((uint32_t)g_desc[11] << 8)));

    /* 先读配置描述符确认是 BOT/SCSI，再 SET_CONFIGURATION。
     * 真机根端口上同时插着键盘/鼠标/Hub，无条件配置会破坏它们，
     * 也会让后面的 USB 键盘初始化多绕一圈。 */
    uint32_t mps_in = 0, mps_out = 0, dci_in = 0, dci_out = 0;
    if (!parse_config(&mps_in, &mps_out, &dci_in, &dci_out)) {
        USB_PRINTK("[USB] port%u not BOT/SCSI, skipped\n", port);
        USB_FAIL("interface is not BOT/SCSI");
        return 0;
    }

    /* SET_CONFIGURATION(1) */
    if (!control_transfer(0x00, 9, 1, 0, 0, 0, 0)) {
        USB_PRINTK("[USB] set configuration failed\n");
        USB_FAIL("set configuration failed");
        return 0;
    }

    /* SET_INTERFACE(0, alt 0)：部分设备要求显式选择备用设置 */
    control_transfer(0x01, 11, 0, 0, 0, 0, 0);

    g_mps_in = mps_in;
    g_mps_out = mps_out;
    g_dci_in = dci_in;
    g_dci_out = dci_out;
    USB_PRINTK("[USB] bulk IN dci=%u mps=%u / OUT dci=%u mps=%u\n",
           dci_in, mps_in, dci_out, mps_out);

    if (!configure_endpoints(slot, port, speed)) {
        USB_PRINTK("[USB] configure endpoints failed\n");
        USB_FAIL("configure endpoints failed");
        return 0;
    }

    if (!scsi_probe()) {
        USB_PRINTK("[USB] SCSI probe failed\n");
        USB_FAIL("SCSI probe failed");
        return 0;
    }

    {
        uint8_t cb[10];

        u_memset(cb, 0, sizeof(cb));
        cb[0] = 0x28;
        cb[2] = (uint8_t)(MSC_SIG_LBA >> 24);
        cb[3] = (uint8_t)(MSC_SIG_LBA >> 16);
        cb[4] = (uint8_t)(MSC_SIG_LBA >> 8);
        cb[5] = (uint8_t)MSC_SIG_LBA;
        cb[8] = 1;
        if (!bot_command(cb, 10, g_verify_buf, 512, 1)) {
            USB_PRINTK("[USB] port%u module signature read failed\n", port);
            USB_FAIL("module signature read failed");
            return 0;
        }

        if (!(g_verify_buf[0] == 'S' && g_verify_buf[1] == 'L' &&
              g_verify_buf[2] == 'Y' && g_verify_buf[3] == 'S' &&
              g_verify_buf[4] == 'D' && g_verify_buf[5] == 'R' &&
              g_verify_buf[6] == 'V' && g_verify_buf[7] == 0)) {
            USB_PRINTK("[USB] port%u carries no SaylterOS module, "
                   "write test skipped\n", port);
            USB_FAIL("disk carries no SaylterOS module");
            return 0;
        }
        USB_PRINTK("[USB] port%u module signature ok\n", port);
    }

    {
        uint8_t cb[10];

        u_memset(cb, 0, sizeof(cb));
        cb[0] = 0x28;
        cb[8] = 1;
        if (!bot_command(cb, 10, g_xfer_buf, 512, 1)) {
            USB_PRINTK("[USB] write self-test: read0 failed\n");
            return 0;
        }

        u_memset(cb, 0, sizeof(cb));
        cb[0] = 0x2A;
        cb[8] = 1;
        if (!bot_command(cb, 10, g_xfer_buf, 512, 0)) {
            USB_PRINTK("[USB] write self-test: write failed\n");
            return 0;
        }

        u_memset(cb, 0, sizeof(cb));
        cb[0] = 0x28;
        cb[8] = 1;
        if (!bot_command(cb, 10, g_verify_buf, 512, 1)) {
            USB_PRINTK("[USB] write self-test: read1 failed\n");
            return 0;
        }

        for (uint32_t i = 0; i < 512u; i++) {
            if (g_xfer_buf[i] != g_verify_buf[i]) {
                USB_PRINTK("[USB] write self-test mismatch at %u\n", i);
                return 0;
            }
        }
        USB_PRINTK("[USB] write self-test passed\n");
    }

    g_msc_port = port;
    return 1;
}

static int usb_enumerate(void) {
    /* 遍历所有根端口：真机上键盘、鼠标、U 盘可能同时在线，
     * 第一个连接的设备不一定就是存储设备，必须逐个尝试。 */
    for (uint32_t p = 1; p <= g_max_ports; p++) {
        uint32_t v;

        if (p == g_kbd_port) {
            continue;      /* 已被 USB 键盘占用 */
        }

        v = rd32(g_op + OP_PORTS + (p - 1u) * 0x10u);
        if ((v & 1u) == 0u) {
            continue;
        }

        USB_PRINTK("[USB] root port%u connected portsc=0x%x speed=%u\n",
               p, v, (unsigned int)((v >> 10) & 0xFu));

        if (enumerate_port(p)) {
            return 1;
        }
        USB_PRINTK("[USB] port%u skipped\n", p);
    }

    USB_PRINTK("[USB] no mass-storage device on any root port\n");
    USB_FAIL("no mass-storage device on any root port");
    return 0;
}

/* ============================================================
 * USB HID 启动键盘（2.4G 无线键盘接收器 / 有线 USB 键盘）
 * ------------------------------------------------------------
 * 复用已初始化的 xHCI 控制器：独立槽位、独立 EP0 环、一条中断 IN
 * 端点。只使用启动协议（8 字节报告：修饰键 + 保留 + 6 个键码），
 * 不解析 HID 报告描述符。
 * 边界：只处理直接挂在根端口上的设备，不做 Hub 级联。
 * ============================================================ */

static int kbd_control(uint8_t bm, uint8_t br, uint16_t wvalue,
                       uint16_t windex, void *buf, uint16_t len, int in) {
    uint32_t dw2 = 0, dw3 = 0;
    uint32_t cc;

    ring_push(&g_kbd_ep0,
              (uint32_t)bm | ((uint32_t)br << 8) | ((uint32_t)wvalue << 16),
              (uint32_t)windex | ((uint32_t)len << 16),
              8u, TRB_TYPE(TRB_SETUP) | TRB_IDT);

    if (len != 0) {
        uint32_t addr = (uint32_t)(uintptr_t)buf;
        ring_push(&g_kbd_ep0, addr,
                  (uint32_t)(((uint64_t)(uintptr_t)buf) >> 32),
                  (uint32_t)len,
                  TRB_TYPE(TRB_DATA) | (in ? TRB_DIR_IN : 0u));
    }

    ring_push(&g_kbd_ep0, 0, 0, 0,
              TRB_TYPE(TRB_STATUS) | ((len != 0 && in) ? 0u : TRB_DIR_IN) |
              TRB_IOC);

    flush_ring(&g_kbd_ep0);
    if (len != 0) cache_flush_range(buf, len);

    doorbell(g_kbd_slot, 1);

    if (!event_wait(TRB_EVT_TRANSFER, 1u, &dw2, &dw3, USB_TIMEOUT_XFER)) {
        return 0;
    }
    if (len != 0) cache_flush_range(buf, len);

    cc = (dw2 >> 24) & 0xFFu;
    return (cc == 1u || cc == 13u);
}

static int kbd_address_device(uint32_t slot, uint32_t port, uint32_t speed) {
    uint32_t *ictx;
    uint32_t *slotc;
    uint32_t *ep0;
    uint32_t mps;
    uint32_t dw2 = 0, dw3 = 0;

    u_memset(g_kbd_dev_ctx, 0, sizeof(g_kbd_dev_ctx));
    ((uint64_t *)(void *)g_dcbaa)[slot] = (uint64_t)(uintptr_t)g_kbd_dev_ctx;

    u_memset(g_in_ctx, 0, sizeof(g_in_ctx));
    ictx = (uint32_t *)(void *)g_in_ctx;
    ictx[1] = (1u << 0) | (1u << 1);

    slotc = ictx + 8;
    slotc[0] = (speed << 20) | (1u << 27);
    slotc[1] = (port << 16);

    mps = (speed == 4u) ? 512u : (speed == 3u ? 64u : 8u);
    ep0 = ictx + 16;
    ep0[1] = (mps << 16) | (3u << 1) | (4u << 3);
    ep0[2] = ((uint32_t)(uintptr_t)g_kbd_ep0_mem) | 1u;
    ep0[3] = (uint32_t)(((uint64_t)(uintptr_t)g_kbd_ep0_mem) >> 32);
    ep0[4] = 8u << 16;

    ring_init(&g_kbd_ep0, g_kbd_ep0_mem);

    ring_push(&g_cmd,
              (uint32_t)(uintptr_t)g_in_ctx,
              (uint32_t)(((uint64_t)(uintptr_t)g_in_ctx) >> 32),
              0,
              TRB_TYPE(TRB_ADDRESS_DEV) | (slot << 24));
    cache_flush_range(g_in_ctx, sizeof(g_in_ctx));
    cache_flush_range(g_dcbaa, sizeof(g_dcbaa));
    flush_ring(&g_cmd);
    doorbell(0, 0);

    if (!event_wait(TRB_EVT_CMD, 0xFFFFFFFFu, &dw2, &dw3, USB_TIMEOUT_INIT)) {
        return 0;
    }
    return ((dw2 >> 24) & 0xFFu) == 1u;
}

/* 在配置描述符里找 HID 启动键盘接口及其中断 IN 端点 */
static int kbd_parse_config(uint8_t *iface_out, uint32_t *dci,
                            uint32_t *mps, uint32_t *interval) {
    uint32_t total;
    uint32_t i;
    int in_kbd = 0;
    uint8_t iface_no = 0;

    if (!kbd_control(0x80, 6, (DESC_CONFIG << 8), 0, g_desc, 9, 1)) return 0;
    total = (uint32_t)g_desc[2] | ((uint32_t)g_desc[3] << 8);
    if (total < 9u || total > sizeof(g_desc)) return 0;
    if (!kbd_control(0x80, 6, (DESC_CONFIG << 8), 0, g_desc,
                     (uint16_t)total, 1)) return 0;

    i = 0;
    while (i + 2u <= total) {
        uint32_t len = g_desc[i];
        uint32_t type = g_desc[i + 1];

        if (len < 2u || i + len > total) break;

        if (type == DESC_INTERFACE && len >= 9u) {
            uint8_t cls = g_desc[i + 5];
            uint8_t sub = g_desc[i + 6];
            uint8_t proto = g_desc[i + 7];

            iface_no = g_desc[i + 2];
            in_kbd = (cls == 3u && sub == 1u && (proto == 1u || proto == 0u));
        } else if (type == DESC_ENDPOINT && len >= 7u && in_kbd) {
            uint8_t addr = g_desc[i + 2];
            uint8_t attr = g_desc[i + 3];
            uint32_t ep_mps = (uint32_t)g_desc[i + 4] |
                              ((uint32_t)g_desc[i + 5] << 8);
            uint8_t ep_interval = g_desc[i + 6];

            if ((addr & 0x80u) && (attr & 3u) == 3u) {
                *iface_out = iface_no;
                *dci = ((uint32_t)(addr & 0x0Fu) << 1) | 1u;
                *mps = ep_mps & 0x7FFu;
                if (*mps == 0) *mps = 8u;
                *interval = ep_interval;
                return 1;
            }
        }
        i += len;
    }
    return 0;
}

static int kbd_configure(uint32_t slot, uint32_t port, uint32_t speed,
                         uint32_t dci, uint32_t mps, uint32_t interval) {
    uint32_t *ictx;
    uint32_t *slotc;
    uint32_t *ep;
    uint32_t dw2 = 0, dw3 = 0;

    u_memset(g_in_ctx, 0, sizeof(g_in_ctx));
    ictx = (uint32_t *)(void *)g_in_ctx;
    ictx[1] = (1u << 0) | (1u << dci);

    slotc = ictx + 8;
    slotc[0] = (speed << 20) | (dci << 27);
    slotc[1] = (port << 16);

    ep = ictx + (dci + 1u) * 8u;
    ep[0] = ((interval ? interval : 8u) & 0xFFu) << 16;
    ep[1] = (mps << 16) | (3u << 1) | (6u << 3);   /* 中断 IN */
    ep[2] = ((uint32_t)(uintptr_t)g_kbd_in_mem) | 1u;
    ep[3] = (uint32_t)(((uint64_t)(uintptr_t)g_kbd_in_mem) >> 32);
    ep[4] = mps << 16;

    ring_init(&g_kbd_in, g_kbd_in_mem);

    ring_push(&g_cmd,
              (uint32_t)(uintptr_t)g_in_ctx,
              (uint32_t)(((uint64_t)(uintptr_t)g_in_ctx) >> 32),
              0,
              TRB_TYPE(TRB_CONFIGURE_EP) | (slot << 24));
    cache_flush_range(g_in_ctx, sizeof(g_in_ctx));
    flush_ring(&g_cmd);
    doorbell(0, 0);

    if (!event_wait(TRB_EVT_CMD, 0xFFFFFFFFu, &dw2, &dw3, USB_TIMEOUT_INIT)) {
        return 0;
    }
    return ((dw2 >> 24) & 0xFFu) == 1u;
}

/* 预先挂一个 8 字节中断 IN 传输；收到报告后由轮询重新挂上 */
static void kbd_arm(void) {
    uint64_t a = (uint64_t)(uintptr_t)g_kbd_report;

    u_memset(g_kbd_report, 0, 8);   /* 短包时避免残留上一帧按键 */
    ring_push(&g_kbd_in, (uint32_t)a, (uint32_t)(a >> 32), 8u,
              TRB_TYPE(TRB_NORMAL) | TRB_IOC);
    flush_ring(&g_kbd_in);
    cache_flush_range(g_kbd_report, 8);
    doorbell(g_kbd_slot, g_kbd_dci);
    g_kbd_pending = 1;
}

static int kbd_try_port(uint32_t port) {
    uint32_t portsc;
    uint32_t speed;
    uint32_t slot = 0;
    uint8_t iface = 0;
    uint32_t dci = 0, mps = 8, interval = 8;

    if (!port_reset(port)) {
        USB_PRINTK("[KBD] port %u reset failed\n", port);
        return 0;
    }

    portsc = rd32(g_op + OP_PORTS + (port - 1u) * 0x10u);
    speed = (portsc >> 10) & 0xFu;

    if (!enable_slot(&slot)) {
        USB_PRINTK("[KBD] port %u enable slot failed\n", port);
        return 0;
    }
    g_kbd_slot = slot;

    if (!kbd_address_device(slot, port, speed)) {
        USB_PRINTK("[KBD] port %u address device failed slot=%u\n", port, slot);
        return 0;
    }

    if (!kbd_control(0x80, 6, (DESC_DEVICE << 8), 0, g_desc, 18, 1)) {
        USB_PRINTK("[KBD] port %u device descriptor failed\n", port);
        return 0;
    }
    USB_PRINTK("[KBD] usb device %x:%x port=%u speed=%u\n",
           (unsigned int)(g_desc[8] | ((uint32_t)g_desc[9] << 8)),
           (unsigned int)(g_desc[10] | ((uint32_t)g_desc[11] << 8)),
           port, speed);

    if (!kbd_control(0x00, 9, 1, 0, 0, 0, 0)) return 0;

    if (!kbd_parse_config(&iface, &dci, &mps, &interval)) {
        USB_PRINTK("[KBD] port %u is not a boot keyboard\n", port);
        return 0;
    }

    g_kbd_dci = dci;
    g_kbd_mps = mps;
    g_kbd_interval = interval;

    if (!kbd_configure(slot, port, speed, dci, mps, interval)) return 0;

    /* 切到启动协议；SET_IDLE(0) 让设备只在状态变化时上报 */
    kbd_control(0x21, 0x0B, 0, iface, 0, 0, 0);
    kbd_control(0x21, 0x0A, 0, iface, 0, 0, 0);

    g_kbd_pending = 0;
    kbd_arm();

    g_kbd_port = port;
    USB_PRINTK("[KBD] boot keyboard ready: port=%u dci=%u mps=%u\n",
           port, dci, mps);
    return 1;
}

int usb_kbd_init(void) {
    uint32_t p;

    if (g_kbd_ready) return 1;

    /* 限流必须放在控制器初始化之前：控制器不可用时（BIOS 未释放、
     * halt 超时）每次重试都会完整走一遍 1 秒级超时，如果只按
     * 5 秒节流，键盘轮询会把系统拖到几乎无法使用。 */
    if (g_kbd_tried &&
        (u_rdtsc() - g_kbd_last_try) < 5000000000ull) {
        return 0;
    }
    g_kbd_tried = 1;
    g_kbd_last_try = u_rdtsc();

    if (!g_ctrl_ready) {
        if (!find_xhci()) return 0;
        if (!controller_init()) return 0;
        g_ctrl_ready = 1;
    }

    /* BIOS/SeaBIOS 会把设备挂在它自己的槽位上（QEMU 是 slot 1）。
     * 不先释放，Enable Slot 拿到新槽位后去 Address Device 会返回
     * CC=5。存储设备路径已经清过一次；HID 共用同一个控制器，
     * 若存储枚举失败（没有 U 盘），这里必须自己清一次。
     * 只清一次：否则第二次会把刚配置好的另一个 HID 设备拆掉。 */
    if (!g_hid_slots_cleared && g_state != 1) {
        g_hid_slots_cleared = 1;
        disable_existing_slots();
    }

    for (p = 1; p <= g_max_ports; p++) {
        uint32_t v;

        if (p == g_msc_port) continue;              /* 已被 U 盘占用 */
        if (p == g_mouse_port) continue;            /* 已被鼠标占用 */
        if (p < 32u && (g_kbd_fail_mask & (1u << p))) continue;  /* 非键盘口 */
        v = rd32(g_op + OP_PORTS + (p - 1u) * 0x10u);
        if (!(v & 1u)) continue;

        if (kbd_try_port(p)) {
            g_kbd_ready = 1;
            return 1;
        }
        if (p < 32u) g_kbd_fail_mask |= (1u << p);
    }
    return 0;
}

int usb_kbd_poll_report(uint8_t *out8) {
    if (!g_kbd_ready) {
        if (!usb_kbd_init()) return 0;
    }

    (void)hid_pump();

    if (!g_kbd_have_report) return 0;
    g_kbd_have_report = 0;

    cache_flush_range(g_kbd_report, 8);
    if (out8) {
        for (int k = 0; k < 8; k++) out8[k] = g_kbd_report[k];
    }
    if (!g_kbd_pending) kbd_arm();
    return 1;
}

/* ============================================================
 * USB HID 启动鼠标
 * ------------------------------------------------------------
 * 与键盘共用同一个 xHCI 控制器，但必须使用独立槽位、独立 EP0 环与
 * 独立中断 IN 环：xHCI 的设备上下文按槽位索引，两个设备挤在一个
 * 槽位里会互相覆盖端点状态。
 *
 * 报告按启动协议解析，不解析 HID 报告描述符：
 *   byte0 = 按键位（bit0 左 / bit1 右 / bit2 中）
 *   byte1 = dx（int8，向右为正）
 *   byte2 = dy（int8，向上为正，交给上层时取反成屏幕坐标）
 *   byte3 = 滚轮（部分设备不给，按长度判断）
 * 启动协议保证前 3 字节布局固定，是所有主流鼠标与 BIOS 都遵守的
 * 最小子集；需要第 5 个按键或横向滚轮时再引入描述符解析。
 * ============================================================ */

static uint8_t  g_mouse_ep0_mem[TRB_BYTES] __attribute__((aligned(4096)));
static uint8_t  g_mouse_in_mem[TRB_BYTES]  __attribute__((aligned(4096)));
static uint8_t  g_mouse_dev_ctx[4096]      __attribute__((aligned(4096)));
static uint8_t  g_mouse_report[64]         __attribute__((aligned(64)));
static struct XhciRing g_mouse_ep0;
static struct XhciRing g_mouse_in;
static uint32_t g_mouse_slot;
static uint32_t g_mouse_dci;
static uint32_t g_mouse_mps;
static int      g_mouse_tried;
static uint64_t g_mouse_last_try;
static uint32_t g_mouse_fail_mask;

static int mouse_control(uint8_t bm, uint8_t br, uint16_t wvalue,
                         uint16_t windex, void *buf, uint16_t len, int in) {
    uint32_t dw2 = 0, dw3 = 0;
    uint32_t cc;

    ring_push(&g_mouse_ep0,
              (uint32_t)bm | ((uint32_t)br << 8) | ((uint32_t)wvalue << 16),
              (uint32_t)windex | ((uint32_t)len << 16),
              8u, TRB_TYPE(TRB_SETUP) | TRB_IDT);

    if (len != 0) {
        uint32_t addr = (uint32_t)(uintptr_t)buf;
        ring_push(&g_mouse_ep0, addr,
                  (uint32_t)(((uint64_t)(uintptr_t)buf) >> 32),
                  (uint32_t)len,
                  TRB_TYPE(TRB_DATA) | (in ? TRB_DIR_IN : 0u));
    }

    ring_push(&g_mouse_ep0, 0, 0, 0,
              TRB_TYPE(TRB_STATUS) | ((len != 0 && in) ? 0u : TRB_DIR_IN) |
              TRB_IOC);

    flush_ring(&g_mouse_ep0);
    if (len != 0) cache_flush_range(buf, len);

    doorbell(g_mouse_slot, 1);

    if (!event_wait(TRB_EVT_TRANSFER, 1u, &dw2, &dw3, USB_TIMEOUT_XFER)) {
        return 0;
    }
    if (len != 0) cache_flush_range(buf, len);

    cc = (dw2 >> 24) & 0xFFu;
    return (cc == 1u || cc == 13u);
}

static int mouse_address_device(uint32_t slot, uint32_t port, uint32_t speed) {
    uint32_t *ictx;
    uint32_t *slotc;
    uint32_t *ep0;
    uint32_t mps;
    uint32_t dw2 = 0, dw3 = 0;

    u_memset(g_mouse_dev_ctx, 0, sizeof(g_mouse_dev_ctx));
    ((uint64_t *)(void *)g_dcbaa)[slot] = (uint64_t)(uintptr_t)g_mouse_dev_ctx;

    u_memset(g_in_ctx, 0, sizeof(g_in_ctx));
    ictx = (uint32_t *)(void *)g_in_ctx;
    ictx[1] = (1u << 0) | (1u << 1);

    slotc = ictx + 8;
    slotc[0] = (speed << 20) | (1u << 27);
    slotc[1] = (port << 16);

    mps = (speed == 4u) ? 512u : (speed == 3u ? 64u : 8u);
    ep0 = ictx + 16;
    ep0[1] = (mps << 16) | (3u << 1) | (4u << 3);
    ep0[2] = ((uint32_t)(uintptr_t)g_mouse_ep0_mem) | 1u;
    ep0[3] = (uint32_t)(((uint64_t)(uintptr_t)g_mouse_ep0_mem) >> 32);
    ep0[4] = 8u << 16;

    ring_init(&g_mouse_ep0, g_mouse_ep0_mem);

    ring_push(&g_cmd,
              (uint32_t)(uintptr_t)g_in_ctx,
              (uint32_t)(((uint64_t)(uintptr_t)g_in_ctx) >> 32),
              0,
              TRB_TYPE(TRB_ADDRESS_DEV) | (slot << 24));
    cache_flush_range(g_in_ctx, sizeof(g_in_ctx));
    cache_flush_range(g_dcbaa, sizeof(g_dcbaa));
    flush_ring(&g_cmd);
    doorbell(0, 0);

    if (!event_wait(TRB_EVT_CMD, 0xFFFFFFFFu, &dw2, &dw3, USB_TIMEOUT_INIT)) {
        return 0;
    }
    return ((dw2 >> 24) & 0xFFu) == 1u;
}

/* 在配置描述符里找 HID 启动鼠标接口及其中断 IN 端点。
 * 与键盘的唯一区别是协议码必须是 2（鼠标），协议码 0 表示设备
 * 没有声明启动协议，按鼠标处理仍然可用——这类设备的前 3 字节
 * 报告布局与启动协议一致。 */
static int mouse_parse_config(uint8_t *iface_out, uint32_t *dci,
                              uint32_t *mps, uint32_t *interval) {
    uint32_t total;
    uint32_t i;
    int in_mouse = 0;
    uint8_t iface_no = 0;

    if (!mouse_control(0x80, 6, (DESC_CONFIG << 8), 0, g_desc, 9, 1)) return 0;
    total = (uint32_t)g_desc[2] | ((uint32_t)g_desc[3] << 8);
    if (total < 9u || total > sizeof(g_desc)) return 0;
    if (!mouse_control(0x80, 6, (DESC_CONFIG << 8), 0, g_desc,
                       (uint16_t)total, 1)) return 0;

    i = 0;
    while (i + 2u <= total) {
        uint32_t len = g_desc[i];
        uint32_t type = g_desc[i + 1];

        if (len < 2u || i + len > total) break;

        if (type == DESC_INTERFACE && len >= 9u) {
            uint8_t cls = g_desc[i + 5];
            uint8_t sub = g_desc[i + 6];
            uint8_t proto = g_desc[i + 7];

            iface_no = g_desc[i + 2];
            in_mouse = (cls == 3u && sub == 1u && (proto == 2u || proto == 0u));
        } else if (type == DESC_ENDPOINT && len >= 7u && in_mouse) {
            uint8_t addr = g_desc[i + 2];
            uint8_t attr = g_desc[i + 3];
            uint32_t ep_mps = (uint32_t)g_desc[i + 4] |
                              ((uint32_t)g_desc[i + 5] << 8);
            uint8_t ep_interval = g_desc[i + 6];

            if ((addr & 0x80u) && (attr & 3u) == 3u) {
                *iface_out = iface_no;
                *dci = ((uint32_t)(addr & 0x0Fu) << 1) | 1u;
                *mps = ep_mps & 0x7FFu;
                if (*mps == 0) *mps = 8u;
                *interval = ep_interval;
                return 1;
            }
        }
        i += len;
    }
    return 0;
}

static int mouse_configure(uint32_t slot, uint32_t port, uint32_t speed,
                           uint32_t dci, uint32_t mps, uint32_t interval) {
    uint32_t *ictx;
    uint32_t *slotc;
    uint32_t *ep;
    uint32_t dw2 = 0, dw3 = 0;

    u_memset(g_in_ctx, 0, sizeof(g_in_ctx));
    ictx = (uint32_t *)(void *)g_in_ctx;
    ictx[1] = (1u << 0) | (1u << dci);

    slotc = ictx + 8;
    slotc[0] = (speed << 20) | (dci << 27);
    slotc[1] = (port << 16);

    ep = ictx + (dci + 1u) * 8u;
    ep[0] = ((interval ? interval : 8u) & 0xFFu) << 16;
    ep[1] = (mps << 16) | (3u << 1) | (6u << 3);
    ep[2] = ((uint32_t)(uintptr_t)g_mouse_in_mem) | 1u;
    ep[3] = (uint32_t)(((uint64_t)(uintptr_t)g_mouse_in_mem) >> 32);
    ep[4] = mps << 16;

    ring_init(&g_mouse_in, g_mouse_in_mem);

    ring_push(&g_cmd,
              (uint32_t)(uintptr_t)g_in_ctx,
              (uint32_t)(((uint64_t)(uintptr_t)g_in_ctx) >> 32),
              0,
              TRB_TYPE(TRB_CONFIGURE_EP) | (slot << 24));
    cache_flush_range(g_in_ctx, sizeof(g_in_ctx));
    flush_ring(&g_cmd);
    doorbell(0, 0);

    if (!event_wait(TRB_EVT_CMD, 0xFFFFFFFFu, &dw2, &dw3, USB_TIMEOUT_INIT)) {
        return 0;
    }
    return ((dw2 >> 24) & 0xFFu) == 1u;
}

/* 挂一个 8 字节中断 IN 传输。鼠标报告长度是 3 或 4 字节，
 * 这里统一按 8 字节挂，短包由设备的实际传输长度决定。 */
static void mouse_arm(void) {
    uint64_t a = (uint64_t)(uintptr_t)g_mouse_report;

    u_memset(g_mouse_report, 0, 8);
    ring_push(&g_mouse_in, (uint32_t)a, (uint32_t)(a >> 32), 8u,
              TRB_TYPE(TRB_NORMAL) | TRB_IOC);
    flush_ring(&g_mouse_in);
    cache_flush_range(g_mouse_report, 8);
    doorbell(g_mouse_slot, g_mouse_dci);
    g_mouse_pending = 1;
}

static int mouse_try_port(uint32_t port) {
    uint32_t portsc;
    uint32_t speed;
    uint32_t slot = 0;
    uint8_t iface = 0;
    uint32_t dci = 0, mps = 8, interval = 8;

    if (!port_reset(port)) {
        USB_PRINTK("[MOUSE] port %u reset failed\n", port);
        return 0;
    }

    portsc = rd32(g_op + OP_PORTS + (port - 1u) * 0x10u);
    speed = (portsc >> 10) & 0xFu;

    if (!enable_slot(&slot)) {
        USB_PRINTK("[MOUSE] port %u enable slot failed\n", port);
        return 0;
    }
    g_mouse_slot = slot;

    if (!mouse_address_device(slot, port, speed)) {
        USB_PRINTK("[MOUSE] port %u address device failed slot=%u\n", port, slot);
        return 0;
    }

    if (!mouse_control(0x80, 6, (DESC_DEVICE << 8), 0, g_desc, 18, 1)) {
        USB_PRINTK("[MOUSE] port %u device descriptor failed\n", port);
        return 0;
    }
    USB_PRINTK("[MOUSE] usb device %x:%x port=%u speed=%u\n",
           (unsigned int)(g_desc[8] | ((uint32_t)g_desc[9] << 8)),
           (unsigned int)(g_desc[10] | ((uint32_t)g_desc[11] << 8)),
           port, speed);

    if (!mouse_control(0x00, 9, 1, 0, 0, 0, 0)) {
        USB_PRINTK("[MOUSE] port %u set configuration failed\n", port);
        return 0;
    }

    if (!mouse_parse_config(&iface, &dci, &mps, &interval)) {
        USB_PRINTK("[MOUSE] port %u is not a boot mouse\n", port);
        return 0;
    }

    g_mouse_dci = dci;
    g_mouse_mps = mps;

    if (!mouse_configure(slot, port, speed, dci, mps, interval)) {
        USB_PRINTK("[MOUSE] port %u configure endpoint failed\n", port);
        return 0;
    }

    /* SET_PROTOCOL(boot) 与 SET_IDLE(0)：只在状态变化时上报，
     * 避免空闲时频繁唤醒中断 IN 端点。 */
    mouse_control(0x21, 0x0B, 0, iface, 0, 0, 0);
    mouse_control(0x21, 0x0A, 0, iface, 0, 0, 0);

    g_mouse_pending = 0;
    mouse_arm();

    g_mouse_port = port;
    USB_PRINTK("[MOUSE] boot mouse ready: port=%u dci=%u mps=%u\n",
           port, dci, mps);
    return 1;
}

int usb_mouse_init(void) {
    uint32_t p;

    if (g_mouse_ready) return 1;

    /* 与键盘同样的限流：控制器不可用时每次重试都要走一遍秒级超时，
     * 只按固定间隔重试，不能让鼠标轮询把系统拖慢。 */
    if (g_mouse_tried &&
        (u_rdtsc() - g_mouse_last_try) < 5000000000ull) {
        return 0;
    }
    g_mouse_tried = 1;
    g_mouse_last_try = u_rdtsc();

    if (!g_ctrl_ready) {
        if (!find_xhci()) return 0;
        if (!controller_init()) return 0;
        g_ctrl_ready = 1;
    }

    /* 与键盘共用同一次槽位清理：BIOS 遗留的槽位不清掉，Address
     * Device 会直接返回 CC=5，设备永远进不了 ready。 */
    if (!g_hid_slots_cleared && g_state != 1) {
        g_hid_slots_cleared = 1;
        disable_existing_slots();
    }

    for (p = 1; p <= g_max_ports; p++) {
        uint32_t v;

        if (p == g_msc_port) continue;   /* 已被 U 盘占用 */
        if (p == g_kbd_port) continue;   /* 已被键盘占用 */
        if (p < 32u && (g_mouse_fail_mask & (1u << p))) continue;
        v = rd32(g_op + OP_PORTS + (p - 1u) * 0x10u);
        if (!(v & 1u)) continue;

        if (mouse_try_port(p)) {
            g_mouse_ready = 1;
            return 1;
        }
        if (p < 32u) g_mouse_fail_mask |= (1u << p);
    }
    return 0;
}

int usb_mouse_poll_report(uint8_t *out, int *len_out) {
    if (!g_mouse_ready) {
        if (!usb_mouse_init()) return 0;
    }

    (void)hid_pump();

    if (!g_mouse_have_report) return 0;
    g_mouse_have_report = 0;

    cache_flush_range(g_mouse_report, 8);
    if (out) {
        for (int k = 0; k < 4; k++) out[k] = g_mouse_report[k];
    }
    if (len_out) *len_out = 4;
    if (!g_mouse_pending) mouse_arm();
    return 1;
}

int usb_mouse_present(void) {
    return g_mouse_ready;
}

/* 事件环统一泵：一次把环里的传输完成事件按槽位分派给键盘与鼠标。
 * 必须集中处理，否则先轮询的一方会把属于另一方的完成事件取走并
 * 丢弃，表现为另一个设备“时不时失灵”。
 * 按 xHCI 规范，Transfer Event 的 dw3 bits 23:16 是槽位号、
 * bits 31:24 是端点号；只有槽位号不可用时才退回按端点号判断。 */
static int hid_pump(void) {
    int n = 0;

    for (int i = 0; i < 32; i++) {
        uint32_t type = 0, ep = 0, dw2 = 0, dw3 = 0;
        uint32_t slot, epid, cc;

        if (!event_poll_one(&type, &ep, &dw2, &dw3)) break;
        if (type != TRB_EVT_TRANSFER) continue;

        slot = (dw3 >> 16) & 0xFFu;
        epid = (dw3 >> 24) & 0xFFu;
        cc = (dw2 >> 24) & 0xFFu;

        if (g_kbd_ready && g_kbd_slot && slot == g_kbd_slot) {
            g_kbd_pending = 0;
            if (cc == 1u || cc == 13u) g_kbd_have_report = 1;
            n++;
            continue;
        }
        if (g_mouse_ready && g_mouse_slot && slot == g_mouse_slot) {
            g_mouse_pending = 0;
            if (cc == 1u || cc == 13u) g_mouse_have_report = 1;
            n++;
            continue;
        }
        /* 槽位字段缺失时退回端点号；两个 HID 设备的中断端点号通常
         * 相同，此时只归给键盘，鼠标的要靠槽位字段识别。 */
        if (slot == 0 && g_kbd_ready && epid == g_kbd_dci) {
            g_kbd_pending = 0;
            if (cc == 1u || cc == 13u) g_kbd_have_report = 1;
            n++;
        }
    }
    return n;
}

int usb_kbd_present(void) {
    return g_kbd_ready;
}

int usb_msc_init(void) {
    if (g_state == 1) {
        return 1;
    }

    /* 允许调试阶段失败后、正常启动阶段再试（BIOS 可能还没释放
     * 控制器）。调试阶段会由裸写日志、Crazy 帧和 disk 命令各探测
     * 一次，上限 4 保证正常启动的 blk_init 仍有真正的最后一次机会；
     * 达到上限后直接返回，避免不可用时每次 1 秒级超时拖慢 shell。 */
    if (g_try_count >= 4) {
        return 0;
    }
    g_try_count++;

    /* 失败不能永久锁死：调试模式会在 dbg 控制台阶段先探测一次
     * （裸写日志需要启动盘），那一轮可能因为 BIOS 仍持有 xHCI
     * 而失败。进入正常启动后必须允许重新探测。 */
    g_diag_phase = 2;

    if (!g_ctrl_ready) {
        if (!find_xhci()) {
            g_diag_phase = 4;
            USB_PRINTK("[USB] no xHCI controller\n");
            USB_FAIL("no xHCI controller");
            g_state = 2;
            return 0;
        }
        if (!controller_init()) {
            g_diag_phase = 2;
            USB_PRINTK("[USB] xHCI init failed\n");
            g_state = 2;
            return 0;
        }
        g_ctrl_ready = 1;
    }
    if (!usb_enumerate()) {
        g_diag_phase = 3;
        USB_PRINTK("[USB] no usable mass-storage device\n");
        g_state = 2;
        return 0;
    }

    g_state = 1;
    g_diag_phase = 1;
    g_last_fail = "none";
    USB_PRINTK("[USB] %s, %u sectors (%u MB)\n",
           g_name, g_total_sectors,
           (unsigned int)(g_total_sectors / 2048u));
    return 1;
}

int usb_msc_present(void) {
    return g_state == 1;
}

/* ============================================================
 * 重新扫描根端口（dbg 控制台 usbrescan 使用）
 * ------------------------------------------------------------
 * 不重新 HCRST，只重新读取端口状态并尝试枚举。用户可以在不重启
 * 的情况下拔插 U 盘、观察哪个端口 CCS 变化，从而确认 U 盘到底
 * 挂在哪个端口上。
 * ============================================================ */
int usb_msc_rescan(void) {
    if (!g_ctrl_ready) {
        g_state = 0;
        g_try_count = 0;
        return usb_msc_init();
    }

    g_state = 0;
    g_diag_conn = 0;
    for (uint32_t p = 1; p <= g_max_ports; p++) {
        uint64_t addr = g_op + OP_PORTS + (p - 1u) * 0x10u;
        uint32_t v = rd32(addr);
        if ((v & 1u) && p < 64u) {
            g_diag_conn |= (1u << p);
            g_diag_speed[p] = (v >> 10) & 0xFu;
        }
    }

    if (!usb_enumerate()) {
        g_state = 2;
        g_diag_phase = 3;
        return 0;
    }

    g_state = 1;
    g_diag_phase = 1;
    return 1;
}

int usb_msc_read(uint32_t lba, uint8_t *buf) {
    return usb_msc_read_multi(lba, 1, buf);
}

int usb_msc_write(uint32_t lba, const uint8_t *buf) {
    return usb_msc_write_multi(lba, 1, buf);
}

/* 批量读：一条 READ(10) 最多搬 64 个扇区（32KB，正好是 g_xfer_buf
 * 的大小）。安装器复制 128MB 时命令数从 26 万降到 4 千，USB 往返
 * 开销不再主导总耗时。 */
int usb_msc_read_multi(uint32_t lba, uint32_t count, uint8_t *buf) {
    if (g_state != 1) return 0;

    while (count > 0) {
        uint32_t n = (count > 64u) ? 64u : count;
        uint32_t bytes = n * 512u;

        uint8_t cb[10];
        u_memset(cb, 0, sizeof(cb));
        cb[0] = 0x28;
        cb[2] = (uint8_t)(lba >> 24);
        cb[3] = (uint8_t)(lba >> 16);
        cb[4] = (uint8_t)(lba >> 8);
        cb[5] = (uint8_t)lba;
        cb[7] = (uint8_t)(n >> 8);
        cb[8] = (uint8_t)n;

        if (!bot_command(cb, 10, g_xfer_buf, bytes, 1)) return 0;
        u_memcpy(buf, g_xfer_buf, bytes);
        g_read_sectors += n;

        lba += n;
        buf += bytes;
        count -= n;
    }
    return 1;
}

int usb_msc_write_multi(uint32_t lba, uint32_t count, const uint8_t *buf) {
    if (g_state != 1) return 0;

    while (count > 0) {
        uint32_t n = (count > 64u) ? 64u : count;
        uint32_t bytes = n * 512u;

        u_memcpy(g_xfer_buf, buf, bytes);

        uint8_t cb[10];
        u_memset(cb, 0, sizeof(cb));
        cb[0] = 0x2A;
        cb[2] = (uint8_t)(lba >> 24);
        cb[3] = (uint8_t)(lba >> 16);
        cb[4] = (uint8_t)(lba >> 8);
        cb[5] = (uint8_t)lba;
        cb[7] = (uint8_t)(n >> 8);
        cb[8] = (uint8_t)n;

        if (!bot_command(cb, 10, g_xfer_buf, bytes, 0)) return 0;
        g_write_sectors += n;

        lba += n;
        buf += bytes;
        count -= n;
    }
    return 1;
}

uint32_t usb_msc_total_sectors(void) {
    return g_total_sectors;
}

/* SYNCHRONIZE CACHE(10)：无数据阶段，只发 CDB 并等 CSW。
 * 机械 U 盘的写缓存同样需要显式刷盘，否则拔出时会丢已提交数据。 */
int usb_msc_flush(void) {
    if (g_state != 1) return 0;
    uint8_t cb[10];
    u_memset(cb, 0, sizeof(cb));
    cb[0] = 0x35;
    return bot_command(cb, 10, 0, 0, 0);
}

void usb_msc_stats(uint32_t *reads, uint32_t *writes) {
    if (reads) *reads = g_read_sectors;
    if (writes) *writes = g_write_sectors;
}

const char *usb_msc_name(void) {
    return g_name;
}

/* ============================================================
 * 诊断输出（systeminfo）
 * ------------------------------------------------------------
 * 真机没有串口时，用户只能通过系统信息判断 USB 探测停在哪一步：
 *   - 没找到 xHCI 控制器；
 *   - 找到控制器但初始化失败（BIOS 未释放 / HCRST 超时）；
 *   - 根端口上只有非存储设备，或设备不是 BOT/SCSI。
 * ============================================================ */
void usb_msc_diag(int verbose) {
    if (g_diag_phase == 0) {
        printk("  xHCI       : not probed\n");
        return;
    }
    if (g_diag_phase == 4) {
        printk("  xHCI       : no controller\n");
        return;
    }

    printk("  xHCI       : %02x:%02x.%x bar=0x%x ports=%u slots=%u "
           "legacy=%s usb3=0x%x\n",
           (unsigned int)g_diag_bus, (unsigned int)g_diag_slot,
           (unsigned int)g_diag_fn, (unsigned int)g_diag_bar,
           (unsigned int)g_max_ports, (unsigned int)g_max_slots,
           g_diag_legacy == 1 ? "owned" :
           (g_diag_legacy == 2 ? "BIOS-holds" : "no-xecp"),
           g_usb3_mask);

    printk("    fail     : %s\n", g_last_fail);

    /* HCRST 之前的端口快照：BIOS 从 U 盘启动，U 盘端口在这里
     * 一定是 CCS=1。对比它和下面的实时 portsc，就能判断端口
     * 是在复位前就看不见，还是被 HCRST 弄丢了。 */
    if (g_pre_conn != 0u) {
        printk("    pre-rst  :");
        for (uint32_t p = 1; p < 32u; p++) {
            if ((g_pre_conn & (1u << p)) == 0u) {
                continue;
            }
            printk(" p%u=%x", (unsigned int)p,
                   (unsigned int)g_pre_portsc[p]);
        }
        printk("\n");
    }

    /* 实时控制器状态：判断是否已 Run、是否仍在 halt/CNR。 */
    if (verbose && g_ctrl_ready) {
        printk("    hc       : cmd=0x%x sts=0x%x caplen=0x%x\n",
               rd32(g_op + OP_USBCMD), rd32(g_op + OP_USBSTS), g_caplen);
    }

    if (verbose) {
        /* systeminfo：只列连接端口，带上完整解码。 */
        for (uint32_t p = 1; p < 32u; p++) {
            if ((g_diag_conn & (1u << p)) == 0u) {
                continue;
            }
            uint32_t cur = g_ctrl_ready
                               ? rd32(g_op + OP_PORTS + (p - 1u) * 0x10u)
                               : 0u;
            printk("    port%-2u   : portsc=0x%x pls=%u ccs=%u ped=%u "
                   "pp=%u speed=%u prc=%u plc=%u usb3=%u\n",
                   (unsigned int)p, cur,
                   (unsigned int)((cur >> 5) & 0xFu),
                   (unsigned int)(cur & 1u),
                   (unsigned int)((cur >> 1) & 1u),
                   (unsigned int)((cur >> 9) & 1u),
                   (unsigned int)((cur >> 10) & 0xFu),
                   (unsigned int)((cur >> 20) & 1u),
                   (unsigned int)((cur >> 21) & 1u),
                   (unsigned int)((g_usb3_mask >> p) & 1u));
        }
    } else if (g_ctrl_ready) {
        /* dbg 控制台：把全部端口的 PortSC 紧凑打印出来。
         * U 盘所在端口可能 CCS=0（停在 Disabled/U3 或未上电），
         * 只列 CCS=1 的端口会把真正的问题端口藏掉。 */
        uint32_t shown = 0;
        printk("    portsc   :");
        for (uint32_t p = 1; p <= g_max_ports && p < 32u; p++) {
            uint32_t cur = rd32(g_op + OP_PORTS + (p - 1u) * 0x10u);
            printk(" %x", cur);
            shown++;
            if ((shown % 8u) == 0u && p != g_max_ports) {
                printk("\n               ");
            }
        }
        printk("\n");
    }

    if (g_diag_phase == 1) {
        printk("    state    : ready, %u sectors\n",
               (unsigned int)g_total_sectors);
    } else if (g_diag_phase == 2) {
        printk("    state    : controller init failed\n");
    } else {
        printk("    state    : no BOT/SCSI device\n");
    }
}
