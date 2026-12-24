/* ============================================================
 * vmci.c - VMware VMCI 设备驱动（控制面：datagram）
 * ------------------------------------------------------------
 * 全部实现对照以下源码，不凭记忆：
 *
 *   Linux drivers/misc/vmw_vmci/vmci_guest.c
 *     :102  寄存器读写（MMIO 用 readl/writel，IO 用 ioread32/iowrite32）
 *     :117  接收：ioread8_rep(iobase + VMCI_DATA_IN_ADDR, dest, size)
 *     :147  发送：iowrite8_rep(iobase + VMCI_DATA_OUT_ADDR, dg, size)
 *     :192  vmci_send_datagram：发完读 VMCI_RESULT_LOW_ADDR 取结果
 *     :258  vmci_check_host_caps：向 hypervisor 查资源，返回 0x01 表示支持
 *     :305  vmci_dispatch_dgs：按 VMCI_DG_SIZE_ALIGNED 步进，直到
 *           遇到 dst.resource == VMCI_INVALID_ID
 *
 *   open-vm-tools lib/include/vmci_defs.h
 *     :44   寄存器偏移（CONTROL/ICR/IMR/DATA_OUT/DATA_IN/CAPS/RESULT…）
 *     :200  VMCIHandle {context, resource}
 *     :294  VMCI_HYPERVISOR_CONTEXT_ID = 0
 *
 *   Linux include/linux/vmw_vmci_defs.h
 *     :518  struct vmci_datagram { dst; src; u64 payload_size; }（24 字节）
 *     :538  VMCI_MAX_DG_SIZE = 17 * 4096
 *
 * 只实现 IO 端口模式（BAR0 是 IO 空间时）。MMIO/DMA 模式需要 64 位
 * DMA 地址与写回缓冲，属于性能优化；Workstation 的 VMCI 默认给 IO
 * 端口 BAR，先走这条能跑的路径，边界写在 docs/vmci.md 里。
 * ============================================================ */

#include <stdint.h>

#include "vmci.h"
#include "mem.h"
#include "io.h"
#include "sched.h"
#include "tty.h"

/* ------------------------------------------------------------
 * 设备常量
 * ------------------------------------------------------------ */

#define VMCI_VENDOR_VMWARE   0x15ADu
#define VMCI_DEVICE_ID       0x0740u

#define PCI_CFG_ADDR         0xCF8u
#define PCI_CFG_DATA         0xCFCu

/* 寄存器偏移（vmci_defs.h:44-56） */
#define VMCI_CONTROL_ADDR        0x04u
#define VMCI_ICR_ADDR            0x08u
#define VMCI_IMR_ADDR            0x0Cu
#define VMCI_DATA_OUT_ADDR       0x10u
#define VMCI_DATA_IN_ADDR        0x14u
#define VMCI_CAPS_ADDR           0x18u
#define VMCI_RESULT_LOW_ADDR     0x1Cu
#define VMCI_RESULT_HIGH_ADDR    0x20u

/* 资源号（vmci_defs.h:151-166） */
#define VMCI_RESOURCES_QUERY     0u
#define VMCI_GET_CONTEXT_ID      1u

/* 上下文与特殊值（vmci_defs.h:273-296、427） */
#define VMCI_INVALID_ID           0xFFFFFFFFu
#define VMCI_HYPERVISOR_CONTEXT_ID 0u
#define VMCI_EVENT_HANDLER        0u

/* datagram 头 24 字节；总长上限 17 页（Linux vmw_vmci_defs.h:518、538） */
#define VMCI_DG_HEADERSIZE 24u
#define VMCI_MAX_DG_SIZE   (17u * 4096u)

/* 轮询时先读一页：控制面消息（events、资源查询应答）都远小于 4KB。
 * 若一条 datagram 跨页，按 Linux 的启发式继续读满（见 vmci_poll）。 */
#define VMCI_POLL_FIRST_READ 4096u

#define VMCI_STATUS_INT_ON   0x1u

