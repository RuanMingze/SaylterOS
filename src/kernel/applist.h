/* ============================================================
 * applist.h - 应用注册表（etc\applist.cfg）
 * ------------------------------------------------------------
 * 这张表回答一个问题："这个 appId 对应的可执行文件在哪"。
 *
 * 它不是信任来源（信任链在 T3：免除清单 + 签名），只是元数据：
 * 显示名、主程序路径、卸载程序路径。被篡改最多让展示错乱或让
 * launch 拉错文件，而拉起来的文件仍然要过 T3 的准入判定。
 *
 * 文件格式（一行一个应用，# 开头是注释）：
 *
 *   appId | 显示名 | 主程序路径 | 卸载程序路径
 *
 * 例：
 *   calc | 计算器 | system\apps\calc.slyz | system\apps\calc.slyzu
 *
 * 有效注册的判定（缺一不可，不静默放过）：
 *   - 主程序存在，扩展名是 .slyz 或 .slys；
 *   - 卸载程序存在，扩展名是 .slyzu；
 *   - 主程序与卸载程序不能是同一个文件，扩展名也不许混用；
 *   - 四个字段都非空。
 *
 * .exe 在 0.3 一律判无效并给出明确诊断（"0.3 只支持 .slyz / .slys"），
 * 解析器结构上留了分支，0.4 支持原生 PE 应用时只改这一处。
 * ============================================================ */

#ifndef APPLIST_H
#define APPLIST_H

#include <stdint.h>

#define APPLIST_PATH        "etc\\applist.cfg"
#define APPLIST_MAX_ENTRIES 32
#define APPLIST_ID_MAX      48
#define APPLIST_NAME_MAX    64
#define APPLIST_PATH_MAX    128

struct AppListEntry {
    char app_id[APPLIST_ID_MAX];
    char display[APPLIST_NAME_MAX];
    char main_path[APPLIST_PATH_MAX];
    char uninstall_path[APPLIST_PATH_MAX];
    int  valid;              /* 1 = 有效注册，0 = 存在但无效 */
    char why[96];            /* 无效原因，界面/诊断直接展示 */
};

/* 读配置。文件不存在时表为空（不是错误：没有任何第三方应用时
 * 这就是正确状态）。重复调用会重新读盘。 */
void applist_reload(void);

/* 条目数与按索引取。索引顺序就是文件里的书写顺序，
 * 界面按这个顺序展示，不额外排序。 */
int applist_count(void);
const struct AppListEntry *applist_at(int index);

/* 按 appId 找条目（大小写不敏感）。找不到返回 0。 */
const struct AppListEntry *applist_find(const char *app);

/* 是否有效注册。无效时 why 写入具体原因（".exe 不支持""卸载程序
 * 缺失"这种能直接告诉用户的话），不做"校验失败"这种含糊报告。 */
int applist_valid(const char *app, char *why, int cap);

/* 拉起主程序。arg 会作为启动参数传给 Slyz3 应用（可为 0）。
 * 返回 1 成功；0 = 未注册或启动失败，原因写 applist_last_error()。 */
int applist_launch(const char *app, const char *arg);

/* 执行卸载程序。.slyzu 是独立文件类型，与 .slyz 的执行语义不同：
 * 它在无窗口模式下运行（headless），只做清理，不建 GUI。
 * 返回 1 成功；0 = 未注册或启动失败。 */
int applist_uninstall(const char *app);

/* 最近一次失败原因。 */
const char *applist_last_error(void);

#endif /* APPLIST_H */
