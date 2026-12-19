/* ============================================================
 * tty_host.h - TTY Shell 宿主能力（console / diag / sys / net）
 * ------------------------------------------------------------
 * slyz3_tty.c 负责虚拟机生命周期与 133–140 的屏幕/按键原语；
 * 本模块负责 141 起的 Shell 级宿主调用：
 *
 *   console.*  整行读写、尺寸、命令历史
 *   diag.*     只读快照（进程/内存/服务/CPU/GPU/网卡/磁盘）
 *   sys.*      内核态动作（电源、注册表、裸扇区、自检、Shell 选择）
 *   net.*      接口配置、DNS、ping、HTTP 下载
 *
 * 拆成独立文件的原因：这些调用会把 task / mem / net / gpu / sgds /
 * process 六个子系统拖进来，塞在解释器文件里会让"VM 管线"和
 * "数据采集"混在一起，任何一侧改动都要重读整份文件。
 *
 * 分发约定：ttyhost_sys 返回 1 表示本模块处理了该调用号，
 * 返回 0 表示不认识，交给 slyz3_tty.c 继续处理。
 * ============================================================ */

#ifndef TTY_HOST_H
#define TTY_HOST_H

#include <stdint.h>

#include "slyz3.h"

/* 宿主分发入口，返回 1 = 已处理，0 = 未处理。 */
int ttyhost_sys(struct Slyz3Vm *vm, uint16_t id,
                struct SlyzVal *args, uint16_t argc,
                struct SlyzVal *ret);

/* 阻塞读一整行（带回显与退格），返回字节数。
 * prompt 可以为 NULL。Ctrl+C 会清空当前行并把 ctrl_c 置 1。
 * 终端宿主与 Shell 应用共用同一份实现：行编辑行为只有一处，
 * 不会出现"run 里能退格、Shell 里不能"这种不一致。 */
int ttyhost_read_line(const char *prompt, char *out, int cap, int *ctrl_c);

/* 当前会话 uid（0 = root）。登录前没有用户时按 root 处理，
 * 与内核 Shell 的默认权限保持一致；sys.sector / sys.registry
 * 写操作与 os.uid 都用它做权限判断。 */
int ttyhost_uid(void);

#endif /* TTY_HOST_H */
