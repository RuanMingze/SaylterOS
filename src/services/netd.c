/* ============================================================
 * netd.c - ring3 网络服务（Track 01）
 * ------------------------------------------------------------
 * 网络数据面下沉：网卡驱动（MMIO / DMA 描述符环）留在内核，ARP、
 * IPv4、ICMP、UDP、DNS 的报文处理搬到这个 ring3 进程里。内核只做
 * 三件事：
 *
 *   1. 按以太类型与 IP 协议号分发帧（ARP / ICMP / UDP 进服务队列，
 *      TCP 仍由内核处理，浏览器与 HTTP 客户端不受影响）；
 *   2. 提供 SYS_NET_SEND 让服务发送自己封装好的完整以太帧；
 *   3. net_ping / net_dns_resolve 在服务在线时改走 RPC，语义不变。
 *
 * 服务边界：
 *   - 只实现 ARP / ICMP echo / UDP / DNS A 记录。TCP 不在本服务内，
 *     因为它的接收窗口需要 64KB 环形缓冲，属于下一阶段；
 *   - 帧队列由内核维护（深度 8），本服务只做单帧同步收发；
 *   - 所有校验和、字节序转换在这里完成，内核不再重复计算。
 * ============================================================ */

#include <stdint.h>
#include <stddef.h>

#include "saylter_syscall.h"
#include "svc_proto.h"

#define NETD_ETH_HEADER     14u
#define NETD_ARP_BYTES      28u
#define NETD_IP_HEADER      20u
#define NETD_ICMP_HEADER    8u
#define NETD_UDP_HEADER     8u
#define NETD_FRAME_MAX      SAYLTER_NET_FRAME_MAX
#define NETD_ARP_TABLE      8u
#define NETD_DNS_PORT       53u
#define NETD_DNS_LOCAL_PORT 53053u
#define NETD_PING_ID        0x5341u    /* "SA" */

#define NETD_ETH_IPV4       0x0800u
#define NETD_ETH_ARP        0x0806u
#define NETD_ARP_REQUEST    1u
#define NETD_ARP_REPLY      2u
#define NETD_IP_ICMP        1u
#define NETD_IP_UDP         17u
#define NETD_ICMP_ECHO_REQ  8u
#define NETD_ICMP_ECHO_REP  0u

_Static_assert(NETD_FRAME_MAX >= 576u, "MTU 至少 576 字节");

/* ============================================================
 * 系统调用
 * ============================================================ */

static inline uint64_t netd_sys(uint64_t nr, uint64_t a, uint64_t b, uint64_t c) {
    register uint64_t rax __asm__("rax") = nr;
    register uint64_t rdi __asm__("rdi") = a;
    register uint64_t rsi __asm__("rsi") = b;
    register uint64_t rdx __asm__("rdx") = c;

    __asm__ volatile ("int $0x80"
                      : "+r"(rax)
                      : "r"(rdi), "r"(rsi), "r"(rdx)
                      : "rcx", "r11", "memory");
    return rax;
}

static void netd_exit(int code) {
    netd_sys(SYS_EXIT, (uint64_t)(int64_t)code, 0, 0);
    for (;;) {
        __asm__ volatile ("pause");
    }
}

static void netd_yield(void) {
    netd_sys(SYS_YIELD, 0, 0, 0);
}

static uint32_t netd_now_ms(void) {
    return (uint32_t)netd_sys(SYS_UPTIME_MS, 0, 0, 0);
}

/* ============================================================
 * 基础工具
 * ============================================================ */

static void netd_memcpy(void *dst, const void *src, uint32_t n) {
    uint8_t *d = (uint8_t *)dst;
    const uint8_t *s = (const uint8_t *)src;
    for (uint32_t i = 0; i < n; i++) d[i] = s[i];
}

static void netd_memset(void *dst, uint8_t v, uint32_t n) {
    uint8_t *d = (uint8_t *)dst;
    for (uint32_t i = 0; i < n; i++) d[i] = v;
}

static uint32_t netd_strlen(const char *s) {
    uint32_t n = 0;
    while (s && s[n]) n++;
    return n;
}

static uint16_t netd_rd16(const uint8_t *p) {
    return (uint16_t)(((uint16_t)p[0] << 8) | (uint16_t)p[1]);
}

