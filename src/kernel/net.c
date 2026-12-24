/* ============================================================
 * net.c - Intel E1000 驱动与 TCP/IP 协议栈
 * ------------------------------------------------------------
 * 为什么用轮询而不是中断：
 *   1. 内核的 PIC 初始化把 IRQ9 给了 SCI（ACPICA），IRQ 接线与
 *      EOI 语义已经比较敏感，再插一路 PCI 中断会增加互相干扰面；
 *   2. 网络在本系统中只有同步客户端（curl/ping/nslookup），
 *      调用者本来就要阻塞等待结果，轮询不会浪费可调度时间；
 *   3. 轮询实现没有"中断里不能睡眠/不能长时间持锁"的约束，
 *      协议栈状态机可以写得更直白。
 *   因此 net_init 只做设备初始化，并把 IMC 写成全 1 关闭全部中断。
 *
 * 缓冲区布局（全部静态 BSS，上界远小于 linker.ld 的 20MB 限制）：
 *   RX 环 32 x 2048 = 64KB，TX 环 32 x 2048 = 64KB，
 *   TCP 接收环 64KB，报文拼装缓冲约 8KB。
 *   绝不使用 0xA00000 的 VBE backbuffer，也不占内核堆。
 * ============================================================ */

#include <stdint.h>
#include <stddef.h>
#include "io.h"
#include "net.h"
#include "tls.h"
#include "saylter_version.h"
#include "process.h"
#include "svc_proto.h"
#include "clock.h"
#include "smp.h"
#include "task.h"
#include "sched.h"
#include "tty.h"

/* ============================================================
 * 等待切片
 * ------------------------------------------------------------
 * 协议栈是轮询式的，等待循环过去是"死转"：虽然 IRQ0 抢占能把
 * CPU 抢走，但那一毫秒里别的任务拿不到整段可用的时间，GUI 的
 * 帧节奏会被切成碎片。这里统一改成"主动阻塞 1ms 再回来"：
 *
 *   - 后台任务（浏览器异步请求、NTP）等待时，CPU 完整地还给 GUI；
 *   - 没有其它就绪任务时，sched_block 退化成一次普通让出，不会
 *     把自己永久挂起（见 sched_switch_from_irq 的状态回退）；
 *   - 调度器尚未初始化时 task_current() 返回 0，sched_block 直接
 *     返回，早期启动阶段的调用行为不变。
 *
 * 为什么是 1ms：接收环 32 个描述符，QEMU 与实体千兆网卡在 1ms
 * 内积压的报文远小于环容量，不存在丢包风险；再长就会拖慢握手。
 * ============================================================ */

static void net_wait_slice(void) {
    sched_block(SCHED_WAIT_NET, 1u);

    /* 双保险：sched_block 的唤醒依赖 sched_tick() 推进 g_ticks。
     * 内核 IDT 在 process_init 里把 0x20 换成进程调度入口之后，
     * sched_tick 一度完全不再运行，被阻塞的任务永远不会到期唤醒；
     * 若此时 task_current() 又返回 0（服务/早期任务的退路），
     * sched_block 会直接返回，循环退化成"内核态忙等"——而 IRQ0
     * 不抢占内核态，结果就是整个 GUI 被饿死几十秒（实测进桌面后
     * 冻结 38 秒，键盘与鼠标全部无响应）。
     * task_yield 不依赖任何等待记录，无条件交还一次 CPU，保证哪怕
     * 上层唤醒机制再次出错，网络等待也不会独占内核时间。 */
    task_yield();
}

/* ============================================================
 * 基础工具
 * ============================================================ */

static void net_memzero(void *dst, uint32_t len) {
    uint8_t *p = (uint8_t *)dst;
    for (uint32_t i = 0; i < len; i++) p[i] = 0;
}

static void net_memcpy(void *dst, const void *src, uint32_t len) {
    uint8_t *d = (uint8_t *)dst;
    const uint8_t *s = (const uint8_t *)src;
    for (uint32_t i = 0; i < len; i++) d[i] = s[i];
}

static inline uint16_t net_bswap16(uint16_t v) {
    return (uint16_t)((v << 8) | (v >> 8));
}

static inline uint32_t net_bswap32(uint32_t v) {
    return ((v & 0x000000FFu) << 24) |
           ((v & 0x0000FF00u) << 8)  |
           ((v & 0x00FF0000u) >> 8)  |
           ((v & 0xFF000000u) >> 24);
}

#define net_htons16 net_bswap16
#define net_ntohs16 net_bswap16
#define net_htonl32 net_bswap32
#define net_ntohl32 net_bswap32

/* ============================================================
 * 时间基准：统一时钟（clock.c，TSC 校准）
 * ------------------------------------------------------------
 * 这里原先自己用 PIT 校准一份 TSC，与 clock.c 是同一逻辑的两份拷贝。
 * 抢占式调度把 PIT 改成 1 kHz 之后，重复校准既多余又会在第一次
 * 调用时多阻塞 20 ms。现在全内核只有一个时间基准。
 * net_rdtsc 保留：生成 DNS 源端口与 TCP 初始序列号需要随机源。
 * ============================================================ */

static inline uint64_t net_rdtsc(void) {
    uint32_t lo;
    uint32_t hi;
    __asm__ volatile ("rdtsc" : "=a"(lo), "=d"(hi));
    return ((uint64_t)hi << 32) | (uint64_t)lo;
}

static void net_time_init(void) {
    clock_init();
}

uint32_t net_now_ms(void) {
    return clock_ms();
}

uint32_t net_now_us(void) {
    return clock_us();
}

/* ============================================================
 * IPv4 / MAC 文本转换
 * ============================================================ */

int net_parse_ipv4(const char *text, uint32_t *out) {
    uint32_t part[4];
    int count = 0;
    uint32_t value = 0;
    int digits = 0;

    if (!text || *text == '\0') return 0;

    while (*text) {
        char c = *text;
        if (c >= '0' && c <= '9') {
            value = value * 10u + (uint32_t)(c - '0');
            if (++digits > 3) return 0;
        } else if (c == '.') {
            if (digits == 0 || count >= 3) return 0;
            part[count++] = value;
            value = 0;
            digits = 0;
        } else {
            return 0;
        }
        text++;
    }

    if (count != 3 || digits == 0) return 0;
    part[3] = value;

    for (int i = 0; i < 4; i++) {
        if (part[i] > 255u) return 0;
    }

    *out = (part[0] << 24) | (part[1] << 16) | (part[2] << 8) | part[3];
    return 1;
}

void net_format_ipv4(uint32_t ip, char out[16]) {
    uint32_t a = (ip >> 24) & 0xFFu;
    uint32_t b = (ip >> 16) & 0xFFu;
    uint32_t c = (ip >> 8) & 0xFFu;
    uint32_t d = ip & 0xFFu;

    int pos = 0;
    uint32_t fields[4];
    fields[0] = a; fields[1] = b; fields[2] = c; fields[3] = d;

    for (int i = 0; i < 4; i++) {
        uint32_t v = fields[i];
        char tmp[4];
        int n = 0;
        if (v == 0) {
            tmp[n++] = '0';
        }
        while (v > 0) {
            tmp[n++] = (char)('0' + (v % 10u));
            v /= 10u;
        }
        while (n > 0) out[pos++] = tmp[--n];
        if (i != 3) out[pos++] = '.';
    }
    out[pos] = '\0';
}

void net_format_mac(const uint8_t mac[6], char out[18]) {
    static const char hex[] = "0123456789ABCDEF";
    int pos = 0;
    for (int i = 0; i < 6; i++) {
        out[pos++] = hex[(mac[i] >> 4) & 0x0F];
        out[pos++] = hex[mac[i] & 0x0F];
        if (i != 5) out[pos++] = ':';
    }
    out[pos] = '\0';
}

/* ============================================================
 * PCI 配置空间（CF8/CFC 机制）
 * ============================================================ */

#define PCI_CONFIG_ADDR 0xCF8
#define PCI_CONFIG_DATA 0xCFC

static uint32_t pci_address(uint8_t bus, uint8_t slot, uint8_t func, uint8_t off) {
    return 0x80000000u |
           ((uint32_t)bus << 16) |
           ((uint32_t)slot << 11) |
           ((uint32_t)func << 8) |
           ((uint32_t)off & 0xFCu);
}

static uint32_t pci_read32(uint8_t bus, uint8_t slot, uint8_t func, uint8_t off) {
    outl(PCI_CONFIG_ADDR, pci_address(bus, slot, func, off));
    return inl(PCI_CONFIG_DATA);
}

static uint16_t pci_read16(uint8_t bus, uint8_t slot, uint8_t func, uint8_t off) {
    outl(PCI_CONFIG_ADDR, pci_address(bus, slot, func, off));
    return inw((uint16_t)(PCI_CONFIG_DATA + (off & 2)));
}

static void pci_write16(uint8_t bus, uint8_t slot, uint8_t func, uint8_t off, uint16_t value) {
    outl(PCI_CONFIG_ADDR, pci_address(bus, slot, func, off));
    outw((uint16_t)(PCI_CONFIG_DATA + (off & 2)), value);
}

/* ============================================================
 * E1000 寄存器与描述符
 * ============================================================ */

#define E1000_CTRL        0x0000
#define E1000_STATUS      0x0008
#define E1000_EERD        0x0014
#define E1000_ICR         0x00C0
#define E1000_ITR         0x00C4
#define E1000_IMS         0x00D0
#define E1000_IMC         0x00D8
#define E1000_RCTL        0x0100
#define E1000_TCTL        0x0400
#define E1000_TIPG        0x0410
#define E1000_RDBAL       0x2800
#define E1000_RDBAH       0x2804
#define E1000_RDLEN       0x2808
#define E1000_RDH         0x2810
#define E1000_RDT         0x2818
#define E1000_TDBAL       0x3800
#define E1000_TDBAH       0x3804
#define E1000_TDLEN       0x3808
#define E1000_TDH         0x3810
#define E1000_TDT         0x3818
#define E1000_MTA         0x5200
#define E1000_RAL         0x5400
#define E1000_RAH         0x5404

/* CTRL */
#define E1000_CTRL_RST    0x04000000u
#define E1000_CTRL_SLU    0x00000040u
#define E1000_CTRL_ASDE   0x00000020u

/* STATUS */
#define E1000_STATUS_LU   0x00000002u

/* RCTL */
#define E1000_RCTL_EN     0x00000002u
#define E1000_RCTL_SBP    0x00000004u
#define E1000_RCTL_UPE    0x00000008u
#define E1000_RCTL_BAM    0x00008000u
#define E1000_RCTL_SECRC  0x04000000u

/* TCTL */
#define E1000_TCTL_EN     0x00000002u
#define E1000_TCTL_PSP    0x00000008u
#define E1000_TCTL_CT     0x00000100u
#define E1000_TCTL_COLD   0x00040000u

/* 描述符状态与命令 */
#define E1000_RXD_STAT_DD 0x01u
#define E1000_RXD_STAT_EOP 0x02u
#define E1000_TXD_STAT_DD 0x01u
#define E1000_TXD_CMD_EOP 0x01u
#define E1000_TXD_CMD_IFCS 0x02u
#define E1000_TXD_CMD_RS  0x08u

#define NET_RX_COUNT 32u
#define NET_TX_COUNT 32u
#define NET_BUF_SIZE  2048u

struct E1000RxDesc {
    uint64_t addr;
    uint16_t length;
    uint16_t checksum;
    uint8_t  status;
    uint8_t  errors;
    uint16_t special;
} __attribute__((packed));

struct E1000TxDesc {
    uint64_t addr;
    uint16_t length;
    uint8_t  cso;
    uint8_t  cmd;
    uint8_t  status;
    uint8_t  css;
    uint16_t special;
} __attribute__((packed));

/* ============================================================
 * 协议头结构（全部 packed，直接覆盖在收发缓冲区上）
 * ============================================================ */

struct EthHeader {
    uint8_t  dst[6];
    uint8_t  src[6];
    uint16_t type;
} __attribute__((packed));

struct ArpPacket {
    uint16_t htype;
    uint16_t ptype;
    uint8_t  hlen;
    uint8_t  plen;
    uint16_t oper;
    uint8_t  sha[6];
    uint32_t spa;
    uint8_t  tha[6];
    uint32_t tpa;
} __attribute__((packed));

struct IpHeader {
    uint8_t  ver_ihl;
    uint8_t  tos;
    uint16_t total_len;
    uint16_t id;
    uint16_t frag_off;
    uint8_t  ttl;
    uint8_t  protocol;
    uint16_t checksum;
    uint32_t src;
    uint32_t dst;
} __attribute__((packed));

struct UdpHeader {
    uint16_t sport;
    uint16_t dport;
    uint16_t length;
    uint16_t checksum;
} __attribute__((packed));

struct TcpHeader {
    uint16_t sport;
    uint16_t dport;
    uint32_t seq;
    uint32_t ack;
    uint8_t  data_off;
    uint8_t  flags;
    uint16_t window;
    uint16_t checksum;
    uint16_t urgent;
} __attribute__((packed));

#define ETH_TYPE_IPV4 0x0800u
#define ETH_TYPE_ARP  0x0806u
#define IP_PROTO_ICMP 1u
#define IP_PROTO_TCP  6u
#define IP_PROTO_UDP  17u

#define TCP_FIN 0x01u
#define TCP_SYN 0x02u
#define TCP_RST 0x04u
#define TCP_PSH 0x08u
#define TCP_ACK 0x10u

/* ============================================================
 * 全局状态
 * ============================================================ */

static struct NetInfo g_info;

static volatile uint32_t *g_mmio = 0;

static struct E1000RxDesc g_rx_ring[NET_RX_COUNT] __attribute__((aligned(16)));
static struct E1000TxDesc g_tx_ring[NET_TX_COUNT] __attribute__((aligned(16)));
static uint8_t g_rx_buffers[NET_RX_COUNT][NET_BUF_SIZE] __attribute__((aligned(16)));
static uint8_t g_tx_buffers[NET_TX_COUNT][NET_BUF_SIZE] __attribute__((aligned(16)));

static uint32_t g_rx_cur = 0;
static uint32_t g_tx_cur = 0;
static uint32_t g_ip_id = 1;

/* 报文拼装缓冲区：每次发送前组装、发送后立即失配，
 * 单线程顺序执行，不存在并发覆盖。 */
static uint8_t g_frame[NET_BUF_SIZE];
static uint8_t g_icmp_pkt[NET_BUF_SIZE];
static uint8_t g_udp_pkt[1600];
static uint8_t g_tcp_pkt[1600];
static uint8_t g_dns_query[512];
static uint8_t g_dns_reply[512];

/* ============================================================
 * SNTP 授时状态
 * ------------------------------------------------------------
 * 校时放在独立任务里跑（DNS + UDP 往返最长几秒），GUI 主循环只
 * 轮询状态，不参与等待，鼠标不会被冻住。
 * g_ntp_reply 由网卡中断后的 poll 路径（udp_handle）填充，
 * 任务侧只读校验标志，因此不需要额外的锁。
 * ============================================================ */
enum {
    NTP_PHASE_IDLE = 0,
    NTP_PHASE_RUNNING,
    NTP_PHASE_OK
};

static volatile int      g_ntp_phase = NTP_PHASE_IDLE;
static volatile int      g_ntp_code;
static volatile int64_t  g_ntp_unix;
static volatile int      g_ntp_rtt_ms;
static volatile uint16_t g_ntp_local_port;
static volatile uint32_t g_ntp_src_ip;
static volatile int      g_ntp_reply_ok;
static volatile int      g_ntp_task_on;
static uint8_t           g_ntp_reply[128];
static char              g_ntp_primary[128];
static char              g_ntp_used[128];

static inline uint32_t e1000_read(uint32_t off) {
    return g_mmio[off >> 2];
}

static inline void e1000_write(uint32_t off, uint32_t value) {
    g_mmio[off >> 2] = value;
}

/* ============================================================
 * 校验和
 * ============================================================ */

static uint32_t checksum_accum(const uint8_t *data, uint32_t len, uint32_t sum) {
    while (len > 1) {
        sum += (uint32_t)(((uint16_t)data[0] << 8) | (uint16_t)data[1]);
        data += 2;
        len -= 2;
    }
    if (len != 0) {
        sum += (uint32_t)((uint16_t)data[0] << 8);
    }
    return sum;
}

