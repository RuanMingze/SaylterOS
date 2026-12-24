/* ============================================================
 * clipboard.c - 系统剪贴板实现
 * ------------------------------------------------------------
 * 一块内核常驻缓冲 + 一个来源标记 + 一个变化代数。
 * 用静态数组而不是 kmalloc：剪贴板必须在任何时刻可用（包括
 * 内存紧张时），64KB 的静态缓冲比"分配失败就粘贴不了"更可靠。
 * ============================================================ */

#include <stdint.h>

#include "clipboard.h"
#include "sched.h"

static char     g_text[CLIP_TEXT_MAX];
static int      g_len;
static int      g_source;
static uint32_t g_gen;

static ClipboardListener g_listener;

void clipboard_init(void) {
    uint64_t flags = sched_irq_save();

    g_text[0] = '\0';
    g_len = 0;
    g_source = CLIP_SRC_LOCAL;
    g_gen = 0;
    g_listener = 0;
    sched_irq_restore(flags);
}

void clipboard_set_listener(ClipboardListener listener) {
    uint64_t flags = sched_irq_save();

    g_listener = listener;
    sched_irq_restore(flags);
}

int clipboard_set_text(const char *text, int len, int source) {
    uint64_t flags;
    int copied;
    ClipboardListener notify;

    if (!text || len <= 0) {
        /* 空写入等价于清空，但保留代数递增，界面据此刷新为"无内容"。 */
        flags = sched_irq_save();
        g_len = 0;
        g_text[0] = '\0';
        g_source = source;
        g_gen++;
        notify = g_listener;
        sched_irq_restore(flags);
        if (notify && source == CLIP_SRC_LOCAL) notify();
        return 0;
    }

    copied = len;
    if (copied > (int)CLIP_TEXT_MAX - 1) copied = (int)CLIP_TEXT_MAX - 1;

    flags = sched_irq_save();
    for (int i = 0; i < copied; i++) {
        g_text[i] = text[i];
    }
    g_text[copied] = '\0';
    g_len = copied;
    g_source = source;
    g_gen++;
    notify = g_listener;
    sched_irq_restore(flags);

    /* 回调在临界区之外：监听方可能发 RPCI 命令（会等待宿主），
     * 关着中断等宿主会把整个系统卡住。 */
    if (notify && source == CLIP_SRC_LOCAL) notify();
    return copied;
}

int clipboard_get_text(char *out, int cap, int *out_len) {
    uint64_t flags;
    int n;

    if (out_len) *out_len = 0;
    if (!out || cap <= 0) return 0;

    flags = sched_irq_save();
    n = g_len;
    if (n > cap - 1) n = cap - 1;
    for (int i = 0; i < n; i++) {
        out[i] = g_text[i];
    }
    out[n] = '\0';
    sched_irq_restore(flags);

    if (out_len) *out_len = n;
    return n;
}

int clipboard_has_text(void) {
    uint64_t flags = sched_irq_save();
    int has = g_len > 0;

    sched_irq_restore(flags);
    return has;
}

int clipboard_text_len(void) {
    uint64_t flags = sched_irq_save();
    int len = g_len;

    sched_irq_restore(flags);
    return len;
}

uint32_t clipboard_generation(void) {
    uint64_t flags = sched_irq_save();
    uint32_t gen = g_gen;

    sched_irq_restore(flags);
    return gen;
}

int clipboard_source(void) {
    uint64_t flags = sched_irq_save();
    int src = g_source;

    sched_irq_restore(flags);
    return src;
}