static uint32_t netd_rd32(const uint8_t *p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

static void netd_wr16(uint8_t *p, uint16_t v) {
    p[0] = (uint8_t)(v >> 8);
    p[1] = (uint8_t)(v & 0xFFu);
}

static void netd_wr32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v >> 24);
    p[1] = (uint8_t)((v >> 16) & 0xFFu);
    p[2] = (uint8_t)((v >> 8) & 0xFFu);
    p[3] = (uint8_t)(v & 0xFFu);
}

static uint32_t netd_checksum_accum(const uint8_t *p, uint32_t len, uint32_t sum) {
    while (len > 1u) {
        sum += (uint32_t)(((uint16_t)p[0] << 8) | (uint16_t)p[1]);
        p += 2;
        len -= 2;
    }
    if (len != 0) sum += (uint32_t)((uint16_t)p[0] << 8);
    while (sum >> 16) sum = (sum & 0xFFFFu) + (sum >> 16);
    return sum;
}

static uint16_t netd_checksum_finish(uint32_t sum) {
    while (sum >> 16) sum = (sum & 0xFFFFu) + (sum >> 16);
    return (uint16_t)(~sum & 0xFFFFu);
}

/* ============================================================
 * 全局状态
 * ============================================================ */

static struct SaylterNetInfo g_net;

struct NetdArp {
    uint32_t ip;
    uint8_t  mac[6];
    int      valid;
};

static struct NetdArp g_arp[NETD_ARP_TABLE];

static uint8_t g_tx[NETD_FRAME_MAX];
static uint8_t g_rx[NETD_FRAME_MAX];
static uint8_t g_icmp[256];
static uint8_t g_udp[600];
static uint8_t g_dns_q[512];

static uint16_t g_ip_id = 1;
static uint32_t g_stats_rx;
static uint32_t g_stats_tx;

void netd_process_frame(const uint8_t *frame, uint32_t len);

/* 把队列里的帧全部处理掉，返回处理的帧数。 */
static int drain_frames(void) {
    int64_t n;
    int count = 0;

    while ((n = (int64_t)netd_sys(SYS_NET_RECV, (uint64_t)(uintptr_t)g_rx,
                                  NETD_FRAME_MAX, 0)) > 0) {
        netd_process_frame(g_rx, (uint32_t)n);
        g_stats_rx++;
        count++;
    }
    return count;
}

/* 当前等待的 ICMP echo */
static uint16_t g_ping_seq;
static int      g_ping_done;
static uint32_t g_ping_start;

/* 当前等待的 DNS 响应 */
static uint16_t g_dns_txid;
static int      g_dns_done;
static uint32_t g_dns_result;

/* ============================================================
 * ARP 表
 * ============================================================ */

static void arp_clear(void) {
    netd_memset(g_arp, 0, (uint32_t)sizeof(g_arp));
}

static uint8_t *arp_lookup(uint32_t ip) {
    for (uint32_t i = 0; i < NETD_ARP_TABLE; i++) {
        if (g_arp[i].valid && g_arp[i].ip == ip) return g_arp[i].mac;
    }
    return 0;
}

static void arp_store(uint32_t ip, const uint8_t *mac) {
    int slot = -1;

    for (uint32_t i = 0; i < NETD_ARP_TABLE; i++) {
        if (g_arp[i].valid && g_arp[i].ip == ip) {
            slot = (int)i;
            break;
        }
        if (slot < 0 && !g_arp[i].valid) slot = (int)i;
    }
    if (slot < 0) slot = 0;

    g_arp[slot].ip = ip;
    netd_memcpy(g_arp[slot].mac, mac, 6);
    g_arp[slot].valid = 1;
}

/* ============================================================
 * 以太帧发送
 * ============================================================ */

static int eth_send(const uint8_t *dst_mac, uint16_t type,
                    const uint8_t *payload, uint32_t len) {
    if (len + NETD_ETH_HEADER > NETD_FRAME_MAX) return 0;

    netd_memcpy(g_tx, dst_mac, 6);
    netd_memcpy(g_tx + 6, g_net.mac, 6);
    netd_wr16(g_tx + 12, type);
    netd_memcpy(g_tx + NETD_ETH_HEADER, payload, len);

    int64_t r = (int64_t)netd_sys(SYS_NET_SEND, (uint64_t)(uintptr_t)g_tx,
                                  len + NETD_ETH_HEADER, 0);
    if (r < 0) return 0;
    g_stats_tx++;
    return 1;
}