static uint16_t checksum_finish(uint32_t sum) {
    while (sum >> 16) {
        sum = (sum & 0xFFFFu) + (sum >> 16);
    }
    return (uint16_t)(~sum & 0xFFFFu);
}

static uint16_t transport_checksum(uint32_t src, uint32_t dst,
                                   uint8_t proto, const uint8_t *seg, uint16_t len) {
    uint32_t sum = 0;
    sum += (src >> 16) & 0xFFFFu;
    sum += src & 0xFFFFu;
    sum += (dst >> 16) & 0xFFFFu;
    sum += dst & 0xFFFFu;
    sum += (uint32_t)proto;
    sum += (uint32_t)len;
    sum = checksum_accum(seg, len, sum);
    return checksum_finish(sum);
}

/* ============================================================
 * E1000 初始化
 * ============================================================ */

static int e1000_read_eeprom(uint8_t addr, uint16_t *out) {
    /* EERD: bit0=Start, bit1=Done, bit8..15=Address, bit16..31=Data */
    e1000_write(E1000_EERD, 1u | ((uint32_t)addr << 8));
    for (uint32_t i = 0; i < 100000u; i++) {
        uint32_t value = e1000_read(E1000_EERD);
        if (value & 0x2u) {
            *out = (uint16_t)(value >> 16);
            return 1;
        }
    }
    return 0;
}

static int e1000_reset(void) {
    uint32_t ctrl = e1000_read(E1000_CTRL);
    e1000_write(E1000_CTRL, ctrl | E1000_CTRL_RST);

    uint32_t start = net_now_ms();
    while (net_now_ms() - start < 100u) {
        if ((e1000_read(E1000_CTRL) & E1000_CTRL_RST) == 0) break;
    }
    /* 复位后 EEPROM 自动加载需要约 10ms，期间访问 RAL/RAH 会读到 0 */
    start = net_now_ms();
    while (net_now_ms() - start < 10u) {
        __asm__ volatile ("pause");
    }
    return 1;
}

static void e1000_read_mac(uint8_t mac[6]) {
    uint32_t ral = e1000_read(E1000_RAL);
    uint32_t rah = e1000_read(E1000_RAH);

    mac[0] = (uint8_t)(ral & 0xFFu);
    mac[1] = (uint8_t)((ral >> 8) & 0xFFu);
    mac[2] = (uint8_t)((ral >> 16) & 0xFFu);
    mac[3] = (uint8_t)((ral >> 24) & 0xFFu);
    mac[4] = (uint8_t)(rah & 0xFFu);
    mac[5] = (uint8_t)((rah >> 8) & 0xFFu);

    int all_zero = 1;
    for (int i = 0; i < 6; i++) {
        if (mac[i] != 0) { all_zero = 0; break; }
    }
    if (!all_zero) return;

    uint16_t w0 = 0;
    uint16_t w1 = 0;
    uint16_t w2 = 0;
    if (e1000_read_eeprom(0, &w0) && e1000_read_eeprom(1, &w1) &&
        e1000_read_eeprom(2, &w2)) {
        mac[0] = (uint8_t)(w0 & 0xFFu);
        mac[1] = (uint8_t)(w0 >> 8);
        mac[2] = (uint8_t)(w1 & 0xFFu);
        mac[3] = (uint8_t)(w1 >> 8);
        mac[4] = (uint8_t)(w2 & 0xFFu);
        mac[5] = (uint8_t)(w2 >> 8);
    }
}

static void e1000_setup_rx(void) {
    for (uint32_t i = 0; i < NET_RX_COUNT; i++) {
        g_rx_ring[i].addr = (uint64_t)(uintptr_t)g_rx_buffers[i];
        g_rx_ring[i].status = 0;
        g_rx_ring[i].length = 0;
    }
    g_rx_cur = 0;

    e1000_write(E1000_RDBAL, (uint32_t)(uintptr_t)g_rx_ring);
    e1000_write(E1000_RDBAH, (uint32_t)((uint64_t)(uintptr_t)g_rx_ring >> 32));
    e1000_write(E1000_RDLEN, NET_RX_COUNT * (uint32_t)sizeof(struct E1000RxDesc));
    e1000_write(E1000_RDH, 0);
    e1000_write(E1000_RDT, NET_RX_COUNT - 1u);

    e1000_write(E1000_RCTL,
                E1000_RCTL_EN | E1000_RCTL_SBP | E1000_RCTL_BAM |
                E1000_RCTL_SECRC);
}

static void e1000_setup_tx(void) {
    for (uint32_t i = 0; i < NET_TX_COUNT; i++) {
        g_tx_ring[i].addr = (uint64_t)(uintptr_t)g_tx_buffers[i];
        g_tx_ring[i].length = 0;
        g_tx_ring[i].cso = 0;
        g_tx_ring[i].cmd = 0;
        g_tx_ring[i].status = 0;
        g_tx_ring[i].css = 0;
        g_tx_ring[i].special = 0;
    }
    g_tx_cur = 0;

    e1000_write(E1000_TDBAL, (uint32_t)(uintptr_t)g_tx_ring);
    e1000_write(E1000_TDBAH, (uint32_t)((uint64_t)(uintptr_t)g_tx_ring >> 32));
    e1000_write(E1000_TDLEN, NET_TX_COUNT * (uint32_t)sizeof(struct E1000TxDesc));
    e1000_write(E1000_TDH, 0);
    e1000_write(E1000_TDT, 0);

    e1000_write(E1000_TCTL,
                E1000_TCTL_EN | E1000_TCTL_PSP | E1000_TCTL_CT | E1000_TCTL_COLD);
    e1000_write(E1000_TIPG, 10u | (8u << 10) | (6u << 20));
}

static int e1000_find_pci(void) {
    for (uint32_t bus = 0; bus < 256u; bus++) {
        for (uint32_t slot = 0; slot < 32u; slot++) {
            uint32_t id = pci_read32((uint8_t)bus, (uint8_t)slot, 0, 0x00);
            if ((id & 0xFFFFu) == 0xFFFFu) continue;

            uint8_t funcs = 1;
            uint32_t header = pci_read32((uint8_t)bus, (uint8_t)slot, 0, 0x0C);
            if ((header >> 16) & 0x80u) funcs = 8;

            for (uint8_t func = 0; func < funcs; func++) {
                uint32_t cfg = pci_read32((uint8_t)bus, (uint8_t)slot, func, 0x00);
                uint16_t vendor = (uint16_t)(cfg & 0xFFFFu);
                uint16_t device = (uint16_t)(cfg >> 16);
                if (vendor != 0x8086u) continue;

                /* 82540EM / 82545EM / 82574L / I219 家族 */
                if (device == 0x100Eu || device == 0x100Fu ||
                    device == 0x10D3u || device == 0x153Au ||
                    device == 0x15B8u || device == 0x1004u) {
                    g_info.bus = (uint8_t)bus;
                    g_info.slot = (uint8_t)slot;
                    g_info.func = func;
                    g_info.vendor_id = vendor;
                    g_info.device_id = device;
                    return 1;
                }
            }
        }
    }
    return 0;
}

int net_init(void) {
    if (g_info.initialized) return g_info.present ? 0 : -1;

    net_memzero(&g_info, (uint32_t)sizeof(g_info));
    net_time_init();

    /* QEMU 用户网络默认网段，静态配置避免依赖 DHCP 客户端 */
    g_info.ip = 0x0A00020Fu;        /* 10.0.2.15 */
    g_info.netmask = 0xFFFFFF00u;   /* 255.255.255.0 */
    g_info.gateway = 0x0A000202u;   /* 10.0.2.2 */
    g_info.dns = 0x0A000203u;       /* 10.0.2.3 */

    g_info.initialized = 1;

    if (!e1000_find_pci()) {
        g_info.present = 0;
        return -1;
    }

    /* 打开内存空间(Bit1)与总线主控(Bit2)。命令寄存器是低 16 位，
     * 用 16 位写避免把高 16 位的状态位（RW1C）误清零。 */
    uint16_t command = pci_read16(g_info.bus, g_info.slot, g_info.func, 0x04);
    pci_write16(g_info.bus, g_info.slot, g_info.func, 0x04,
                (uint16_t)(command | 0x0006u));

    uint32_t bar0 = pci_read32(g_info.bus, g_info.slot, g_info.func, 0x10);
    if ((bar0 & 0x1u) != 0) {
        g_info.present = 0;
        return -2;
    }
    if ((bar0 & 0x6u) == 0x4u) {
        uint32_t bar1 = pci_read32(g_info.bus, g_info.slot, g_info.func, 0x14);
        g_info.mmio_base = ((uint64_t)bar1 << 32) | (uint64_t)(bar0 & 0xFFFFFFF0u);
    } else {
        g_info.mmio_base = (uint64_t)(bar0 & 0xFFFFFFF0u);
    }
    if (g_info.mmio_base == 0) {
        g_info.present = 0;
        return -2;
    }

    g_mmio = (volatile uint32_t *)(uintptr_t)g_info.mmio_base;

    /* 关闭全部中断，清掉可能的残留中断状态 */
    e1000_write(E1000_IMC, 0xFFFFFFFFu);
    (void)e1000_read(E1000_ICR);
    e1000_write(E1000_ITR, 0);

    e1000_reset();

    e1000_write(E1000_IMC, 0xFFFFFFFFu);
    (void)e1000_read(E1000_ICR);

    /* 清多播表：128 个 32 位寄存器 */
    for (uint32_t i = 0; i < 128u; i++) {
        e1000_write(E1000_MTA + i * 4u, 0);
    }

    e1000_read_mac(g_info.mac);

    /* 写回 MAC 并置 AV(Address Valid) 位 */
    e1000_write(E1000_RAL,
                (uint32_t)g_info.mac[0] |
                ((uint32_t)g_info.mac[1] << 8) |
                ((uint32_t)g_info.mac[2] << 16) |
                ((uint32_t)g_info.mac[3] << 24));
    e1000_write(E1000_RAH,
                (uint32_t)g_info.mac[4] |
                ((uint32_t)g_info.mac[5] << 8) |
                0x80000000u);

    e1000_setup_rx();
    e1000_setup_tx();

    /* 置链路 UP */
    e1000_write(E1000_CTRL,
                e1000_read(E1000_CTRL) | E1000_CTRL_SLU | E1000_CTRL_ASDE);

    uint32_t status = 0;
    uint32_t start = net_now_ms();
    while (net_now_ms() - start < 2000u) {
        status = e1000_read(E1000_STATUS);
        if (status & E1000_STATUS_LU) break;
    }

    g_info.link_up = (status & E1000_STATUS_LU) ? 1 : 0;
    uint32_t speed = (status >> 6) & 0x3u;
    if (speed == 0) g_info.speed_mbps = 10;
    else if (speed == 1) g_info.speed_mbps = 100;
    else g_info.speed_mbps = 1000;

    g_info.present = 1;
    return 0;
}

static int g_flight_mode = 0;

int net_flight(void) {
    return g_flight_mode;
}

void net_set_flight(int on) {
    g_flight_mode = on ? 1 : 0;
}

int net_ready(void) {
    if (g_flight_mode) return 0;
    if (!g_info.initialized || !g_info.present) return 0;

    /* 链路状态按需刷新：e1000 的 STATUS.LU 在协商完成后才置位，
     * 初始化时的 2 秒轮询有可能刚好错过。任务栏/网络面板每次调用
     * 这里时补读一次，避免"IP 已配置但永远显示未连接"。 */
    if (!g_info.link_up) {
        uint32_t status = e1000_read(E1000_STATUS);
        if (status & E1000_STATUS_LU) {
            g_info.link_up = 1;
        }
    }
    return g_info.link_up;
}

struct NetInfo *net_info(void) {
    return &g_info;
}

/* ============================================================
 * 协议栈下沉（Track 01）
 * ------------------------------------------------------------
 * 帧队列深度 8：一次 ping/dns 往返最多几条帧，8 条的余量足够吸收
 * 广播 ARP 的突发；溢出时丢最旧的帧并计数，不会阻塞收发路径。
 * ============================================================ */

#define NET_OFF_Q 8

static int e1000_send_frame(const uint8_t *data, uint16_t len);

static uint8_t  g_off_frame[NET_OFF_Q][NET_BUF_SIZE];
static uint16_t g_off_len[NET_OFF_Q];
static uint32_t g_off_head;
static uint32_t g_off_tail;
static uint32_t g_off_count;
static int      g_offload_on;
static uint32_t g_off_dropped;

static int net_off_push(const uint8_t *frame, uint32_t len) {
    if (!g_offload_on || !frame || len == 0) return 0;
    if (len > NET_BUF_SIZE) len = NET_BUF_SIZE;

    if (g_off_count >= (uint32_t)NET_OFF_Q) {
        /* 队列满：丢掉最旧的一帧，保证新的 ARP 应答不会被旧广播堵死。 */
        g_off_head = (g_off_head + 1u) % (uint32_t)NET_OFF_Q;
        g_off_count--;
        g_off_dropped++;
    }

    net_memcpy(g_off_frame[g_off_tail], frame, len);
    g_off_len[g_off_tail] = (uint16_t)len;
    g_off_tail = (g_off_tail + 1u) % (uint32_t)NET_OFF_Q;
    g_off_count++;
    return 1;
}

void net_set_offload(int on) {
    g_offload_on = on ? 1 : 0;
    if (!on) {
        g_off_head = 0;
        g_off_tail = 0;
        g_off_count = 0;
    }
}

int net_offload_enabled(void) {
    return g_offload_on;
}

uint32_t net_offload_dropped(void) {
    return g_off_dropped;
}

int net_offload_recv(uint8_t *buf, int cap) {
    if (!buf || cap <= 0 || g_off_count == 0) return 0;

    uint32_t n = g_off_len[g_off_head];
    if (n > (uint32_t)cap) n = (uint32_t)cap;
    net_memcpy(buf, g_off_frame[g_off_head], n);

    g_off_head = (g_off_head + 1u) % (uint32_t)NET_OFF_Q;
    g_off_count--;
    return (int)n;
}

int net_offload_send(const uint8_t *frame, int len) {
    if (!g_info.present || !frame || len <= 0 || len > (int)NET_BUF_SIZE) return -1;
    if (!e1000_send_frame(frame, (uint16_t)len)) return -1;
    return len;
}

void net_offload_mac(uint8_t out[6]) {
    if (!out) return;
    for (int i = 0; i < 6; i++) out[i] = g_info.mac[i];
}

/* ============================================================
 * netd 服务客户端（RPC）
 * ------------------------------------------------------------
 * 请求/回复缓冲是静态的：RPC 在 process_service_rpc 内部串行化，
 * 不会有两颗 CPU 同时改写同一份 512 字节消息。
 * ============================================================ */

static struct SvcMsg g_net_req;
static struct SvcMsg g_net_rep;
static uint32_t g_net_seq;

static int net_service_rpc(struct SvcMsg *req, struct SvcMsg *rep,
                           uint32_t timeout_ms) {
    req->magic = SVC_MAGIC;
    req->version = SVC_VERSION;
    req->seq = ++g_net_seq;

    net_memzero(rep, (uint32_t)sizeof(*rep));
    int n = process_service_rpc("netd", req, (uint32_t)sizeof(*req),
                                rep, (uint32_t)sizeof(*rep), timeout_ms);
    if (n < 0) return n;
    if (rep->magic != SVC_MAGIC || rep->seq != req->seq) return SAYLTER_EIO;
    return rep->status;
}

static int net_service_ping(uint32_t ip, uint32_t timeout_ms, uint32_t *rtt_ms) {
    net_memzero(&g_net_req, (uint32_t)sizeof(g_net_req));
    g_net_req.op = SVC_OP_NET_PING;
    g_net_req.arg = ip;
    g_net_req.aux = timeout_ms;

    int r = net_service_rpc(&g_net_req, &g_net_rep, timeout_ms + 1000u);
    if (r < 0 || g_net_rep.status < 0) return 0;

    if (rtt_ms) *rtt_ms = g_net_rep.aux;
    return 1;
}

