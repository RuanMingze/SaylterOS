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
 *
 * SAYLTER_VERSION 是对外版本串：参与镜像 LBA18 版本固化块、
 * C:\etc\version、sfc 完整性校验与网络 User-Agent。改动会波及这些
 * 下游，必须连带回归，不要随手改。
 *
 * SAYLTER_BUILD_NUMBER 是内部构建号，只给 winver / slyzver 展示，
 * 不参与任何校验、协议字段或镜像块。两者互不影响。
 * ============================================================ */

#ifndef SAYLTER_VERSION_H
#define SAYLTER_VERSION_H

#define SAYLTER_VERSION        "0.3-RC-home"
#define SAYLTER_BUILD_NUMBER   "0.3.0.16.3"
#define SAYLTER_VERSION_ARCH   "x86_64"
#define SAYLTER_VERSION_STAGE  "RC"

/* 版本分支名：不同工作树变种的镜像不同（家庭版 / 专业版 / 嵌入式版）。
 * 只用于 winver / slyzver 展示与许可文案，不参与任何校验或协议字段。
 * 推进其它变种时改这一行即可，不要动 SAYLTER_VERSION。 */
#define SAYLTER_EDITION_NAME   "家庭版"

#endif /* SAYLTER_VERSION_H */
