/* ============================================================
 * gui_pe.h - 桌面侧的 Windows PE 图形应用宿主
 * ------------------------------------------------------------
 * 控制台 exe 由 shell 同步跑完（runexe）；带 USER32 导入的 exe 不能
 * 这么做——它有消息循环，会一直等事件，同步跑就把整个桌面卡住。
 *
 * 这里的做法：
 *   1. 加载 exe 到独立 ring3 进程，但**不**运行到结束；
 *   2. 借用桌面唯一的原生窗口（WIN_EXTERNAL）承载它的内容区；
 *   3. 每帧先让应用跑一个时间片处理消息，渲染阶段再跑一片让它
 *      在正确的绘制阶段把内容画进自己的内容区；
 *   4. 应用的 GetMessage 在没有事件时用 SYS_YIELD 主动让出 CPU，
 *      切片立刻回到内核，所以桌面帧率不会被拖到 55ms/tick。
 *
 * 边界（当前实现）：
 *   - 同一时刻只托管一个 PE 窗口（WIN_EXTERNAL 只有一个）；
 *   - 绘制走 GDI 原语直通内核 UI，没有后备缓冲，所以不支持位图；
 *   - 应用崩溃时窗口关闭并打印崩溃信息，内核与其他窗口不受影响。
 * ============================================================ */

#ifndef GUI_PE_H
#define GUI_PE_H

#include <stdint.h>
#include "process.h"

/* 启动一个 PE 图形应用（path 是 SlyzFS 绝对路径）。返回 1 = 已托管。 */
int  gui_pe_launch(const char *path);

/* 是否有应用正在被托管（窗口开或进程还活着）。 */
int  gui_pe_active(void);

/* 桌面每帧调用一次：推进尚未开窗的应用、回收退出的进程。 */
void gui_pe_frame(void);

/* 系统调用入口（由 process.c 的 int 0x80 分发调用）。
 * 返回值语义与 saylter_syscall.h 的注释一致，失败返回 SAYLTER_E*。 */
int64_t gui_pe_sys_open(struct Process *p, uint64_t desc_va);
int64_t gui_pe_sys_draw(struct Process *p, uint64_t draw_va);
int64_t gui_pe_sys_event(struct Process *p, uint64_t event_va);
int64_t gui_pe_sys_state(struct Process *p, uint64_t state_va);
int64_t gui_pe_sys_close(struct Process *p);
int64_t gui_pe_sys_cursor(struct Process *p, uint64_t shape);

/* 离屏表面（DX 式渲染）：
 *   surface 为窗口内容区申请一块物理内存并映射进应用地址空间，
 *   返回 0 表示成功；之后应用直接写像素，用 commit 提交脏区。
 *   与 SYS_GUI_DRAW 指令流互斥：启用表面后桌面不再投递 PAINT。 */
int64_t gui_pe_sys_surface(struct Process *p, uint64_t info_va);
int64_t gui_pe_sys_commit(struct Process *p, uint64_t x, uint64_t y,
                          uint64_t w, uint64_t h);

/* 系统文本渲染：用桌面同一套矢量字体把字符串画进应用表面或
 * 内容区，宽度不足时内核负责截断并补省略号。 */
int64_t gui_pe_sys_text(struct Process *p, uint64_t desc_va);

#endif /* GUI_PE_H */
