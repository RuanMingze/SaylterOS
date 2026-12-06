/* ============================================================
 * process.c - 进程、用户地址空间、ring 3 与系统调用
 * ------------------------------------------------------------
 * Phase 0/1 的目标不是"给应用加配额"，而是建立硬件边界：
 *
 *   1. 每个进程独立 PML4（PML4[0] 共享内核映射，用户窗口在
 *      PML4[128]，VA 0x0000400000000000）。
 *   2. GDT 增加用户代码/数据段与 64 位 TSS；TSS.RSP0 指向当前
 *      进程的内核栈，用户态 int 0x80 / 异常会自动切到内核栈。
 *   3. IDT 中 int 0x80 的门 DPL=3；其余异常入口换成内核自己的
 *      桩，能区分 CPL：用户态异常只杀进程，内核异常才蓝屏。
 *   4. 系统调用参数必须做用户指针校验，内核绝不直接信任用户地址。
 *
 * 进入/退出用户态的上下文切换在 usermode.asm：
 *   process_enter(p)          保存内核栈并 iretq 到 ring 3
 *   process_abort_to_kernel() 从陷阱帧直接恢复内核栈并返回 process_enter
 *
 * 该文件不依赖 memcpy/memset（内核是 -ffreestanding -nostdlib）。
 * ============================================================ */

#include <stdint.h>
#include <stddef.h>
#include "process.h"
#include "vm.h"
#include "tty.h"
#include "bsod.h"
#include "io.h"
#include "vbe.h"
#include "keyboard.h"
#include "cpu.h"
#include "smp.h"
#include "apic.h"
#include "sysreg.h"
#include "net.h"
#include "auth.h"
#include "crypto.h"
#include "../include/slysfs.h"

/* SlyzFS 句柄关闭（服务进程销毁时回收）。 */
extern void slyzfs_close(void *fh);
extern void *slyzfs_open(const char *path, const char *mode);
extern int   slyzfs_read(void *fh, uint8_t *buf, int n);
extern int   slyzfs_write(void *fh, const uint8_t *buf, int n);
extern int   slyzfs_seek(void *fh, uint32_t offset);
extern int   slyzfs_stat(const char *path, struct SlysDirEntry *out);
extern int   slyzfs_list_dir(const char *path, struct SlysDirEntry *out, int out_max);
extern int   slyzfs_mkdir(const char *path);
extern int   slyzfs_rmdir(const char *path);
extern int   slyzfs_remove(const char *path);
extern int   slyzfs_rename(const char *old_path, const char *new_path);
extern void  slyzfs_set_uid(int uid);
extern int   slyzfs_get_uid(void);

static char ws_lower_char(char c) {
    if (c >= 'A' && c <= 'Z') return (char)(c + 32);
    return c;
}

static int ws_strncmp_local(const char *a, const char *b, int n) {
    for (int i = 0; i < n; i++) {
        unsigned char ca = (unsigned char)a[i];
        unsigned char cb = (unsigned char)b[i];
        if (ca != cb) return (int)ca - (int)cb;
        if (ca == 0) return 0;
    }
    return 0;
}

static int ws_strnicmp_local(const char *a, const char *b, int n) {
    for (int i = 0; i < n; i++) {
        char ca = ws_lower_char(a[i]);
        char cb = ws_lower_char(b[i]);
        if (ca != cb) return (int)(unsigned char)ca - (int)(unsigned char)cb;
        if (ca == 0) return 0;
    }
    return 0;
}

static int proc_strcmp_local(const char *a, const char *b) {
    while (*a && *b && *a == *b) { a++; b++; }
    return (int)(unsigned char)*a - (int)(unsigned char)*b;
}

static int str_len_local(const char *s) {
    int n = 0;
    if (!s) return 0;
    while (s[n]) n++;
    return n;
}

/* 内嵌的 Ring3 服务宿主（build.ps1 打包为带 SaylterServiceHeader 的
 * 平坦二进制）。WebDAV 程序本身仍在 SlyzFS 上，由宿主通过 FS syscall
 * 读取，因此可以独立替换。 */
extern const unsigned char slyzd_blob[];
extern const unsigned char slyzd_blob_end[];

/* 远程控制被控端镜像（Ring3 rcd，TLS 1.3 PSK 服务端）。 */
extern const unsigned char rcd_blob[];
extern const unsigned char rcd_blob_end[];
extern const unsigned char sited_blob[];
extern const unsigned char sited_blob_end[];

/* ---------- 串口（shell.c 提供） ---------- */
extern void kserial_puts(const char *s);
extern void kserial_putchar(char c);
extern void kserial_hex32(uint32_t v);
extern void kserial_dec32(uint32_t v);

/* ---------- 内嵌 ring3 演示镜像（build.ps1 objcopy 生成） ---------- */
extern const unsigned char userdemo_blob[];
extern const unsigned char userdemo_blob_end[];
extern const unsigned char schedspin_blob[];
extern const unsigned char schedspin_blob_end[];
extern const unsigned char schedtalk_blob[];
extern const unsigned char schedtalk_blob_end[];

/* ---------- usermode.asm ---------- */
extern int  process_enter(struct Process *p);
extern int  process_enter_frame(struct Process *p, uint64_t frame);
extern void process_abort_to_kernel(struct Process *p, int status)
    __attribute__((noreturn));
extern void isr_sched_timer(void);
extern void isr_sched_ipi(void);
extern void isr_tlb_ipi(void);
extern void isr_ap_wake(void);

/* 返回：目标进程的内核栈帧指针（0 = 原样返回当前上下文）。
 * 用返回值而不是全局变量传递，SMP 下每颗 CPU 互不干扰。 */
extern uint64_t sched_timer(struct ExcFrame *f);
extern uint64_t sched_timer_ipi(struct ExcFrame *f);

#define SCHED_SLICE_TICKS  3      /* ~18.2Hz 下约 165ms 一个时间片 */
#define PROC_RUN_BUDGET    600    /* 单进程 run 的兜底 tick 预算 */

extern void isr_ex0(void),  isr_ex1(void),  isr_ex2(void),  isr_ex3(void);
extern void isr_ex4(void),  isr_ex5(void),  isr_ex6(void),  isr_ex7(void);
extern void isr_ex8(void),  isr_ex9(void),  isr_ex10(void), isr_ex11(void);
extern void isr_ex12(void), isr_ex13(void), isr_ex14(void), isr_ex15(void);
extern void isr_ex16(void), isr_ex17(void), isr_ex18(void), isr_ex19(void);
extern void isr_ex20(void), isr_ex21(void), isr_ex22(void), isr_ex23(void);
extern void isr_ex24(void), isr_ex25(void), isr_ex26(void), isr_ex27(void);
extern void isr_ex28(void), isr_ex29(void), isr_ex30(void), isr_ex31(void);
extern void isr_syscall_entry(void);

/* ============================================================
 * 状态
 * ============================================================ */

static struct Process g_procs[PROC_MAX] __attribute__((aligned(16)));
static uint8_t g_kstacks[PROC_MAX][PROC_KSTACK_SIZE] __attribute__((aligned(16)));

static uint8_t g_gdt[SMP_MAX_CPUS][128] __attribute__((aligned(16)));
static uint8_t g_idt[256 * 16] __attribute__((aligned(16)));

struct Tss64 {
    uint32_t reserved0;
    uint64_t rsp0;
    uint64_t rsp1;
    uint64_t rsp2;
    uint64_t reserved1;
    uint64_t ist[7];
    uint64_t reserved2;
    uint16_t reserved3;
    uint16_t iomap_base;
} __attribute__((packed));

/* 每颗 CPU 一个 TSS：ring3 -> ring0 时 CPU 从自己的 TR 取 RSP0。 */
static struct Tss64 g_tss[SMP_MAX_CPUS] __attribute__((aligned(16)));
static int g_gdt_loaded[SMP_MAX_CPUS];

static struct ProcessCrash g_crash;
static ProcessCrashHandler g_crash_handler;
static int g_ready;

/* 每核调度状态：current / list / deadline 都是 CPU 私有的。 */
struct CpuSched {
    struct Process *current;
    struct Process **list;
    int      count;
    struct Process *owner;   /* 保存内核返回上下文的进程 */
    uint32_t deadline;
    int      active;
    int      queue_mode;     /* 1 = 共享队列模式（每进程跑完为止） */
    int      service_mode;   /* 1 = 常驻服务时间片，用完即回内核 */
    uint32_t tick_budget;
};

static struct CpuSched g_cpu_sched[SMP_MAX_CPUS];

/* 共享批次（process_run_batch_smp）：BSP 发布，任何 CPU 原子领号。 */
static volatile int g_batch_active;
static struct Process **g_batch_list;
static int g_batch_count;
static volatile int g_batch_next;
static volatile int g_batch_done;
static volatile uint32_t g_batch_budget;
static uint32_t g_cpu_proc_runs[SMP_MAX_CPUS];

static uint32_t g_timer_ticks;
static uint32_t g_switches;
static uint64_t g_uptime_ms;            /* 由 IRQ0 累加的单调毫秒数 */

/* ---------- Ring3 常驻服务状态 ---------- */
static struct Process *g_service;
static int      g_service_wanted;
static uint32_t g_service_wake_ms;
static uint32_t g_service_restart_ms;
static char     g_service_share[PROC_SHARE_MAX] = "srv\\webdav";
static char     g_service_program[128] = "system\\apps\\webdav.slyz3";
static struct SlysDirEntry g_svc_entries[200];

/* ---------- 远程控制被控端状态 ----------
 * g_remote_enabled 由 shell 命令控制（对应 etc\remote.cfg 的 enabled）。
 * 内核只负责能力、注入与 kickall 计数，TLS/画面流全部在 Ring3 rcd。 */
static struct Process *g_remote;
static int      g_remote_wanted;
static uint32_t g_remote_wake_ms;
static uint32_t g_remote_restart_ms;
static uint32_t g_remote_kick_seq;
static uint32_t g_remote_conn;
static uint32_t g_remote_sessions;
static uint32_t g_remote_last_error;
static uint16_t g_remote_port;

/* 静态网站服务（Pro）：与 WebDAV/远程控制并列的第三个常驻服务。 */
static struct Process *g_site;
static int      g_site_wanted;
static uint32_t g_site_wake_ms;
static uint32_t g_site_restart_ms;
static uint16_t g_site_port;
static int      g_service_cursor;

extern int g_mx;
extern int g_my;
extern void gui_inject_mouse_abs(int x, int y, uint8_t buttons);
extern void ps2_mouse_post_event(int dx, int dy, int wheel, uint8_t buttons);

extern int rtc_get_date(int *year, int *month, int *day, int *weekday);
extern int rtc_get_utc(int *hour, int *minute, int *second);

static int cpu_ix(void) {
    int c = smp_current_cpu();
    if (c < 0 || c >= SMP_MAX_CPUS) c = 0;
    return c;
}

static struct CpuSched *cpu_sched(void) {
    return &g_cpu_sched[cpu_ix()];
}

/* usermode.asm 依赖的偏移必须与结构体一致。 */
_Static_assert(offsetof(struct Process, kernel_rsp) == 0, "kernel_rsp offset");
_Static_assert(offsetof(struct Process, cr3) == 8, "cr3 offset");
_Static_assert(offsetof(struct Process, kernel_cr3) == 16, "kernel_cr3 offset");
_Static_assert(offsetof(struct Process, user_rip) == 24, "user_rip offset");
_Static_assert(offsetof(struct Process, user_rsp) == 32, "user_rsp offset");
_Static_assert(offsetof(struct Process, user_rflags) == 40, "rflags offset");
_Static_assert(offsetof(struct Process, user_cs) == 48, "user_cs offset");
_Static_assert(offsetof(struct Process, user_ss) == 56, "user_ss offset");
_Static_assert(sizeof(struct Tss64) == 104, "Tss64 size");

/* ============================================================
 * 基础工具
 * ============================================================ */

static uint64_t proc_read_cr3(void) {
    uint64_t v;
    __asm__ volatile ("mov %%cr3, %0" : "=r"(v));
    return v;
}

static void proc_write_cr3(uint64_t v) {
    __asm__ volatile ("mov %0, %%cr3" : : "r"(v) : "memory");
}

static uint64_t proc_read_cr2(void) {
    uint64_t v;
    __asm__ volatile ("mov %%cr2, %0" : "=r"(v));
    return v;
}

static void proc_memcpy(void *dst, const void *src, uint32_t n) {
    uint8_t *d = (uint8_t *)dst;
    const uint8_t *s = (const uint8_t *)src;
    for (uint32_t i = 0; i < n; i++) d[i] = s[i];
}

static void proc_strcpy(char *dst, const char *src, uint32_t cap) {
    uint32_t i = 0;
    if (cap == 0) return;
    while (src && src[i] && i + 1u < cap) {
        dst[i] = src[i];
        i++;
    }
    dst[i] = '\0';
}

/* ============================================================
 * GDT / TSS
 * ============================================================ */

static void gdt_write64(uint8_t *gdt, uint32_t index, uint64_t value) {
    uint8_t *p = gdt + (size_t)index * 8u;
    for (int i = 0; i < 8; i++) {
        p[i] = (uint8_t)(value >> (i * 8));
    }
}

static void gdt_write_tss(uint8_t *gdt, uint32_t index, uint64_t base, uint32_t limit) {
    uint8_t *d = gdt + (size_t)index * 8u;
    d[0] = (uint8_t)(limit & 0xFFu);
    d[1] = (uint8_t)((limit >> 8) & 0xFFu);
    d[2] = (uint8_t)(base & 0xFFu);
    d[3] = (uint8_t)((base >> 8) & 0xFFu);
    d[4] = (uint8_t)((base >> 16) & 0xFFu);
    d[5] = 0x89u;                       /* P=1, DPL=0, 64 位可用 TSS */
    d[6] = (uint8_t)((limit >> 16) & 0x0Fu);
    d[7] = (uint8_t)((base >> 24) & 0xFFu);
    d[8] = (uint8_t)((base >> 32) & 0xFFu);
    d[9] = (uint8_t)((base >> 40) & 0xFFu);
    d[10] = (uint8_t)((base >> 48) & 0xFFu);
    d[11] = (uint8_t)((base >> 56) & 0xFFu);
    d[12] = 0;
    d[13] = 0;
    d[14] = 0;
    d[15] = 0;
}

/* 为指定 CPU 构造 GDT（TSS 指向该 CPU 的 g_tss[cpu]）。 */
static void gdt_build(int cpu) {
    uint8_t *gdt = g_gdt[cpu];
    gdt_write64(gdt, 0, 0);
    gdt_write64(gdt, 1, 0x00CF9A000000FFFFull);   /* 0x08 32-bit code */
    gdt_write64(gdt, 2, 0x00CF92000000FFFFull);   /* 0x10 32-bit data */
    gdt_write64(gdt, 3, 0x00AF9A000000FFFFull);   /* 0x18 64-bit kernel code */
    gdt_write64(gdt, 4, 0x00CF92000000FFFFull);   /* 0x20 kernel data */
    gdt_write64(gdt, 5, 0x00CFF2000000FFFFull);   /* 0x28 user data  DPL3 */
    gdt_write64(gdt, 6, 0x00AFFA000000FFFFull);   /* 0x30 user code  DPL3 */
    gdt_write_tss(gdt, 7, (uint64_t)(uintptr_t)&g_tss[cpu], sizeof(struct Tss64) - 1u);
}

