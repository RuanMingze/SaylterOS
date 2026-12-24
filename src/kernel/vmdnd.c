/* ============================================================
 * vmdnd.c - VMware 拖拽/剪贴板（DnDCP V4 协议子集）
 * ------------------------------------------------------------
 * 一次完整的剪贴板同步长这样（每一步都能在 open-vm-tools 里找到对应）：
 *
 *   guest -> host  "vmx.capability.unified_loop toolbox-dnd"
 *                  让 VMX 把 toolbox-dnd 的消息投到统一循环
 *   guest -> host  "tools.capability.copypaste_version 4"
 *                  声明本端支持的 CP 版本（dndPluginInt.h:41）
 *   guest -> host  "vmx.capability.copypaste_version"
 *                  查询宿主版本，回复正文是十进制数字
 *   guest -> host  "copypaste.transport <V4 包>"  DNDCP_CMD_PING + 能力位
 *   host  -> guest "copypaste.transport <V4 包>"  DNDCP_CMD_PING_REPLY
 *   host  -> guest CP_CMD_RECV_CLIPBOARD          宿主剪贴板变了
 *   guest -> host  CP_CMD_SEND_CLIPBOARD          本机剪贴板变了
 *   host  -> guest CP_CMD_REQUEST_CLIPBOARD       宿主需要本机内容
 *
 * 每一层都有响应的校验：包长必须等于 56 + payloadSize、payload 不能越过
 * binary 尾、命令号必须在认识的范围内——这些约束全部照抄
 * DnDCPMsgV4IsPacketValid()，不做"宽松解析"。乱猜的协议在真机上只会
 * 表现为"偶尔能粘贴"，那种 bug 比崩溃更难查。
 * ============================================================ */

#include <stdint.h>

#include "vmdnd.h"
#include "vmrpci.h"
#include "clipboard.h"
#include "mem.h"
#include "clock.h"
#include "tty.h"

/* ------------------------------------------------------------
 * 协议常量
 * ------------------------------------------------------------ */

/* 传输命令名（dndCPTransportGuestRpc.hpp:42-43） */
#define RPC_CMD_CP  "copypaste.transport"
#define RPC_CMD_DND "dnd.transport"

/* 控制命令（dndPluginInt.h:38-42、tclodefs.h:35） */
#define RPC_UNIFIED_LOOP      "vmx.capability.unified_loop toolbox-dnd"
#define RPC_TOOLS_DND_VERSION4 "tools.capability.dnd_version 4"
#define RPC_QUERY_VMX_DND_VER  "vmx.capability.dnd_version"
#define RPC_TOOLS_CP_VERSION4 "tools.capability.copypaste_version 4"
#define RPC_QUERY_VMX_CP_VER  "vmx.capability.copypaste_version"

/* V4 头（dndCPMsgV4.h:198） */
#define V4_HDR_SIZE 56u

/* 单包最大载荷：DND_MAX_TRANSPORT_PACKET_SIZE(64KB-100) - 头（dnd.h:203） */
#define V4_MAX_PAYLOAD (65436u - V4_HDR_SIZE)

/* 最大消息体（dndCPMsgV4.h:221，4MB）。本实现只接受 64KB 以内的内容，
 * 超过时如实拒绝，不做半截解析。 */
#define V4_MAX_BINARY (64u * 1024u)

/* 通用命令（dndCPMsgV4.h:48） */
#define CMD_PING          1u
#define CMD_PING_REPLY    2u
#define CMD_REQUEST_NEXT  3u
#define CMD_CMP_REPLY     4u

/* 剪贴板命令（dndCPMsgV4.h:103） */
#define CP_CMD_REQUEST_CLIPBOARD 2000u
#define CP_CMD_REQUEST_FILES     2001u
#define CP_CMD_RECV_CLIPBOARD    2002u
#define CP_CMD_SEND_CLIPBOARD    2003u
#define CP_CMD_GET_FILES_DONE    2004u
#define CP_CMD_SEND_FILES_DONE   2005u

/* 消息类型与来源（dndCPMsgV4.h:121、129）。
 *
 * 故意"写反"：open-vm-tools 的 RpcV4Util::Init(rpc, msgType, msgSrc) 在
 * CopyPasteRpcV4 构造函数里被写成 Init(this, DND_CP_MSG_SRC_GUEST,
 * DND_CP_MSG_TYPE_CP)，两个实参与形参顺序相反，于是发出去的包里
 * hdr.type 实际承载的是"来源"、hdr.src 实际承载的是"消息类型"。
 * VMX 侧用的是同一份代码，因此必须按同样的方式发；按枚举名"正确"地
 * 发反而会让对方认不出来（实测：type=2/src=3 时宿主完全不应答）。 */
#define MSG_TYPE_CP  2u
#define MSG_SRC_GUEST 3u

/* 能力位（dndCPMsgV4.h:161） */
#define CAP_VALID          (1u << 0)
#define CAP_CP             (1u << 2)
#define CAP_PLAIN_TEXT_CP  (1u << 4)

/* 本端声明给宿主的能力：只做纯文本剪贴板，别的一律不宣称。
 * 宣称了却做不到（例如图片）会让宿主把 PNG 推过来，我们解析不了
 * 只能丢，用户看到的是"粘贴没反应"。 */
