/* ============================================================
 * sched.c - 抢占式调度器
 * ------------------------------------------------------------
 * 切换模型（单一路径，避免两套栈帧布局互相污染）：
 *
 *   硬件 IRQ0 ─► isr_timer ── push 15 个 GPR ──┐
 *   软中断 0x81 ─► isr_yield ─ push 15 个 GPR ──┤
 *                                              ▼
 *                              call sched_tick_entry(frame)
 *                                              ▼
 *                        返回 0 = 继续当前任务
 *                        返回非 0 = 要恢复的帧地址（汇编 mov rsp, rax）
 *                                              ▼
 *                              pop 15 个 GPR ── iretq
 *
 * 为什么用 int $0x81 而不是另写一套协作切换汇编：64 位长模式的
 * 中断门无论特权级是否变化都压完整的 rip/cs/rflags/rsp/ss，
 * 软中断与硬件中断的栈帧因此完全一致。task_yield / task_exit
 * 只要发一条 int 指令，就复用同一套保存与恢复代码。
 *
 * 每个任务只有一种栈帧：irq_rsp 指向"15 个 GPR + iret 帧"的栈顶。
 * 新建任务在 task_spawn 里直接构造这种帧，首次调度即由 iretq 进入
 * trampoline，不存在"协作帧/中断帧"混用的问题。
 * ============================================================ */

#include "sched.h"
#include "task.h"
#include "io.h"
#include "tty.h"
#include "vmguest.h"

/* 串口专用输出（实现在 shell.c）：心跳、事件这类后台日志一律走这里，
 * 不经过 printk，因此不会出现在终端屏幕上。 */
extern void kserial_puts(const char *s);
extern void kserial_dec32(uint32_t v);

/* 每个中断帧的 qword 数：15 个通用寄存器 + rip/cs/rflags/rsp/ss。 */
#define SCHED_IRQ_FRAME_QWORDS 20u

static volatile uint64_t g_ticks = 0;
static volatile int      g_need_resched = 0;
static volatile uint32_t g_preempt_count = 0;
static volatile uint32_t g_switch_count = 0;
static int      g_initialized = 0;
static uint64_t g_last_report_tick = 0;
static uint32_t g_report_count = 0;

/* 阻塞记录：timeout 由 tick 检查，wake 由显式调用清除。
 * 下标即任务号，TASK_MAX 很小，直接开表比链表省事且无分配。 */
struct SchedWait {
    int      used;
    uint32_t reason;
    uint32_t deadline;   /* 绝对 tick；0 表示无限等待 */
};
static struct SchedWait g_waits[TASK_MAX];

/* ============================================================
 * 临界区
 * ============================================================ */

uint64_t sched_irq_save(void) {
    uint64_t flags;
    __asm__ volatile ("pushfq; popq %0; cli" : "=r"(flags) :: "memory");
    return flags;
}

void sched_irq_restore(uint64_t flags) {
    __asm__ volatile ("pushq %0; popfq" :: "r"(flags) : "memory", "cc");
}

/* ============================================================
 * 优先级与时间片
 * ============================================================ */

static uint32_t sched_slice_for_prio(int prio) {
    switch (prio) {
    case TASK_PRIO_INTERACTIVE: return SCHED_SLICE_INTERACTIVE;
    case TASK_PRIO_BACKGROUND:  return SCHED_SLICE_BACKGROUND;
    default:                    return SCHED_SLICE_NORMAL;
    }
}

/* 唤醒时提升一级优先级：IO 密集任务被频繁唤醒，留在高优先级能
 * 明显改善交互手感；一直占满时间片的任务会在 tick 里被降级。 */
static void sched_boost(struct Task *t) {
    if (!t) return;
    if (t->prio > TASK_PRIO_INTERACTIVE) t->prio--;
    t->slice_init = sched_slice_for_prio(t->prio);
    t->slice_left = t->slice_init;
}