static int net_service_dns(const char *host, uint32_t *ip_out, uint32_t timeout_ms) {
    uint32_t n = 0;

    if (!host || !ip_out) return 0;
    while (host[n] && n + 1u < SVC_PATH_MAX) n++;

    net_memzero(&g_net_req, (uint32_t)sizeof(g_net_req));
    g_net_req.op = SVC_OP_NET_DNS;
    g_net_req.aux = timeout_ms;
    for (uint32_t i = 0; i < n; i++) g_net_req.u.p.path[i] = host[i];
    g_net_req.u.p.path[n] = '\0';

    int r = net_service_rpc(&g_net_req, &g_net_rep, timeout_ms + 1500u);
    if (r < 0 || g_net_rep.status < 0) return 0;

    *ip_out = g_net_rep.aux;
    return 1;
}

void net_set_config(uint32_t ip, uint32_t netmask, uint32_t gateway, uint32_t dns) {
    if (ip != 0) g_info.ip = ip;
    if (netmask != 0) g_info.netmask = netmask;
    if (gateway != 0) g_info.gateway = gateway;
    if (dns != 0) g_info.dns = dns;
}

/* ============================================================
 * 以太网收发
 * ============================================================ */

static int e1000_send_frame(const uint8_t *data, uint16_t len) {
    if (!g_info.present || len == 0 || len > NET_BUF_SIZE) return 0;

    uint32_t idx = g_tx_cur;
    uint32_t start = net_now_ms();

    /* 等待上一轮占用该描述符的报文被硬件回收。
     * status 由 DMA 写回，普通内存读可能被编译器缓存，加编译器屏障强制重读。 */
    for (;;) {
        __asm__ volatile ("" ::: "memory");
        if (g_tx_ring[idx].cmd == 0 ||
            (g_tx_ring[idx].status & E1000_TXD_STAT_DD)) {
            break;
        }
        if (net_now_ms() - start >= 100u) {
            g_info.tx_errors++;
            return 0;
        }
    }

    net_memcpy(g_tx_buffers[idx], data, len);

    g_tx_ring[idx].length = len;
    g_tx_ring[idx].cso = 0;
    g_tx_ring[idx].cmd = (uint8_t)(E1000_TXD_CMD_EOP | E1000_TXD_CMD_IFCS |
                                   E1000_TXD_CMD_RS);
    g_tx_ring[idx].status = 0;
    g_tx_ring[idx].css = 0;
    g_tx_ring[idx].special = 0;

    io_memory_barrier();
    e1000_write(E1000_TDT, (idx + 1u) % NET_TX_COUNT);
    g_tx_cur = (idx + 1u) % NET_TX_COUNT;

    /* 等硬件置 DD，确保缓冲区下次可被安全覆盖 */
    start = net_now_ms();
    for (;;) {
        __asm__ volatile ("" ::: "memory");
        if (g_tx_ring[idx].status & E1000_TXD_STAT_DD) break;
        if (net_now_ms() - start >= 100u) {
            g_info.tx_errors++;
            break;
        }
    }

    g_info.tx_packets++;
    g_info.tx_bytes += len;
    return 1;
}

/* ARP 缓存：8 项，按最近使用时间淘汰 */
#define NET_ARP_CACHE_SIZE 8
#define NET_ARP_TTL_MS     300000u

struct ArpEntry {
    int      valid;
    uint32_t ip;
    uint8_t  mac[6];
    uint32_t stamp;
};

static struct ArpEntry g_arp[NET_ARP_CACHE_SIZE];

static void arp_cache_update(uint32_t ip, const uint8_t mac[6]) {
    int slot = -1;
    for (int i = 0; i < NET_ARP_CACHE_SIZE; i++) {
        if (g_arp[i].valid && g_arp[i].ip == ip) {
            slot = i;
            break;
        }
    }
    if (slot < 0) {
        for (int i = 0; i < NET_ARP_CACHE_SIZE; i++) {
            if (!g_arp[i].valid) { slot = i; break; }
        }
    }
    if (slot < 0) {
        uint32_t oldest = 0xFFFFFFFFu;
        slot = 0;
        for (int i = 0; i < NET_ARP_CACHE_SIZE; i++) {
            if (g_arp[i].stamp < oldest) {
                oldest = g_arp[i].stamp;
                slot = i;
            }
        }
    }

    g_arp[slot].valid = 1;
    g_arp[slot].ip = ip;
    net_memcpy(g_arp[slot].mac, mac, 6);
    g_arp[slot].stamp = net_now_ms();
}

static int arp_cache_lookup(uint32_t ip, uint8_t mac[6]) {
    uint32_t now = net_now_ms();
    for (int i = 0; i < NET_ARP_CACHE_SIZE; i++) {
        if (g_arp[i].valid && g_arp[i].ip == ip) {
            if (now - g_arp[i].stamp > NET_ARP_TTL_MS) {
                g_arp[i].valid = 0;
                return 0;
            }
            net_memcpy(mac, g_arp[i].mac, 6);
            return 1;
        }
    }
    return 0;
}

static int arp_send_request(uint32_t target_ip) {
    static const uint8_t broadcast[6] = { 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF };

    struct EthHeader *eth = (struct EthHeader *)g_frame;
    struct ArpPacket *arp = (struct ArpPacket *)(g_frame + sizeof(struct EthHeader));

    net_memcpy(eth->dst, broadcast, 6);
    net_memcpy(eth->src, g_info.mac, 6);
    eth->type = net_htons16(ETH_TYPE_ARP);

    arp->htype = net_htons16(1);          /* Ethernet */
    arp->ptype = net_htons16(ETH_TYPE_IPV4);
    arp->hlen = 6;
    arp->plen = 4;
    arp->oper = net_htons16(1);           /* request */
    net_memcpy(arp->sha, g_info.mac, 6);
    arp->spa = net_htonl32(g_info.ip);
    net_memzero(arp->tha, 6);
    arp->tpa = net_htonl32(target_ip);

    g_info.arp_requests++;
    return e1000_send_frame(g_frame, (uint16_t)(sizeof(struct EthHeader) +
                                                sizeof(struct ArpPacket)));
}

static void arp_send_reply(uint32_t target_ip, const uint8_t target_mac[6]) {
    struct EthHeader *eth = (struct EthHeader *)g_frame;
    struct ArpPacket *arp = (struct ArpPacket *)(g_frame + sizeof(struct EthHeader));

    net_memcpy(eth->dst, target_mac, 6);
    net_memcpy(eth->src, g_info.mac, 6);
    eth->type = net_htons16(ETH_TYPE_ARP);

    arp->htype = net_htons16(1);
    arp->ptype = net_htons16(ETH_TYPE_IPV4);
    arp->hlen = 6;
    arp->plen = 4;
    arp->oper = net_htons16(2);           /* reply */
    net_memcpy(arp->sha, g_info.mac, 6);
    arp->spa = net_htonl32(g_info.ip);
    net_memcpy(arp->tha, target_mac, 6);
    arp->tpa = net_htonl32(target_ip);

    e1000_send_frame(g_frame, (uint16_t)(sizeof(struct EthHeader) +
                                         sizeof(struct ArpPacket)));
}

int net_arp_resolve(uint32_t ip, uint8_t mac_out[6], uint32_t timeout_ms) {
    if (!g_info.present) return 0;
    if (arp_cache_lookup(ip, mac_out)) return 1;

    uint32_t start = net_now_ms();
    uint32_t last_send = start - 1000u;

    while (net_now_ms() - start < timeout_ms) {
        if (net_now_ms() - last_send >= 500u) {
            arp_send_request(ip);
            last_send = net_now_ms();
        }
        net_poll();
        if (arp_cache_lookup(ip, mac_out)) return 1;
        net_wait_slice();
    }

    g_info.arp_misses++;
    return 0;
}

static void arp_handle(const uint8_t *pkt, uint32_t len) {
    if (len < sizeof(struct ArpPacket)) return;

    const struct ArpPacket *arp = (const struct ArpPacket *)pkt;
    if (net_ntohs16(arp->htype) != 1) return;
    if (net_ntohs16(arp->ptype) != ETH_TYPE_IPV4) return;
    if (arp->hlen != 6 || arp->plen != 4) return;

    uint32_t spa = net_ntohl32(arp->spa);
    uint16_t oper = net_ntohs16(arp->oper);

    /* 任何 ARP 报文都带发送方的映射，先缓存再判断是否需要回应 */
    if (spa != 0) {
        arp_cache_update(spa, arp->sha);
    }

    if (oper == 1 && net_ntohl32(arp->tpa) == g_info.ip) {
        arp_send_reply(spa, arp->sha);
        g_info.arp_replies++;
    }
}

/* ============================================================
 * IP 发送
 * ============================================================ */

static int ip_send(uint32_t dst_ip, uint8_t proto,
                   const uint8_t *payload, uint16_t payload_len) {
    if (!g_info.present) return 0;

    uint32_t next_hop = g_info.gateway;
    if ((dst_ip & g_info.netmask) == (g_info.ip & g_info.netmask)) {
        next_hop = dst_ip;
    }
    if (next_hop == 0) next_hop = dst_ip;

    uint8_t dst_mac[6];
    if (!arp_cache_lookup(next_hop, dst_mac)) {
        if (!net_arp_resolve(next_hop, dst_mac, 3000u)) return 0;
    }

    struct EthHeader *eth = (struct EthHeader *)g_frame;
    struct IpHeader *ip = (struct IpHeader *)(g_frame + sizeof(struct EthHeader));

    net_memcpy(eth->dst, dst_mac, 6);
    net_memcpy(eth->src, g_info.mac, 6);
    eth->type = net_htons16(ETH_TYPE_IPV4);

    ip->ver_ihl = 0x45;
    ip->tos = 0;
    ip->total_len = net_htons16((uint16_t)(20u + payload_len));
    ip->id = net_htons16((uint16_t)(g_ip_id++ & 0xFFFFu));
    ip->frag_off = 0;
    ip->ttl = 64;
    ip->protocol = proto;
    ip->checksum = 0;
    ip->src = net_htonl32(g_info.ip);
    ip->dst = net_htonl32(dst_ip);

    net_memcpy(g_frame + sizeof(struct EthHeader) + 20u, payload, payload_len);

    uint32_t sum = checksum_accum((const uint8_t *)ip, 20, 0);
    ip->checksum = net_htons16(checksum_finish(sum));

    g_info.ip_tx++;

    uint16_t frame_len = (uint16_t)(sizeof(struct EthHeader) + 20u + payload_len);
    return e1000_send_frame(g_frame, frame_len);
}

/* ============================================================
 * ICMP
 * ============================================================ */

static int      g_ping_waiting = 0;
static uint16_t g_ping_id = 0;
static uint16_t g_ping_seq = 0;
static uint32_t g_ping_start = 0;

static void icmp_send_echo_reply(uint32_t dst_ip, const uint8_t *request, uint16_t len) {
    if (len > (uint16_t)(NET_BUF_SIZE - 40u)) return;

    net_memcpy(g_icmp_pkt, request, len);
    g_icmp_pkt[0] = 0;                 /* Echo Reply */
    g_icmp_pkt[1] = 0;
    g_icmp_pkt[2] = 0;
    g_icmp_pkt[3] = 0;

    uint16_t check = checksum_finish(checksum_accum(g_icmp_pkt, len, 0));
    g_icmp_pkt[2] = (uint8_t)(check >> 8);
    g_icmp_pkt[3] = (uint8_t)(check & 0xFFu);

    ip_send(dst_ip, IP_PROTO_ICMP, g_icmp_pkt, len);
    g_info.icmp_tx++;
}

static void icmp_handle(const uint8_t *pkt, uint16_t len, uint32_t src_ip) {
    if (len < 8) return;
    g_info.icmp_rx++;

    uint8_t type = pkt[0];
    if (type == 8) {
        icmp_send_echo_reply(src_ip, pkt, len);
        return;
    }

    if (type == 0 && g_ping_waiting) {
        uint16_t id = (uint16_t)(((uint16_t)pkt[4] << 8) | pkt[5]);
        uint16_t seq = (uint16_t)(((uint16_t)pkt[6] << 8) | pkt[7]);
        if (id == g_ping_id && seq == g_ping_seq) {
            g_ping_waiting = 0;
        }
    }
}

int net_ping(uint32_t ip, uint32_t timeout_ms, uint32_t *rtt_ms) {
    if (net_init() != 0) return 0;

    /* 协议栈下沉：netd 在线时 ICMP 由服务负责，内核不再抢这些帧。 */
    if (g_offload_on) return net_service_ping(ip, timeout_ms, rtt_ms);

    /* 先解析 ARP，把耗时排除在 RTT 之外 */
    uint8_t mac[6];
    if (!net_arp_resolve(ip, mac, 3000u)) return 0;

    static uint16_t payload_seq = 1;
    int payload_len = 32;
    int total = 8 + payload_len;

    net_memzero(g_icmp_pkt, (uint32_t)total);
    g_icmp_pkt[0] = 8;                 /* Echo Request */
    g_icmp_pkt[1] = 0;
    g_ping_id = 0x5341u;               /* "SA" */
    g_ping_seq = payload_seq++;

    g_icmp_pkt[4] = (uint8_t)(g_ping_id >> 8);
    g_icmp_pkt[5] = (uint8_t)(g_ping_id & 0xFFu);
    g_icmp_pkt[6] = (uint8_t)(g_ping_seq >> 8);
    g_icmp_pkt[7] = (uint8_t)(g_ping_seq & 0xFFu);

    for (int i = 0; i < payload_len; i++) {
        g_icmp_pkt[8 + i] = (uint8_t)('a' + (i % 26));
    }

    uint16_t check = checksum_finish(checksum_accum(g_icmp_pkt, (uint32_t)total, 0));
    g_icmp_pkt[2] = (uint8_t)(check >> 8);
    g_icmp_pkt[3] = (uint8_t)(check & 0xFFu);

    g_ping_waiting = 1;
    g_ping_start = net_now_ms();

    if (!ip_send(ip, IP_PROTO_ICMP, g_icmp_pkt, (uint16_t)total)) {
        g_ping_waiting = 0;
        return 0;
    }
    g_info.icmp_tx++;

    while (net_now_ms() - g_ping_start < timeout_ms) {
        net_poll();
        if (!g_ping_waiting) {
            if (rtt_ms) *rtt_ms = net_now_ms() - g_ping_start;
            return 1;
        }
        net_wait_slice();
    }

    g_ping_waiting = 0;
    return 0;
}

/* ============================================================
 * UDP 与 DNS
 * ============================================================ */

static uint16_t g_dns_local_port = 53001;
static uint16_t g_dns_txid = 0;
static int      g_dns_waiting = 0;
static int      g_dns_ok = 0;
static uint32_t g_dns_result = 0;

/* DNS 诊断与 CNAME 跟随：
 *   g_dns_cname  最近一次响应里的 CNAME 目标名（空表示没有）；
 *   g_dns_rcode  响应码；g_dns_ancount 答案数；g_dns_first_type 首答案类型。
 * 这几个值只在失败时用于串口定位，不参与正常解析。 */
static char     g_dns_cname[128];
static int      g_dns_rcode = 0;
static int      g_dns_ancount = 0;
static int      g_dns_first_type = 0;

/* DNS 结果缓存（60 秒）。同域多资源请求复用解析结果，
 * 避免每个脚本/图片都付一次 DNS 往返。 */
struct DnsCacheEntry {
    char     host[96];
    uint32_t ip;
    uint32_t stamp;
};
#define DNS_CACHE_N 12
static struct DnsCacheEntry g_dns_cache[DNS_CACHE_N];
static int g_dns_cache_n = 0;

static void dns_cache_store(const char *host, uint32_t ip) {
    if (!host || !host[0] || ip == 0) return;

    int slot = -1;
    for (int i = 0; i < g_dns_cache_n; i++) {
        int same = 1;
        for (int k = 0; ; k++) {
            if (host[k] != g_dns_cache[i].host[k]) { same = 0; break; }
            if (host[k] == '\0') break;
            if (k >= (int)sizeof(g_dns_cache[i].host) - 1) { same = 0; break; }
        }
        if (same) { slot = i; break; }
    }
    if (slot < 0) {
        if (g_dns_cache_n < DNS_CACHE_N) {
            slot = g_dns_cache_n++;
        } else {
            /* 满了淘汰最旧的一条 */
            slot = 0;
            for (int i = 1; i < DNS_CACHE_N; i++) {
                if (g_dns_cache[i].stamp < g_dns_cache[slot].stamp) slot = i;
            }
        }
    }

    int k = 0;
    while (host[k] && k < (int)sizeof(g_dns_cache[slot].host) - 1) {
        g_dns_cache[slot].host[k] = host[k];
        k++;
    }
    g_dns_cache[slot].host[k] = '\0';
    g_dns_cache[slot].ip = ip;
    g_dns_cache[slot].stamp = net_now_ms();
}