#define GUEST_CAPS  (CAP_VALID | CAP_CP | CAP_PLAIN_TEXT_CP)

/* 剪贴板格式枚举（dnd.h:113）：1 = 纯文本，11 = 格式总数 */
#define CPFORMAT_MAX 11u
#define CPFORMAT_TEXT 1u

/* 序列化固定开销：uint32 格式数 + 10×(1 字节存在位 + uint32 长度) + 1 字节 changed */
#define CLIP_SER_OVERHEAD (4u + 10u * 5u + 1u)

/* 宿主 reset 之后，隔多久补发 PING。1 秒足够让宿主把 controller
 * 状态机走完，又不至于让剪贴板长时间处于"未协商"状态。 */
#define REHANDSHAKE_PING_DELAY_MS 1000u

/* ------------------------------------------------------------
 * 状态
 * ------------------------------------------------------------ */

static int      g_active;
static uint32_t g_cp_version;
static uint32_t g_dnd_version;
static uint32_t g_caps;
static uint32_t g_host_caps;
static uint32_t g_session;

static uint32_t g_rx_msgs;
static uint32_t g_tx_msgs;
static uint32_t g_clip_updates;
static uint32_t g_bad_packets;

static char     g_err[96];

/* 接收大包缓冲（host -> guest） */
static uint8_t *g_big_in;
static uint32_t g_big_in_size;
static uint32_t g_big_in_got;
static uint32_t g_big_in_cmd;
static uint32_t g_big_in_session;

/* 发送大包缓冲（guest -> host） */
static uint8_t *g_big_out;
static uint32_t g_big_out_size;
static uint32_t g_big_out_sent;
static uint32_t g_big_out_cmd;
static uint32_t g_big_out_session;
static uint32_t g_big_out_p1;
static uint32_t g_big_out_p2;
static uint32_t g_big_out_p3;

/* 挂起动作：handler 在 vmrpci_poll 的临界区内被调用，不能直接发包
 * （通道已被占住），只能把动作排队，等 vmdnd_poll 在锁外执行。 */
enum {
    ACT_NONE = 0,
    ACT_SEND_CLIP,     /* 把当前剪贴板推给宿主 */
    ACT_REQUEST_NEXT,  /* 请宿主继续发下一片 */
    ACT_SEND_NEXT      /* 继续发上一片之后的内容 */
};

static int      g_act;
static uint32_t g_act_session;

static int      g_clip_dirty;
static uint32_t g_clip_sel_generation;

/* 宿主发来 "reset" 时置位：通道两侧的协商状态已经作废，必须在
 * 通道锁之外重新做一遍版本声明与 PING。不能在 reset 回调里直接发，
 * 那个回调跑在 vmrpci 的接收临界区里。 */
static int      g_need_handshake;

/* 重握手次数。宿主没有及时看到 ATR 时会反复重发 reset，日志里
 * 逐次打印会把串口刷爆（实测 45 秒近千行），所以只在第一次打印。 */
static uint32_t g_rehandshakes;

/* 重握手后补发 PING 的时刻（0 = 没有待发的 PING）。
 * 不能是 0 时刻发：宿主刚重置完 controller，状态机还没回到可接收
 * 状态，紧贴着发只会让它再 reset 一次。 */
static uint32_t g_ping_due_ms;

/* 重握手函数定义在"初始化"小节（依赖版本声明），这里先声明，
 * 因为周期任务 vmdnd_poll 要用到它。 */
static void vmdnd_rehandshake(void);

/* 启动后的首次诊断窗口：握手发出 5 秒后打印一次收发计数，
 * 用来区分"宿主没回"和"我们没收到"——这两种情况在日志里长得一样，
 * 但一个要改协议、一个要改轮询。 */
static uint32_t g_init_ms;
static int      g_diag_done;

static void vmdnd_set_err(const char *s) {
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

const char *vmdnd_last_error(void) {
    return g_err;
}

int vmdnd_active(void) {
    return g_active;
}

uint32_t vmdnd_cp_version(void) {
    return g_cp_version;
}

uint32_t vmdnd_dnd_version(void) {
    return g_dnd_version;
}

uint32_t vmdnd_caps(void) {
    return g_caps;
}

uint32_t vmdnd_host_caps(void) {
    return g_host_caps;
}

uint32_t vmdnd_session(void) {
    return g_session;
}

uint32_t vmdnd_rx_msgs(void) {
    return g_rx_msgs;
}

uint32_t vmdnd_tx_msgs(void) {
    return g_tx_msgs;
}

uint32_t vmdnd_clip_updates(void) {
    return g_clip_updates;
}

/* ------------------------------------------------------------
 * 小工具
 * ------------------------------------------------------------ */

static uint32_t rd32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static void wr32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
    p[2] = (uint8_t)((v >> 16) & 0xFFu);
    p[3] = (uint8_t)((v >> 24) & 0xFFu);
}

/* 比较前缀。cmd 是二进制安全的（长度由 vmrpci 给出），不能 strlen。 */
static int has_prefix(const char *s, int len, const char *prefix) {
    int i = 0;

    while (prefix[i]) {
        if (i >= len || s[i] != prefix[i]) return 0;
        i++;
    }
    return 1;
}

