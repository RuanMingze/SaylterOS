/* ============================================================
 * clock.c - 单调时钟（PIT 校准 TSC）
 * ------------------------------------------------------------
 * 校准思路：PIT 通道 0 的输入时钟是晶体级准确的 1.193182 MHz，
 * 而 TSC 的频率随 CPU 型号变化。先用 PIT 的计数增量圈定一个
 * 20 ms 的时间窗，同时读 TSC，两者相除就得到"每微秒多少个 TSC
 * 周期"；之后只用 TSC 换算，不再碰 PIT。
 *
 * 为什么不等 sched 把 PIT 改成 1 kHz 之后再校准：改成 1 kHz 后
 * 16 位计数器每 1 ms 就回绕一次，虽然本文件的采样循环足够快
 * （每圈几条端口指令），但校准窗口越大越稳。内核入口处 PIT 还是
 * BIOS 留下的默认分频（65536，约 55 ms 一圈），是最干净的时机。
 * ============================================================ */

#include "clock.h"
#include "io.h"

#define CLOCK_WINDOW_US 20000u   /* 校准窗口：20 ms */

static uint64_t g_tsc_per_us = 0;   /* 每微秒的 TSC 周期数 */
static uint64_t g_tsc_base = 0;     /* 计时原点（校准结束时刻） */
static int      g_ready = 0;

static inline uint64_t clock_rdtsc(void) {
    uint32_t lo;
    uint32_t hi;
    __asm__ volatile ("rdtsc" : "=a"(lo), "=d"(hi));
    return ((uint64_t)hi << 32) | (uint64_t)lo;
}

/* latch 通道 0 并读回 16 位计数值。
 * 0x43 写 0x00 = 通道 0、先低后高、锁存当前值；随后两次读 0x40。 */
static uint16_t clock_pit_latch(void) {
    outb(0x43, 0x00);
    uint8_t lo = inb(0x40);
    uint8_t hi = inb(0x40);
    return (uint16_t)((uint16_t)lo | ((uint16_t)hi << 8));
}

/* 保存并关闭中断，返回原 RFLAGS。校准期间不希望被 ISR 拉长窗口。 */
static uint64_t clock_irq_save(void) {
    uint64_t flags;
    __asm__ volatile ("pushfq; popq %0; cli" : "=r"(flags) :: "memory");
    return flags;
}

static void clock_irq_restore(uint64_t flags) {
    __asm__ volatile ("pushq %0; popfq" :: "r"(flags) : "memory", "cc");
}

void clock_init(void) {
    if (g_ready) return;

    uint64_t flags = clock_irq_save();

    /* 累计 CLOCK_WINDOW_US 微秒的 PIT 输入周期。
     * 每圈只做一次 latch 读取，耗时微秒级，远小于任何分频下的
     * 回绕周期（最坏 1 kHz 分频也有 1 ms），uint16 差值不会漏圈。 */
    uint32_t target = (uint32_t)(((uint64_t)CLOCK_PIT_HZ * CLOCK_WINDOW_US) / 1000000u);
    if (target == 0) target = CLOCK_PIT_HZ / 50u;   /* 兜底：1.19MHz/50 ≈ 20ms */

    uint16_t last = clock_pit_latch();
    uint32_t ticks = 0;
    uint64_t tsc0 = clock_rdtsc();

    while (ticks < target) {
        uint16_t cur = clock_pit_latch();
        ticks += (uint16_t)((uint16_t)last - cur);
        last = cur;
    }

    uint64_t delta = clock_rdtsc() - tsc0;

    uint64_t per_us = delta / CLOCK_WINDOW_US;
    if (per_us == 0) per_us = 1;          /* 极端情况下避免除零 */

    g_tsc_per_us = per_us;
    g_tsc_base = clock_rdtsc();
    g_ready = 1;

    clock_irq_restore(flags);
}

uint64_t clock_tsc(void) {
    return clock_rdtsc();
}

int clock_is_ready(void) {
    return g_ready;
}

uint32_t clock_ms(void) {
    if (!g_ready) clock_init();
    return (uint32_t)((clock_rdtsc() - g_tsc_base) / g_tsc_per_us / 1000u);
}

uint32_t clock_us(void) {
    if (!g_ready) clock_init();
    return (uint32_t)((clock_rdtsc() - g_tsc_base) / g_tsc_per_us);
}

uint64_t clock_100ns(void) {
    if (!g_ready) clock_init();

    /* 先拆整数与余数再缩放：rem < g_tsc_per_us（几十万量级），
     * rem * 1000 不会溢出，同时避免 cycles * 1000 在大运行时长下爆掉。 */
    uint64_t cycles = clock_rdtsc() - g_tsc_base;
    uint64_t us = cycles / g_tsc_per_us;
    uint64_t rem = cycles % g_tsc_per_us;
    return us * 1000ull + (rem * 1000ull) / g_tsc_per_us;
}