/* 在当前 CPU 上加载 GDT 并（首次）加载 TR。 */
static void gdt_load(int cpu) {
    gdt_build(cpu);

    struct {
        uint16_t limit;
        uint64_t base;
    } __attribute__((packed)) gdtr;

    gdtr.limit = 9u * 8u - 1u;               /* 9 个描述符（TSS 占 2 个） */
    gdtr.base = (uint64_t)(uintptr_t)g_gdt[cpu];
    __asm__ volatile ("lgdt %0" : : "m"(gdtr) : "memory");

    if (!g_gdt_loaded[cpu]) {
        uint16_t tss_sel = 0x38;
        __asm__ volatile ("ltr %0" : : "m"(tss_sel) : "memory");
        g_gdt_loaded[cpu] = 1;
    }
}

static void tss_set_rsp0(uint64_t top) {
    int cpu = cpu_ix();
    g_tss[cpu].rsp0 = top;
}

/* ============================================================
 * IDT
 * ============================================================ */

static void idt_set(uint32_t vec, uint64_t handler, uint16_t cs, uint8_t attr) {
    uint8_t *d = g_idt + (size_t)vec * 16u;
    d[0] = (uint8_t)(handler & 0xFFu);
    d[1] = (uint8_t)((handler >> 8) & 0xFFu);
    d[2] = (uint8_t)(cs & 0xFFu);
    d[3] = (uint8_t)((cs >> 8) & 0xFFu);
    d[4] = 0;                               /* IST */
    d[5] = attr;
    d[6] = (uint8_t)((handler >> 16) & 0xFFu);
    d[7] = (uint8_t)((handler >> 24) & 0xFFu);
    d[8] = (uint8_t)((handler >> 32) & 0xFFu);
    d[9] = (uint8_t)((handler >> 40) & 0xFFu);
    d[10] = (uint8_t)((handler >> 48) & 0xFFu);
    d[11] = (uint8_t)((handler >> 56) & 0xFFu);
    d[12] = 0;
    d[13] = 0;
    d[14] = 0;
    d[15] = 0;
}

static void idt_use(void);

static void idt_load(void) {
    static void (*const handlers[32])(void) = {
        isr_ex0,  isr_ex1,  isr_ex2,  isr_ex3,  isr_ex4,  isr_ex5,
        isr_ex6,  isr_ex7,  isr_ex8,  isr_ex9,  isr_ex10, isr_ex11,
        isr_ex12, isr_ex13, isr_ex14, isr_ex15, isr_ex16, isr_ex17,
        isr_ex18, isr_ex19, isr_ex20, isr_ex21, isr_ex22, isr_ex23,
        isr_ex24, isr_ex25, isr_ex26, isr_ex27, isr_ex28, isr_ex29,
        isr_ex30, isr_ex31
    };

    /* 先复制 pm.asm 建好的 256 项：定时器/键盘/SCI/spurious/IPI
     * 等运行时中断保持不变，只替换异常与系统调用。 */
    const uint8_t *src = (const uint8_t *)(uintptr_t)0x60000u;
    for (uint32_t i = 0; i < sizeof(g_idt); i++) {
        g_idt[i] = src[i];
    }

    for (uint32_t v = 0; v < 32u; v++) {
        idt_set(v, (uint64_t)(uintptr_t)handlers[v], 0x18, 0x8Eu);
    }
    /* IRQ0：换成内核自己的抢占调度入口，保留 PIC 特定 EOI 0x60。 */
    idt_set(0x20, (uint64_t)(uintptr_t)isr_sched_timer, 0x18, 0x8Eu);
    /* int 0x80：64 位中断门，DPL=3，允许 ring3 调用 */
    idt_set(0x80, (uint64_t)(uintptr_t)isr_syscall_entry, 0x18, 0xEEu);
    /* 跨核 TLB shootdown（0xF1）、AP 抢占（0xF3）与并行池唤醒（0xF0） */
    idt_set(0xF0, (uint64_t)(uintptr_t)isr_ap_wake, 0x18, 0x8Eu);
    idt_set(0xF1, (uint64_t)(uintptr_t)isr_tlb_ipi, 0x18, 0x8Eu);
    idt_set(0xF3, (uint64_t)(uintptr_t)isr_sched_ipi, 0x18, 0x8Eu);

    idt_use();
}

/* AP 上只需要 lidt；IDT 内容由 BSP 在 process_init 里建好。 */
static void idt_use(void) {
    struct {
        uint16_t limit;
        uint64_t base;
    } __attribute__((packed)) idtr;

    idtr.limit = (uint16_t)(sizeof(g_idt) - 1u);
    idtr.base = (uint64_t)(uintptr_t)g_idt;
    __asm__ volatile ("lidt %0" : : "m"(idtr) : "memory");
}

/* ============================================================
 * 生命周期
 * ============================================================ */

void process_init(void) {
    if (g_ready) return;

    for (int i = 0; i < PROC_MAX; i++) {
        struct Process *p = &g_procs[i];
        p->kernel_rsp = 0;
        p->cr3 = 0;
        p->kernel_cr3 = vm_kernel_pml4_phys();
        p->user_rip = USER_BASE;
        p->user_rsp = USER_STACK_TOP;
        p->user_rflags = 0x202u;
        p->user_cs = USER_CS_SEL;
        p->user_ss = USER_SS_SEL;
        p->kernel_stack_top = (uint64_t)(uintptr_t)&g_kstacks[i][PROC_KSTACK_SIZE];
        p->pid = i;
        p->state = PROC_FREE;
        p->exit_code = 0;
        p->quota = PROC_QUOTA_DEFAULT;
        p->used_bytes = 0;
        p->name[0] = '\0';
    }

    g_crash.valid = 0;

    __asm__ volatile ("cli");
    gdt_load(0);
    idt_load();
    __asm__ volatile ("sti");

    g_ready = 1;
    kserial_puts("[PROC] ring3 ready: GDT user segments + TSS + int 0x80\r\n");
    /* 唤醒 AP 让它们加载自己的 GDT/IDT/TSS，准备参与用户调度。 */
    smp_wake_aps();
}

/* AP 侧初始化：加载本核 GDT（含本核 TSS）与共享 IDT。
 * 由 AP 空闲循环在 g_ready 之后调用。 */
void process_ap_setup(int cpu) {
    if (cpu < 0 || cpu >= SMP_MAX_CPUS) return;
    __asm__ volatile ("cli");
    gdt_load(cpu);
    idt_use();
    __asm__ volatile ("sti");
    kserial_puts("[PROC] AP");
    kserial_dec32((uint32_t)cpu);
    kserial_puts(" ring3 ready\r\n");
}

int process_ready(void) {
    return g_ready;
}

struct Process *process_current(void) {
    return cpu_sched()->current;
}

struct Process *process_create(const char *name, uint32_t quota) {
    if (!g_ready) return 0;

    struct Process *p = 0;
    for (int i = 0; i < PROC_MAX; i++) {
        if (g_procs[i].state == PROC_FREE) {
            p = &g_procs[i];
            break;
        }
    }
    if (!p) return 0;

    p->pid = (int)(p - g_procs);
    p->state = PROC_READY;
    p->exit_code = 0;
    p->quota = quota ? quota : PROC_QUOTA_DEFAULT;
    p->used_bytes = 0;
    p->kernel_rsp = 0;
    p->kernel_cr3 = vm_kernel_pml4_phys();
    p->user_rip = USER_BASE;
    /* -8 模拟"call 压入返回地址"后的栈对齐，符合 SysV/Win64 的
     * 函数入口约定（rsp % 16 == 8）。 */
    p->user_rsp = USER_STACK_TOP - 8u;
    p->user_rflags = 0x202u;
    p->user_cs = USER_CS_SEL;
    p->user_ss = USER_SS_SEL;
    p->fb_va = 0;
    p->fb_size = 0;
    p->heap_brk = USER_HEAP_BASE;
    p->teb_va = 0;
    p->kernel_stack_top = (uint64_t)(uintptr_t)&g_kstacks[p->pid][PROC_KSTACK_SIZE];
    proc_strcpy(p->name, name ? name : "process", PROC_NAME_MAX);

    /* Ring3 服务字段：普通进程没有能力位，也没有沙箱。 */
    p->caps = 0;
    p->fs_uid = 0;
    p->share_root[0] = '\0';
    for (int i = 0; i < PROC_FS_FDS; i++) p->fs_fds[i] = 0;
    for (int i = 0; i < PROC_NET_FDS; i++) p->net_slots[i] = -1;
    for (int i = 0; i < PROC_VERIFIED_UIDS; i++) {
        p->verified_uids[i] = 0xFFFFFFFFu;
        p->verified_exp[i] = 0;
    }
    p->auth_fail_count = 0;
    p->auth_lock_until = 0;
    p->net_listen_port = 0;
    p->net_listen_port2 = 0;
    p->reserved_listen = 0;

    /* 初始用户上下文（首次 iretq 前由 process_enter 使用；之后由
     * 定时器抢占保存/恢复）。 */
    uint8_t *ctx = (uint8_t *)&p->ctx;
    for (uint32_t i = 0; i < sizeof(p->ctx); i++) ctx[i] = 0;
    p->ctx.rip = p->user_rip;
    p->ctx.rsp = p->user_rsp;
    p->ctx.cs = p->user_cs;
    p->ctx.ss = p->user_ss;
    p->ctx.rflags = p->user_rflags;
    p->slice_left = SCHED_SLICE_TICKS;
    p->need_resched = 0;
    p->ticks_run = 0;
    cpu_fpu_init(p->fpu);

    p->cr3 = vm_clone_kernel_pml4();
    if (!p->cr3) {
        p->state = PROC_FREE;
        return 0;
    }

    /* 映射用户栈。代码/数据由 process_load_image 按需映射。 */
    uint64_t stack_base = USER_STACK_TOP - USER_STACK_SIZE;
    for (uint32_t off = 0; off < USER_STACK_SIZE; off += VM_PAGE_SIZE) {
        uint64_t va = stack_base + off;
        uint32_t frame = vm_frame_alloc();
        if (!frame) {
            process_destroy(p);
            return 0;
        }
        if (!vm_map_page(p->cr3, va, frame,
                         VM_MAP_PRESENT | VM_MAP_WRITE | VM_MAP_USER)) {
            vm_frame_free(frame);
            process_destroy(p);
            return 0;
        }
        p->used_bytes += VM_PAGE_SIZE;
    }

    return p;
}

int process_map_page(struct Process *p, uint64_t va) {
    if (!p || !p->cr3) return 0;
    if (p->quota && p->used_bytes + VM_PAGE_SIZE > p->quota) {
        return 0;
    }
    uint32_t frame = vm_frame_alloc();
    if (!frame) return 0;
    if (!vm_map_page(p->cr3, va, frame,
                     VM_MAP_PRESENT | VM_MAP_WRITE | VM_MAP_USER)) {
        vm_frame_free(frame);
        return 0;
    }
    p->used_bytes += VM_PAGE_SIZE;
    return 1;
}

int process_load_image(struct Process *p, const void *image, uint32_t len) {
    if (!p || !image || len == 0) return 0;

    const uint8_t *src = (const uint8_t *)image;
    uint32_t done = 0;

    while (done < len) {
        uint64_t va = USER_BASE + done;
        uint64_t page = va & ~(uint64_t)(VM_PAGE_SIZE - 1u);
        if (!vm_user_page_present(p->cr3, page)) {
            if (!process_map_page(p, page)) {
                return 0;
            }
        }

        uint32_t phys = vm_user_phys(p->cr3, va);
        if (!phys) return 0;

        uint32_t in_page = (uint32_t)(VM_PAGE_SIZE - (va & (VM_PAGE_SIZE - 1u)));
        uint32_t chunk = len - done;
        if (chunk > in_page) chunk = in_page;

        proc_memcpy((void *)(uintptr_t)phys, src + done, chunk);
        done += chunk;
    }
    return 1;
}

/* ============================================================
 * 抢占式调度
 * ------------------------------------------------------------
 * 设计取舍：
 *   - 定时器只在 CPL=3 时抢占；内核态不抢占，避免在任意内核代码
 *     上保存上下文。内核仍然是可信的、非抢占的执行环境。
 *   - 切换时把用户上下文复制到 Process.ctx，再在目标进程的内核栈
 *     顶部重建 5 个硬件 iret 帧（SS/RSP/RFLAGS/CS/RIP），汇编只
 *     需要把 rsp 换成新帧并 iretq。
 *   - 所有用户进程共享同一个"内核返回上下文"（调用 process_enter
 *     的那条内核栈），因此任何时刻都可以退回内核。
 * ============================================================ */

static void ctx_from_exc(struct UserContext *c, const struct ExcFrame *f) {
    c->rax = f->rax; c->rbx = f->rbx; c->rcx = f->rcx; c->rdx = f->rdx;
    c->rsi = f->rsi; c->rdi = f->rdi; c->rbp = f->rbp;
    c->r8 = f->r8; c->r9 = f->r9; c->r10 = f->r10; c->r11 = f->r11;
    c->r12 = f->r12; c->r13 = f->r13; c->r14 = f->r14; c->r15 = f->r15;
    c->rip = f->rip; c->cs = f->cs; c->rflags = f->rflags;
    c->rsp = f->rsp; c->ss = f->ss;
}

static void ctx_from_sys(struct UserContext *c, const struct SysFrame *f) {
    c->rax = f->rax; c->rbx = f->rbx; c->rcx = f->rcx; c->rdx = f->rdx;
    c->rsi = f->rsi; c->rdi = f->rdi; c->rbp = f->rbp;
    c->r8 = f->r8; c->r9 = f->r9; c->r10 = f->r10; c->r11 = f->r11;
    c->r12 = f->r12; c->r13 = f->r13; c->r14 = f->r14; c->r15 = f->r15;
    c->rip = f->rip; c->cs = f->cs; c->rflags = f->rflags;
    c->rsp = f->rsp; c->ss = f->ss;
}

static struct Process *sched_pick_next(struct CpuSched *cs, struct Process *except) {
    if (!cs->list || cs->count <= 0) return 0;

    int cur = -1;
    for (int i = 0; i < cs->count; i++) {
        if (cs->list[i] == except) { cur = i; break; }
    }

    for (int step = 1; step <= cs->count; step++) {
        int idx = (cur + step) % cs->count;
        struct Process *q = cs->list[idx];
        if (q && q != except && q->state == PROC_READY) {
            return q;
        }
    }
    return 0;
}

/* 在目标进程内核栈上重建完整帧，返回帧指针（0 = 不需要切换）。 */
static uint64_t sched_switch_to(struct CpuSched *cs, struct Process *next) {
    struct Process *prev = cs->current;
    if (prev && prev != next) {
        cpu_fpu_save(prev->fpu);
    }
    cpu_fpu_load(next->fpu);

    next->state = PROC_RUNNING;
    next->slice_left = SCHED_SLICE_TICKS;
    next->need_resched = 0;
    cs->current = next;
    g_switches++;

    /* 在目标进程的内核栈顶部重建完整帧：
     *   [rax..r15][vec][err][rip][cs][rflags][rsp][ss]
     * 汇编 sched_resume_frame 会依次弹出 GPR、丢弃 vec/err 后 iretq。
     * 只重建 iret 帧是不够的：iretq 不恢复通用寄存器，用户进程的
     * r12/rcx 等会在每次抢占后丢失。 */
    uint64_t *sp = (uint64_t *)(uintptr_t)next->kernel_stack_top;
    *(--sp) = next->ctx.ss;
    *(--sp) = next->ctx.rsp;
    *(--sp) = next->ctx.rflags;
    *(--sp) = next->ctx.cs;
    *(--sp) = next->ctx.rip;
    *(--sp) = 0;                 /* err */
    *(--sp) = 0;                 /* vec */
    *(--sp) = next->ctx.r15;
    *(--sp) = next->ctx.r14;
    *(--sp) = next->ctx.r13;
    *(--sp) = next->ctx.r12;
    *(--sp) = next->ctx.r11;
    *(--sp) = next->ctx.r10;
    *(--sp) = next->ctx.r9;
    *(--sp) = next->ctx.r8;
    *(--sp) = next->ctx.rbp;
    *(--sp) = next->ctx.rdi;
    *(--sp) = next->ctx.rsi;
    *(--sp) = next->ctx.rdx;
    *(--sp) = next->ctx.rcx;
    *(--sp) = next->ctx.rbx;
    *(--sp) = next->ctx.rax;

    tss_set_rsp0(next->kernel_stack_top);
    proc_write_cr3(next->cr3);
    cpu_set_gs_base(next->teb_va);
    return (uint64_t)(uintptr_t)sp;
}

