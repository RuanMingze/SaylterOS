/* ============================================================
 * cpu.h - CPU 特性检测与 SSE/FPU 状态
 * ------------------------------------------------------------
 * 目标：
 *   - 启动时检测 SSE / SSE2 / SSE3 / SSSE3 / SSE4.1 / SSE4.2
 *   - 有 SSE 时打开 CR0/CR4 的 OSFXSR/OSXMMEXCPT，允许用户态使用
 *   - 进程切换时用 FXSAVE/FXRSTOR 保存 XMM 状态
 *   - 没有 SSE 的机器保持纯标量路径，不执行任何 SSE 指令
 * ============================================================ */

#ifndef CPU_H
#define CPU_H

#include <stdint.h>

/* 与 saylter_syscall.h 的 CPU_FEAT_* 位保持一致 */
void cpu_init(void);            /* BSP：检测 + 使能 SSE + 打印 */
void cpu_enable_sse_ap(void);   /* AP：只做 CR0/CR4 使能 */
int  cpu_sse_level(void);       /* 0..6，见 CPU_LEVEL_* */
uint32_t cpu_features(void);    /* CPU_FEAT_* 位掩码 */
const char *cpu_sse_name(void); /* "SSE4.2" / "SSE3" / "none" ... */

int  cpu_fpu_enabled(void);
void cpu_fpu_init(void *area);          /* fninit + fxsave 到 area */
void cpu_fpu_save(void *area);          /* fxsave */
void cpu_fpu_load(const void *area);    /* fxrstor */

/* 设置 IA32_GS_BASE。Windows PE 程序用 GS 访问 TEB（gs:0x30 = Self），
 * 运行 exe 的进程必须给它一个有效的 TEB，否则第一条 gs 访问就 #PF。 */
void cpu_set_gs_base(uint64_t base);

#endif /* CPU_H */