static void arp_send(uint16_t op, const uint8_t *dst_mac,
                     const uint8_t *dst_ip, const uint8_t *src_ip) {
    uint8_t pkt[NETD_ARP_BYTES];

    netd_wr16(pkt + 0, 1u);            /* 以太网 */
    netd_wr16(pkt + 2, NETD_ETH_IPV4);
    pkt[4] = 6;
    pkt[5] = 4;
    netd_wr16(pkt + 6, op);
    netd_memcpy(pkt + 8, g_net.mac, 6);
    netd_memcpy(pkt + 14, src_ip, 4);
    netd_memcpy(pkt + 18, dst_mac, 6);
    netd_memcpy(pkt + 24, dst_ip, 4);

    eth_send(dst_mac, NETD_ETH_ARP, pkt, NETD_ARP_BYTES);
}

static void arp_send_ip(uint16_t op, const uint8_t *dst_mac,
                        uint32_t dst_ip, uint32_t src_ip) {
    uint8_t d_mac[6];
    uint8_t d_ip[4];
    uint8_t s_ip[4];

    netd_memcpy(d_mac, dst_mac, 6);
    netd_wr32(d_ip, dst_ip);
    netd_wr32(s_ip, src_ip);
    arp_send(op, d_mac, d_ip, s_ip);
}

/* 解析目标 IP 的 MAC。成功返回 1，并把 MAC 拷进 out。 */
static int arp_resolve(uint32_t ip, uint8_t out[6], uint32_t timeout_ms) {
    uint8_t *cached = arp_lookup(ip);
    if (cached) {
        netd_memcpy(out, cached, 6);
        return 1;
    }

    uint8_t bcast[6] = { 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF };
    uint32_t start = netd_now_ms();

    arp_send_ip(NETD_ARP_REQUEST, bcast, ip, g_net.ip);

    for (;;) {
        drain_frames();

        cached = arp_lookup(ip);
        if (cached) {
            netd_memcpy(out, cached, 6);
            return 1;
        }
        if (netd_now_ms() - start >= timeout_ms) return 0;
        netd_yield();
    }
}

/* ============================================================
 * IPv4 发送
 * ============================================================ */

static int ip_send(uint32_t dst_ip, uint8_t proto,
                   const uint8_t *payload, uint32_t len) {
    uint8_t mac[6];
    uint8_t *pkt = g_udp;          /* 复用发送缓冲：IP 头 + 负载 */
    uint32_t total;

    if (len + NETD_IP_HEADER > (uint32_t)sizeof(g_udp)) return 0;
    if (!arp_resolve(dst_ip, mac, 1500u)) return 0;

    pkt[0] = 0x45;
    pkt[1] = 0;
    total = NETD_IP_HEADER + len;
    netd_wr16(pkt + 2, (uint16_t)total);
    netd_wr16(pkt + 4, g_ip_id++);
    netd_wr16(pkt + 6, 0x4000u);   /* DF */
    pkt[8] = 64;                   /* TTL */
    pkt[9] = proto;
    netd_wr16(pkt + 10, 0);
    netd_wr32(pkt + 12, g_net.ip);
    netd_wr32(pkt + 16, dst_ip);
    netd_wr16(pkt + 10, netd_checksum_finish(netd_checksum_accum(pkt, NETD_IP_HEADER, 0)));

    netd_memcpy(pkt + NETD_IP_HEADER, payload, len);
    return eth_send(mac, NETD_ETH_IPV4, pkt, total);
}

/* ============================================================
 * ICMP
 * ============================================================ */

static void icmp_send_echo(uint32_t dst_ip, uint16_t seq) {
    uint32_t n = NETD_ICMP_HEADER + 32u;

    netd_memset(g_icmp, 0, n);
    g_icmp[0] = NETD_ICMP_ECHO_REQ;
    netd_wr16(g_icmp + 4, NETD_PING_ID);
    netd_wr16(g_icmp + 6, seq);
    for (uint32_t i = NETD_ICMP_HEADER; i < n; i++) {
        g_icmp[i] = (uint8_t)('a' + ((i - NETD_ICMP_HEADER) % 26u));
    }
    netd_wr16(g_icmp + 2, netd_checksum_finish(netd_checksum_accum(g_icmp, n, 0)));

    ip_send(dst_ip, NETD_IP_ICMP, g_icmp, n);
}