static void __attribute__((noreturn)) sched_return_to_kernel(struct CpuSched *cs,
                                                             int status) {
    struct Process *owner = cs->owner ? cs->owner : cs->current;
    cs->active = 0;
    cs->queue_mode = 0;
    cs->service_mode = 0;
    cpu_set_gs_base(0);
    if (!owner) {
        bsod(0x00000010u, "scheduler lost kernel context");
    }
    process_abort_to_kernel(owner, status);
    for (;;) {
        __asm__ volatile ("cli; hlt");
    }
}

/* 当前进程退出/崩溃后：切到下一个就绪进程；没有就退回内核。
 * 发生切换时返回新帧指针，汇编据此换栈。 */
static uint64_t sched_after_current_stopped(struct CpuSched *cs, int status) {
    struct Process *p = cs->current;
    if (p) {
        if (p->state != PROC_FAULTED) p->state = PROC_EXITED;
        p->exit_code = status;
    }

    if (cs->active) {
        struct Process *next = sched_pick_next(cs, p);
        if (next) {
            return sched_switch_to(cs, next);
        }
    }
    sched_return_to_kernel(cs, status);
}

/* 定时器公共逻辑。from_pic=1 表示 BSP 的 IRQ0，需要 PIC EOI、
 * 累加系统 uptime，并向 AP 广播抢占 IPI。 */
static uint64_t sched_tick_common(struct ExcFrame *f, int from_pic) {
    if (from_pic) {
        /* IRQ0 特定 EOI：与 pm.asm 的 isr_timer 保持一致。 */
        outb(0x20, 0x60);
        g_timer_ticks++;
        g_uptime_ms += 55;          /* 8253/8254 默认 18.2Hz ≈ 55ms */
        smp_timer_tick_aps();       /* 让 AP 也按同一频率抢占 */
    } else {
        apic_eoi();                 /* AP 收到的是 LAPIC IPI，需要自己的 EOI */
    }

    /* 内核态不抢占。 */
    if ((f->cs & 3u) != 3u) {
        return 0;
    }

    struct CpuSched *cs = cpu_sched();
    struct Process *p = cs->current;
    if (!p) {
        return 0;
    }

    ctx_from_exc(&p->ctx, f);
    p->user_rip = p->ctx.rip;
    p->user_rsp = p->ctx.rsp;
    p->user_cs = p->ctx.cs;
    p->user_ss = p->ctx.ss;
    p->user_rflags = p->ctx.rflags;
    p->ticks_run++;

    /* 常驻服务：定时器只能“送回内核”，不能把它当成批处理进程结束。
     * 下一个空闲点 process_service_poll 会从保存的 ctx 继续。 */
    if (cs->service_mode) {
        int expired = 0;
        if (p->need_resched) {
            p->need_resched = 0;
            expired = 1;
        } else {
            if (p->slice_left > 0) p->slice_left--;
            if (p->slice_left == 0) expired = 1;
        }
        if (expired) {
            p->state = PROC_READY;
            p->slice_left = SCHED_SLICE_TICKS;
            sched_return_to_kernel(cs, 0);
        }
        return 0;
    }

    if (cs->queue_mode) {
        /* 共享队列模式：一个 CPU 只跑一个进程，预算到了就结束它。 */
        if (cs->tick_budget && p->ticks_run >= cs->tick_budget) {
            p->state = PROC_EXITED;
            p->exit_code = -4;
            sched_return_to_kernel(cs, -4);
        }
        return 0;
    }

    if (!cs->active) {
        return 0;
    }

    if (g_timer_ticks >= cs->deadline) {
        for (int i = 0; i < cs->count; i++) {
            struct Process *q = cs->list[i];
            if (q->state == PROC_RUNNING || q->state == PROC_READY) {
                q->state = PROC_EXITED;
                q->exit_code = -4;      /* 时间预算耗尽 */
            }
        }
        sched_return_to_kernel(cs, -4);
    }

    int expired = 0;
    if (p->need_resched) {
        p->need_resched = 0;
        expired = 1;
    } else {
        if (p->slice_left > 0) p->slice_left--;
        if (p->slice_left == 0) expired = 1;
    }
    if (!expired) {
        return 0;
    }

    struct Process *next = sched_pick_next(cs, p);
    if (!next) {
        p->slice_left = SCHED_SLICE_TICKS;
        return 0;
    }

    p->state = PROC_READY;
    return sched_switch_to(cs, next);
}

uint64_t sched_timer(struct ExcFrame *f) {
    return sched_tick_common(f, 1);
}

uint64_t sched_timer_ipi(struct ExcFrame *f) {
    return sched_tick_common(f, 0);
}

int process_run_batch(struct Process **list, int count, uint32_t max_ticks) {
    if (!g_ready || !list || count <= 0) {
        return -1;
    }
    if (count > PROC_MAX) {
        count = PROC_MAX;
    }

    struct CpuSched *cs = cpu_sched();
    cs->list = list;
    cs->count = count;
    cs->owner = list[0];
    cs->deadline = g_timer_ticks + (max_ticks ? max_ticks : 1u);
    cs->active = 1;
    cs->queue_mode = 0;
    cs->service_mode = 0;

    for (int i = 0; i < count; i++) {
        struct Process *p = list[i];
        p->state = PROC_READY;
        p->slice_left = SCHED_SLICE_TICKS;
        p->need_resched = 0;
        p->ticks_run = 0;
        /* 首次进入使用 user_* 字段；上下文与之同步，便于抢占后恢复。 */
        p->ctx.rip = p->user_rip;
        p->ctx.rsp = p->user_rsp;
        p->ctx.cs = p->user_cs;
        p->ctx.ss = p->user_ss;
        p->ctx.rflags = p->user_rflags;
    }

    struct Process *first = list[0];
    first->kernel_cr3 = proc_read_cr3();
    cs->current = first;
    first->state = PROC_RUNNING;
    cpu_fpu_load(first->fpu);
    tss_set_rsp0(first->kernel_stack_top);
    cpu_set_gs_base(first->teb_va);

    int status = process_enter(first);

    cpu_set_gs_base(0);
    cs->current = 0;
    cs->active = 0;
    cs->list = 0;
    cs->count = 0;
    cs->owner = 0;

    if (first->state == PROC_RUNNING) {
        first->state = PROC_EXITED;
        first->exit_code = status;
    }
    return status;
}

uint32_t process_timer_ticks(void) {
    return g_timer_ticks;
}

uint32_t process_switches(void) {
    return g_switches;
}

int process_run(struct Process *p) {
    if (!g_ready || !p || p->state != PROC_READY) {
        return -2;
    }
    return process_run_batch(&p, 1, PROC_RUN_BUDGET);
}

void process_destroy(struct Process *p) {
    if (!p) return;
    for (int i = 0; i < SMP_MAX_CPUS; i++) {
        if (g_cpu_sched[i].current == p) return;
    }

    for (int i = 0; i < PROC_FS_FDS; i++) {
        if (p->fs_fds[i]) {
            slyzfs_close(p->fs_fds[i]);
            p->fs_fds[i] = 0;
        }
    }
    for (int i = 0; i < PROC_NET_FDS; i++) {
        if (p->net_slots[i] >= 0) {
            net_tcp_server_close(p->net_slots[i]);
            p->net_slots[i] = -1;
        }
    }
    p->caps = 0;
    p->fs_uid = 0;
    p->share_root[0] = '\0';
    p->net_listen_port = 0;
    p->net_listen_port2 = 0;

    if (p->cr3) {
        /* 进程可能刚在别的 CPU 上退出，其 CR3 仍被该 CPU 缓存。
         * 先广播 TLB shootdown，确保没有 CPU 再使用即将释放的页表。 */
        smp_tlb_shootdown();
        vm_free_user_space(p->cr3);
        vm_frame_free(p->cr3);
        p->cr3 = 0;
    }
    p->state = PROC_FREE;
    p->used_bytes = 0;
    p->fb_va = 0;
    p->fb_size = 0;
    p->heap_brk = USER_HEAP_BASE;
    p->teb_va = 0;
    p->name[0] = '\0';
}

void process_dump(void) {
    printk("PID STATE   USED   QUOTA  NAME\n");
    static const char *state_name[] = { "free", "ready", "run", "exit", "fault" };

    for (int i = 0; i < PROC_MAX; i++) {
        struct Process *p = &g_procs[i];
        if (p->state == PROC_FREE) continue;
        printk("%d   %s  %u  %u  %s\n",
               p->pid, state_name[p->state & 7],
               (unsigned int)p->used_bytes, (unsigned int)p->quota,
               p->name);
    }
}

const struct ProcessCrash *process_last_crash(void) {
    return &g_crash;
}

void process_set_crash_handler(ProcessCrashHandler fn) {
    g_crash_handler = fn;
}

/* ============================================================
 * 用户态故障
 * ============================================================ */

static uint64_t process_user_fault(uint32_t vector, uint64_t err,
                                   uint64_t rip, uint64_t cr2) {
    struct CpuSched *cs = cpu_sched();
    struct Process *p = cs->current;

    g_crash.valid = 1;
    g_crash.pid = p ? p->pid : -1;
    g_crash.vector = vector;
    g_crash.rip = rip;
    g_crash.cr2 = cr2;
    g_crash.err = err;
    proc_strcpy(g_crash.name, p ? p->name : "(kernel)", PROC_NAME_MAX);

    kserial_puts("[PROC] user fault: vec=");
    kserial_dec32(vector);
    kserial_puts(" rip=0x");
    kserial_hex32((uint32_t)rip);
    kserial_puts(" cr2=0x");
    kserial_hex32((uint32_t)cr2);
    kserial_puts(" err=0x");
    kserial_hex32((uint32_t)err);
    kserial_puts(" pid=");
    kserial_dec32((uint32_t)(p ? p->pid : 0));
    kserial_puts("\r\n");

    if (p) {
        p->state = PROC_FAULTED;
        p->exit_code = -1;
        /* 其余进程继续运行；没有可运行进程时才退回内核。 */
        return sched_after_current_stopped(cs, -1);
    }

    /* 没有当前进程却收到用户态异常：内核状态不可信，直接蓝屏。 */
    bsod(0x0000000Fu, "user fault without current process");
    return 0;
}

/* C 侧异常分派：usermode.asm 的 32 个异常桩统一进入这里。
 * 返回目标进程内核栈帧指针（0 = 修复后 iretq 续跑当前上下文）。 */
uint64_t exception_dispatch(struct ExcFrame *f) {
    uint32_t vec = (uint32_t)f->vec;
    int user = (f->cs & 3u) == 3u;
    uint64_t cr2 = proc_read_cr2();

    if (user) {
        /* 用户态异常一律终止当前进程；可能已切到其他进程。 */
        return process_user_fault(vec, f->err, f->rip, cr2);
    }

    if (vec == 14) {
        if (page_fault_handler(cr2, f->err, f->rip)) {
            return 0;
        }
        bsod(0x0000000Eu, "kernel page fault");
    }

    kserial_puts("[EXC] kernel exception vec=");
    kserial_dec32(vec);
    kserial_puts(" rip=0x");
    kserial_hex32((uint32_t)f->rip);
    kserial_puts("\r\n");
    bsod(0x0000000Du, "kernel exception");
    return 0;
}

/* ============================================================
 * 系统调用
 * ============================================================ */

static int proc_has_cap(const struct Process *p, uint32_t cap);

static int user_range_ok(struct Process *p, uint64_t va, uint64_t len) {    if (!p || !p->cr3) return 0;
    if (va < USER_BASE || va >= USER_LIMIT) return 0;
    if (len > USER_LIMIT - va) return 0;
    if (len == 0) return 1;

    uint64_t first = va & ~(uint64_t)(VM_PAGE_SIZE - 1u);
    uint64_t last = (va + len - 1u) & ~(uint64_t)(VM_PAGE_SIZE - 1u);
    for (uint64_t a = first; ; a += VM_PAGE_SIZE) {
        if (!vm_user_page_present(p->cr3, a)) return 0;
        if (a >= last) break;
    }
    return 1;
}

/* SYS_FB_MAP：把 VBE 帧缓冲映射进当前进程，并返回几何信息。
 * 这是 ring3 合成器/桌面进程绘制屏幕的唯一入口。
 * 说明：当前阶段先不做 capability 检查；后续 displayd 会成为唯一
 * 拥有 fb_map 权限的进程。 */
static int sys_fb_map(struct Process *p, uint64_t info_va) {
    if (!p || !vbe_is_enabled()) {
        return -1;
    }
    if (!user_range_ok(p, info_va, sizeof(struct SaylterFbInfo))) {
        return -1;
    }

    uint32_t w = vbe_current.width;
    uint32_t h = vbe_current.height;
    uint32_t pitch = vbe_current.pitch;
    uint32_t bpp = vbe_current.bpp;
    if (!w || !h || !pitch || bpp != 32) {
        return -1;
    }

    uint64_t size = (uint64_t)pitch * (uint64_t)h;
    uint64_t pages = (size + VM_PAGE_SIZE - 1u) / VM_PAGE_SIZE;
    uint64_t map_size = pages * VM_PAGE_SIZE;

    if (!p->fb_va) {
        for (uint64_t off = 0; off < map_size; off += VM_PAGE_SIZE) {
            uint32_t phys = (uint32_t)(vbe_current.framebuffer + (uint32_t)off);
            if (!vm_map_page(p->cr3, USER_FB_BASE + off, phys,
                             VM_MAP_PRESENT | VM_MAP_WRITE | VM_MAP_USER |
                             VM_MAP_PWT | VM_MAP_PCD)) {
                return -1;
            }
        }
        p->fb_va = USER_FB_BASE;
        p->fb_size = map_size;
    }

    volatile struct SaylterFbInfo *info =
        (volatile struct SaylterFbInfo *)(uintptr_t)info_va;
    info->va = p->fb_va;
    info->size = p->fb_size;
    info->width = w;
    info->height = h;
    info->pitch = pitch;
    info->bpp = bpp;
    return 0;
}

/* SYS_SCREEN_MAP：把屏幕当前合成结果（backbuffer）只读映射进
 * 被控端进程。与 SYS_FB_MAP 返回同一个 SaylterFbInfo 布局，但：
 *   - 只允许 PROC_CAP_REMOTE；
 *   - 映射 backbuffer 而不是 LFB，读取的是完整一帧，不会撕裂；
 *   - 页面只给 VM_MAP_PRESENT | VM_MAP_USER，没有写权限。 */
