/* ============================================================
 * fwcfg.h - QEMU fw_cfg（固件配置）只读访问
 * ------------------------------------------------------------
 * 用途：宿主侧通过
 *   -fw_cfg name=opt/saylter/autorun,string=https://ruanftrix.cn/
 * 传入启动参数，内核读出来做自动化（开机自动打开浏览器等）。
 *
 * 边界：fw_cfg 是 QEMU 提供的虚拟设备，真实硬件上不存在。
 * 所有接口在设备缺失时安全返回失败，不影响正常启动。
 * 只读、无堆分配、无浮点。
 * ============================================================ */

#ifndef FWCFG_H
#define FWCFG_H

#include <stdint.h>

/* fw_cfg 是否可用（按 "QEMU" 签名判定，结果内部缓存）。 */
int fwcfg_present(void);

/* 按名字读取一个字符串项（opt/... 或 etc/...）。
 * 成功返回去掉尾部空白的长度（>0），失败返回 -1。
 * out 总以 '\0' 结尾；超长内容会被截断到 cap-1。 */
int fwcfg_get_string(const char *name, char *out, int cap);

#endif /* FWCFG_H */
