/* ============================================================
 * process.h - 进程与用户地址空间（Phase 0/1）
 * ------------------------------------------------------------
 * 进程是"地址空间 + 执行上下文"的第一个真实实现：
 *   - 每个进程有独立 PML4（PML4[0] 共享内核映射，用户窗口独立）
 *   - 用户代码跑在 ring 3，只能通过 int 0x80 进入内核
 *   - 用户态缺页/非法指令只杀死当前进程，不进入内核蓝屏
 *
 * 用户虚拟地址布局（每进程私有，互不重叠）：
 *   0x0000400000000000  用户镜像（代码/数据/堆起点）
 *   0x0000400000000000 + 8MB - 64KB .. +8MB   用户栈
 *
 * struct Process 的前 8 个字段被 usermode.asm 直接按固定偏移读取，
 * 修改顺序会破坏上下文切换。process.c 内有 offsetof 静态断言。
 * ============================================================ */

#ifndef PROCESS_H
#define PROCESS_H

#include <stdint.h>
#include <stddef.h>
#include "saylter_syscall.h"

#define USER_BASE          0x0000400000000000ull
#define USER_LIMIT         0x0000400040000000ull   /* 用户窗口 1GB */
#define USER_FB_BASE       (USER_BASE + 0x20000000ull)  /* 帧缓冲映射窗口 512MB 处 */
#define USER_HEAP_BASE     (USER_BASE + 0x02000000ull)  /* PE / 用户堆起点 32MB */
#define USER_HEAP_LIMIT    (USER_BASE + 0x10000000ull)  /* 堆上限 256MB */
#define USER_STACK_SIZE    (64u * 1024u)
#define USER_STACK_TOP     (USER_BASE + 0x00800000ull)

/* 图形表面窗口：窗口内容区的离屏表面映射在这里，与帧缓冲窗口
 * （512MB）和堆（32MB~256MB）都不重叠。128MB 足够容纳 8K 级别
 * 的单窗口表面，多个应用也各有独立地址空间，互不干扰。 */
#define USER_SURF_BASE     (USER_BASE + 0x30000000ull)
#define USER_SURF_LIMIT    (USER_BASE + 0x38000000ull)

#define PROC_MAX           8
#define PROC_KSTACK_SIZE   8192u
#define PROC_QUOTA_DEFAULT (4u * 1024u * 1024u)
#define PROC_NAME_MAX      32

/* 每进程文件句柄表。
 * 句柄号就是数组下标，所以两个进程各自从 0 开始，天然互不影响；
 * 进程销毁时逐个关闭，避免 SlyzFS 模块的句柄泄漏。 */
#define PROC_MAX_FDS       16
#define PROC_FD_READ       1u
#define PROC_FD_WRITE      2u

struct ProcFile {
    void    *fh;        /* SlyzFS 句柄；0 = 空闲槽 */
    uint32_t flags;     /* PROC_FD_* 位 */
    uint32_t pos;       /* 当前读写偏移（统计用） */
    uint32_t size;      /* 打开时 stat 到的文件大小 */
    uint32_t mode;      /* 权限位 */
    uint32_t type;      /* 1=文件 2=目录 */
    char     name[32];  /* 打开时的文件名（不含路径），供 SYS_FSTAT 使用 */
};

/* 进程邮箱：定长消息、拷贝传递，深度固定。
 * 服务化之后，文件系统/网络服务靠它接收请求。 */
#define PROC_MSG_DEPTH 4
#define PROC_MSG_BYTES SAYLTER_MSG_BYTES

struct ProcMsg {
    uint32_t from;
    uint32_t len;
    uint8_t  data[PROC_MSG_BYTES];
};

struct ProcPort {
    struct ProcMsg msgs[PROC_MSG_DEPTH];
    uint32_t head;
    uint32_t tail;
    uint32_t count;
    uint8_t  open;
};

/* 用户 CS/SS：GDT 0x30 用户代码 DPL3，0x28 用户数据 DPL3 */
#define USER_CS_SEL        0x33u
#define USER_SS_SEL        0x2Bu

enum {
    PROC_FREE = 0,
    PROC_READY,
    PROC_RUNNING,
    PROC_EXITED,
    PROC_FAULTED
};

/* 系统调用号见 saylter_syscall.h（内核与用户程序共享）。 */

