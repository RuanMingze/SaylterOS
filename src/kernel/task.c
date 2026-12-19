/* ============================================================
 * task.c - 任务、内存配额与抢占式调度
 * ------------------------------------------------------------
 * 每个任务持有独立内核栈（x86_64 System V AMD64 调用约定）。
 * 调度已从"只在主动让出时切换"升级为抢占式：
 *
 *   - 时钟中断（PIT 1 kHz）扣时间片，到点由中断出口切换；
 *   - 主动让出通过 `int $0x81` 走同一套保存/恢复出口；
 *   - 每个任务只有一种栈帧（15 个 GPR + iret 帧），由
 *     sched_switch_from_irq 统一保存与恢复。
 *
 * 这样就不存在"协作帧 / 中断帧"两套布局混用导致的栈错位，
 * 只需保证保存方与恢复方永远配对（都走中断出口）。
 *
 * 本文件只负责任务生命周期、内存配额与记账；调度策略在 sched.c。
 * ============================================================ */

#include "task.h"
#include "sched.h"
#include "mem.h"
#include "tty.h"

static struct Task g_tasks[TASK_MAX];
static uint8_t g_stacks[TASK_MAX][TASK_STACK_SIZE] __attribute__((aligned(16)));
static int g_initialized = 0;
static int g_current = -1;

/* 与 sched.c 的 SCHED_IRQ_FRAME_QWORDS 保持一致：
 * 15 个通用寄存器 + rip/cs/rflags/rsp/ss。 */
#define TASK_IRQ_FRAME_QWORDS 20u

/* 段选择子：不能写死。BIOS 引导走 pm.asm 的 GDT（0x18 / 0x20），
 * UEFI 引导走固件自带的 GDT，选择子编号完全不同。构造中断帧时
 * 直接继承"当前正在运行"的 CS/SS，两条引导路径都成立。 */
static uint16_t task_read_cs(void) {
    uint16_t v;
    __asm__ volatile ("movw %%cs, %0" : "=r"(v));
    return v;
}

static uint16_t task_read_ss(void) {
    uint16_t v;
    __asm__ volatile ("movw %%ss, %0" : "=r"(v));
    return v;
}

/* 继承当前 RFLAGS 并强制打开中断（新任务必须能被打断，
 * 否则抢占式调度对它是失效的）。 */
static uint64_t task_read_rflags_if(void) {
    uint64_t v;
    __asm__ volatile ("pushfq; popq %0" : "=r"(v));
    return v | 0x200ull;
}

/* ============================================================
 * 内部工具
 * ============================================================ */

static void task_release_blocks(struct Task *t) {
    for (int i = 0; i < t->block_count; i++) {
        if (t->blocks[i]) {
            kfree(t->blocks[i]);
            t->blocks[i] = 0;
        }
        t->block_sizes[i] = 0;
    }
    t->block_count = 0;
    t->used = 0;
}

/* 任务第一次被调度时从这里进入。
 * 由 iretq 直接跳入，没有 call 压的返回地址，因此栈顶按调用约定
 * 预留了"入口 rsp % 16 == 8"的位置（见 task_spawn 里的 run_rsp）。 */
static void task_trampoline(void) {
    struct Task *t = task_current();
    if (t && t->entry) {
        t->entry();
    }
    task_exit(0);
}

static void task_set_name(struct Task *t, const char *name) {
    int i = 0;
    if (name) {
        while (name[i] && i < TASK_NAME_MAX - 1) {
            t->name[i] = name[i];
            i++;
        }
    }
    t->name[i] = '\0';
}

/* ============================================================
 * 初始化与查询
 * ============================================================ */

void task_init(void) {
    if (g_initialized) return;

    for (int i = 0; i < TASK_MAX; i++) {
        g_tasks[i].id = i;
        g_tasks[i].state = TASK_FREE;
        g_tasks[i].rsp = 0;
        g_tasks[i].entry = 0;
        g_tasks[i].quota = TASK_QUOTA_DEFAULT;
        g_tasks[i].used = 0;
        g_tasks[i].peak = 0;
        g_tasks[i].allocs = 0;
        g_tasks[i].faults = 0;
        g_tasks[i].steps = 0;
        g_tasks[i].disk_written = 0;
        g_tasks[i].exit_code = 0;
        g_tasks[i].block_count = 0;
        g_tasks[i].name[0] = '\0';

        g_tasks[i].prio = TASK_PRIO_NORMAL;
        g_tasks[i].slice_init = SCHED_SLICE_NORMAL;
        g_tasks[i].slice_left = SCHED_SLICE_NORMAL;
        g_tasks[i].wait_reason = SCHED_WAIT_NONE;
        g_tasks[i].wait_deadline = 0;
        g_tasks[i].irq_rsp = 0;
        g_tasks[i].preempt_count = 0;
    }

    /* 任务 0 是内核/shell 任务：配额不设上限，交互优先级。
     * 它没有构造好的中断帧——第一次被抢占或让出时由
     * sched_switch_from_irq 现场保存，不需要预先准备。 */
    g_tasks[0].state = TASK_RUNNING;
    g_tasks[0].quota = TASK_QUOTA_UNLIMITED;
    g_tasks[0].prio = TASK_PRIO_INTERACTIVE;
    g_tasks[0].slice_init = SCHED_SLICE_INTERACTIVE;
    g_tasks[0].slice_left = SCHED_SLICE_INTERACTIVE;
    task_set_name(&g_tasks[0], "kernel");

    g_current = 0;
    g_initialized = 1;
}