/* ============================================================
 * 初始化
 * ============================================================ */

void sched_early_init(void) {
    *(volatile uint64_t *)(uintptr_t)SCHED_TIMER_SLOT = 0;
    *(volatile uint64_t *)(uintptr_t)SCHED_YIELD_SLOT = 0;
}

void sched_init(void) {
    if (g_initialized) return;

    g_ticks = 0;
    g_need_resched = 0;
    g_preempt_count = 0;
    g_switch_count = 0;
    g_last_report_tick = 0;
    g_report_count = 0;

    for (int i = 0; i < TASK_MAX; i++) {
        g_waits[i].used = 0;
        g_waits[i].reason = SCHED_WAIT_NONE;
        g_waits[i].deadline = 0;
    }

    /* 先写好回调槽，再编程 PIT：顺序反了会在"PIT 已开始计数、
     * 回调还没注册"的窗口里丢掉最前面的几个 tick。 */
    *(volatile uint64_t *)(uintptr_t)SCHED_TIMER_SLOT =
        (uint64_t)(uintptr_t)sched_tick_entry;
    *(volatile uint64_t *)(uintptr_t)SCHED_YIELD_SLOT =
        (uint64_t)(uintptr_t)sched_yield_entry;

    /* PIT 通道 0 → 模式 2（rate generator），先低后高，1 kHz。
     * 0x34 = 通道0 | 先低后高 | 模式2 | 二进制。 */
    outb(0x43, 0x34);
    outb(0x40, (uint8_t)(SCHED_PIT_DIVISOR & 0xFFu));
    outb(0x40, (uint8_t)((SCHED_PIT_DIVISOR >> 8) & 0xFFu));

    g_initialized = 1;
}

/* ============================================================
 * tick 主体
 * ============================================================ */

static void sched_check_timeouts(void) {
    uint32_t now = (uint32_t)g_ticks;

    for (int i = 0; i < TASK_MAX; i++) {
        if (!g_waits[i].used) continue;
        if (g_waits[i].deadline == 0) continue;
        if ((int32_t)(now - g_waits[i].deadline) < 0) continue;

        g_waits[i].used = 0;
        g_waits[i].deadline = 0;

        struct Task *t = task_by_id(i);
        if (t && t->state == TASK_BLOCKED) {
            t->state = TASK_READY;
            t->wait_reason = SCHED_WAIT_NONE;
            t->wait_deadline = 0;
            sched_boost(t);
        }
    }
}

void sched_tick(void) {
    g_ticks++;

    sched_check_timeouts();

    struct Task *cur = task_current();
    if (!cur) return;
    if (cur->state != TASK_RUNNING) return;

    if (cur->slice_left > 0) cur->slice_left--;

    if (cur->slice_left == 0) {
        g_need_resched = 1;
        g_preempt_count++;
        cur->preempt_count++;

        /* 多级反馈：整整用完一个时间片说明 CPU 密集，降一级；
         * 被 IO 唤醒的任务在 sched_wake 里重新提升。 */
        if (cur->prio < TASK_PRIO_BACKGROUND) cur->prio++;
        cur->slice_init = sched_slice_for_prio(cur->prio);
        cur->slice_left = cur->slice_init;
    }
}

/* IRQ0 的 C 侧入口：由 isr_timer 用 `call` 调用，rdi = 完整现场帧。
 * 返回值交给汇编：0 表示继续当前任务，否则是要切换到的帧地址。 */
uint64_t sched_tick_entry(uint64_t *frame) {
    sched_tick();

    if (!g_need_resched) return 0;
    return sched_switch_from_irq(frame);
}

/* ============================================================
 * 选择与切换
 * ============================================================ */