static int udp_send(uint32_t dst_ip, uint16_t sport, uint16_t dport,
                    const uint8_t *data, uint16_t len) {
    if ((uint32_t)(sizeof(struct UdpHeader) + len) > sizeof(g_udp_pkt)) return 0;

    struct UdpHeader *udp = (struct UdpHeader *)g_udp_pkt;
    udp->sport = net_htons16(sport);
    udp->dport = net_htons16(dport);
    udp->length = net_htons16((uint16_t)(sizeof(struct UdpHeader) + len));
    udp->checksum = 0;

    net_memcpy(g_udp_pkt + sizeof(struct UdpHeader), data, len);

    uint16_t check = transport_checksum(g_info.ip, dst_ip, IP_PROTO_UDP,
                                        g_udp_pkt,
                                        (uint16_t)(sizeof(struct UdpHeader) + len));
    if (check == 0) check = 0xFFFFu;   /* UDP 校验和 0 表示"未计算"，必须避免 */
    udp->checksum = net_htons16(check);

    g_info.udp_tx++;
    return ip_send(dst_ip, IP_PROTO_UDP, g_udp_pkt,
                   (uint16_t)(sizeof(struct UdpHeader) + len));
}

static int dns_build_query(const char *host, uint8_t *buf, uint16_t cap,
                           uint16_t *out_len, uint16_t id) {
    if (cap < 17 || host == 0 || *host == '\0') return 0;

    buf[0] = (uint8_t)(id >> 8);
    buf[1] = (uint8_t)(id & 0xFFu);
    buf[2] = 0x01;      /* RD = 1 */
    buf[3] = 0x00;
    buf[4] = 0x00; buf[5] = 0x01;   /* QDCOUNT = 1 */
    buf[6] = 0x00; buf[7] = 0x00;   /* ANCOUNT = 0 */
    buf[8] = 0x00; buf[9] = 0x00;   /* NSCOUNT = 0 */
    buf[10] = 0x00; buf[11] = 0x00; /* ARCOUNT = 0 */

    uint32_t off = 12;
    const char *p = host;

    while (*p) {
        if (*p == '.') {
            p++;
            continue;
        }
        const char *label = p;
        uint32_t label_len = 0;
        while (*p && *p != '.') {
            p++;
            label_len++;
        }
        if (label_len == 0 || label_len > 63u) return 0;
        if (off + 1u + label_len + 5u > cap) return 0;

        buf[off++] = (uint8_t)label_len;
        for (uint32_t i = 0; i < label_len; i++) {
            buf[off++] = (uint8_t)label[i];
        }
    }

    if (off + 5u > cap) return 0;
    buf[off++] = 0x00;              /* 名字结束 */
    buf[off++] = 0x00; buf[off++] = 0x01;   /* QTYPE = A */
    buf[off++] = 0x00; buf[off++] = 0x01;   /* QCLASS = IN */

    *out_len = (uint16_t)off;
    return 1;
}

static int dns_skip_name(const uint8_t *buf, uint32_t len, uint32_t *off) {
    while (*off < len) {
        uint8_t c = buf[*off];
        if (c == 0) {
            (*off)++;
            return 1;
        }
        if ((c & 0xC0u) == 0xC0u) {
            if (*off + 2u > len) return 0;
            *off += 2u;
            return 1;
        }
        if ((c & 0xC0u) != 0) return 0;
        *off += (uint32_t)c + 1u;
    }
    return 0;
}

/* 把 DNS 报文里的域名解析成点分字符串。
 * DNS 名字支持压缩指针（0xC0），CNAME 的 rdata 通常就是指向报文前面
 * 某个名字的压缩指针，必须正确跟随，否则 CNAME 链会断掉。 */
static int dns_read_name(const uint8_t *buf, uint32_t len, uint32_t off,
                         char *out, int cap) {
    int o = 0;
    int jumps = 0;

    if (!out || cap < 2) return 0;
    out[0] = '\0';

    for (;;) {
        if (off >= len) return 0;
        uint8_t c = buf[off];

        if (c == 0) break;

        if ((c & 0xC0u) == 0xC0u) {
            if (off + 1u >= len) return 0;
            uint32_t ptr = (uint32_t)(((uint32_t)(c & 0x3Fu) << 8) | buf[off + 1u]);
            if (++jumps > 8) return 0;
            off = ptr;
            continue;
        }
        if ((c & 0xC0u) != 0) return 0;

        uint32_t l = c;
        if (off + 1u + l > len) return 0;
        if (o > 0 && o < cap - 1) out[o++] = '.';
        for (uint32_t i = 0; i < l; i++) {
            if (o < cap - 1) out[o++] = (char)buf[off + 1u + i];
        }
        off += 1u + l;
    }

    out[o] = '\0';
    return o > 0;
}

static int dns_parse_reply(const uint8_t *buf, uint32_t len, uint16_t expect_id,
                           uint32_t *ip_out) {
    if (len < 12) return 0;
    uint16_t id = (uint16_t)(((uint16_t)buf[0] << 8) | buf[1]);
    if (id != expect_id) return 0;

    uint16_t flags = (uint16_t)(((uint16_t)buf[2] << 8) | buf[3]);
    if ((flags & 0x8000u) == 0) return 0;          /* 不是响应 */

    g_dns_rcode = (int)(flags & 0x000Fu);
    if (g_dns_rcode != 0) return 0;                /* RCODE != NoError */

    uint16_t qdcount = (uint16_t)(((uint16_t)buf[4] << 8) | buf[5]);
    uint16_t ancount = (uint16_t)(((uint16_t)buf[6] << 8) | buf[7]);
    g_dns_ancount = (int)ancount;

    uint32_t off = 12;
    for (uint16_t i = 0; i < qdcount; i++) {
        if (!dns_skip_name(buf, len, &off)) return 0;
        if (off + 4u > len) return 0;
        off += 4u;   /* QTYPE + QCLASS */
    }

    for (uint16_t i = 0; i < ancount; i++) {
        if (!dns_skip_name(buf, len, &off)) return 0;
        if (off + 10u > len) return 0;

        uint16_t type = (uint16_t)(((uint16_t)buf[off] << 8) | buf[off + 1]);
        uint16_t klass = (uint16_t)(((uint16_t)buf[off + 2] << 8) | buf[off + 3]);
        uint16_t rdlen = (uint16_t)(((uint16_t)buf[off + 8] << 8) | buf[off + 9]);
        off += 10u;

        if (off + rdlen > len) return 0;

        if (i == 0) g_dns_first_type = (int)type;

        if (type == 1u && klass == 1u && rdlen == 4u) {
            *ip_out = ((uint32_t)buf[off] << 24) |
                      ((uint32_t)buf[off + 1] << 16) |
                      ((uint32_t)buf[off + 2] << 8) |
                      (uint32_t)buf[off + 3];
            return 1;
        }

        /* CNAME：记下目标名。Cloudflare Pages 这类站点经常只回 CNAME，
         * 必须由调用方用目标名再查一次 A 记录才能拿到地址。 */
        if (type == 5u && klass == 1u && rdlen > 0 && g_dns_cname[0] == '\0') {
            char nm[128];
            if (dns_read_name(buf, len, off, nm, (int)sizeof(nm))) {
                int k = 0;
                while (nm[k] && k < (int)sizeof(g_dns_cname) - 1) {
                    g_dns_cname[k] = nm[k];
                    k++;
                }
                g_dns_cname[k] = '\0';
            }
        }

        off += rdlen;
    }
    return 0;
}

static void udp_handle(const uint8_t *pkt, uint16_t len, uint32_t src_ip) {
    if (len < (uint16_t)sizeof(struct UdpHeader)) return;

    const struct UdpHeader *udp = (const struct UdpHeader *)pkt;
    uint16_t sport = net_ntohs16(udp->sport);
    uint16_t dport = net_ntohs16(udp->dport);
    uint16_t ulen = net_ntohs16(udp->length);

    if (ulen < (uint16_t)sizeof(struct UdpHeader) || ulen > len) return;

    /* UDP 校验和可选：0 表示发送方未计算。非 0 时必须校验通过，
     * 否则 DNS 响应可能被中间链路破坏而解析出错误地址。 */
    if (net_ntohs16(udp->checksum) != 0) {
        if (transport_checksum(src_ip, g_info.ip, IP_PROTO_UDP, pkt, ulen) != 0) {
            g_info.rx_errors++;
            return;
        }
    }

    g_info.udp_rx++;

    if (dport == g_dns_local_port && sport == 53u && src_ip == g_info.dns) {
        uint16_t copy = ulen - (uint16_t)sizeof(struct UdpHeader);
        if (copy > sizeof(g_dns_reply)) copy = sizeof(g_dns_reply);
        net_memcpy(g_dns_reply, pkt + sizeof(struct UdpHeader), copy);

        uint32_t resolved = 0;
        if (dns_parse_reply(g_dns_reply, copy, g_dns_txid, &resolved)) {
            g_dns_result = resolved;
            g_dns_ok = 1;
            g_dns_waiting = 0;
        }
    }

    /* SNTP 响应：只认正在等待的那个服务器地址与临时端口，
     * 避免其他 UDP 流量被误当作授时结果。 */
    if (g_ntp_phase == NTP_PHASE_RUNNING && g_ntp_local_port != 0 &&
        dport == g_ntp_local_port && sport == 123u && src_ip == g_ntp_src_ip) {
        uint16_t copy = ulen - (uint16_t)sizeof(struct UdpHeader);
        if (copy > sizeof(g_ntp_reply)) copy = sizeof(g_ntp_reply);
        net_memcpy(g_ntp_reply, pkt + sizeof(struct UdpHeader), copy);
        g_ntp_reply_ok = 1;
    }
}

int net_dns_resolve(const char *host, uint32_t *ip_out, uint32_t timeout_ms) {
    uint32_t literal = 0;
    if (net_parse_ipv4(host, &literal)) {
        *ip_out = literal;
        return 1;
    }

    if (net_init() != 0) return 0;
    if (g_info.dns == 0) return 0;

    /* DNS 结果缓存：一页要拉主文档、样式表、十几个脚本和几十张图，
     * 全部同域。没有缓存时每个请求都要重做一次 DNS 往返，
     * 这是"页面加载很慢"的主要来源之一。 */
    {
        uint32_t now = net_now_ms();
        for (int i = 0; i < g_dns_cache_n; i++) {
            if (g_dns_cache[i].ip != 0 &&
                (uint32_t)(now - g_dns_cache[i].stamp) < 60000u) {
                int same = 1;
                for (int k = 0; ; k++) {
                    if (host[k] != g_dns_cache[i].host[k]) { same = 0; break; }
                    if (host[k] == '\0') break;
                    if (k >= (int)sizeof(g_dns_cache[i].host) - 1) { same = 0; break; }
                }
                if (same) {
                    *ip_out = g_dns_cache[i].ip;
                    return 1;
                }
            }
        }
    }

    /* 协议栈下沉：UDP/DNS 由 netd 处理，内核不再解析 UDP 帧。 */
    if (g_offload_on) return net_service_dns(host, ip_out, timeout_ms);

    char cur[128];
    {
        int k = 0;
        while (host[k] && k < (int)sizeof(cur) - 1) {
            cur[k] = host[k];
            k++;
        }
        cur[k] = '\0';
    }

    /* CNAME 链最多跟随 4 层：ruanftrix.cn 这种站点常出现
     * www -> xxx.pages.dev -> （边缘）A 记录的多级跳转。 */
    for (int pass = 0; pass < 4; pass++) {
        g_dns_cname[0] = '\0';
        g_dns_rcode = 0;
        g_dns_ancount = 0;
        g_dns_first_type = 0;

        /* 第一轮用完整预算，后续轮次减半，避免 CNAME 链把总耗时拉长 */
        uint32_t budget = (pass == 0) ? timeout_ms : (timeout_ms / 2u);
        if (budget < 1500u) budget = 1500u;

        /* 每轮拆成 3 次重试，避免一次丢包让调用者等满整个预算 */
        uint32_t per_try = budget / 3u;
        if (per_try < 1000u) per_try = 1000u;

        int got = 0;
        for (int attempt = 0; attempt < 3 && !got; attempt++) {
            uint16_t id = (uint16_t)(net_rdtsc() ^
                                     (uint64_t)(attempt * 7919 + pass * 104729));
            uint16_t qlen = 0;
            if (!dns_build_query(cur, g_dns_query,
                                 (uint16_t)sizeof(g_dns_query), &qlen, id)) {
                return 0;
            }

            g_dns_local_port = (uint16_t)(53000u + (net_rdtsc() & 0x3FFu));
            g_dns_txid = id;
            g_dns_ok = 0;
            g_dns_waiting = 1;

            if (!udp_send(g_info.dns, g_dns_local_port, 53, g_dns_query, qlen)) {
                g_dns_waiting = 0;
                continue;
            }

            uint32_t start = net_now_ms();
            while (net_now_ms() - start < per_try) {
                net_poll();
                if (!g_dns_waiting) break;
                if (net_http_job_should_cancel()) {
                    g_dns_waiting = 0;
                    return 0;
                }
                net_wait_slice();
            }
            g_dns_waiting = 0;

            if (g_dns_ok) {
                *ip_out = g_dns_result;
                got = 1;
            }
        }

        if (got) {
            dns_cache_store(host, *ip_out);
            return 1;
        }

        if (g_dns_cname[0]) {
            printk("[DNS] cname %s -> %s\n", cur, g_dns_cname);
            int k = 0;
            while (g_dns_cname[k] && k < (int)sizeof(cur) - 1) {
                cur[k] = g_dns_cname[k];
                k++;
            }
            cur[k] = '\0';
            continue;
        }

        printk("[DNS] fail %s rcode=%d an=%d t0=%d\n",
               cur, g_dns_rcode, g_dns_ancount, g_dns_first_type);
        return 0;
    }

    printk("[DNS] cname too deep %s\n", host);
    return 0;
}

/* ============================================================
 * TCP 客户端
 * ============================================================ */

#define NET_TCP_RX_RING   (64u * 1024u)
#define NET_TCP_TX_MAX    8192u
#define NET_TCP_MSS       1460u
#define NET_TCP_WINDOW    32768u
#define NET_POLL_BUDGET   16u

enum {
    TCP_STATE_CLOSED = 0,
    TCP_STATE_SYN_SENT,
    TCP_STATE_ESTABLISHED,
    TCP_STATE_FIN_WAIT,
    TCP_STATE_CLOSE_WAIT
};

struct TcpConn {
    int      state;
    uint32_t remote_ip;
    uint16_t local_port;
    uint16_t remote_port;
    uint32_t iss;
    uint32_t snd_una;
    uint32_t snd_nxt;
    uint32_t rcv_nxt;
    int      peer_closed;
    int      failed;
};

static struct TcpConn g_tcp;
static uint8_t  g_tcp_rx_ring[NET_TCP_RX_RING];
static uint32_t g_tcp_rx_head = 0;
static uint32_t g_tcp_rx_tail = 0;
static uint32_t g_tcp_rx_count = 0;
static uint8_t  g_tcp_tx_buf[NET_TCP_TX_MAX];
static uint16_t g_tcp_local_port_next = 49152;

static uint32_t tcp_ring_free(void) {
    return NET_TCP_RX_RING - g_tcp_rx_count;
}

static void tcp_ring_push(const uint8_t *data, uint32_t len) {
    uint32_t first = NET_TCP_RX_RING - g_tcp_rx_tail;
    if (first > len) first = len;
    net_memcpy(g_tcp_rx_ring + g_tcp_rx_tail, data, first);
    if (len > first) {
        net_memcpy(g_tcp_rx_ring, data + first, len - first);
    }
    g_tcp_rx_tail = (g_tcp_rx_tail + len) % NET_TCP_RX_RING;
    g_tcp_rx_count += len;
}