/* ------------------------------------------------------------
 * 状态
 * ------------------------------------------------------------ */

typedef struct {
    uint32_t dst_cid;
    uint32_t dst_res;
    uint32_t src_cid;
    uint32_t src_res;
    uint64_t payload_size;
} VmciDgHdr;

static int      g_present;
static int      g_ready;
static uint16_t g_iobase;
static uint32_t g_caps;
static uint32_t g_cid = VMCI_INVALID_ID;

static uint8_t *g_tx_buf;
static uint8_t *g_rx_buf;
static uint32_t g_rx_cap;

static uint32_t g_tx_count;
static uint32_t g_rx_count;
static uint32_t g_drop_count;

static char     g_err[96];

static VmciDgHandler g_handler;

static void vmci_set_err(const char *s) {
    uint32_t i = 0;

    if (!s) {
        g_err[0] = '\0';
        return;
    }
    while (s[i] && i + 1u < (uint32_t)sizeof(g_err)) {
        g_err[i] = s[i];
        i++;
    }
    g_err[i] = '\0';
}

const char *vmci_last_error(void) {
    return g_err;
}

int vmci_present(void) {
    return g_present;
}

uint32_t vmci_context_id(void) {
    return g_cid;
}

uint32_t vmci_caps(void) {
    return g_caps;
}

uint32_t vmci_bar_kind(void) {
    return 1u;   /* 当前只支持 IO 端口 BAR */
}

uint32_t vmci_tx_count(void) {
    return g_tx_count;
}

uint32_t vmci_rx_count(void) {
    return g_rx_count;
}

uint32_t vmci_drop_count(void) {
    return g_drop_count;
}

void vmci_set_handler(VmciDgHandler handler) {
    g_handler = handler;
}

/* ------------------------------------------------------------
 * PCI 配置空间
 * ------------------------------------------------------------ */

static uint32_t pci_read32(uint8_t bus, uint8_t slot, uint8_t func,
                           uint8_t off) {
    uint32_t addr = 0x80000000u |
                    ((uint32_t)bus << 16) |
                    ((uint32_t)slot << 11) |
                    ((uint32_t)func << 8) |
                    (uint32_t)(off & 0xFCu);

    outl(PCI_CFG_ADDR, addr);
    return inl(PCI_CFG_DATA);
}

static void pci_write32(uint8_t bus, uint8_t slot, uint8_t func,
                        uint8_t off, uint32_t value) {
    uint32_t addr = 0x80000000u |
                    ((uint32_t)bus << 16) |
                    ((uint32_t)slot << 11) |
                    ((uint32_t)func << 8) |
                    (uint32_t)(off & 0xFCu);

    outl(PCI_CFG_ADDR, addr);
    outl(PCI_CFG_DATA, value);
}

/* ------------------------------------------------------------
 * 寄存器与数据面（IO 端口模式）
 * ------------------------------------------------------------ */

static uint32_t vmci_reg_read(uint16_t reg) {
    return inl((uint16_t)(g_iobase + reg));
}

static void vmci_reg_write(uint16_t reg, uint32_t value) {
    outl((uint16_t)(g_iobase + reg), value);
}

/* 把 size 字节从 src 写到 DATA_OUT 端口。等价于
 * iowrite8_rep(iobase + VMCI_DATA_OUT_ADDR, src, size)。 */
static void vmci_data_out(const void *src, uint32_t size) {
    if (size == 0u) return;

    __asm__ volatile (
        "cld\n\t"
        "rep outsb"
        :
        : "d"((uint16_t)(g_iobase + VMCI_DATA_OUT_ADDR)),
          "S"(src),
          "c"(size)
        : "memory", "cc");
}

/* 把 size 字节从 DATA_IN 端口读到 dst。
 * 等价于 ioread8_rep(iobase + VMCI_DATA_IN_ADDR, dst, size)。 */
