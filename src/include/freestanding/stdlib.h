/* ============================================================
 * freestanding/stdlib.h - 裸机目标的 <stdlib.h>
 * ------------------------------------------------------------
 * 只声明目标代码实际用到的少量函数；不提供 libc 实现。
 * 这个目录只加进目标代码的 include 路径（$cf）。
 * ============================================================ */

#ifndef SAYLTER_FREESTANDING_STDLIB_H
#define SAYLTER_FREESTANDING_STDLIB_H

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

void *malloc(size_t n);
void  free(void *p);
void *calloc(size_t n, size_t size);
void *realloc(void *p, size_t n);

void exit(int code);
void abort(void);

int  abs(int v);
long labs(long v);
int  atoi(const char *s);
long atol(const char *s);

#ifdef __cplusplus
}
#endif

#endif /* SAYLTER_FREESTANDING_STDLIB_H */