static uint32_t tcp_ring_pop(void *dst, uint32_t cap) {
    uint32_t take = (g_tcp_rx_count < cap) ? g_tcp_rx_count : cap;
    if (take == 0) return 0;

    uint32_t first = NET_TCP_RX_RING - g_tcp_rx_head;
    if (first > take) first = take;
    net_memcpy(dst, g_tcp_rx_ring + g_tcp_rx_head, first);
    if (take > first) {
        net_memcpy((uint8_t *)dst + first, g_tcp_rx_ring, take - first);
    }
    g_tcp_rx_head = (g_tcp_rx_head + take) % NET_TCP_RX_RING;
    g_tcp_rx_count -= take;
    return take;
}

static uint16_t tcp_advertised_window(void) {
    uint32_t free_bytes = tcp_ring_free();
    if (free_bytes > NET_TCP_WINDOW) free_bytes = NET_TCP_WINDOW;
    return (uint16_t)free_bytes;
}

static int tcp_emit(uint32_t seq, uint8_t flags, const uint8_t *data, uint16_t len) {
    if (len > NET_TCP_MSS) return 0;

    struct TcpHeader *tcp = (struct TcpHeader *)g_tcp_pkt;
    net_memzero(tcp, sizeof(struct TcpHeader));

    tcp->sport = net_htons16(g_tcp.local_port);
    tcp->dport = net_htons16(g_tcp.remote_port);
    tcp->seq = net_htonl32(seq);
    tcp->ack = (flags & TCP_ACK) ? net_htonl32(g_tcp.rcv_nxt) : 0;
    tcp->data_off = (uint8_t)(5u << 4);
    tcp->flags = flags;
    tcp->window = net_htons16(tcp_advertised_window());
    tcp->checksum = 0;
    tcp->urgent = 0;

    if (len != 0) {
        net_memcpy(g_tcp_pkt + sizeof(struct TcpHeader), data, len);
    }

    uint16_t check = transport_checksum(g_info.ip, g_tcp.remote_ip, IP_PROTO_TCP,
                                        g_tcp_pkt,
                                        (uint16_t)(sizeof(struct TcpHeader) + len));
    tcp->checksum = net_htons16(check);

    g_info.tcp_tx++;
    return ip_send(g_tcp.remote_ip, IP_PROTO_TCP, g_tcp_pkt,
                   (uint16_t)(sizeof(struct TcpHeader) + len));
}

static uint16_t tcp_alloc_port(void) {
    uint16_t port = g_tcp_local_port_next++;
    if (g_tcp_local_port_next < 49152u) g_tcp_local_port_next = 49152u;
    return port;
}

int net_tcp_connect(uint32_t ip, uint16_t port, uint32_t timeout_ms) {
    if (net_init() != 0) return -1;

    net_memzero(&g_tcp, (uint32_t)sizeof(g_tcp));
    g_tcp_rx_head = 0;
    g_tcp_rx_tail = 0;
    g_tcp_rx_count = 0;

    g_tcp.remote_ip = ip;
    g_tcp.remote_port = port;
    g_tcp.local_port = tcp_alloc_port();
    g_tcp.iss = ((uint32_t)net_rdtsc() & 0x7FFFFFFFu) | 1u;
    g_tcp.snd_una = g_tcp.iss;
    g_tcp.snd_nxt = g_tcp.iss + 1u;
    g_tcp.rcv_nxt = 0;
    g_tcp.state = TCP_STATE_SYN_SENT;

    uint32_t per_try = timeout_ms / 3u;
    if (per_try < 1000u) per_try = 1000u;

    for (int attempt = 0; attempt < 3; attempt++) {
        if (!tcp_emit(g_tcp.iss, TCP_SYN, 0, 0)) {
            g_tcp.state = TCP_STATE_CLOSED;
            return -1;
        }

        uint32_t start = net_now_ms();
        while (net_now_ms() - start < per_try) {
            net_poll();
            if (g_tcp.state == TCP_STATE_ESTABLISHED) return 0;
            if (g_tcp.state == TCP_STATE_CLOSED) return -1;
            /* 用户换了地址：立刻放弃这次握手，别让旧请求占着单连接。 */
            if (net_http_job_should_cancel()) {
                g_tcp.state = TCP_STATE_CLOSED;
                return -1;
            }
            net_wait_slice();
        }
    }

    g_tcp.state = TCP_STATE_CLOSED;
    return -1;
}

int net_tcp_send(const void *data, uint32_t len, uint32_t timeout_ms) {
    if (g_tcp.state != TCP_STATE_ESTABLISHED && g_tcp.state != TCP_STATE_CLOSE_WAIT) {
        return -1;
    }
    if (len == 0) return 0;
    if (len > NET_TCP_TX_MAX) return -1;

    net_memcpy(g_tcp_tx_buf, data, len);

    uint32_t base = g_tcp.snd_nxt;
    uint32_t off = 0;

    while (off < len) {
        uint32_t chunk = len - off;
        if (chunk > NET_TCP_MSS) chunk = NET_TCP_MSS;
        if (!tcp_emit(base + off, TCP_ACK | TCP_PSH, g_tcp_tx_buf + off,
                      (uint16_t)chunk)) {
            return -1;
        }
        off += chunk;
        g_tcp.snd_nxt = base + off;
    }

    uint32_t start = net_now_ms();
    int retries = 0;

    while (g_tcp.snd_una < g_tcp.snd_nxt) {
        net_poll();

        if (g_tcp.state == TCP_STATE_CLOSED || g_tcp.failed) return -1;
        if (net_http_job_should_cancel()) return -1;

        if (g_tcp.snd_una >= g_tcp.snd_nxt) break;
        if (net_now_ms() - start >= timeout_ms) {
            if (++retries > 4) return -1;

            uint32_t acked = g_tcp.snd_una - base;
            if (acked > len) acked = len;
            off = acked;
            g_tcp.snd_nxt = g_tcp.snd_una;

            while (off < len) {
                uint32_t chunk = len - off;
                if (chunk > NET_TCP_MSS) chunk = NET_TCP_MSS;
                if (!tcp_emit(base + off, TCP_ACK | TCP_PSH, g_tcp_tx_buf + off,
                              (uint16_t)chunk)) {
                    return -1;
                }
                off += chunk;
                g_tcp.snd_nxt = base + off;
            }

            start = net_now_ms();
        }

        net_wait_slice();
    }

    return (int)len;
}

int net_tcp_recv(void *buf, uint32_t buflen, uint32_t timeout_ms) {
    if (buflen == 0) return 0;

    uint32_t start = net_now_ms();

    for (;;) {
        if (g_tcp_rx_count > 0) {
            return (int)tcp_ring_pop(buf, buflen);
        }
        if (g_tcp.peer_closed || g_tcp.state == TCP_STATE_CLOSED) return 0;
        if (net_now_ms() - start >= timeout_ms) return -1;
        /* TLS 的每一次记录读取最终都落到这里，取消位在接收侧检查
         * 就能让正在握手的 HTTPS 请求在毫秒级内退出。 */
        if (net_http_job_should_cancel()) return -1;

        net_poll();
        net_wait_slice();
    }
}

void net_tcp_close(void) {
    if (g_tcp.state == TCP_STATE_ESTABLISHED ||
        g_tcp.state == TCP_STATE_CLOSE_WAIT) {
        if (tcp_emit(g_tcp.snd_nxt, (uint8_t)(TCP_FIN | TCP_ACK), 0, 0)) {
            g_tcp.snd_nxt++;
            g_tcp.state = TCP_STATE_FIN_WAIT;

            uint32_t start = net_now_ms();
            while (net_now_ms() - start < 300u) {
                net_poll();
                if (g_tcp.snd_una >= g_tcp.snd_nxt) break;
                net_wait_slice();
            }
        }
    } else if (g_tcp.state == TCP_STATE_SYN_SENT) {
        tcp_emit(g_tcp.snd_nxt, (uint8_t)(TCP_RST | TCP_ACK), 0, 0);
    }

    g_tcp.state = TCP_STATE_CLOSED;
}

static void tcp_handle(const uint8_t *pkt, uint16_t len, uint32_t src_ip) {
    if (len < (uint16_t)sizeof(struct TcpHeader)) return;
    if (g_tcp.state == TCP_STATE_CLOSED) return;

    const struct TcpHeader *tcp = (const struct TcpHeader *)pkt;

    uint16_t sport = net_ntohs16(tcp->sport);
    uint16_t dport = net_ntohs16(tcp->dport);

    if (src_ip != g_tcp.remote_ip) return;
    if (sport != g_tcp.remote_port) return;
    if (dport != g_tcp.local_port) return;

    uint32_t hdr_len = (uint32_t)(tcp->data_off >> 4) * 4u;
    if (hdr_len < 20u || hdr_len > len) return;

    uint16_t check = transport_checksum(src_ip, g_info.ip, IP_PROTO_TCP, pkt, len);
    if (check != 0) return;

    uint8_t flags = tcp->flags;
    uint32_t seq = net_ntohl32(tcp->seq);
    uint32_t ack = net_ntohl32(tcp->ack);
    uint32_t dlen = (uint32_t)len - hdr_len;

    g_info.tcp_rx++;

    if (flags & TCP_RST) {
        g_tcp.failed = 1;
        g_tcp.state = TCP_STATE_CLOSED;
        return;
    }

    if (g_tcp.state == TCP_STATE_SYN_SENT) {
        if ((flags & (TCP_SYN | TCP_ACK)) == (TCP_SYN | TCP_ACK) &&
            ack == g_tcp.iss + 1u) {
            g_tcp.rcv_nxt = seq + 1u;
            g_tcp.snd_una = ack;
            g_tcp.state = TCP_STATE_ESTABLISHED;
            tcp_emit(g_tcp.snd_nxt, TCP_ACK, 0, 0);
        }
        return;
    }

    if (flags & TCP_SYN) {
        /* 已建立连接上出现 SYN 属于异常，回 ACK 让对端收敛 */
        tcp_emit(g_tcp.snd_nxt, TCP_ACK, 0, 0);
        return;
    }

    if (flags & TCP_ACK) {
        if (ack > g_tcp.snd_una && ack <= g_tcp.snd_nxt) {
            g_tcp.snd_una = ack;
        }
    }

    int need_ack = 0;

    if (dlen > 0) {
        if (seq == g_tcp.rcv_nxt) {
            if (tcp_ring_free() >= dlen) {
                tcp_ring_push(pkt + hdr_len, dlen);
                g_tcp.rcv_nxt += dlen;
            }
            /* 窗口不足时丢弃该段，不推进 rcv_nxt，靠对端超时重传恢复 */
        }
        need_ack = 1;
    }

    if (flags & TCP_FIN) {
        if (seq + dlen == g_tcp.rcv_nxt) {
            g_tcp.rcv_nxt += 1u;
            g_tcp.peer_closed = 1;
            if (g_tcp.state == TCP_STATE_ESTABLISHED) {
                g_tcp.state = TCP_STATE_CLOSE_WAIT;
            }
        }
        need_ack = 1;
    }

    if (need_ack) {
        tcp_emit(g_tcp.snd_nxt, TCP_ACK, 0, 0);
    }
}

/* ============================================================
 * IPv4 接收与以太网接收
 * ============================================================ */

static void ip_handle(const uint8_t *pkt, uint32_t len) {
    if (len < 20u) return;

    const struct IpHeader *ip = (const struct IpHeader *)pkt;

    if ((ip->ver_ihl >> 4) != 4) return;
    uint32_t ihl = (uint32_t)(ip->ver_ihl & 0x0Fu) * 4u;
    if (ihl < 20u || ihl > len) return;

    uint16_t total = net_ntohs16(ip->total_len);
    if (total < ihl || total > len) return;

    /* 不实现分片重组：带偏移的分片直接丢弃。TCP 的 MSS 协商保证
     * 正常 HTTP 流量不会被 IP 分片。 */
    if (net_ntohs16(ip->frag_off) & 0x3FFFu) return;

    if (checksum_finish(checksum_accum(pkt, ihl, 0)) != 0) {
        g_info.rx_errors++;
        return;
    }

    uint32_t src = net_ntohl32(ip->src);
    uint32_t dst = net_ntohl32(ip->dst);
    if (dst != g_info.ip) return;

    const uint8_t *payload = pkt + ihl;
    uint16_t plen = (uint16_t)(total - ihl);

    g_info.ip_rx++;

    switch (ip->protocol) {
        case IP_PROTO_ICMP:
            icmp_handle(payload, plen, src);
            break;
        case IP_PROTO_UDP:
            udp_handle(payload, plen, src);
            break;
        case IP_PROTO_TCP:
            tcp_handle(payload, plen, src);
            break;
        default:
            break;
    }
}

static void net_handle_frame(const uint8_t *frame, uint32_t len) {
    if (len < sizeof(struct EthHeader)) return;

    const struct EthHeader *eth = (const struct EthHeader *)frame;
    uint16_t type = net_ntohs16(eth->type);
    const uint8_t *payload = frame + sizeof(struct EthHeader);
    uint32_t plen = len - (uint32_t)sizeof(struct EthHeader);

    if (type == ETH_TYPE_ARP) {
        /* ARP 双份：内核 TCP 客户端需要一份填充 ARP 表，
         * netd 也需要一份给自己发起的 ICMP/UDP 解析地址。 */
        arp_handle(payload, plen);
        if (g_offload_on) net_off_push(frame, len);
        return;
    }

    if (type == ETH_TYPE_IPV4) {
        if (g_offload_on && plen >= 20u && (payload[0] >> 4) == 4u) {
            uint8_t proto = payload[9];
            if (proto == IP_PROTO_ICMP || proto == IP_PROTO_UDP) {
                /* 协议栈下沉后 UDP 由 netd 处理，但授时响应必须由内核
                 * 自己解析（netd 不提供 NTP 转发）。这里在送服务之前
                 * 让内核也看一眼，和 ARP 双份是同一思路；未在等授时时
                 * 不做额外解析，不影响 DNS 等既有流量。 */
                if (proto == IP_PROTO_UDP &&
                    g_ntp_phase == NTP_PHASE_RUNNING) {
                    ip_handle(payload, plen);
                }
                g_info.ip_rx++;
                net_off_push(frame, len);
                return;
            }
        }
        ip_handle(payload, plen);
    }
}

/* RX 环是单生产者单消费者的共享结构：一旦 HTTP 请求搬到后台任务，
 * 这里就会同时被"任务里的等待循环"和"进程服务循环 SYS_NET_RECV"调用。
 * 两个上下文同时推进 g_rx_cur 会让描述符状态错乱（同一帧被处理两次或
 * 直接丢帧），所以整段收包用自旋锁串行化。临界区内只做描述符搬运与
 * 帧分发，不阻塞、不睡眠，不会形成死锁。 */
static smp_lock_t g_net_poll_lock;

void net_poll(void) {
    if (g_flight_mode) return;
    if (!g_info.present) return;

    smp_spin_lock(&g_net_poll_lock);

    for (uint32_t budget = 0; budget < NET_POLL_BUDGET; budget++) {
        struct E1000RxDesc *desc = &g_rx_ring[g_rx_cur];
        __asm__ volatile ("" ::: "memory");
        if (!(desc->status & E1000_RXD_STAT_DD)) break;

        if (desc->status & E1000_RXD_STAT_EOP) {
            if (!(desc->errors)) {
                uint32_t len = desc->length;
                if (len > NET_BUF_SIZE) len = NET_BUF_SIZE;
                g_info.rx_packets++;
                g_info.rx_bytes += len;
                net_handle_frame(g_rx_buffers[g_rx_cur], len);
            } else {
                g_info.rx_errors++;
            }
        }

        desc->status = 0;
        e1000_write(E1000_RDT, g_rx_cur);
        g_rx_cur = (g_rx_cur + 1u) % NET_RX_COUNT;
    }

    smp_spin_unlock(&g_net_poll_lock);
}

