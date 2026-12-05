/* ============================================================
 * freestanding/string.h - 裸机目标的 <string.h>
 * ------------------------------------------------------------
 * x86_64-elf / i686-elf 工具链不自带 libc 头文件；内核、驱动、
 * .slys 模块只使用一组固定的字符串/内存函数，这里给出声明。
 * 实现由各目标自己提供：
 *   - 内核：mem.c 等
 *   - vizcormin：vc_runtime.c
 *
 * 注意：这个目录只加进目标代码的 include 路径（$cf），
 * 不会污染用 ucrt64 gcc 编译的 Windows 主机工具。
 * ============================================================ */

#ifndef SAYLTER_FREESTANDING_STRING_H
#define SAYLTER_FREESTANDING_STRING_H

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

void *memcpy(void *dst, const void *src, size_t n);
void *memmove(void *dst, const void *src, size_t n);
void *memset(void *dst, int c, size_t n);
int   memcmp(const void *a, const void *b, size_t n);
void *memchr(const void *s, int c, size_t n);

size_t strlen(const char *s);
int    strcmp(const char *a, const char *b);
int    strncmp(const char *a, const char *b, size_t n);
char  *strcpy(char *dst, const char *src);
char  *strncpy(char *dst, const char *src, size_t n);
char  *strcat(char *dst, const char *src);
char  *strncat(char *dst, const char *src, size_t n);
char  *strchr(const char *s, int c);
char  *strrchr(const char *s, int c);
char  *strstr(const char *haystack, const char *needle);

#ifdef __cplusplus
}
#endif

#endif /* SAYLTER_FREESTANDING_STRING_H */
