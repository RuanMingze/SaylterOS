/* ============================================================
 * net.h - 有线网络：E1000 驱动 + TCP/IP 协议栈 + 命令行客户端
 * ------------------------------------------------------------
 * 设计约束：
 *   1. 内核是单地址空间、协作式调度，网络栈用同步轮询实现，
 *      不注册中断，避免与 PIC 级联/EOI 的既有约定纠缠；
 *   2. 无 libc、无浮点：所有校验和与时间换算都是整数运算；
 *   3. 收发缓冲区全部走静态 BSS 或 kmalloc，不碰 VBE backbuffer
 *      （0xA00000）与内核堆（0x400000..0xA00000）；
 *   4. 输出到屏幕的字符串必须是纯 ASCII。
 *
 * 分层：
 *   E1000(legacy RX/TX 描述符环) -> Ethernet -> ARP -> IPv4
 *   -> ICMP/UDP(DNS)/TCP(客户端) -> HTTP/1.1 -> shell 命令
 * ============================================================ */

#ifndef NET_H
#define NET_H

#include <stdint.h>

/* ---------- 网络配置与统计 ----------
 * IPv4 地址统一使用主机字节序（0x0A00020F = 10.0.2.15），
 * 只有在写入报文时才通过 htonl32 转成网络字节序。 */
struct NetInfo {
    int      initialized;      /* net_init 已经跑过一次（不代表成功） */
    int      present;          /* 找到并初始化了 E1000 */
    int      link_up;
    uint16_t vendor_id;
    uint16_t device_id;
    uint8_t  bus;
    uint8_t  slot;
    uint8_t  func;
    uint64_t mmio_base;

    uint8_t  mac[6];

    uint32_t ip;
    uint32_t netmask;
    uint32_t gateway;
    uint32_t dns;

    uint32_t speed_mbps;

    uint32_t rx_packets;
    uint32_t tx_packets;
    uint32_t rx_bytes;
    uint32_t tx_bytes;
    uint32_t rx_errors;
    uint32_t tx_errors;

    uint32_t arp_requests;
    uint32_t arp_replies;
    uint32_t arp_misses;
    uint32_t ip_rx;
    uint32_t ip_tx;
    uint32_t icmp_rx;
    uint32_t icmp_tx;
    uint32_t udp_rx;
    uint32_t udp_tx;
    uint32_t tcp_rx;
    uint32_t tcp_tx;
};

/* 探测并初始化网卡。成功返回 0；没有找到网卡返回 -1；
 * 找到但初始化失败返回 -2。可重复调用，第一次的结果会被缓存。 */
int net_init(void);

/* 网卡是否可用（已找到且链路已就绪） */
int net_ready(void);

/* 飞行模式：开启后所有网络收发与"已连接"判定都视为关闭。
 * 控制中心面板提供开关；不影响已配置的静态地址。 */
int  net_flight(void);
void net_set_flight(int on);

struct NetInfo *net_info(void);

/* 修改静态 IPv4 配置（主机字节序）。参数为 0 表示保持原值。 */
void net_set_config(uint32_t ip, uint32_t netmask, uint32_t gateway, uint32_t dns);

/* 毫秒级单调时钟（TSC 校准，PIT 提供基准） */
uint32_t net_now_ms(void);

/* 微秒级单调时钟：用于呈现阶段的分段耗时统计。
 * 32 位微秒约 71 分钟回绕，图形会话内的差值计算不受影响。 */
uint32_t net_now_us(void);

/* 点分十进制转换。成功返回 1。 */
int net_parse_ipv4(const char *text, uint32_t *out);
void net_format_ipv4(uint32_t ip, char out[16]);
void net_format_mac(const uint8_t mac[6], char out[18]);

/* 轮询网卡：处理所有已到达的报文（ARP/ICMP/UDP/TCP 内部回调）。
 * 阻塞式 API 在等待期间会反复调用它。 */
void net_poll(void);

/* ARP 解析：把 IP 解析成 MAC，超时返回 0 */
int net_arp_resolve(uint32_t ip, uint8_t mac_out[6], uint32_t timeout_ms);

/* ICMP echo。成功返回 1 并给出往返毫秒数。 */
int net_ping(uint32_t ip, uint32_t timeout_ms, uint32_t *rtt_ms);

/* DNS A 记录查询。host 可以是点分十进制字面量（直接返回）。 */
int net_dns_resolve(const char *host, uint32_t *ip_out, uint32_t timeout_ms);

/* TCP 客户端。
 *   connect 成功返回 0；
 *   send 返回已发送字节数，失败 -1；
 *   recv 返回 >0 字节数、0 表示对端关闭、-1 表示超时/错误。 */