/* 用户态陷阱帧（usermode.asm 压栈顺序，禁止调整字段顺序） */
struct ExcFrame {
    uint64_t rax, rbx, rcx, rdx, rsi, rdi, rbp;
    uint64_t r8, r9, r10, r11, r12, r13, r14, r15;
    uint64_t vec, err;
    uint64_t rip, cs, rflags, rsp, ss;
};

struct SysFrame {
    uint64_t rax, rbx, rcx, rdx, rsi, rdi, rbp;
    uint64_t r8, r9, r10, r11, r12, r13, r14, r15;
    uint64_t rip, cs, rflags, rsp, ss;
};

/* 可恢复的用户上下文（时间片抢占时保存/恢复）。
 * 字段顺序与 usermode.asm 的压栈顺序一致。 */
struct UserContext {
    uint64_t rax, rbx, rcx, rdx, rsi, rdi, rbp;
    uint64_t r8, r9, r10, r11, r12, r13, r14, r15;
    uint64_t rip, cs, rflags, rsp, ss;
};

struct Process {
    /* ---- usermode.asm 固定偏移区（勿动顺序） ---- */
    uint64_t kernel_rsp;        /* 0  : 进入用户态前保存的内核栈指针 */
    uint64_t cr3;               /* 8  : 进程 PML4 物理地址 */
    uint64_t kernel_cr3;        /* 16 : 内核 CR3（返回时恢复） */
    uint64_t user_rip;          /* 24 */
    uint64_t user_rsp;          /* 32 */
    uint64_t user_rflags;       /* 40 */
    uint64_t user_cs;           /* 48 */
    uint64_t user_ss;           /* 56 */
    /* ---- C 侧字段 ---- */
    uint64_t kernel_stack_top;  /* TSS.RSP0 */
    int      pid;
    int      state;
    int      exit_code;
    uint32_t quota;
    uint32_t used_bytes;
    char     name[PROC_NAME_MAX];

    /* ---- 抢占式调度 ---- */
    struct UserContext ctx;     /* 被抢占时的完整用户上下文 */
    uint32_t slice_left;        /* 本时间片剩余 tick */
    uint32_t need_resched;      /* SYS_YIELD 请求 */
    uint32_t ticks_run;         /* 累计占用 tick（统计） */
    uint64_t fb_va;             /* 已映射的帧缓冲用户地址（0 = 未映射） */
    uint64_t fb_size;
    uint64_t heap_brk;          /* 用户堆当前断点（SYS_SBRK） */
    uint64_t teb_va;            /* Windows PE 的 TEB 用户地址（0 = 未建立） */

    /* 文件句柄表：句柄号 = 下标，进程私有命名空间。 */
    struct ProcFile files[PROC_MAX_FDS];
    uint32_t files_open;        /* 已占用槽数（统计 / 泄漏检测） */

    /* 能力位与邮箱：服务化与 IPC 的地基。 */
    uint32_t caps;
    struct ProcPort port;

    /* FXSAVE 区域（512 字节，16 字节对齐）：只保存 XMM/x87，
     * 内核自身不执行 SSE，切换进程时显式保存/恢复。 */
    uint8_t fpu[512] __attribute__((aligned(16)));
};

/* usermode.asm 的 P_CTX = 128 必须与结构体布局一致：每次 run_slice
 * 重新进入用户态时，汇编从 ctx 恢复 callee-saved 寄存器（rbp 等），
 * 偏移漂移会让长期运行的服务在 yield 之后立刻缺页。 */
_Static_assert(offsetof(struct Process, ctx) == 128, "ctx offset must be 128");

struct ProcessCrash {
    int      valid;
    int      pid;
    uint32_t vector;
    uint64_t rip;
    uint64_t cr2;
    uint64_t err;
    char     name[PROC_NAME_MAX];
};

/* 初始化 GDT/TSS/IDT（替换 pm.asm 的引导期表，保留定时器/键盘门）。
 * 必须在 vm_init 之后、第一次创建进程之前调用。 */
void process_init(void);
int  process_ready(void);

struct Process *process_current(void);

/* 创建进程：分配 PML4、映射用户栈。失败返回 0。 */
struct Process *process_create(const char *name, uint32_t quota);

/* 带能力位创建：caps 是 SAYLTER_CAP_* 的位或。内核与特权服务用它，
 * 普通程序由 process_create 授予 CAP_FS。 */
struct Process *process_create_caps(const char *name, uint32_t quota,
                                    uint32_t caps);