static void icmp_handle(const uint8_t *pkt, uint32_t len, uint32_t src_ip) {
    if (len < NETD_ICMP_HEADER) return;
    if (netd_checksum_finish(netd_checksum_accum(pkt, len, 0)) != 0) return;

    if (pkt[0] == NETD_ICMP_ECHO_REQ) {
        /* 回复 echo：type 0，id/seq/负载原样带回。 */
        uint32_t n = len;
        if (n > sizeof(g_icmp)) n = sizeof(g_icmp);

        netd_memcpy(g_icmp, pkt, n);
        g_icmp[0] = NETD_ICMP_ECHO_REP;
        g_icmp[2] = 0;
        g_icmp[3] = 0;
        netd_wr16(g_icmp + 2, netd_checksum_finish(netd_checksum_accum(g_icmp, n, 0)));
        ip_send(src_ip, NETD_IP_ICMP, g_icmp, n);
        return;
    }

    if (pkt[0] == NETD_ICMP_ECHO_REP) {
        uint16_t id = netd_rd16(pkt + 4);
        uint16_t seq = netd_rd16(pkt + 6);
        if (id == NETD_PING_ID && seq == g_ping_seq) g_ping_done = 1;
    }
}

/* ============================================================
 * UDP / DNS
 * ============================================================ */

static int udp_send(uint32_t dst_ip, uint16_t src_port, uint16_t dst_port,
                    const uint8_t *data, uint32_t len) {
    if (len + NETD_UDP_HEADER > (uint32_t)sizeof(g_udp)) return 0;

    /* 先构造 UDP 头在 g_icmp 里，再交给 ip_send 拼 IP 头。 */
    netd_wr16(g_icmp + 0, src_port);
    netd_wr16(g_icmp + 2, dst_port);
    netd_wr16(g_icmp + 4, (uint16_t)(NETD_UDP_HEADER + len));
    netd_wr16(g_icmp + 6, 0);
    netd_memcpy(g_icmp + NETD_UDP_HEADER, data, len);

    return ip_send(dst_ip, NETD_IP_UDP, g_icmp, NETD_UDP_HEADER + len);
}

/* DNS 名称编码：把 "a.b.c" 写成 label 序列。返回编码长度，0 = 非法。 */
static uint32_t dns_encode_name(const char *host, uint8_t *out, uint32_t cap) {
    uint32_t oi = 0;
    uint32_t i = 0;

    while (host[i]) {
        uint32_t start = i;
        while (host[i] && host[i] != '.') i++;
        uint32_t n = i - start;
        if (n == 0 || n > 63) return 0;
        if (oi + 1u + n + 1u > cap) return 0;

        out[oi++] = (uint8_t)n;
        for (uint32_t k = 0; k < n; k++) out[oi++] = (uint8_t)host[start + k];
        if (host[i] == '.') i++;
    }
    if (oi + 1u > cap) return 0;
    out[oi++] = 0;
    return oi;
}

static uint32_t dns_build_query(const char *host) {
    uint32_t qlen = 0;

    if (!host || !host[0] || netd_strlen(host) > 200u) return 0;

    netd_memset(g_dns_q, 0, 12);
    netd_wr16(g_dns_q + 0, g_dns_txid);
    netd_wr16(g_dns_q + 2, 0x0100u);   /* 标准查询，期望递归 */
    netd_wr16(g_dns_q + 4, 1u);

    qlen = dns_encode_name(host, g_dns_q + 12, (uint32_t)sizeof(g_dns_q) - 12u - 4u);
    if (qlen == 0) return 0;

    uint32_t off = 12u + qlen;
    netd_wr16(g_dns_q + off, 1u);      /* A */
    netd_wr16(g_dns_q + off + 2u, 1u);  /* IN */
    return off + 4u;
}

/* 跳过 DNS 名称（含压缩指针）。返回新偏移；0 = 越界。 */
static uint32_t dns_skip_name(const uint8_t *pkt, uint32_t len, uint32_t off) {
    while (off < len) {
        uint8_t c = pkt[off];
        if (c == 0) return off + 1u;
        if ((c & 0xC0u) == 0xC0u) return off + 2u;
        off += 1u + (uint32_t)c;
    }
    return 0;
}

