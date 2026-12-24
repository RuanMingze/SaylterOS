/* ============================================================
 * vmci.h - VMware VMCI 设备（vsock 的物理地基）
 * ------------------------------------------------------------
 * 为什么必须做：宿主投递拖拽/剪贴板事件走的是 **vsock**，而不是
 * backdoor 消息通道。实测证据（VMware Workstation 17.5）：
 *
 *   vmware.log: GuestRpcSendTimedOut: message to toolbox-dnd timed out.
 *
 * 我们已经把 backdoor 的 RPCI 与 TCLO 两条通道都打开了，宿主仍然超时
 * —— 因为现代 guestRpc 优先连 guest 的 vsock 端口 975/976
 * （open-vm-tools lib/include/vmware/guestrpc/tclodefs.h:59），
 * 连不上就直接判超时，不回退 backdoor。
 *
 * vsock 建立在 VMCI 之上，VMCI 是一个 PCI 设备（15AD:0740）：
 *   - 控制面：datagram（本文件阶段 1 实现）
 *   - 数据面：queue pair（阶段 2）
 *
 * 寄存器与协议常量来源：
 *   open-vm-tools lib/include/vmci_defs.h
 *   Linux include/linux/vmw_vmci_defs.h（third_party/linux-vmw_vmci/）
 *   Linux drivers/misc/vmw_vmci/vmci_guest.c（收发流程）
 * ============================================================ */

#ifndef VMCI_H
#define VMCI_H

#include <stdint.h>

/* 探测设备并完成初始化：映射 BAR、能力检查、取到本机 context id。
 * 返回 1 成功。不在 VMware 下（或设备不存在）返回 0。 */
int vmci_init(void);

/* 设备是否已就绪 */
int vmci_present(void);

/* 本机 VMCI context id（初始化成功后才有效） */
uint32_t vmci_context_id(void);

/* 设备能力位（寄存器 CAPS）与 BAR 类型（0 = MMIO，1 = IO 端口） */
uint32_t vmci_caps(void);
uint32_t vmci_bar_kind(void);

/* 发一条 datagram。dst/src 的 context 与 resource 分开给，
 * payload 可为 NULL（len 为 0）。
 * 返回值：>= 0 表示宿主返回的结果码（0 = VMCI_SUCCESS），< 0 表示本地失败
 * （设备不可用、长度超限、发送异常）。 */
int vmci_send_dg(uint32_t dst_cid, uint32_t dst_res,
                 uint32_t src_cid, uint32_t src_res,
                 const void *payload, uint32_t len);

/* 收一条 datagram（非阻塞）。返回 1 = 收到一条，0 = 队列为空，
 * -1 = 设备错误。收到的头信息写入各 out 参数，payload 拷进 buf。 */
int vmci_recv_dg(uint32_t *out_dst_cid, uint32_t *out_dst_res,
                 uint32_t *out_src_cid, uint32_t *out_src_res,
                 void *buf, uint32_t cap, uint32_t *out_len);

/* 轮询：把设备里积压的 datagram 全部取走并交给回调（可为 NULL 表示丢弃）。
 * 回调返回非 0 表示"已处理"，0 表示"不认识"（会被计数）。 */
typedef int (*VmciDgHandler)(uint32_t src_cid, uint32_t src_res,
                             const void *payload, uint32_t len);
void vmci_set_handler(VmciDgHandler handler);
void vmci_poll(void);

/* 诊断计数 */
uint32_t vmci_tx_count(void);
uint32_t vmci_rx_count(void);
uint32_t vmci_drop_count(void);

const char *vmci_last_error(void);

#endif /* VMCI_H */