/* 把一段扁平镜像复制到 USER_BASE 起（按需映射页面）。成功返回 1。 */
int process_load_image(struct Process *p, const void *image, uint32_t len);

/* 为进程映射一个零填充的用户页（va 需页对齐）。返回 1 = 成功。 */
int process_map_page(struct Process *p, uint64_t va);

/* 进入用户态执行，直到进程退出或故障。返回退出码或负值。 */
int process_run(struct Process *p);

/* 销毁进程并回收全部用户页/页表页。运行中的进程不能销毁。 */
void process_destroy(struct Process *p);

void process_dump(void);

/* 最近一次用户态故障（供 GUI 崩溃弹窗读取）。 */
const struct ProcessCrash *process_last_crash(void);

/* 崩溃策略回调：返回 1 = 重启应用，0 = 关闭。
 * 只有 GUI 会话会注册（TTY 模式下保持 NULL，直接打印信息）。 */
typedef int (*ProcessCrashHandler)(const struct ProcessCrash *crash);
void process_set_crash_handler(ProcessCrashHandler fn);

/* kernel 内自测：两个进程映射同一 VA、数据互不可见、销毁后帧数复原。 */
int process_selftest(void);

/* 句柄隔离自测：两个进程各自打开文件，句柄号相同但实例独立，
 * 一个进程关闭不影响另一个；进程销毁后槽位全部释放。 */
int process_fd_selftest(void);

/* Ring3 地基自测：能力位拦截越权、进程邮箱收发与队列上限。 */
int process_ring3_selftest(void);

/* ============================================================
 * Ring3 服务宿主与守护（Track 01）
 * ------------------------------------------------------------
 * 一个服务就是"带生命周期策略的 ring3 进程"：
 *   - 内核登记镜像、能力位与重启上限，进程只能靠 SYS_* 原语访问
 *     硬件（CAP_BLK 块设备 / CAP_NET 网卡 / CAP_GPU 帧缓冲）；
 *   - 由 shell / GUI 的空闲轮转驱动，每轮一个时间片，常驻进程
 *     不会因为时间预算被杀掉；
 *   - 崩溃或非零退出后延迟 PROC_SVC_RESTART_MS 重启，超过上限
 *     标记 FAILED 并留下审计记录；正常退出视为一次性任务；
 *   - 每次重启都新建进程，崩溃进程的句柄、邮箱与能力位不会被复用。
 * ============================================================ */

#define PROC_SVC_MAX           8
#define PROC_SVC_NAME_MAX      24
#define PROC_SVC_RESTART_MS    600u    /* 崩溃后的重启延迟（验收线 < 2s） */
#define PROC_SVC_MAX_RESTARTS  5u
#define PROC_SVC_RUN_TICKS     3u      /* 单次轮转给一个服务的时间片 */
/* 服务进程的地址空间配额上限（按需计费，不预分配）。
 * 文件系统服务要把 48MB BSS 的 SlyzFS 模块整个搬进用户空间，
 * 默认 4MB 配额会在模块加载时直接失败。 */
#define PROC_SVC_QUOTA         (64u * 1024u * 1024u)

enum {
    PROC_SVC_FREE = 0,
    PROC_SVC_STOPPED,
    PROC_SVC_RUNNING,
    PROC_SVC_FAILED
};

struct ProcServiceInfo {
    char     name[PROC_SVC_NAME_MAX];
    int      state;
    int      pid;
    uint32_t caps;
    uint32_t starts;
    uint32_t restarts;
    uint32_t max_restarts;
    uint32_t last_status;
    uint64_t restarted_at_ms;
};

/* 登记一个服务（同名只允许登记一次）。返回 0 = 成功。 */
int process_service_register(const char *name, const unsigned char *image,
                             uint32_t len, uint32_t caps,
                             uint32_t max_restarts);

/* 启动 / 停止服务。start 会把重启计数清零后重新拉起。 */
int process_service_start(const char *name);
int process_service_stop(const char *name);

/* 空闲轮转：回收已退出/崩溃的服务、按延迟重启、给存活服务一个时间片。
 * 返回 1 = 本轮有服务被运行，0 = 没有可运行的服务。 */
int process_service_poll(void);

/* 导出服务表快照，返回总条数（可能大于 cap）。 */
int process_service_count(struct ProcServiceInfo *out, int cap);

/* 服务宿主自测：崩溃重启、重启间隔、重启上限、正常退出不重启。 */
int process_service_selftest(void);

