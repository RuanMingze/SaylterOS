/* ============================================================
 * vmrpci.h - VMware 客户机 RPCI 消息通道（backdoor 第 2 层）
 * ------------------------------------------------------------
 * 这一层不是猜出来的：字段布局、命令号、状态位、回复格式全部来自
 * 下载到 third_party/open-vm-tools 的源码，对应关系如下：
 *
 *   lib/include/backdoor_def.h     端口 0x5658 / 0x5659、命令号
 *   lib/include/guest_msg_def.h    MESSAGE_TYPE_*、MESSAGE_STATUS_*
 *   lib/message/message.c          Open/Send/Receive/Close 的寄存器用法
 *   lib/backdoor/backdoorGcc64.c   低带宽 inl、高带宽 rep outsb/insb
 *   lib/backdoor/backdoor.c        hb 调用前把 dx 低半设成 0x5659
 *   lib/include/rpcout.h           RPCI_PROTOCOL_NUM = 'RPCI'
 *   lib/rpcOut/rpcout.c            请求格式、回复 "1 "/"0 " 前缀
 *   lib/rpcIn/rpcin.c              宿主按第一个空格切命令名
 *   lib/include/vmware/guestrpc/tclodefs.h  通道名 toolbox-dnd
 *
 * 为什么不用 vsock：DnD/剪贴板在 open-vm-tools 里走的是
 * services/plugins/dndcp/dndGuest/dndCPTransportGuestRpc.cpp，
 * 也就是 GuestRpc（backdoor 消息通道），整份 dndcp 目录里没有一处
 * 引用 VMCI/vsock。vsock 只在 HGFS 的服务器端与新版 guestRpc 的
 * 可选端口（975/976）里出现，不是拖拽/剪贴板的前提。
 *
 * 与 vmguest.c 的分工：
 *   vmguest.c  4 个通用寄存器的能力（版本、时间、vmmouse）
 *   vmrpci.c   6 个寄存器的消息通道（esi/edi 用来传 cookie 与缓冲地址）
 * 两者共用同一个 backdoor 端口，但寄存器用法不同，独立实现更清楚。
 * ============================================================ */

#ifndef VMRPCI_H
#define VMRPCI_H

#include <stdint.h>

/* 打开一个 RPCI 通道（协议号 'RPCI'）。返回 1 成功。
 * 不在 VMware 下、或宿主拒绝打开时返回 0，原因见 vmrpci_last_error()。 */
int vmrpci_open(void);

/* 关闭通道并释放接收缓冲。重复调用无副作用。 */
void vmrpci_close(void);

/* 通道是否已打开 */
int vmrpci_is_open(void);

/* 同步执行一条 RPCI 命令（宿主执行完才返回）。
 *   cmd       宿主命令，例如 "info-get guestinfo.ip"；
 *             缺少参数的命令会自动补一个尾随空格，老 VMX 需要。
 *   reply     回复正文缓冲（不含 "1 "/"0 " 前缀）；
 *   cap       缓冲容量，至少 1；
 *   out_len   可为 NULL，回填正文长度。
 * 返回 1 = 宿主返回 "1 "（处理成功），0 = 宿主返回 "0 "（拒绝），
 *      -1 = 传输失败（通道打不开、收发失败、超时）。
 * reply 永远以 NUL 结尾，可安全当字符串打印。 */
int vmrpci_send(const char *cmd, char *reply, int cap, int *out_len);

/* 非阻塞收取宿主主动发来的命令（拖拽/剪贴板事件就是从这里进来的）。
 * 返回 1 = 收到一条并写入 buf（NUL 结尾），0 = 当前没有消息，
 *      -1 = 通道错误（已置错误信息）。
 * 收到之后必须调用 vmrpci_reply() 应答，宿主才会继续下发。 */
int vmrpci_recv(char *buf, int cap, int *out_len);

/* 应答上一条 vmrpci_recv() 收到的命令。
 * ok = 1 回 "1 <body>"，ok = 0 回 "0 <body>"。
 * body 可为 NULL（只回状态）。返回 1 成功，-1 失败。 */
int vmrpci_reply(int ok, const char *body);

/* 诊断计数与最近错误 */
uint32_t vmrpci_tx(void);
uint32_t vmrpci_rx(void);
uint32_t vmrpci_hb_packets(void);
/* TCLO 空包（存在性心跳）成功发送的次数。宿主只有在 TCLO 上见过
 * guest 的消息才会往里投递，所以这个计数应当在启动后持续增长；
 * 它一直为 0 就说明事件通道是死的。 */
uint32_t vmrpci_event_beats(void);
/* 收到宿主 "reset" 命令的次数。宿主在建链和通道复位时都会发它，
 * 上层应当在收到之后重新做一遍版本声明与握手。 */
uint32_t vmrpci_event_resets(void);
const char *vmrpci_last_error(void);

/* 宿主发来 "reset" 时的回调。回调在通道临界区内执行，
 * 不允许在里面发 RPCI 命令（会把锁自己挡死），只能置标志，
 * 真正的重握手放到下一个周期里做。 */
typedef void (*VmRpciResetHandler)(void);
void vmrpci_set_reset_handler(VmRpciResetHandler handler);

/* 探测 + 打开（vmguest_init 里调用）。不在 VMware 下返回 0。 */
int vmrpci_init(void);

/* 周期任务：把宿主积压的消息取出来交给回调（DnD 层注册）。
 * 回调返回应答正文（可为 NULL），由本函数统一按 "1 <body>" 回复。
 * 没有注册回调时只做"丢弃并应答空"，避免宿主队列堵死。 */
typedef const char *(*VmRpciHandler)(const char *cmd, int len, int *ok_out);
void vmrpci_set_handler(VmRpciHandler handler);

/* 每帧/每秒调用：最多取 VMRPCI_RECV_BUDGET 条，处理完即回。 */
void vmrpci_poll(void);

#endif /* VMRPCI_H */