int  net_tcp_connect(uint32_t ip, uint16_t port, uint32_t timeout_ms);
int  net_tcp_send(const void *data, uint32_t len, uint32_t timeout_ms);
int  net_tcp_recv(void *buf, uint32_t buflen, uint32_t timeout_ms);
void net_tcp_close(void);

/* TCP 服务端（WebDAV 使用）。
 *
 * 协议栈仍然只有一条同步执行流：net_tcp_listen 登记端口后，收到的
 * SYN 会被分配到一个固定的 4 槽连接池并回 SYN|ACK；调用方用
 * net_tcp_server_active/readable 轮询，不需要 accept 阻塞。
 * 每个连接有独立的 16KB 接收环，HTTP 请求体按块读取，不会把整段
 * 上传缓存在内存里。
 *
 * 错误语义：
 *   net_tcp_server_recv  >0 字节数，0 当前无数据，-1 连接已关闭；
 *   net_tcp_server_send  ==len 成功，-1 失败；
 *   net_tcp_server_active 只对已建立（或半关闭）的连接返回 1。 */
#define NET_TCP_SERVER_MAX 4
/* 同时监听的端口数：WebDAV(8080)、远程控制(8443)、站点(80/443) 并存。 */
#define NET_TCP_LISTEN_MAX 4

int  net_tcp_listen(uint16_t port);
/* 带所有者版本的监听：同一端口只允许同一个进程重复监听；
 * 被其他进程占用时返回 -1（不会悄悄抢走别人的端口）。 */
int  net_tcp_listen_ex(uint16_t port, int owner_pid);
void net_tcp_unlisten(void);
/* 只关闭某一个端口：另一个服务的监听与会话不受影响。 */
void net_tcp_unlisten_port(uint16_t port);
int  net_tcp_listen_port(void);
/* 服务端连接槽的本地端口（accept 时校验归属）。 */
int  net_tcp_server_local_port(int conn);

/* 槽位是否存放着一个已建立/半关闭的服务端连接 */
int  net_tcp_server_active(int conn);
/* 是否有待读取数据或对端已关闭（可用于轮询） */
int  net_tcp_server_readable(int conn);
int  net_tcp_server_recv(int conn, void *buf, uint32_t buflen);
int  net_tcp_server_send(int conn, const void *data, uint32_t len,
                         uint32_t timeout_ms);
void net_tcp_server_close(int conn);
void net_tcp_server_peer(int conn, uint32_t *ip_out, uint16_t *port_out);
int  net_tcp_server_count(void);

/* HTTP/HTTPS GET（GUI 浏览器）。
 * out/cap 是响应体缓冲（建议 >= 64KB），头部会在缓冲内就地前移覆盖。
 * status_out 返回 HTTP 状态码（拿不到时为 0），ctype_out 返回 Content-Type。
 * 返回响应体长度；< 0 见下面的 NET_HTTP_ERR_*。
 * 支持 http:// 与 https://；不跟随重定向，不发送 Accept-Encoding。
 * insecure != 0 时跳过证书验证（“仍然继续”），默认走 net_http_get。 */
#define NET_HTTP_ERR_CONNECT     (-1)
#define NET_HTTP_ERR_HEADERS     (-2)
#define NET_HTTP_ERR_TLS_VERIFY  (-3)
#define NET_HTTP_ERR_TLS         (-4)
#define NET_HTTP_ERR_RANGE       (-5)

int net_http_get(const char *url, char *out, int cap, int *status_out,
                 char *ctype_out, int ctype_cap);
int net_http_get_ex(const char *url, char *out, int cap, int *status_out,
                    char *ctype_out, int ctype_cap, int insecure);

/* HTTP Range GET。
 *
 * 只请求 [offset, offset+len) 这一段，服务器必须返回 206 Partial
 * Content；返回 200（忽略 Range）时返回 NET_HTTP_ERR_RANGE，调用方
 * 应判定该镜像源不可按需读取。
 *
 * out/cap 同时用于接收响应头与正文，cap 必须至少为 len + 2048。
 * status_out 返回 HTTP 状态码；total_out 返回 Content-Range 里的
 * 资源总字节数（拿不到时为 0）。
 * 返回正文长度；负值见 NET_HTTP_ERR_*。 */
int net_http_get_range(const char *url, uint32_t offset, uint32_t len,
                       uint8_t *out, int cap, int *status_out,
                       uint32_t *total_out, int insecure);

/* ---------- shell 命令入口 ---------- */
void netcmd_ip(const char *args);
void netcmd_curl(const char *args);
void netcmd_ping(const char *args);
void netcmd_nslookup(const char *args);

#endif /* NET_H */
