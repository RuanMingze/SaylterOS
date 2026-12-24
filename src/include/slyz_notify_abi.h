/* ============================================================
 * slyz_notify_abi.h - 通知系统的共享 ABI
 * ------------------------------------------------------------
 * 只放"结构体 + 字段上限 + 交付方式常量"，不放任何 SYS_* 调用号。
 *
 * 为什么要单独拆出来：
 *   Windows 的 <sys/stat.h> / <io.h> 会把 SYS_OPEN、SYS_READ 之类
 *   定义成宏，而 saylter_syscall.h 用的是 enum。两个头一旦同时出现，
 *   预处理阶段就会把枚举成员名替换成数字，编译器直接编不过。
 *   tools 下的命令行宿主（run_cmd.c / slyzrt_host.c）需要通知结构体，
 *   但完全不需要调用号表——它们各自调用自己的宿主实现。
 *
 *   所以通知 ABI 独立成这个头：内核、ring3 解释器、两个命令行宿主
 *   都只依赖它，谁都不会被平台宏拖下水。
 *
 * 布局约束：全部定长整数与定长字符区，内核按 sizeof 整块拷贝，
 * 用户态与内核态必须逐字节一致。
 * ============================================================ */

#ifndef SLYZ_NOTIFY_ABI_H
#define SLYZ_NOTIFY_ABI_H

#include <stdint.h>

#define SAYLTER_NOTIFY_BTN_MAX     3
#define SAYLTER_NOTIFY_TITLE_MAX   96
#define SAYLTER_NOTIFY_BODY_MAX    320
#define SAYLTER_NOTIFY_ICON_MAX    128
#define SAYLTER_NOTIFY_IMAGE_MAX   128
#define SAYLTER_NOTIFY_BTN_TEXT    32
#define SAYLTER_NOTIFY_APP_MAX     48

/* 交付方式：按钮点击时应用不在场怎么办。
 *   DROP   一次性，没人在场就没收；
 *   QUEUE  记进待点击队列，应用下次启动用 notify.pendingActions 取走；
 *   LAUNCH 立刻拉起应用执行，要求 applist.cfg 里有有效注册。 */
#define SAYLTER_NOTIFY_DROP   0
#define SAYLTER_NOTIFY_QUEUE  1
#define SAYLTER_NOTIFY_LAUNCH 2

/* 通知回调的"未绑定"值：Slyz3 的函数索引是 u32，
 * 0xFFFFFFFF 不会被任何合法镜像产生。 */
#define SAYLTER_NOTIFY_NO_HOOK 0xFFFFFFFFu

/* notify.send 的请求体。
 * buttons > SAYLTER_NOTIFY_BTN_MAX 时内核返回 EINVAL 且不弹通知
 * （明确拒绝，不做静默截断）。title 与 body 至少有一个非空。
 * ttl_ms 为 0 表示用系统默认（24 小时）。 */
struct SaylterNotifySend {
    uint32_t buttons;       /* 0..3 */
    uint32_t delivery;      /* SAYLTER_NOTIFY_* */
    uint32_t ttl_ms;
    uint32_t flags;         /* 保留，必须为 0 */
    char     title[SAYLTER_NOTIFY_TITLE_MAX];
    char     body[SAYLTER_NOTIFY_BODY_MAX];
    char     icon[SAYLTER_NOTIFY_ICON_MAX];
    char     image[SAYLTER_NOTIFY_IMAGE_MAX];
    char     button_text[SAYLTER_NOTIFY_BTN_MAX][SAYLTER_NOTIFY_BTN_TEXT];
    /* 按钮点击回调的函数索引（Slyz3 解释器内的函数号）。
     * 0xFFFFFFFF 表示不绑定，这时点击只按 delivery 交付，不推事件。
     * 放在末尾而不是塞进 flags：flags 是"保留必须为 0"的字段，
     * 往保留位里塞语义是所有 ABI 事故的起点。 */
    uint32_t hook_func;
    uint32_t reserved;
};

/* notify.list 的单条记录：按索引逐条取，避免一次搬运整张历史表
 * 撑爆内核栈。index 从 0 开始，越界返回 0。 */
struct SaylterNotifyEntry {
    uint32_t id;
    uint32_t delivery;
    uint32_t button_count;
    uint32_t read;          /* 0 未读 / 1 已读 */
    uint32_t created_ms;    /* 开机毫秒 */
    uint32_t ttl_ms;
    char     app[SAYLTER_NOTIFY_APP_MAX];
    char     title[SAYLTER_NOTIFY_TITLE_MAX];
    char     body[SAYLTER_NOTIFY_BODY_MAX];
    char     button_text[SAYLTER_NOTIFY_BTN_MAX][SAYLTER_NOTIFY_BTN_TEXT];
};

/* notify.action / notify.pendingActions 的单条点击记录。
 * 应用运行时由 notify.action 取走；应用不在场且 delivery=queue 时
 * 由内核落盘，下次启动用 notify.pendingActions 取走。 */
struct SaylterNotifyAction {
    uint32_t id;
    uint32_t button;
    uint32_t at_ms;
    uint32_t reserved;
};

#endif /* SLYZ_NOTIFY_ABI_H */