static int sys_screen_map(struct Process *p, uint64_t info_va) {
    if (!p || !vbe_is_enabled()) return -1;
    if (!proc_has_cap(p, PROC_CAP_REMOTE)) return -1;
    if (!user_range_ok(p, info_va, sizeof(struct SaylterFbInfo))) return -1;

    uint32_t w = vbe_current.width;
    uint32_t h = vbe_current.height;
    uint32_t pitch = vbe_backbuffer_stride();
    uint32_t bytes = vbe_backbuffer_bytes();
    uint64_t phys_base = (uint64_t)vbe_backbuffer_phys();
    if (!w || !h || !pitch || vbe_current.bpp != 32 || !bytes || !phys_base) {
        return -1;
    }

    uint64_t pages = ((uint64_t)bytes + VM_PAGE_SIZE - 1u) / VM_PAGE_SIZE;
    uint64_t map_size = pages * VM_PAGE_SIZE;

    if (!p->fb_va) {
        for (uint64_t off = 0; off < map_size; off += VM_PAGE_SIZE) {
            uint32_t phys = (uint32_t)(phys_base + off);
            if (!vm_map_page(p->cr3, USER_FB_BASE + off, phys,
                             VM_MAP_PRESENT | VM_MAP_USER)) {
                return -1;
            }
        }
        p->fb_va = USER_FB_BASE;
        p->fb_size = map_size;
    }

    volatile struct SaylterFbInfo *info =
        (volatile struct SaylterFbInfo *)(uintptr_t)info_va;
    info->va = p->fb_va;
    info->size = p->fb_size;
    info->width = w;
    info->height = h;
    info->pitch = pitch;
    info->bpp = vbe_current.bpp;
    return 0;
}

static uint64_t sys_write(struct Process *p, uint64_t va, uint64_t len) {
    if (!user_range_ok(p, va, len)) {
        return (uint64_t)-1;
    }
    const char *s = (const char *)(uintptr_t)va;
    for (uint64_t i = 0; i < len; i++) {
        kserial_putchar(s[i]);
    }
    tty_write(s, (int)len);
    return len;
}

/* 从用户态复制一个 NUL 结尾字符串到内核缓冲。返回长度，-1 = 地址非法。 */
static int user_copy_str(struct Process *p, uint64_t va, char *out, int cap) {
    if (!p || cap <= 0) return -1;
    int i = 0;
    while (i < cap - 1) {
        uint64_t a = va + (uint64_t)i;
        if (a < USER_BASE || a >= USER_LIMIT) return -1;
        uint32_t phys = vm_user_phys(p->cr3, a);
        if (!phys) return -1;
        char c = *(const char *)(uintptr_t)phys;
        out[i++] = c;
        if (c == '\0') return i - 1;
    }
    out[cap - 1] = '\0';
    return cap - 1;
}

/* 把内核缓冲写回用户地址空间。返回 0 = 成功。 */
static int user_write_buf(struct Process *p, uint64_t va, const char *src, int len) {
    if (!p || len < 0) return -1;
    if (!user_range_ok(p, va, (uint64_t)len)) return -1;
    for (int i = 0; i < len; i++) {
        uint32_t phys = vm_user_phys(p->cr3, va + (uint64_t)i);
        if (!phys) return -1;
        *(char *)(uintptr_t)phys = src[i];
    }
    return 0;
}

/* 从用户地址空间按页拷贝到内核缓冲。 */
static int user_read_buf(struct Process *p, uint64_t va, const char *dst, int len) {
    if (!p || len < 0) return -1;
    if (!user_range_ok(p, va, (uint64_t)len)) return -1;
    int done = 0;
    while (done < len) {
        uint64_t a = va + (uint64_t)done;
        uint32_t phys = vm_user_phys(p->cr3, a);
        if (!phys) return -1;
        uint32_t in_page = (uint32_t)(VM_PAGE_SIZE - (a & (VM_PAGE_SIZE - 1u)));
        uint32_t chunk = (uint32_t)(len - done);
        if (chunk > in_page) chunk = in_page;
        proc_memcpy((void *)(dst + done), (const void *)(uintptr_t)phys, chunk);
        done += (int)chunk;
    }
    return 0;
}

static void proc_memzero(void *dst, uint32_t len) {
    uint8_t *p = (uint8_t *)dst;
    for (uint32_t i = 0; i < len; i++) p[i] = 0;
}

static int proc_has_cap(const struct Process *p, uint32_t cap) {
    return p && (p->caps & cap) != 0;
}

/* ---------- 服务 syscall：文件系统 ---------- */

static int fs_path_take(struct Process *p, uint64_t va, char *out, int cap, int for_write) {
    char raw[SLYZ_PATH_MAX_BYTES];
    if (!p || !out || cap < 8) return SAYLTER_EINVAL;
    if (p->fs_uid > 255u) return SAYLTER_EACCES;
    int n = user_copy_str(p, va, raw, (int)sizeof(raw));
    if (n <= 0) return SAYLTER_EINVAL;

    const char *s = raw;
    while (*s == ' ' || *s == '\t') s++;
    if (s[0] && s[1] == ':') {
        if (ws_lower_char(s[0]) != 'c') return SAYLTER_EACCES;
        s += 2;
    }
    while (*s == '\\' || *s == '/') s++;

    int pos = 0;
    while (*s) {
        while (*s == '\\' || *s == '/') s++;
        if (!*s) break;

        char seg[SLYZ_NAME_MAX_BYTES + 1];
        int sn = 0;
        while (*s && *s != '\\' && *s != '/') {
            unsigned char c = (unsigned char)*s++;
            if (c < 0x20 || c == 0x7F || c == ':') return SAYLTER_EINVAL;
            if (sn >= SLYZ_NAME_MAX_BYTES) return SAYLTER_ENAMETOOLONG;
            seg[sn++] = (char)c;
        }
        seg[sn] = '\0';
        if (sn == 0) return SAYLTER_EINVAL;
        if ((sn == 1 && seg[0] == '.') ||
            (sn == 2 && seg[0] == '.' && seg[1] == '.')) return SAYLTER_EINVAL;
        if (pos + 1 + sn >= cap) return SAYLTER_ENAMETOOLONG;
        if (pos > 0) out[pos++] = '\\';
        for (int i = 0; i < sn; i++) out[pos++] = seg[i];
    }
    out[pos] = '\0';
    if (pos == 0) return SAYLTER_EINVAL;

    if (p->share_root[0]) {
        int rl = 0;
        while (p->share_root[rl]) rl++;
        if (pos < rl || ws_strncmp_local(out, p->share_root, rl) != 0) return SAYLTER_EACCES;
        if (pos > rl && out[rl] != '\\') return SAYLTER_EACCES;
    } else {
        /* 绑定共享目录之前只允许读取宿主启动必需的配置文件。
         * 白名单按进程能力区分：WebDAV 宿主只能看自己的配置与
         * Slyz 程序，远程控制宿主只能看远程配置与配对密钥。
         * 绝不能把 etc\shadow 暴露给尚未建立沙箱的 Ring3 进程。 */
        if (for_write) return SAYLTER_EACCES;
        /* 站点证书/私钥只授予带 PROC_CAP_SITE 的服务。 */
        if (!proc_has_cap(p, PROC_CAP_SITE) &&
            (proc_strcmp_local(out, "etc\\site.cfg") == 0 ||
             proc_strcmp_local(out, "etc\\site.crt") == 0 ||
             proc_strcmp_local(out, "etc\\site.key") == 0)) {
            return SAYLTER_EACCES;
        }
        if (proc_has_cap(p, PROC_CAP_FS_SHARE)) {
            if (proc_strcmp_local(out, "etc\\webdav.cfg") == 0 ||
                proc_strcmp_local(out, "etc\\site.cfg") == 0 ||
                proc_strcmp_local(out, "etc\\site.crt") == 0 ||
                proc_strcmp_local(out, "etc\\site.key") == 0 ||
                proc_strcmp_local(out, "system\\apps\\webdav.slyz3") == 0 ||
                (ws_strncmp_local(out, "srv", 3) == 0 &&
                 (out[3] == '\0' || out[3] == '\\'))) {
                return 0;
            }
        }
        if (proc_has_cap(p, PROC_CAP_SITE)) {
            if (proc_strcmp_local(out, "etc\\site.cfg") == 0 ||
                proc_strcmp_local(out, "etc\\site.crt") == 0 ||
                proc_strcmp_local(out, "etc\\site.key") == 0) {
                return 0;
            }
        }
        if (proc_has_cap(p, PROC_CAP_REMOTE)) {
            if (proc_strcmp_local(out, "etc\\remote.cfg") == 0 ||
                proc_strcmp_local(out, "etc\\remote.key") == 0) {
                return 0;
            }
        }
        return SAYLTER_EACCES;
    }
    return 0;
}

static int fs_fd_alloc(struct Process *p, void *fh) {
    if (!p || !fh) return SAYLTER_ENOSPC;
    for (int i = 0; i < PROC_FS_FDS; i++) {
        if (!p->fs_fds[i]) {
            p->fs_fds[i] = fh;
            return i;
        }
    }
    return SAYLTER_ENOSPC;
}

static void fs_fd_release(struct Process *p, int fd) {
    if (!p || fd < 0 || fd >= PROC_FS_FDS) return;
    if (p->fs_fds[fd]) {
        slyzfs_close(p->fs_fds[fd]);
        p->fs_fds[fd] = 0;
    }
}

static void fs_apply_uid(struct Process *p, int *saved) {
    *saved = slyzfs_get_uid();
    slyzfs_set_uid((int)p->fs_uid);
}

static void fs_restore_uid(int saved) {
    slyzfs_set_uid(saved);
}

static void stat_to_user(const struct SlysDirEntry *ent, struct SaylterStat *st) {
    proc_memzero(st, (uint32_t)sizeof(*st));
    st->type = ent->type;
    st->flags = ent->flags;
    st->size = ent->size;
    st->modified = ent->modified_ts;
    st->created = ent->created_ts;
    st->mode = ent->mode;
    st->uid = ent->uid;
    st->gid = ent->gid;
    int i = 0;
    while (i < SAYLTER_STAT_NAME_MAX - 1 && ent->name[i]) {
        st->name[i] = ent->name[i];
        i++;
    }
    st->name[i] = '\0';
}

static uint64_t sys_fs_open(struct Process *p, uint64_t path_va, uint64_t mode) {
    char path[SLYZ_PATH_MAX_BYTES];
    int rc = fs_path_take(p, path_va, path, (int)sizeof(path), mode != 0);
    if (rc != 0) return (uint64_t)(int64_t)rc;
    if (mode > 2) return (uint64_t)(int64_t)SAYLTER_EINVAL;

    const char *ms = (mode == 0) ? "r" : (mode == 1 ? "w" : "a");
    int saved = 0;
    fs_apply_uid(p, &saved);
    void *fh = slyzfs_open(path, ms);
    fs_restore_uid(saved);
    if (!fh) return (uint64_t)(int64_t)SAYLTER_EACCES;

    int fd = fs_fd_alloc(p, fh);
    if (fd < 0) {
        slyzfs_close(fh);
        return (uint64_t)(int64_t)fd;
    }
    return (uint64_t)fd;
}

static uint64_t sys_fs_read(struct Process *p, uint64_t fd, uint64_t buf_va, uint64_t len) {
    if (!p || fd >= PROC_FS_FDS || !p->fs_fds[fd]) return (uint64_t)(int64_t)SAYLTER_EBADF;
    if (len == 0) return 0;
    if (len > 65536u) len = 65536u;
    if (!user_range_ok(p, buf_va, len)) return (uint64_t)(int64_t)SAYLTER_EINVAL;

    int saved = 0;
    fs_apply_uid(p, &saved);
    int n = slyzfs_read(p->fs_fds[fd], (uint8_t *)(uintptr_t)buf_va, (int)len);
    fs_restore_uid(saved);
    if (n < 0) return (uint64_t)(int64_t)SAYLTER_EIO;
    return (uint64_t)n;
}

static uint64_t sys_fs_write(struct Process *p, uint64_t fd, uint64_t buf_va, uint64_t len) {
    if (!p || fd >= PROC_FS_FDS || !p->fs_fds[fd]) return (uint64_t)(int64_t)SAYLTER_EBADF;
    if (len == 0) return 0;
    if (len > 65536u) len = 65536u;
    if (!user_range_ok(p, buf_va, len)) return (uint64_t)(int64_t)SAYLTER_EINVAL;

    int saved = 0;
    fs_apply_uid(p, &saved);
    int n = slyzfs_write(p->fs_fds[fd], (const uint8_t *)(uintptr_t)buf_va, (int)len);
    fs_restore_uid(saved);
    if (n < 0) return (uint64_t)(int64_t)SAYLTER_EIO;
    return (uint64_t)n;
}

static uint64_t sys_fs_seek(struct Process *p, uint64_t fd, uint64_t off) {
    if (!p || fd >= PROC_FS_FDS || !p->fs_fds[fd]) return (uint64_t)(int64_t)SAYLTER_EBADF;
    if (off > 0xFFFFFFFFu) return (uint64_t)(int64_t)SAYLTER_EINVAL;
    return slyzfs_seek(p->fs_fds[fd], (uint32_t)off)
           ? 0 : (uint64_t)(int64_t)SAYLTER_EIO;
}

static uint64_t sys_fs_stat(struct Process *p, uint64_t path_va, uint64_t out_va) {
    char path[SLYZ_PATH_MAX_BYTES];
    int rc = fs_path_take(p, path_va, path, (int)sizeof(path), 0);
    if (rc != 0) return (uint64_t)(int64_t)rc;
    if (!user_range_ok(p, out_va, sizeof(struct SaylterStat))) {
        return (uint64_t)(int64_t)SAYLTER_EINVAL;
    }

    struct SlysDirEntry ent;
    int saved = 0;
    fs_apply_uid(p, &saved);
    int ok = slyzfs_stat(path, &ent);
    fs_restore_uid(saved);
    if (!ok) return (uint64_t)(int64_t)SAYLTER_ENOENT;

    struct SaylterStat st;
    stat_to_user(&ent, &st);
    if (user_write_buf(p, out_va, (const char *)&st, (int)sizeof(st)) != 0) {
        return (uint64_t)(int64_t)SAYLTER_EINVAL;
    }
    return 0;
}

static uint64_t sys_fs_list(struct Process *p, uint64_t path_va, uint64_t out_va, uint64_t max) {
    char path[SLYZ_PATH_MAX_BYTES];
    int rc = fs_path_take(p, path_va, path, (int)sizeof(path), 0);
    if (rc != 0) return (uint64_t)(int64_t)rc;
    if (max == 0) return 0;
    if (max > 200u) max = 200u;

    int saved = 0;
    fs_apply_uid(p, &saved);
    int n = slyzfs_list_dir(path, g_svc_entries, (int)max);
    fs_restore_uid(saved);
    if (n < 0) return (uint64_t)(int64_t)SAYLTER_ENOENT;
    if ((uint64_t)n > max) n = (int)max;

    for (int i = 0; i < n; i++) {
        struct SaylterStat st;
        stat_to_user(&g_svc_entries[i], &st);
        uint64_t dst = out_va + (uint64_t)i * sizeof(struct SaylterStat);
        if (user_write_buf(p, dst, (const char *)&st, (int)sizeof(st)) != 0) {
            return (uint64_t)(int64_t)SAYLTER_EINVAL;
        }
    }
    return (uint64_t)n;
}

static uint64_t sys_fs_mkdir(struct Process *p, uint64_t path_va) {
    char path[SLYZ_PATH_MAX_BYTES];
    int rc = fs_path_take(p, path_va, path, (int)sizeof(path), 1);
    if (rc != 0) return (uint64_t)(int64_t)rc;
    int saved = 0;
    fs_apply_uid(p, &saved);
    int ok = slyzfs_mkdir(path);
    fs_restore_uid(saved);
    return ok ? 0 : (uint64_t)(int64_t)SAYLTER_EPERM;
}

static uint64_t sys_fs_rmdir(struct Process *p, uint64_t path_va) {
    char path[SLYZ_PATH_MAX_BYTES];
    int rc = fs_path_take(p, path_va, path, (int)sizeof(path), 1);
    if (rc != 0) return (uint64_t)(int64_t)rc;
    int saved = 0;
    fs_apply_uid(p, &saved);
    int ok = slyzfs_rmdir(path);
    fs_restore_uid(saved);
    return ok ? 0 : (uint64_t)(int64_t)SAYLTER_ENOTEMPTY;
}

