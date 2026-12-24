/* ============================================================
 * notification.h - 系统通知子系统
 * ------------------------------------------------------------
 * 一条通知的生命周期：
 *
 *   Slyz3 应用 notify.send
 *        -> notification_send()（校验 + 节流 + 同应用折叠）
 *        -> 内存表 + 单库落盘（etc\notify\notify.db）
 *        -> GUI 右下角 toast 组 / 通知中心历史
 *        -> 按钮点击按 delivery 三档交付
 *
 * 存储形态是"一个集中库管全部应用"：历史与待投递动作各占一段，
 * 图片单独走旁路缓存目录，库里只存引用。删除一条通知就是回收槽位，
 * 不是打墓碑；掉电后重启能原样读回。
 *
 * 这一层不认识窗口，也不认识 Slyz3 语言：它只处理"记录、排序、折叠、
 * 落盘、交付"，渲染在 gui_notify.c，语言绑定在四个宿主里。
 * ============================================================ */

#ifndef NOTIFICATION_H
#define NOTIFICATION_H

#include <stdint.h>

#include "saylter_syscall.h"

/* 内存里保留的历史条数。64 条足够覆盖"通知中心往回翻两屏"，
 * 再多就应该由用户清掉，而不是让内核常驻几百 KB。 */
#define NOTIFY_MAX_RECORDS      64

/* 单库槽位数。与内存表同大小，回放不需要做映射。 */
#define NOTIFY_DB_SLOTS         NOTIFY_MAX_RECORDS

/* 待点击动作队列深度：一次点击一条，应用取走即消费。 */
#define NOTIFY_MAX_ACTIONS      32

/* 右下角同时显示的"应用组"数量。超出时最旧的一组收起进通知中心，
 * 不会把屏幕右下角堆成一面墙。 */
#define NOTIFY_MAX_GROUPS       3

/* 每应用每秒最多弹出的条数。超出部分不新建记录，而是把计数累加到
 * 该应用最新一条的 collapsed 字段上，界面显示"还有 X 条"。 */
#define NOTIFY_THROTTLE_PER_SEC 5

/* 通知库文件与图片旁路目录。 */
#define NOTIFY_DB_PATH          "etc\\notify\\notify.db"
#define NOTIFY_DB_DIR           "etc\\notify"
#define NOTIFY_IMG_DIR          "etc\\notify\\img"

/* 库格式常量。magic 里带版本，读到不认识的版本整库丢弃并重建，
 * 不做"尽力猜"——猜错的代价是历史串到别的应用名下。 */
#define NOTIFY_DB_MAGIC0        'S'
#define NOTIFY_DB_MAGIC1        'L'
#define NOTIFY_DB_MAGIC2        'N'
#define NOTIFY_DB_MAGIC3        'D'
#define NOTIFY_DB_MAGIC4        'B'
#define NOTIFY_DB_MAGIC5        '1'
#define NOTIFY_DB_VERSION       1u

/* hook 函数索引的"未绑定"值：Slyz3 的函数索引是 u32，
 * 0xFFFFFFFF 不会被任何合法镜像产生。 */
#define NOTIFY_NO_HOOK          0xFFFFFFFFu

/* 一条通知的内存镜像。字段顺序与 SaylterNotifyEntry 同构，
 * 但多了几个只有内核关心的字段（pid / hook / collapsed）。 */
struct NotifyRecord {
    uint32_t id;
    uint32_t delivery;
    uint32_t button_count;
    uint32_t read;
    uint32_t created_ms;
    uint32_t ttl_ms;
    uint32_t collapsed;
    uint32_t pid;
    uint32_t hook_func;
    uint32_t stamp;          /* 用于同毫秒内排序的单调序号 */
    uint32_t wall_sec;       /* 创建时刻的墙上 Unix 秒，跨重启判 TTL 用 */
    /* 是否已经作为 toast 上过屏。作用是"一条通知只弹一次"：
     * 右下角的组到点消失后，同步逻辑不能因为 is-read==0 又把它弹回来。
     * 回放的历史一律置 1（重启不该把昨天的通知重新弹出）。 */
    uint32_t shown;
    char     app[SAYLTER_NOTIFY_APP_MAX];
    char     title[SAYLTER_NOTIFY_TITLE_MAX];
    char     body[SAYLTER_NOTIFY_BODY_MAX];
    char     icon[SAYLTER_NOTIFY_ICON_MAX];
    char     image[SAYLTER_NOTIFY_IMAGE_MAX];
    char     button_text[SAYLTER_NOTIFY_BTN_MAX][SAYLTER_NOTIFY_BTN_TEXT];
};

/* ---------------- 生命周期 ---------------- */

/* 挂载 SlyzFS 之后调用：建目录、读库、回放历史与未取走的动作。
 * 库损坏时重建空库并留一条诊断，不阻塞启动。 */