/* ============================================================
 * HTTP GET（GUI 浏览器使用）
 * ------------------------------------------------------------
 * 约束：
 *   1. 支持 http:// 与 https://（TLS 由 tls.c 提供）；
 *   2. 自动跟随 3xx（含 308）最多 HTTP_MAX_HOPS 跳，Location 支持
 *      绝对地址、协议相对、绝对路径、相对路径四种形式；
 *   3. 用 HTTP/1.0 请求，但反代仍可能回 chunked，正文会就地解码；
 *   4. 只把响应体拷进调用方缓冲，头部在缓冲内就地前移覆盖。
 * 返回响应体长度；负值见 NET_HTTP_ERR_*。
 * ============================================================ */

static int http_parse_url(const char *url, char *host, int host_cap,
                          uint16_t *port, char *path, int path_cap,
                          int *is_tls) {
    if (!url || !host || !port || !path || !is_tls) return 0;
    if (host_cap < 4 || path_cap < 4) return 0;

    const char *p = url;
    uint16_t def_port = 80;

    if (p[0] == 'h' && p[1] == 't' && p[2] == 't' && p[3] == 'p' &&
        p[4] == ':' && p[5] == '/' && p[6] == '/') {
        p += 7;
        *is_tls = 0;
        def_port = 80;
    } else if (p[0] == 'h' && p[1] == 't' && p[2] == 't' && p[3] == 'p' &&
               p[4] == 's' && p[5] == ':' && p[6] == '/' && p[7] == '/') {
        p += 8;
        *is_tls = 1;
        def_port = 443;
    } else {
        return 0;
    }

    int hi = 0;
    while (*p && *p != ':' && *p != '/' && hi < host_cap - 1) {
        host[hi++] = *p++;
    }
    host[hi] = '\0';
    if (hi == 0) return 0;

    *port = def_port;
    if (*p == ':') {
        p++;
        uint32_t v = 0;
        int digits = 0;
        while (*p >= '0' && *p <= '9') {
            v = v * 10u + (uint32_t)(*p - '0');
            p++;
            digits++;
            if (v > 65535u) return 0;
        }
        if (digits == 0 || v == 0) return 0;
        *port = (uint16_t)v;
    }

    if (*p == '\0') {
        path[0] = '/';
        path[1] = '\0';
        return 1;
    }
    if (*p != '/') return 0;

    int pi = 0;
    while (*p && pi < path_cap - 1) path[pi++] = *p++;
    path[pi] = '\0';
    return 1;
}

static int http_append(char *buf, int cap, int *pos, const char *s) {
    while (*s) {
        if (*pos >= cap - 1) return 0;
        buf[(*pos)++] = *s++;
    }
    buf[*pos] = '\0';
    return 1;
}

/* ============================================================
 * 重定向与分块传输
 * ============================================================ */

#define HTTP_MAX_HOPS 5

static int http_copy(char *dst, int cap, const char *src) {
    int i = 0;
    while (src[i]) {
        if (i >= cap - 1) return 0;
        dst[i] = src[i];
        i++;
    }
    dst[i] = '\0';
    return 1;
}

/* 取头部字段值。只在行首匹配，避免 "X-Foo-Location" 这类误命中；
 * 名称大小写不敏感。找不到返回 0，并把 dst 清空。 */
static int http_hdr_value(const char *buf, int hdr_end, const char *name,
                          char *dst, int cap) {
    int nlen = 0;
    while (name[nlen]) nlen++;
    if (cap > 0) dst[0] = '\0';

    int i = 0;
    while (i < hdr_end) {
        int e = i;
        while (e < hdr_end && buf[e] != '\r' && buf[e] != '\n') e++;

        int k = 0;
        while (k < nlen && i + k < e) {
            char a = buf[i + k];
            char b = name[k];
            if (a >= 'A' && a <= 'Z') a = (char)(a - 'A' + 'a');
            if (b >= 'A' && b <= 'Z') b = (char)(b - 'A' + 'a');
            if (a != b) break;
            k++;
        }
        if (k == nlen && i + k < e && buf[i + k] == ':') {
            int j = i + k + 1;
            while (j < e && (buf[j] == ' ' || buf[j] == '\t')) j++;
            int o = 0;
            while (j < e && o < cap - 1) dst[o++] = buf[j++];
            dst[o] = '\0';
            return 1;
        }

        while (e < hdr_end && buf[e] != '\n') e++;
        i = e + 1;
    }
    return 0;
}

/* 就地解码 Transfer-Encoding: chunked，返回解码后长度。 */
static int http_dechunk(char *buf, int len) {
    int r = 0;
    int w = 0;

    while (r < len) {
        uint32_t n = 0;
        int digits = 0;
        for (;;) {
            if (r >= len) break;
            char c = buf[r];
            int v;
            if (c >= '0' && c <= '9') v = c - '0';
            else if (c >= 'a' && c <= 'f') v = c - 'a' + 10;
            else if (c >= 'A' && c <= 'F') v = c - 'A' + 10;
            else break;
            n = (n << 4) | (uint32_t)v;
            digits++;
            r++;
        }
        if (!digits) break;

        /* 跳过分块扩展，吃掉 CRLF */
        while (r < len && buf[r] != '\n') r++;
        if (r < len) r++;

        if (n == 0) break;              /* 末块 */
        if ((uint32_t)(len - r) < n) n = (uint32_t)(len - r);
        for (uint32_t i = 0; i < n; i++) buf[w++] = buf[r++];

        /* 数据块后面的 CRLF */
        while (r < len && (buf[r] == '\r' || buf[r] == '\n')) r++;
    }

    return w;
}

/* 把 Location 解析成可以再次请求的绝对 URL。支持绝对地址、
 * 协议相对（//host/path）、绝对路径、相对路径四种形式。 */
static int http_join(const char *cur, const char *loc, char *dst, int cap) {
    if (!loc[0]) return 0;

    if (loc[0] == 'h' && loc[1] == 't' && loc[2] == 't' && loc[3] == 'p' &&
        (loc[4] == ':' || (loc[4] == 's' && loc[5] == ':'))) {
        return http_copy(dst, cap, loc);
    }

    char host[96];
    char path[256];
    uint16_t port = 80;
    int is_tls = 0;
    if (!http_parse_url(cur, host, (int)sizeof(host), &port,
                        path, (int)sizeof(path), &is_tls)) {
        return 0;
    }

    char buf[512];
    int p = 0;
    buf[0] = '\0';
    if (!http_append(buf, (int)sizeof(buf), &p, is_tls ? "https://" : "http://")) return 0;
    if (!http_append(buf, (int)sizeof(buf), &p, host)) return 0;

    if (loc[0] == '/' && loc[1] == '/') {
        if (!http_append(buf, (int)sizeof(buf), &p, loc)) return 0;
        return http_copy(dst, cap, buf);
    }

    if (port != (is_tls ? 443u : 80u)) {
        char num[8];
        int n = 0;
        char tmp[8];
        uint16_t v = port;
        if (v == 0) tmp[n++] = '0';
        while (v > 0) {
            tmp[n++] = (char)('0' + (v % 10u));
            v /= 10u;
        }
        int k = 0;
        while (n > 0) num[k++] = tmp[--n];
        num[k] = '\0';
        if (!http_append(buf, (int)sizeof(buf), &p, ":")) return 0;
        if (!http_append(buf, (int)sizeof(buf), &p, num)) return 0;
    }

    if (loc[0] == '/') {
        if (!http_append(buf, (int)sizeof(buf), &p, loc)) return 0;
        return http_copy(dst, cap, buf);
    }

    /* 相对路径：沿用当前路径的目录部分 */
    int cut = 0;
    for (int i = 0; path[i]; i++) {
        if (path[i] == '/') cut = i + 1;
    }
    if (cut == 0) cut = 1;
    char dir[256];
    int d = 0;
    for (int i = 0; i < cut && d < (int)sizeof(dir) - 1; i++) dir[d++] = path[i];
    dir[d] = '\0';

    if (!http_append(buf, (int)sizeof(buf), &p, dir)) return 0;
    if (!http_append(buf, (int)sizeof(buf), &p, loc)) return 0;
    return http_copy(dst, cap, buf);
}

/* ============================================================
 * HTTP 客户端（GET / POST 共用一条实现）
 * ------------------------------------------------------------
 * 为什么抽成一条：SNS 客户端要 POST（注册设备、ack），浏览器只要
 * GET。两套实现意味着重定向、chunked、TLS 校验这些细节要维护两份，
 * 而它们恰恰是最容易只改一边的地方（改完 GET 好好的，POST 还在用
 * 老的头部解析）。
 *
 * body / ctype / auth 传 0 就是纯 GET，语义与旧的 net_http_get_ex
 * 完全一致。
 * ============================================================ */

static int http_client_ex(const char *method, const char *url,
                          const char *body, int req_body_len,
                          const char *ctype, const char *auth,
                          char *out, int cap, int *status_out,
                          char *ctype_out, int ctype_cap, int insecure) {
    if (!url || !out || cap < 2048) return NET_HTTP_ERR_CONNECT;
    if (status_out) *status_out = 0;
    if (ctype_out && ctype_cap > 0) ctype_out[0] = '\0';

    if (!method || !method[0]) method = "GET";
    if (req_body_len < 0) req_body_len = 0;
    if (!body) req_body_len = 0;

    char cur[512];
    if (!http_copy(cur, (int)sizeof(cur), url)) return NET_HTTP_ERR_CONNECT;

    for (int hop = 0; hop <= HTTP_MAX_HOPS; hop++) {

    if (net_http_job_should_cancel()) return NET_HTTP_ERR_CONNECT;

    char host[96];
    char path[256];
    uint16_t port = 80;
    int is_tls = 0;
    if (!http_parse_url(cur, host, (int)sizeof(host), &port,
                        path, (int)sizeof(path), &is_tls)) {
        return NET_HTTP_ERR_CONNECT;
    }

    if (!net_ready()) {
        printk("[HTTP] net not ready\n");
        return NET_HTTP_ERR_CONNECT;
    }

    printk("[HTTP] hop=%d host=%s port=%u tls=%d\n",
           hop, host, (unsigned)port, is_tls);

    uint32_t ip = 0;
    if (!net_dns_resolve(host, &ip, 6000u)) {
        printk("[HTTP] dns fail %s\n", host);
        return NET_HTTP_ERR_CONNECT;
    }
    printk("[HTTP] dns ok ip=%x\n", (unsigned)ip);

    if (is_tls) {
        int rc = tls_connect_addr(host, ip, port, insecure ? 0 : 1);
        if (rc == TLS_ERR_VERIFY) return NET_HTTP_ERR_TLS_VERIFY;
        if (rc != TLS_OK) {
            printk("[HTTP] tls fail rc=%d\n", rc);
            return NET_HTTP_ERR_TLS;
        }
    } else {
        if (net_tcp_connect(ip, port, 6000u) != 0) {
            printk("[HTTP] tcp fail\n");
            return NET_HTTP_ERR_CONNECT;
        }
    }

    char req[768];
    int rp = 0;
    req[0] = '\0';

    http_append(req, (int)sizeof(req), &rp, method);
    http_append(req, (int)sizeof(req), &rp, " ");
    http_append(req, (int)sizeof(req), &rp, path);
    http_append(req, (int)sizeof(req), &rp, " HTTP/1.0\r\nHost: ");
    http_append(req, (int)sizeof(req), &rp, host);
    http_append(req, (int)sizeof(req), &rp,
                "\r\nUser-Agent: SaylterOS/" SAYLTER_VERSION " (x86_64)\r\n"
                "Accept: text/html,application/xhtml+xml,text/plain,*/*\r\n");

    /* POST 头：认证与正文长度必须显式给。HTTP/1.0 下没有
     * Transfer-Encoding: chunked 的余地，服务器只按 Content-Length
     * 读正文，少这一行请求体会被整段丢掉。 */
    if (auth && auth[0]) {
        http_append(req, (int)sizeof(req), &rp, "Authorization: Bearer ");
        http_append(req, (int)sizeof(req), &rp, auth);
        http_append(req, (int)sizeof(req), &rp, "\r\n");
    }
    if (req_body_len > 0) {
        char num[16];
        int n = 0;
        uint32_t v = (uint32_t)req_body_len;
        char tmp[16];
        int tn = 0;
        if (v == 0) tmp[tn++] = '0';
        while (v > 0 && tn < (int)sizeof(tmp)) {
            tmp[tn++] = (char)('0' + v % 10u);
            v /= 10u;
        }
        while (tn > 0 && n < (int)sizeof(num) - 1) num[n++] = tmp[--tn];
        num[n] = '\0';

        if (ctype && ctype[0]) {
            http_append(req, (int)sizeof(req), &rp, "Content-Type: ");
            http_append(req, (int)sizeof(req), &rp, ctype);
            http_append(req, (int)sizeof(req), &rp, "\r\n");
        }
        http_append(req, (int)sizeof(req), &rp, "Content-Length: ");
        http_append(req, (int)sizeof(req), &rp, num);
        http_append(req, (int)sizeof(req), &rp, "\r\n");
    }
    http_append(req, (int)sizeof(req), &rp, "Connection: close\r\n\r\n");

    if (is_tls) {
        if (tls_write(req, (uint32_t)rp) != rp) {
            tls_close();
            return NET_HTTP_ERR_TLS;
        }
        if (req_body_len > 0) {
            if (tls_write((char *)body, (uint32_t)req_body_len) != req_body_len) {
                tls_close();
                return NET_HTTP_ERR_TLS;
            }
        }
    } else {
        if (net_tcp_send(req, (uint32_t)rp, 4000u) < 0) {
            net_tcp_close();
            return NET_HTTP_ERR_CONNECT;
        }
        if (req_body_len > 0) {
            if (net_tcp_send((char *)body, (uint32_t)req_body_len, 4000u) < 0) {
                net_tcp_close();
                return NET_HTTP_ERR_CONNECT;
            }
        }
    }

    int total = 0;
    int idle = 0;

    while (total < cap - 1) {
        int n;
        if (is_tls) {
            n = tls_read(out + total, (uint32_t)(cap - 1 - total));
        } else {
            n = net_tcp_recv(out + total, (uint32_t)(cap - 1 - total), 600u);
        }
        if (n > 0) {
            total += n;
            idle = 0;
            continue;
        }
        if (n == 0) break;
        idle++;
        if (idle >= 8) break;
    }

    if (is_tls) tls_close();
    else net_tcp_close();

    out[total] = '\0';

    if (total <= 0) return NET_HTTP_ERR_CONNECT;

    int hdr_end = -1;
    for (int i = 0; i + 3 < total; i++) {
        if (out[i] == '\r' && out[i + 1] == '\n' &&
            out[i + 2] == '\r' && out[i + 3] == '\n') {
            hdr_end = i + 4;
            break;
        }
    }
    if (hdr_end < 0) return NET_HTTP_ERR_HEADERS;

    int code = 0;
    {
        int sp = 0;
        while (sp + 3 < hdr_end &&
               !(out[sp] == 'H' && out[sp + 1] == 'T' &&
                 out[sp + 2] == 'T' && out[sp + 3] == 'P')) {
            sp++;
        }
        int q = sp;
        while (q < hdr_end && out[q] != ' ') q++;
        if (q + 3 < hdr_end &&
            out[q + 1] >= '0' && out[q + 1] <= '9' &&
            out[q + 2] >= '0' && out[q + 2] <= '9' &&
            out[q + 3] >= '0' && out[q + 3] <= '9') {
            code = (out[q + 1] - '0') * 100 +
                   (out[q + 2] - '0') * 10 +
                   (out[q + 3] - '0');
        }
    }

    /* 跟随 3xx：浏览器里 no-www -> www 这类跳转必须透明处理，
     * 否则调用方只能看到一个空响应体。 */
    if (code >= 300 && code < 400 && hop < HTTP_MAX_HOPS) {
        char loc[384];
        if (http_hdr_value(out, hdr_end, "Location", loc, (int)sizeof(loc)) &&
            loc[0]) {
            char next[512];
            if (http_join(cur, loc, next, (int)sizeof(next))) {
                printk("[HTTP] redirect %d -> %s\n", code, next);
                http_copy(cur, (int)sizeof(cur), next);
                continue;
            }
            printk("[HTTP] redirect %d but join failed loc=%s\n", code, loc);
        }
    }

    if (status_out) *status_out = code;

    if (ctype_out && ctype_cap > 0) {
        for (int i = 0; i + 12 < hdr_end; i++) {
            if ((out[i] == 'C' || out[i] == 'c') &&
                (out[i + 1] == 'o') && (out[i + 2] == 'n') &&
                (out[i + 3] == 't') && (out[i + 4] == 'e') &&
                (out[i + 5] == 'n') && (out[i + 6] == 't') &&
                out[i + 7] == '-' &&
                (out[i + 8] == 'T' || out[i + 8] == 't') &&
                out[i + 9] == 'y' && out[i + 10] == 'p' &&
                out[i + 11] == 'e') {
                int j = i + 12;
                if (j < hdr_end && out[j] == ':') j++;
                while (j < hdr_end && (out[j] == ' ' || out[j] == '\t')) j++;
                int k = 0;
                while (j < hdr_end && out[j] != '\r' && out[j] != '\n' &&
                       k < ctype_cap - 1) {
                    ctype_out[k++] = out[j++];
                }
                ctype_out[k] = '\0';
                break;
            }
        }
    }

    /* HTTP/1.0 请求也可能被反代强行回 chunked（Cloudflare 就是这样），
     * 不做解码的话页面正文会从十六进制块长度开始。
     * 注意必须在头部被正文覆盖之前取这个字段。 */
    int chunked = 0;
    {
        char te[48];
        if (http_hdr_value(out, hdr_end, "Transfer-Encoding", te, (int)sizeof(te))) {
            for (int i = 0; te[i]; i++) {
                if ((te[i] == 'c' || te[i] == 'C') &&
                    (te[i + 1] == 'h' || te[i + 1] == 'H')) {
                    chunked = 1;
                    break;
                }
            }
        }
    }

    int body_len = total - hdr_end;
    for (int i = 0; i < body_len; i++) out[i] = out[hdr_end + i];
    out[body_len] = '\0';

    if (chunked) {
        body_len = http_dechunk(out, body_len);
        out[body_len] = '\0';
    }

    return body_len;
    }

    return NET_HTTP_ERR_CONNECT;
}