static int dns_parse_reply(const uint8_t *pkt, uint32_t len, uint32_t *out_ip) {
    if (len < 12u) return 0;
    if (netd_rd16(pkt + 0) != g_dns_txid) return 0;
    if ((netd_rd16(pkt + 2) & 0x8000u) == 0) return 0;   /* 不是响应 */

    uint32_t qd = netd_rd16(pkt + 4);
    uint32_t an = netd_rd16(pkt + 6);
    uint32_t off = 12u;

    for (uint32_t i = 0; i < qd; i++) {
        off = dns_skip_name(pkt, len, off);
        if (off == 0 || off + 4u > len) return 0;
        off += 4u;
    }

    for (uint32_t i = 0; i < an; i++) {
        off = dns_skip_name(pkt, len, off);
        if (off == 0 || off + 10u > len) return 0;

        uint16_t type = netd_rd16(pkt + off);
        uint16_t klass = netd_rd16(pkt + off + 2u);
        uint16_t rdlen = netd_rd16(pkt + off + 8u);
        off += 10u;

        if (off + rdlen > len) return 0;
        if (type == 1u && klass == 1u && rdlen == 4u) {
            *out_ip = netd_rd32(pkt + off);
            return 1;
        }
        off += rdlen;
    }
    return 0;
}

static void udp_handle(const uint8_t *pkt, uint32_t len) {
    if (len < NETD_UDP_HEADER) return;

    uint16_t dst_port = netd_rd16(pkt + 2);
    uint16_t ulen = netd_rd16(pkt + 4);
    if (ulen < NETD_UDP_HEADER || ulen > len) return;

    if (dst_port == NETD_DNS_LOCAL_PORT) {
        uint32_t ip = 0;
        if (dns_parse_reply(pkt + NETD_UDP_HEADER, ulen - NETD_UDP_HEADER, &ip)) {
            g_dns_result = ip;
            g_dns_done = 1;
        }
    }
}

/* ============================================================
 * 帧分发
 * ============================================================ */

void netd_process_frame(const uint8_t *frame, uint32_t len) {
    if (!frame || len < NETD_ETH_HEADER) return;

    uint16_t type = netd_rd16(frame + 12);
    const uint8_t *payload = frame + NETD_ETH_HEADER;
    uint32_t plen = len - NETD_ETH_HEADER;

    if (type == NETD_ETH_ARP) {
        if (plen < NETD_ARP_BYTES) return;
        uint16_t op = netd_rd16(payload + 6);
        uint32_t sender_ip = netd_rd32(payload + 14);

        arp_store(sender_ip, payload + 8);

        if (op == NETD_ARP_REQUEST && netd_rd32(payload + 24) == g_net.ip) {
            uint8_t reply_mac[6];
            netd_memcpy(reply_mac, payload + 8, 6);
            arp_send_ip(NETD_ARP_REPLY, reply_mac, sender_ip, g_net.ip);
        }
        return;
    }

    if (type != NETD_ETH_IPV4) return;
    if (plen < NETD_IP_HEADER) return;
    if ((payload[0] >> 4) != 4u) return;

    uint32_t ihl = (uint32_t)(payload[0] & 0x0Fu) * 4u;
    if (ihl < NETD_IP_HEADER || ihl > plen) return;

    uint16_t total = netd_rd16(payload + 2);
    if (total < ihl || total > plen) return;
    if (netd_checksum_finish(netd_checksum_accum(payload, ihl, 0)) != 0) return;

    uint32_t dst_ip = netd_rd32(payload + 16);
    if (dst_ip != g_net.ip) return;

    uint32_t src_ip = netd_rd32(payload + 12);
    const uint8_t *body = payload + ihl;
    uint32_t blen = total - ihl;

    if (payload[9] == NETD_IP_ICMP) icmp_handle(body, blen, src_ip);
    else if (payload[9] == NETD_IP_UDP) udp_handle(body, blen);
}

/* ============================================================
 * 同步服务操作
 * ============================================================ */

static int service_ping(uint32_t ip, uint32_t timeout_ms, uint32_t *rtt_ms) {
    g_ping_seq++;
    g_ping_done = 0;
    g_ping_start = netd_now_ms();

    icmp_send_echo(ip, g_ping_seq);

    for (;;) {
        drain_frames();

        if (g_ping_done) {
            if (rtt_ms) *rtt_ms = netd_now_ms() - g_ping_start;
            return 1;
        }
        if (netd_now_ms() - g_ping_start >= timeout_ms) return 0;
        netd_yield();
    }
}