static uint64_t sys_fs_remove(struct Process *p, uint64_t path_va) {
    char path[SLYZ_PATH_MAX_BYTES];
    int rc = fs_path_take(p, path_va, path, (int)sizeof(path), 1);
    if (rc != 0) return (uint64_t)(int64_t)rc;
    int saved = 0;
    fs_apply_uid(p, &saved);
    int ok = slyzfs_remove(path);
    fs_restore_uid(saved);
    return ok ? 0 : (uint64_t)(int64_t)SAYLTER_EPERM;
}

static uint64_t sys_fs_rename(struct Process *p, uint64_t old_va, uint64_t new_va) {
    char a[SLYZ_PATH_MAX_BYTES];
    char b[SLYZ_PATH_MAX_BYTES];
    int rc = fs_path_take(p, old_va, a, (int)sizeof(a), 1);
    if (rc != 0) return (uint64_t)(int64_t)rc;
    rc = fs_path_take(p, new_va, b, (int)sizeof(b), 1);
    if (rc != 0) return (uint64_t)(int64_t)rc;
    int saved = 0;
    fs_apply_uid(p, &saved);
    int ok = slyzfs_rename(a, b);
    fs_restore_uid(saved);
    return ok ? 0 : (uint64_t)(int64_t)SAYLTER_EPERM;
}

/* ---------- 服务 syscall：认证 ---------- */

static uint32_t proc_days_from_civil(int y, int m, int d) {
    int32_t yy = y - (m <= 2 ? 1 : 0);
    int32_t era = (yy >= 0 ? yy : yy - 399) / 400;
    uint32_t yoe = (uint32_t)(yy - era * 400);
    uint32_t mp = (uint32_t)(m + (m > 2 ? -3 : 9));
    uint32_t doy = (153u * mp + 2u) / 5u + (uint32_t)d - 1u;
    uint32_t doe = yoe * 365u + yoe / 4u - yoe / 100u + doy;
    return (uint32_t)(era * 146097 + (int32_t)doe);
}

static uint32_t proc_rtc_epoch(void) {
    int y = 0, mo = 0, d = 0, wd = 0;
    int h = 0, mi = 0, s = 0;
    if (!rtc_get_date(&y, &mo, &d, &wd)) return 0;
    if (!rtc_get_utc(&h, &mi, &s)) return 0;
    if (y < 1970 || y > 2400) return 0;
    return proc_days_from_civil(y, mo, d) * 86400u +
           (uint32_t)h * 3600u + (uint32_t)mi * 60u + (uint32_t)s;
}

static int proc_uid_remember(struct Process *p, int uid) {
    if (!p || uid < 0 || uid > 255) return 0;
    uint32_t now = g_uptime_ms;
    for (int i = 0; i < PROC_VERIFIED_UIDS; i++) {
        if (p->verified_uids[i] == (uint32_t)uid &&
            (int32_t)(p->verified_exp[i] - now) > 0) return 1;
    }
    int slot = 0;
    uint32_t oldest = 0xFFFFFFFFu;
    for (int i = 0; i < PROC_VERIFIED_UIDS; i++) {
        if (p->verified_uids[i] == 0xFFFFFFFFu) { slot = i; break; }
        if ((int32_t)(p->verified_exp[i] - oldest) < 0) {
            oldest = p->verified_exp[i];
            slot = i;
        }
    }
    p->verified_uids[slot] = (uint32_t)uid;
    p->verified_exp[slot] = now + 300000u;
    return 1;
}

static int proc_uid_is_verified(struct Process *p, int uid) {
    if (!p) return 0;
    uint32_t now = g_uptime_ms;
    for (int i = 0; i < PROC_VERIFIED_UIDS; i++) {
        if (p->verified_uids[i] == (uint32_t)uid &&
            (int32_t)(p->verified_exp[i] - now) > 0) return 1;
    }
    return 0;
}

static int proc_user_has_password(const char *name) {
    int count = auth_user_count();
    for (int i = 0; i < count; i++) {
        const struct AuthUser *u = auth_user_at(i);
        if (!u) continue;
        if (proc_strcmp_local(u->name, name) == 0) return u->hash[0] != '\0';
    }
    return 0;
}

static uint64_t sys_auth_basic(struct Process *p, uint64_t hdr_va, uint64_t hdr_len) {
    if (!proc_has_cap(p, PROC_CAP_AUTH)) return (uint64_t)(int64_t)SAYLTER_EPERM;
    if (hdr_len == 0 || hdr_len > 508u) return (uint64_t)(int64_t)SAYLTER_EINVAL;

    uint32_t now = g_uptime_ms;
    if (p->auth_lock_until && (int32_t)(now - p->auth_lock_until) < 0) {
        return (uint64_t)(int64_t)SAYLTER_EAGAIN;
    }

    char hdr[512];
    if (user_read_buf(p, hdr_va, hdr, (int)hdr_len) != 0) {
        return (uint64_t)(int64_t)SAYLTER_EINVAL;
    }
    hdr[hdr_len] = '\0';

    if (ws_strnicmp_local(hdr, "Basic ", 6) != 0) return (uint64_t)(int64_t)SAYLTER_EINVAL;
    const char *b64 = hdr + 6;
    while (*b64 == ' ' || *b64 == '\t') b64++;

    uint8_t dec[320];
    int n = crypto_base64_decode(b64, (uint32_t)str_len_local(b64), dec, (uint32_t)sizeof(dec));
    if (n <= 0) return (uint64_t)(int64_t)SAYLTER_EINVAL;

    int colon = -1;
    for (int i = 0; i < n; i++) {
        if (dec[i] == ':') { colon = i; break; }
    }
    if (colon <= 0 || colon >= AUTH_NAME_MAX) {
        proc_memzero(dec, (uint32_t)sizeof(dec));
        return (uint64_t)(int64_t)SAYLTER_EINVAL;
    }

    /* 用户名两侧不允许空白；某些客户端会把 Basic 值写成 "Basic  ..."，
     * 解码后可能带一个前导空格。这里统一去掉，避免把 " root" 当成
     * 不存在的账户。 */
    int us = 0;
    while (us < colon && (dec[us] == ' ' || dec[us] == '\t')) us++;
    int ue = colon;
    while (ue > us && (dec[ue - 1] == ' ' || dec[ue - 1] == '\t')) ue--;

    char user[AUTH_NAME_MAX];
    char pass[160];
    int ul = ue - us;
    for (int i = 0; i < ul; i++) user[i] = (char)dec[us + i];
    user[ul] = '\0';
    int pl = n - colon - 1;
    if (pl <= 0 || pl >= (int)sizeof(pass)) {
        proc_memzero(dec, (uint32_t)sizeof(dec));
        return (uint64_t)(int64_t)SAYLTER_EINVAL;
    }
    for (int i = 0; i < pl; i++) pass[i] = (char)dec[colon + 1 + i];
    pass[pl] = '\0';
    proc_memzero(dec, (uint32_t)sizeof(dec));

    int uid = auth_verify(user, pass);
    int has_pw = proc_user_has_password(user);
    int ok = (uid >= 0 && has_pw);
    proc_memzero(pass, (uint32_t)sizeof(pass));

    if (!ok) {
        if (p->auth_fail_count < 255) p->auth_fail_count++;
        if (p->auth_fail_count >= 5) {
            p->auth_fail_count = 0;
            p->auth_lock_until = now + 30000u;
        }
        return (uint64_t)(int64_t)SAYLTER_EACCES;
    }

    p->auth_fail_count = 0;
    p->auth_lock_until = 0;
    proc_uid_remember(p, uid);
    return (uint64_t)(uint32_t)uid;
}

static uint64_t sys_fs_setuid(struct Process *p, uint64_t uid) {
    if (!proc_has_cap(p, PROC_CAP_AUTH)) return (uint64_t)(int64_t)SAYLTER_EPERM;
    if (uid == 0xFFFFu) {
        p->fs_uid = 0xFFFFu;   /* 主动丢弃凭证，后续 FS 调用一律 EACCES */
        return 0;
    }
    if (uid > 255u) return (uint64_t)(int64_t)SAYLTER_EINVAL;
    if ((uint32_t)uid == p->fs_uid) return 0;
    if (!proc_uid_is_verified(p, (int)uid)) return (uint64_t)(int64_t)SAYLTER_EACCES;
    p->fs_uid = (uint32_t)uid;
    return 0;
}

static uint64_t sys_service_bind(struct Process *p, uint64_t path_va) {
    if (!proc_has_cap(p, PROC_CAP_FS_SHARE)) return (uint64_t)(int64_t)SAYLTER_EPERM;
    if (p->share_root[0]) return (uint64_t)(int64_t)SAYLTER_EPERM;   /* 只允许绑定一次 */
    char path[SLYZ_PATH_MAX_BYTES];
    int rc = fs_path_take(p, path_va, path, (int)sizeof(path), 0);
    if (rc != 0) return (uint64_t)(int64_t)rc;

    /* 服务只允许把共享根设在 srv 子树，避免配置被篡改后把 etc
     * 或 home 暴露给网络。 */
    if (ws_strncmp_local(path, "srv", 3) != 0) return (uint64_t)(int64_t)SAYLTER_EACCES;
    if (path[3] != '\0' && path[3] != '\\') return (uint64_t)(int64_t)SAYLTER_EACCES;

    struct SlysDirEntry ent;
    int saved = 0;
    fs_apply_uid(p, &saved);
    int ok = slyzfs_stat(path, &ent);
    fs_restore_uid(saved);
    if (!ok || ent.type != 2) return (uint64_t)(int64_t)SAYLTER_EINVAL;

    proc_memzero(p->share_root, PROC_SHARE_MAX);
    int i = 0;
    while (path[i] && i < PROC_SHARE_MAX - 1) {
        p->share_root[i] = path[i];
        i++;
    }
    p->share_root[i] = '\0';
    /* 只有站点能力位保留 uid 0（沙箱限制在 srv\www）；其余服务
     * 绑定后一律丢弃 root 凭证，必须重新认证。 */
    if (proc_has_cap(p, PROC_CAP_SITE) && !proc_has_cap(p, PROC_CAP_AUTH)) {
        p->fs_uid = 0u;
    } else {
        p->fs_uid = 0xFFFFu;
    }
    return 0;
}

/* ---------- 服务 syscall：TCP ---------- */

static int net_fd_alloc(struct Process *p, int slot) {
    for (int i = 0; i < PROC_NET_FDS; i++) {
        if (p->net_slots[i] < 0) {
            p->net_slots[i] = slot;
            return i;
        }
    }
    return -1;
}

static int net_fd_slot(struct Process *p, uint64_t fd) {
    if (!p || fd >= PROC_NET_FDS) return -1;
    return p->net_slots[fd];
}

static uint64_t sys_net_listen(struct Process *p, uint64_t port) {
    if (!proc_has_cap(p, PROC_CAP_NET)) return (uint64_t)(int64_t)SAYLTER_EPERM;
    /* WebDAV 必须先绑定共享目录才允许监听（把网络服务锁在沙箱里）。
     * 远程控制被控端没有文件共享面，用 PROC_CAP_REMOTE 单独放行。 */
    if (!p->share_root[0] && !proc_has_cap(p, PROC_CAP_REMOTE)) {
        return (uint64_t)(int64_t)SAYLTER_EPERM;
    }
    /* 只有站点能力位可以占用 80/443；其余特权端口仍只允许 >= 1024。 */
    if (port == 0 || port > 65535u) return (uint64_t)(int64_t)SAYLTER_EINVAL;
    if (port < 1024u) {
        int site_port = proc_has_cap(p, PROC_CAP_SITE) &&
                        (port == 80u || port == 443u);
        if (!site_port) return (uint64_t)(int64_t)SAYLTER_EACCES;
    }
    if (p->net_listen_port == (uint16_t)port ||
        p->net_listen_port2 == (uint16_t)port) return 0;
    if (p->net_listen_port != 0 && p->net_listen_port2 != 0) {
        return (uint64_t)(int64_t)SAYLTER_ENOSPC;
    }

    net_poll();
    if (net_tcp_listen_ex((uint16_t)port, p->pid) != 0) {
        return (uint64_t)(int64_t)SAYLTER_EIO;
    }
    if (p->net_listen_port == 0) p->net_listen_port = (uint16_t)port;
    else p->net_listen_port2 = (uint16_t)port;
    return 0;
}

static uint64_t sys_net_accept(struct Process *p) {
    if (!proc_has_cap(p, PROC_CAP_NET)) return (uint64_t)(int64_t)SAYLTER_EPERM;
    if (!p->net_listen_port) return (uint64_t)(int64_t)SAYLTER_EAGAIN;
    net_poll();
    for (int i = 0; i < NET_TCP_SERVER_MAX; i++) {
        if (!net_tcp_server_active(i)) continue;
        if (!net_tcp_server_readable(i)) continue;
        /* 连接槽必须属于本进程监听的端口，防止另一个服务
         * （WebDAV / 远程控制）accept 到不属于自己的会话。 */
        int lport = net_tcp_server_local_port(i);
        if (lport != (int)p->net_listen_port &&
            lport != (int)p->net_listen_port2) continue;

        int used = 0;
        for (int k = 0; k < PROC_NET_FDS; k++) {
            if (p->net_slots[k] == i) { used = 1; break; }
        }
        if (used) continue;

        int fd = net_fd_alloc(p, i);
        if (fd < 0) return (uint64_t)(int64_t)SAYLTER_ENOSPC;
        return (uint64_t)fd;
    }
    return (uint64_t)(int64_t)SAYLTER_EAGAIN;
}

static uint64_t sys_net_recv(struct Process *p, uint64_t fd, uint64_t buf_va, uint64_t len) {
    int slot = net_fd_slot(p, fd);
    if (slot < 0) return (uint64_t)(int64_t)SAYLTER_EBADF;
    if (len == 0) return 0;
    if (len > 8192u) len = 8192u;
    if (!user_range_ok(p, buf_va, len)) return (uint64_t)(int64_t)SAYLTER_EINVAL;

    net_poll();
    int n = net_tcp_server_recv(slot, (void *)(uintptr_t)buf_va, (uint32_t)len);
    if (n > 0) return (uint64_t)n;
    if (n == 0) return 0;
    return (uint64_t)(int64_t)SAYLTER_EIO;
}

static uint64_t sys_net_send(struct Process *p, uint64_t fd, uint64_t buf_va, uint64_t len) {
    int slot = net_fd_slot(p, fd);
    if (slot < 0) return (uint64_t)(int64_t)SAYLTER_EBADF;
    if (len == 0) return 0;
    if (len > 8192u) len = 8192u;
    if (!user_range_ok(p, buf_va, len)) return (uint64_t)(int64_t)SAYLTER_EINVAL;

    static uint8_t net_tx_buf[8192];
    if (user_read_buf(p, buf_va, (const char *)net_tx_buf, (int)len) != 0) {
        return (uint64_t)(int64_t)SAYLTER_EINVAL;
    }
    int n = net_tcp_server_send(slot, net_tx_buf, (uint32_t)len, 5000u);
    if (n < 0) return (uint64_t)(int64_t)SAYLTER_EIO;
    return (uint64_t)n;
}

static uint64_t sys_net_close(struct Process *p, uint64_t fd) {
    int slot = net_fd_slot(p, fd);
    if (slot < 0) return (uint64_t)(int64_t)SAYLTER_EBADF;
    net_tcp_server_close(slot);
    p->net_slots[fd] = -1;
    return 0;
}

