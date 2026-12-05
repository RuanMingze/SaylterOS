/* ============================================================
 * saylter_syscall.h - 内核与 ring3 用户程序共享的系统调用 ABI
 * ------------------------------------------------------------
 * 这个文件必须保持"纯 C + 固定布局"：内核和用户程序各自编译，
 * 不能依赖任何一方独有的类型或宏。
 *
 * int 0x80 调用约定：
 *   rax = 调用号
 *   rdi, rsi, rdx, r10, r8, r9 = 参数
 *   rax = 返回值（负值表示错误）
 * ============================================================ */

#ifndef SAYLTER_SYSCALL_H
#define SAYLTER_SYSCALL_H

#include <stdint.h>

enum {
    SYS_EXIT       = 0,
    SYS_WRITE      = 1,
    SYS_GETPID     = 2,
    SYS_YIELD      = 3,
    SYS_PUTCHAR    = 4,
    SYS_FB_MAP     = 5,   /* rdi = struct SaylterFbInfo *，返回 0 = 成功 */
    SYS_INPUT_POLL = 6,   /* 返回下一个按键字符，0 = 当前无输入 */
    SYS_CPU_FEATURES = 7, /* 返回 CPU_FEAT_* 位掩码 */
    SYS_SBRK       = 8,   /* rdi = 需要增加的字节数，返回旧 brk，-1 = 失败 */
    SYS_UPTIME_MS  = 9,   /* 返回系统启动以来的毫秒数（单调递增） */
    SYS_CFG_SET    = 10,  /* rdi = key, rsi = value；0 = 成功，-1 = 不支持 */
    SYS_CFG_GET    = 11,  /* rdi = key, rsi = out, rdx = cap；返回长度或 -1 */
    SYS_PROG_NAME  = 12   /* rdi = out, rsi = cap；写入当前程序名，返回长度 */
};

/* SYS_CPU_FEATURES 返回位。用户程序据此选择 SSE4.2 / SSE3 / 标量实现。 */
#define CPU_FEAT_SSE    (1u << 0)
#define CPU_FEAT_SSE2   (1u << 1)
#define CPU_FEAT_SSE3   (1u << 2)
#define CPU_FEAT_SSSE3  (1u << 3)
#define CPU_FEAT_SSE41  (1u << 4)
#define CPU_FEAT_SSE42  (1u << 5)
#define CPU_FEAT_AVX    (1u << 6)

/* 最高可用代数：6=SSE4.2 ... 1=SSE，0=标量 */
static inline int saylter_sse_level(uint32_t f) {
    if (f & CPU_FEAT_SSE42) return 6;
    if (f & CPU_FEAT_SSE41) return 5;
    if (f & CPU_FEAT_SSSE3) return 4;
    if (f & CPU_FEAT_SSE3)  return 3;
    if (f & CPU_FEAT_SSE2)  return 2;
    if (f & CPU_FEAT_SSE)   return 1;
    return 0;
}

/* SYS_FB_MAP 的返回结构。内核写入用户地址空间，用户程序只读。 */
struct SaylterFbInfo {
    uint64_t va;        /* 帧缓冲在当前进程中的用户虚拟地址 */
    uint64_t size;      /* 映射大小（字节，页对齐） */
    uint32_t width;
    uint32_t height;
    uint32_t pitch;     /* 每行字节数 */
    uint32_t bpp;
};

#endif /* SAYLTER_SYSCALL_H */
