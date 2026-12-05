/* ============================================================
 * saylter_version.h - 系统版本的唯一权威来源
 * ------------------------------------------------------------
 * 版本字符串同时用于：
 *   1. 内核/GUI/shell/User-Agent 的显示；
 *   2. 镜像 LBA18 的版本固化块（build.ps1 读取本文件生成）；
 *   3. 镜像内 C:\etc\version 文件（build.ps1 生成）。
 *
 * 修改版本时只改这里。build.ps1 会解析下面的 #define 并写入镜像，
 * 因此格式必须保持：
 *     #define SAYLTER_VERSION "x.y-zzz"
 * ============================================================ */

#ifndef SAYLTER_VERSION_H
#define SAYLTER_VERSION_H

#define SAYLTER_VERSION        "0.3-RC-home"
#define SAYLTER_VERSION_ARCH   "x86_64"
#define SAYLTER_VERSION_STAGE  "RC"

#endif /* SAYLTER_VERSION_H */