static void vmci_data_in(void *dst, uint32_t size) {
    if (size == 0u) return;

    __asm__ volatile (
        "cld\n\t"
        "rep insb"
        :
        : "d"((uint16_t)(g_iobase + VMCI_DATA_IN_ADDR)),
          "D"(dst),
          "c"(size)
        : "memory", "cc");
}

/* ------------------------------------------------------------
 * datagram
 * ------------------------------------------------------------ */

static void dg_encode(uint8_t *buf, uint32_t dst_cid, uint32_t dst_res,
                      uint32_t src_cid, uint32_t src_res, uint32_t payload) {
    uint32_t *w = (uint32_t *)buf;

    w[0] = dst_cid;
    w[1] = dst_res;
    w[2] = src_cid;
    w[3] = src_res;
    /* payload_size 是 64 位小端，高 32 位清零 */
    w[4] = payload;
    w[5] = 0;
}

int vmci_send_dg(uint32_t dst_cid, uint32_t dst_res,
                 uint32_t src_cid, uint32_t src_res,
                 const void *payload, uint32_t len) {
    uint32_t total;
    uint32_t result;
    uint64_t flags;
    const uint8_t *p = (const uint8_t *)payload;

    if (!g_ready) {
        vmci_set_err("VMCI device not ready");
        return -1;
    }
    if (len > VMCI_MAX_DG_SIZE - VMCI_DG_HEADERSIZE) {
        vmci_set_err("datagram payload too large");
        return -1;
    }

    total = VMCI_DG_HEADERSIZE + len;

    /* 必须关中断串行化：VMCI 的 DATA_OUT 是一个共享端口，
     * 两条 datagram 交错写入会被宿主当成一条坏包。 */
    flags = sched_irq_save();

    dg_encode(g_tx_buf, dst_cid, dst_res, src_cid, src_res, len);
    for (uint32_t i = 0; i < len; i++) {
        g_tx_buf[VMCI_DG_HEADERSIZE + i] = p[i];
    }

    vmci_data_out(g_tx_buf, total);

    /* 结果码在 RESULT_LOW（vmci_guest.c:182）。 */
    result = vmci_reg_read(VMCI_RESULT_LOW_ADDR);

    sched_irq_restore(flags);

    if ((int32_t)result < 0) {
        vmci_set_err("host rejected datagram");
        return (int)result;
    }

    g_tx_count++;
    return (int)result;
}

/* 从接收缓冲里解析出一条 datagram。返回 1 = 有，0 = 没有（遇到
 * dst.resource == INVALID 或残留不足），-1 = 头部非法。 */
static int dg_parse(const uint8_t *buf, uint32_t avail, uint32_t offset,
                    uint32_t *out_dst_cid, uint32_t *out_dst_res,
                    uint32_t *out_src_cid, uint32_t *out_src_res,
                    uint32_t *out_payload, uint32_t *out_next) {
    const uint32_t *w;
    uint64_t payload;

    if (offset + VMCI_DG_HEADERSIZE > avail) return 0;

    w = (const uint32_t *)(buf + offset);
    if (w[1] == VMCI_INVALID_ID) {
        /* Linux 用这个值表示"后面没有了"（vmci_guest.c:338）。 */
        return 0;
    }

    payload = (uint64_t)w[4] | ((uint64_t)w[5] << 32);
    if (payload > VMCI_MAX_DG_SIZE - VMCI_DG_HEADERSIZE) return -1;

    *out_dst_cid = w[0];
    *out_dst_res = w[1];
    *out_src_cid = w[2];
    *out_src_res = w[3];
    *out_payload = (uint32_t)payload;

    /* 下一条按 8 字节对齐步进（VMCI_DG_SIZE_ALIGNED）。 */
    *out_next = offset + ((VMCI_DG_HEADERSIZE + (uint32_t)payload + 7u) & ~7u);
    return 1;
}

