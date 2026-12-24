/* ============================================================
 * slyz_notify.h - Slyz3 通知 API 的分步构建草稿
 * ------------------------------------------------------------
 * 语言层没有 map/对象字面量（SlyzVal 只有 nil / int / 字符串 /
 * 数组），所以"notify.send({title: ...})"那种写法在 Slyz3 里无法
 * 表达。这里用分步构建：
 *
 *   n = notify.begin()
 *   notify.title(n, "标题")
 *   notify.button(n, "打开")
 *   notify.send(n)
 *
 * 草稿本身是纯数据结构 + 纯函数，不带分配器、不带 I/O：
 * 内核态宿主（slyz3_tty.c）与用户态宿主（slyzrun.c）、以及
 * tools 下的两个宿主共用同一份实现，谁都不需要各自复制一遍
 * "字段怎么填、按钮怎么数"的逻辑。
 *
 * 超长文本一律返回 -1（明确拒绝），不做静默截断：脚本作者写了一句
 * 超过 320 字节的正文，应该立刻看到失败，而不是发出去才发现后半句
 * 被吞了。
 * ============================================================ */

#ifndef SLYZ_NOTIFY_H
#define SLYZ_NOTIFY_H

#include <stdint.h>

/* 只依赖通知 ABI，不依赖系统调用号表：Windows 宿主会把 SYS_OPEN
 * 之类定义成宏，把枚举名替换掉。见 slyz_notify_abi.h 的说明。 */
#include "slyz_notify_abi.h"

/* 同进程内最多同时编辑几个草稿。4 个足够覆盖"先攒几个通知再一起
 * 发"的写法；再多就说明脚本该自己维护数组了。 */
#define SLYZ_NOTIFY_DRAFT_MAX 4

/* 与 ABI 的 SAYLTER_NOTIFY_NO_HOOK 同一个值，不另立第二份常量：
 * "未绑定"只允许有一个定义，否则内核和宿主会各判一半。 */
#define SLYZ_NOTIFY_HOOK_NONE SAYLTER_NOTIFY_NO_HOOK

struct SlyzNotifyDraft {
    struct SaylterNotifySend req;
    int used;
};

static inline void slyz_notify_zero(void *p, uint32_t n) {
    uint8_t *b = (uint8_t *)p;
    for (uint32_t i = 0; i < n; i++) b[i] = 0;
}

/* 开一个新草稿，返回草稿号（0..3）；全部占用返回 -1。 */
static inline int slyz_notify_begin(struct SlyzNotifyDraft *arr) {
    if (!arr) return -1;
    for (int i = 0; i < SLYZ_NOTIFY_DRAFT_MAX; i++) {
        if (arr[i].used) continue;
        slyz_notify_zero(&arr[i].req, (uint32_t)sizeof(arr[i].req));
        arr[i].req.delivery = SAYLTER_NOTIFY_DROP;
        arr[i].req.hook_func = SLYZ_NOTIFY_HOOK_NONE;
        arr[i].used = 1;
        return i;
    }
    return -1;
}

static inline struct SlyzNotifyDraft *slyz_notify_draft(struct SlyzNotifyDraft *arr,
                                                        int idx) {
    if (!arr || idx < 0 || idx >= SLYZ_NOTIFY_DRAFT_MAX) return 0;
    if (!arr[idx].used) return 0;
    return &arr[idx];
}

/* 提交后作废草稿。提交失败时调用方也应该调它：草稿留着只会让
 * 下一轮 begin 拿不到槽位。 */
static inline void slyz_notify_release(struct SlyzNotifyDraft *d) {
    if (!d) return;
    d->used = 0;
}

/* 写一个定长文本字段。len < 0 表示按 NUL 结尾计算。
 * 超长返回 -1（见文件头说明）。 */
static inline int slyz_notify_set(char *dst, int cap, const char *src, int len) {
    if (!dst || cap <= 0) return -1;
    if (!src) { dst[0] = '\0'; return 0; }
    if (len < 0) {
        len = 0;
        while (src[len]) len++;
    }
    if (len >= cap) return -1;
    for (int i = 0; i < len; i++) dst[i] = src[i];
    dst[len] = '\0';
    return 0;
}

/* 追加按钮，返回按钮索引（0..2）；已有 3 个时返回 -1。
 * 第 4 个按钮是硬错误：内核也会拒绝，这里先拒绝能给出更准确的
 * 位置信息（是脚本自己写超了，不是内核不认）。 */
static inline int slyz_notify_add_button(struct SlyzNotifyDraft *d,
                                         const char *text, int len) {
    if (!d) return -1;
    if (d->req.buttons >= SAYLTER_NOTIFY_BTN_MAX) return -1;
    if (slyz_notify_set(d->req.button_text[d->req.buttons],
                        SAYLTER_NOTIFY_BTN_TEXT, text, len) != 0) {
        return -1;
    }
    return (int)d->req.buttons++;
}

static inline int slyz_notify_set_delivery(struct SlyzNotifyDraft *d, int mode) {
    if (!d) return -1;
    if (mode < 0 || mode > SAYLTER_NOTIFY_LAUNCH) return -1;
    d->req.delivery = (uint32_t)mode;
    return 0;
}

static inline int slyz_notify_set_ttl(struct SlyzNotifyDraft *d, int64_t ms) {
    if (!d) return -1;
    if (ms < 0) return -1;
    d->req.ttl_ms = (uint32_t)ms;
    return 0;
}

/* 提交前的最小校验：至少要有一条能显示的内容。按钮数已经由
 * add_button 卡住，这里不再重复判断。 */
static inline int slyz_notify_ready(const struct SlyzNotifyDraft *d) {
    if (!d) return 0;
    if (!d->req.title[0] && !d->req.body[0]) return 0;
    return 1;
}

#endif /* SLYZ_NOTIFY_H */