static uint64_t sys_net_peer(struct Process *p, uint64_t fd, uint64_t out_va) {
    int slot = net_fd_slot(p, fd);
    if (slot < 0) return (uint64_t)(int64_t)SAYLTER_EBADF;
    if (!user_range_ok(p, out_va, sizeof(struct SaylterPeer))) {
        return (uint64_t)(int64_t)SAYLTER_EINVAL;
    }
    struct SaylterPeer peer;
    proc_memzero(&peer, (uint32_t)sizeof(peer));
    net_tcp_server_peer(slot, &peer.ip, &peer.port);
    peer.reserved = (uint16_t)net_tcp_server_local_port(slot);
    if (user_write_buf(p, out_va, (const char *)&peer, (int)sizeof(peer)) != 0) {
        return (uint64_t)(int64_t)SAYLTER_EINVAL;
    }
    return 0;
}

/* ---------- 远程控制：输入与状态 ---------- */

static int remote_clamp_axis(int v, int limit) {
    if (v < 0) return 0;
    if (limit > 0 && v > limit) return limit;
    return v;
}

static uint64_t sys_input_mouse(struct Process *p, uint64_t x, uint64_t y,
                                uint64_t buttons, uint64_t wheel) {
    if (!proc_has_cap(p, PROC_CAP_REMOTE)) {
        return (uint64_t)(int64_t)SAYLTER_EPERM;
    }
    int tx = (int)(int32_t)(uint32_t)x;
    int ty = (int)(int32_t)(uint32_t)y;
    if (tx < 0) tx = g_mx;
    if (ty < 0) ty = g_my;
    /* 光标图片 16x24：允许到达的最右/最下位置要预留自身尺寸。 */
    int max_x = (int)vbe_current.width - 16;
    int max_y = (int)vbe_current.height - 24;
    tx = remote_clamp_axis(tx, max_x);
    ty = remote_clamp_axis(ty, max_y);
    gui_inject_mouse_abs(tx, ty, (uint8_t)(buttons & 0x07u));

    int w = (int)(int32_t)(uint32_t)wheel;
    if (w != 0) {
        if (w > 127) w = 127;
        if (w < -127) w = -127;
        ps2_mouse_post_event(0, 0, w, (uint8_t)(buttons & 0x07u));
    }
    return 0;
}

static uint64_t sys_input_key(struct Process *p, uint64_t sc, uint64_t down,
                              uint64_t extended) {
    if (!proc_has_cap(p, PROC_CAP_REMOTE)) {
        return (uint64_t)(int64_t)SAYLTER_EPERM;
    }
    /* 扫描码必须是 Set 1 的 7 位码；0x80 以上由 down 参数表达。
     * 这避免控制端直接注入释放位或伪造 E0 前缀序列。 */
    if (sc == 0 || sc > 0x7Fu) return (uint64_t)(int64_t)SAYLTER_EINVAL;
    kb_inject_scancode((uint8_t)sc, down != 0, extended != 0);
    return 0;
}

static uint64_t sys_remote_stat(struct Process *p, uint64_t mode, uint64_t va) {
    if (!proc_has_cap(p, PROC_CAP_REMOTE)) {
        return (uint64_t)(int64_t)SAYLTER_EPERM;
    }
    if (!user_range_ok(p, va, sizeof(struct RrpStatus))) {
        return (uint64_t)(int64_t)SAYLTER_EINVAL;
    }

    if (mode == 1) {
        struct RrpStatus in;
        if (user_read_buf(p, va, (char *)&in, (int)sizeof(in)) != 0) {
            return (uint64_t)(int64_t)SAYLTER_EINVAL;
        }
        g_remote_conn = in.connected ? 1u : 0u;
        g_remote_sessions = in.sessions;
        g_remote_last_error = in.last_error;
        return 0;
    }

    struct RrpStatus out;
    proc_memzero(&out, (uint32_t)sizeof(out));
    out.supported = 1;
    out.enabled = (g_remote_wanted && g_remote &&
                   (g_remote->state == PROC_READY ||
                    g_remote->state == PROC_RUNNING)) ? 1u : 0u;
    out.connected = g_remote_conn;
    out.sessions = g_remote_sessions;
    out.kicked = g_remote_kick_seq;
    out.last_error = g_remote_last_error;
    out.kick_seq = g_remote_kick_seq;
    if (user_write_buf(p, va, (const char *)&out, (int)sizeof(out)) != 0) {
        return (uint64_t)(int64_t)SAYLTER_EINVAL;
    }
    return 0;
}

static uint64_t sys_remote_kickall(struct Process *p) {
    if (!proc_has_cap(p, PROC_CAP_REMOTE)) {
        return (uint64_t)(int64_t)SAYLTER_EPERM;
    }
    return (uint64_t)process_remote_kickall();
}

/* ---------- 服务让出 ---------- */

static uint64_t sys_service_yield(struct CpuSched *cs, struct Process *p,
                                  struct SysFrame *f, uint32_t wait_ms) {
    if (p && cs->service_mode) {
        ctx_from_sys(&p->ctx, f);
        p->user_rip = p->ctx.rip;
        p->user_rsp = p->ctx.rsp;
        p->user_cs = p->ctx.cs;
        p->user_ss = p->ctx.ss;
        p->user_rflags = p->ctx.rflags;
        p->state = PROC_READY;
        p->slice_left = SCHED_SLICE_TICKS;
        if (wait_ms) g_service_wake_ms = g_uptime_ms + wait_ms;
        sched_return_to_kernel(cs, 0);
        return 0;
    }
    /* 普通前台进程调用时退化为普通 yield。 */
    f->rax = 0;
    if (p && cs->active) {
        p->need_resched = 1;
        struct Process *next = sched_pick_next(cs, p);
        if (next) {
            ctx_from_sys(&p->ctx, f);
            p->state = PROC_READY;
            return sched_switch_to(cs, next);
        }
        p->need_resched = 0;
    }
    return 0;
}

uint64_t syscall_dispatch(struct SysFrame *f) {
    struct CpuSched *cs = cpu_sched();
    struct Process *p = cs->current;
    uint64_t nr = f->rax;

    switch (nr) {
    case SYS_EXIT:
        if (p) {
            p->state = PROC_EXITED;
            p->exit_code = (int)f->rdi;
            return sched_after_current_stopped(cs, (int)f->rdi);
        }
        f->rax = 0;
        break;

    case SYS_WRITE:
        f->rax = sys_write(p, f->rdi, f->rsi);
        break;

    case SYS_GETPID:
        f->rax = p ? (uint64_t)p->pid : 0;
        break;

    case SYS_YIELD:
        f->rax = 0;
        if (p && cs->active && !cs->queue_mode) {
            ctx_from_sys(&p->ctx, f);
            p->user_rip = p->ctx.rip;
            p->user_rsp = p->ctx.rsp;
            p->user_cs = p->ctx.cs;
            p->user_ss = p->ctx.ss;
            p->user_rflags = p->ctx.rflags;
            p->need_resched = 1;
            struct Process *next = sched_pick_next(cs, p);
            if (next) {
                p->state = PROC_READY;
                return sched_switch_to(cs, next);
            }
            p->need_resched = 0;
        }
        break;

    case SYS_PUTCHAR:
        if (p) {
            kserial_putchar((char)(f->rdi & 0xFFu));
            tty_putchar((char)(f->rdi & 0xFFu));
        }
        f->rax = 1;
        break;

    case SYS_FB_MAP:
        f->rax = (uint64_t)sys_fb_map(p, f->rdi);
        break;

    case SYS_INPUT_POLL:
        f->rax = (uint64_t)(uint8_t)kb_read_char();
        break;

    case SYS_CPU_FEATURES:
        f->rax = (uint64_t)cpu_features();
        break;

    case SYS_UPTIME_MS:
        f->rax = g_uptime_ms;
        break;

    case SYS_CFG_SET: {
        char key[128], value[256];
        if (!p || user_copy_str(p, f->rdi, key, (int)sizeof(key)) < 0 ||
            user_copy_str(p, f->rsi, value, (int)sizeof(value)) < 0) {
            f->rax = (uint64_t)-1;
            break;
        }
        f->rax = (uint64_t)sysreg_set(key, value);
        break;
    }

    case SYS_CFG_GET: {
        char key[128], value[384];
        if (!p || user_copy_str(p, f->rdi, key, (int)sizeof(key)) < 0) {
            f->rax = (uint64_t)-1;
            break;
        }
        int n = sysreg_get(key, value, (int)sizeof(value));
        if (n < 0) {
            f->rax = (uint64_t)-1;
            break;
        }
        if (user_write_buf(p, f->rsi, value, n + 1) != 0) {
            f->rax = (uint64_t)-1;
            break;
        }
        f->rax = (uint64_t)n;
        break;
    }

    case SYS_PROG_NAME: {
        if (!p) { f->rax = (uint64_t)-1; break; }
        int n = 0;
        while (p->name[n]) n++;
        if (user_write_buf(p, f->rdi, p->name, n + 1) != 0) {
            f->rax = (uint64_t)-1;
            break;
        }
        f->rax = (uint64_t)n;
        break;
    }

    case SYS_SERVICE_YIELD:
        return sys_service_yield(cs, p, f, 0);

    case SYS_SERVICE_WAIT:
        return sys_service_yield(cs, p, f, (uint32_t)f->rdi);

    case SYS_TIME_EPOCH:
        f->rax = (uint64_t)proc_rtc_epoch();
        break;

    case SYS_AUTH_BASIC:
        f->rax = sys_auth_basic(p, f->rdi, f->rsi);
        break;

    case SYS_FS_SETUID:
        f->rax = sys_fs_setuid(p, f->rdi);
        break;

    case SYS_SERVICE_BIND:
        f->rax = sys_service_bind(p, f->rdi);
        break;

    case SYS_FS_OPEN:
        f->rax = sys_fs_open(p, f->rdi, f->rsi);
        break;

    case SYS_FS_READ:
        f->rax = sys_fs_read(p, f->rdi, f->rsi, f->rdx);
        break;

    case SYS_FS_WRITE:
        f->rax = sys_fs_write(p, f->rdi, f->rsi, f->rdx);
        break;

    case SYS_FS_SEEK:
        f->rax = sys_fs_seek(p, f->rdi, f->rsi);
        break;

    case SYS_FS_CLOSE:
        if (p && f->rdi < PROC_FS_FDS && p->fs_fds[f->rdi]) {
            fs_fd_release(p, (int)f->rdi);
            f->rax = 0;
        } else {
            f->rax = (uint64_t)(int64_t)SAYLTER_EBADF;
        }
        break;

    case SYS_FS_STAT:
        f->rax = sys_fs_stat(p, f->rdi, f->rsi);
        break;

    case SYS_FS_LIST:
        f->rax = sys_fs_list(p, f->rdi, f->rsi, f->rdx);
        break;

    case SYS_FS_MKDIR:
        f->rax = sys_fs_mkdir(p, f->rdi);
        break;

    case SYS_FS_RMDIR:
        f->rax = sys_fs_rmdir(p, f->rdi);
        break;

    case SYS_FS_REMOVE:
        f->rax = sys_fs_remove(p, f->rdi);
        break;

    case SYS_FS_RENAME:
        f->rax = sys_fs_rename(p, f->rdi, f->rsi);
        break;

    case SYS_NET_LISTEN:
        f->rax = sys_net_listen(p, f->rdi);
        break;

    case SYS_NET_ACCEPT:
        f->rax = sys_net_accept(p);
        break;

    case SYS_NET_RECV:
        f->rax = sys_net_recv(p, f->rdi, f->rsi, f->rdx);
        break;

    case SYS_NET_SEND:
        f->rax = sys_net_send(p, f->rdi, f->rsi, f->rdx);
        break;

    case SYS_NET_CLOSE:
        f->rax = sys_net_close(p, f->rdi);
        break;

    case SYS_NET_PEER:
        f->rax = sys_net_peer(p, f->rdi, f->rsi);
        break;

    case SYS_SCREEN_MAP:
        f->rax = (uint64_t)(int64_t)sys_screen_map(p, f->rdi);
        break;

    case SYS_INPUT_MOUSE:
        f->rax = sys_input_mouse(p, f->rdi, f->rsi, f->rdx, f->r10);
        break;

    case SYS_INPUT_KEY:
        f->rax = sys_input_key(p, f->rdi, f->rsi, f->rdx);
        break;

    case SYS_REMOTE_STAT:
        f->rax = sys_remote_stat(p, f->rdi, f->rsi);
        break;

    case SYS_REMOTE_KICKALL:
        f->rax = sys_remote_kickall(p);
        break;

    case SYS_SBRK: {
        /* 用户堆增长：只允许在 USER_HEAP_BASE..USER_HEAP_LIMIT 之间
         * 正向扩展；每页来自帧池并按进程配额计费。 */
        uint64_t delta = f->rdi;
        if (!p || delta > (uint64_t)USER_HEAP_LIMIT) {
            f->rax = (uint64_t)-1;
            break;
        }
        uint64_t old = p->heap_brk;
        if (old < USER_HEAP_BASE || old > USER_HEAP_LIMIT) old = USER_HEAP_BASE;
        /* delta == 0：查询当前断点，供用户态堆分配器初始化。 */
        if (delta == 0) {
            f->rax = old;
            break;
        }
        uint64_t want = old + delta;
        if (want < old || want > USER_HEAP_LIMIT) {
            f->rax = (uint64_t)-1;
            break;
        }
        uint64_t start = (old + VM_PAGE_SIZE - 1u) & ~(uint64_t)(VM_PAGE_SIZE - 1u);
        uint64_t end = (want + VM_PAGE_SIZE - 1u) & ~(uint64_t)(VM_PAGE_SIZE - 1u);
        int ok = 1;
        for (uint64_t a = start; a < end; a += VM_PAGE_SIZE) {
            if (vm_user_page_present(p->cr3, a)) continue;
            if (!process_map_page(p, a)) { ok = 0; break; }
        }
        if (!ok) {
            f->rax = (uint64_t)-1;
            break;
        }
        p->heap_brk = want;
        f->rax = old;
        break;
    }

    default:
        f->rax = (uint64_t)-1;
        break;
    }
    return 0;
}

/* ============================================================
 * 共享队列（SMP 用户调度）
 * ------------------------------------------------------------
 * BSP 发布一批进程；BSP 与所有 AP 通过原子领号各跑一个进程，
 * 跑完立刻领下一个。每个 CPU 用自己内核栈进入 ring3，
 * 定时器（BSP IRQ0 广播 0xF3）负责抢占与预算。
 * ============================================================ */

/* 在当前 CPU 上领一个进程并运行到退出/崩溃/预算耗尽。
 * 返回 1 = 领到了工作，0 = 队列已空。 */
static int process_smp_run_one(int cpu) {
    if (!g_ready || !__atomic_load_n(&g_batch_active, __ATOMIC_ACQUIRE)) {
        return 0;
    }
    int idx = __atomic_fetch_add(&g_batch_next, 1, __ATOMIC_SEQ_CST);
    if (idx >= g_batch_count) return 0;

    struct Process *p = g_batch_list[idx];
    if (!p || p->state != PROC_READY) {
        __atomic_add_fetch(&g_batch_done, 1, __ATOMIC_SEQ_CST);
        return 1;
    }

    struct CpuSched *cs = &g_cpu_sched[cpu];
    cs->current = p;
    cs->owner = p;
    cs->queue_mode = 1;
    cs->tick_budget = g_batch_budget;
    cs->active = 0;
    p->state = PROC_RUNNING;
    p->ticks_run = 0;
    g_cpu_proc_runs[cpu]++;

    cpu_fpu_load(p->fpu);
    tss_set_rsp0(p->kernel_stack_top);
    proc_write_cr3(p->cr3);
    cpu_set_gs_base(p->teb_va);

    int st = process_enter(p);

    if (p->state == PROC_RUNNING) {
        p->state = PROC_EXITED;
        p->exit_code = st;
    }
    cs->current = 0;
    cs->owner = 0;
    cs->queue_mode = 0;
    cs->tick_budget = 0;
    cpu_set_gs_base(0);
    __atomic_add_fetch(&g_batch_done, 1, __ATOMIC_SEQ_CST);
    return 1;
}

