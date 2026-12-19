/* ============================================================
 * lang.h - 界面语言包
 * ------------------------------------------------------------
 * 设计：以"英文原文"作为键，运行时查表返回当前语言文本。
 * 查表顺序：运行时表（从 system\lang\<code>.json 或服务器下载）
 * → 内置表（EN 恒等 + 简体中文）→ 原样返回英文。
 *
 * 语言包分发：
 *   https://saylter-storage.ruanftrix.cn/lang/list.json
 *   https://saylter-storage.ruanftrix.cn/lang/<code>.json
 * 列表与语言包都是 UTF-8 JSON；下载成功后缓存到 system\lang\，
 * 断网时直接读缓存。内置表保证"即使一个包都下载不到，界面也
 * 不会变成空白或方块"。
 * ============================================================ */

#ifndef LANG_H
#define LANG_H

#include <stdint.h>

#define LANG_EN        0
#define LANG_ZH        1   /* zh-Hans 简体中文 */
#define LANG_ZH_HANT   2   /* zh-Hant 繁體中文 */
#define LANG_JA        3   /* ja 日本語 */
#define LANG_COUNT     4

#define LANG_CODE_MAX   16
#define LANG_NAME_MAX   48

/* 读取 system_cfg 的 lang 项并应用；应在 system_cfg_init 之后调用。 */
void lang_init(void);

int  lang_current(void);

/* 立即切换（不落盘）。持久化由调用方通过 system_cfg_set_lang 完成。 */
void lang_set(int id);

/* 语言 ID ←→ 语言代码（en / zh-Hans / zh-Hant / ja）。未知返回 -1。 */
int         lang_id_of_code(const char *code);
const char *lang_code_of_id(int id);

/* 英文原文 -> 当前语言文本；未收录时原样返回英文。 */
const char *lang_tr(const char *en);

/* ---------------- 运行时语言包 ---------------- */

/* 已加载的运行时包代码（空串表示只有内置表）。 */
const char *lang_pack_code(void);
int         lang_pack_count(void);
const char *lang_pack_error(void);

/* 从内存中的 JSON 文本装载语言包。返回 0 成功，负值见下面的
 * LANG_ERR_*。装载成功会整体替换运行时表（先清空再填入）。 */
#define LANG_ERR_PARSE  (-1)
#define LANG_ERR_EMPTY  (-2)
#define LANG_ERR_LIMIT  (-3)

int lang_load_text(const char *json, int len);

/* 读取缓存 system\lang\<code>.json 并装载。返回 0 成功。 */
int lang_load_cached(const char *code);

/* 切换语言并尝试装载对应缓存包：
 *   1. lang_set(id)；
 *   2. 运行时表清空；
 *   3. 读 system\lang\<code>.json；不存在时保持内置表。
 * 返回 0 表示界面语言已切换（包不一定存在）。 */
int lang_apply(int id);

/* ---------------- 远程同步 ---------------- */

/* 完整拉取流程（阻塞，内部含 HTTPS 握手）：
 *   下载 list.json → 找到当前语言条目 → 下载包 → SHA-256 校验
 *   → 写缓存 system\lang\<code>.json → 装载。
 * 返回 0 成功；负值失败（-1 网络，-2 列表解析，-3 校验，-4 写缓存）。 */
int lang_sync_remote(void);

/* 启动后台同步任务（幂等）。仅在 GUI/桌面就绪后调用，
 * 避免登录前阻塞；任务栈 8KB，响应缓冲从内核堆分配。 */
void lang_start_background(void);

int lang_background_state(void);   /* 0 未启动, 1 运行/已运行, -1 失败 */

/* ---------------- 语言目录（设置页用） ---------------- */

#define LANG_CATALOG_MAX 8

struct LangCatalogEntry {
    char code[LANG_CODE_MAX];
    char native[LANG_NAME_MAX];
};

int lang_catalog_count(void);
const struct LangCatalogEntry *lang_catalog_at(int i);

/* 合并远程 list.json 到目录；内置 EN/简体中文始终在目录中。 */
void lang_catalog_reset(void);

#endif /* LANG_H */
