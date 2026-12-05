/* ============================================================
 * install_marker.h - 安装标记扇区读写（内核侧）
 * ============================================================ */

#ifndef SAYLTER_KERNEL_INSTALL_MARKER_H
#define SAYLTER_KERNEL_INSTALL_MARKER_H

#include "../include/install_marker.h"

#ifdef __cplusplus
extern "C" {
#endif

/* 当前启动盘是否带 SLYINST2 安装介质标记。
 * 成功时填充 out，并额外确认 blk 后端是 USB（避免把目标盘当安装源）。 */
int install_marker_media_present(struct InstallMarker *out);

/* 目标盘是否带 SLYSET02 首次启动标记（非 FAILED）。 */
int install_marker_setup_present(struct InstallMarker *out);

/* LBA8191 旧格式 "SLYBMODE" 的启动模式；无标记返回 0。 */
int install_marker_legacy_gui(void);

/* 清空当前启动盘的 LBA8190 / LBA8191（首次启动参数已应用后调用）。 */
void install_marker_clear_boot_disk(void);

/* 把首次启动参数写到 IDE 目标盘 LBA8190，并同步旧的 LBA8191 标记。 */
int install_marker_write_target(const struct InstallMarker *m);

#ifdef __cplusplus
}
#endif

#endif /* SAYLTER_KERNEL_INSTALL_MARKER_H */