struct Task *task_current(void) {
    if (!g_initialized || g_current < 0) return 0;
    return &g_tasks[g_current];
}

int task_current_id(void) {
    return g_current;
}

void task_set_current(int id) {
    if (id < 0 || id >= TASK_MAX) return;
    g_current = id;
}

struct Task *task_by_id(int id) {
    if (id < 0 || id >= TASK_MAX) return 0;
    return &g_tasks[id];
}

/* ============================================================
 * 创建任务
 * ============================================================ */

int task_spawn(const char *name, void (*entry)(void), uint32_t quota) {
    if (!g_initialized) task_init();
    if (!name || !entry) return -1;

    int id = -1;
    for (int i = 1; i < TASK_MAX; i++) {
        if (g_tasks[i].state == TASK_FREE || g_tasks[i].state == TASK_DEAD) {
            id = i;
            break;
        }
    }
    if (id < 0) return -1;

    struct Task *t = &g_tasks[id];
    t->state = TASK_READY;
    t->quota = quota ? quota : TASK_QUOTA_DEFAULT;
    t->used = 0;
    t->peak = 0;
    t->allocs = 0;
    t->faults = 0;
    t->steps = 0;
    t->disk_written = 0;
    t->exit_code = 0;
    t->block_count = 0;
    t->entry = entry;

    t->prio = TASK_PRIO_NORMAL;
    t->slice_init = SCHED_SLICE_NORMAL;
    t->slice_left = SCHED_SLICE_NORMAL;
    t->wait_reason = SCHED_WAIT_NONE;
    t->wait_deadline = 0;
    t->preempt_count = 0;

    task_set_name(t, name);

    /* 构造中断帧（从高地址到低地址）：
     *
     *   ss, rsp, rflags, cs, rip, rax, rbx, ..., r14, r15
     *
     * 栈顶（最低地址）必须是 r15——isr_timer 的 push 顺序以 rax 开头、
     * r15 结尾，恢复时先 pop r15。帧里的 rsp 指向 trampoline 的运行栈，
     * 按调用约定留出"入口 rsp % 16 == 8"（模拟被 call 进入）。 */
    uint64_t stack_top_addr = (uint64_t)(uintptr_t)(g_stacks[id] + TASK_STACK_SIZE);
    uint64_t *top = (uint64_t *)(uintptr_t)stack_top_addr;

    uint64_t frame_base = stack_top_addr - (uint64_t)TASK_IRQ_FRAME_QWORDS * 8ull;
    uint64_t run_rsp = frame_base - 8ull;

    uint16_t init_ss = task_read_ss();
    uint16_t init_cs = task_read_cs();
    uint64_t init_rflags = task_read_rflags_if();

    *(--top) = (uint64_t)init_ss;                       /* ss   */
    *(--top) = run_rsp;                                 /* rsp  */
    *(--top) = init_rflags;                             /* rflags */
    *(--top) = (uint64_t)init_cs;                       /* cs   */
    *(--top) = (uint64_t)(uintptr_t)task_trampoline;    /* rip  */

    for (int i = 0; i < 15; i++) {                      /* rax..r15 */
        *(--top) = 0;
    }

    t->irq_rsp = (uint64_t)(uintptr_t)top;
    t->rsp = t->irq_rsp;

    return id;
}

/* ============================================================
 * 让出与退出
 * ============================================================ */

void task_yield(void) {
    if (!g_initialized) return;
    sched_yield_now();
}

void task_exit(int code) {
    struct Task *t = task_current();
    if (!t) return;

    task_release_blocks(t);
    t->state = TASK_DEAD;
    t->exit_code = code;

    /* 切到其他就绪任务。DEAD 任务不在任何就绪队列里，正常情况下
     * 永远不会再被调度回来；万一系统里只剩它自己，切换函数会原地
     * 返回，下面的停机循环兜底。 */
    sched_yield_now();

    for (;;) {
        __asm__ volatile ("cli; hlt");
    }
}

void task_account_step(void) {
    struct Task *t = task_current();
    if (!t) return;

    t->steps++;
    if ((t->steps & 0x3FFu) == 0) {
        task_yield();
    }
}

/* ============================================================
 * 内存配额
 * ============================================================ */

