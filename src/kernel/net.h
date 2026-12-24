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

/* POST：与 GET 共用同一条客户端实现（重定向、chunked、TLS 校验
 * 只有一份代码）。auth 传 Bearer 后面的 token，不带 "Bearer " 前缀；
 * body 是 JSON 文本，长度由调用方给出（不假设 NUL 结尾）。
 * SNS 客户端的注册与 ack 走这条。 */
int net_http_post(const char *url, const char *body, int body_len,
                  const char *ctype, const char *auth,
                  char *out, int cap, int *status_out, int insecure);

/* 带 Bearer token 的 GET：SNS 拉取消息用（服务端的 GET 路由）。 */
int net_http_get_auth(const char *url, const char *auth,
                      char *out, int cap, int *status_out, int insecure);

/* ============================================================
 * 异步 HTTP 任务（GUI 浏览器专用）
 * ------------------------------------------------------------
 * 请求放在独立内核任务里执行，GUI 主循环每帧轮询状态，不再被
 * DNS / TCP / TLS 的等待循环冻住。
 *
 *   net_http_job_start()  提交请求，返回 0 = 已启动，1 = 已排队
 *                         （旧请求被取消，退出后自动接力），-1 = 失败
 *   net_http_job_poll()   每帧调用；返回 RUNNING 继续等待，返回 DONE
 *                         时 *code / *len / *err 有效并把状态复位为 IDLE
 *   net_http_job_cancel() 主动取消当前请求
 *   net_http_job_state()  只读当前状态，供标题栏显示"加载中"
 *
 * out 缓冲由调用方持有，必须一直有效到 poll 返回 DONE。
 * 并发约束：网卡与 TCP/TLS 都是全局单实例，因此同一时刻只有一个
 * 任务在跑；后到的请求覆盖 pending 槽并取消前一个。
 * ============================================================ */
enum {
    NET_HTTP_JOB_IDLE    = 0,
    NET_HTTP_JOB_RUNNING = 1,
    NET_HTTP_JOB_DONE    = 2,
    NET_HTTP_JOB_FAILED  = 3
};

int net_http_job_state(void);
int net_http_job_start(const char *url, char *out, int cap, int insecure);
int net_http_job_poll(int *code, int *len, int *err);
void net_http_job_cancel(void);

/* 等待循环内部使用：只有请求任务自己看得到取消位。 */
int net_http_job_should_cancel(void);

/* ============================================================
 * 通用异步请求队列（外链脚本 / 图片 / 任意资源）
 * ------------------------------------------------------------
 * 与主页面共用同一个后台任务出口：网络栈只有一套 TCP/TLS 全局状态，
 * 所有请求必须串行。ticket 是 0..NET_ASYNC_QUEUE-1 的槽位号，
 * 提交后由调用方每帧 net_async_state() 轮询，完成时 net_async_take()
 * 取走结果并释放槽位。
 *
 * 返回：submit 成功返回 ticket(>=0)，队列满或参数非法返回 -1。
 * take 返回的状态是 NET_ASYNC_DONE / NET_ASYNC_FAILED。
 * cancel_all 用于"新导航"：排队项直接作废，执行项尽快退出。
 * ============================================================ */
#define NET_ASYNC_QUEUE_MAX 8

enum {
    NET_ASYNC_FREE    = 0,
    NET_ASYNC_PENDING = 1,
    NET_ASYNC_RUNNING = 2,
    NET_ASYNC_DONE    = 3,
    NET_ASYNC_FAILED  = 4
};

enum {
    NET_ASYNC_GET   = 0,
    NET_ASYNC_RANGE = 1,
    /* POST：SNS 客户端的注册 / ack。请求体与 Bearer token 都拷进
     * 请求槽（定长，不走动态分配）：异步任务运行期间调用方的栈
     * 早就退掉了，指针不能留。 */
    NET_ASYNC_POST  = 2,
    /* 带 Bearer 的 GET：SNS 拉取消息用。不能拿 POST 冒充——
     * 服务端的 GET 路由不认 POST，会直接 404。 */
    NET_ASYNC_GET_AUTH = 3
};