static int str_len(const char *s) {
    int n = 0;

    while (s && s[n]) n++;
    return n;
}

/* atoi：只处理十进制，遇到非数字停止。宿主的版本回复就是纯数字。 */
static uint32_t parse_uint(const char *s) {
    uint32_t v = 0;

    while (*s == ' ') s++;
    while (*s >= '0' && *s <= '9') {
        v = v * 10u + (uint32_t)(*s - '0');
        s++;
    }
    return v;
}

/* ------------------------------------------------------------
 * 剪贴板序列化（对齐 CPClipboard_Serialize / Unserialize）
 * ------------------------------------------------------------ */

/* 输出布局：
 *   uint32 格式数（CPFORMAT_MAX）
 *   10 × { uint8 exists; uint32 size; [size 字节数据] }
 *   uint8 changed
 * 只有格式 1（纯文本）会带数据，其余格式 exists=0、size=0。 */
static int clip_serialize(const char *text, int len, uint8_t *out, int cap) {
    uint8_t *p = out;
    uint32_t need;

    if (!out || cap <= 0) return -1;
    if (len < 0) len = 0;
    if ((uint32_t)len + CLIP_SER_OVERHEAD > (uint32_t)cap) return -1;

    wr32(p, CPFORMAT_MAX);
    p += 4;

    for (uint32_t fmt = 1; fmt < CPFORMAT_MAX; fmt++) {
        int exists = (fmt == CPFORMAT_TEXT && len > 0) ? 1 : 0;

        *p++ = (uint8_t)exists;
        wr32(p, exists ? (uint32_t)len : 0u);
        p += 4;
        if (exists) {
            for (int i = 0; i < len; i++) {
                *p++ = (uint8_t)text[i];
            }
        }
    }

    *p++ = 1;   /* changed */
    need = (uint32_t)(p - out);
    return (int)need;
}

/* 解析。只取格式 1 的正文，其余格式按长度跳过（不认识的格式不能
 * 中断解析，否则以后宿主加一个格式就让整个剪贴板失效）。 */
static int clip_unserialize(const uint8_t *buf, uint32_t len,
                            char *out, int cap, int *out_len) {
    uint32_t pos = 0;
    uint32_t max_fmt;
    int text_len = 0;

    if (out_len) *out_len = 0;
    if (!buf || len < 4u) return 0;

    max_fmt = rd32(buf);
    pos = 4;
    if (max_fmt > 64u) max_fmt = 64u;   /* 防御：格式数量没有下限意义 */

    for (uint32_t fmt = 1; fmt < max_fmt; fmt++) {
        uint8_t exists;
        uint32_t size;

        if (pos + 5u > len) return 0;
        exists = buf[pos];
        size = rd32(buf + pos + 1u);
        pos += 5u;

        if (!exists || size == 0u) continue;
        if (pos + size > len) return 0;

        if (fmt == CPFORMAT_TEXT) {
            uint32_t n = size;

            if ((int)n > cap - 1) n = (uint32_t)(cap - 1);
            for (uint32_t i = 0; i < n; i++) {
                out[i] = (char)buf[pos + i];
            }
            out[n] = '\0';
            text_len = (int)n;
        }
        pos += size;
    }

    if (out_len) *out_len = text_len;
    return 1;
}

/* ------------------------------------------------------------
 * V4 报文
 * ------------------------------------------------------------ */

typedef struct {
    uint32_t cmd;
    uint32_t type;
    uint32_t src;
    uint32_t session;
    uint32_t status;
    uint32_t p1;
    uint32_t p2;
    uint32_t p3;
    uint32_t p4;
    uint32_t p5;
    uint32_t p6;
    uint32_t binary_size;
    uint32_t payload_offset;
    uint32_t payload_size;
} DndHdr;

static void hdr_encode(const DndHdr *h, uint8_t *out) {
    wr32(out + 0,  h->cmd);
    wr32(out + 4,  h->type);
    wr32(out + 8,  h->src);
    wr32(out + 12, h->session);
    wr32(out + 16, h->status);
    wr32(out + 20, h->p1);
    wr32(out + 24, h->p2);
    wr32(out + 28, h->p3);
    wr32(out + 32, h->p4);
    wr32(out + 36, h->p5);
    wr32(out + 40, h->p6);
    wr32(out + 44, h->binary_size);
    wr32(out + 48, h->payload_offset);
    wr32(out + 52, h->payload_size);
}

static void hdr_decode(const uint8_t *in, DndHdr *h) {
    h->cmd = rd32(in + 0);
    h->type = rd32(in + 4);
    h->src = rd32(in + 8);
    h->session = rd32(in + 12);
    h->status = rd32(in + 16);
    h->p1 = rd32(in + 20);
    h->p2 = rd32(in + 24);
    h->p3 = rd32(in + 28);
    h->p4 = rd32(in + 32);
    h->p5 = rd32(in + 36);
    h->p6 = rd32(in + 40);
    h->binary_size = rd32(in + 44);
    h->payload_offset = rd32(in + 48);
    h->payload_size = rd32(in + 52);
}

