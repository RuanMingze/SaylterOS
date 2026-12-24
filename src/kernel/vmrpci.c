/* ============================================================
 * vmrpci.c - VMware RPCI 消息通道（backdoor 第 2 层）
 * ------------------------------------------------------------
 * 全部行为对照 open-vm-tools 源码实现（third_party/open-vm-tools）：
 *
 *   Message_Open    lib/message/message.c:102
 *   Message_Send    lib/message/message.c:194
 *   Message_Receive lib/message/message.c:340
 *   Message_Close   lib/message/message.c:592
 *   低带宽汇编      lib/backdoor/backdoorGcc64.c:74   (inl %dx,%eax)
 *   高带宽汇编      lib/backdoor/backdoorGcc64.c:237  (rep insb / rep outsb)
 *   hb 端口设置     lib/backdoor/backdoor.c:386       (dx.low = 0x5659)
 *   RPCI 回复格式   lib/rpcOut/rpcout.c:262           ("1 " / "0 ")
 *
 * 为什么需要 6 个寄存器：消息层把通道 cookie 放在 ESI/EDI，把缓冲区
 * 地址放在 ESI/EDI，而 vmguest.c 里的 4 寄存器版本只能跑版本号/时间/
 * vmmouse 这类命令。两套寄存器封装各自独立，互不干扰。
 *
 * 通道号 0x49435052 = 'RPCI'（lib/include/rpcout.h:46）。宿主收到消息后
 * 按第一个空格切出命令名（lib/rpcIn/rpcin.c:1333），所以命令必须写成
 * "<命令> <参数>"；不带参数的命令要补一个尾随空格，老 VMX 依赖这一点
 * （lib/rpcOut/rpcout.c:377 的注释）。
 * ============================================================ */

#include <stdint.h>

#include "vmrpci.h"
#include "vmguest.h"
#include "mem.h"
#include "clock.h"
#include "sched.h"
#include "tty.h"

/* ------------------------------------------------------------
 * 协议常量（值与源码一一对应）
 * ------------------------------------------------------------ */

#define BDOOR_MAGIC        0x564D5868u
#define BDOOR_PORT         0x5658u
#define BDOORHB_PORT       0x5659u
#define BDOOR_CMD_MESSAGE  30u
#define BDOORHB_CMD_MESSAGE 0u

#define RPCI_PROTOCOL_NUM  0x49435052u   /* 'RPCI'：guest -> host 请求 */
#define TCLO_PROTOCOL_NUM  0x4f4c4354u   /* 'TCLO'：host -> guest 事件 */
#define GUESTMSG_FLAG_COOKIE 0x80000000u

/* MessageType：lib/include/guest_msg_def.h:52 */
#define MSG_TYPE_OPEN        0u
#define MSG_TYPE_SENDSIZE    1u
#define MSG_TYPE_SENDPAYLOAD 2u
#define MSG_TYPE_RECVSIZE    3u
#define MSG_TYPE_RECVPAYLOAD 4u
#define MSG_TYPE_RECVSTATUS  5u
#define MSG_TYPE_CLOSE       6u

/* 回复状态位：lib/include/guest_msg_def.h:65 */
#define MSG_STATUS_SUCCESS  0x0001u
#define MSG_STATUS_DORECV   0x0002u
#define MSG_STATUS_CLOSED   0x0004u
#define MSG_STATUS_UNSENT   0x0008u
#define MSG_STATUS_CPT      0x0010u
#define MSG_STATUS_POWEROFF 0x0020u
#define MSG_STATUS_TIMEOUT  0x0040u
#define MSG_STATUS_HB       0x0080u

#define GUESTMSG_MAX_IN_SIZE (64u * 1024u)

/* 发送缓冲：RPCI 命令本身很长的情况只有 DnD 的数据包，
 * 单包上限 DND_MAX_TRANSPORT_PACKET_SIZE 是 64KB-100，这里留出余量。 */
#define RPCI_TX_CAP  (GUESTMSG_MAX_IN_SIZE + 16u)

#define RPCI_REPLY_TIMEOUT_MS  3000u
#define RPCI_CPT_RETRIES       3

#define RPCI_RECV_BUDGET  8

/* 事件通道空包（ATR）的间隔。
 *
 * 依据（不是猜的）：lib/rpcIn/rpcin.c:1588-1595 的 RpcInLoop 每轮都先
 * 调一次 RpcInSend(in, 0)，注释写着 "This is very important: this is the
 * only way to signal the existence of this guest application to VMware."
 * 那条 0 字节消息就是 ATR（Attempt To Receive）——宿主只有在看到它
 * 之后才认为对端在线、才敢继续投递。
 *
 * 间隔取 20ms：实测宿主对"没看到 ATR"的反应非常快（每 40~50ms 重投
 * 一次 reset 并在 vmware.log 里记一条 protocol error），20ms 能把
 * 这个窗口压在它发作之前。一次空包只是一条低带宽 backdoor 调用
 * （不碰数据端口），开销可以忽略。 */
#define RPCI_EVT_BEAT_MS  20u

/* 发送闸门：离上一次成功接收至少隔这么久才允许往事件通道发东西。
 *
 * 实测（Workstation 17.5）在接收之后立刻发送，SENDSIZE 直接返回 0x0
 * （连长度都不收）：
 *   [TCLO] rx 5 bytes "reset"
 *   [RPCI] send-size status 0x0 (chan 0, size 0, hb 0)   <- 紧跟接收，被拒
 *   [RPCI] send-size status 0x81 (chan 0, size 0, hb 1)  <- 20ms 后，接受
 * 宿主在 vcpu-0 上下文里投递完一条消息之后，需要一点时间把自己的
 * 状态机走回去；这段时间里它既不算"在等结果"，也不收新的长度声明。
 * 间隔取 10ms，比实测的 20ms 留一半余量。 */
