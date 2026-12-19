/* ============================================================
 * task.h - 任务、内存配额与协作式调度
 * ------------------------------------------------------------
 * 任务不是完整的进程（没有独立地址空间），但具备：
 *   - 独立内核栈（静态池）
 *   - 独立内存配额与分配记账
 *   - 状态机 FREE / READY / RUNNING / BLOCKED / DEAD
 *   - 可被 OOM 回收：配额超限时任务被标记 DEAD 并释放全部内存
 * 调度为抢占式：IRQ0（PIT 1 kHz）扣时间片，到点由中断出口切换。
 * 协作式 task_yield() 仍保留，语义是"立即放弃剩余时间片"。
 * 每个任务持有独立的内核栈（x86_64 System V AMD64 调用约定）。
 * 两条切换路径的栈帧布局不同，见 sched.h 顶部说明。
 * 真正的硬件分页与地址空间隔离尚未实现，见 README 的已知限制。
 * ============================================================ */

#ifndef TASK_H
#define TASK_H

#include <stdint.h>

/* 任务槽位：0 号是内核/GUI 主任务，其余给音频驱动、语言服务、
 * 后台 HTTP 请求、shell 的 Slyz 任务。原来 4 个槽在"音频 + 语言 +
 * 浏览器请求"同时存在时会占满，第 4 个 task_spawn 直接失败。 */
#define TASK_MAX           8
/* 任务栈必须容纳整条网络/TLS 调用链：net_http_get_ex 的 URL/TCP 局部
 * 缓冲约 2.3KB，TLS 握手的 RSA/证书路径还要再叠几层。旧的 8KB 只够跑
 * VM 解释器，一旦把 HTTP 请求搬到后台任务就会撞穿栈底，因此统一提到
 * 32KB（4 个任务共 128KB BSS，相对内核体积可以忽略）。 */
#define TASK_STACK_SIZE    32768
#define TASK_QUOTA_DEFAULT (64u * 1024u)
#define TASK_BLOCKS        8
#define TASK_NAME_MAX      32
#define TASK_QUOTA_UNLIMITED 0xFFFFFFFFu

enum {
    TASK_FREE = 0,
    TASK_READY,
    TASK_RUNNING,
    TASK_BLOCKED,
    TASK_DEAD
};

/* 多级就绪队列的优先级。数值越小越优先。 */
enum {
    TASK_PRIO_INTERACTIVE = 0,
    TASK_PRIO_NORMAL      = 1,
    TASK_PRIO_BACKGROUND  = 2,
    TASK_PRIO_COUNT
};

struct Task {
    int      id;
    int      state;
    char     name[TASK_NAME_MAX];
    uint64_t rsp;            /* 协作切换帧的栈顶 */
    void   (*entry)(void);

    /* 抢占式调度 */
    int      prio;           /* TASK_PRIO_* */
    uint32_t slice_left;     /* 剩余时间片（tick） */
    uint32_t slice_init;     /* 初始时间片（tick） */
    uint32_t wait_reason;    /* SCHED_WAIT_*，仅 BLOCKED 有效 */
    uint32_t wait_deadline;  /* tick 绝对超时，0 = 无限等待 */
    uint64_t irq_rsp;        /* 被中断抢占时完整现场帧的栈顶 */
    uint32_t preempt_count;  /* 被抢占次数（任务管理器可见） */

    /* 内存配额与记账 */
    uint32_t quota;
    uint32_t used;
    uint32_t peak;
    uint32_t allocs;
    uint32_t faults;

    /* 执行统计 */
    uint32_t steps;
    uint32_t disk_written;   /* 该任务经 SlyzFS 写出的字节数（任务管理器显示） */
    int      exit_code;

    /* 该任务名下的分配块，退出时统一回收 */
    void    *blocks[TASK_BLOCKS];
    uint32_t block_sizes[TASK_BLOCKS];
    int      block_count;
};

void task_init(void);

struct Task *task_current(void);

/* 当前任务号（-1 表示调度器尚未初始化）。 */
int  task_current_id(void);

/* 由调度器在切换时更新"当前任务"游标。 */
void task_set_current(int id);

struct Task *task_by_id(int id);

/* 创建任务；成功返回任务号，失败返回 -1。 */
int task_spawn(const char *name, void (*entry)(void), uint32_t quota);

/* 主动让出 CPU；没有其他就绪任务时立即返回。 */
void task_yield(void);

/* 结束当前任务，不再返回。 */
void task_exit(int code);

/* 当前任务执行一步（VM 每 N 条指令调用一次），内部会周期性 yield。 */
void task_account_step(void);

/* 内存：配额检查 + 实际分配。失败（超配额或物理堆耗尽）返回 0。 */
void *task_alloc(uint32_t bytes);
void task_free(void *ptr);

/* 回收当前任务名下全部内存 */
void task_release_all(void);

/* OOM：打印并杀死当前任务，不返回。 */
void task_oom_kill(uint32_t requested);

/* 杀死指定任务（id 1..TASK_MAX-1）。内核任务 0 不可杀，返回 0。 */
int task_kill(int id);

/* 等待指定任务结束（协作式） */
void task_wait(int id);

int  task_count_alive(void);
uint32_t task_total_used(void);

/* 磁盘写入记账：SlyzFS 的写入路径在完成一次写后调用，
 * 把字节数记到当前任务名下；内核上下文（当前任务为 0）同样记账。 */
void task_account_disk(uint32_t bytes);
uint32_t task_total_disk_written(void);

/* ps 输出 */
void task_dump(void);

#endif /* TASK_H */