/* AP 空闲循环每轮调用：先完成本核 ring3 初始化，再领用户进程。 */
void process_ap_poll(int cpu) {
    if (!g_ready) return;
    static int ap_setup_done[SMP_MAX_CPUS];
    if (cpu >= 0 && cpu < SMP_MAX_CPUS && !ap_setup_done[cpu]) {
        process_ap_setup(cpu);
        ap_setup_done[cpu] = 1;
    }
    while (process_smp_run_one(cpu)) { }
}

/* BSP 发布并参与执行一批进程，直到全部退出/崩溃或超时。 */
int process_run_batch_smp(struct Process **list, int count, uint32_t max_ticks) {
    if (!g_ready || !list || count <= 0) return -1;
    if (count > PROC_MAX) count = PROC_MAX;

    for (int i = 0; i < count; i++) {
        struct Process *p = list[i];
        p->state = PROC_READY;
        p->exit_code = 0;
        p->ticks_run = 0;
        p->kernel_cr3 = vm_kernel_pml4_phys();
        p->ctx.rip = p->user_rip;
        p->ctx.rsp = p->user_rsp;
        p->ctx.cs = p->user_cs;
        p->ctx.ss = p->user_ss;
        p->ctx.rflags = p->user_rflags;
    }
    for (int i = 0; i < SMP_MAX_CPUS; i++) g_cpu_proc_runs[i] = 0;

    g_batch_list = list;
    g_batch_count = count;
    g_batch_budget = max_ticks ? max_ticks : 1u;
    __atomic_store_n(&g_batch_next, 0, __ATOMIC_SEQ_CST);
    __atomic_store_n(&g_batch_done, 0, __ATOMIC_SEQ_CST);
    __atomic_store_n(&g_batch_active, 1, __ATOMIC_RELEASE);

    smp_wake_aps();          /* 让 AP 从 hlt 醒来参与 */

    uint32_t guard = 0;
    while (__atomic_load_n(&g_batch_done, __ATOMIC_ACQUIRE) < count) {
        if (!process_smp_run_one(0)) {
            __asm__ volatile ("pause");
            if (++guard > 400000000u) break;
        } else {
            guard = 0;
        }
    }
    __atomic_store_n(&g_batch_active, 0, __ATOMIC_RELEASE);

    for (int i = 0; i < count; i++) {
        struct Process *p = list[i];
        if (p->state == PROC_RUNNING) {
            p->state = PROC_EXITED;
            p->exit_code = -4;
        }
    }
    return (int)__atomic_load_n(&g_batch_done, __ATOMIC_ACQUIRE);
}

/* ============================================================
 * 自测与演示
 * ============================================================ */

int process_selftest(void) {
    if (!g_ready) {
        printk("procselftest: process subsystem not initialized\n");
        return 0;
    }

    uint32_t total = 0, free_before = 0;
    vm_frame_stats(&total, &free_before, 0);
    printk("procselftest: free frames before = %u\n", (unsigned int)free_before);

    struct Process *a = process_create("pt-a", 0);
    struct Process *b = process_create("pt-b", 0);
    if (!a || !b) {
        printk("procselftest: FAIL (process_create)\n");
        if (a) process_destroy(a);
        if (b) process_destroy(b);
        return 0;
    }

    if (!process_map_page(a, USER_BASE) ||
        !process_map_page(b, USER_BASE)) {
        printk("procselftest: FAIL (map page)\n");
        process_destroy(a);
        process_destroy(b);
        return 0;
    }

    const uint64_t magic_a = 0xAAAAAAAAAAAAAAAAull;
    const uint64_t magic_b = 0xBBBBBBBBBBBBBBBBull;
    uint64_t got_a = 0, got_b = 0;

    __asm__ volatile ("cli");
    uint64_t old_cr3 = proc_read_cr3();

    proc_write_cr3(a->cr3);
    *(volatile uint64_t *)(uintptr_t)USER_BASE = magic_a;
    proc_write_cr3(b->cr3);
    *(volatile uint64_t *)(uintptr_t)USER_BASE = magic_b;

    proc_write_cr3(a->cr3);
    got_a = *(volatile uint64_t *)(uintptr_t)USER_BASE;
    proc_write_cr3(b->cr3);
    got_b = *(volatile uint64_t *)(uintptr_t)USER_BASE;

    proc_write_cr3(old_cr3);
    __asm__ volatile ("sti");

    int isolated = (got_a == magic_a) && (got_b == magic_b);

    process_destroy(a);
    process_destroy(b);

    uint32_t free_after = 0;
    vm_frame_stats(&total, &free_after, 0);

    printk("procselftest: isolation %s (a=0x%x b=0x%x)\n",
           isolated ? "OK" : "BROKEN",
           (unsigned int)got_a, (unsigned int)got_b);
    printk("procselftest: free frames after  = %u\n", (unsigned int)free_after);

    if (!isolated) {
        printk("procselftest: FAIL (address spaces not isolated)\n");
        return 0;
    }
    if (free_after != free_before) {
        printk("procselftest: FAIL (frame leak %u -> %u)\n",
               (unsigned int)free_before, (unsigned int)free_after);
        return 0;
    }

    printk("procselftest: PASS\n");
    return 1;
}

int process_run_usertest(void) {
    if (!g_ready) {
        printk("usertest: process subsystem not initialized\n");
        return 0;
    }

    uint32_t len = (uint32_t)(userdemo_blob_end - userdemo_blob);

    /* 崩溃后允许 GUI 弹窗选择"重启 / 关闭"；加一个连续崩溃上限，
     * 避免用户在弹窗里不断重启一个必然崩溃的程序把系统拖死。 */
    for (int attempt = 0; attempt < 3; attempt++) {
        struct Process *p = process_create("usertest", 0);
        if (!p) {
            printk("usertest: create failed\n");
            return 0;
        }
        if (!process_load_image(p, userdemo_blob, len)) {
            printk("usertest: load image failed\n");
            process_destroy(p);
            return 0;
        }
        p->user_rip = USER_BASE;
        g_crash.valid = 0;

        printk("usertest: entering ring 3 (%u bytes)\n", (unsigned int)len);
        int status = process_run(p);
        int faulted = (p->state == PROC_FAULTED);
        struct ProcessCrash crash = g_crash;
        process_destroy(p);

        if (!faulted) {
            printk("usertest: exited status=%d\n", status);
            return 1;
        }

        printk("usertest: process crashed, kernel survived\n");
        printk("usertest: vector=%u rip=0x%x cr2=0x%x\n",
               (unsigned int)crash.vector,
               (unsigned int)crash.rip,
               (unsigned int)crash.cr2);

        if (!g_crash_handler) {
            return 1;
        }
        int restart = g_crash_handler(&crash);
        printk("usertest: user chose %s\n", restart ? "restart" : "close");
        if (!restart) {
            return 1;
        }
    }

    printk("usertest: crash loop guard reached, closing\n");
    return 1;
}

static struct Process *sched_make_proc(const char *name,
                                       const unsigned char *blob,
                                       const unsigned char *end);

/* ============================================================
 * SMP 用户调度自测
 * ------------------------------------------------------------
 * 4 个进程由 BSP + 所有在线 AP 共同执行： *   2 个打印进程正常退出
 *   1 个死循环被 tick 预算终止
 *   1 个野指针崩溃（只杀自己）
 * 期望：至少 2 颗 CPU 领到进程；崩溃不蓝屏。
 * ============================================================ */
int process_smp_selftest(void) {
    if (!g_ready) {
        printk("smpusertest: process subsystem not initialized\n");
        return 0;
    }

    int online = smp_online_count();
    struct Process *list[4];
    list[0] = sched_make_proc("smp-talk1", schedtalk_blob, schedtalk_blob_end);
    list[1] = sched_make_proc("smp-talk2", schedtalk_blob, schedtalk_blob_end);
    list[2] = sched_make_proc("smp-spin", schedspin_blob, schedspin_blob_end);
    list[3] = sched_make_proc("smp-boom", userdemo_blob, userdemo_blob_end);
    for (int i = 0; i < 4; i++) {
        if (!list[i]) {
            printk("smpusertest: create/load failed\n");
            for (int k = 0; k < 4; k++) if (list[k]) process_destroy(list[k]);
            return 0;
        }
    }

    printk("smpusertest: %d CPU online, 4 processes, budget 140 ticks\n", online);

    uint32_t t0 = process_timer_ticks();
    uint32_t s0 = process_switches();
    int done = process_run_batch_smp(list, 4, 140);
    uint32_t dt = process_timer_ticks() - t0;
    uint32_t sw = process_switches() - s0;

    int used = 0;
    for (int i = 0; i < SMP_MAX_CPUS; i++) {
        if (g_cpu_proc_runs[i]) used++;
    }

    printk("smpusertest: done=%d ticks=%u switches=%u cpus_used=%d\n",
           done, (unsigned)dt, (unsigned)sw, used);
    for (int i = 0; i < SMP_MAX_CPUS; i++) {
        if (g_cpu_proc_runs[i]) {
            printk("  cpu%d ran %u process(es)\n",
                   i, (unsigned)g_cpu_proc_runs[i]);
        }
    }
    printk("  talk1: state=%d exit=%d\n", list[0]->state, list[0]->exit_code);
    printk("  talk2: state=%d exit=%d\n", list[1]->state, list[1]->exit_code);
    printk("  spin : state=%d exit=%d\n", list[2]->state, list[2]->exit_code);
    printk("  boom : state=%d exit=%d\n", list[3]->state, list[3]->exit_code);

    int ok = (list[0]->state == PROC_EXITED && list[0]->exit_code == 0) &&
             (list[1]->state == PROC_EXITED && list[1]->exit_code == 0) &&
             (list[2]->state == PROC_EXITED && list[2]->exit_code == -4) &&
             (list[3]->state == PROC_FAULTED);
    if (online > 1 && used < 2) {
        ok = 0;
        printk("smpusertest: FAIL (only one CPU participated)\n");
    }

    printk("smpusertest: %s\n", ok ? "PASS" : "FAIL");

    for (int i = 0; i < 4; i++) process_destroy(list[i]);
    return ok;
}

/* ============================================================
 * 抢占式调度自测
 * ------------------------------------------------------------
 * 三个进程同时运行：
 *   spin  死循环（验证不会饿死别人）
 *   talk  分三次打印后 exit(0)（验证能拿到 CPU 时间片并正常退出）
 *   boom  打印后野指针崩溃（验证崩溃只影响自己）
 * 期望：talk 正常退出、boom 为 FAULTED、发生多次切换、spin 被时间预算终止。
 * ============================================================ */

static struct Process *sched_make_proc(const char *name,
                                       const unsigned char *blob,
                                       const unsigned char *end) {
    struct Process *p = process_create(name, 0);
    if (!p) return 0;
    uint32_t len = (uint32_t)(end - blob);
    if (!process_load_image(p, blob, len)) {
        process_destroy(p);
        return 0;
    }
    p->user_rip = USER_BASE;
    return p;
}

int process_schedtest(void) {
    if (!g_ready) {
        printk("schedtest: process subsystem not initialized\n");
        return 0;
    }

    struct Process *spin = sched_make_proc("spin", schedspin_blob,
                                           schedspin_blob_end);
    struct Process *talk = sched_make_proc("talk", schedtalk_blob,
                                           schedtalk_blob_end);
    struct Process *boom = sched_make_proc("boom", userdemo_blob,
                                           userdemo_blob_end);
    if (!spin || !talk || !boom) {
        printk("schedtest: create/load failed\n");
        if (spin) process_destroy(spin);
        if (talk) process_destroy(talk);
        if (boom) process_destroy(boom);
        return 0;
    }

    struct Process *list[3];
    list[0] = spin;
    list[1] = talk;
    list[2] = boom;

    uint32_t t0 = process_timer_ticks();
    uint32_t s0 = process_switches();

    printk("schedtest: spin + talk + boom, budget 150 ticks\n");
    printk("schedtest: (a spinning app must not starve the others)\n");

    int st = process_run_batch(list, 3, 150);

    uint32_t dt = process_timer_ticks() - t0;
    uint32_t sw = process_switches() - s0;

    printk("schedtest: returned %d, ticks=%u switches=%u\n",
           st, (unsigned int)dt, (unsigned int)sw);
    printk("  spin: state=%d exit=%d ticks=%u\n",
           spin->state, spin->exit_code, (unsigned int)spin->ticks_run);
    printk("  talk: state=%d exit=%d ticks=%u\n",
           talk->state, talk->exit_code, (unsigned int)talk->ticks_run);
    printk("  boom: state=%d exit=%d ticks=%u\n",
           boom->state, boom->exit_code, (unsigned int)boom->ticks_run);

    int ok = (talk->state == PROC_EXITED && talk->exit_code == 0) &&
             (boom->state == PROC_FAULTED) &&
             (sw > 0) && (dt > 0);

    printk("schedtest: %s\n", ok ? "PASS" : "FAIL");

    process_destroy(spin);
    process_destroy(talk);
    process_destroy(boom);
    return ok;
}

/* ============================================================
 * Ring3 常驻服务
 * ============================================================ */

/* 在服务进程的内核栈顶按 ctx 重建完整 iret 帧。服务每次被唤醒都
 * 从保存的通用寄存器继续，而不是重新从入口执行。 */
static uint64_t service_build_frame(struct Process *p) {
    uint64_t *sp = (uint64_t *)(uintptr_t)p->kernel_stack_top;
    *(--sp) = p->ctx.ss;
    *(--sp) = p->ctx.rsp;
    *(--sp) = p->ctx.rflags;
    *(--sp) = p->ctx.cs;
    *(--sp) = p->ctx.rip;
    *(--sp) = 0;
    *(--sp) = 0;
    *(--sp) = p->ctx.r15;
    *(--sp) = p->ctx.r14;
    *(--sp) = p->ctx.r13;
    *(--sp) = p->ctx.r12;
    *(--sp) = p->ctx.r11;
    *(--sp) = p->ctx.r10;
    *(--sp) = p->ctx.r9;
    *(--sp) = p->ctx.r8;
    *(--sp) = p->ctx.rbp;
    *(--sp) = p->ctx.rdi;
    *(--sp) = p->ctx.rsi;
    *(--sp) = p->ctx.rdx;
    *(--sp) = p->ctx.rcx;
    *(--sp) = p->ctx.rbx;
    *(--sp) = p->ctx.rax;
    return (uint64_t)(uintptr_t)sp;
}

static int service_zero_bss(struct Process *p, uint32_t image_size, uint32_t bss_size) {
    uint64_t start = USER_BASE + image_size;
    uint64_t end = start + bss_size;
    for (uint64_t va = start; va < end; ) {
        uint64_t page = va & ~(uint64_t)(VM_PAGE_SIZE - 1u);
        if (!vm_user_page_present(p->cr3, page)) {
            if (!process_map_page(p, page)) return 0;
        }
        uint32_t phys = vm_user_phys(p->cr3, va);
        if (!phys) return 0;
        uint32_t in_page = (uint32_t)(VM_PAGE_SIZE - (va & (VM_PAGE_SIZE - 1u)));
        uint32_t chunk = (uint32_t)(end - va);
        if (chunk > in_page) chunk = in_page;
        proc_memzero((void *)(uintptr_t)phys, chunk);
        va += chunk;
    }
    return 1;
}

