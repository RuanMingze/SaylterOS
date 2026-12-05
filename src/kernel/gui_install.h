/* ============================================================
 * gui_install.h - 全屏 GUI 安装向导
 * ============================================================ */

#ifndef SAYLTER_GUI_INSTALL_H
#define SAYLTER_GUI_INSTALL_H

#include "../include/install_marker.h"

#ifdef __cplusplus
extern "C" {
#endif

/* 安装模式入口：正常完成安装后不返回（进入重启）。 */
void gui_install_main(const struct InstallMarker *media);

#ifdef __cplusplus
}
#endif

#endif /* SAYLTER_GUI_INSTALL_H */
