/* ============================================================
 * clipboard.h - 系统剪贴板（内核级，供 TTY / GUI / 应用共用）
 * ------------------------------------------------------------
 * 存在的理由：宿主 VMware 的剪贴板同步、TTY 里的 Ctrl+Shift+C/V、
 * GUI 编辑框的复制粘贴，三者必须看到同一份数据。把它放在内核里
 * （而不是各界面各自缓存）才能做到"宿主机复制 → 终端里粘贴"。
 *
 * 当前只承载纯文本（UTF-8）：宿主侧 VMware 的 CPFORMAT_TEXT 也是
 * "NUL 终止的 UTF-8"（open-vm-tools dnd.h:116 的注释），格式一致。
 * RTF / PNG / 文件列表在协议里有位置，但本轮不做，接口按"格式"预留。
 *
 * 来源标记用来切断回环：宿主推下来的内容再被当成"本地变化"推回宿主，
 * 会在两边来回弹。只有 CLIP_SRC_LOCAL 的变化才会被上报给宿主。
 * ============================================================ */

#ifndef CLIPBOARD_H
#define CLIPBOARD_H

#include <stdint.h>

/* 单条文本上限（字节）。宿主单个 guestRpc 消息上限 64KB
 * （open-vm-tools guest_msg_def.h:109 的 GUESTMSG_MAX_IN_SIZE），
 * 超过它的内容需要用 DnD 的分片协议，那属于大缓冲支持，本轮不做。 */
#define CLIP_TEXT_MAX  (64u * 1024u)

enum {
    CLIP_SRC_LOCAL = 0,   /* 本机用户复制（TTY / GUI / 应用） */
    CLIP_SRC_HOST  = 1    /* 从宿主同步下来 */
};

/* 清空剪贴板状态。开机调用一次。 */
void clipboard_init(void);

/* 写入文本。len 为字节数（不含结尾 NUL），超过 CLIP_TEXT_MAX-1 会被截断。
 * source 决定是否触发"需要上报宿主"的监听回调。
 * 返回实际写入的字节数。 */
int clipboard_set_text(const char *text, int len, int source);

/* 读取文本到 out（保证 NUL 结尾）。cap 为 out 的容量。
 * 返回实际写入的字节数；没有内容返回 0。 */
int clipboard_get_text(char *out, int cap, int *out_len);

/* 是否有可粘贴的文本 */
int clipboard_has_text(void);

/* 当前文本字节数（不含结尾 NUL）。不复制内容，只读长度。 */
int clipboard_text_len(void);

/* 内容代数：每次 set 递增。用于界面判断"需不需要重画/重读"。 */
uint32_t clipboard_generation(void);

/* 最近一次写入的来源（CLIP_SRC_LOCAL / CLIP_SRC_HOST） */
int clipboard_source(void);

/* 监听器：本地剪贴板变化时被调用（宿主推下来的不回调，
 * 否则会上报方与接收方互相触发）。在 sched_irq_save 之外调用。 */
typedef void (*ClipboardListener)(void);
void clipboard_set_listener(ClipboardListener listener);

#endif /* CLIPBOARD_H */