#define RPCI_EVT_TX_GAP_MS  10u

/* 打开事件通道后，等宿主投递第一条命令（reset）的宽限时间。
 * 在取走 reset 之前发任何东西，宿主会判
 *   GuestRpc: Channel N, protocol error: the guest application was
 *   expected to fetch VMware Workstation's reset rpc before sending any
 *   result
 * 并直接放弃投递 reset。超时仍未收到才允许发一次试探，避免通道僵死。 */
#define RPCI_EVT_SYNC_WAIT_MS  2000u

/* TCLO 收发样本的打印条数上限。协议还在真机上收敛，前几条原始帧
 * 是唯一可靠的证据；全量打印会把串口刷爆，所以按条数限一次。 */
#define RPCI_TRACE_SAMPLES 12u

/* ------------------------------------------------------------
 * 寄存器封装
 * ------------------------------------------------------------ */

/* 与 Backdoor_proto 的 6 个寄存器一一对应（64 位宿主上前 32 位有效）。 */
typedef struct {
    uint64_t ax;
    uint64_t bx;
    uint64_t cx;
    uint64_t dx;
    uint64_t si;
    uint64_t di;
} RpciRegs;

/* 与 Backdoor_proto_hb 的 7 个寄存器一一对应。 */
typedef struct {
    uint64_t ax;
    uint64_t bx;
    uint64_t cx;
    uint64_t dx;
    uint64_t si;
    uint64_t di;
    uint64_t bp;
} RpciHbRegs;

/* 低带宽 backdoor：字段布局与 backdoorGcc64.c:Backdoor_InOut 完全一致，
 * 引擎在 in 之后改写全部 6 个寄存器。 */
static void rpci_backdoor(RpciRegs *r) {
    uint64_t dummy;

    __asm__ __volatile__ (
        "pushq %%rax"           "\n\t"
        "movq 40(%%rax), %%rdi" "\n\t"
        "movq 32(%%rax), %%rsi" "\n\t"
        "movq 24(%%rax), %%rdx" "\n\t"
        "movq 16(%%rax), %%rcx" "\n\t"
        "movq  8(%%rax), %%rbx" "\n\t"
        "movq   (%%rax), %%rax" "\n\t"
        "inl %%dx, %%eax"       "\n\t"
        "xchgq %%rax, (%%rsp)"  "\n\t"
        "movq %%rdi, 40(%%rax)" "\n\t"
        "movq %%rsi, 32(%%rax)" "\n\t"
        "movq %%rdx, 24(%%rax)" "\n\t"
        "movq %%rcx, 16(%%rax)" "\n\t"
        "movq %%rbx,  8(%%rax)" "\n\t"
        "popq          (%%rax)" "\n\t"
        : "=a" (dummy)
        : "0" (r)
        : "rbx", "rcx", "rdx", "rsi", "rdi", "memory");
}

/* 高带宽发送：把 RSI 指向的 CX 字节写到 DX 端口。
 * 字段布局与 backdoorGcc64.c:BackdoorHbOut 一致。 */
static void rpci_hb_out(RpciHbRegs *r) {
    uint64_t dummy;

    __asm__ __volatile__ (
        "pushq %%rbp"           "\n\t"
        "pushq %%rax"           "\n\t"
        "movq 48(%%rax), %%rbp" "\n\t"
        "movq 40(%%rax), %%rdi" "\n\t"
        "movq 32(%%rax), %%rsi" "\n\t"
        "movq 24(%%rax), %%rdx" "\n\t"
        "movq 16(%%rax), %%rcx" "\n\t"
        "movq  8(%%rax), %%rbx" "\n\t"
        "movq   (%%rax), %%rax" "\n\t"
        "cld"                   "\n\t"
        "rep; outsb"            "\n\t"
        "xchgq %%rax, (%%rsp)"  "\n\t"
        "movq %%rbp, 48(%%rax)" "\n\t"
        "movq %%rdi, 40(%%rax)" "\n\t"
        "movq %%rsi, 32(%%rax)" "\n\t"
        "movq %%rdx, 24(%%rax)" "\n\t"
        "movq %%rcx, 16(%%rax)" "\n\t"
        "movq %%rbx,  8(%%rax)" "\n\t"
        "popq          (%%rax)" "\n\t"
        "popq %%rbp"
        : "=a" (dummy)
        : "0" (r)
        : "rbx", "rcx", "rdx", "rsi", "rdi", "memory", "cc");
}

/* 高带宽接收：把 DX 端口的 CX 字节读进 RDI 指向的缓冲。 */
static void rpci_hb_in(RpciHbRegs *r) {
    uint64_t dummy;

    __asm__ __volatile__ (
        "pushq %%rbp"           "\n\t"
        "pushq %%rax"           "\n\t"
        "movq 48(%%rax), %%rbp" "\n\t"
        "movq 40(%%rax), %%rdi" "\n\t"
        "movq 32(%%rax), %%rsi" "\n\t"
        "movq 24(%%rax), %%rdx" "\n\t"
        "movq 16(%%rax), %%rcx" "\n\t"
        "movq  8(%%rax), %%rbx" "\n\t"
        "movq   (%%rax), %%rax" "\n\t"
        "cld"                   "\n\t"
        "rep; insb"             "\n\t"
        "xchgq %%rax, (%%rsp)"  "\n\t"
        "movq %%rbp, 48(%%rax)" "\n\t"
        "movq %%rdi, 40(%%rax)" "\n\t"
        "movq %%rsi, 32(%%rax)" "\n\t"
        "movq %%rdx, 24(%%rax)" "\n\t"
        "movq %%rcx, 16(%%rax)" "\n\t"
        "movq %%rbx,  8(%%rax)" "\n\t"
        "popq          (%%rax)" "\n\t"
        "popq %%rbp"
        : "=a" (dummy)
        : "0" (r)
        : "rbx", "rcx", "rdx", "rsi", "rdi", "memory", "cc");
}

