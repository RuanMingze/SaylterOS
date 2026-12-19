/* ============================================================
 * sched.h - 抢占式调度器
 * ------------------------------------------------------------
 * 任务切换从"只在主动让出时发生"升级为"时钟中断扣时间片"：
 *
 *   IRQ0(PIT 1 kHz) ──► sched_tick()  扣时间片 / 到期唤醒 / 置重调度标志
 *                     └► 中断出口检查标志 → sched_switch_from_irq()
 *
 * 两条入口共用一套栈帧：硬件 IRQ0 与 int $0x81 在长模式下压入的
 * iret 帧完全一致，因此保存/恢复代码只有一份，不存在两套布局
 * 混用导致的栈错位。原来的协作式 task_switch 已退役。
 *
 * 本模块只通过 task.h 暴露的接口访问任务表，不直接改静态数据，
 * 临界区统一用 sched_irq_save / sched_irq_restore 包住。
 * ============================================================ */

#ifndef SCHED_H
#define SCHED_H

#include <stdint.h>

/* PIT 通道 0 的 tick 频率与分频值（1193182 / 1193 ≈ 1000.15 Hz）。 */
#define SCHED_TICK_HZ      1000u
#define SCHED_PIT_DIVISOR  (1193182u / SCHED_TICK_HZ)

/* 各优先级的时间片长度，单位 tick（1 tick = 1 ms）。 */
#define SCHED_SLICE_INTERACTIVE  4u
#define SCHED_SLICE_NORMAL       8u
#define SCHED_SLICE_BACKGROUND  16u

/* 阻塞原因：任务管理器与诊断输出用，同时决定唤醒后的优先级提升。 */
enum {
    SCHED_WAIT_NONE = 0,
    SCHED_WAIT_SLEEP,
    SCHED_WAIT_IO,
    SCHED_WAIT_NET,
    SCHED_WAIT_DISK,
    SCHED_WAIT_EVENT,
    SCHED_WAIT_REASON_COUNT
};

/* 引导层（pm.asm / uefi\isr.asm）保留的低地址回调槽。
 * 两个引导路径是各自独立的裸镜像，链接期无法解析 C 符号，
 * 因此 IRQ0 的 ISR 通过该槽间接调用内核函数，0 表示未注册。 */
#define SCHED_TIMER_SLOT  0x7DB8u
#define SCHED_YIELD_SLOT  0x7DA8u

/* 初始化：注册 IRQ0 回调 + 把 PIT 通道 0 编程为 1 kHz。
 * 必须在 clock_init() 之后调用（clock 要趁 PIT 还是默认分频时校准）。 */
void sched_init(void);

/* 最早的防呆：清空两个低地址回调槽。
 * UEFI 引导路径的 pm.asm 并不运行，槽里可能是固件留下的垃圾；
 * 若 IRQ0 在 sched_init 之前到来，isr_timer 会 call 到随机地址。
 * kernel_main 一进来就调用它，两条引导路径行为一致。 */
void sched_early_init(void);

/* IRQ0 入口（由汇编 ISR 间接调用）。frame 指向完整 GPR 现场。
 * 返回 0 继续当前任务，否则返回要恢复的帧地址。 */
uint64_t sched_tick_entry(uint64_t *frame);

/* 真正执行切换：保存 frame、选出下一个任务、返回它的帧地址。
 * 同样由汇编使用（0x81 软中断出口复用同一函数）。 */
uint64_t sched_switch_from_irq(uint64_t *frame);

/* int 0x81（主动让出）的 C 侧入口：无条件尝试切换。 */
uint64_t sched_yield_entry(uint64_t *frame);

/* tick 主体：只做计数、时间片与超时，不做切换，中断上下文安全。 */
void sched_tick(void);

/* tick 里置位的重调度标志。 */
int  sched_need_resched(void);
void sched_clear_resched(void);

/* 自启动以来的 tick 数与毫秒数。 */
uint64_t sched_ticks(void);
uint32_t sched_uptime_ms(void);

/* 多级就绪队列：取下一个应运行的任务号，没有则返回 -1。 */
int  sched_pick_next(void);

/* 阻塞当前任务；timeout_ms 为 0 表示无限等待。
 * 返回后表示已被唤醒（超时或 sched_wake）。 */
void sched_block(uint32_t reason, uint32_t timeout_ms);

/* 唤醒指定任务；返回 1 表示确实从阻塞态唤醒。 */
int  sched_wake(int task_id);

/* 抢占计数与切换计数，任务管理器/诊断使用。 */
uint32_t sched_preempt_count(void);
uint32_t sched_switch_count(void);

/* 协作让出：立即放弃剩余时间片并调度（旧代码 task_yield 的语义升级）。 */
void sched_yield_now(void);

/* 主循环调用：消费 tick 里攒下的统计，串口打点。不做切换。 */
void sched_poll(void);

/* 临界区：保存/恢复 RFLAGS（关中断）。 */
uint64_t sched_irq_save(void);
void     sched_irq_restore(uint64_t flags);

/* 诊断输出（任务管理器/ps 用）。 */
void sched_dump(void);

#endif /* SCHED_H */
