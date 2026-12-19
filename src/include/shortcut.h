/* ============================================================
 * shortcut.h - 桌面快捷方式（SLYK / Windows LNK）
 * ------------------------------------------------------------
 * 支持两种格式：
 *   1. SLYK：SaylterOS 自研的文本快捷方式，Ini 风格，可手改；
 *   2. LNK：Windows Shell Link 二进制格式，用于兼容从 Windows
 *      带进来的快捷方式。
 *
 * 两种格式都归一化成 ShortcutInfo，桌面只认这一份结构，不关心
 * 文件本身长什么样。
 *
 * SLYK 文本格式：
 *   [SLYK]
 *   Version=1
 *
 *   [Shortcut]
 *   Target=app:files
 *   Name=Files
 *   Icon=files
 *   Args=
 *   WorkDir=
 *   Order=0
 *
 * Target 支持三种写法：
 *   app:<slug>       内置应用（files/terminal/browser/settings/...）
 *   system\apps\x.slyz   SlyzFS 绝对路径
 *   C:\...             Windows 路径；加载时会尝试去掉盘符后在 SlyzFS 里找
 * ============================================================ */

#ifndef SHORTCUT_H
#define SHORTCUT_H

#include <stdint.h>

#define SHORTCUT_TARGET_MAX 256
#define SHORTCUT_NAME_MAX   96
#define SHORTCUT_ICON_MAX   128
#define SHORTCUT_ARGS_MAX   160
#define SHORTCUT_DIR_MAX    160

#define SHORTCUT_KIND_NONE 0
#define SHORTCUT_KIND_SLYK 1
#define SHORTCUT_KIND_LNK  2

struct ShortcutInfo {
    int  kind;
    char target[SHORTCUT_TARGET_MAX];
    char name[SHORTCUT_NAME_MAX];
    char icon[SHORTCUT_ICON_MAX];
    char args[SHORTCUT_ARGS_MAX];
    char workdir[SHORTCUT_DIR_MAX];
    int  order;      /* 桌面排序权重，越小越靠前；-1 表示未指定 */
};

/* 文件名是否是受支持的快捷方式（按扩展名，大小写不敏感）。 */
int shortcut_is(const char *name);

/* 解析内存中的快捷方式字节。自动识别 SLYK / LNK。
 * 成功返回 1，失败返回 0 并保证 out 被清零。 */
int shortcut_parse(const uint8_t *data, int len, struct ShortcutInfo *out);

/* 从 SlyzFS 读取并解析。 */
int shortcut_load(const char *path, struct ShortcutInfo *out);

/* 格式名，用于诊断输出。 */
const char *shortcut_kind_name(int kind);

#endif /* SHORTCUT_H */