/* ------------------------------------------------------------
 * 通道状态
 * ------------------------------------------------------------
 * backdoor 上有**两条**互不相干的协议通道，用途完全不同：
 *
 *   RPCI（'RPCI' = 0x49435052）  guest 主动发命令，同步取应答。
 *                                lib/rpcOut/rpcout.c:175
 *   TCLO（'TCLO' = 0x4f4c4354）  宿主投递命令给 guest，guest 处理后
 *                                回 "1 <正文>" / "0 <正文>"。
 *                                lib/rpcIn/rpcin.c:1800
 *
 * 只用 RPCI 通道会出现"命令能发、事件收不到"：VMX 日志里表现为
 * GuestRpcSendTimedOut: message to toolbox-dnd timed out（实测 8 秒超时），
 * 因为宿主把拖拽/剪贴板事件投递到 TCLO 通道，而那条通道没人打开。
 * 两者各自有独立的 channel id 与 cookie，不能混用。 */

typedef struct {
    int      open;
    uint32_t id;
    uint32_t cookie_hi;
    uint32_t cookie_lo;
    /* 1 = 这条通道强制走低带宽（4 字节分片）。
     * 只用于诊断：高带宽路径的 cookie 字段顺序若与宿主不一致，
     * 报文会静默丢失，低带宽能把它区分出来。 */
    int      no_hb;
} RpciChan;

static RpciChan g_req;   /* RPCI：guest -> host 请求 */
static RpciChan g_evt;   /* TCLO：host -> guest 事件 */

static char    *g_tx_buf;
static char    *g_rx_buf;
static char    *g_recv_buf;      /* Message_Receive 的落点（chan->in） */
static uint32_t g_recv_cap;

static int      g_busy;
static uint32_t g_tx_count;
static uint32_t g_rx_count;
static uint32_t g_hb_count;
static uint32_t g_cpt_retries;
static uint32_t g_evt_beats;      /* TCLO 空包（存在性心跳）成功次数 */
static uint32_t g_evt_beat_ms;    /* 上一次空包的时间戳 */
static int      g_evt_beat_sent;  /* 是否发过至少一次 */
static int      g_evt_synced;     /* 是否已经取到宿主投递的第一条命令 */
static uint32_t g_evt_open_ms;    /* 事件通道打开的时间戳 */
static uint32_t g_evt_rx_ms;      /* 最近一次成功接收的时间戳 */
static int      g_evt_probed;     /* 宽限期过后是否已经试探过一次 */
static uint32_t g_evt_resets;     /* 收到宿主 "reset" 的次数 */
static uint32_t g_evt_rx_trace;   /* 已打印的 TCLO 收包样本数 */
static uint32_t g_evt_tx_trace;   /* 已打印的 TCLO 发包样本数 */
static uint32_t g_req_trace;      /* 已打印的 RPCI 发包样本数 */
static char     g_err[96];

static VmRpciResetHandler g_reset_handler;

static VmRpciHandler g_handler;

