/* ============================================================
 * cpu.c - CPU 特性检测 / SSE 使能 / FPU 上下文
 * ------------------------------------------------------------
 * 内核本身仍然用 -mno-sse 编译：这样中断处理、调度器等内核路径
 * 不会隐式使用 XMM 寄存器，也就不需要在每个中断入口保存 XMM。
 * SSE 只对 ring3 用户程序开放，切换进程时显式 FXSAVE/FXRSTOR。
 *
 * 降级策略：
 *   - SSE4.2 -> SSE4.1 -> SSSE3 -> SSE3 -> SSE2 -> SSE -> 标量
 *   - 用户程序通过 SYS_CPU_FEATURES 查询，再选择对应实现。
 * ============================================================ */

#include <stdint.h>
#include "cpu.h"
#include "saylter_syscall.h"

extern void kserial_puts(const char *s);
extern void kserial_hex32(uint32_t v);

static uint32_t g_features;
static int g_sse_level;
static int g_fpu_ready;

static void cpuid1(uint32_t leaf, uint32_t *a, uint32_t *b,
                   uint32_t *c, uint32_t *d) {
    __asm__ volatile ("cpuid"
                      : "=a"(*a), "=b"(*b), "=c"(*c), "=d"(*d)
                      : "a"(leaf), "c"(0));
}

static void cpu_enable_sse_hw(void) {
    if (!(g_features & CPU_FEAT_SSE)) {
        return;
    }
    uint64_t cr0;
    __asm__ volatile ("mov %%cr0, %0" : "=r"(cr0));
    cr0 &= ~((1ull << 2) | (1ull << 3));   /* 清 EM / TS */
    cr0 |= (1ull << 1);                    /* MP */
    __asm__ volatile ("mov %0, %%cr0" : : "r"(cr0) : "memory");

    uint64_t cr4;
    __asm__ volatile ("mov %%cr4, %0" : "=r"(cr4));
    cr4 |= (1ull << 9) | (1ull << 10);     /* OSFXSR | OSXMMEXCPT */
    __asm__ volatile ("mov %0, %%cr4" : : "r"(cr4) : "memory");

    __asm__ volatile ("fninit" ::: "memory");
    g_fpu_ready = 1;
}

void cpu_init(void) {
    uint32_t a, b, c, d;
    cpuid1(1, &a, &b, &c, &d);

    uint32_t f = 0;
    if (d & (1u << 25)) f |= CPU_FEAT_SSE;
    if (d & (1u << 26)) f |= CPU_FEAT_SSE2;
    if (c & (1u << 0))  f |= CPU_FEAT_SSE3;
    if (c & (1u << 9))  f |= CPU_FEAT_SSSE3;
    if (c & (1u << 19)) f |= CPU_FEAT_SSE41;
    if (c & (1u << 20)) f |= CPU_FEAT_SSE42;
    if (c & (1u << 28)) f |= CPU_FEAT_AVX;

    g_features = f;

    if (f & CPU_FEAT_SSE42)      g_sse_level = 6;
    else if (f & CPU_FEAT_SSE41) g_sse_level = 5;
    else if (f & CPU_FEAT_SSSE3) g_sse_level = 4;
    else if (f & CPU_FEAT_SSE3)  g_sse_level = 3;
    else if (f & CPU_FEAT_SSE2)  g_sse_level = 2;
    else if (f & CPU_FEAT_SSE)   g_sse_level = 1;
    else                         g_sse_level = 0;

    cpu_enable_sse_hw();

    kserial_puts("[CPU] SSE level=");
    kserial_puts(cpu_sse_name());
    kserial_puts(" features=0x");
    kserial_hex32(f);
    kserial_puts("\r\n");
}

void cpu_enable_sse_ap(void) {
    /* AP 不需要重新探测（BSP 已填 g_features），只做硬件使能。 */
    if (!g_features) {
        uint32_t a, b, c, d;
        cpuid1(1, &a, &b, &c, &d);
        if (d & (1u << 25)) g_features |= CPU_FEAT_SSE;
        if (d & (1u << 26)) g_features |= CPU_FEAT_SSE2;
    }
    cpu_enable_sse_hw();
}

int cpu_sse_level(void) {
    return g_sse_level;
}

uint32_t cpu_features(void) {
    return g_features;
}

const char *cpu_sse_name(void) {
    switch (g_sse_level) {
    case 6: return "SSE4.2";
    case 5: return "SSE4.1";
    case 4: return "SSSE3";
    case 3: return "SSE3";
    case 2: return "SSE2";
    case 1: return "SSE";
    default: return "none";
    }
}

int cpu_fpu_enabled(void) {
    return g_fpu_ready;
}

void cpu_fpu_init(void *area) {
    if (!g_fpu_ready || !area) return;
    __asm__ volatile ("fninit" ::: "memory");
    __asm__ volatile ("fxsave (%0)" : : "r"(area) : "memory");
}

void cpu_fpu_save(void *area) {
    if (!g_fpu_ready || !area) return;
    __asm__ volatile ("fxsave (%0)" : : "r"(area) : "memory");
}

void cpu_fpu_load(const void *area) {
    if (!g_fpu_ready || !area) return;
    __asm__ volatile ("fxrstor (%0)" : : "r"(area) : "memory");
}

void cpu_set_gs_base(uint64_t base) {
    uint32_t lo = (uint32_t)base;
    uint32_t hi = (uint32_t)(base >> 32);
    __asm__ volatile ("wrmsr" : : "c"(0xC0000101u), "a"(lo), "d"(hi) : "memory");
}
