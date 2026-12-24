/* ============================================================
 * vmguest.h - VMware 客户机集成（backdoor 端口 + vmmouse + 时间同步）
 * ------------------------------------------------------------
 * 这不是把 open-vm-tools 的用户态进程搬进来：那套东西依赖 glib、
 * X11、pthread 与一整套 Linux 兼容层，在自研内核上不成立。这里实现
 * 的是它依赖的**协议子集**，全部在内核内完成：
 *
 *   1. backdoor 端口（0x5658，magic 0x564D5868）—— 所有 VMware 客户机
 *      集成的物理通路：客户机把命令号写进 ECX 低 16 位、参数写进 EBX，
 *      然后对端口执行一条 in 指令，宿主机在 VMX 里应答。
 *   2. vmmouse 绝对指针（ABSPOINTER_STATUS/DATA/COMMAND）—— 光标由
 *      宿主机给绝对坐标，不再依赖 PS/2 相对位移累加，鼠标跟手且不会
 *      在窗口边缘漂移。
 *   3. 时间同步（BDOOR_CMD_GETTIMEFULL）—— 取宿主 UTC 写回 CMOS RTC。
 *
 * 协议常量来自 open-vm-tools 的 backdoor_def.h 与 Linux 主线的
 * drivers/input/mouse/vmmouse.c（两者对寄存器布局的描述一致）。
 * ============================================================ */

#ifndef VMGUEST_H
#define VMGUEST_H

#include <stdint.h>

/* 探测 backdoor。返回 1 = 确实运行在 VMware 下（EBX 仍是 magic 且
 * GETVERSION 给出了非全 1 的版本号）。QEMU/KVM 的 TCG 没有这个端口，
 * 对未映射端口执行 in 会读回全 1，因此这里会如实返回 0。 */
int vmguest_probe(void);

/* 是否已确认在 VMware 下 */
int vmguest_present(void);

/* backdoor 版本号（GETVERSION）与硬件版本（GETHWVERSION） */
uint32_t vmguest_version(void);
uint32_t vmguest_hw_version(void);

/* 从宿主取时间写回 RTC。返回 1 成功。
 * 失败原因写进 vmguest_last_error()。 */
int vmguest_time_sync(void);

/* 诊断：最近一次时间同步的原始寄存器与最终采纳的秒值。
 * 任一指针可为 NULL。 */
void vmguest_time_raw(uint32_t *out_ebx, uint32_t *out_ecx,
                      uint32_t *out_edx, int64_t *out_sec);

/* vmmouse：启用后接管指针（主动停用 PS/2 相对设备，避免双路重复）。 */
int  vmguest_mouse_enable(void);
void vmguest_mouse_disable(void);
int  vmguest_mouse_active(void);

/* 每帧调用：把 vmmouse 队列里积压的数据包转成统一鼠标事件。
 * 未启用 vmmouse 时是空操作。 */
void vmguest_mouse_poll(void);

/* 周期任务：每秒最多做一次时间同步（宿主时间会漂）。 */
void vmguest_tick(void);

/* 高频空闲轮询：把宿主发来的 RPCI 命令（拖拽/剪贴板）取走并处理。
 * 内部节流到 5ms；登录界面、终端读行、GUI 主循环都应调用它。 */
void vmguest_poll(void);

/* 初始化：探测 + 尝试启用 vmmouse + 首次校时。返回 1 = 在 VMware 下。 */
int vmguest_init(void);

/* 最近一次失败原因（静态字符串，可安全打印）；无错误返回空串 */
const char *vmguest_last_error(void);

/* 诊断计数：vmmouse 收到的包数、时间同步成功次数 */
uint32_t vmguest_mouse_packets(void);
uint32_t vmguest_time_syncs(void);

#endif /* VMGUEST_H */