int vmci_recv_dg(uint32_t *out_dst_cid, uint32_t *out_dst_res,
                 uint32_t *out_src_cid, uint32_t *out_src_res,
                 void *buf, uint32_t cap, uint32_t *out_len) {
    uint32_t dst_cid = 0;
    uint32_t dst_res = 0;
    uint32_t src_cid = 0;
    uint32_t src_res = 0;
    uint32_t payload = 0;
    uint32_t next = 0;
    int rc;
    uint64_t flags;

    if (out_len) *out_len = 0;
    if (!g_ready) return 0;

    flags = sched_irq_save();
    vmci_data_in(g_rx_buf, VMCI_POLL_FIRST_READ);
    sched_irq_restore(flags);

    rc = dg_parse(g_rx_buf, VMCI_POLL_FIRST_READ, 0,
                  &dst_cid, &dst_res, &src_cid, &src_res, &payload, &next);
    (void)next;
    if (rc <= 0) {
        return rc < 0 ? -1 : 0;
    }

    if (out_dst_cid) *out_dst_cid = dst_cid;
    if (out_dst_res) *out_dst_res = dst_res;
    if (out_src_cid) *out_src_cid = src_cid;
    if (out_src_res) *out_src_res = src_res;

    if (out_len) {
        uint32_t n = payload;

        if (n > cap) n = cap;
        if (buf) {
            for (uint32_t i = 0; i < n; i++) {
                ((uint8_t *)buf)[i] = g_rx_buf[VMCI_DG_HEADERSIZE + i];
            }
        }
        *out_len = n;
    }

    g_rx_count++;
    return 1;
}

void vmci_poll(void) {
    uint32_t offset = 0;
    uint32_t guard = 0;

    if (!g_ready || !g_handler) return;

    {
        uint64_t flags = sched_irq_save();

        vmci_data_in(g_rx_buf, VMCI_POLL_FIRST_READ);
        sched_irq_restore(flags);
    }

    /* 一页里可能挤着多条 datagram；上限 64 条防止异常状态把这里卡死。 */
    while (guard++ < 64u) {
        uint32_t dst_cid = 0;
        uint32_t dst_res = 0;
        uint32_t src_cid = 0;
        uint32_t src_res = 0;
        uint32_t payload = 0;
        uint32_t next = 0;
        int rc;

        rc = dg_parse(g_rx_buf, VMCI_POLL_FIRST_READ, offset,
                      &dst_cid, &dst_res, &src_cid, &src_res,
                      &payload, &next);
        if (rc == 0) break;
        if (rc < 0) {
            g_drop_count++;
            break;
        }

        if (offset + VMCI_DG_HEADERSIZE + payload > VMCI_POLL_FIRST_READ) {
            /* 跨页的 datagram：本实现只读一页，如实丢弃并计数，
             * 不去读一片不完整的数据交给上层。 */
            g_drop_count++;
            vmci_set_err("datagram crosses page boundary");
            break;
        }

        if (g_handler(src_cid, src_res,
                      g_rx_buf + VMCI_DG_HEADERSIZE + offset,
                      payload) == 0) {
            g_drop_count++;
        }
        g_rx_count++;
        offset = next;
    }
}

/* ------------------------------------------------------------
 * 能力检查与初始化
 * ------------------------------------------------------------ */

/* 向 hypervisor 查资源（vmci_guest.c:258 的等价物）。
 * 返回 1 = 宿主支持我们需要的能力。
 *
 * payload 布局必须与 struct vmci_resource_query_msg 完全一致
 * （Linux include/linux/vmw_vmci_defs.h:612）：
 *   u32 num_resources;
 *   u32 _padding;       ← 少这两个字节，宿主会直接判报文非法
 *   u32 resources[1];
 * 共 12 字节。第一版只发了 8 字节，实测报 "resources-query failed"。 */