int sched_pick_next(void) {
    struct Task *cur = task_current();
    int cur_id = cur ? cur->id : 0;

    /* 从高优先级到低优先级扫描；同优先级内从当前任务的下一个开始轮转，
     * 保证同级别任务公平分享 CPU。 */
    for (int p = TASK_PRIO_INTERACTIVE; p < TASK_PRIO_COUNT; p++) {
        for (int step = 1; step <= TASK_MAX; step++) {
            int id = (cur_id + step) % TASK_MAX;
            struct Task *t = task_by_id(id);
            if (!t) continue;
            if (t->state != TASK_READY) continue;
            if (t->prio != p) continue;
            return id;
        }
    }
    return -1;
}

uint64_t sched_switch_from_irq(uint64_t *frame) {
    struct Task *cur = task_current();
    if (!cur) {
        g_need_resched = 0;
        return 0;
    }

    int next_id = sched_pick_next();

    if (next_id < 0) {
        /* 没有其他可运行任务：如果当前任务正在等一个永远不会到的
         * 事件，只能原地降级为忙等，否则整机停摆。等待记录一并撤销，
         * 避免之后被"假唤醒"。 */
        if (cur->state == TASK_BLOCKED) {
            cur->state = TASK_RUNNING;
            cur->wait_reason = SCHED_WAIT_NONE;
            cur->wait_deadline = 0;
            g_waits[cur->id].used = 0;
            g_waits[cur->id].deadline = 0;
        }
        g_need_resched = 0;
        return 0;
    }

    if (next_id == cur->id) {
        if (cur->state == TASK_BLOCKED) {
            /* 只有自己被标记为可运行，说明等待条件已经失效。 */
            cur->state = TASK_RUNNING;
            cur->wait_reason = SCHED_WAIT_NONE;
            cur->wait_deadline = 0;
            g_waits[cur->id].used = 0;
            g_waits[cur->id].deadline = 0;
        }
        cur->slice_left = cur->slice_init ? cur->slice_init : SCHED_SLICE_NORMAL;
        g_need_resched = 0;
        return 0;
    }

    struct Task *next = task_by_id(next_id);
    if (!next || next->irq_rsp == 0) {
        g_need_resched = 0;
        return 0;
    }

    /* 保存被切出任务的完整现场。frame 就是 ISR 在它自己的内核栈上
     * 压好的那套寄存器；下次调度回来时，汇编把 rsp 指向这里再 iretq。 */
    cur->irq_rsp = (uint64_t)(uintptr_t)frame;
    cur->rsp = cur->irq_rsp;
    if (cur->state == TASK_RUNNING) cur->state = TASK_READY;

    next->state = TASK_RUNNING;
    next->slice_left = next->slice_init ? next->slice_init : SCHED_SLICE_NORMAL;

    task_set_current(next_id);
    g_switch_count++;
    g_need_resched = 0;

    return next->irq_rsp;
}

void sched_yield_now(void) {
    /* 软中断走与硬件中断相同的保存/恢复出口（见文件头说明）。 */
    __asm__ volatile ("int $0x81" ::: "memory");
}

/* int 0x81 的 C 侧入口：主动让出不做时间片判断，直接尝试切换。 */
uint64_t sched_yield_entry(uint64_t *frame) {
    return sched_switch_from_irq(frame);
}

/* ============================================================
 * 阻塞与唤醒
 * ============================================================ */

void sched_block(uint32_t reason, uint32_t timeout_ms) {
    struct Task *cur = task_current();
    if (!cur) return;

    uint64_t flags = sched_irq_save();

    cur->state = TASK_BLOCKED;
    cur->wait_reason = reason;
    cur->wait_deadline = timeout_ms ? (uint32_t)(g_ticks + (uint64_t)timeout_ms) : 0;

    g_waits[cur->id].used = 1;
    g_waits[cur->id].reason = reason;
    g_waits[cur->id].deadline = cur->wait_deadline;

    sched_irq_restore(flags);

    /* 立刻让出。若系统里没有其他就绪任务，切换函数会把状态退回
     * RUNNING（见 sched_switch_from_irq），这里就变成一次普通让出。 */
    sched_yield_now();
}