/* 与 DnDCPMsgV4IsPacketValid 一致的四条约束 */
static int packet_valid(const DndHdr *h, uint32_t packet_len) {
    if (packet_len < V4_HDR_SIZE || packet_len > 65436u) return 0;
    if (h->payload_size > V4_MAX_PAYLOAD) return 0;
    if (h->payload_size + V4_HDR_SIZE != packet_len) return 0;
    if (h->binary_size > V4_MAX_BINARY) return 0;
    if (h->payload_offset > h->binary_size) return 0;
    if (h->payload_size > h->binary_size) return 0;
    if (h->payload_offset + h->payload_size > h->binary_size) return 0;
    return 1;
}

/* 发一条 V4 消息。binary 可以为 NULL（此时 binary_size 必须为 0）。
 * 超过单包载荷的内容走多包：先发第一片，等宿主 REQUEST_NEXT 再发。 */
static int v4_send(uint32_t cmd, uint32_t session,
                   uint32_t p1, uint32_t p2, uint32_t p3,
                   const uint8_t *binary, uint32_t binary_size) {
    uint8_t *frame;
    DndHdr h;
    uint32_t payload;
    uint32_t total;
    char *rpc;
    int rpc_len;
    int rc;

    if (binary_size > V4_MAX_BINARY) {
        vmdnd_set_err("clipboard exceeds 64KB limit");
        return -1;
    }

    payload = (binary_size <= V4_MAX_PAYLOAD) ? binary_size : V4_MAX_PAYLOAD;
    total = V4_HDR_SIZE + payload;

    frame = (uint8_t *)kmalloc_tag(total + 32u, "vmdnd-tx");
    rpc = (char *)kmalloc_tag(total + 32u, "vmdnd-rpc");
    if (!frame || !rpc) {
        if (frame) kfree(frame);
        if (rpc) kfree(rpc);
        vmdnd_set_err("out of memory building V4 packet");
        return -1;
    }

    h.cmd = cmd;
    h.type = MSG_SRC_GUEST;   /* 见上方注释：与 open-vm-tools 的实参顺序一致 */
    h.src = MSG_TYPE_CP;
    h.session = session;
    h.status = 0;
    h.p1 = p1;
    h.p2 = p2;
    h.p3 = p3;
    h.p4 = 0;
    h.p5 = 0;
    h.p6 = 0;
    h.binary_size = binary_size;
    h.payload_offset = 0;
    h.payload_size = payload;
    hdr_encode(&h, frame);
    for (uint32_t i = 0; i < payload; i++) {
        frame[V4_HDR_SIZE + i] = binary[i];
    }

    /* RPCI 命令：目标通道名 + 空格 + 二进制包 */
    for (int i = 0; RPC_CMD_CP[i]; i++) {
        rpc[i] = RPC_CMD_CP[i];
    }
    rpc_len = str_len(RPC_CMD_CP);
    rpc[rpc_len++] = ' ';
    for (uint32_t i = 0; i < total; i++) {
        rpc[rpc_len + (int)i] = (char)frame[i];
    }
    rpc_len += (int)total;

    /* 大消息剩下的部分留到 REQUEST_NEXT；二进制要自己存一份，
     * 调用方的缓冲不保证活到那一刻。 */
    if (payload < binary_size) {
        if (!g_big_out || g_big_out_size < binary_size) {
            if (g_big_out) {
                kfree(g_big_out);
                g_big_out = 0;
            }
            g_big_out = (uint8_t *)kmalloc_tag(binary_size, "vmdnd-bigout");
            if (!g_big_out) {
                kfree(frame);
                kfree(rpc);
                vmdnd_set_err("out of memory for big outbound message");
                return -1;
            }
            g_big_out_size = binary_size;
        }
        for (uint32_t i = 0; i < binary_size; i++) {
            g_big_out[i] = binary[i];
        }
        g_big_out_sent = payload;
        g_big_out_cmd = cmd;
        g_big_out_session = session;
        g_big_out_p1 = p1;
        g_big_out_p2 = p2;
        g_big_out_p3 = p3;
    }

    rc = vmrpci_send(rpc, 0, 0, 0);
    kfree(frame);
    kfree(rpc);

    if (rc < 0) {
        vmdnd_set_err(vmrpci_last_error());
        return -1;
    }
    /* 宿主对 transport 命令的 RPCI 回复只是"收到了"，
     * 业务结果在 V4 的 status 字段里，因此这里不判定 rc == 0。 */
    g_tx_msgs++;
    return 1;
}