int  net_async_submit(int kind, const char *url, uint32_t offset,
                      uint32_t length, char *out, int cap, int insecure);

/* 异步 POST。body 与 auth 会被拷进请求槽，调用方可以立刻复用缓冲。 */
int  net_async_submit_post(const char *url, const char *body, int body_len,
                           const char *auth, char *out, int cap,
                           int insecure);

/* 带 Bearer token 的异步 GET。 */
int  net_async_submit_get_auth(const char *url, const char *auth,
                               char *out, int cap, int insecure);

int  net_async_state(int ticket);
int  net_async_take(int ticket, int *code, int *len, uint32_t *total);
void net_async_release(int ticket);
void net_async_cancel_all(void);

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

/* ============================================================
 * SNTP 网络授时
 * ------------------------------------------------------------
 * 校时在独立的内核任务里执行（DNS + UDP 往返最长几秒），GUI 只
 * 轮询状态，不参与等待，鼠标与动画不会被冻住。
 *
 * 失败时任务会自动按顺序尝试内置候选：
 *   ntp.aliyun.com / time.cloud.tencent.com / ntp.tuna.tsinghua.edu.cn
 * 主服务器由调用方给出（默认 ntp.ntsc.ac.cn，国家授时中心）。
 *
 *   net_ntp_start()  0 = 已启动；-1 = 正在运行；-2 = 网络未就绪；
 *                    -3 = 无法创建后台任务
 *   net_ntp_state()  0 = 进行中（或尚未启动）；1 = 成功；
 *                    负值 = NET_NTP_ERR_*
 *   net_ntp_unix()   成功时的 Unix 秒（UTC）
 *   net_ntp_rtt_ms() 最近一次成功的往返毫秒数
 *   net_ntp_server_used() 实际成功的服务器名（可能来自候选表）
 * ============================================================ */
#define NET_NTP_ERR_NET     (-1)
#define NET_NTP_ERR_DNS     (-2)
#define NET_NTP_ERR_SEND    (-3)
#define NET_NTP_ERR_TIMEOUT (-4)
#define NET_NTP_ERR_REPLY   (-5)

int  net_ntp_start(const char *server);
int  net_ntp_state(void);
int64_t net_ntp_unix(void);
int  net_ntp_rtt_ms(void);
const char *net_ntp_server_used(void);

/* ============================================================
 * 协议栈下沉（Track 01）
 * ------------------------------------------------------------
 * 网卡驱动与 DMA 描述符环留在内核，ARP / ICMP / UDP / DNS 的报文
 * 处理搬到 ring3 的 netd 服务：
 *
 *   - 内核收到帧后按以太类型与 IP 协议号分发：
 *     ARP 由内核处理一份（TCP 客户端需要 ARP 表），同时转发给服务；
 *     ICMP / UDP 只进服务队列，内核不再解析；
 *     TCP 仍走内核协议栈，浏览器与 HTTP 客户端不受影响。
 *   - 服务通过 SYS_NET_SEND 发送自己封装好的完整以太帧。
 *   - net_ping / net_dns_resolve 在服务在线时改走 RPC，语义不变。
 *
 * 开关由 kernel/shell 在 netd 启动成功后置位；关闭时行为与旧版
 * 完全一致（内核处理全部协议）。
 * ============================================================ */
void net_set_offload(int on);
int  net_offload_enabled(void);

/* 取一帧已分发到服务的以太帧；返回帧长，0 = 队列空。 */
int net_offload_recv(uint8_t *buf, int cap);

/* 发送一整帧以太帧；返回发送字节数，负值 = 失败。 */
int net_offload_send(const uint8_t *frame, int len);

/* 把当前网卡 MAC 拷进 out（6 字节）。 */
void net_offload_mac(uint8_t out[6]);

/* 因队列满而丢弃的帧数（审计用）。 */
uint32_t net_offload_dropped(void);

#endif /* NET_H */