static void rpci_set_err(const char *s) {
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

const char *vmrpci_last_error(void) {
    return g_err;
}

uint32_t vmrpci_tx(void) {
    return g_tx_count;
}

uint32_t vmrpci_rx(void) {
    return g_rx_count;
}

uint32_t vmrpci_hb_packets(void) {
    return g_hb_count;
}

uint32_t vmrpci_event_beats(void) {
    return g_evt_beats;
}

uint32_t vmrpci_event_resets(void) {
    return g_evt_resets;
}

void vmrpci_set_reset_handler(VmRpciResetHandler handler) {
    g_reset_handler = handler;
}

int vmrpci_is_open(void) {
    return g_req.open;
}

void vmrpci_set_handler(VmRpciHandler handler) {
    g_handler = handler;
}

/* 通道独占：backdoor 通道是有状态的（id + cookie），两个调用方交错
 * 发送会把彼此的应答串位。用 irq 保护下的忙标志把调用串行化，
 * 拿不到就立刻返回错误，而不是自旋等待（等待可能很长）。 */
static int rpci_enter(void) {
    uint64_t flags = sched_irq_save();
    int acquired;

    acquired = !g_busy;
    if (acquired) {
        g_busy = 1;
    }
    sched_irq_restore(flags);
    return acquired;
}

static void rpci_leave(void) {
    uint64_t flags = sched_irq_save();

    g_busy = 0;
    sched_irq_restore(flags);
}

/* 等待宿主处理时让出 CPU。调度器还没跑起来（tick 一直是 0）时只能忙等，
 * 否则调用 sched_yield_now 会踩到未初始化的任务表。 */
static void rpci_wait_slice(void) {
    if (sched_ticks() != 0u) {
        sched_yield_now();
    } else {
        __asm__ volatile ("pause");
    }
}

/* ------------------------------------------------------------
 * 低层消息操作
 * ------------------------------------------------------------ */

static void msg_regs_open(RpciRegs *r, uint32_t proto, uint32_t flags) {
    r->ax = BDOOR_MAGIC;
    r->bx = (uint64_t)(proto | flags);
    r->cx = ((uint64_t)MSG_TYPE_OPEN << 16) | BDOOR_CMD_MESSAGE;
    r->dx = BDOOR_PORT;
    r->si = 0;
    r->di = 0;
}

static void msg_regs_type(RpciRegs *r, const RpciChan *c,
                          uint32_t type, uint32_t size) {
    r->ax = BDOOR_MAGIC;
    r->bx = size;
    r->cx = ((uint64_t)type << 16) | BDOOR_CMD_MESSAGE;
    r->dx = ((uint64_t)c->id << 16) | BDOOR_PORT;
    r->si = c->cookie_hi;
    r->di = c->cookie_lo;
}

static uint32_t msg_status(const RpciRegs *r) {
    return (uint32_t)((r->cx >> 16) & 0xFFFFu);
}

/* 打开一条通道。对应 Message_OpenAllocated：先带 cookie 试一次，
 * 宿主不支持 cookie 时去掉标志重试（message.c:108 的 retry 分支）。 */
static int msg_open(RpciChan *c, uint32_t proto) {
    uint32_t flags = GUESTMSG_FLAG_COOKIE;
    RpciRegs r;

    for (int attempt = 0; attempt < 2; attempt++) {
        msg_regs_open(&r, proto, flags);
        rpci_backdoor(&r);

        if (msg_status(&r) & MSG_STATUS_SUCCESS) {
            c->id = (uint32_t)((r.dx >> 16) & 0xFFFFu);
            c->cookie_hi = (uint32_t)(r.si & 0xFFFFFFFFu);
            c->cookie_lo = (uint32_t)(r.di & 0xFFFFFFFFu);
            c->open = 1;
            return 1;
        }
        if (flags == 0u) break;
        flags = 0u;
    }

    rpci_set_err("host refused backdoor channel open");
    return 0;
}

/* 发送一段缓冲。对应 Message_Send：先报长度，再按宿主是否支持高带宽
 * 选择"一次 rep outsb"或"每次 4 字节"。 */
static int msg_send(const RpciChan *c, const void *buf, uint32_t size) {
    RpciRegs r;
    const uint8_t *p = (const uint8_t *)buf;
    uint32_t left = size;

    msg_regs_type(&r, c, MSG_TYPE_SENDSIZE, size);
    rpci_backdoor(&r);

    if (c == &g_evt && g_evt_tx_trace < RPCI_TRACE_SAMPLES) {
        printk("[RPCI] send-size status 0x%x (chan %u, size %u, hb %u)\n",
               (unsigned)msg_status(&r), (unsigned)c->id, (unsigned)size,
               (unsigned)((msg_status(&r) & MSG_STATUS_HB) ? 1u : 0u));
        g_evt_tx_trace++;
    }
    if (c == &g_req && g_req_trace < RPCI_TRACE_SAMPLES) {
        printk("[RPCI] req send-size status 0x%x (size %u, hb %u)\n",
               (unsigned)msg_status(&r), (unsigned)size,
               (unsigned)((msg_status(&r) & MSG_STATUS_HB) ? 1u : 0u));
        g_req_trace++;
    }

    if ((msg_status(&r) & MSG_STATUS_SUCCESS) == 0u) {
        rpci_set_err("host rejected send-size");
        return 0;
    }

    if (!c->no_hb && (msg_status(&r) & MSG_STATUS_HB)) {
        if (size != 0u) {
            RpciHbRegs hb;

            hb.ax = BDOOR_MAGIC;
            hb.bx = ((uint64_t)MSG_STATUS_SUCCESS << 16) | BDOORHB_CMD_MESSAGE;
            hb.cx = size;
            hb.dx = ((uint64_t)c->id << 16) | BDOORHB_PORT;
            hb.si = (uint64_t)(uintptr_t)p;
            hb.di = (uint64_t)c->cookie_lo;
            hb.bp = (uint64_t)c->cookie_hi;
            rpci_hb_out(&hb);

            /* 高带宽调用的状态位在它自己的 BX 高半，与前面那条低带宽
             * 命令的 CX 无关（message.c:246 检查的就是 bphb.in.bx）。 */
            {
                uint32_t hb_status = (uint32_t)((hb.bx >> 16) & 0xFFFFu);

                if ((hb_status & MSG_STATUS_SUCCESS) == 0u) {
                    if (g_evt_tx_trace < RPCI_TRACE_SAMPLES) {
                        printk("[RPCI] hb send status 0x%x (chan %u, size %u)\n",
                               (unsigned)hb_status, (unsigned)c->id,
                               (unsigned)size);
                        g_evt_tx_trace++;
                    }
                    if (hb_status & MSG_STATUS_CPT) {
                        rpci_set_err("checkpoint during high-bandwidth send");
                    } else {
                        rpci_set_err("high-bandwidth send failed");
                    }
                    return 0;
                }
            }
            g_hb_count++;
        }
        return 1;
    }

    while (left != 0u) {
        uint32_t piece = 0;
        uint32_t take = (left >= 4u) ? 4u : left;

        for (uint32_t i = 0; i < take; i++) {
            piece |= (uint32_t)p[i] << (8u * i);
        }

        msg_regs_type(&r, c, MSG_TYPE_SENDPAYLOAD, piece);
        rpci_backdoor(&r);
        if ((msg_status(&r) & MSG_STATUS_SUCCESS) == 0u) {
            if (msg_status(&r) & MSG_STATUS_CPT) {
                rpci_set_err("checkpoint during send");
            } else {
                rpci_set_err("host rejected send-payload");
            }
            return 0;
        }

        p += take;
        left -= take;
    }
    return 1;
}

/* 接收一条消息。返回值：1 收到，0 没有消息，-1 通道错误。
 * 对应 Message_Receive：RECVSIZE 探测 → 读长度 → 高带宽或 4 字节分片
 * → RECVSTATUS 告知宿主"我收完了"。 */
static int msg_recv(const RpciChan *c, uint32_t *out_size) {
    RpciRegs r;
    uint32_t size;
    uint8_t *dst;

    *out_size = 0;

    msg_regs_type(&r, c, MSG_TYPE_RECVSIZE, 0);
    rpci_backdoor(&r);

    if ((msg_status(&r) & MSG_STATUS_SUCCESS) == 0u) {
        rpci_set_err("host rejected receive-poll");
        return -1;
    }
    if ((msg_status(&r) & MSG_STATUS_DORECV) == 0u) {
        return 0;
    }
    if ((uint32_t)((r.dx >> 16) & 0xFFFFu) != MSG_TYPE_SENDSIZE) {
        rpci_set_err("protocol error: expected send-size");
        return -1;
    }

    size = (uint32_t)(r.bx & 0xFFFFFFFFu);
    if (size + 1u > g_recv_cap) {
        /* 缓冲装不下：不能截断。截断会让宿主的队列错位（它以为整条都
         * 送到了），后续每条消息都会偏移。这里按 message.c:545 的
         * error_quit 路径把 RECVSTATUS 回成失败，让宿主丢弃这条消息，
         * 通道本身保持可用。 */
        rpci_set_err("incoming message exceeds receive buffer");
        msg_regs_type(&r, c, MSG_TYPE_RECVSTATUS, 0);
        rpci_backdoor(&r);
        return -1;
    }

    dst = (uint8_t *)g_recv_buf;

    if (!c->no_hb && (msg_status(&r) & MSG_STATUS_HB)) {
        if (size != 0u) {
            RpciHbRegs hb;

            hb.ax = BDOOR_MAGIC;
            hb.bx = ((uint64_t)MSG_STATUS_SUCCESS << 16) | BDOORHB_CMD_MESSAGE;
            hb.cx = size;
            hb.dx = ((uint64_t)c->id << 16) | BDOORHB_PORT;
            hb.si = (uint64_t)c->cookie_hi;
            hb.di = (uint64_t)(uintptr_t)dst;
            hb.bp = (uint64_t)c->cookie_lo;
            rpci_hb_in(&hb);

            if ((((uint32_t)((hb.bx >> 16) & 0xFFFFu)) & MSG_STATUS_SUCCESS) == 0u) {
                rpci_set_err("high-bandwidth receive failed");
                return -1;
            }
            g_hb_count++;
        }
    } else {
        uint32_t left = size;

        while (left != 0u) {
            uint32_t piece;
            uint32_t take = (left >= 4u) ? 4u : left;

            msg_regs_type(&r, c, MSG_TYPE_RECVPAYLOAD, MSG_STATUS_SUCCESS);
            rpci_backdoor(&r);

            if ((msg_status(&r) & MSG_STATUS_SUCCESS) == 0u) {
                rpci_set_err("host rejected recv-payload");
                return -1;
            }
            if ((uint32_t)((r.dx >> 16) & 0xFFFFu) != MSG_TYPE_SENDPAYLOAD) {
                rpci_set_err("protocol error: expected send-payload");
                return -1;
            }

            piece = (uint32_t)(r.bx & 0xFFFFFFFFu);
            for (uint32_t i = 0; i < take; i++) {
                dst[i] = (uint8_t)((piece >> (8u * i)) & 0xFFu);
            }
            dst += take;
            left -= take;
        }
    }

    g_recv_buf[size] = '\0';

    msg_regs_type(&r, c, MSG_TYPE_RECVSTATUS, MSG_STATUS_SUCCESS);
    rpci_backdoor(&r);
    if ((msg_status(&r) & MSG_STATUS_SUCCESS) == 0u) {
        rpci_set_err("host rejected recv-status");
        return -1;
    }

    *out_size = size;
    return 1;
}

/* 关闭通道。对应 Message_CloseAllocated。 */
static void msg_close(RpciChan *c) {
    RpciRegs r;

    if (!c->open) return;

    msg_regs_type(&r, c, MSG_TYPE_CLOSE, 0);
    rpci_backdoor(&r);
    c->open = 0;
    c->id = 0;
    c->cookie_hi = 0;
    c->cookie_lo = 0;
}

/* 事件通道的"存在性心跳"：在 TCLO 上发一条 0 长度消息。
 * 返回 1 = 本次发出，0 = 未到间隔/通道未开/尚未同步，-1 = 宿主拒绝。
 * 调用方必须已经持有通道（rpci_enter 返回 1）。 */
static int evt_beat_locked(void) {
    uint32_t now;
    char saved[sizeof(g_err)];

    if (!g_evt.open) return 0;

    now = clock_ms();

    /* 还没取到宿主投递的第一条命令（reset）时不许发任何东西，
     * 否则宿主判协议错误并把 reset 丢掉。宽限期过后允许试探一次。 */
    if (!g_evt_synced) {
        if (g_evt_open_ms == 0u) g_evt_open_ms = now;
        if ((uint32_t)(now - g_evt_open_ms) < RPCI_EVT_SYNC_WAIT_MS) {
            return 0;
        }
        if (g_evt_probed) return 0;
        g_evt_probed = 1;
    }

    /* 离上一次接收太近时不发：宿主此时还没走回可接收状态。 */
    if (g_evt_rx_ms != 0u &&
        (uint32_t)(now - g_evt_rx_ms) < RPCI_EVT_TX_GAP_MS) {
        return 0;
    }

    if (g_evt_beat_sent &&
        (uint32_t)(now - g_evt_beat_ms) < RPCI_EVT_BEAT_MS) {
        return 0;
    }
    g_evt_beat_ms = now;
    g_evt_beat_sent = 1;

    /* 心跳失败不等于业务命令失败，别让它覆盖掉真正的错误信息。 */
    for (uint32_t i = 0; i < (uint32_t)sizeof(saved); i++) {
        saved[i] = g_err[i];
    }

    if (!msg_send(&g_evt, 0, 0u)) {
        for (uint32_t i = 0; i < (uint32_t)sizeof(g_err); i++) {
            g_err[i] = saved[i];
        }
        return -1;
    }

    g_evt_beats++;
    return 1;
}

/* 判断一条收到的命令是不是某个通道路由级命令（"reset" / "ping" 这类
 * 没有参数、只用于通道状态机的短命令）。 */
static int rpci_is_ctrl_cmd(const char *buf, uint32_t len, const char *name) {
    uint32_t i = 0;

    while (name[i]) {
        if (i >= len || buf[i] != name[i]) return 0;
        i++;
    }
    /* 名字之后必须是结束或空白：宿主也按第一个空格切命令名。 */
    if (i == len) return 1;
    return (buf[i] == ' ' || buf[i] == '\t') ? 1 : 0;
}

/* 通道路由级命令的处理结果 */
#define RPCI_CTRL_NONE  0
#define RPCI_CTRL_RESET 1
#define RPCI_CTRL_PING  2

/* 通道路由级命令的识别。返回 RPCI_CTRL_*。
 *
 * 为什么必须在本层吃掉："reset" 与 "ping" 属于 guestRpc 通道自身的
 * 状态机，交给 DnD 层只会得到 "Unknown Command"，宿主收到否定应答
 * 会认为通道异常。 */
static int rpci_chan_ctrl(const char *buf, uint32_t len) {
    if (rpci_is_ctrl_cmd(buf, len, "reset")) {
        g_evt_synced = 1;
        g_evt_resets++;
        /* 只置标志，不在这里重新握手：此刻通道锁在本函数调用者手里，
         * 直接发包会自己把自己挡在门外。 */
        if (g_reset_handler) g_reset_handler();
        return RPCI_CTRL_RESET;
    }
    if (rpci_is_ctrl_cmd(buf, len, "ping")) {
        g_evt_synced = 1;
        return RPCI_CTRL_PING;
    }
    return RPCI_CTRL_NONE;
}

/* Workstation 17.5 实测（串口与 vmware.log 逐条对照）：宿主投递
 * "reset" 之后，guest **不能**发任何东西——正文被拒、空结果同样被拒，
 * 宿主一律判
 *   GuestRpc: Channel 0, protocol error: expected an ATR from the
 *   guest application
 * 并且每 40~50ms 重投一次 reset。寄存器层面的证据是：紧跟 RECVSTATUS
 * 的第一次 SENDSIZE 返回 0x0（连长度都不收），而间隔几毫秒之后的
 * 同一条空 SENDSIZE 返回 0x81。
 *
 * 所以 reset 的"应答"不是一个结果消息，而是**下一次 RECVSIZE（ATR，
 * Attempt To Receive）**。这里什么都不发，只把状态置好；真正的 ATR
 * 由 vmrpci_poll 里的空包心跳在下一轮发出。
 *
 * 对照 lib/rpcIn/rpcin.c:1592：RpcInLoop 每轮开头 RpcInSend(in, 0)，
 * 结果为空时那条 0 字节消息就是 ATR；有结果时才先发结果。也就是说
 * "结果"与"ATR"是同一通道上同一条消息的两种形态，而 reset 属于
 * "没有结果"的那一类。 */

int vmrpci_open(void) {
    if (g_req.open && g_evt.open) return 1;
    if (!vmguest_present()) {
        rpci_set_err("not running under VMware");
        return 0;
    }

    if (!rpci_enter()) {
        rpci_set_err("rpc channel busy");
        return 0;
    }

    if (!g_tx_buf) {
        g_tx_buf = (char *)kmalloc_tag(RPCI_TX_CAP, "vmrpci-tx");
    }
    if (!g_rx_buf) {
        g_rx_buf = (char *)kmalloc_tag(GUESTMSG_MAX_IN_SIZE + 2u, "vmrpci-rx");
        g_recv_buf = g_rx_buf;
        g_recv_cap = GUESTMSG_MAX_IN_SIZE + 1u;
    }
    if (!g_tx_buf || !g_rx_buf) {
        rpci_set_err("out of memory for RPCI buffers");
        rpci_leave();
        return 0;
    }

    /* 先开事件通道（TCLO），再开请求通道（RPCI）。
     *
     * 这与 open-vm-tools 的启动顺序一致（RpcIn 先起来，RpcOut 后起来）。
     * 实测（Workstation 17.5）两条通道拿到的 id 是 0/1，而且**与 id 无关**：
     * 先开 RPCI 时 RPCI 拿 0、后开 TCLO 拿 1，TCLO 回结果依然被拒；
     * 反过来把 TCLO 放 0 号也一样。所以这里不为 id 做任何妥协，
     * 只为贴近官方进程的初始化次序。 */
    if (!g_evt.open && !msg_open(&g_evt, TCLO_PROTOCOL_NUM)) {
        printk("[RPCI] TCLO channel unavailable: %s (host events disabled)\n",
               vmrpci_last_error());
    } else if (g_evt.open) {
        /* 打开后**不发**任何东西：宿主会立刻投递 reset，而它在 guest
         * 取走 reset 之前不接受 guest 发来的任何结果。这里只记下打开
         * 时刻，供 evt_beat_locked 的宽限期判断使用。 */
        g_evt_open_ms = clock_ms();
        if (g_evt_open_ms == 0u) g_evt_open_ms = 1u;
        g_evt_synced = 0;
        g_evt_probed = 0;
        /* 不要强制低带宽：实测宿主在 SENDSIZE 应答里置了
         * MESSAGE_STATUS_HB 之后，只接受高带宽一次性发送；改走 4 字节
         * 分片会被 "host rejected send-payload" 直接拒绝。 */
        g_evt.no_hb = 0;
    }

    if (!g_req.open && !msg_open(&g_req, RPCI_PROTOCOL_NUM)) {
        rpci_leave();
        return 0;
    }

    rpci_set_err("");
    rpci_leave();
    return 1;
}

void vmrpci_close(void) {
    if (!rpci_enter()) return;
    msg_close(&g_evt);
    msg_close(&g_req);
    if (g_tx_buf) {
        kfree(g_tx_buf);
        g_tx_buf = 0;
    }
    if (g_rx_buf) {
        kfree(g_rx_buf);
        g_rx_buf = 0;
        g_recv_buf = 0;
        g_recv_cap = 0;
    }
    rpci_leave();
}

static int rpci_copy_reply(const char *src, uint32_t len, char *reply, int cap) {
    uint32_t n;

    if (!reply || cap <= 0) return 0;
    n = (uint32_t)cap - 1u;
    if (len < n) n = len;
    for (uint32_t i = 0; i < n; i++) {
        reply[i] = src[i];
    }
    reply[n] = '\0';
    return (int)n;
}

/* 发一条命令并等回复。调用方必须已经持有通道（g_busy 为 1）。 */
static int rpci_transact(const char *cmd, char *reply, int cap, int *out_len) {
    uint32_t len = 0;
    uint32_t cmd_len = 0;
    uint32_t start_ms;
    int got;
    int result;

    while (cmd[cmd_len] && cmd_len + 2u < RPCI_TX_CAP) cmd_len++;

    /* 老 VMX 要求每条命令都以空格结尾（rpcout.c:377）。 */
    for (uint32_t i = 0; i < cmd_len; i++) {
        g_tx_buf[i] = cmd[i];
    }
    if (cmd_len == 0u || g_tx_buf[cmd_len - 1u] != ' ') {
        g_tx_buf[cmd_len] = ' ';
        cmd_len++;
    }

    if (out_len) *out_len = 0;

    for (uint32_t attempt = 0; ; attempt++) {
        if (!msg_send(&g_req, g_tx_buf, cmd_len)) {
            if ((attempt + 1u) < RPCI_CPT_RETRIES) {
                g_cpt_retries++;
                continue;
            }
            return -1;
        }

        /* 同步等宿主处理完。RPCI 是"一问一答"，宿主没处理完不会回包。 */
        start_ms = clock_ms();
        for (;;) {
            got = msg_recv(&g_req, &len);
            if (got == 1) break;
            if (got < 0) return -1;
            if ((uint32_t)(clock_ms() - start_ms) >= RPCI_REPLY_TIMEOUT_MS) {
                rpci_set_err("timed out waiting for host reply");
                return -1;
            }
            rpci_wait_slice();
        }
        break;
    }

    g_tx_count++;

    /* 回复正文必须以 "1 " 或 "0 " 开头（rpcout.c:262）。 */
    if (len < 2u || (g_recv_buf[0] != '1' && g_recv_buf[0] != '0') ||
        g_recv_buf[1] != ' ') {
        rpci_set_err("invalid RPCI reply format");
        return -1;
    }

    result = (g_recv_buf[0] == '1') ? 1 : 0;
    rpci_copy_reply(g_recv_buf + 2, len - 2u, reply, cap);
    if (out_len) {
        int n = (cap > 0) ? (cap - 1) : 0;
        *out_len = (int)((len - 2u) < (uint32_t)n ? (len - 2u) : (uint32_t)n);
    }
    rpci_set_err("");
    return result;
}

int vmrpci_send(const char *cmd, char *reply, int cap, int *out_len) {
    int rc;

    if (!cmd) {
        rpci_set_err("null command");
        return -1;
    }
    if (!g_req.open && !vmrpci_open()) {
        return -1;
    }
    if (!rpci_enter()) {
        rpci_set_err("rpc channel busy");
        return -1;
    }
    rc = rpci_transact(cmd, reply, cap, out_len);
    rpci_leave();
    return rc;
}

int vmrpci_recv(char *buf, int cap, int *out_len) {
    uint32_t len = 0;
    int rc;

    if (out_len) *out_len = 0;
    if (!g_evt.open || !buf || cap <= 0) return 0;
    if (!rpci_enter()) return 0;

    rc = msg_recv(&g_evt, &len);
    if (rc == 1) {
        rpci_copy_reply(g_recv_buf, len, buf, cap);
        if (out_len) {
            int n = cap - 1;
            *out_len = (int)(len < (uint32_t)n ? len : (uint32_t)n);
        }
        g_rx_count++;
    }
    rpci_leave();
    return rc;
}

/* 在通道上发一条应答。
 *
 * 两条通道的应答格式**不同**，这是实测 + 源码双重确认的：
 *
 *   RPCI（宿主是接收方，同步一问一答）
 *     正文必须带状态前缀：lib/rpcOut/rpcout.c:262 里宿主用
 *     '1' / '0' 加空格表示"命令成功/失败"。
 *
 *   TCLO（宿主是发送方，guest 回结果）
 *     正文就是结果本身，**不加任何前缀**：
 *     lib/rpcIn/rpcin.c 的 RpcInSend(in, last_result) 直接把
 *     Message_Send 的内容原样发出去；lib/rpcChannel/rpcChannel.c:238
 *     里 reset 的结果就是裸的 "ATR toolbox-dnd"。
 *     早先给 TCLO 也加了 "1 " 前缀，宿主收到的正文变成
 *     "1 ATR toolbox-dnd"，匹配不上 ATR，于是每 40ms 报一次
 *     "expected an ATR from the guest application" 并重发 reset。
 */
static int rpci_reply_locked(const RpciChan *c, int ok, const char *body) {
    uint32_t n = 0;
    uint32_t body_len = 0;

    if (c != &g_evt) {
        g_tx_buf[n++] = ok ? '1' : '0';
        g_tx_buf[n++] = ' ';
    }
    if (body) {
        while (body[body_len] && n + 1u < RPCI_TX_CAP) {
            g_tx_buf[n++] = body[body_len++];
        }
    }
    g_tx_buf[n] = '\0';

    if (c == &g_evt && g_evt_tx_trace < RPCI_TRACE_SAMPLES) {
        printk("[TCLO] tx %u bytes \"%s\"\n", (unsigned)n, g_tx_buf);
        g_evt_tx_trace++;
    }

    if (!msg_send(c, g_tx_buf, n)) {
        if (c == &g_evt && g_evt_tx_trace < RPCI_TRACE_SAMPLES) {
            printk("[TCLO] reply send failed: %s\n", vmrpci_last_error());
            g_evt_tx_trace++;
        }
        return -1;
    }
    g_tx_count++;
    return 1;
}

int vmrpci_reply(int ok, const char *body) {
    int rc;

    if (!g_evt.open) return -1;
    if (!rpci_enter()) return -1;
    rc = rpci_reply_locked(&g_evt, ok, body);
    rpci_leave();
    return rc;
}

/* 从一条通道上把积压的命令取完并应答。返回 1 表示还要再试（取满了
 * 预算），0 表示已空，-1 表示通道出错。 */
static int rpci_drain_chan(RpciChan *c) {
    for (int i = 0; i < RPCI_RECV_BUDGET; i++) {
        uint32_t len = 0;
        int rc;
        int ok = 1;
        const char *body;

        if (!rpci_enter()) return 0;
        rc = msg_recv(c, &len);
        if (rc != 1) {
            rpci_leave();
            return rc < 0 ? -1 : 0;
        }
        g_rx_count++;

        /* 收到任意一条消息就证明宿主愿意往这条通道投递了。 */
        if (c == &g_evt) {
            g_evt_synced = 1;
            g_evt_rx_ms = clock_ms();
            if (g_evt_rx_ms == 0u) g_evt_rx_ms = 1u;
        }

        if (c == &g_evt && g_evt_rx_trace < RPCI_TRACE_SAMPLES) {
            char brief[33];
            uint32_t n = len < 32u ? len : 32u;

            for (uint32_t i = 0; i < n; i++) {
                char ch = g_recv_buf[i];

                brief[i] = (ch >= 32 && ch < 127) ? ch : '.';
            }
            brief[n] = '\0';
            printk("[TCLO] rx %u bytes \"%s\"\n", (unsigned)len, brief);
            g_evt_rx_trace++;
        }

        /* 通道路由级命令（reset/ping）在本层消化掉，不下发给上层。
         * reset 回空结果，ping 也回空结果（RpcInPingCallback 就是
         * RpcIn_SetRetVals(result, resultLen, "", TRUE)）。 */
        {
            int ctrl = rpci_chan_ctrl(g_recv_buf, len);

            if (ctrl == RPCI_CTRL_RESET) {
                /* 不回结果：reset 之后的"应答"是下一次 RECVSIZE（ATR），
                 * 由心跳空包承担，理由见上面的长注释。 */
                rpci_leave();
                continue;
            }
            if (ctrl == RPCI_CTRL_PING) {
                (void)rpci_reply_locked(c, 1, 0);
                rpci_leave();
                continue;
            }
        }

        if (!g_handler) {
            /* 上层还没注册处理器（启动早期会有一小段窗口）：如实回
             * "Unknown Command"，让宿主知道这条命令没人接，而不是
             * 让消息凭空消失、把队列堵住。 */
            (void)rpci_reply_locked(c, 0, "Unknown Command");
            rpci_leave();
            continue;
        }

        /* 直接把内部接收缓冲交给处理器：DnD 的单个传输包可以到
         * 64KB-100，再拷一次既浪费也容易在这里截断。回调必须在本函数
         * 返回前读完数据，它不拥有这块内存。 */
        body = g_handler(g_recv_buf, (int)len, &ok);
        (void)rpci_reply_locked(c, ok, body);
        rpci_leave();
    }
    return 1;
}

void vmrpci_poll(void) {
    /* 事件通道的收取与心跳不依赖上层是否注册了处理器：宿主投递的第一条
     * 是通道级的 "reset"，必须在启动早期就取走。 */
    if (g_evt.open) (void)rpci_drain_chan(&g_evt);

    if (g_evt.open) {
        if (rpci_enter()) {
            (void)evt_beat_locked();
            rpci_leave();
        }
    }

    if (!g_handler) return;

    /* 两条通道都要取。宿主按它自己记录的"app -> 通道"投递，
     * 实测无法预先确定是 TCLO 还是发起 unified_loop 的那条（RPCI），
     * 所以两边都扫；消息只会落在其中一条，不会重复处理。 */
    if (g_req.open) (void)rpci_drain_chan(&g_req);
}

int vmrpci_init(void) {
    char reply[128];
    int rc;

    if (!vmguest_present()) {
        rpci_set_err("not running under VMware");
        return 0;
    }
    if (!vmrpci_open()) {
        printk("[RPCI] channel open failed: %s\n", vmrpci_last_error());
        return 0;
    }
    printk("[RPCI] request channel 0x%x ('RPCI', cookie %x:%x)\n",
           (unsigned)g_req.id,
           (unsigned)g_req.cookie_hi, (unsigned)g_req.cookie_lo);
    printk("[RPCI] event channel 0x%x ('TCLO', cookie %x:%x%s)\n",
           (unsigned)g_evt.id,
           (unsigned)g_evt.cookie_hi, (unsigned)g_evt.cookie_lo,
           g_evt.open ? "" : ", unavailable");

    /* 通道建立后做一次完整往返自检：发送 -> 宿主处理 -> 收回复。
     * 选 "log" 是因为它在 VMX 里是内建命令、只往 vmware.log 写一行，
     * 不改任何虚拟机状态；宿主返回 "1 " 就说明发送、接收、状态解析
     * 三条路径都通了。失败不关闭通道：宿主可能只是这一条命令不支持，
     * 后面的 DnD 命令仍然可以试。 */
    rc = vmrpci_send("log SaylterOS: RPCI channel ready", reply,
                     (int)sizeof(reply), 0);
    if (rc == 1) {
        printk("[RPCI] host acknowledged self-test\n");
    } else if (rc == 0) {
        printk("[RPCI] host rejected self-test (%s)\n", reply);
    } else {
        printk("[RPCI] self-test failed: %s\n", vmrpci_last_error());
    }
    return 1;
}