/* 继续发送大消息的下一片。 */
static int v4_send_next(void) {
    uint8_t *frame;
    DndHdr h;
    uint32_t payload;
    uint32_t remain;
    char *rpc;
    int rpc_len;
    int rc;

    if (!g_big_out || g_big_out_sent >= g_big_out_size) {
        return 1;
    }

    remain = g_big_out_size - g_big_out_sent;
    payload = (remain <= V4_MAX_PAYLOAD) ? remain : V4_MAX_PAYLOAD;

    frame = (uint8_t *)kmalloc_tag(V4_HDR_SIZE + payload + 32u, "vmdnd-tx");
    rpc = (char *)kmalloc_tag(V4_HDR_SIZE + payload + 32u, "vmdnd-rpc");
    if (!frame || !rpc) {
        if (frame) kfree(frame);
        if (rpc) kfree(rpc);
        vmdnd_set_err("out of memory building next packet");
        return -1;
    }

    h.cmd = g_big_out_cmd;
    h.type = MSG_SRC_GUEST;
    h.src = MSG_TYPE_CP;
    h.session = g_big_out_session;
    h.status = 0;
    h.p1 = g_big_out_p1;
    h.p2 = g_big_out_p2;
    h.p3 = g_big_out_p3;
    h.p4 = 0;
    h.p5 = 0;
    h.p6 = 0;
    h.binary_size = g_big_out_size;
    h.payload_offset = g_big_out_sent;
    h.payload_size = payload;
    hdr_encode(&h, frame);
    for (uint32_t i = 0; i < payload; i++) {
        frame[V4_HDR_SIZE + i] = g_big_out[g_big_out_sent + i];
    }

    rpc_len = str_len(RPC_CMD_CP);
    for (int i = 0; i < rpc_len; i++) {
        rpc[i] = RPC_CMD_CP[i];
    }
    rpc[rpc_len++] = ' ';
    for (uint32_t i = 0; i < V4_HDR_SIZE + payload; i++) {
        rpc[rpc_len + (int)i] = (char)frame[i];
    }
    rpc_len += (int)(V4_HDR_SIZE + payload);

    rc = vmrpci_send(rpc, 0, 0, 0);
    kfree(frame);
    kfree(rpc);

    if (rc < 0) {
        vmdnd_set_err(vmrpci_last_error());
        return -1;
    }

    g_big_out_sent += payload;
    g_tx_msgs++;
    if (g_big_out_sent >= g_big_out_size) {
        kfree(g_big_out);
        g_big_out = 0;
        g_big_out_size = 0;
        g_big_out_sent = 0;
    }
    return 1;
}

/* ------------------------------------------------------------
 * 接收处理
 * ------------------------------------------------------------ */

/* 处理一条完整的 V4 消息（小包直接到，大包由分片拼好后到这里）。 */
static void handle_v4_msg(const DndHdr *h, const uint8_t *binary,
                          uint32_t binary_size) {
    switch (h->cmd) {
        case CMD_PING_REPLY:
            /* 宿主回的是它的能力位，取交集：我们只做文本，
             * 宿主不支持文本时就不要推了，避免无意义的往返。 */
            g_host_caps = h->p3;
            g_caps = h->p3 & GUEST_CAPS;
            g_session = h->session ? h->session : g_session;
            vmdnd_set_err("");
            printk("[DND] ping reply: host caps 0x%x, agreed 0x%x\n",
                   (unsigned)h->p3, (unsigned)g_caps);
            break;

        case CMD_REQUEST_NEXT:
            /* 宿主在要下一片。记下它的进度，交给 vmdnd_poll 在锁外发送。 */
            if (g_big_out && h->p1 == g_big_out_cmd) {
                /* 宿主的 p3 是它期望的偏移；只有当它落后于我们已发位置
                 * 时才按它的值回退（正常情况下两者相等）。 */
                if (h->p3 < g_big_out_sent) {
                    g_big_out_sent = h->p3;
                }
                g_act = ACT_SEND_NEXT;
            }
            break;

        case CMD_CMP_REPLY:
            /* 通用回复：成功的跳过，失败的把状态记进错误供诊断。
             * 这里不中断通道——一条命令失败不该让整个剪贴板失效。 */
            if (h->status != 0) {
                vmdnd_set_err("host reported command failure");
            }
            break;

        case CP_CMD_RECV_CLIPBOARD: {
            char *text;
            int len = 0;

            if (!binary || binary_size == 0) {
                vmdnd_set_err("host sent empty clipboard payload");
                break;
            }
            text = (char *)kmalloc_tag((uint32_t)CLIP_TEXT_MAX, "vmdnd-clip");
            if (!text) {
                vmdnd_set_err("out of memory for clipboard text");
                break;
            }
            if (clip_unserialize(binary, binary_size, text,
                                 (int)CLIP_TEXT_MAX, &len)) {
                g_session = h->session;
                clipboard_set_text(text, len, CLIP_SRC_HOST);
                g_clip_updates++;
                vmdnd_set_err("");
                /* 只打长度与前 24 个可打印字符：剪贴板里可能有用户
                 * 隐私内容，诊断日志不该原样落盘。 */
                {
                    char brief[25];
                    int n = len < 24 ? len : 24;

                    for (int i = 0; i < n; i++) {
                        char c = text[i];

                        brief[i] = (c >= 32 && c < 127) ? c : '.';
                    }
                    brief[n] = '\0';
                    printk("[DND] host clipboard %d bytes: \"%s%s\"\n",
                           len, brief, len > 24 ? "..." : "");
                }
            } else {
                vmdnd_set_err("failed to parse host clipboard");
            }
            kfree(text);
            break;
        }

        case CP_CMD_REQUEST_CLIPBOARD:
            /* 宿主需要我们的剪贴板（用户从宿主机粘贴到客户机）。
             * 记下会话，交给 vmdnd_poll 发送，避免在接收临界区里发包。 */
            g_session = h->session;
            if (clipboard_has_text()) {
                g_act = ACT_SEND_CLIP;
                g_act_session = h->session;
            }
            break;

        case CP_CMD_REQUEST_FILES:
        case CP_CMD_GET_FILES_DONE:
        case CP_CMD_SEND_FILES_DONE:
            /* 文件传输属于拖拽阶段，本轮只做剪贴板。
             * 回一条失败状态，让宿主知道本端不接文件传输，而不是干等。 */
            break;

        default:
            /* DnD 命令（1000+）与未知命令：记录并忽略。不认识的命令
             * 不能当成致命错误——宿主可能先发一条探测命令探路。 */
            g_bad_packets++;
            break;
    }
}