int net_http_get_ex(const char *url, char *out, int cap, int *status_out,
                    char *ctype_out, int ctype_cap, int insecure) {
    return http_client_ex("GET", url, 0, 0, 0, 0,
                          out, cap, status_out, ctype_out, ctype_cap, insecure);
}

/* POST：SNS 客户端的注册与 ack 走这条。
 * auth 是 Bearer 后面的 token（不带 "Bearer " 前缀）；
 * body 为 JSON 文本，长度由调用方给出——这里不算 strlen，
 * 因为调用方可能传一个不以 NUL 结尾的缓冲。 */
int net_http_post(const char *url, const char *body, int body_len,
                  const char *ctype, const char *auth,
                  char *out, int cap, int *status_out, int insecure) {
    return http_client_ex("POST", url, body, body_len, ctype, auth,
                          out, cap, status_out, 0, 0, insecure);
}

int net_http_get_auth(const char *url, const char *auth,
                      char *out, int cap, int *status_out, int insecure) {
    return http_client_ex("GET", url, 0, 0, 0, auth,
                          out, cap, status_out, 0, 0, insecure);
}

int net_http_get(const char *url, char *out, int cap, int *status_out,
                 char *ctype_out, int ctype_cap) {
    return net_http_get_ex(url, out, cap, status_out, ctype_out, ctype_cap, 0);
}

/* ============================================================
 * HTTP Range GET（系统文件修复使用）
 * ------------------------------------------------------------
 * 与 net_http_get_ex 的区别：
 *   1. 请求带 Range: bytes=<off>-<end>，只接收这一段；
 *   2. 服务器必须返回 206；返回 200 表示它忽略了 Range，
 *      整个资源会从字节 0 开始发，直接报 NET_HTTP_ERR_RANGE；
 *   3. 从 Content-Range 解析资源总长度，供调用方做容量预检。
 * ============================================================ */

/* 把 u32 十进制追加到请求缓冲。 */
static int http_append_u32(char *buf, int cap, int *pos, uint32_t v) {
    char rev[12];
    int n = 0;
    if (v == 0) rev[n++] = '0';
    while (v > 0) {
        rev[n++] = (char)('0' + (v % 10u));
        v /= 10u;
    }
    char fwd[12];
    int k = 0;
    while (n > 0) fwd[k++] = rev[--n];
    fwd[k] = '\0';
    return http_append(buf, cap, pos, fwd);
}

/* 解析 "bytes <start>-<end>/<total>"。
 * 成功返回 1；total 可以是 '*'，此时 *total 为 0。 */
static int http_parse_content_range(const char *s, uint32_t *start,
                                    uint32_t *end, uint32_t *total) {
    if (!s || !start || !end || !total) return 0;
    while (*s == ' ' || *s == '\t') s++;
    if (!(s[0] == 'b' || s[0] == 'B')) return 0;
    while (*s && *s != ' ') s++;
    while (*s == ' ') s++;

    uint32_t a = 0, b = 0, t = 0;
    int digits = 0;
    while (*s >= '0' && *s <= '9') {
        a = a * 10u + (uint32_t)(*s - '0');
        s++;
        digits++;
    }
    if (digits == 0 || *s != '-') return 0;
    s++;
    digits = 0;
    while (*s >= '0' && *s <= '9') {
        b = b * 10u + (uint32_t)(*s - '0');
        s++;
        digits++;
    }
    if (digits == 0) return 0;
    if (*s == '/') {
        s++;
        while (*s >= '0' && *s <= '9') {
            t = t * 10u + (uint32_t)(*s - '0');
            s++;
        }
    }
    *start = a;
    *end = b;
    *total = t;
    return 1;
}

int net_http_get_range(const char *url, uint32_t offset, uint32_t len,
                       uint8_t *out, int cap, int *status_out,
                       uint32_t *total_out, int insecure) {
    if (!url || !out || len == 0) return NET_HTTP_ERR_CONNECT;
    if (cap < (int)len + 2048) return NET_HTTP_ERR_CONNECT;
    if (status_out) *status_out = 0;
    if (total_out) *total_out = 0;

    char cur[512];
    if (!http_copy(cur, (int)sizeof(cur), url)) return NET_HTTP_ERR_CONNECT;

    for (int hop = 0; hop <= HTTP_MAX_HOPS; hop++) {
        char host[96];
        char path[256];
        uint16_t port = 80;
        int is_tls = 0;
        if (!http_parse_url(cur, host, (int)sizeof(host), &port,
                            path, (int)sizeof(path), &is_tls)) {
            return NET_HTTP_ERR_CONNECT;
        }
        if (!net_ready()) return NET_HTTP_ERR_CONNECT;

        uint32_t ip = 0;
        if (!net_dns_resolve(host, &ip, 6000u)) return NET_HTTP_ERR_CONNECT;

        if (is_tls) {
            int rc = tls_connect_addr(host, ip, port, insecure ? 0 : 1);
            if (rc == TLS_ERR_VERIFY) return NET_HTTP_ERR_TLS_VERIFY;
            if (rc != TLS_OK) return NET_HTTP_ERR_TLS;
        } else {
            if (net_tcp_connect(ip, port, 6000u) != 0) {
                return NET_HTTP_ERR_CONNECT;
            }
        }

        char req[640];
        int rp = 0;
        req[0] = '\0';
        http_append(req, (int)sizeof(req), &rp, "GET ");
        http_append(req, (int)sizeof(req), &rp, path);
        http_append(req, (int)sizeof(req), &rp, " HTTP/1.0\r\nHost: ");
        http_append(req, (int)sizeof(req), &rp, host);
        http_append(req, (int)sizeof(req), &rp,
                    "\r\nUser-Agent: SaylterOS/" SAYLTER_VERSION " (x86_64)\r\n"
                    "Accept: */*\r\nRange: bytes=");
        http_append_u32(req, (int)sizeof(req), &rp, offset);
        http_append(req, (int)sizeof(req), &rp, "-");
        http_append_u32(req, (int)sizeof(req), &rp, offset + len - 1u);
        http_append(req, (int)sizeof(req), &rp,
                    "\r\nConnection: close\r\n\r\n");

        if (is_tls) {
            if (tls_write(req, (uint32_t)rp) != rp) {
                tls_close();
                return NET_HTTP_ERR_TLS;
            }
        } else {
            if (net_tcp_send(req, (uint32_t)rp, 4000u) < 0) {
                net_tcp_close();
                return NET_HTTP_ERR_CONNECT;
            }
        }

        int total = 0;
        int hdr_end = -1;
        int code = 0;
        int chunked = 0;
        uint32_t res_total = 0;
        int want = (int)len;
        int idle = 0;

        while (total < cap - 1) {
            int n;
            if (is_tls) {
                n = tls_read(out + total, (uint32_t)(cap - 1 - total));
            } else {
                n = net_tcp_recv(out + total, (uint32_t)(cap - 1 - total), 2000u);
            }

            if (n > 0) {
                int old = total;
                total += n;
                idle = 0;

                if (hdr_end < 0) {
                    int start = old - 3;
                    if (start < 0) start = 0;
                    for (int i = start; i + 3 < total; i++) {
                        if (out[i] == '\r' && out[i + 1] == '\n' &&
                            out[i + 2] == '\r' && out[i + 3] == '\n') {
                            hdr_end = i + 4;
                            break;
                        }
                    }
                }

                if (hdr_end > 0) {
                    int q = 0;
                    while (q + 3 < hdr_end &&
                           !(out[q] == 'H' && out[q + 1] == 'T' &&
                             out[q + 2] == 'T' && out[q + 3] == 'P')) {
                        q++;
                    }
                    while (q < hdr_end && out[q] != ' ') q++;
                    if (q + 3 < hdr_end &&
                        out[q + 1] >= '0' && out[q + 1] <= '9' &&
                        out[q + 2] >= '0' && out[q + 2] <= '9' &&
                        out[q + 3] >= '0' && out[q + 3] <= '9') {
                        code = (out[q + 1] - '0') * 100 +
                               (out[q + 2] - '0') * 10 +
                               (out[q + 3] - '0');
                    }

                    char cr[96];
                    if (http_hdr_value((const char *)out, hdr_end,
                                       "Content-Range", cr, (int)sizeof(cr)) &&
                        cr[0]) {
                        uint32_t cs = 0, ce = 0, ct = 0;
                        if (http_parse_content_range(cr, &cs, &ce, &ct)) {
                            res_total = ct;
                            if (ce >= cs) {
                                uint32_t span = ce - cs + 1u;
                                if (span < (uint32_t)want) want = (int)span;
                            }
                        }
                    }

                    char te[48];
                    if (http_hdr_value((const char *)out, hdr_end,
                                       "Transfer-Encoding", te,
                                       (int)sizeof(te))) {
                        for (int i = 0; te[i]; i++) {
                            if ((te[i] == 'c' || te[i] == 'C') &&
                                (te[i + 1] == 'h' || te[i + 1] == 'H')) {
                                chunked = 1;
                                break;
                            }
                        }
                    }
                }

                if (hdr_end > 0 && total - hdr_end >= want) break;
                continue;
            }

            if (n == 0) break;
            idle++;
            if (idle >= 5) break;
        }

        if (is_tls) tls_close();
        else net_tcp_close();

        if (total <= 0) return NET_HTTP_ERR_CONNECT;
        if (hdr_end < 0) return NET_HTTP_ERR_HEADERS;

        if (status_out) *status_out = code;

        if (code >= 300 && code < 400 && hop < HTTP_MAX_HOPS) {
            char loc[384];
            if (http_hdr_value((const char *)out, hdr_end, "Location", loc,
                               (int)sizeof(loc)) && loc[0]) {
                char next[512];
                if (http_join(cur, loc, next, (int)sizeof(next))) {
                    http_copy(cur, (int)sizeof(cur), next);
                    continue;
                }
            }
        }

        if (code == 200) return NET_HTTP_ERR_RANGE;
        if (code != 206) return NET_HTTP_ERR_HEADERS;

        int body = total - hdr_end;
        if (body > (int)len) body = (int)len;
        for (int i = 0; i < body; i++) out[i] = out[hdr_end + i];
        if (chunked) body = http_dechunk((char *)out, body);

        if (total_out) *total_out = res_total;
        return body;
    }

    return NET_HTTP_ERR_CONNECT;
}

/* ============================================================
 * 异步请求队列（主页面 / 外链脚本 / 图片共用）
 * ------------------------------------------------------------
 * 为什么必须是"任务 + 抢占"而不是"主循环里让出"：
 *   主循环与请求在同一调用栈上时，任何"协作让出"都只能把控制权
 *   交给别的任务，却无法回到主循环去读输入、重绘；而请求本身还在
 *   期待同一个栈帧继续跑，最终仍表现为界面冻住。把请求整体搬进
 *   独立任务后，PIT 抢占按时间片在两者之间切换，鼠标与窗口不再受
 *   请求进度影响。
 *
 * 为什么是队列而不是单请求：
 *   一个页面除了主文档，还要拉外链脚本与图片；网络栈只有一套
 *   TCP/TLS 全局状态，所以这些请求必须串行。这里用一个 8 槽 FIFO，
 *   由同一个后台任务逐个执行，GUI 侧按 ticket 轮询，谁都不会阻塞
 *   主循环。
 *
 * 取消语义：
 *   新导航调用 net_async_cancel_all()：排队中的请求直接作废，
 *   正在执行的那个在等待循环里看到取消位后立刻返回；连接始终由
 *   任务自己关闭，不会把 g_tcp 留在半开状态。
 * ============================================================ */

#define NET_ASYNC_URL_MAX 512
#define NET_ASYNC_QUEUE   8

struct NetAsyncReq {
    volatile int state;
    int kind;
    char url[NET_ASYNC_URL_MAX];
    uint32_t offset;
    uint32_t length;
    char *out;
    int cap;
    int insecure;
    /* POST 的请求体与 Bearer token。定长拷贝：异步任务运行时调用方
     * 早已返回，堆指针或栈指针都不能留。512 字节足够 SNS 的注册
     * 请求与 ack 列表（一次最多 ack 20 条 43 字符的 id）。 */
    char body[512];
    int  body_len;
    char auth[80];
    volatile int code;
    volatile int len;
    volatile uint32_t total;
};

static struct NetAsyncReq g_async_req[NET_ASYNC_QUEUE];
static volatile int g_async_owner = -1;      /* 正在执行的槽位，-1 空闲 */
static volatile int g_async_cancel;
static volatile int g_async_task_on;
static volatile int g_async_worker_tid = -1;

static void net_async_task(void);

int net_http_job_should_cancel(void) {
    if (g_async_worker_tid < 0) return 0;
    /* 只有正在执行请求的那个任务才认取消位：主循环里的
     * 其它同步网络调用（shell 的 curl/ping）不能被误杀。 */
    if (task_current_id() != g_async_worker_tid) return 0;
    if (__atomic_load_n(&g_async_owner, __ATOMIC_ACQUIRE) < 0) return 0;
    return __atomic_load_n(&g_async_cancel, __ATOMIC_ACQUIRE);
}