/* 创建服务进程；blob 指向 SaylterServiceHeader + 平坦镜像。 */
static struct Process *service_spawn(const uint8_t *blob, uint32_t blob_size,
                                     const char *name, const char *share_root,
                                     uint32_t caps) {
    if (!blob || blob_size < sizeof(struct SaylterServiceHeader)) return 0;

    const struct SaylterServiceHeader *hdr =
        (const struct SaylterServiceHeader *)blob;
    static const uint8_t magic[8] = {
        SAYLTER_SVC_MAGIC0, SAYLTER_SVC_MAGIC1, SAYLTER_SVC_MAGIC2, SAYLTER_SVC_MAGIC3,
        SAYLTER_SVC_MAGIC4, SAYLTER_SVC_MAGIC5, SAYLTER_SVC_MAGIC6, SAYLTER_SVC_MAGIC7
    };
    for (int i = 0; i < 8; i++) {
        if (hdr->magic[i] != magic[i]) return 0;
    }
    if (hdr->version != 1) return 0;
    if (hdr->header_size != (uint32_t)sizeof(struct SaylterServiceHeader)) return 0;
    if (hdr->load_addr != (uint64_t)USER_BASE) return 0;
    if (hdr->image_size == 0 || hdr->image_size > (8u * 1024u * 1024u)) return 0;
    if (hdr->bss_size > (8u * 1024u * 1024u)) return 0;
    if (hdr->entry_offset >= hdr->image_size) return 0;
    if (sizeof(struct SaylterServiceHeader) + hdr->image_size > blob_size) return 0;

    struct Process *p = process_create(name ? name : "service", 8u * 1024u * 1024u);
    if (!p) return 0;

    p->caps = caps;
    p->fs_uid = 0;
    /* 沙箱在宿主显式调用 SYS_SERVICE_BIND 时才生效；启动阶段还要
     * 读取 etc\webdav.cfg 与 system\apps\webdav.slyz3。 */
    p->share_root[0] = '\0';
    (void)share_root;

    const uint8_t *image = blob + sizeof(struct SaylterServiceHeader);
    if (!process_load_image(p, image, hdr->image_size)) {
        process_destroy(p);
        return 0;
    }
    if (hdr->bss_size && !service_zero_bss(p, hdr->image_size, hdr->bss_size)) {
        process_destroy(p);
        return 0;
    }

    p->user_rip = USER_BASE + hdr->entry_offset;
    p->ctx.rip = p->user_rip;
    p->ctx.rsp = p->user_rsp;
    p->ctx.cs = p->user_cs;
    p->ctx.ss = p->user_ss;
    p->ctx.rflags = p->user_rflags;
    p->state = PROC_READY;
    return p;
}

int process_service_start(const uint8_t *blob, uint32_t blob_size,
                          const char *name, const char *share_root) {
    if (!g_ready) return -1;
    if (g_service) return g_service->pid;

    if (share_root) {
        proc_memzero(g_service_share, PROC_SHARE_MAX);
        int i = 0;
        while (share_root[i] && i < PROC_SHARE_MAX - 1) {
            g_service_share[i] = share_root[i];
            i++;
        }
        g_service_share[i] = '\0';
    }

    g_service = service_spawn(blob, blob_size, name, g_service_share,
                              PROC_CAP_NET | PROC_CAP_FS_SHARE | PROC_CAP_AUTH);
    if (!g_service) {
        printk("[SERVICE] cannot start %s\n", name ? name : "service");
        return -1;
    }
    g_service_wanted = 1;
    g_service_wake_ms = 0;
    g_service_restart_ms = 0;
    printk("[SERVICE] %s pid=%d running in ring3\n",
           name ? name : "service", g_service->pid);
    return g_service->pid;
}

int process_service_start_embedded(const char *name, const char *share_root) {
    uint32_t len = (uint32_t)(slyzd_blob_end - slyzd_blob);
    return process_service_start(slyzd_blob, len, name, share_root);
}

/* 进入一次 Ring3 常驻服务时间片。服务通过 YIELD/WAIT 或定时器
 * 抢占回到内核，返回后进程状态由调用方决定是否重启。 */
static void service_enter(struct CpuSched *cs, struct Process *p) {
    net_poll();

    static struct Process *svc_list[1];
    svc_list[0] = p;

    cs->list = svc_list;
    cs->count = 1;
    cs->owner = p;
    cs->deadline = 0xFFFFFFFFu;
    cs->active = 1;
    cs->queue_mode = 0;
    cs->service_mode = 1;
    cs->current = p;

    p->kernel_cr3 = proc_read_cr3();
    p->state = PROC_RUNNING;
    p->slice_left = SCHED_SLICE_TICKS;
    p->need_resched = 0;

    cpu_fpu_load(p->fpu);
    tss_set_rsp0(p->kernel_stack_top);
    cpu_set_gs_base(p->teb_va);

    uint64_t frame = service_build_frame(p);
    int status = process_enter_frame(p, frame);
    (void)status;

    cpu_set_gs_base(0);
    cs->current = 0;
    cs->active = 0;
    cs->list = 0;
    cs->count = 0;
    cs->owner = 0;
    cs->service_mode = 0;

    if (p->state == PROC_RUNNING) p->state = PROC_READY;
}

/* WebDAV 服务：原有单服务逻辑，返回 1 表示本次运行过。 */
static int service_poll_webdav(struct CpuSched *cs, uint32_t now) {
    if (g_service && (g_service->state == PROC_EXITED ||
                      g_service->state == PROC_FAULTED)) {
        printk("[SERVICE] restarting after exit state=%d code=%d\n",
               g_service->state, g_service->exit_code);
        if (g_service->net_listen_port) {
            net_tcp_unlisten_port(g_service->net_listen_port);
        }
        process_destroy(g_service);
        g_service = 0;
        g_service_restart_ms = now + 2000u;
        return 0;
    }

    if (!g_service) {
        if (now < g_service_restart_ms) return 0;
        uint32_t len = (uint32_t)(slyzd_blob_end - slyzd_blob);
        g_service = service_spawn(slyzd_blob, len, "webdavd", g_service_share,
                                  PROC_CAP_NET | PROC_CAP_FS_SHARE | PROC_CAP_AUTH);
        if (!g_service) {
            g_service_restart_ms = now + 5000u;
            return 0;
        }
        g_service_wake_ms = 0;
        printk("[SERVICE] webdavd restarted pid=%d\n", g_service->pid);
        return 0;
    }

    if (g_service->state != PROC_READY) return 0;
    if (g_service_wake_ms && (int32_t)(now - g_service_wake_ms) < 0) return 0;
    g_service_wake_ms = 0;

    service_enter(cs, g_service);
    if (g_service->state == PROC_EXITED || g_service->state == PROC_FAULTED) {
        g_service_restart_ms = g_uptime_ms + 2000u;
    }
    return 1;
}

/* 远程控制被控端：崩溃后自动重启，未到唤醒时间时把时间片让给 WebDAV。 */
static int service_poll_remote(struct CpuSched *cs, uint32_t now) {
    if (g_remote && (g_remote->state == PROC_EXITED ||
                     g_remote->state == PROC_FAULTED)) {
        /* 先摘掉监听并销毁，再进入 2 秒重启退避；避免死进程在退避
         * 窗口内继续接收新连接或占用端口。 */
        printk("[REMOTE] rcd exit state=%d code=%d, restarting\n",
               g_remote->state, g_remote->exit_code);
        if (g_remote->net_listen_port) {
            net_tcp_unlisten_port(g_remote->net_listen_port);
        }
        process_destroy(g_remote);
        g_remote = 0;
        g_remote_conn = 0;
        g_remote_restart_ms = now + 2000u;
        return 0;
    }

    if (!g_remote) {
        if (now < g_remote_restart_ms) return 0;
        uint32_t len = (uint32_t)(rcd_blob_end - rcd_blob);
        g_remote = service_spawn(rcd_blob, len, "rcd", 0,
                                 PROC_CAP_NET | PROC_CAP_REMOTE);
        if (!g_remote) {
            g_remote_restart_ms = now + 5000u;
            return 0;
        }
        g_remote_wake_ms = 0;
        printk("[REMOTE] rcd restarted pid=%d\n", g_remote->pid);
        return 0;
    }

    if (g_remote->state != PROC_READY) return 0;
    if (g_remote_wake_ms && (int32_t)(now - g_remote_wake_ms) < 0) return 0;
    g_remote_wake_ms = 0;

    service_enter(cs, g_remote);
    if (g_remote->state == PROC_EXITED || g_remote->state == PROC_FAULTED) {
        g_remote_restart_ms = g_uptime_ms + 2000u;
    }
    return 1;
}

/* 静态网站服务：崩溃后自动重启；未到唤醒时间时把时间片让给其他服务。 */
static int service_poll_site(struct CpuSched *cs, uint32_t now) {
    if (g_site && (g_site->state == PROC_EXITED ||
                   g_site->state == PROC_FAULTED)) {
        printk("[SITE] sited exit state=%d code=%d, restarting\n",
               g_site->state, g_site->exit_code);
        if (g_site->net_listen_port) {
            net_tcp_unlisten_port(g_site->net_listen_port);
        }
        if (g_site->net_listen_port2) {
            net_tcp_unlisten_port(g_site->net_listen_port2);
        }
        process_destroy(g_site);
        g_site = 0;
        g_site_restart_ms = now + 2000u;
        return 0;
    }

    if (!g_site) {
        if (now < g_site_restart_ms) return 0;
        uint32_t len = (uint32_t)(sited_blob_end - sited_blob);
        g_site = service_spawn(sited_blob, len, "sited", "srv\\www",
                               PROC_CAP_NET | PROC_CAP_FS_SHARE | PROC_CAP_SITE);
        if (!g_site) {
            g_site_restart_ms = now + 5000u;
            return 0;
        }
        g_site_wake_ms = 0;
        printk("[SITE] sited restarted pid=%d\n", g_site->pid);
        return 0;
    }

    if (g_site->state != PROC_READY) return 0;
    if (g_site_wake_ms && (int32_t)(now - g_site_wake_ms) < 0) return 0;
    g_site_wake_ms = 0;

    service_enter(cs, g_site);
    if (g_site->state == PROC_EXITED || g_site->state == PROC_FAULTED) {
        g_site_restart_ms = g_uptime_ms + 2000u;
    }
    return 1;
}

void process_service_poll(void) {
    if (smp_current_cpu() != 0) return;

    struct CpuSched *cs = cpu_sched();
    if (cs->active) return;

    uint32_t now = g_uptime_ms;

    /* 三个常驻服务轮转取时间片：远程控制需要稳定帧节奏，站点服务
     * 需要及时响应请求，WebDAV 也不能被饿死。每个服务各自独立重启。 */
    for (int k = 0; k < 3; k++) {
        int which = (g_service_cursor + k) % 3;
        int ran = 0;
        if (which == 0 && g_remote_wanted) {
            ran = service_poll_remote(cs, now);
        } else if (which == 1 && g_site_wanted) {
            ran = service_poll_site(cs, now);
        } else if (which == 2 && g_service_wanted) {
            ran = service_poll_webdav(cs, now);
        }
        if (ran) {
            g_service_cursor = (which + 1) % 3;
            return;
        }
    }
}

int process_service_running(void) {
    if (!g_service_wanted || !g_service) return 0;
    return g_service->state == PROC_READY || g_service->state == PROC_RUNNING;
}

int process_service_pid(void) {
    return g_service ? g_service->pid : -1;
}

void process_service_stop(void) {
    g_service_wanted = 0;
    if (g_service && g_service->net_listen_port) {
        net_tcp_unlisten_port(g_service->net_listen_port);
    }
    if (g_service) {
        process_destroy(g_service);
        g_service = 0;
    }
    g_service_wake_ms = 0;
    g_service_restart_ms = 0;
}

/* ============================================================
 * 远程控制被控端（rcd）Supervisor
 * ============================================================ */

int process_remote_start_embedded(uint16_t port) {
    if (!g_ready) return -1;
    if (port < RRP_MIN_PORT) port = (uint16_t)RRP_DEFAULT_PORT;
    g_remote_port = port;
    if (g_remote) return g_remote->pid;

    uint32_t len = (uint32_t)(rcd_blob_end - rcd_blob);
    g_remote = service_spawn(rcd_blob, len, "rcd", 0,
                             PROC_CAP_NET | PROC_CAP_REMOTE);
    if (!g_remote) {
        printk("[REMOTE] cannot start rcd service\n");
        return -1;
    }
    g_remote_wanted = 1;
    g_remote_wake_ms = 0;
    g_remote_restart_ms = 0;
    printk("[REMOTE] rcd pid=%d ring3 (port %u)\n",
           g_remote->pid, (unsigned)port);
    return g_remote->pid;
}

int process_remote_running(void) {
    if (!g_remote_wanted || !g_remote) return 0;
    return g_remote->state == PROC_READY || g_remote->state == PROC_RUNNING;
}

int process_remote_pid(void) {
    return g_remote ? g_remote->pid : -1;
}

void process_remote_stop(void) {
    g_remote_wanted = 0;
    kb_flush();
    if (g_remote && g_remote->net_listen_port) {
        net_tcp_unlisten_port(g_remote->net_listen_port);
    } else if (g_remote_port) {
        net_tcp_unlisten_port(g_remote_port);
    }
    if (g_remote) {
        process_destroy(g_remote);
        g_remote = 0;
    }
    g_remote_wake_ms = 0;
    g_remote_restart_ms = 0;
    g_remote_conn = 0;
}

uint32_t process_remote_kickall(void) {
    g_remote_kick_seq++;
    /* 控制端可能正按着 Shift/Ctrl/Alt；断开时复位键盘状态，
     * 避免本地输入被残留修饰键影响。 */
    kb_flush();
    return g_remote_kick_seq;
}

void process_remote_note(int connected, uint32_t sessions, uint32_t last_error) {
    g_remote_conn = connected ? 1u : 0u;
    g_remote_sessions = sessions;
    g_remote_last_error = last_error;
}

/* ============================================================
 * 静态网站服务（Pro）Supervisor
 * ============================================================ */

int process_site_start_embedded(uint16_t port) {
    if (!g_ready) return -1;
    if (port == 0) port = 80u;
    g_site_port = port;
    if (g_site) return g_site->pid;

    uint32_t len = (uint32_t)(sited_blob_end - sited_blob);
    g_site = service_spawn(sited_blob, len, "sited", "srv\\www",
                           PROC_CAP_NET | PROC_CAP_FS_SHARE | PROC_CAP_SITE);
    if (!g_site) {
        printk("[SITE] cannot start sited service\n");
        return -1;
    }
    g_site_wanted = 1;
    g_site_wake_ms = 0;
    g_site_restart_ms = 0;
    printk("[SITE] sited pid=%d ring3 (port %u)\n", g_site->pid, (unsigned)port);
    return g_site->pid;
}

int process_site_running(void) {
    if (!g_site_wanted || !g_site) return 0;
    return g_site->state == PROC_READY || g_site->state == PROC_RUNNING;
}

int process_site_pid(void) {
    return g_site ? g_site->pid : -1;
}

void process_site_stop(void) {
    g_site_wanted = 0;
    if (g_site && g_site->net_listen_port) {
        net_tcp_unlisten_port(g_site->net_listen_port);
        if (g_site->net_listen_port2) net_tcp_unlisten_port(g_site->net_listen_port2);
    } else if (g_site_port) {
        net_tcp_unlisten_port(g_site_port);
    }
    if (g_site) {
        process_destroy(g_site);
        g_site = 0;
    }
    g_site_wake_ms = 0;
    g_site_restart_ms = 0;
}

void process_service_set_program(const char *path) {
    if (!path) return;
    proc_memzero(g_service_program, (uint32_t)sizeof(g_service_program));
    int i = 0;
    while (path[i] && i < (int)sizeof(g_service_program) - 1) {
        g_service_program[i] = path[i];
        i++;
    }
    g_service_program[i] = '\0';
}

const char *process_service_program(void) {
    return g_service_program;
}