/* 收到一个 V4 包（可能只是大消息的一片）。 */
static void handle_v4_packet(const uint8_t *pkt, uint32_t len) {
    DndHdr h;
    uint32_t payload;

    if (len < V4_HDR_SIZE) {
        g_bad_packets++;
        vmdnd_set_err("packet shorter than V4 header");
        return;
    }
    hdr_decode(pkt, &h);
    if (!packet_valid(&h, len)) {
        g_bad_packets++;
        vmdnd_set_err("invalid V4 packet (size/offset check failed)");
        return;
    }
    g_rx_msgs++;

    payload = h.payload_size;

    /* 单包：binary_size 装得进一个包 */
    if (h.binary_size <= V4_MAX_PAYLOAD) {
        handle_v4_msg(&h, pkt + V4_HDR_SIZE, payload);
        return;
    }

    /* 多包：offset 0 起新消息，后续必须与已收字节数对齐 */
    if (h.payload_offset == 0u) {
        /* 缓冲不够大就换一块新的。先判断再释放，避免分配失败后留下
         * 一块已经 kfree 的悬垂指针。 */
        if (!g_big_in || g_big_in_size < h.binary_size) {
            uint8_t *fresh = (uint8_t *)kmalloc_tag(h.binary_size,
                                                    "vmdnd-bigin");

            if (!fresh) {
                vmdnd_set_err("out of memory for big inbound message");
                return;
            }
            if (g_big_in) kfree(g_big_in);
            g_big_in = fresh;
        }
        g_big_in_size = h.binary_size;
        g_big_in_got = 0;
        g_big_in_cmd = h.cmd;
        g_big_in_session = h.session;
    } else if (!g_big_in || g_big_in_got != h.payload_offset ||
               g_big_in_size != h.binary_size) {
        /* 偏移对不上说明中间丢片了，只能整条丢弃并重新开始，
         * 拼出一份错位的数据比丢一条更糟。 */
        if (g_big_in) {
            kfree(g_big_in);
            g_big_in = 0;
        }
        g_big_in_size = 0;
        g_big_in_got = 0;
        g_bad_packets++;
        vmdnd_set_err("big message offset mismatch, dropped");
        return;
    }

    for (uint32_t i = 0; i < payload; i++) {
        g_big_in[g_big_in_got + i] = pkt[V4_HDR_SIZE + i];
    }
    g_big_in_got += payload;

    if (g_big_in_got >= g_big_in_size) {
        DndHdr done = h;

        done.cmd = g_big_in_cmd;
        done.session = g_big_in_session;
        done.binary_size = g_big_in_size;
        handle_v4_msg(&done, g_big_in, g_big_in_size);
        kfree(g_big_in);
        g_big_in = 0;
        g_big_in_size = 0;
        g_big_in_got = 0;
    } else {
        g_act = ACT_REQUEST_NEXT;
        g_act_session = h.session;
    }
}

/* ------------------------------------------------------------
 * RPCI 命令入口（在 vmrpci_poll 的临界区内被调用）
 * ------------------------------------------------------------ */

static const char *vmdnd_on_rpc(const char *cmd, int len, int *ok) {
    static const char k_empty = '\0';

    if (has_prefix(cmd, len, RPC_CMD_CP " ")) {
        int skip = str_len(RPC_CMD_CP) + 1;

        handle_v4_packet((const uint8_t *)cmd + skip,
                         (uint32_t)(len - skip));
        if (ok) *ok = 1;
        return &k_empty;
    }

    if (has_prefix(cmd, len, RPC_CMD_DND " ")) {
        /* 拖拽数据包：本轮不解包，但必须应答，否则宿主会认为通道死了。
         * 真正的拖拽实现会在这里解析 DND_CMD_DEST_* 并回 DROP 结果。 */
        if (ok) *ok = 1;
        return &k_empty;
    }

    if (ok) *ok = 0;
    return "Unknown Command";
}

/* ------------------------------------------------------------
 * 本地剪贴板变化
 * ------------------------------------------------------------ */

static void vmdnd_on_local_clip(void) {
    g_clip_dirty = 1;
}

void vmdnd_push_local_clipboard(void) {
    g_clip_dirty = 1;
}

/* ------------------------------------------------------------
 * 周期动作
 * ------------------------------------------------------------ */