int sched_wake(int task_id) {
    if (task_id < 0 || task_id >= TASK_MAX) return 0;

    struct Task *t = task_by_id(task_id);
    if (!t) return 0;

    uint64_t flags = sched_irq_save();

    int woke = 0;
    if (t->state == TASK_BLOCKED) {
        t->state = TASK_READY;
        t->wait_reason = SCHED_WAIT_NONE;
        t->wait_deadline = 0;
        sched_boost(t);
        woke = 1;
    }
    g_waits[task_id].used = 0;
    g_waits[task_id].deadline = 0;

    sched_irq_restore(flags);
    return woke;
}

/* ============================================================
 * 诊断
 * ============================================================ */

int sched_need_resched(void) {
    return g_need_resched;
}

void sched_clear_resched(void) {
    g_need_resched = 0;
}

uint64_t sched_ticks(void) {
    return g_ticks;
}

uint32_t sched_uptime_ms(void) {
    return (uint32_t)g_ticks;   /* 1 tick = 1 ms */
}

uint32_t sched_preempt_count(void) {
    return g_preempt_count;
}

uint32_t sched_switch_count(void) {
    return g_switch_count;
}

void sched_poll(void) {
    if (!g_initialized) return;

    /* VMware 客户机周期任务（内部 1 秒节流）：宿主时间会漂，TTY 里
     * 也要定期回写 RTC。GUI 主循环在 gui_core 的鼠标轮询处另行驱动，
     * 两条路径都调同一个节流函数，不会重复同步。 */
    vmguest_tick();

    uint64_t now = g_ticks;
    if (now < g_last_report_tick) return;

    /* 心跳只写串口，绝不写屏幕。
     *
     * 终端屏幕属于正在打字的用户：这里每秒一行 printk 会把正在输入
     * 的命令行从中间劈开（实测 "dir" 被拆成 "d[sched] ..." 和 "i r"，
     * 提示符被顶到行尾）。心跳是给开发者确认 tick 通路用的，
     * serial-run.log 里看就够了；需要交互式查看时用 schedtest / ps。
     *
     * 频率：前 10 行每秒一次确认通路，之后 10 秒一行，避免 9600 波特
     * 串口把主循环拖慢。 */
    uint64_t interval = (g_report_count < 10u) ? 1000u : 10000u;
    if (now - g_last_report_tick < interval) return;

    g_last_report_tick = now;
    g_report_count++;

    kserial_puts("[sched] tick=");
    kserial_dec32((uint32_t)g_ticks);
    kserial_puts(" switches=");
    kserial_dec32((uint32_t)g_switch_count);
    kserial_puts(" preempts=");
    kserial_dec32((uint32_t)g_preempt_count);
    kserial_puts(" uptime_ms=");
    kserial_dec32(sched_uptime_ms());
    kserial_puts("\r\n");
}

void sched_dump(void) {
    static const char *prio_name[] = { "intr", "norm", "bgnd" };
    static const char *wait_name[] = { "-", "sleep", "io", "net", "disk", "event" };

    printk("ID  PRIO  SLICE  PREEMPT  WAIT  NAME\n");
    for (int i = 0; i < TASK_MAX; i++) {
        struct Task *t = task_by_id(i);
        if (!t || t->state == TASK_FREE) continue;

        const char *pn = (t->prio >= 0 && t->prio < TASK_PRIO_COUNT)
                             ? prio_name[t->prio] : "?";
        const char *wn = (t->wait_reason < SCHED_WAIT_REASON_COUNT)
                             ? wait_name[t->wait_reason] : "?";
        printk("%u   %s  %u/%u  %u  %s  %s\n",
               (unsigned int)t->id, pn,
               (unsigned int)t->slice_left, (unsigned int)t->slice_init,
               (unsigned int)t->preempt_count, wn, t->name);
    }
}