void *task_alloc(uint32_t bytes) {
    struct Task *t = task_current();
    if (!t) {
        return kmalloc_tag(bytes, "task");
    }

    if (t->quota != TASK_QUOTA_UNLIMITED) {
        if (t->used + bytes > t->quota) {
            t->faults++;
            return 0;
        }
    }

    void *ptr = kmalloc_tag(bytes, "task");
    if (!ptr) return 0;

    if (t->block_count < TASK_BLOCKS) {
        t->blocks[t->block_count] = ptr;
        t->block_sizes[t->block_count] = bytes;
        t->block_count++;
    }

    t->used += bytes;
    t->allocs++;
    if (t->used > t->peak) t->peak = t->used;
    return ptr;
}

void task_free(void *ptr) {
    struct Task *t = task_current();
    if (!t || !ptr) return;

    for (int i = 0; i < t->block_count; i++) {
        if (t->blocks[i] == ptr) {
            uint32_t size = t->block_sizes[i];
            kfree(ptr);
            if (t->used >= size) t->used -= size;

            for (int j = i; j < t->block_count - 1; j++) {
                t->blocks[j] = t->blocks[j + 1];
                t->block_sizes[j] = t->block_sizes[j + 1];
            }
            t->block_count--;
            t->blocks[t->block_count] = 0;
            t->block_sizes[t->block_count] = 0;
            return;
        }
    }
}

void task_release_all(void) {
    struct Task *t = task_current();
    if (t) task_release_blocks(t);
}

void task_oom_kill(uint32_t requested) {
    struct Task *t = task_current();
    if (!t) return;

    printk("[OOM] task '%s': requested %u bytes, quota %u, used %u\n",
           t->name, (unsigned int)requested,
           (unsigned int)t->quota, (unsigned int)t->used);
    printk("[OOM] task '%s' killed, releasing %u bytes\n",
           t->name, (unsigned int)t->used);

    t->state = TASK_DEAD;
    t->exit_code = -2;
    task_release_blocks(t);

    sched_yield_now();

    for (;;) {
        __asm__ volatile ("cli; hlt");
    }
}

/* ============================================================
 * 终止与等待
 * ============================================================ */

int task_kill(int id) {
    if (!g_initialized) return 0;
    if (id <= 0 || id >= TASK_MAX) return 0;   /* 内核任务不可杀 */

    struct Task *t = &g_tasks[id];
    if (t->state == TASK_FREE || t->state == TASK_DEAD) return 0;

    /* 只能从内核任务发起：任务杀自己会让当前栈失效。 */
    struct Task *cur = task_current();
    if (!cur || cur->id != 0) return 0;

    /* 抢占式调度下目标可能正处于 RUNNING（例如刚被唤醒还没切走），
     * 只要不是"我自己"就允许终止；它的栈会在下次调度时被丢弃。 */
    if (t->state == TASK_RUNNING) return 0;

    task_release_blocks(t);
    t->state = TASK_DEAD;
    t->exit_code = -3;
    return 1;
}

void task_wait(int id) {
    struct Task *t = task_by_id(id);
    if (!t) return;

    int guard = 0;
    while (t->state != TASK_DEAD && t->state != TASK_FREE) {
        int alive = task_count_alive();
        if (alive <= 1) break;

        sched_yield_now();
        if (++guard > 1000000) break;
    }
}

int task_count_alive(void) {
    int n = 0;
    for (int i = 0; i < TASK_MAX; i++) {
        if (g_tasks[i].state == TASK_READY ||
            g_tasks[i].state == TASK_RUNNING ||
            g_tasks[i].state == TASK_BLOCKED) {
            n++;
        }
    }
    return n;
}

uint32_t task_total_used(void) {
    uint32_t total = 0;
    for (int i = 0; i < TASK_MAX; i++) {
        total += g_tasks[i].used;
    }
    return total;
}

void task_account_disk(uint32_t bytes) {
    if (!g_initialized) return;
    if (g_current < 0 || g_current >= TASK_MAX) return;
    g_tasks[g_current].disk_written += bytes;
}

uint32_t task_total_disk_written(void) {
    uint32_t total = 0;
    for (int i = 0; i < TASK_MAX; i++) {
        total += g_tasks[i].disk_written;
    }
    return total;
}

void task_dump(void) {
    static const char *state_name[] = { "free", "ready", "run", "blocked", "dead" };

    printk("ID  STATE    QUOTA   USED   PEAK   STEPS  PREEMPT  NAME\n");
    for (int i = 0; i < TASK_MAX; i++) {
        struct Task *t = &g_tasks[i];
        if (t->state == TASK_FREE) continue;

        int si = t->state;
        if (si < 0 || si > TASK_DEAD) si = TASK_FREE;
        printk("%u   %s   %u  %u  %u  %u  %u  %s\n",
               (unsigned int)t->id,
               state_name[si],
               (unsigned int)t->quota,
               (unsigned int)t->used,
               (unsigned int)t->peak,
               (unsigned int)t->steps,
               (unsigned int)t->preempt_count,
               t->name);
    }
}