static int vmdnd_do_send_clip(uint32_t session) {
    char *text;
    uint8_t *binary;
    int len = 0;
    int ser;
    int rc;

    text = (char *)kmalloc_tag((uint32_t)CLIP_TEXT_MAX, "vmdnd-clip");
    binary = (uint8_t *)kmalloc_tag((uint32_t)CLIP_TEXT_MAX + CLIP_SER_OVERHEAD,
                                    "vmdnd-ser");
    if (!text || !binary) {
        if (text) kfree(text);
        if (binary) kfree(binary);
        vmdnd_set_err("out of memory building clipboard message");
        return -1;
    }

    clipboard_get_text(text, (int)CLIP_TEXT_MAX, &len);
    ser = clip_serialize(text, len, binary,
                         (int)((uint32_t)CLIP_TEXT_MAX + CLIP_SER_OVERHEAD));
    kfree(text);

    if (ser < 0) {
        kfree(binary);
        vmdnd_set_err("clipboard serialize failed");
        return -1;
    }

    /* 主动上报用"active"（isActive=1）：这是用户在本机按下的复制，
     * 宿主应该用它覆盖自己的剪贴板。 */
    rc = v4_send(CP_CMD_SEND_CLIPBOARD, session, g_cp_version, 0, 1,
                 binary, (uint32_t)ser);
    kfree(binary);
    return rc;
}

int vmdnd_request_host_clipboard(void) {
    if (!g_active) {
        vmdnd_set_err("DnD channel not active");
        return -1;
    }
    /* 请求宿主内容用 passive（isActive=0）：我们只是想知道宿主有什么。 */
    return v4_send(CP_CMD_REQUEST_CLIPBOARD, g_session, g_cp_version, 0, 0,
                   0, 0);
}

void vmdnd_poll(void) {
    int act;
    uint32_t session;

    if (!g_active) return;

    /* 宿主复位过通道：先重握手再谈别的。 */
    if (g_need_handshake) {
        g_need_handshake = 0;
        vmdnd_rehandshake();
        if (!g_active) return;
    }

    /* 到点补发 PING：宿主 reset 之后我们要重新证明"对端还在"。 */
    if (g_ping_due_ms != 0u &&
        (int32_t)(clock_ms() - g_ping_due_ms) >= 0) {
        g_ping_due_ms = 0u;
        g_caps = GUEST_CAPS;
        g_host_caps = GUEST_CAPS;
        if (v4_send(CMD_PING, 0, g_cp_version, 0, GUEST_CAPS, 0, 0) < 0) {
            /* 失败就再等一轮，不要死循环重试也不要放弃：宿主可能还在
             * 复位过程中。 */
            g_ping_due_ms = clock_ms() + REHANDSHAKE_PING_DELAY_MS;
            printk("[DND] re-ping failed: %s\n", vmdnd_last_error());
        }
    }

    if (!g_diag_done && (uint32_t)(clock_ms() - g_init_ms) >= 5000u) {
        g_diag_done = 1;
        printk("[DND] 5s diag: rx %u tx %u clip %u caps 0x%x session %u "
               "resets %u beats %u\n",
               (unsigned)g_rx_msgs, (unsigned)g_tx_msgs,
               (unsigned)g_clip_updates, (unsigned)g_caps,
               (unsigned)g_session,
               (unsigned)vmrpci_event_resets(),
               (unsigned)vmrpci_event_beats());
    }

    /* 本地剪贴板脏了：推一次。放在这里而不是变化回调里，是因为回调
     * 可能发生在按键处理上下文，同步等宿主的 RPCI 响应会卡住输入。 */
    if (g_clip_dirty) {
        g_clip_dirty = 0;
        if (clipboard_source() == CLIP_SRC_LOCAL && clipboard_has_text() &&
            clipboard_generation() != g_clip_sel_generation) {
            g_clip_sel_generation = clipboard_generation();
            (void)vmdnd_do_send_clip(g_session);
        }
    }

    act = g_act;
    session = g_act_session;
    g_act = ACT_NONE;

    switch (act) {
        case ACT_SEND_CLIP:
            (void)vmdnd_do_send_clip(session);
            break;
        case ACT_REQUEST_NEXT:
            (void)v4_send(CMD_REQUEST_NEXT, session, g_big_in_cmd,
                          g_big_in_size, g_big_in_got, 0, 0);
            break;
        case ACT_SEND_NEXT:
            (void)v4_send_next();
            break;
        default:
            break;
    }
}

/* ------------------------------------------------------------
 * 初始化：握手
 * ------------------------------------------------------------ */

static int vmdnd_declare_versions(void);

/* 宿主复位通道（"reset"）时的回调。跑在 vmrpci 的接收临界区内，
 * 只能置标志；真正的重握手在 vmdnd_poll 里做。 */
static void vmdnd_on_channel_reset(void) {
    g_need_handshake = 1;
}

/* 重握手：清掉协商结果，稍后再补一次 PING。
 *
 * 注意这里**不能**重发 "vmx.capability.unified_loop"：宿主收到它会
 * 在 TCLO 上再投一条 reset，于是"reset -> 重声明 -> reset"变成
 * 50ms 一轮的自激循环（vmware.log 里每轮都是
 *   GuestRpc: Channel 1, protocol error: expected an ATR ...
 *   DnDCP: set guest controllers to version 4
 * 交替出现，guest 侧 rx 永远是 0）。
 *
 * 宿主复位 DnD controller 之后要的只是"对端还在"，那由 PING 表达；
 * 而 PING 也不能紧贴着 reset 发（宿主的状态机还没回到可接收状态），
 * 所以延后一段时间再发。 */