void notification_init(void);

/* 每帧调用：清理过期记录，必要时把脏数据刷盘（写入节流在内部）。 */
void notification_tick(void);

/* ---------------- 发送与查询 ---------------- */

/* app 是发送者身份（内核填，不信任应用自报）；pid 用于 hook 投递。
 * 返回通知 id（>= 1）或负的 SAYLTER_E* 错误码。
 *
 * 拒绝条件（明确报错，不静默截断）：
 *   - buttons > SAYLTER_NOTIFY_BTN_MAX        -> SAYLTER_EINVAL
 *   - title 与 body 同时为空                  -> SAYLTER_EINVAL
 *   - delivery 不是三档之一                   -> SAYLTER_EINVAL
 *   - delivery=launch 且 applist 无有效注册    -> SAYLTER_ENOENT
 *   - 记录表已满且没有可回收的过期记录         -> SAYLTER_ENOSPC */
int notification_send(const char *app, uint32_t pid,
                      const struct SaylterNotifySend *req,
                      uint32_t hook_func);

/* 撤销一条：同时从内存、库、动作队列里拿掉。返回 1 成功 / 0 不存在。 */
int notification_cancel(uint32_t id);

/* 按 id 查记录；不存在返回 0。 */
const struct NotifyRecord *notification_find(uint32_t id);

/* 通知总数与按索引取（索引 0 是最旧的）。GUI 通知中心据此倒序展示。 */
int notification_count(void);
const struct NotifyRecord *notification_at(int index);

/* 按 app 取第 nth 条（nth=0 是该应用最新的）。用于右下角折叠组：
 * 组里只完整显示最新一条，展开时按 nth 往下取。返回 0 表示越界。 */
const struct NotifyRecord *notification_app_at(const char *app, int nth);
int notification_app_count(const char *app);

/* 已读状态。mark_all 用于"打开通知中心即全部已读"，
 * 单条标记用于点某一条时只清这一条的角标。 */
int  notification_mark_read(uint32_t id);
void notification_mark_all_read(void);
int  notification_unread_count(void);

/* 标记"这条已经作为 toast 上过屏"。右下角浮层在把通知并进组之后
 * 调用它；没这一步，同一条通知在组消失后会被反复弹出来。 */
void notification_mark_shown(uint32_t id);

/* 删除。remove 只删一条；clear_app 清掉某应用的全部历史。 */
int  notification_remove(uint32_t id);
void notification_clear_app(const char *app);
void notification_clear_all(void);

/* ---------------- 按钮点击与动作交付 ---------------- */

/* 用户点了某条通知的第 button 个按钮。
 *
 * 三档交付：
 *   drop   —— 应用不在就作废，不落盘；
 *   queue  —— 记进待点击动作队列，应用下次启动用 pendingActions 取走；
 *   launch —— 立刻拉起 applist.cfg 里注册的主程序，并把
 *             (id, button) 同时写进动作队列、同时随命令行传一份。
 *
 * hook：应用还在线且绑定了回调函数索引时，内核直接往该进程的
 * 事件队列推一条 SAYLTER_GUI_EV_NOTIFY，应用的事件循环会把
 * 它分发给 notify 处理函数——这是"非轮询"的那条路。
 *
 * 返回 1 = 已交付（hook / queue / launch 任一成功），0 = 无人在场且
 * delivery=drop，负值 = 交付失败（launch 路径失效等）。 */
int notification_click_button(uint32_t id, uint32_t button);

/* 取走一条待点击动作。consume=1 时取走即删除。
 * 返回 1 = 取到，0 = 队列空。 */
int notification_pending_action(struct SaylterNotifyAction *out, int consume);

/* 待点击动作条数（诊断与验收用）。 */
int notification_pending_count(void);

/* ---------------- 图片旁路 ---------------- */

/* icon/image 若是 https:// 或 asset: 引用，返回可以直接交给
 * img_load 的本地路径；缓存文件不存在时返回 0。
 *
 * 缓存文件名 = 引用字符串的 FNV-1a 哈希，扩展名按引用后缀保留，
 * 这样同一个 URL 不管被多少条通知引用都只缓存一份。 */
const char *notification_image_path(const char *ref);

/* 把一张已经下载好的图片写进旁路缓存并返回路径。
 * SNS 客户端拉取远端图片后调用；已存在则直接返回。
 * 返回路径指针（静态缓冲）或 0。 */
const char *notification_image_store(const char *ref,
                                     const uint8_t *data, int len);

/* ---------------- 诊断 ---------------- */

/* 把当前状态写一行到串口：条数 / 未读 / 待点击 / 库是否可写。
 * bootinfo 与故障排查复用。 */
void notification_stats(char *out, int cap);

#endif /* NOTIFICATION_H */