static int service_dns(const char *host, uint32_t timeout_ms, uint32_t *out_ip) {
    if (!host || !host[0] || g_net.dns == 0) return 0;

    g_dns_txid = (uint16_t)(netd_now_ms() ^ 0x5A5Au);
    g_dns_done = 0;
    g_dns_result = 0;

    uint32_t qlen = dns_build_query(host);
    if (qlen == 0) return 0;

    if (!udp_send(g_net.dns, NETD_DNS_LOCAL_PORT, NETD_DNS_PORT, g_dns_q, qlen)) {
        return 0;
    }

    uint32_t start = netd_now_ms();
    for (;;) {
        drain_frames();

        if (g_dns_done) {
            *out_ip = g_dns_result;
            return 1;
        }
        if (netd_now_ms() - start >= timeout_ms) return 0;
        netd_yield();
    }
}

/* ============================================================
 * 协议分发
 * ============================================================ */

static void netd_dispatch(struct SvcMsg *req, struct SvcMsg *rep) {
    rep->magic = SVC_MAGIC;
    rep->version = SVC_VERSION;
    rep->seq = req->seq;
    rep->op = req->op;
    rep->status = 0;
    rep->aux = 0;
    rep->aux2 = 0;

    if (req->magic != SVC_MAGIC || req->version != SVC_VERSION) {
        rep->status = SAYLTER_EINVAL;
        return;
    }

    switch (req->op) {
    case SVC_OP_PING:
        rep->aux = SVC_VERSION;
        rep->aux2 = g_net.present ? 1u : 0u;
        break;

    case SVC_OP_NET_STATUS:
        rep->aux = g_net.ip;
        rep->aux2 = g_net.present ? 1u : 0u;
        break;

    case SVC_OP_NET_PING: {
        uint32_t rtt = 0;
        uint32_t timeout = req->aux ? req->aux : 2000u;
        if (!service_ping(req->arg, timeout, &rtt)) {
            rep->status = SAYLTER_ETIMEDOUT;
            break;
        }
        rep->aux = rtt;
        break;
    }

    case SVC_OP_NET_DNS: {
        uint32_t ip = 0;
        uint32_t timeout = req->aux ? req->aux : 4000u;
        if (!service_dns(req->u.p.path, timeout, &ip)) {
            rep->status = SAYLTER_ETIMEDOUT;
            break;
        }
        rep->aux = ip;
        break;
    }

    case SVC_OP_NET_UDP: {
        uint32_t len = req->aux;
        if (len == 0 || len > SVC_DATA_BYTES) {
            rep->status = SAYLTER_EINVAL;
            break;
        }
        if (!udp_send(req->arg, (uint16_t)req->handle, (uint16_t)req->aux2,
                      req->u.data, len)) {
            rep->status = SAYLTER_EIO;
            break;
        }
        break;
    }

    default:
        rep->status = SAYLTER_EINVAL;
        break;
    }
}

/* ============================================================
 * 入口
 * ============================================================ */

void _start(void) __attribute__((section(".text._start"), noreturn));

void _start(void) {
    struct SaylterMsg inbox;
    struct SvcMsg reply;
    int port;

    netd_memset(&g_net, 0, (uint32_t)sizeof(g_net));
    if ((int64_t)netd_sys(SYS_NET_INFO, (uint64_t)(uintptr_t)&g_net, 0, 0) < 0) {
        netd_exit(1);
    }

    arp_clear();

    port = (int)(int64_t)netd_sys(SYS_PORT_OPEN, 0, 0, 0);
    if (port < 0) netd_exit(2);

    for (;;) {
        int64_t got = (int64_t)netd_sys(SYS_PORT_RECV,
                                       (uint64_t)(uintptr_t)&inbox,
                                       (uint64_t)sizeof(inbox), 0);
        if (got == 1) {
            struct SvcMsg *req = (struct SvcMsg *)inbox.data;

            netd_dispatch(req, &reply);
            netd_sys(SYS_PORT_SEND, inbox.from, (uint64_t)(uintptr_t)&reply,
                     (uint64_t)sizeof(reply));
        }

        netd_yield();
    }
}