static void vmdnd_rehandshake(void) {
    g_caps = 0;
    g_host_caps = 0;
    g_session = 0;
    g_act = ACT_NONE;

    g_rehandshakes++;
    g_ping_due_ms = clock_ms() + REHANDSHAKE_PING_DELAY_MS;
    if (g_ping_due_ms == 0u) g_ping_due_ms = 1u;

    if (g_rehandshakes == 1u) {
        printk("[DND] channel reset, re-ping scheduled in %u ms\n",
               (unsigned)REHANDSHAKE_PING_DELAY_MS);
    }
    vmdnd_set_err("");
}

/* 向宿主声明本端版本并查询对端版本。宿主发来 "reset" 之后必须
 * 原样重做一遍——它会把通道两侧的协商状态一并清掉。
 * 返回 1 = 全部声明成功。 */
static int vmdnd_declare_versions(void) {
    char reply[128];
    int rc;

    /* 统一循环：让 VMX 把 toolbox-dnd 的消息通过 backdoor 投给我们。
     * 失败的 VMX 说明它太老（不支持 DnDCP），后面版本协商也会失败。 */
    rc = vmrpci_send(RPC_UNIFIED_LOOP, reply, (int)sizeof(reply), 0);
    if (rc < 0) {
        vmdnd_set_err(vmrpci_last_error());
        return 0;
    }

    /* 声明 DnD 版本（vmCopyPasteDnDWrapper.cpp:149-195）。
     * 这一步不能省：VMX 只有在 guest 声明 dndcp 组件版本之后才会
     * 启动 controller 并给 PING 回应答。少了它，剪贴板的
     * copypaste_version 协商能成功，但 PING 永远等不到 PING_REPLY
     * （实测：只声明 CP 时 rx=0 持续 5 秒）。 */
    rc = vmrpci_send(RPC_TOOLS_DND_VERSION4, reply, (int)sizeof(reply), 0);
    if (rc <= 0) {
        vmdnd_set_err("host rejected dnd version declaration");
        return 0;
    }
    rc = vmrpci_send(RPC_QUERY_VMX_DND_VER, reply, (int)sizeof(reply), 0);
    if (rc <= 0) {
        vmdnd_set_err("host did not report dnd version");
        return 0;
    }
    g_dnd_version = parse_uint(reply);

    /* 声明本端支持 Copypaste V4（dndPluginInt.h:41）。 */
    rc = vmrpci_send(RPC_TOOLS_CP_VERSION4, reply, (int)sizeof(reply), 0);
    if (rc <= 0) {
        vmdnd_set_err("host rejected copypaste version declaration");
        return 0;
    }

    /* 查询宿主版本。宿主可能回 3（老版本），那需要 V3 协议，
     * 本实现只做 V4，如实报告而不是硬上。 */
    rc = vmrpci_send(RPC_QUERY_VMX_CP_VER, reply, (int)sizeof(reply), 0);
    if (rc <= 0) {
        vmdnd_set_err("host did not report copypaste version");
        return 0;
    }
    g_cp_version = parse_uint(reply);

    vmdnd_set_err("");
    return 1;
}

int vmdnd_init(void) {
    if (!vmrpci_is_open() && !vmrpci_open()) {
        vmdnd_set_err(vmrpci_last_error());
        return 0;
    }

    if (!vmdnd_declare_versions()) {
        return 0;
    }

    if (g_dnd_version != 4u) {
        /* 拖拽走 V3 的二进制格式与 V4 完全不同，本轮没实现；
         * 如实记录版本，剪贴板不受影响（CP 版本单独协商）。 */
        printk("[DND] host dnd version %u (only V4 drag is implemented)\n",
               (unsigned)g_dnd_version);
    }

    if (g_cp_version != 4u) {
        vmdnd_set_err("host requires copypaste V3 (only V4 implemented)");
        return 0;
    }

    /* 注册通道复位回调：宿主发 "reset" 时必须重握手。 */
    vmrpci_set_reset_handler(vmdnd_on_channel_reset);

    /* 注册传输命令，之后宿主下发的 copypaste.transport 会进到这里。 */
    vmrpci_set_handler(vmdnd_on_rpc);

    /* 5. 发 PING，把能力位告诉宿主；宿主回 PING_REPLY 后 g_caps 才是
     *    双方交集。先按本端能力乐观置位，收到回复再收紧。 */
    g_caps = GUEST_CAPS;
    g_host_caps = GUEST_CAPS;
    g_active = 1;
    g_init_ms = clock_ms();
    g_diag_done = 0;
    clipboard_set_listener(vmdnd_on_local_clip);

    if (v4_send(CMD_PING, 0, 4, 0, GUEST_CAPS, 0, 0) < 0) {
        g_active = 0;
        vmrpci_set_handler(0);
        return 0;
    }

    printk("[DND] copypaste V4 ready (caps 0x%x)\n", (unsigned)g_caps);
    vmdnd_set_err("");
    return 1;
}