/* 切片式运行：常驻进程各跑一个时间片后交还 CPU，进程保留。
 * 预算到点返回 PROC_RUN_SLICE_OUT。 */
#define PROC_RUN_SLICE_OUT (-5)
int process_run_batch_resume(struct Process **list, int count, uint32_t max_ticks);

/* ============================================================
 * 内核态服务调用（Track 01：文件系统 / 网络 / 合成的 RPC 客户端）
 * ------------------------------------------------------------
 * 内核里的 VFS（以及后续的 net / gui）要在 ring3 服务上完成一次
 * 同步请求，就必须在内核上下文里"借用"服务进程一小段时间：
 *
 *   1. 保存当前 CPU 的调度状态（内核可能正处在某个进程的系统调用
 *      中间，栈上还压着调用者的内核帧）；
 *   2. 把服务进程作为唯一可运行项跑一个切片，它处理完请求后主动
 *      SYS_YIELD，调度器立刻把控制交还这里；
 *   3. 从内核邮箱取出回复，恢复调度状态与 TSS.RSP0，继续执行。
 *
 * 这条路径不会创建线程、不会切换地址空间之外的状态，也不会让
 * 服务进程的时间片无限延长：每次只跑 max_ticks 个定时器 tick，
 * 超时就返回超时错误，由调用方决定重试还是回退。
 *
 * 返回：>= 0 = 收到的回复字节数；SAYLTER_ETIMEDOUT（负值）=
 * 超时 / 服务不在；SAYLTER_ENOENT = 服务未注册。
 * ============================================================ */

/* 按服务名查找当前 pid；不存在或未运行时返回 -1。 */
int process_service_pid(const char *name);

/* 同步 RPC。req/rep 是内核缓冲，长度不得超过 PROC_MSG_BYTES。 */
int process_service_rpc(const char *name, const void *req, uint32_t req_len,
                        void *rep, uint32_t rep_len, uint32_t timeout_ms);

/* 服务镜头：只运行指定服务一个切片（已在本文件内保存/恢复调度状态）。 */
int process_service_run_slice(const char *name, uint32_t ticks);

/* 运行内嵌的 ring3 演示程序（打印 + 故意野指针）。 */
int process_run_usertest(void);

/* 运行一段内嵌的 ring3 扁平镜像（如 fdtest），返回进程退出码；
 * 负数表示创建/加载失败或用户态故障。 */
int process_run_blob(const char *name, const unsigned char *image, uint32_t len);

/* 文件句柄闭环测试：ring3 syscall 路径 + 内核句柄隔离自测。
 * 返回 1 = 全部通过。 */
int process_run_fdtest(void);

/* ============================================================
 * 抢占式多进程调度（Phase 2）
 * ------------------------------------------------------------
 * 定时器（IRQ0, ~18.2Hz）在用户态触发时间片轮转；内核态不抢占。
 * 单个进程死循环 / 崩溃都不会饿死其他进程。
 * ============================================================ */

/* 以轮转方式运行一组已就绪进程，直到：
 *   - 全部退出/崩溃，或
 *   - 达到 max_ticks 个定时器 tick（剩余进程被标记 EXITED）。
 * 返回后调用方负责 process_destroy。 */
int process_run_batch(struct Process **list, int count, uint32_t max_ticks);

/* 定时器 tick 计数 / 调度统计 */
uint32_t process_timer_ticks(void);
uint32_t process_switches(void);

/* 抢占式调度自测：死循环进程 + 打印进程 + 崩溃进程同时运行。 */
int process_schedtest(void);

/* ============================================================
 * SMP 用户调度（Phase 10）
 * ------------------------------------------------------------
 * 每颗 CPU 有独立调度状态；AP 加载自己的 GDT/TSS 后可以进入
 * ring3。共享队列把一批进程原子分给各核执行。
 * ============================================================ */

/* AP 初始化：加载本核 GDT/TSS 与共享 IDT。 */
void process_ap_setup(int cpu);

/* AP 空闲循环调用：完成初始化并领取队列中的用户进程。 */
void process_ap_poll(int cpu);

/* BSP 发布一批进程，由 BSP + 在线 AP 共同执行。返回完成数。 */
int process_run_batch_smp(struct Process **list, int count, uint32_t max_ticks);

/* 多核用户调度自测（shell: smpusertest）。 */
int process_smp_selftest(void);

#endif /* PROCESS_H */
