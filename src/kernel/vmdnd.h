/* ============================================================
 * vmdnd.h - VMware 拖拽 / 剪贴板（DnDCP 协议子集）
 * ------------------------------------------------------------
 * 协议来源（全部来自 third_party/open-vm-tools 源码，不是猜的）：
 *
 *   services/plugins/dndcp/dndGuest/dndCPTransportGuestRpc.hpp
 *       通道命令名："copypaste.transport" / "dnd.transport"
 *   services/plugins/dndcp/dndGuestBase/dndPluginInt.h
 *       版本协商命令："tools.capability.copypaste_version N"、
 *       "vmx.capability.copypaste_version"
 *   services/plugins/dndcp/dnd/dndCPMsgV4.h
 *       14×uint32 头、命令号（CP 2000 起）、能力位
 *   services/plugins/dndcp/dnd/dndCPMsgV4.c
 *       单包/多包序列化与校验
 *   services/plugins/dndcp/dnd/dndClipboard.c
 *       剪贴板二进制布局（uint32 格式数 + 每项 1 字节存在位 + uint32 长度）
 *   services/plugins/dndcp/dndGuestBase/dndPluginInt.h
 *       "vmx.capability.unified_loop toolbox-dnd" 是统一循环的入口
 *
 * 本轮实现：双向文本剪贴板。拖拽（文件）需要文件落盘与落点目录，
 * 属于下一阶段；协议里的 DND_CMD_* 已经留好接收分支，不会丢包。
 * ============================================================ */

#ifndef VMDND_H
#define VMDND_H

#include <stdint.h>

/* 初始化：打开 RPCI（若尚未打开）→ 声明 unified_loop → 协商 Copypaste
 * 版本 → 注册传输命令 → 发 PING。返回 1 = 通道就绪。
 * 不在 VMware 下、或宿主不支持 V4 时返回 0，原因见 vmdnd_last_error()。 */
int vmdnd_init(void);

/* 通道是否已就绪（能收宿主事件、能推剪贴板） */
int vmdnd_active(void);

/* 协商结果：宿主 Copypaste 版本、DnD 版本（0 = 未协商） */
uint32_t vmdnd_cp_version(void);
uint32_t vmdnd_dnd_version(void);

/* 与宿主的共同能力位（DND_CP_CAP_*，见 dndCPMsgV4.h） */
uint32_t vmdnd_caps(void);

/* 宿主声明的能力位（未收到 PING_REPLY 时与 vmdnd_caps 相同） */
uint32_t vmdnd_host_caps(void);

/* 当前 Copypaste 会话号（宿主在消息里分配，0 = 尚未分配） */
uint32_t vmdnd_session(void);

/* 统计：收到的宿主消息数、发出的 V4 消息数、同步过的剪贴板块数 */
uint32_t vmdnd_rx_msgs(void);
uint32_t vmdnd_tx_msgs(void);
uint32_t vmdnd_clip_updates(void);

const char *vmdnd_last_error(void);

/* 把本地剪贴板推给宿主（由变化回调置脏，周期任务真正发送）。 */
void vmdnd_push_local_clipboard(void);

/* 主动向宿主请求剪贴板内容（宿主的"被动复制"场景）。 */
int vmdnd_request_host_clipboard(void);

/* 周期任务：处理挂起的发送动作。由 vmguest_tick 调用。 */
void vmdnd_poll(void);

#endif /* VMDND_H */
