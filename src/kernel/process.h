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
#include "saylter_syscall.h"

#define USER_BASE          0x0000400000000000ull
#define USER_LIMIT         0x0000400040000000ull   /* 用户窗口 1GB */
#define USER_FB_BASE       (USER_BASE + 0x20000000ull)  /* 帧缓冲映射窗口 512MB 处 */
#define USER_HEAP_BASE     (USER_BASE + 0x02000000ull)  /* PE / 用户堆起点 32MB */
#define USER_HEAP_LIMIT    (USER_BASE + 0x10000000ull)  /* 堆上限 256MB */
#define USER_STACK_SIZE    (64u * 1024u)
#define USER_STACK_TOP     (USER_BASE + 0x00800000ull)

#define PROC_MAX           8
#define PROC_KSTACK_SIZE   8192u
#define PROC_QUOTA_DEFAULT (4u * 1024u * 1024u)
#define PROC_NAME_MAX      32

/* 进程能力位：只有内核加载的服务进程会拿到这些能力。
 * 普通应用即使猜到 syscall 号也会被 EPERM 拒绝。 */
#define PROC_CAP_NET       0x0001u
#define PROC_CAP_FS_SHARE  0x0002u
#define PROC_CAP_AUTH      0x0004u
/* 远程控制被控端专用：映射显示面（只读）、注入鼠标键盘、
 * 在未绑定共享目录的情况下监听端口。默认关闭，只有内核加载的
 * rcd 服务镜像拥有。 */
#define PROC_CAP_REMOTE    0x0008u
/* 静态站点专用：允许监听 80/443，并读取站点 TLS 证书与私钥。 */
#define PROC_CAP_SITE      0x0010u

#define PROC_FS_FDS        16
#define PROC_NET_FDS       8
#define PROC_VERIFIED_UIDS 8
#define PROC_SHARE_MAX     64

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

    /* FXSAVE 区域（512 字节，16 字节对齐）：只保存 XMM/x87，
     * 内核自身不执行 SSE，切换进程时显式保存/恢复。 */
    uint8_t fpu[512] __attribute__((aligned(16)));

    /* ---- Ring3 常驻服务 ----
     * 这些字段不参与 usermode.asm 的固定偏移，只能追加在末尾。 */
    uint32_t caps;                 /* PROC_CAP_* */
    uint32_t fs_uid;               /* 当前文件系统凭证（0..255） */
    char     share_root[PROC_SHARE_MAX]; /* FS 沙箱根；空 = 不限制 */
    void    *fs_fds[PROC_FS_FDS];  /* SlyzFS 句柄，0 = 空闲 */
    int      net_slots[PROC_NET_FDS]; /* fd -> net.c 服务端槽位，-1 = 空闲 */
    uint32_t verified_uids[PROC_VERIFIED_UIDS];
    uint32_t verified_exp[PROC_VERIFIED_UIDS];
    uint32_t auth_fail_count;
    uint32_t auth_lock_until;
    /* 本进程通过 SYS_NET_LISTEN 打开的监听端口（0 = 未监听）。
     * 服务停止/崩溃时据此只关闭自己的端口，不影响另一个服务。 */
    uint16_t net_listen_port;
    uint16_t net_listen_port2;   /* 站点服务同时监听 HTTP/HTTPS 两个端口 */
    uint16_t reserved_listen;
};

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

/* 运行内嵌的 ring3 演示程序（打印 + 故意野指针）。 */
int process_run_usertest(void);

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

/* ============================================================
 * Ring3 常驻服务（WebDAV 等）
 * ------------------------------------------------------------
 * 服务镜像由 build.ps1 打包成带 SaylterServiceHeader 的平坦二进制，
 * 以 PROC_CAP_NET | PROC_CAP_FS_SHARE | PROC_CAP_AUTH 加载。
 *
 * 调度模型：内核在 shell/GUI/登录的空闲点调用 process_service_poll()，
 * 用一个时间片进入 Ring3；服务通过 SYS_SERVICE_YIELD/WAIT 或定时器
 * 抢占回到内核。服务崩溃只标记 PROC_FAULTED，由 supervisor 重新加载。 */
int  process_service_start(const uint8_t *blob, uint32_t blob_size,
                           const char *name, const char *share_root);
int  process_service_start_embedded(const char *name, const char *share_root);
void process_service_poll(void);
int  process_service_running(void);
int  process_service_pid(void);
void process_service_stop(void);
void process_service_set_program(const char *path);
const char *process_service_program(void);

/* ============================================================
 * 远程控制被控端（rcd）
 * ------------------------------------------------------------
 * 与 WebDAV 守护进程并列的第二个 Ring3 常驻服务。它拥有
 * PROC_CAP_NET | PROC_CAP_REMOTE，可以只读映射显示面并注入输入。
 * 默认不启动；只有 etc\remote.cfg 里 enabled=1 且用户显式
 * `remote start` 后才会运行。 */
int  process_remote_start_embedded(uint16_t port);
int  process_remote_running(void);
int  process_remote_pid(void);
void process_remote_stop(void);
/* 内核侧 kickall 计数器：shell 命令递增，被控端在下一个调度点
 * 观察到变化后关闭全部会话。返回递增后的值。 */
uint32_t process_remote_kickall(void);
/* 被控端上报会话状态（0 = 无连接，1 = 已连接）。 */
void process_remote_note(int connected, uint32_t sessions, uint32_t last_error);

/* ============================================================
 * 静态网站服务（Pro，sited）
 * ------------------------------------------------------------
 * 与 WebDAV/远程控制并列的第三个 Ring3 服务，拥有
 * PROC_CAP_NET | PROC_CAP_FS_SHARE，在 srv\www 沙箱内提供静态站点。 */
int  process_site_start_embedded(uint16_t port);
int  process_site_running(void);
int  process_site_pid(void);
void process_site_stop(void);

#endif /* PROCESS_H */
