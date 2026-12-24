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
#include "vfs.h"
#include "mem.h"
#include "blk.h"
#include "net.h"
#include "vbe.h"
#include "svc_proto.h"
#include "gui_pe.h"
#include "slyz_ring3.h"
#include "sgds.h"
#include "gpu.h"
#include "task.h"

/* 文件访问全部经过 VFS 层：句柄表按进程隔离，缓存与后端切换
 * 都由 VFS 负责。process 不再直接依赖 SlyzFS 桥接函数。 */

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
extern const unsigned char fdtest_blob[];
extern const unsigned char fdtest_blob_end[];

/* ---------- usermode.asm ---------- */
extern int  process_enter(struct Process *p);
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

/* sched.c 的 tick 主体（只做计数、超时唤醒与时间片递减，不切换
 * 上下文）。用局部 extern 而不是 include "sched.h"：本文件有同名
 * 的 static 函数 sched_pick_next，整头文件引入会与它冲突。 */
extern void sched_tick(void);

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
    int      resumable;      /* 1 = 切片模式（预算到点交还 CPU，进程保留） */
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
    return process_create_caps(name, quota, SAYLTER_CAP_FS);
}

struct Process *process_create_caps(const char *name, uint32_t quota,
                                    uint32_t caps) {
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
    for (int i = 0; i < PROC_MAX_FDS; i++) {
        p->files[i].fh = 0;
        p->files[i].flags = 0;
        p->files[i].pos = 0;
        p->files[i].size = 0;
        p->files[i].mode = 0;
        p->files[i].type = 0;
    }
    p->files_open = 0;
    p->caps = caps;
    p->port.head = 0;
    p->port.tail = 0;
    p->port.count = 0;
    p->port.open = 0;
    p->kernel_stack_top = (uint64_t)(uintptr_t)&g_kstacks[p->pid][PROC_KSTACK_SIZE];
    proc_strcpy(p->name, name ? name : "process", PROC_NAME_MAX);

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

    /* 一次性诊断：服务"跑一下就以 0 返回"时，必须知道是谁把控制权
     * 交回来的。走串口而不是屏幕：GUI/TTY 的输出会被刷屏吞掉，
     * 而串口日志是事后可检索的。只打印前 8 次。 */
    static int g_return_log;
    if (g_return_log < 8) {
        g_return_log++;
        kserial_puts("[PROC] back-to-kernel status=");
        kserial_dec32((uint32_t)status);
        kserial_puts(" caller=0x");
        kserial_hex32((uint32_t)(uintptr_t)__builtin_return_address(0));
        kserial_puts(" active=");
        kserial_dec32((uint32_t)cs->active);
        kserial_puts(" pid=");
        kserial_dec32((uint32_t)(owner ? owner->pid : -1));
        kserial_puts("\r\n");
    }

    cs->active = 0;
    cs->queue_mode = 0;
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

    /* 前 8 次打印：区分"当前进程为空"与"当前进程根本是别人"。
     * 服务自测里出现过"以 0 返回但服务层看不到退出"的形态，
     * 这两个字段能直接说明 state 落在谁身上。 */
    static int g_after_log;
    if (g_after_log < 8) {
        g_after_log++;
        kserial_puts("[PROC] after-stop status=");
        kserial_dec32((uint32_t)status);
        kserial_puts(" cur=");
        kserial_dec32((uint32_t)(p ? p->pid : -1));
        kserial_puts(" owner=");
        kserial_dec32((uint32_t)(cs->owner ? cs->owner->pid : -1));
        kserial_puts(" state=");
        kserial_dec32((uint32_t)(p ? (int)p->state : -1));
        kserial_puts(" active=");
        kserial_dec32((uint32_t)cs->active);
        kserial_puts("\r\n");
    }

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
        /* 内核 IDT 在 process_init 里把 0x20 换成 isr_sched_timer，
         * 而 sched_init 早已把 PIT 编程为 1 kHz，所以一个 tick 就是
         * 1ms。这里过去按 PIT 默认的 18.2Hz 累加 55ms，uptime 比真实
         * 时间快 55 倍：服务重启的 600ms 门槛实测只有 ~11ms，
         * svctest 的 restart gap 因此报出 31 秒的假数值；RPC 的 2s
         * 超时预算也只剩 36ms，把"服务还在初始化"误判成"服务已死"。
         * 时间基准必须与实际 tick 频率一致，否则所有超时都不可信。 */
        g_uptime_ms += 1;

        /* 恢复 task 调度器的 tick 通路。
         *
         * sched_init 把 sched_tick_entry 挂在低地址槽 0x7DB8 上，只有
         * 引导层自己装的 IRQ0 会走那条路；内核 IDT 接管 0x20 之后，
         * sched_tick 就再也没被调用过——于是 g_ticks 停摆，
         * sched_block() 记录的超时永远不会到期，被阻塞的任务永远
         * 不醒。网络等待（NTP/DNS/TCP）因此退化成"内核态忙等"，
         * 而 IRQ0 只在 ring3 抢占、不抢内核态，最终把 GUI 主循环
         * 饿死几十秒（实测进桌面后冻结 38 秒）。
         * sched_tick 只做计数、超时唤醒与时间片递减，不切换上下文
         * （切换由 sched_tick_entry 消费 g_need_resched 完成），
         * 在这里调用不会与进程调度器的现场帧发生冲突。 */
        sched_tick();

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
        if (cs->resumable) {
            /* 切片模式：预算到点只是把 CPU 交还内核，进程上下文已经
             * 保存在 p->ctx 里，下一轮 poll 再继续跑，状态不能改成
             * EXITED——服务是常驻的。 */
            if (p->state == PROC_RUNNING) p->state = PROC_READY;
            sched_return_to_kernel(cs, PROC_RUN_SLICE_OUT);
        }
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
    cs->resumable = 0;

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

    /* iretq 帧诊断：进程"零指令返回 0"时，必须确认这四件事——
     * cs 是否 DPL=3、rsp 是否落在用户窗口、rflags 是否开着 IF、
     * rip 是否是预期入口。任一不合法都会让 iretq 立刻弹回内核，
     * 表现就是"什么都没执行但 resume 返回了"。每处只打印前 5 次。 */
    static int g_enter_log;
    int log_enter = (g_enter_log < 5);
    if (log_enter) {
        kserial_puts("[PROC] enter pid=");
        kserial_dec32((uint32_t)first->pid);
        kserial_puts(" rip=0x");
        kserial_hex32((uint32_t)(first->user_rip >> 32));
        kserial_hex32((uint32_t)first->user_rip);
        kserial_puts(" cs=");
        kserial_hex32((uint32_t)first->user_cs);
        kserial_puts(" ss=");
        kserial_hex32((uint32_t)first->user_ss);
        kserial_puts(" rsp=0x");
        kserial_hex32((uint32_t)(first->user_rsp >> 32));
        kserial_hex32((uint32_t)first->user_rsp);
        kserial_puts(" rfl=");
        kserial_hex32((uint32_t)first->user_rflags);
        kserial_puts("\r\n");
    }

    int status = process_enter(first);

    if (log_enter) {
        g_enter_log++;
        kserial_puts("[PROC] enter returned pid=");
        kserial_dec32((uint32_t)first->pid);
        kserial_puts(" status=");
        kserial_dec32((uint32_t)status);
        kserial_puts(" state=");
        kserial_dec32((uint32_t)(int)first->state);
        kserial_puts("\r\n");
    }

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

/* 切片式运行：把一组常驻进程各跑一个时间片后交还 CPU。
 *
 * 与 process_run_batch 的区别只在"预算到点"的处理：这里保留进程
 * 与它们的用户上下文（定时器已经把上下文存进 ctx），下一轮继续，
 * 所以服务可以长期驻留。退出、崩溃仍然按各自状态落盘，由服务层
 * 回收并决定是否重启。 */
int process_run_batch_resume(struct Process **list, int count, uint32_t max_ticks) {
    if (!g_ready || !list || count <= 0) return -1;
    if (count > PROC_MAX) count = PROC_MAX;

    struct Process *first = 0;
    int live = 0;
    for (int i = 0; i < count; i++) {
        struct Process *p = list[i];
        if (!p) continue;
        if (p->state != PROC_READY && p->state != PROC_RUNNING) continue;
        p->slice_left = SCHED_SLICE_TICKS;
        p->need_resched = 0;
        p->ticks_run = 0;
        if (!first) first = p;
    }
    if (!first) return -1;

    /* 只保留可运行项，避免调度器在死进程上打转。 */
    for (int i = 0; i < count; i++) {
        if (list[i] && (list[i]->state == PROC_READY ||
                        list[i]->state == PROC_RUNNING)) {
            list[live++] = list[i];
        }
    }
    if (live == 0) return -1;

    struct CpuSched *cs = cpu_sched();
    cs->list = list;
    cs->count = live;
    cs->owner = first;
    cs->deadline = g_timer_ticks + (max_ticks ? max_ticks : 1u);
    cs->active = 1;
    cs->queue_mode = 0;
    cs->resumable = 1;

    first->kernel_cr3 = proc_read_cr3();
    cs->current = first;
    first->state = PROC_RUNNING;
    cpu_fpu_load(first->fpu);
    tss_set_rsp0(first->kernel_stack_top);
    cpu_set_gs_base(first->teb_va);

    /* iretq 帧诊断：进程"零指令返回 0"时，必须确认这四件事——
     * cs 是否 DPL=3、rsp 是否落在用户窗口、rflags 是否开着 IF、
     * rip 是否是预期入口。任一不合法都会让 iretq 立刻弹回内核，
     * 表现就是"什么都没执行但 resume 返回了"。每处只打印前 5 次。 */
    static int g_enter_log;
    int log_enter = (g_enter_log < 5);
    if (log_enter) {
        kserial_puts("[PROC] enter pid=");
        kserial_dec32((uint32_t)first->pid);
        kserial_puts(" rip=0x");
        kserial_hex32((uint32_t)(first->user_rip >> 32));
        kserial_hex32((uint32_t)first->user_rip);
        kserial_puts(" cs=");
        kserial_hex32((uint32_t)first->user_cs);
        kserial_puts(" ss=");
        kserial_hex32((uint32_t)first->user_ss);
        kserial_puts(" rsp=0x");
        kserial_hex32((uint32_t)(first->user_rsp >> 32));
        kserial_hex32((uint32_t)first->user_rsp);
        kserial_puts(" rfl=");
        kserial_hex32((uint32_t)first->user_rflags);
        kserial_puts("\r\n");
    }

    int status = process_enter(first);

    if (log_enter) {
        g_enter_log++;
        kserial_puts("[PROC] enter returned pid=");
        kserial_dec32((uint32_t)first->pid);
        kserial_puts(" status=");
        kserial_dec32((uint32_t)status);
        kserial_puts(" state=");
        kserial_dec32((uint32_t)(int)first->state);
        kserial_puts("\r\n");
    }

    cpu_set_gs_base(0);
    cs->current = 0;
    cs->active = 0;
    cs->list = 0;
    cs->count = 0;
    cs->owner = 0;
    cs->resumable = 0;

    if (first->state == PROC_RUNNING) {
        first->state = PROC_READY;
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

    /* 进程退出：把它打开的每个文件句柄还给 VFS（再由 VFS 归还后端）。
     * 这里必须无条件遍历整张表，不能依赖 files_open 计数——
     * 计数器只用于统计，句柄的真实状态以 fh 指针为准。 */
    for (int i = 0; i < PROC_MAX_FDS; i++) {
        if (p->files[i].fh) {
            vfs_close(p->files[i].fh);
        }
        p->files[i].fh = 0;
        p->files[i].flags = 0;
        p->files[i].pos = 0;
        p->files[i].size = 0;
        p->files[i].mode = 0;
        p->files[i].type = 0;
    }
    p->files_open = 0;

    /* 邮箱随进程一起回收：清空队列并把端口标记为关闭，这样别的进程
     * 再向这个 pid 发消息会拿到 ENOENT，而不是投进一个死邮箱。 */
    p->port.head = 0;
    p->port.tail = 0;
    p->port.count = 0;
    p->port.open = 0;
    for (int i = 0; i < PROC_MSG_DEPTH; i++) {
        p->port.msgs[i].from = 0;
        p->port.msgs[i].len = 0;
        for (int k = 0; k < PROC_MSG_BYTES; k++) p->port.msgs[i].data[k] = 0;
    }

    /* 能力位归零：槽位被复用时必须从最小权限重新授予。 */
    p->caps = 0;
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

static int user_range_ok(struct Process *p, uint64_t va, uint64_t len) {
    if (!p || !p->cr3) return 0;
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

static uint64_t sys_write(struct Process *p, uint64_t va, uint64_t len) {
    if (!user_range_ok(p, va, len)) {
        return (uint64_t)-1;
    }
    const char *s = (const char *)(uintptr_t)va;
    /* 串口镜像由 tty_putchar 统一负责：镜像开着的时候再直接写一遍
     * COM1，串口日志里每个字符都会出现两次（程序输出"双打"）。
     * 只在镜像被 `serial off` 关掉时补一条直写通道，保证自动化脚本
     * 仍然能从串口日志里读到程序输出。 */
    if (!tty_serial_mirror()) {
        for (uint64_t i = 0; i < len; i++) {
            kserial_putchar(s[i]);
        }
    }
    /* 一次 SYS_WRITE 只做一次屏幕回写，避免逐字符 swap 拖慢大段输出。 */
    tty_begin_batch();
    tty_write(s, (int)len);
    tty_end_batch();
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

/* ============================================================
 * 每进程文件句柄表（Track 01）
 * ------------------------------------------------------------
 * 句柄号是进程私有命名空间：两个进程打开同一个文件都得到 0，
 * 但各自持有独立的 VFS 文件对象与独立读写偏移。任何进程都无法
 * 用"别人的句柄号"访问文件，因此不存在跨进程句柄越权。
 *
 * 文件访问统一走 VFS 层（src/kernel/vfs.c）：路径校验、页缓存、
 * 后端切换都在那里。等 SlyzFS 搬到 ring3 服务进程后，只换 VFS
 * 后端，这一层与 syscall 语义都不用动。
 * ============================================================ */

/* 取路径最后一段（不含盘符与目录）。 */
static void proc_path_basename(const char *path, char *out, int cap) {
    int start = 0;
    int n = 0;

    for (int i = 0; path[i]; i++) {
        if (path[i] == '\\' || path[i] == '/') start = i + 1;
    }
    if (cap <= 0) return;
    while (path[start + n] && n < cap - 1) {
        out[n] = path[start + n];
        n++;
    }
    out[n] = '\0';
}

static int proc_file_slot(struct Process *p) {
    for (int i = 0; i < PROC_MAX_FDS; i++) {
        if (!p->files[i].fh) return i;
    }
    return -1;
}

/* 打开文件，返回进程内句柄号或负错误码。自测直接调用它，
 * 不经过 int 0x80，因此不需要伪造用户态上下文。 */
static int proc_file_open(struct Process *p, const char *path, int mode) {
    if (!p) return SAYLTER_EINVAL;
    if (!(p->caps & SAYLTER_CAP_FS)) return SAYLTER_EPERM;
    if (mode != (int)SAYLTER_O_RDONLY && mode != (int)SAYLTER_O_WRONLY) {
        return SAYLTER_EINVAL;
    }
    if (!vfs_path_ok(path)) return SAYLTER_EINVAL;

    int slot = proc_file_slot(p);
    if (slot < 0) return SAYLTER_ENOSPC;

    void *fh = vfs_open(path, mode == 0 ? "r" : "w");
    if (!fh) return SAYLTER_ENOENT;

    struct ProcFile *pf = &p->files[slot];
    pf->fh = fh;
    pf->flags = (mode == 0) ? PROC_FD_READ : PROC_FD_WRITE;
    pf->pos = 0;
    pf->size = 0;
    pf->mode = 0;
    pf->type = SAYLTER_TYPE_FILE;
    proc_path_basename(path, pf->name, (int)sizeof(pf->name));

    struct VfsStat st;
    if (vfs_stat(path, &st)) {
        pf->size = st.size;
        pf->mode = st.mode;
        pf->type = st.type ? st.type : SAYLTER_TYPE_FILE;
    }

    p->files_open++;
    return slot;
}

static int proc_file_read(struct Process *p, int fd, uint8_t *buf, int len) {
    if (!p || fd < 0 || fd >= PROC_MAX_FDS || len <= 0) return SAYLTER_EBADF;
    if (!(p->caps & SAYLTER_CAP_FS)) return SAYLTER_EPERM;

    struct ProcFile *pf = &p->files[fd];
    if (!pf->fh) return SAYLTER_EBADF;
    if (!(pf->flags & PROC_FD_READ)) return SAYLTER_EACCES;

    int n = vfs_read(pf->fh, buf, len);
    if (n < 0) return SAYLTER_EIO;
    pf->pos += (uint32_t)n;
    return n;
}

static int proc_file_write(struct Process *p, int fd, const uint8_t *buf, int len) {
    if (!p || fd < 0 || fd >= PROC_MAX_FDS || len <= 0) return SAYLTER_EBADF;
    if (!(p->caps & SAYLTER_CAP_FS)) return SAYLTER_EPERM;

    struct ProcFile *pf = &p->files[fd];
    if (!pf->fh) return SAYLTER_EBADF;
    if (!(pf->flags & PROC_FD_WRITE)) return SAYLTER_EACCES;

    int n = vfs_write(pf->fh, buf, len);
    if (n < 0) return SAYLTER_EIO;
    pf->pos += (uint32_t)n;
    if (pf->pos > pf->size) pf->size = pf->pos;
    return n;
}

static int proc_file_close(struct Process *p, int fd) {
    if (!p || fd < 0 || fd >= PROC_MAX_FDS) return SAYLTER_EBADF;
    if (!(p->caps & SAYLTER_CAP_FS)) return SAYLTER_EPERM;

    struct ProcFile *pf = &p->files[fd];
    if (!pf->fh) return SAYLTER_EBADF;

    vfs_close(pf->fh);
    pf->fh = 0;
    pf->flags = 0;
    pf->pos = 0;
    pf->size = 0;
    pf->mode = 0;
    pf->type = 0;
    pf->name[0] = '\0';
    if (p->files_open > 0) p->files_open--;
    return 0;
}

static int proc_file_stat(struct Process *p, int fd, struct SaylterFileStat *out) {
    int i;

    if (!p || !out || fd < 0 || fd >= PROC_MAX_FDS) return SAYLTER_EBADF;
    if (!(p->caps & SAYLTER_CAP_FS)) return SAYLTER_EPERM;

    struct ProcFile *pf = &p->files[fd];
    if (!pf->fh) return SAYLTER_EBADF;

    out->size = pf->size;
    out->mode = pf->mode;
    out->type = pf->type;
    out->mtime = 0;
    for (i = 0; i < (int)sizeof(out->name) - 1 && pf->name[i]; i++) {
        out->name[i] = pf->name[i];
    }
    out->name[i] = '\0';
    return 0;
}

static int proc_file_seek(struct Process *p, int fd, uint32_t offset) {
    if (!p || fd < 0 || fd >= PROC_MAX_FDS) return SAYLTER_EBADF;
    if (!(p->caps & SAYLTER_CAP_FS)) return SAYLTER_EPERM;

    struct ProcFile *pf = &p->files[fd];
    if (!pf->fh) return SAYLTER_EBADF;
    if (!(pf->flags & PROC_FD_READ)) return SAYLTER_EACCES;

    if (vfs_seek(pf->fh, offset) < 0) return SAYLTER_EIO;
    pf->pos = offset;
    return (int)offset;
}

/* 从用户态读一段数据到内核缓冲。返回 0 = 成功。 */
static int user_read_buf(struct Process *p, uint64_t va, char *dst, int len) {
    if (!p || len < 0) return -1;
    if (!user_range_ok(p, va, (uint64_t)len)) return -1;
    for (int i = 0; i < len; i++) {
        uint32_t phys = vm_user_phys(p->cr3, va + (uint64_t)i);
        if (!phys) return -1;
        dst[i] = *(const char *)(uintptr_t)phys;
    }
    return 0;
}

/* SYS_READ：分块搬运，单次最多 8MB，避免用户态传一个巨大长度
 * 让内核长时间占住 CPU。 */
static uint64_t sys_read_file(struct Process *p, uint64_t fd, uint64_t va,
                              uint64_t len) {
    uint8_t chunk[512];
    uint64_t done = 0;
    int err = 0;

    if (!p) return (uint64_t)(int64_t)SAYLTER_EINVAL;
    if (len > (8u * 1024u * 1024u)) return (uint64_t)(int64_t)SAYLTER_EINVAL;

    while (done < len) {
        uint64_t want = len - done;
        if (want > sizeof(chunk)) want = sizeof(chunk);

        int n = proc_file_read(p, (int)fd, chunk, (int)want);
        if (n < 0) { err = n; break; }
        if (n == 0) break;

        if (user_write_buf(p, va + done, (const char *)chunk, n) != 0) {
            err = SAYLTER_EINVAL;
            break;
        }
        done += (uint64_t)n;
        if ((uint64_t)n < want) break;
    }

    if (err && done == 0) return (uint64_t)(int64_t)err;
    return done;
}

static uint64_t sys_write_file(struct Process *p, uint64_t fd, uint64_t va,
                               uint64_t len) {
    uint8_t chunk[512];
    uint64_t done = 0;
    int err = 0;

    if (!p) return (uint64_t)(int64_t)SAYLTER_EINVAL;
    if (len > (8u * 1024u * 1024u)) return (uint64_t)(int64_t)SAYLTER_EINVAL;

    while (done < len) {
        uint64_t want = len - done;
        if (want > sizeof(chunk)) want = sizeof(chunk);

        if (user_read_buf(p, va + done, (char *)chunk, (int)want) != 0) {
            err = SAYLTER_EINVAL;
            break;
        }

        int n = proc_file_write(p, (int)fd, chunk, (int)want);
        if (n < 0) { err = n; break; }

        done += (uint64_t)n;
        if ((uint64_t)n < want) break;
    }

    if (err && done == 0) return (uint64_t)(int64_t)err;
    return done;
}

/* ============================================================
 * 进程邮箱（Track 01：Ring3 服务化的地基）
 * ------------------------------------------------------------
 * 服务化之后，文件系统/网络服务是独立的 ring3 进程，客户端不能
 * 共享指针，只能由内核中转消息。因此这里刻意做成：
 *
 *   - 消息定长（PROC_MSG_BYTES），拷贝入队，不传递任何用户指针；
 *   - 队列深度固定（PROC_MSG_DEPTH），不动态分配，不会在中断
 *     上下文里触发内存分配；
 *   - 满则 ENOSPC、空则返回 0，由发送方自己退避重试，内核不阻塞。
 *
 * 端口号就是 pid：进程被 process_destroy 回收时邮箱一并清空，
 * 所以不存在"pid 复用后收到上个进程的残留消息"。
 * ============================================================ */

static struct Process *proc_by_pid(uint32_t pid) {
    for (int i = 0; i < PROC_MAX; i++) {
        if (g_procs[i].state != PROC_FREE && (uint32_t)g_procs[i].pid == pid) {
            return &g_procs[i];
        }
    }
    return 0;
}

/* 内核邮箱：服务把回复发给 SVC_KERNEL_PORT，内核 RPC 在这里取。
 * 深度比进程邮箱大一倍：一次 dir 列举可能同时有多个服务的回复
 * 在途，队列太浅会让服务端的 SEND 拿到 ENOSPC 而丢回复。 */
#define KPORT_DEPTH 8

static struct ProcMsg g_kport_msgs[KPORT_DEPTH];
static uint32_t g_kport_head;
static uint32_t g_kport_tail;
static uint32_t g_kport_count;

static void kport_reset(void) {
    g_kport_head = 0;
    g_kport_tail = 0;
    g_kport_count = 0;
}

static int kport_push(uint32_t from_pid, const uint8_t *data, uint32_t len) {
    if (g_kport_count >= KPORT_DEPTH) return SAYLTER_ENOSPC;

    struct ProcMsg *m = &g_kport_msgs[g_kport_tail];
    m->from = from_pid;
    m->len = len;
    for (uint32_t i = 0; i < PROC_MSG_BYTES; i++) {
        m->data[i] = (i < len) ? data[i] : 0;
    }
    g_kport_tail = (g_kport_tail + 1u) % (uint32_t)KPORT_DEPTH;
    g_kport_count++;
    return 0;
}

/* 取一条回复；0 = 队列空。from_pid_out 可选。 */
static int kport_pop(uint8_t *out, uint32_t cap, uint32_t *len_out,
                     uint32_t *from_pid_out) {
    if (g_kport_count == 0) return 0;

    struct ProcMsg *m = &g_kport_msgs[g_kport_head];
    uint32_t n = m->len;
    if (n > cap) n = cap;
    for (uint32_t i = 0; i < n; i++) out[i] = m->data[i];
    if (len_out) *len_out = n;
    if (from_pid_out) *from_pid_out = m->from;
    g_kport_head = (g_kport_head + 1u) % (uint32_t)KPORT_DEPTH;
    g_kport_count--;
    return 1;
}

static int proc_port_open(struct Process *p) {
    if (!p) return SAYLTER_EINVAL;
    p->port.head = 0;
    p->port.tail = 0;
    p->port.count = 0;
    p->port.open = 1;
    return p->pid;
}

static int proc_port_send(struct Process *from, uint32_t to_pid,
                          const uint8_t *data, uint32_t len) {
    if (!data) return SAYLTER_EINVAL;
    if (len == 0 || len > PROC_MSG_BYTES) return SAYLTER_EINVAL;

    /* 目标为内核保留端口时进入内核邮箱，其余按 pid 找进程端口。
     * from == 0 表示内核自己发起（RPC 请求），发送者记为保留端口，
     * 服务回复时按原地址送回。 */
    uint32_t from_pid = from ? (uint32_t)from->pid : (uint32_t)SVC_KERNEL_PORT;

    if (to_pid == (uint32_t)SVC_KERNEL_PORT) {
        return kport_push(from_pid, data, len);
    }

    struct Process *to = proc_by_pid(to_pid);
    if (!to || !to->port.open) return SAYLTER_ENOENT;
    if (to->port.count >= PROC_MSG_DEPTH) return SAYLTER_ENOSPC;

    struct ProcMsg *m = &to->port.msgs[to->port.tail];
    m->from = from_pid;
    m->len = len;
    /* 整块清零再拷有效长度：接收方会拷出定长结构，不清零就等于把
     * 上一条消息的残留字节泄漏给下一个接收者。 */
    for (uint32_t i = 0; i < PROC_MSG_BYTES; i++) {
        m->data[i] = (i < len) ? data[i] : 0;
    }
    to->port.tail = (to->port.tail + 1u) % (uint32_t)PROC_MSG_DEPTH;
    to->port.count++;
    return 0;
}

static int proc_port_recv(struct Process *p, struct SaylterMsg *out, uint32_t cap) {
    if (!p || !out) return SAYLTER_EINVAL;
    if (cap < (uint32_t)sizeof(struct SaylterMsg)) return SAYLTER_EINVAL;
    if (!p->port.open) return SAYLTER_EPERM;
    if (p->port.count == 0) return 0;

    struct ProcMsg *m = &p->port.msgs[p->port.head];
    out->from = m->from;
    out->len = m->len;
    for (uint32_t i = 0; i < SAYLTER_MSG_BYTES; i++) out->data[i] = m->data[i];
    p->port.head = (p->port.head + 1u) % (uint32_t)PROC_MSG_DEPTH;
    p->port.count--;
    return 1;
}

/* ============================================================
 * 块设备直通（Track 01：文件系统服务化的硬件原语）
 * ------------------------------------------------------------
 * 文件系统服务要在 ring3 实现，就必须能拿到原始扇区。这里把
 * blk_read_multi / blk_write_multi 直接暴露给持有 CAP_BLK 的进程：
 *
 *   - 能力位是唯一门槛，普通程序即使知道 lba 也拿不到 EPERM 以外的东西；
 *   - 单次上限 SAYLTER_BLK_MAX_SECTORS（32KB），由服务自己分块，
 *     内核不会因为一次调用长时间占住 CPU；
 *   - lba 范围按设备真实容量校验，越界在进入驱动前就被拒绝；
 *   - 缓冲区先落在内核堆再与用户地址互拷，驱动永远看不到用户指针。
 * ============================================================ */

static uint64_t sys_blk_io(struct Process *p, uint64_t lba, uint64_t va,
                           uint64_t count, int is_write) {
    if (!p) return (uint64_t)(int64_t)SAYLTER_EINVAL;
    if (!(p->caps & SAYLTER_CAP_BLK)) return (uint64_t)(int64_t)SAYLTER_EPERM;
    if (count == 0 || count > (uint64_t)SAYLTER_BLK_MAX_SECTORS) {
        return (uint64_t)(int64_t)SAYLTER_EINVAL;
    }
    if (!blk_present()) return (uint64_t)(int64_t)SAYLTER_EIO;

    uint64_t total = (uint64_t)blk_total_sectors();
    if (lba >= total || lba + count > total) {
        return (uint64_t)(int64_t)SAYLTER_EINVAL;
    }

    uint32_t bytes = (uint32_t)count * SAYLTER_BLK_SECTOR;
    uint8_t *buf = (uint8_t *)kmalloc_tag(bytes, "proc-blk");
    if (!buf) return (uint64_t)(int64_t)SAYLTER_ENOSPC;

    int err = 0;
    if (is_write) {
        if (user_read_buf(p, va, (char *)buf, (int)bytes) != 0) {
            err = SAYLTER_EINVAL;
        } else if (!blk_write_multi((uint32_t)lba, (uint32_t)count, buf)) {
            err = SAYLTER_EIO;
        }
    } else {
        if (!blk_read_multi((uint32_t)lba, (uint32_t)count, buf)) {
            err = SAYLTER_EIO;
        } else if (user_write_buf(p, va, (const char *)buf, (int)bytes) != 0) {
            err = SAYLTER_EINVAL;
        }
    }

    kfree(buf);
    if (err) return (uint64_t)(int64_t)err;
    return count;
}

static uint64_t sys_blk_info(struct Process *p, uint64_t va) {
    struct SaylterBlkInfo info;

    if (!p) return (uint64_t)(int64_t)SAYLTER_EINVAL;
    if (!(p->caps & SAYLTER_CAP_BLK)) return (uint64_t)(int64_t)SAYLTER_EPERM;
    if (!user_range_ok(p, va, (uint64_t)sizeof(info))) {
        return (uint64_t)(int64_t)SAYLTER_EINVAL;
    }

    info.sectors = (uint64_t)blk_total_sectors();
    info.sector_size = SAYLTER_BLK_SECTOR;
    info.read_only = 0;
    info.max_sectors = SAYLTER_BLK_MAX_SECTORS;
    info.present = blk_present() ? 1u : 0u;

    if (user_write_buf(p, va, (const char *)&info, (int)sizeof(info)) != 0) {
        return (uint64_t)(int64_t)SAYLTER_EINVAL;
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

            /* 切片模式（常驻服务）：服务主动让出时直接交还内核。
             *
             * 这里**不能**改成"切到同批下一个进程"：切入是 process_enter
             * 的调用帧，切出是中断帧，两套布局不同，在 syscall 上下文里
             * 混用会把内核栈切错，实测表现为 svctest 之后内核 #GP。
             * 让每个服务都轮到的责任交给调用方（process_service_poll
             * 每轮把不同服务排到队首）。 */
            if (cs->resumable) {
                p->need_resched = 0;
                p->state = PROC_READY;
                sched_return_to_kernel(cs, 0);
            }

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

    case SYS_SBRK: {
        /* 用户堆增长：只允许在 USER_HEAP_BASE..USER_HEAP_LIMIT 之间
         * 正向扩展；每页来自帧池并按进程配额计费。 */
        uint64_t delta = f->rdi;
        if (!p || delta == 0 || delta > (uint64_t)USER_HEAP_LIMIT) {
            f->rax = (uint64_t)-1;
            break;
        }
        uint64_t old = p->heap_brk;
        if (old < USER_HEAP_BASE || old > USER_HEAP_LIMIT) old = USER_HEAP_BASE;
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

    case SYS_OPEN: {
        char path[128];
        if (!p || user_copy_str(p, f->rdi, path, (int)sizeof(path)) < 0) {
            f->rax = (uint64_t)(int64_t)SAYLTER_EINVAL;
            break;
        }
        f->rax = (uint64_t)(int64_t)proc_file_open(p, path, (int)f->rsi);
        break;
    }

    case SYS_READ:
        f->rax = sys_read_file(p, f->rdi, f->rsi, f->rdx);
        break;

    case SYS_WRITEFILE:
        f->rax = sys_write_file(p, f->rdi, f->rsi, f->rdx);
        break;

    case SYS_CLOSE:
        f->rax = (uint64_t)(int64_t)proc_file_close(p, (int)f->rdi);
        break;

    case SYS_FSTAT: {
        struct SaylterFileStat st;
        int r = proc_file_stat(p, (int)f->rdi, &st);
        if (r < 0) {
            f->rax = (uint64_t)(int64_t)r;
            break;
        }
        if (user_write_buf(p, f->rsi, (const char *)&st, (int)sizeof(st)) != 0) {
            f->rax = (uint64_t)(int64_t)SAYLTER_EINVAL;
            break;
        }
        f->rax = 0;
        break;
    }

    case SYS_READDIR: {
        char path[128];
        uint64_t cap = f->rdx;
        int listed;
        int written = 0;

        if (!p) {
            f->rax = (uint64_t)(int64_t)SAYLTER_EINVAL;
            break;
        }
        if (!(p->caps & SAYLTER_CAP_FS)) {
            f->rax = (uint64_t)(int64_t)SAYLTER_EPERM;
            break;
        }
        if (user_copy_str(p, f->rdi, path, (int)sizeof(path)) < 0) {
            f->rax = (uint64_t)(int64_t)SAYLTER_EINVAL;
            break;
        }
        if (!vfs_path_ok(path)) {
            f->rax = (uint64_t)(int64_t)SAYLTER_EINVAL;
            break;
        }
        if (cap == 0) {
            f->rax = 0;
            break;
        }
        if (cap > 32u) cap = 32u;

        struct VfsDirEntry *ents =
            (struct VfsDirEntry *)kmalloc_tag((uint32_t)(sizeof(struct VfsDirEntry) * cap),
                                              "proc-dir");
        if (!ents) {
            f->rax = (uint64_t)(int64_t)SAYLTER_ENOSPC;
            break;
        }

        listed = vfs_list(path, ents, (int)cap);
        if (listed < 0) {
            kfree(ents);
            f->rax = (uint64_t)(int64_t)SAYLTER_EIO;
            break;
        }

        for (int i = 0; i < listed && (uint64_t)i < cap; i++) {
            if (user_write_buf(p, f->rsi + (uint64_t)i * sizeof(ents[i]),
                               (const char *)&ents[i], (int)sizeof(ents[i])) != 0) {
                break;
            }
            written++;
        }

        kfree(ents);
        f->rax = (uint64_t)written;
        break;
    }

    case SYS_SEEK:
        f->rax = (uint64_t)(int64_t)proc_file_seek(p, (int)f->rdi, (uint32_t)f->rsi);
        break;

    case SYS_PORT_OPEN:
        f->rax = (uint64_t)(int64_t)proc_port_open(p);
        break;

    case SYS_PORT_SEND: {
        char msg[PROC_MSG_BYTES];

        if (!p) {
            f->rax = (uint64_t)(int64_t)SAYLTER_EINVAL;
            break;
        }
        if (f->rdx == 0 || f->rdx > (uint64_t)PROC_MSG_BYTES) {
            f->rax = (uint64_t)(int64_t)SAYLTER_EINVAL;
            break;
        }
        if (user_read_buf(p, f->rsi, msg, (int)f->rdx) != 0) {
            f->rax = (uint64_t)(int64_t)SAYLTER_EINVAL;
            break;
        }
        f->rax = (uint64_t)(int64_t)proc_port_send(p, (uint32_t)f->rdi,
                                                   (const uint8_t *)msg,
                                                   (uint32_t)f->rdx);
        break;
    }

    case SYS_PORT_RECV: {
        struct SaylterMsg msg;

        if (!p) {
            f->rax = (uint64_t)(int64_t)SAYLTER_EINVAL;
            break;
        }
        /* 先验证用户缓冲可写，再出队：否则消息会在出队后写回失败，
         * 接收方既拿不到内容也丢掉了这条消息。 */
        if (f->rsi < (uint64_t)sizeof(struct SaylterMsg) ||
            !user_range_ok(p, f->rdi, (uint64_t)sizeof(struct SaylterMsg))) {
            f->rax = (uint64_t)(int64_t)SAYLTER_EINVAL;
            break;
        }
        int r = proc_port_recv(p, &msg, (uint32_t)f->rsi);
        if (r <= 0) {
            f->rax = (uint64_t)(int64_t)r;
            break;
        }
        if (user_write_buf(p, f->rdi, (const char *)&msg, (int)sizeof(msg)) != 0) {
            f->rax = (uint64_t)(int64_t)SAYLTER_EINVAL;
            break;
        }
        f->rax = 1;
        break;
    }

    case SYS_CAP_GET:
        f->rax = p ? (uint64_t)p->caps : 0;
        break;

    case SYS_BLK_READ:
        f->rax = sys_blk_io(p, f->rdi, f->rsi, f->rdx, 0);
        break;

    case SYS_BLK_WRITE:
        f->rax = sys_blk_io(p, f->rdi, f->rsi, f->rdx, 1);
        break;

    case SYS_BLK_INFO:
        f->rax = sys_blk_info(p, f->rdi);
        break;

    case SYS_BLK_FLUSH:
        if (!p) {
            f->rax = (uint64_t)(int64_t)SAYLTER_EINVAL;
            break;
        }
        if (!(p->caps & SAYLTER_CAP_BLK)) {
            f->rax = (uint64_t)(int64_t)SAYLTER_EPERM;
            break;
        }
        f->rax = blk_flush() ? 0u : (uint64_t)(int64_t)SAYLTER_EIO;
        break;

    case SYS_NET_INFO: {
        struct SaylterNetInfo ni;
        struct NetInfo *info;

        if (!p) {
            f->rax = (uint64_t)(int64_t)SAYLTER_EINVAL;
            break;
        }
        if (!(p->caps & SAYLTER_CAP_NET)) {
            f->rax = (uint64_t)(int64_t)SAYLTER_EPERM;
            break;
        }
        if (!user_range_ok(p, f->rdi, (uint64_t)sizeof(ni))) {
            f->rax = (uint64_t)(int64_t)SAYLTER_EINVAL;
            break;
        }

        info = net_info();
        for (uint32_t i = 0; i < sizeof(ni); i++) ((uint8_t *)&ni)[i] = 0;
        ni.ip = info->ip;
        ni.netmask = info->netmask;
        ni.gateway = info->gateway;
        ni.dns = info->dns;
        ni.mtu = 1500u;
        for (int i = 0; i < 6; i++) ni.mac[i] = info->mac[i];
        ni.present = info->present ? 1u : 0u;
        ni.link_up = info->link_up ? 1u : 0u;

        if (user_write_buf(p, f->rdi, (const char *)&ni, (int)sizeof(ni)) != 0) {
            f->rax = (uint64_t)(int64_t)SAYLTER_EINVAL;
            break;
        }
        f->rax = 0;
        break;
    }

    case SYS_NET_RECV: {
        uint8_t frame[SAYLTER_NET_FRAME_MAX];

        if (!p) {
            f->rax = (uint64_t)(int64_t)SAYLTER_EINVAL;
            break;
        }
        if (!(p->caps & SAYLTER_CAP_NET)) {
            f->rax = (uint64_t)(int64_t)SAYLTER_EPERM;
            break;
        }
        if (f->rsi == 0 || f->rsi > (uint64_t)SAYLTER_NET_FRAME_MAX) {
            f->rax = (uint64_t)(int64_t)SAYLTER_EINVAL;
            break;
        }

        /* 服务取帧之前必须先驱动网卡：内核不注册网络中断，
         * 帧只有 net_poll 之后才会从 RX 环进入分发队列。 */
        net_poll();
        int n = net_offload_recv(frame, (int)f->rsi);
        if (n <= 0) {
            f->rax = 0;
            break;
        }
        if (user_write_buf(p, f->rdi, (const char *)frame, n) != 0) {
            f->rax = (uint64_t)(int64_t)SAYLTER_EINVAL;
            break;
        }
        f->rax = (uint64_t)n;
        break;
    }

    case SYS_NET_SEND: {
        uint8_t frame[SAYLTER_NET_FRAME_MAX];

        if (!p) {
            f->rax = (uint64_t)(int64_t)SAYLTER_EINVAL;
            break;
        }
        if (!(p->caps & SAYLTER_CAP_NET)) {
            f->rax = (uint64_t)(int64_t)SAYLTER_EPERM;
            break;
        }
        if (f->rsi == 0 || f->rsi > (uint64_t)SAYLTER_NET_FRAME_MAX) {
            f->rax = (uint64_t)(int64_t)SAYLTER_EINVAL;
            break;
        }
        if (user_read_buf(p, f->rdi, (char *)frame, (int)f->rsi) != 0) {
            f->rax = (uint64_t)(int64_t)SAYLTER_EINVAL;
            break;
        }
        int n = net_offload_send(frame, (int)f->rsi);
        f->rax = (n < 0) ? (uint64_t)(int64_t)SAYLTER_EIO : (uint64_t)n;
        break;
    }

    case SYS_NET_MAC: {
        uint8_t mac[6];

        if (!p) {
            f->rax = (uint64_t)(int64_t)SAYLTER_EINVAL;
            break;
        }
        if (!(p->caps & SAYLTER_CAP_NET)) {
            f->rax = (uint64_t)(int64_t)SAYLTER_EPERM;
            break;
        }
        if (!user_range_ok(p, f->rdi, 6)) {
            f->rax = (uint64_t)(int64_t)SAYLTER_EINVAL;
            break;
        }
        net_offload_mac(mac);
        if (user_write_buf(p, f->rdi, (const char *)mac, 6) != 0) {
            f->rax = (uint64_t)(int64_t)SAYLTER_EINVAL;
            break;
        }
        f->rax = 0;
        break;
    }

    case SYS_FB_PRESENT: {        int32_t rects[SAYLTER_FB_RECT_MAX * 4];
        uint64_t count;

        if (!p) {
            f->rax = (uint64_t)(int64_t)SAYLTER_EINVAL;
            break;
        }
        if (!(p->caps & SAYLTER_CAP_GPU)) {
            f->rax = (uint64_t)(int64_t)SAYLTER_EPERM;
            break;
        }
        if (!vbe_is_enabled()) {
            f->rax = (uint64_t)(int64_t)SAYLTER_EIO;
            break;
        }

        count = f->rsi;
        if (count > (uint64_t)SAYLTER_FB_RECT_MAX) {
            f->rax = (uint64_t)(int64_t)SAYLTER_EINVAL;
            break;
        }
        if (count > 0) {
            uint32_t bytes = (uint32_t)count * 16u;
            if (user_read_buf(p, f->rdi, (char *)rects, (int)bytes) != 0) {
                f->rax = (uint64_t)(int64_t)SAYLTER_EINVAL;
                break;
            }
        }

        /* 一帧的脏矩形一次性聚合提交：cmpd 每次最多给 64 个矩形，
         * 逐条提交会让每条都吃一次宿主往返延迟，这里必须批处理。
         * 批处理窗口之外的行为完全不变（见 gpu.h 的说明）。
         *
         * 提交用异步：宿主往返与下一帧的渲染/输入处理重叠，调用方
         * 不必在系统调用里等设备。队列保序，下一次提交之前会自动
         * 确认上一批已完成（见 virtio_gpu.c 的 vgpu_submit_guard）。 */
        gpu_batch_begin();
        for (uint32_t i = 0; i < (uint32_t)count; i++) {
            const int32_t *r = &rects[i * 4u];
            if (r[2] <= 0 || r[3] <= 0) continue;
            vbe_swap_rect((uint16_t)r[0], (uint16_t)r[1],
                          (uint16_t)r[2], (uint16_t)r[3]);
        }
        gpu_batch_end_async();
        f->rax = 0;
        break;
    }

    /* ---- PE 图形应用（user32 子集）：窗口归属由 gui_pe 登记，
     * 不属于任何被托管进程的调用直接 EINVAL，不需要能力位。 ---- */
    case SYS_GUI_WIN_OPEN:
        f->rax = (uint64_t)gui_pe_sys_open(p, f->rdi);
        break;

    case SYS_GUI_DRAW:
        f->rax = (uint64_t)gui_pe_sys_draw(p, f->rdi);
        break;

    case SYS_GUI_EVENT:
        f->rax = (uint64_t)gui_pe_sys_event(p, f->rdi);
        break;

    case SYS_GUI_STATE:
        f->rax = (uint64_t)gui_pe_sys_state(p, f->rdi);
        break;

    case SYS_GUI_WIN_CLOSE:
        f->rax = (uint64_t)gui_pe_sys_close(p);
        break;

    case SYS_GUI_CURSOR:
        f->rax = (uint64_t)gui_pe_sys_cursor(p, f->rdi);
        break;

    /* ---- 离屏表面（DX 式渲染） ---- */
    case SYS_WIN_SURFACE:
        f->rax = (uint64_t)gui_pe_sys_surface(p, f->rdi);
        break;

    case SYS_WIN_COMMIT:
        f->rax = (uint64_t)gui_pe_sys_commit(p, f->rdi, f->rsi, f->rdx, f->r10);
        break;

    /* ---- 系统文本渲染（应用不自带字模） ---- */
    case SYS_TEXT_DRAW:
        f->rax = (uint64_t)gui_pe_sys_text(p, f->rdi);
        break;

    /* ---- SLYZ v3 ring3 运行时 ----
     * 解释器在应用进程里（slyzrun），这里是宿主侧的全部入口。
     * 每个 case 只做参数搬运与能力检查，语义实现都在 slyz_ring3.c，
     * 避免"内核里一份、用户态库里一份"的双实现。 */
    case SYS_SLYZ_TEXT_OUT:
        f->rax = (uint64_t)slyz_r3_sys_text_out(p, f->rdi, f->rsi, f->rdx);
        break;

    case SYS_SLYZ_WIN_OPEN:
        f->rax = (uint64_t)slyz_r3_sys_win_open(p, f->rdi);
        break;

    case SYS_SLYZ_WIN_STATE:
        f->rax = (uint64_t)slyz_r3_sys_win_state(p, f->rdi);
        break;

    case SYS_SLYZ_WIN_TITLE:
        f->rax = (uint64_t)slyz_r3_sys_win_title(p, f->rdi, f->rsi);
        break;

    case SYS_SLYZ_WIN_CLOSE:
        f->rax = (uint64_t)slyz_r3_sys_win_close(p);
        break;

    case SYS_SLYZ_SURFACE:
        f->rax = (uint64_t)slyz_r3_sys_surface(p, f->rdi);
        break;

    case SYS_SLYZ_COMMIT:
        f->rax = (uint64_t)slyz_r3_sys_commit(p, f->rdi, f->rsi,
                                              f->rdx, f->r10);
        break;

    case SYS_SLYZ_TEXT_DRAW:
        f->rax = (uint64_t)slyz_r3_sys_text_draw(p, f->rdi);
        break;

    case SYS_SLYZ_EVENT:
        f->rax = (uint64_t)slyz_r3_sys_event(p, f->rdi);
        break;

    case SYS_SLYZ_FLUSH:
        f->rax = (uint64_t)slyz_r3_sys_flush(p);
        break;

    case SYS_SLYZ_IMG_LOAD:
        f->rax = (uint64_t)slyz_r3_sys_img_load(p, f->rdi, f->rsi);
        break;

    case SYS_SLYZ_IMG_INFO:
        f->rax = (uint64_t)slyz_r3_sys_img_info(p, f->rdi, f->rsi, f->rdx);
        break;

    case SYS_SLYZ_IMG_DRAW:
        f->rax = (uint64_t)slyz_r3_sys_img_draw(p, f->rdi, f->rsi,
                                                f->rdx, f->r10, f->r8);
        break;

    case SYS_SLYZ_IMG_FREE:
        f->rax = (uint64_t)slyz_r3_sys_img_free(p, f->rdi);
        break;

    case SYS_SLYZ_CFG_GET:
        f->rax = (uint64_t)slyz_r3_sys_cfg_get(p, f->rdi, f->rsi,
                                               f->rdx, f->r10);
        break;

    case SYS_SLYZ_THEME_GET:
        f->rax = (uint64_t)slyz_r3_sys_theme_get(p, f->rdi);
        break;

    case SYS_SLYZ_CFG_SET:
        f->rax = (uint64_t)slyz_r3_sys_cfg_set(p, f->rdi, f->rsi,
                                               f->rdx, f->r10);
        break;

    case SYS_SLYZ_CFG_KEYS:
        f->rax = (uint64_t)slyz_r3_sys_cfg_keys(p, f->rdi, f->rsi);
        break;

    case SYS_SLYZ_TIME_NOW:
        f->rax = (uint64_t)slyz_r3_sys_time_now(p);
        break;

    case SYS_SLYZ_TIME_LOCAL:
        f->rax = (uint64_t)slyz_r3_sys_time_local(p, f->rdi);
        break;

    case SYS_SLYZ_TIME_TEXT:
        f->rax = (uint64_t)slyz_r3_sys_time_text(p, f->rdi, f->rsi, f->rdx);
        break;

    case SYS_SLYZ_AUDIO_PLAY:
        f->rax = (uint64_t)slyz_r3_sys_audio_play(p, f->rdi, f->rsi);
        break;

    case SYS_SLYZ_AUDIO_STOP:
        f->rax = (uint64_t)slyz_r3_sys_audio_stop(p);
        break;

    case SYS_SLYZ_AUDIO_PAUSE:
        f->rax = (uint64_t)slyz_r3_sys_audio_pause(p, f->rdi);
        break;

    case SYS_SLYZ_AUDIO_QUERY:
        f->rax = (uint64_t)slyz_r3_sys_audio_query(p, f->rdi);
        break;

    case SYS_SLYZ_AUDIO_VOLUME:
        f->rax = (uint64_t)slyz_r3_sys_audio_volume(p, f->rdi);
        break;

    case SYS_SLYZ_UI_MARKUP:
        f->rax = (uint64_t)slyz_r3_sys_ui_markup(p, f->rdi, f->rsi);
        break;

    case SYS_SLYZ_UI_STYLE:
        f->rax = (uint64_t)slyz_r3_sys_ui_style(p, f->rdi, f->rsi);
        break;

    case SYS_SLYZ_UI_PRESENT:
        f->rax = (uint64_t)slyz_r3_sys_ui_present(p, f->rdi, f->rsi);
        break;

    case SYS_SLYZ_UI_SET:
        f->rax = (uint64_t)slyz_r3_sys_ui_set(p, f->rdi, f->rsi,
                                              f->rdx, f->r10);
        break;

    case SYS_SLYZ_UI_GET:
        f->rax = (uint64_t)slyz_r3_sys_ui_get(p, f->rdi, f->rsi,
                                              f->rdx, f->r10);
        break;

    case SYS_SLYZ_UI_SHOW:
        f->rax = (uint64_t)slyz_r3_sys_ui_show(p, f->rdi, f->rsi, f->rdx);
        break;

    case SYS_SLYZ_UI_VALUE:
        f->rax = (uint64_t)slyz_r3_sys_ui_value(p, f->rdi, f->rsi, f->rdx);
        break;

    case SYS_SLYZ_INFO:
        f->rax = (uint64_t)slyz_r3_sys_info(p, f->rdi);
        break;

    /* ---- 通知系统（T2） ----
     * 四个号与 Slyz API 的 send / cancel / list / action 一一对应。
     * 参数与校验全在 slyz_ring3.c，这里只做转发，不复制任何语义：
     * 同一份校验写两遍，早晚会有一边忘改。 */
    case SYS_SLYZ_NOTIFY_SEND:
        f->rax = (uint64_t)slyz_r3_sys_notify_send(p, f->rdi);
        break;

    case SYS_SLYZ_NOTIFY_CANCEL:
        f->rax = (uint64_t)slyz_r3_sys_notify_cancel(p, f->rdi);
        break;

    case SYS_SLYZ_NOTIFY_LIST:
        f->rax = (uint64_t)slyz_r3_sys_notify_list(p, f->rdi, f->rsi);
        break;

    case SYS_SLYZ_NOTIFY_ACTION:
        f->rax = (uint64_t)slyz_r3_sys_notify_action(p, f->rdi);
        break;

    case SYS_SLYZ_NOTIFY_COUNT:
        f->rax = (uint64_t)slyz_r3_sys_notify_count(p);
        break;

    case SYS_SLYZ_NOTIFY_READ:
        f->rax = (uint64_t)slyz_r3_sys_notify_read(p, f->rdi);
        break;

    case SYS_SLYZ_NOTIFY_REMOVE:
        f->rax = (uint64_t)slyz_r3_sys_notify_remove(p, f->rdi);
        break;

    case SYS_SLYZ_FAULT:
        f->rax = (uint64_t)slyz_r3_sys_fault(p, f->rdi);
        break;

    case SYS_SLYZ_EXEC:
        f->rax = (uint64_t)slyz_r3_sys_exec(p, f->rdi, f->rsi);
        break;

    case SYS_SLYZ_OPEN:
        f->rax = (uint64_t)slyz_r3_sys_open(p, f->rdi, f->rsi);
        break;

    case SYS_SLYZ_BEEP:
        f->rax = (uint64_t)slyz_r3_sys_beep(p, f->rdi, f->rsi);
        break;

    case SYS_SLYZ_PROC:
        f->rax = (uint64_t)slyz_r3_sys_proc(p, f->rdi, f->rsi);
        break;

    case SYS_SLYZ_FS_READ:
        f->rax = (uint64_t)slyz_r3_sys_fs_read(p, f->rdi, f->rsi,
                                               f->rdx, f->r10);
        break;

    case SYS_SLYZ_FS_WRITE:
        f->rax = (uint64_t)slyz_r3_sys_fs_write(p, f->rdi, f->rsi,
                                                f->rdx, f->r10);
        break;

    case SYS_SLYZ_FS_EXISTS:
        f->rax = (uint64_t)slyz_r3_sys_fs_exists(p, f->rdi, f->rsi);
        break;

    case SYS_SLYZ_FS_LIST:
        f->rax = (uint64_t)slyz_r3_sys_fs_list(p, f->rdi, f->rsi,
                                               f->rdx, f->r10, 0);
        break;

    case SYS_SLYZ_FS_ENTRIES:
        f->rax = (uint64_t)slyz_r3_sys_fs_list(p, f->rdi, f->rsi,
                                               f->rdx, f->r10, 1);
        break;

    case SYS_SLYZ_FS_REMOVE:
        f->rax = (uint64_t)slyz_r3_sys_fs_remove(p, f->rdi, f->rsi);
        break;

    case SYS_SLYZ_FS_MKDIR:
        f->rax = (uint64_t)slyz_r3_sys_fs_mkdir(p, f->rdi, f->rsi);
        break;

    case SYS_SLYZ_FS_RMDIR:
        f->rax = (uint64_t)slyz_r3_sys_fs_rmdir(p, f->rdi, f->rsi);
        break;

    case SYS_SLYZ_FS_COPY:
        f->rax = (uint64_t)slyz_r3_sys_fs_copy(p, f->rdi, f->rsi,
                                               f->rdx, f->r10);
        break;

    case SYS_SLYZ_FS_MOVE:
        f->rax = (uint64_t)slyz_r3_sys_fs_move(p, f->rdi, f->rsi,
                                               f->rdx, f->r10);
        break;

    case SYS_SLYZ_FS_STAT:
        f->rax = (uint64_t)slyz_r3_sys_fs_stat(p, f->rdi, f->rsi, f->rdx);
        break;

    case SYS_SLYZ_IMG_DRAW_CIRCLE:
        f->rax = (uint64_t)slyz_r3_sys_img_draw_circle(p, f->rdi, f->rsi,
                                                       f->rdx, f->r10);
        break;

    /* ---- SGDS：Saylter Graphics Display Subsystem ----
     * ABI 见 src/include/sgds.h，规格见 docs/sgds.md。
     * 48..62 全部落地：查询/状态/复位走快照与后端操作，49..60 走
     * 提交路径门面（下面）。 */
    case SYS_SGDS_QUERY: {
        struct sgds_query q;

        if (!p) {
            f->rax = (uint64_t)(int64_t)SAYLTER_EINVAL;
            break;
        }
        sgds_query(&q);
        if (user_write_buf(p, f->rdi, (const char *)&q, (int)sizeof(q)) != 0) {
            f->rax = (uint64_t)(int64_t)SAYLTER_EINVAL;
            break;
        }
        f->rax = 0;
        break;
    }

    case SYS_SGDS_STATUS: {
        struct sgds_status st;

        if (!p) {
            f->rax = (uint64_t)(int64_t)SAYLTER_EINVAL;
            break;
        }
        sgds_status(&st);
        if (user_write_buf(p, f->rdi, (const char *)&st, (int)sizeof(st)) != 0) {
            f->rax = (uint64_t)(int64_t)SAYLTER_EINVAL;
            break;
        }
        f->rax = 0;
        break;
    }

    case SYS_SGDS_RESET:
        if (!p) {
            f->rax = (uint64_t)(int64_t)SAYLTER_EINVAL;
            break;
        }
        /* 复位会拆掉 GPU 后端并让整机回落到 CPU 渲染，属于管理操作 */
        if (!(p->caps & SAYLTER_CAP_ADMIN)) {
            f->rax = (uint64_t)(int64_t)SAYLTER_EPERM;
            break;
        }
        f->rax = (uint64_t)(int64_t)sgds_reset((uint32_t)f->rdi, (uint32_t)f->rsi);
        break;

    /* ---- SGDS 提交路径门面 ----
     * 每个分支都只做三件事：把用户态结构体拷进内核栈、校验 size 与
     * 保留字段、把带出参的结构体整体写回。真正的语义校验在
     * sgds_core.c 里，内核内置客户端走的是同一套函数——两套语义是
     * bug 温床，这里绝不复述一遍。 */
    case SYS_SGDS_DEVICE_OPEN: {
        struct sgds_device_open req;
        int32_t rc;

        if (!p || !(p->caps & SAYLTER_CAP_GPU)) {
            f->rax = (uint64_t)(int64_t)SAYLTER_EPERM;
            break;
        }
        if (user_read_buf(p, f->rdi, (char *)&req, (int)sizeof(req)) != 0) {
            f->rax = (uint64_t)(int64_t)SAYLTER_EINVAL;
            break;
        }
        rc = sgds_device_open(&req);
        if (rc == 0 &&
            user_write_buf(p, f->rdi, (const char *)&req, (int)sizeof(req)) != 0) {
            rc = SAYLTER_EINVAL;
        }
        f->rax = (uint64_t)(int64_t)rc;
        break;
    }

    case SYS_SGDS_DEVICE_CLOSE:
        if (!p || !(p->caps & SAYLTER_CAP_GPU)) {
            f->rax = (uint64_t)(int64_t)SAYLTER_EPERM;
            break;
        }
        f->rax = (uint64_t)(int64_t)sgds_device_close((sgds_handle_t)f->rdi);
        break;

    case SYS_SGDS_CONTEXT_CREATE: {
        struct sgds_context_desc req;
        int32_t rc;

        if (!p || !(p->caps & SAYLTER_CAP_GPU)) {
            f->rax = (uint64_t)(int64_t)SAYLTER_EPERM;
            break;
        }
        if (user_read_buf(p, f->rdi, (char *)&req, (int)sizeof(req)) != 0) {
            f->rax = (uint64_t)(int64_t)SAYLTER_EINVAL;
            break;
        }
        rc = sgds_context_create(&req);
        if (rc == 0 &&
            user_write_buf(p, f->rdi, (const char *)&req, (int)sizeof(req)) != 0) {
            rc = SAYLTER_EINVAL;
        }
        f->rax = (uint64_t)(int64_t)rc;
        break;
    }

    case SYS_SGDS_CONTEXT_DESTROY:
        if (!p || !(p->caps & SAYLTER_CAP_GPU)) {
            f->rax = (uint64_t)(int64_t)SAYLTER_EPERM;
            break;
        }
        f->rax = (uint64_t)(int64_t)sgds_context_destroy((sgds_handle_t)f->rdi);
        break;

    case SYS_SGDS_ALLOC: {
        struct sgds_alloc_desc req;
        int32_t rc;

        if (!p || !(p->caps & SAYLTER_CAP_GPU)) {
            f->rax = (uint64_t)(int64_t)SAYLTER_EPERM;
            break;
        }
        if (user_read_buf(p, f->rdi, (char *)&req, (int)sizeof(req)) != 0) {
            f->rax = (uint64_t)(int64_t)SAYLTER_EINVAL;
            break;
        }
        rc = sgds_alloc(&req);
        if (rc == 0 &&
            user_write_buf(p, f->rdi, (const char *)&req, (int)sizeof(req)) != 0) {
            rc = SAYLTER_EINVAL;
        }
        f->rax = (uint64_t)(int64_t)rc;
        break;
    }

    case SYS_SGDS_FREE:
        if (!p || !(p->caps & SAYLTER_CAP_GPU)) {
            f->rax = (uint64_t)(int64_t)SAYLTER_EPERM;
            break;
        }
        f->rax = (uint64_t)(int64_t)sgds_free((sgds_handle_t)f->rdi);
        break;

    case SYS_SGDS_QUEUE_CREATE: {
        struct sgds_queue_desc req;
        int32_t rc;

        if (!p || !(p->caps & SAYLTER_CAP_GPU)) {
            f->rax = (uint64_t)(int64_t)SAYLTER_EPERM;
            break;
        }
        if (user_read_buf(p, f->rdi, (char *)&req, (int)sizeof(req)) != 0) {
            f->rax = (uint64_t)(int64_t)SAYLTER_EINVAL;
            break;
        }
        rc = sgds_queue_create(&req);
        if (rc == 0 &&
            user_write_buf(p, f->rdi, (const char *)&req, (int)sizeof(req)) != 0) {
            rc = SAYLTER_EINVAL;
        }
        f->rax = (uint64_t)(int64_t)rc;
        break;
    }

    case SYS_SGDS_QUEUE_DESTROY:
        if (!p || !(p->caps & SAYLTER_CAP_GPU)) {
            f->rax = (uint64_t)(int64_t)SAYLTER_EPERM;
            break;
        }
        f->rax = (uint64_t)(int64_t)sgds_queue_destroy((sgds_handle_t)f->rdi);
        break;

    case SYS_SGDS_SUBMIT: {
        struct sgds_submit req;
        int32_t rc;

        if (!p || !(p->caps & SAYLTER_CAP_GPU)) {
            f->rax = (uint64_t)(int64_t)SAYLTER_EPERM;
            break;
        }
        if (user_read_buf(p, f->rdi, (char *)&req, (int)sizeof(req)) != 0) {
            f->rax = (uint64_t)(int64_t)SAYLTER_EINVAL;
            break;
        }
        rc = sgds_submit(&req);
        if (rc == 0 &&
            user_write_buf(p, f->rdi, (const char *)&req, (int)sizeof(req)) != 0) {
            rc = SAYLTER_EINVAL;
        }
        /* 成功时返回围栏值本身：libsgds 直接拿它去等，不必再读一次
         * 结构体。围栏从 1 开始，0 永远表示"没有围栏"。 */
        f->rax = (rc == 0) ? (uint64_t)req.fence_out64 : (uint64_t)(int64_t)rc;
        break;
    }

    case SYS_SGDS_FENCE_WAIT: {
        struct sgds_fence_wait req;
        int32_t rc;

        if (!p || !(p->caps & SAYLTER_CAP_GPU)) {
            f->rax = (uint64_t)(int64_t)SAYLTER_EPERM;
            break;
        }
        if (user_read_buf(p, f->rdi, (char *)&req, (int)sizeof(req)) != 0) {
            f->rax = (uint64_t)(int64_t)SAYLTER_EINVAL;
            break;
        }
        rc = sgds_fence_wait(&req);
        if (rc == 0 &&
            user_write_buf(p, f->rdi, (const char *)&req, (int)sizeof(req)) != 0) {
            rc = SAYLTER_EINVAL;
        }
        f->rax = (uint64_t)(int64_t)rc;
        break;
    }

    case SYS_SGDS_SCANOUT_BIND: {
        struct sgds_scanout_bind req;
        int32_t rc;

        if (!p || !(p->caps & SAYLTER_CAP_GPU)) {
            f->rax = (uint64_t)(int64_t)SAYLTER_EPERM;
            break;
        }
        /* 改扫描输出等于抢屏幕：普通图形程序不该有这个权力。 */
        if (!(p->caps & SAYLTER_CAP_ADMIN)) {
            f->rax = (uint64_t)(int64_t)SAYLTER_EPERM;
            break;
        }
        if (user_read_buf(p, f->rdi, (char *)&req, (int)sizeof(req)) != 0) {
            f->rax = (uint64_t)(int64_t)SAYLTER_EINVAL;
            break;
        }
        rc = sgds_scanout_bind(&req);
        f->rax = (uint64_t)(int64_t)rc;
        break;
    }

    case SYS_SGDS_FLIP: {
        struct sgds_flip req;
        int32_t rc;

        if (!p || !(p->caps & SAYLTER_CAP_GPU)) {
            f->rax = (uint64_t)(int64_t)SAYLTER_EPERM;
            break;
        }
        if (user_read_buf(p, f->rdi, (char *)&req, (int)sizeof(req)) != 0) {
            f->rax = (uint64_t)(int64_t)SAYLTER_EINVAL;
            break;
        }
        rc = sgds_flip(&req);
        if (rc == 0 &&
            user_write_buf(p, f->rdi, (const char *)&req, (int)sizeof(req)) != 0) {
            rc = SAYLTER_EINVAL;
        }
        f->rax = (uint64_t)(int64_t)rc;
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

/* ============================================================
 * 句柄隔离自测（Track 01）
 * ------------------------------------------------------------
 * 用两个真实 Process 对象验证四件事：
 *   1. 句柄号是进程私有命名空间，两个进程各自从 0 开始；
 *   2. 打开同一文件时，两个进程的读写偏移互相独立；
 *   3. 关闭只影响当前进程，另一个进程的句柄仍然有效；
 *   4. 关闭后槽位归还，进程销毁不泄漏 SlyzFS 句柄。
 * ============================================================ */
int process_fd_selftest(void) {
    static const char tmp_path[] = "fdtest.tmp";
    static const char payload[] = "fdtest-payload-0123456789";

    if (!g_ready) {
        printk("fdtest: process subsystem not initialized\n");
        return 0;
    }

    struct Process *a = process_create("fd-a", 0);
    struct Process *b = process_create("fd-b", 0);
    if (!a || !b) {
        printk("fdtest: FAIL (process_create)\n");
        if (a) process_destroy(a);
        if (b) process_destroy(b);
        return 0;
    }

    int pass = 1;
    int fd;
    int w;

    /* 1) A 创建并写入临时文件 */
    fd = proc_file_open(a, tmp_path, (int)SAYLTER_O_WRONLY);
    w = (fd >= 0)
      ? proc_file_write(a, fd, (const uint8_t *)payload, (int)sizeof(payload) - 1)
      : -1;
    if (fd >= 0) proc_file_close(a, fd);
    if (w != (int)sizeof(payload) - 1) {
        printk("fdtest: write %d (expect %d)\n", w, (int)sizeof(payload) - 1);
        pass = 0;
    }

    /* 2) 两个进程各自打开同一文件：都得到 0，但实例与偏移独立 */
    int fa = proc_file_open(a, tmp_path, (int)SAYLTER_O_RDONLY);
    int fb = proc_file_open(b, tmp_path, (int)SAYLTER_O_RDONLY);
    if (fa != 0 || fb != 0) {
        printk("fdtest: fd numbering fa=%d fb=%d (expect 0/0)\n", fa, fb);
        pass = 0;
    }

    char ba[16];
    char bb[16];
    for (int i = 0; i < 16; i++) { ba[i] = 0; bb[i] = 0; }

    int na = (fa >= 0) ? proc_file_read(a, fa, (uint8_t *)ba, 8) : -1;
    int nb = (fb >= 0) ? proc_file_read(b, fb, (uint8_t *)bb, 8) : -1;
    if (na != 8 || nb != 8) {
        printk("fdtest: read na=%d nb=%d (expect 8/8)\n", na, nb);
        pass = 0;
    }
    for (int i = 0; i < 8; i++) {
        if (ba[i] != payload[i]) pass = 0;
        if (bb[i] != payload[i]) pass = 0;
    }

    /* 3) A 关闭后：A 的句柄失效，B 的句柄与偏移不受影响 */
    proc_file_close(a, fa);
    int again = proc_file_read(a, fa, (uint8_t *)ba, 4);
    int still = proc_file_read(b, fb, (uint8_t *)bb + 8, 4);
    if (again != SAYLTER_EBADF) {
        printk("fdtest: closed handle read %d (expect EBADF)\n", again);
        pass = 0;
    }
    if (still != 4) {
        printk("fdtest: peer read after close %d (expect 4)\n", still);
        pass = 0;
    }

    /* 4) 未使用的槽位在两个进程里都必须是 EBADF */
    int hole_a = proc_file_read(a, 5, (uint8_t *)ba, 4);
    int hole_b = proc_file_read(b, 5, (uint8_t *)bb, 4);
    if (hole_a != SAYLTER_EBADF || hole_b != SAYLTER_EBADF) {
        printk("fdtest: empty slot %d/%d (expect EBADF)\n", hole_a, hole_b);
        pass = 0;
    }

    /* 5) 关闭 B，两个进程的计数都应归零 */
    proc_file_close(b, fb);
    if (a->files_open != 0 || b->files_open != 0) {
        printk("fdtest: files_open a=%u b=%u (expect 0/0)\n",
               (unsigned int)a->files_open, (unsigned int)b->files_open);
        pass = 0;
    }

    process_destroy(a);
    process_destroy(b);

    vfs_remove(tmp_path);

    printk("fdtest: handle isolation %s\n", pass ? "PASS" : "FAIL");
    return pass;
}

/* ============================================================
 * Ring3 地基自测（Track 01）
 * ------------------------------------------------------------
 * 不进入用户态，直接对内核数据结构做四项检查，覆盖服务化之前
 * 必须成立的所有前提：
 *
 *   1. 能力位：没有 CAP_FS 的进程被拒绝在路径解析之前（EPERM），
 *      有能力的进程不会被误拒；
 *   2. 能力位不被进程自报：caps 只能来自创建者授予，SYS_CAP_GET
 *      返回的就是内核里的值；
 *   3. 邮箱收发：内容/发送者 pid/长度逐字节一致，空队列返回 0；
 *   4. 队列上限与生命周期：写满返回 ENOSPC、未开端口 ENOENT、
 *      进程销毁后旧 pid 立刻不可达。
 * ============================================================ */
int process_ring3_selftest(void) {
    static const char hello[] = "hello-from-a";
    static const char tmp_path[] = "ring3test.tmp";

    if (!g_ready) {
        printk("ring3test: process subsystem not initialized\n");
        return 0;
    }

    struct Process *a = process_create_caps("r3-a", 0,
                                            SAYLTER_CAP_FS | SAYLTER_CAP_NET);
    struct Process *b = process_create_caps("r3-b", 0, 0);
    struct Process *c = process_create_caps("r3-c", 0, 0);
    if (!a || !b || !c) {
        printk("ring3test: FAIL (process_create_caps)\n");
        if (a) process_destroy(a);
        if (b) process_destroy(b);
        if (c) process_destroy(c);
        return 0;
    }

    int pass = 1;

    /* ---- 1) 能力位 ---- */
    if ((a->caps & SAYLTER_CAP_FS) == 0 ||
        (a->caps & SAYLTER_CAP_NET) == 0 ||
        (a->caps & SAYLTER_CAP_GPU) != 0) {
        printk("ring3test: cap bits 0x%x (expect FS|NET)\n",
               (unsigned int)a->caps);
        pass = 0;
    }
    if (b->caps != 0) {
        printk("ring3test: caps of r3-b = 0x%x (expect 0)\n",
               (unsigned int)b->caps);
        pass = 0;
    }

    /* 无能力进程：连路径都不解析，直接 EPERM。
     * 有能力进程：只把 EPERM 判为错误；ENOENT 说明当前没有挂载
     * 文件系统，那是环境限制而不是能力模型的问题。 */
    int deny_open = proc_file_open(b, tmp_path, (int)SAYLTER_O_WRONLY);
    if (deny_open != SAYLTER_EPERM) {
        printk("ring3test: unprivileged open %d (expect EPERM %d)\n",
               deny_open, SAYLTER_EPERM);
        pass = 0;
    }
    int allow_open = proc_file_open(a, tmp_path, (int)SAYLTER_O_WRONLY);
    if (allow_open == SAYLTER_EPERM) {
        printk("ring3test: privileged open denied (expect allowed)\n");
        pass = 0;
    }
    if (allow_open >= 0) {
        proc_file_close(a, allow_open);
        vfs_remove(tmp_path);
    }

    /* 读/写/关闭/定位同样受能力位约束：r3-b 的越权调用必须是 EPERM，
     * 而不是先撞上句柄表返回 EBADF。 */
    uint8_t tmpb[4];
    int deny_read = proc_file_read(b, 0, tmpb, 4);
    int deny_write2 = proc_file_write(b, 0, tmpb, 4);
    int deny_close = proc_file_close(b, 0);
    int deny_seek = proc_file_seek(b, 0, 0);
    if (deny_read != SAYLTER_EPERM || deny_write2 != SAYLTER_EPERM ||
        deny_close != SAYLTER_EPERM || deny_seek != SAYLTER_EPERM) {
        printk("ring3test: unprivileged fd ops %d/%d/%d/%d (expect EPERM)\n",
               deny_read, deny_write2, deny_close, deny_seek);
        pass = 0;
    }

    /* ---- 2) 端口开启 ---- */
    int pa = proc_port_open(a);
    int pb = proc_port_open(b);
    if (pa != a->pid || pb != b->pid || !a->port.open || !b->port.open) {
        printk("ring3test: port open a=%d b=%d (expect %d/%d)\n",
               pa, pb, a->pid, b->pid);
        pass = 0;
    }
    if (c->port.open) {
        printk("ring3test: r3-c port opened without SYS_PORT_OPEN\n");
        pass = 0;
    }

    /* ---- 3) 空邮箱 ---- */
    struct SaylterMsg mail;
    int empty = proc_port_recv(b, &mail, (uint32_t)sizeof(mail));
    if (empty != 0) {
        printk("ring3test: recv on empty port %d (expect 0)\n", empty);
        pass = 0;
    }

    /* ---- 4) 单条消息内容校验 ---- */
    int send_rc = proc_port_send(a, (uint32_t)b->pid,
                                 (const uint8_t *)hello,
                                 (uint32_t)sizeof(hello) - 1);
    int recv_rc = proc_port_recv(b, &mail, (uint32_t)sizeof(mail));
    if (send_rc != 0 || recv_rc != 1) {
        printk("ring3test: send/recv %d/%d (expect 0/1)\n", send_rc, recv_rc);
        pass = 0;
    } else {
        if (mail.from != (uint32_t)a->pid) {
            printk("ring3test: sender pid %u (expect %d)\n",
                   (unsigned int)mail.from, a->pid);
            pass = 0;
        }
        if (mail.len != (uint32_t)sizeof(hello) - 1) {
            printk("ring3test: payload len %u (expect %u)\n",
                   (unsigned int)mail.len, (unsigned int)sizeof(hello) - 1);
            pass = 0;
        }
        for (uint32_t i = 0; i < sizeof(hello) - 1 && i < SAYLTER_MSG_BYTES; i++) {
            if (mail.data[i] != (uint8_t)hello[i]) {
                printk("ring3test: payload byte %u mismatch\n", (unsigned int)i);
                pass = 0;
                break;
            }
        }
        /* 有效长度之后必须是零：不允许把上一条消息的残留泄漏出去 */
        for (uint32_t i = (uint32_t)sizeof(hello) - 1; i < SAYLTER_MSG_BYTES; i++) {
            if (mail.data[i] != 0) {
                printk("ring3test: payload tail not zeroed at %u\n",
                       (unsigned int)i);
                pass = 0;
                break;
            }
        }
    }

    /* ---- 5) 队列上限 ---- */
    int filled = 0;
    for (int i = 0; i < PROC_MSG_DEPTH; i++) {
        if (proc_port_send(a, (uint32_t)b->pid, (const uint8_t *)"x", 1) == 0) {
            filled++;
        }
    }
    int overflow = proc_port_send(a, (uint32_t)b->pid, (const uint8_t *)"x", 1);
    if (filled != PROC_MSG_DEPTH || overflow != SAYLTER_ENOSPC) {
        printk("ring3test: queue filled=%d overflow=%d (expect %d/%d)\n",
               filled, overflow, PROC_MSG_DEPTH, SAYLTER_ENOSPC);
        pass = 0;
    }

    /* 排空后必须回到"空"状态，不能残留计数 */
    int drained = 0;
    while (proc_port_recv(b, &mail, (uint32_t)sizeof(mail)) == 1) drained++;
    if (drained != PROC_MSG_DEPTH || b->port.count != 0 || b->port.head != b->port.tail) {
        printk("ring3test: drained=%d count=%u (expect %d/0)\n",
               drained, (unsigned int)b->port.count, PROC_MSG_DEPTH);
        pass = 0;
    }

    /* ---- 6) 未开邮箱 / 非法参数 ---- */
    int no_port = proc_port_send(a, (uint32_t)c->pid, (const uint8_t *)"x", 1);
    if (no_port != SAYLTER_ENOENT) {
        printk("ring3test: send to closed port %d (expect ENOENT %d)\n",
               no_port, SAYLTER_ENOENT);
        pass = 0;
    }
    int no_recv = proc_port_recv(c, &mail, (uint32_t)sizeof(mail));
    if (no_recv != SAYLTER_EPERM) {
        printk("ring3test: recv on closed port %d (expect EPERM %d)\n",
               no_recv, SAYLTER_EPERM);
        pass = 0;
    }
    int too_big = proc_port_send(a, (uint32_t)b->pid, (const uint8_t *)hello,
                                 (uint32_t)PROC_MSG_BYTES + 1u);
    int zero_len = proc_port_send(a, (uint32_t)b->pid, (const uint8_t *)hello, 0);
    int short_cap = proc_port_recv(b, &mail, 8);
    if (too_big != SAYLTER_EINVAL || zero_len != SAYLTER_EINVAL ||
        short_cap != SAYLTER_EINVAL) {
        printk("ring3test: arg checks %d/%d/%d (expect EINVAL)\n",
               too_big, zero_len, short_cap);
        pass = 0;
    }

    /* ---- 7) 生命周期：销毁后旧 pid 不可达 ---- */
    int dead_pid = b->pid;
    process_destroy(b);
    b = 0;
    int after_death = proc_port_send(a, (uint32_t)dead_pid, (const uint8_t *)"x", 1);
    if (after_death != SAYLTER_ENOENT) {
        printk("ring3test: send to destroyed pid %d (expect ENOENT)\n",
               after_death);
        pass = 0;
    }

    process_destroy(a);
    process_destroy(c);

    printk("ring3test: ring3 foundation %s\n", pass ? "PASS" : "FAIL");
    return pass;
}

/* ============================================================
 * Ring3 服务宿主与守护（Track 01）
 * ------------------------------------------------------------
 * 一个"服务"= 带生命周期策略的 ring3 进程：
 *
 *   1. 内核登记镜像、能力位与重启上限；进程只能通过 SYS_* 原语
 *      访问硬件（SYS_BLK_* 需要 CAP_BLK，SYS_FB_MAP 需要 CAP_GPU）；
 *   2. 由 shell / GUI 的空闲轮转驱动，每轮一个时间片
 *      （process_run_batch_resume），常驻进程不会被时间预算杀掉；
 *   3. 崩溃或非零退出 -> 延迟 PROC_SVC_RESTART_MS 后重启，超过上限
 *      标记 FAILED 并在串口留下审计记录；正常退出视为一次性任务；
 *   4. 每次重启都新建进程，崩溃进程的句柄、邮箱与能力位不会被复用。
 * ============================================================ */

struct ProcService {
    char     name[PROC_SVC_NAME_MAX];
    const unsigned char *image;
    uint32_t image_len;
    uint32_t caps;
    uint32_t max_restarts;
    uint32_t restarts;          /* 实际执行的重启次数（<= max_restarts） */
    uint32_t failures;          /* 累计异常退出次数（判定上限用） */
    uint32_t starts;
    uint32_t last_status;
    uint64_t restart_at_ms;     /* 计划重启时刻（restart_pending 时有效） */
    uint64_t restarted_at_ms;   /* 最近一次异常退出的时刻（审计用） */
    int      state;
    int      pid;
    int      restart_pending;
};

static struct ProcService g_services[PROC_SVC_MAX];
static uint32_t g_svc_rounds;

static int svc_name_eq(const char *a, const char *b) {
    if (!a || !b) return 0;
    int i = 0;
    while (a[i] && b[i]) {
        if (a[i] != b[i]) return 0;
        i++;
    }
    return a[i] == b[i];
}

/* 自测等待：中断开启时 g_uptime_ms 由 IRQ0 推进，
 * 用 pause 空转让出流水线，不占满 CPU。 */
static void svc_wait_ms(uint32_t ms) {
    uint64_t until = g_uptime_ms + (uint64_t)ms;
    while (g_uptime_ms < until) {
        __asm__ volatile ("pause");
    }
}

static struct ProcService *svc_find(const char *name) {
    if (!name) return 0;
    for (int i = 0; i < PROC_SVC_MAX; i++) {
        if (g_services[i].state == PROC_SVC_FREE) continue;
        if (svc_name_eq(g_services[i].name, name)) return &g_services[i];
    }
    return 0;
}

/* 新建服务进程：能力位只来自登记信息，不从镜像或用户输入推导。 */
static int svc_spawn(struct ProcService *s) {
    if (!s || !s->image || s->image_len == 0) return -1;

    struct Process *p = process_create_caps(s->name, PROC_SVC_QUOTA, s->caps);
    if (!p) return -1;
    if (!process_load_image(p, s->image, s->image_len)) {
        process_destroy(p);
        return -1;
    }

    p->user_rip = USER_BASE;
    p->ctx.rip = USER_BASE;
    p->ctx.rsp = p->user_rsp;
    p->ctx.cs = p->user_cs;
    p->ctx.ss = p->user_ss;
    p->ctx.rflags = p->user_rflags;
    p->state = PROC_READY;

    s->pid = p->pid;
    s->state = PROC_SVC_RUNNING;
    s->restart_pending = 0;
    s->starts++;
    return 0;
}

int process_service_register(const char *name, const unsigned char *image,
                             uint32_t len, uint32_t caps,
                             uint32_t max_restarts) {
    if (!g_ready || !name || !name[0] || !image || len == 0) return -1;
    if (svc_find(name)) return -1;

    for (int i = 0; i < PROC_SVC_MAX; i++) {
        struct ProcService *s = &g_services[i];
        if (s->state != PROC_SVC_FREE) continue;

        int k = 0;
        while (name[k] && k < PROC_SVC_NAME_MAX - 1) {
            s->name[k] = name[k];
            k++;
        }
        s->name[k] = '\0';
        s->image = image;
        s->image_len = len;
        s->caps = caps;
        s->max_restarts = max_restarts;
        s->restarts = 0;
        s->failures = 0;
        s->starts = 0;
        s->last_status = 0;
        s->restart_at_ms = 0;
        s->state = PROC_SVC_STOPPED;
        s->pid = -1;
        s->restart_pending = 0;
        return 0;
    }
    return -1;
}

int process_service_start(const char *name) {
    struct ProcService *s = svc_find(name);
    if (!s) return -1;
    if (s->state == PROC_SVC_RUNNING && s->pid >= 0) return -1;

    /* 管理员显式启动：重置崩溃计数，重新获得完整重启预算。 */
    s->restarts = 0;
    s->failures = 0;
    s->restart_pending = 0;
    s->restart_at_ms = 0;
    if (svc_spawn(s) != 0) {
        s->state = PROC_SVC_FAILED;
        printk("[SVC] %s: start failed\n", s->name);
        return -1;
    }
    printk("[SVC] %s: started (pid %d, caps 0x%x)\n", s->name, s->pid,
           (unsigned int)s->caps);
    return 0;
}

int process_service_stop(const char *name) {
    struct ProcService *s = svc_find(name);
    if (!s) return -1;

    s->restart_pending = 0;
    s->restart_at_ms = 0;

    if (s->pid >= 0) {
        struct Process *p = proc_by_pid((uint32_t)s->pid);
        if (p) {
            if (p->state == PROC_RUNNING) {
                /* 进程已被调度器切走但还没回收：标记为正常退出，
                 * 下一轮 poll 会走统一的回收路径。 */
                p->state = PROC_EXITED;
                p->exit_code = 0;
            } else {
                process_destroy(p);
            }
        }
        s->pid = -1;
    }

    s->state = PROC_SVC_STOPPED;
    printk("[SVC] %s: stopped\n", s->name);
    return 0;
}

int process_service_poll(void) {
    if (!g_ready) return 0;

    uint64_t now = g_uptime_ms;
    struct Process *list[PROC_MAX];
    int n = 0;

    for (int i = 0; i < PROC_SVC_MAX; i++) {
        struct ProcService *s = &g_services[i];
        if (s->state == PROC_SVC_FREE) continue;

        if (s->state == PROC_SVC_RUNNING && s->pid >= 0) {
            struct Process *p = proc_by_pid((uint32_t)s->pid);
            if (!p) {
                s->pid = -1;
                s->state = PROC_SVC_FAILED;
                printk("[SVC] %s: process vanished\n", s->name);
                continue;
            }

            if (p->state == PROC_EXITED || p->state == PROC_FAULTED) {
                int faulted = (p->state == PROC_FAULTED);
                int status = faulted ? -4 : p->exit_code;
                int abnormal = faulted || (p->exit_code != 0);

                s->last_status = (uint32_t)status;
                process_destroy(p);

                /* 进程槽位归还后立即清空 pid：旧端口、旧句柄全部失效，
                 * 任何进程再向它发消息都会拿到 ENOENT。 */
                s->pid = -1;

                if (!abnormal) {
                    s->state = PROC_SVC_STOPPED;
                    s->restart_pending = 0;
                    printk("[SVC] %s: finished, status 0\n", s->name);
                    continue;
                }

                s->failures++;
                s->restarted_at_ms = now;
                if (s->failures > s->max_restarts) {
                    s->state = PROC_SVC_FAILED;
                    s->restart_pending = 0;
                    printk("[SVC] %s: disabled after %u failures (last %d)\n",
                           s->name, (unsigned int)s->failures, status);
                } else {
                    s->restarts++;
                    s->state = PROC_SVC_STOPPED;
                    s->restart_pending = 1;
                    s->restart_at_ms = now + (uint64_t)PROC_SVC_RESTART_MS;
                    printk("[SVC] %s: exited abnormally (%d), restart %u/%u in %ums\n",
                           s->name, status, (unsigned int)s->restarts,
                           (unsigned int)s->max_restarts,
                           (unsigned int)PROC_SVC_RESTART_MS);
                }
                continue;
            }

            if (p->state == PROC_READY || p->state == PROC_RUNNING) {
                if (n < PROC_MAX) list[n++] = p;
            }
            continue;
        }

        if (s->state == PROC_SVC_STOPPED && s->restart_pending &&
            now >= s->restart_at_ms) {
            if (svc_spawn(s) != 0) {
                s->restart_pending = 0;
                s->state = PROC_SVC_FAILED;
                printk("[SVC] %s: restart failed\n", s->name);
                continue;
            }
            struct Process *p = proc_by_pid((uint32_t)s->pid);
            if (p && n < PROC_MAX) list[n++] = p;
            printk("[SVC] %s: restarted (pid %d)\n", s->name, s->pid);
        }
    }

    if (n <= 0) return 0;

    /* 轮转队首：切片模式下服务主动 YIELD 会立刻结束整轮，谁排第一
     * 谁才真正拿到 CPU。固定顺序会让 fsd/netd 永远占住第一，后面的
     * 服务看起来"启动了却从不运行"。每轮把不同的服务转到队首即可，
     * 不需要跨进程切栈（那样会混用两套栈帧布局）。 */
    if (n > 1) {
        static int g_svc_rr;
        int start = (int)((uint32_t)g_svc_rr % (uint32_t)n);
        struct Process *rot[PROC_MAX];
        g_svc_rr++;
        for (int i = 0; i < n; i++) {
            rot[i] = list[(start + i) % n];
        }
        for (int i = 0; i < n; i++) {
            list[i] = rot[i];
        }
    }

    g_svc_rounds++;
    uint32_t tick_before = g_timer_ticks;
    int st = process_run_batch_resume(list, n, PROC_SVC_RUN_TICKS);

    /* 限流诊断：服务"启动了但永远不崩、不退出"时，返回值与 tick 增量
     * 能区分三种情况——根本没进用户态（tick 不涨）、进去就被切回
     * （tick 涨但 pc 不动）、或者正常推进只是慢。
     * 只在前 25 轮打印：持续打印会把 TTY 刷满，反而看不到真正的输出。 */
    if (g_svc_rounds == 25u) {
        struct Process *p0 = list[0];
        kserial_puts("[SVC] poll round=25 n=");
        kserial_dec32((uint32_t)n);
        kserial_puts(" st=");
        kserial_dec32((uint32_t)st);
        kserial_puts(" dt=");
        kserial_dec32((uint32_t)(g_timer_ticks - tick_before));
        kserial_puts(" state=");
        kserial_dec32((uint32_t)(p0 ? (int)p0->state : -1));
        kserial_puts(" pc=0x");
        kserial_hex32(p0 ? (uint32_t)(p0->ctx.rip >> 32) : 0u);
        kserial_hex32(p0 ? (uint32_t)(p0->ctx.rip & 0xFFFFFFFFu) : 0u);
        kserial_puts("\r\n");
    }
    return 1;
}

/* ============================================================
 * 内核态服务 RPC（Track 01）
 * ------------------------------------------------------------
 * 内核里的调用者（VFS / net / gui）需要 ring3 服务完成一次同步
 * 请求时，走这条路径：
 *
 *   请求 -> 服务邮箱 -> 借用服务一个切片 -> 回复进内核邮箱
 *
 * 关键约束：
 *   1. 同一颗 CPU 上不允许 RPC 重入（服务不能在内核里再发起
 *      RPC，否则会覆盖同一份调度状态）；
 *   2. 跨 CPU 用自旋锁串行化：内核邮箱是单一队列，两条 RPC
 *      并发会互相偷走对方的回复；
 *   3. 每次只给服务 PROC_SVC_RUN_TICKS 个 tick，超时立即返回
 *      SAYLTER_ETIMEDOUT，调用方决定重试或回退；
 *   4. 返回前恢复调用者的调度快照、TSS.RSP0、GS 基址与 FPU
 *      状态，内核现场与调用前逐字节一致。
 * ============================================================ */

static int g_rpc_active[SMP_MAX_CPUS];
static volatile int g_rpc_lock;

static void rpc_lock_acquire(void) {
    while (__atomic_test_and_set(&g_rpc_lock, __ATOMIC_ACQUIRE)) {
        __asm__ volatile ("pause");
    }
}

static void rpc_lock_release(void) {
    __atomic_clear(&g_rpc_lock, __ATOMIC_RELEASE);
}

int process_service_pid(const char *name) {
    struct ProcService *s = svc_find(name);
    if (!s) return -1;
    if (s->state != PROC_SVC_RUNNING || s->pid < 0) return -1;
    return s->pid;
}

int process_service_run_slice(const char *name, uint32_t ticks) {
    struct ProcService *s = svc_find(name);
    if (!s || s->state != PROC_SVC_RUNNING || s->pid < 0) return -1;

    struct Process *svc = proc_by_pid((uint32_t)s->pid);
    if (!svc) return -1;
    if (svc->state != PROC_READY && svc->state != PROC_RUNNING) return -1;

    struct CpuSched *cs = cpu_sched();
    struct Process *caller = cs->current;
    if (caller == svc) return -1;

    struct CpuSched saved = *cs;

    /* 嵌套执行会覆盖 XMM/x87：调用者是用户进程时必须先保存，
     * 否则系统调用返回后它的浮点寄存器全变成服务的残值。 */
    if (caller) cpu_fpu_save(caller->fpu);

    struct Process *one[1];
    one[0] = svc;
    int st = process_run_batch_resume(one, 1, ticks ? ticks : PROC_SVC_RUN_TICKS);

    cpu_fpu_save(svc->fpu);
    if (caller) cpu_fpu_load(caller->fpu);

    /* process_run_batch_resume 返回时清空了调度状态，这里恢复
     * 调用者的快照；不恢复的话下一次定时器 tick 会认为没有当前
     * 进程，用户态时间片直接停摆。 */
    *cs = saved;
    if (caller) {
        tss_set_rsp0(caller->kernel_stack_top);
        cpu_set_gs_base(caller->teb_va);
    }
    return st;
}

int process_service_rpc(const char *name, const void *req, uint32_t req_len,
                        void *rep, uint32_t rep_len, uint32_t timeout_ms) {
    int cpu = cpu_ix();
    uint32_t seq = 0;
    uint8_t buf[PROC_MSG_BYTES];

    if (!name || !req || req_len == 0 || req_len > PROC_MSG_BYTES) {
        return SAYLTER_EINVAL;
    }
    if (g_rpc_active[cpu]) return SAYLTER_EINVAL;

    int pid = process_service_pid(name);
    if (pid < 0) return SAYLTER_ENOENT;

    if (req_len >= (uint32_t)sizeof(struct SvcMsg)) {
        seq = ((const struct SvcMsg *)req)->seq;
    }

    g_rpc_active[cpu] = 1;
    rpc_lock_acquire();
    kport_reset();

    int rc = proc_port_send(0, (uint32_t)pid, (const uint8_t *)req, req_len);

    /* 服务刚启动、还没执行到 SYS_PORT_OPEN 时邮箱是关闭的。这不是
     * 错误而是启动竞态：fsd 在打开端口前要读入 SlyzFS 模块并挂载卷，
     * 那一步的耗时远不止几个时间片。这里按调用方给的超时预算反复借
     * 切片推进服务，直到端口就绪、服务进程消失或预算用完。
     * 固定次数的重试会把“还在初始化”误判成“服务不可用”，调用方随即
     * 关闭服务并回退内核后端，表现为整个文件系统降级。 */
    if (rc == SAYLTER_ENOENT) {
        uint64_t send_deadline = g_uptime_ms +
                                 (uint64_t)(timeout_ms ? timeout_ms : 2000u);
        while (rc == SAYLTER_ENOENT) {
            struct Process *svc = proc_by_pid((uint32_t)pid);
            if (!svc || svc->state == PROC_EXITED ||
                svc->state == PROC_FAULTED) {
                break;
            }
            if (process_service_pid(name) != pid) break;
            process_service_run_slice(name, PROC_SVC_RUN_TICKS);
            rc = proc_port_send(0, (uint32_t)pid, (const uint8_t *)req, req_len);
            if (rc != SAYLTER_ENOENT) break;
            if (g_uptime_ms >= send_deadline) break;
            __asm__ volatile ("pause");
        }
    }

    if (rc != 0) {
        struct Process *svc = proc_by_pid((uint32_t)pid);
        printk("[RPC] %s: send failed rc=%d pid=%d proc=%s port=%d\n",
               name, rc, pid, svc ? "live" : "gone",
               svc ? (int)svc->port.open : -1);
        rpc_lock_release();
        g_rpc_active[cpu] = 0;
        return rc;
    }

    uint64_t deadline = g_uptime_ms + (uint64_t)(timeout_ms ? timeout_ms : 2000u);
    uint32_t round = 0;

    for (;;) {
        uint32_t len = 0;
        uint32_t from = 0;

        while (kport_pop(buf, (uint32_t)sizeof(buf), &len, &from)) {
            const struct SvcMsg *rp = (const struct SvcMsg *)buf;

            /* 只接受目标服务发来的、seq 匹配的、版本可读的回复。
             * 其它消息（审计、测试进程发给内核的杂项）直接丢弃。 */
            if (from != (uint32_t)pid) continue;
            if (len < (uint32_t)sizeof(struct SvcMsg)) continue;
            if (rp->magic != SVC_MAGIC || rp->seq != seq) continue;
            if (rp->version > SVC_VERSION) continue;

            uint32_t n = rep_len;
            if (n > len) n = len;
            if (rep && n) {
                uint8_t *d = (uint8_t *)rep;
                for (uint32_t i = 0; i < n; i++) d[i] = buf[i];
            }
            rpc_lock_release();
            g_rpc_active[cpu] = 0;
            return (int)n;
        }

        /* 服务进程已经消失（崩溃后被回收、被管理员停止）：不必等到
         * 超时，立刻把错误交给调用方，让它走回退路径。 */
        if (process_service_pid(name) != pid) {
            rpc_lock_release();
            g_rpc_active[cpu] = 0;
            return SAYLTER_ETIMEDOUT;
        }
        if (g_uptime_ms >= deadline) {
            /* 超时必须能自证：服务还在不在、停在什么状态、PC 在哪。
             * 只打一行"timeout"的话，下一步只能靠猜是调度没给时间片、
             * 服务自己死循环，还是它崩溃了但还没被 poll 回收。 */
            struct Process *svc = proc_by_pid((uint32_t)pid);
            printk("[RPC] %s: timeout (%u ms), round %u, svc=%s state=%d pc=0x%x%08x\n",
                   name,
                   (unsigned int)(timeout_ms ? timeout_ms : 2000u),
                   (unsigned int)round,
                   svc ? "live" : "gone",
                   svc ? (int)svc->state : -1,
                   svc ? (unsigned int)(svc->ctx.rip >> 32) : 0u,
                   svc ? (unsigned int)(svc->ctx.rip & 0xFFFFFFFFu) : 0u);
            rpc_lock_release();
            g_rpc_active[cpu] = 0;
            return SAYLTER_ETIMEDOUT;
        }

        process_service_run_slice(name, PROC_SVC_RUN_TICKS);
        round++;

        /* 等待期间主动让出剩余时间片。RPC 过去是"调用方把整段
         * CPU 借给服务"，GUI 在字体 miss、文件打开等同步点上只能
         * 等这一轮跑完，表现就是掉帧。这里每推进一个切片就交还
         * 一次 CPU：其它任务（渲染、输入、后台网络）立刻拿到完整
         * 时间片，本调用方在调度器里继续保持就绪，下一轮继续推进
         * 服务，语义仍是同步等待，只是不再独占 CPU。 */
        task_yield();
    }
}

int process_service_count(struct ProcServiceInfo *out, int cap) {
    int n = 0;

    for (int i = 0; i < PROC_SVC_MAX; i++) {
        struct ProcService *s = &g_services[i];
        if (s->state == PROC_SVC_FREE) continue;

        if (out && n < cap) {
            struct ProcServiceInfo *o = &out[n];
            int k = 0;
            while (s->name[k] && k < PROC_SVC_NAME_MAX - 1) {
                o->name[k] = s->name[k];
                k++;
            }
            o->name[k] = '\0';
            o->state = s->state;
            o->pid = s->pid;
            o->caps = s->caps;
            o->starts = s->starts;
            o->restarts = s->restarts;
            o->max_restarts = s->max_restarts;
            o->last_status = s->last_status;
            o->restarted_at_ms = s->restarted_at_ms;
        }
        n++;
    }
    return n;
}

/* 服务宿主自测：崩溃重启、重启间隔、重启上限、正常退出不重启。 */
/* 服务表里可能已经常驻 fsd / netd，自测不能再假设"下标 0 就是本次
 * 登记的服务"。所有断言统一按名字定位，计数只作诊断输出。 */
static int svc_index_of(const struct ProcServiceInfo *list, int count,
                        const char *name) {
    for (int i = 0; i < count; i++) {
        if (svc_name_eq(list[i].name, name)) return i;
    }
    return -1;
}

int process_service_selftest(void) {
    uint32_t crash_len = (uint32_t)(userdemo_blob_end - userdemo_blob);
    uint32_t once_len = (uint32_t)(fdtest_blob_end - fdtest_blob);
    struct ProcServiceInfo info[PROC_SVC_MAX];
    uint64_t start_ms[4] = { 0, 0, 0, 0 };
    uint32_t seen_starts = 0;
    int pass = 1;

    if (!g_ready) {
        printk("svctest: process subsystem not initialized\n");
        return 0;
    }

    /* 崩溃服务：userdemo 故意访问野指针，用来验证守护策略。
     * 上限 2 次：崩溃 -> 重启 -> 崩溃 -> 重启 -> 崩溃 -> 放弃。 */
    if (process_service_register("svctest-crash", userdemo_blob, crash_len,
                                 0, 2) != 0) {
        printk("svctest: FAIL (register crash service)\n");
        return 0;
    }
    if (process_service_register("svctest-crash", userdemo_blob, crash_len,
                                 0, 2) == 0) {
        printk("svctest: duplicate registration accepted\n");
        pass = 0;
    }
    if (process_service_start("svctest-crash") != 0) {
        printk("svctest: FAIL (start crash service)\n");
        return 0;
    }

    /* fsd / netd 是常驻服务，服务表里本来就不止一条：这里只确认
     * crash 服务已经登记进来，不再用"总数等于 1"当断言。 */
    {
        int count = process_service_count(info, PROC_SVC_MAX);
        if (svc_index_of(info, count, "svctest-crash") < 0) {
            printk("svctest: crash service missing (count %d)\n", count);
            pass = 0;
        }
    }

    /* 反复 poll 直到服务放弃。中间记录每次启动被观察到的时刻，
     * 用来核对"崩溃后 2 秒内拉起"这条验收线。 */
    for (int round = 0; round < 200; round++) {
        process_service_poll();

        struct ProcServiceInfo snap[PROC_SVC_MAX];
        int cnt = process_service_count(snap, PROC_SVC_MAX);
        if (cnt < 1) break;

        int si = svc_index_of(snap, cnt, "svctest-crash");
        if (si < 0) break;

        if (snap[si].starts > seen_starts && snap[si].starts <= 4) {
            start_ms[snap[si].starts - 1] = g_uptime_ms;
            seen_starts = snap[si].starts;
        }
        if (snap[si].state == PROC_SVC_FAILED) break;

        svc_wait_ms(20);
    }

    if (process_service_count(info, PROC_SVC_MAX) < 1) {
        printk("svctest: service disappeared\n");
        return 0;
    }
    {
        int count = process_service_count(info, PROC_SVC_MAX);
        int si = svc_index_of(info, count, "svctest-crash");
        if (si < 0) {
            printk("svctest: crash service vanished after polling\n");
            return 0;
        }
        if (info[si].state != PROC_SVC_FAILED) {
            printk("svctest: state %d (expect FAILED %d)\n",
                   info[si].state, PROC_SVC_FAILED);
            pass = 0;
        }
        if (info[si].starts != 3) {
            printk("svctest: starts %u (expect 3)\n",
                   (unsigned int)info[si].starts);
            pass = 0;
        }
        if (info[si].restarts != 2) {
            printk("svctest: restarts %u (expect 2)\n",
                   (unsigned int)info[si].restarts);
            pass = 0;
        }
    }
    if (start_ms[0] == 0 || start_ms[1] == 0) {
        printk("svctest: restart timestamps missing\n");
        pass = 0;
    } else {
        uint64_t gap = start_ms[1] - start_ms[0];
        printk("svctest: restart gap %ums (limit 2000ms)\n",
               (unsigned int)gap);
        if (gap > 2000u) {
            printk("svctest: restart too slow\n");
            pass = 0;
        }
    }

    /* 正常退出的一次性服务：不得重启。
     * fdtest 是一个会自己收尾并 exit 0 的 ring3 程序，正好用来验证
     * "正常结束 ≠ 崩溃"这条分支。 */
    if (process_service_register("svctest-once", fdtest_blob, once_len,
                                 SAYLTER_CAP_FS, 3) != 0) {
        printk("svctest: FAIL (register one-shot service)\n");
        pass = 0;
    } else if (process_service_start("svctest-once") != 0) {
        printk("svctest: FAIL (start one-shot service)\n");
        pass = 0;
    } else {
        for (int round = 0; round < 200; round++) {
            process_service_poll();

            struct ProcServiceInfo snap[PROC_SVC_MAX];
            int cnt = process_service_count(snap, PROC_SVC_MAX);
            int idx = -1;
            for (int i = 0; i < cnt; i++) {
                if (svc_name_eq(snap[i].name, "svctest-once")) {
                    idx = i;
                    break;
                }
            }
            if (idx >= 0 && snap[idx].state == PROC_SVC_STOPPED) break;
            svc_wait_ms(20);
        }

        int count = process_service_count(info, PROC_SVC_MAX);
        for (int i = 0; i < count; i++) {
            if (!svc_name_eq(info[i].name, "svctest-once")) continue;
            if (info[i].starts != 1 || info[i].restarts != 0) {
                printk("svctest: one-shot starts=%u restarts=%u (expect 1/0)\n",
                       (unsigned int)info[i].starts,
                       (unsigned int)info[i].restarts);
                pass = 0;
            }
            if (info[i].state != PROC_SVC_STOPPED) {
                printk("svctest: one-shot state %d (expect STOPPED)\n",
                       info[i].state);
                pass = 0;
            }
            break;
        }
    }

    /* 自测结束后把两条记录归还服务表，避免占用真实服务的槽位。 */
    for (int i = 0; i < PROC_SVC_MAX; i++) {
        struct ProcService *s = &g_services[i];
        if (s->state == PROC_SVC_FREE) continue;
        if (!svc_name_eq(s->name, "svctest-crash") &&
            !svc_name_eq(s->name, "svctest-once")) {
            continue;
        }
        if (s->pid >= 0) {
            struct Process *p = proc_by_pid((uint32_t)s->pid);
            if (p) process_destroy(p);
            s->pid = -1;
        }
        s->state = PROC_SVC_FREE;
        s->name[0] = '\0';
        s->image = 0;
        s->image_len = 0;
        s->caps = 0;
        s->restarts = 0;
        s->failures = 0;
        s->starts = 0;
        s->restart_pending = 0;
        s->restart_at_ms = 0;
    }

    printk("svctest: service supervisor %s\n", pass ? "PASS" : "FAIL");
    return pass;
}

/* 通用入口：把一段内嵌扁平镜像加载成 ring3 进程并运行到退出。
 * 返回退出码；-1 = 子系统未就绪，-2 = 创建失败，-3 = 加载失败，
 * -4 = 用户态故障（内核已接管并回收进程）。 */
int process_run_blob(const char *name, const unsigned char *image, uint32_t len) {
    if (!g_ready || !image || len == 0) return -1;

    struct Process *p = process_create(name ? name : "blob", 0);
    if (!p) {
        printk("%s: create failed\n", name ? name : "blob");
        return -2;
    }
    if (!process_load_image(p, image, len)) {
        printk("%s: load image failed\n", name ? name : "blob");
        process_destroy(p);
        return -3;
    }

    p->user_rip = USER_BASE;
    g_crash.valid = 0;

    int status = process_run(p);
    int faulted = (p->state == PROC_FAULTED);
    if (faulted) {
        printk("%s: crashed vector=%u rip=0x%x cr2=0x%x\n",
               name ? name : "blob",
               (unsigned int)g_crash.vector,
               (unsigned int)g_crash.rip,
               (unsigned int)g_crash.cr2);
    }
    process_destroy(p);
    return faulted ? -4 : status;
}

/* 文件句柄闭环测试：先跑 ring3 程序验证 syscall 路径，
 * 再跑内核侧隔离自测验证两个进程的句柄互不影响。 */
int process_run_fdtest(void) {
    uint32_t len = (uint32_t)(fdtest_blob_end - fdtest_blob);

    int rc = process_run_blob("fdtest", fdtest_blob, len);
    if (rc != 0) {
        printk("fdtest: ring3 program failed (rc=%d)\n", rc);
        return 0;
    }
    return process_fd_selftest();
}

int process_run_usertest(void) {
    if (!g_ready) {
        printk("usertest: process subsystem not initialized\n");
        return 0;
    }    uint32_t len = (uint32_t)(userdemo_blob_end - userdemo_blob);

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