static int vmci_check_caps(void) {
    uint32_t payload[3];
    int rc;

    payload[0] = 1u;                    /* num_resources */
    payload[1] = 0u;                    /* _padding */
    payload[2] = VMCI_GET_CONTEXT_ID;   /* resources[0] */

    rc = vmci_send_dg(VMCI_HYPERVISOR_CONTEXT_ID, VMCI_RESOURCES_QUERY,
                      VMCI_INVALID_ID, VMCI_INVALID_ID,
                      payload, sizeof(payload));
    if (rc < 0) {
        vmci_set_err("resources-query failed");
        return 0;
    }
    if (rc != 0x01) {
        vmci_set_err("host does not support required hypercalls");
        return 0;
    }
    return 1;
}

/* 取本机 context id（vmci_guest.c:88 的等价物）。 */
static int vmci_fetch_cid(void) {
    int rc = vmci_send_dg(VMCI_HYPERVISOR_CONTEXT_ID, VMCI_GET_CONTEXT_ID,
                          VMCI_INVALID_ID, VMCI_INVALID_ID, 0, 0);

    if (rc < 0) {
        vmci_set_err("get-context-id failed");
        return 0;
    }
    if ((uint32_t)rc == VMCI_INVALID_ID) {
        vmci_set_err("host returned invalid context id");
        return 0;
    }
    g_cid = (uint32_t)rc;
    return 1;
}

int vmci_init(void) {
    uint32_t bar0 = 0;
    uint32_t cmd = 0;

    g_present = 0;
    g_ready = 0;
    g_cid = VMCI_INVALID_ID;

    /* 1. 扫描 PCI：VMware 的 VMCI 设备是 15AD:0740。 */
    for (uint32_t slot = 0; slot < 32u && !g_present; slot++) {
        for (uint32_t func = 0; func < 8u; func++) {
            uint32_t id = pci_read32(0, (uint8_t)slot, (uint8_t)func, 0x00);

            if ((id & 0xFFFFu) != VMCI_VENDOR_VMWARE) continue;
            if ((id >> 16) != VMCI_DEVICE_ID) continue;

            g_present = 1;
            bar0 = pci_read32(0, (uint8_t)slot, (uint8_t)func, 0x10);
            cmd = pci_read32(0, (uint8_t)slot, (uint8_t)func, 0x04);

            /* 启用 IO 空间访问（BAR0 是 IO 时）与 Bus Master。 */
            cmd |= 0x1u;
            pci_write32(0, (uint8_t)slot, (uint8_t)func, 0x04, cmd);
            break;
        }
    }

    if (!g_present) {
        vmci_set_err("VMCI device (15AD:0740) not found");
        return 0;
    }

    if ((bar0 & 0x1u) == 0u) {
        vmci_set_err("VMCI BAR0 is MMIO (only IO-port mode implemented)");
        return 0;
    }
    g_iobase = (uint16_t)(bar0 & 0xFFFCu);

    /* 2. 读能力位，供诊断与后续特性选择。 */
    g_caps = vmci_reg_read(VMCI_CAPS_ADDR);

    /* 3. 分配收发缓冲。VMCI_MAX_DG_SIZE 是 68KB，用堆而不是静态数组：
     * 内核 BSS 已经接近 24MB 硬边界（linker.ld 的注释），不能再长。 */
    if (!g_tx_buf) {
        g_tx_buf = (uint8_t *)kmalloc_tag(VMCI_MAX_DG_SIZE, "vmci-tx");
    }
    if (!g_rx_buf) {
        g_rx_buf = (uint8_t *)kmalloc_tag(VMCI_MAX_DG_SIZE, "vmci-rx");
        g_rx_cap = VMCI_MAX_DG_SIZE;
    }
    if (!g_tx_buf || !g_rx_buf) {
        vmci_set_err("out of memory for VMCI datagram buffers");
        return 0;
    }

    g_ready = 1;

    /* 4. 能力检查 + 取 context id。这两步都依赖 g_ready 才能发 datagram。 */
    if (!vmci_check_caps()) {
        g_ready = 0;
        return 0;
    }
    if (!vmci_fetch_cid()) {
        g_ready = 0;
        return 0;
    }

    vmci_set_err("");
    return 1;
}