static int net_async_submit_ex(int kind, const char *url,
                               const char *body, int body_len,
                               const char *auth,
                               uint32_t offset, uint32_t length,
                               char *out, int cap, int insecure) {
    if (!url || !url[0] || !out || cap < 512) return -1;

    int slot = -1;
    for (int i = 0; i < NET_ASYNC_QUEUE; i++) {
        if (__atomic_load_n(&g_async_req[i].state, __ATOMIC_ACQUIRE) ==
            NET_ASYNC_FREE) {
            slot = i;
            break;
        }
    }
    if (slot < 0) return -1;

    struct NetAsyncReq *r = &g_async_req[slot];
    net_memzero(r->url, (uint32_t)sizeof(r->url));
    int i = 0;
    while (url[i] && i < (int)sizeof(r->url) - 1) {
        r->url[i] = url[i];
        i++;
    }
    r->kind = kind;
    r->offset = offset;
    r->length = length;
    r->out = out;
    r->cap = cap;
    r->insecure = insecure;
    r->body[0] = '\0';
    r->body_len = 0;
    r->auth[0] = '\0';

    /* 正文与 token 必须在置 PENDING 之前拷完：worker 任务一旦看到
     * PENDING 就可能立刻开工，谁先写谁后写没有保证。 */
    if (body && body_len > 0) {
        int n = body_len;
        if (n > (int)sizeof(r->body) - 1) n = (int)sizeof(r->body) - 1;
        for (int k = 0; k < n; k++) r->body[k] = body[k];
        r->body[n] = '\0';
        r->body_len = n;
    }
    if (auth && auth[0]) {
        int n = 0;
        while (auth[n] && n < (int)sizeof(r->auth) - 1) {
            r->auth[n] = auth[n];
            n++;
        }
        r->auth[n] = '\0';
    }
    __atomic_store_n(&r->code, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&r->len, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&r->total, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&r->state, NET_ASYNC_PENDING, __ATOMIC_RELEASE);

    if (!__atomic_load_n(&g_async_task_on, __ATOMIC_ACQUIRE)) {
        __atomic_store_n(&g_async_task_on, 1, __ATOMIC_RELEASE);
        int id = task_spawn("http", net_async_task, TASK_QUOTA_DEFAULT);
        if (id < 0) {
            __atomic_store_n(&g_async_task_on, 0, __ATOMIC_RELEASE);
            printk("[HTTP] task spawn failed (no free slot)\n");
            __atomic_store_n(&r->len, NET_HTTP_ERR_CONNECT, __ATOMIC_RELEASE);
            __atomic_store_n(&r->state, NET_ASYNC_FAILED, __ATOMIC_RELEASE);
            return slot;
        }
        printk("[HTTP] worker tid=%d start\n", id);
    }
    return slot;
}

int net_async_submit(int kind, const char *url, uint32_t offset,
                     uint32_t length, char *out, int cap, int insecure) {
    return net_async_submit_ex(kind, url, 0, 0, 0, offset, length,
                               out, cap, insecure);
}

int net_async_submit_post(const char *url, const char *body, int body_len,
                          const char *auth, char *out, int cap,
                          int insecure) {
    return net_async_submit_ex(NET_ASYNC_POST, url, body, body_len, auth,
                               0, 0, out, cap, insecure);
}

int net_async_submit_get_auth(const char *url, const char *auth,
                              char *out, int cap, int insecure) {
    return net_async_submit_ex(NET_ASYNC_GET_AUTH, url, 0, 0, auth,
                               0, 0, out, cap, insecure);
}

int net_async_state(int ticket) {
    if (ticket < 0 || ticket >= NET_ASYNC_QUEUE) return NET_ASYNC_FREE;
    return __atomic_load_n(&g_async_req[ticket].state, __ATOMIC_ACQUIRE);
}

int net_async_take(int ticket, int *code, int *len, uint32_t *total) {
    if (ticket < 0 || ticket >= NET_ASYNC_QUEUE) return NET_ASYNC_FREE;

    struct NetAsyncReq *r = &g_async_req[ticket];
    int st = __atomic_load_n(&r->state, __ATOMIC_ACQUIRE);
    if (st != NET_ASYNC_DONE && st != NET_ASYNC_FAILED) return st;

    if (code) *code = __atomic_load_n(&r->code, __ATOMIC_ACQUIRE);
    if (len) *len = __atomic_load_n(&r->len, __ATOMIC_ACQUIRE);
    if (total) *total = __atomic_load_n(&r->total, __ATOMIC_ACQUIRE);
    __atomic_store_n(&r->state, NET_ASYNC_FREE, __ATOMIC_RELEASE);
    return st;
}

void net_async_release(int ticket) {
    if (ticket < 0 || ticket >= NET_ASYNC_QUEUE) return;

    struct NetAsyncReq *r = &g_async_req[ticket];
    int st = __atomic_load_n(&r->state, __ATOMIC_ACQUIRE);
    if (st == NET_ASYNC_PENDING) {
        __atomic_store_n(&r->state, NET_ASYNC_FREE, __ATOMIC_RELEASE);
        return;
    }
    if (st == NET_ASYNC_RUNNING) {
        /* 让任务在等待循环里尽快返回，结果由 take 丢弃 */
        __atomic_store_n(&g_async_cancel, 1, __ATOMIC_RELEASE);
        return;
    }
    __atomic_store_n(&r->state, NET_ASYNC_FREE, __ATOMIC_RELEASE);
}

void net_async_cancel_all(void) {
    for (int i = 0; i < NET_ASYNC_QUEUE; i++) {
        if (__atomic_load_n(&g_async_req[i].state, __ATOMIC_ACQUIRE) ==
            NET_ASYNC_PENDING) {
            __atomic_store_n(&g_async_req[i].state, NET_ASYNC_FREE,
                             __ATOMIC_RELEASE);
        }
    }
    __atomic_store_n(&g_async_cancel, 1, __ATOMIC_RELEASE);
}

static int net_async_pick(void) {
    for (int i = 0; i < NET_ASYNC_QUEUE; i++) {
        if (__atomic_load_n(&g_async_req[i].state, __ATOMIC_ACQUIRE) ==
            NET_ASYNC_PENDING) {
            return i;
        }
    }
    return -1;
}

/* ---- 主页面包装：保留"单请求 + 新导航覆盖"的对外语义 ---- */
static int g_main_ticket = -1;

int net_http_job_state(void) {
    if (g_main_ticket < 0) return NET_HTTP_JOB_IDLE;
    int st = net_async_state(g_main_ticket);
    if (st == NET_ASYNC_PENDING || st == NET_ASYNC_RUNNING) {
        return NET_HTTP_JOB_RUNNING;
    }
    if (st == NET_ASYNC_FAILED) return NET_HTTP_JOB_FAILED;
    if (st == NET_ASYNC_DONE) return NET_HTTP_JOB_DONE;
    return NET_HTTP_JOB_IDLE;
}

int net_http_job_start(const char *url, char *out, int cap, int insecure) {
    if (g_main_ticket >= 0) {
        net_async_release(g_main_ticket);
        g_main_ticket = -1;
    }
    /* 单连接：新导航意味着上一页的脚本/图片请求全部作废 */
    net_async_cancel_all();

    int t = net_async_submit(NET_ASYNC_GET, url, 0, 0, out, cap, insecure);
    if (t < 0) return -1;
    g_main_ticket = t;
    return 0;
}

int net_http_job_poll(int *code, int *len, int *err) {
    if (g_main_ticket < 0) return NET_HTTP_JOB_IDLE;

    int st = net_async_state(g_main_ticket);
    if (st == NET_ASYNC_PENDING || st == NET_ASYNC_RUNNING) {
        return NET_HTTP_JOB_RUNNING;
    }

    int c = 0;
    int n = 0;
    uint32_t total = 0;
    net_async_take(g_main_ticket, &c, &n, &total);
    g_main_ticket = -1;

    if (code) *code = c;
    if (len) *len = n > 0 ? n : 0;
    if (err) *err = n;
    return st == NET_ASYNC_FAILED ? NET_HTTP_JOB_FAILED : NET_HTTP_JOB_DONE;
}

void net_http_job_cancel(void) {
    if (g_main_ticket >= 0) {
        net_async_release(g_main_ticket);
        g_main_ticket = -1;
    }
    net_async_cancel_all();
}

static void net_async_task(void) {
    __atomic_store_n(&g_async_worker_tid, task_current_id(), __ATOMIC_RELEASE);

    for (;;) {
        int idx = net_async_pick();

        if (idx < 0) {
            /* 关闭窗口：先放掉"任务存在"标记，再看一眼队列。
             * submit 与本函数并发时，要么它看到标记为 0 自己 spawn，
             * 要么我们在这里看到新请求继续干，不会漏掉请求。 */
            __atomic_store_n(&g_async_task_on, 0, __ATOMIC_RELEASE);
            idx = net_async_pick();
            if (idx < 0) break;
            __atomic_store_n(&g_async_task_on, 1, __ATOMIC_RELEASE);
        }

        struct NetAsyncReq *r = &g_async_req[idx];
        __atomic_store_n(&r->state, NET_ASYNC_RUNNING, __ATOMIC_RELEASE);
        __atomic_store_n(&g_async_owner, idx, __ATOMIC_RELEASE);
        __atomic_store_n(&g_async_cancel, 0, __ATOMIC_RELEASE);

        int code = 0;
        int n = 0;
        uint32_t total = 0;

        if (r->kind == NET_ASYNC_RANGE) {
            n = net_http_get_range(r->url, r->offset, r->length,
                                   (uint8_t *)r->out, r->cap,
                                   &code, &total, r->insecure);
        } else if (r->kind == NET_ASYNC_POST) {
            n = net_http_post(r->url, r->body, r->body_len,
                              "application/json", r->auth,
                              r->out, r->cap, &code, r->insecure);
        } else if (r->kind == NET_ASYNC_GET_AUTH) {
            n = net_http_get_auth(r->url, r->auth, r->out, r->cap,
                                  &code, r->insecure);
        } else {
            n = net_http_get_ex(r->url, r->out, r->cap, &code, 0, 0,
                                r->insecure);
        }

        int cancelled = __atomic_load_n(&g_async_cancel, __ATOMIC_ACQUIRE);

        __atomic_store_n(&r->code, code, __ATOMIC_RELEASE);
        __atomic_store_n(&r->len, cancelled ? NET_HTTP_ERR_CONNECT : n,
                         __ATOMIC_RELEASE);
        __atomic_store_n(&r->total, total, __ATOMIC_RELEASE);
        __atomic_store_n(&g_async_owner, -1, __ATOMIC_RELEASE);
        __atomic_store_n(&r->state,
                         cancelled ? NET_ASYNC_FAILED : NET_ASYNC_DONE,
                         __ATOMIC_RELEASE);

        printk("[HTTP] %s n=%d code=%d cancelled=%d url=%s\n",
               r->kind == NET_ASYNC_RANGE ? "range" :
               (r->kind == NET_ASYNC_POST ? "post" : "get"),
               n, code, cancelled, r->url);
    }

    __atomic_store_n(&g_async_worker_tid, -1, __ATOMIC_RELEASE);
    task_exit(0);
}

/* ============================================================
 * SNTP 授时（RFC 4330 客户端子集）
 * ------------------------------------------------------------
 * 报文固定 48 字节：首字节 LI=0 / VN=4 / Mode=3（客户端）。
 * 服务器在 transmit timestamp（偏移 40）回填发送时刻，
 * 单位是自 1900-01-01 起的秒数，减去 2208988800 就是 Unix 秒。
 *
 * 只取秒级精度：RTC 本身只到秒，亚秒修正没有意义；RTT 仅用于
 * 设置页展示链路质量。
 *
 * 失败自动切下一个候选：主服务器（用户配置）优先，其后是三家
 * 境内可直连的公共授时服务。任务串行尝试，任一成功即停止。
 * ============================================================ */

static const char *const g_ntp_fallback[] = {
    "ntp.aliyun.com",
    "time.cloud.tencent.com",
    "ntp.tuna.tsinghua.edu.cn"
};

static int ntp_host_same(const char *a, const char *b) {
    while (*a && *b) {
        char ca = (*a >= 'A' && *a <= 'Z') ? (char)(*a + 32) : *a;
        char cb = (*b >= 'A' && *b <= 'Z') ? (char)(*b + 32) : *b;
        if (ca != cb) return 0;
        a++;
        b++;
    }
    return *a == '\0' && *b == '\0';
}

static void ntp_host_copy(char *dst, const char *src, int cap) {
    int i = 0;
    while (src && src[i] && i < cap - 1) {
        dst[i] = src[i];
        i++;
    }
    dst[i] = '\0';
}

static int ntp_try_server(const char *host, uint32_t timeout_ms) {
    uint32_t ip = 0;
    if (!host || !host[0]) return NET_NTP_ERR_DNS;
    if (!net_dns_resolve(host, &ip, 5000)) return NET_NTP_ERR_DNS;
    if (ip == 0) return NET_NTP_ERR_DNS;

    uint8_t req[48];
    net_memzero(req, sizeof(req));
    req[0] = 0x23;   /* LI=0, VN=4, Mode=3 */

    g_ntp_local_port = (uint16_t)(41000u + (net_rdtsc() & 0x7FFu));
    g_ntp_src_ip = ip;
    g_ntp_reply_ok = 0;

    uint32_t t1 = net_now_ms();
    if (!udp_send(ip, g_ntp_local_port, 123u, req, (uint16_t)sizeof(req))) {
        return NET_NTP_ERR_SEND;
    }

    while ((uint32_t)(net_now_ms() - t1) < timeout_ms) {
        net_poll();
        if (g_ntp_reply_ok) break;
        net_wait_slice();
    }
    if (!g_ntp_reply_ok) return NET_NTP_ERR_TIMEOUT;

    uint32_t t4 = net_now_ms();

    uint64_t secs = 0;
    for (int i = 0; i < 4; i++) {
        secs = (secs << 8) | (uint64_t)g_ntp_reply[40 + i];
    }
    /* 1900..2100 之外的响应一律视为无效（伪造/错位报文）。 */
    if (secs < 2208988800ULL || secs > 4102444800ULL) {
        return NET_NTP_ERR_REPLY;
    }

    g_ntp_unix = (int64_t)secs - 2208988800LL;
    g_ntp_rtt_ms = (int)(t4 - t1);
    return 0;
}

static void net_ntp_task(void) {
    int code = NET_NTP_ERR_DNS;

    if (g_ntp_primary[0]) {
        code = ntp_try_server(g_ntp_primary, 6000);
        if (code == 0) {
            ntp_host_copy(g_ntp_used, g_ntp_primary, (int)sizeof(g_ntp_used));
        }
    }

    for (int i = 0;
         code != 0 && i < (int)(sizeof(g_ntp_fallback) / sizeof(g_ntp_fallback[0]));
         i++) {
        if (g_ntp_primary[0] && ntp_host_same(g_ntp_fallback[i], g_ntp_primary)) {
            continue;
        }
        code = ntp_try_server(g_ntp_fallback[i], 6000);
        if (code == 0) {
            ntp_host_copy(g_ntp_used, g_ntp_fallback[i], (int)sizeof(g_ntp_used));
        }
    }

    g_ntp_code = code;
    g_ntp_phase = (code == 0) ? NTP_PHASE_OK : NTP_PHASE_IDLE;
    __atomic_store_n(&g_ntp_task_on, 0, __ATOMIC_RELEASE);
    task_exit(0);
}

int net_ntp_start(const char *server) {
    if (g_ntp_phase == NTP_PHASE_RUNNING) return -1;

    if (net_init() != 0) return -2;
    if (!net_ready()) return -2;
    if (g_flight_mode) return -2;
    if (g_info.ip == 0 || g_info.dns == 0) return -2;

    ntp_host_copy(g_ntp_primary,
                  (server && server[0]) ? server : "ntp.ntsc.ac.cn",
                  (int)sizeof(g_ntp_primary));
    ntp_host_copy(g_ntp_used, "", (int)sizeof(g_ntp_used));

    g_ntp_code = 0;
    g_ntp_unix = 0;
    g_ntp_rtt_ms = 0;
    g_ntp_reply_ok = 0;
    g_ntp_local_port = 0;
    g_ntp_phase = NTP_PHASE_RUNNING;

    if (!__atomic_load_n(&g_ntp_task_on, __ATOMIC_ACQUIRE)) {
        __atomic_store_n(&g_ntp_task_on, 1, __ATOMIC_RELEASE);
        int id = task_spawn("ntp", net_ntp_task, TASK_QUOTA_DEFAULT);
        if (id < 0) {
            __atomic_store_n(&g_ntp_task_on, 0, __ATOMIC_RELEASE);
            g_ntp_phase = NTP_PHASE_IDLE;
            g_ntp_code = NET_NTP_ERR_NET;
            return -3;
        }
        printk("[NTP] worker tid=%d server=%s\n", id, g_ntp_primary);
    }
    return 0;
}

int net_ntp_state(void) {
    if (g_ntp_phase == NTP_PHASE_RUNNING) return 0;
    if (g_ntp_phase == NTP_PHASE_OK) return 1;
    return g_ntp_code;
}

int64_t net_ntp_unix(void) {
    return g_ntp_unix;
}

int net_ntp_rtt_ms(void) {
    return g_ntp_rtt_ms;
}

const char *net_ntp_server_used(void) {
    return g_ntp_used;
}

