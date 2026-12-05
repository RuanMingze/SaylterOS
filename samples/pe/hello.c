/* ============================================================
 * samples/pe/hello.c - EXE 兼容 Phase 1 冒烟测试
 * ------------------------------------------------------------
 * 用 Windows 版 ucrt64 gcc 正常编译（不是交叉编译到 SaylterOS）：
 *   gcc -O2 -o hello.exe samples\pe\hello.c
 * 然后在系统里执行：
 *   runexe                       （运行内嵌副本）
 *   runexe C:\system\apps\hello.exe
 *
 * 它依赖真实的 Windows CRT 启动代码与 libc/kernel32：
 * printf / malloc / free / Sleep / GetTickCount64 / time。
 * ============================================================ */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <windows.h>

int main(void) {
    printf("SaylterOS PE64 compatibility runtime\n");
    printf("hello from a Windows-compiled PE, tick=%llu ms\n",
           (unsigned long long)GetTickCount64());

    char *p = (char *)malloc(64);
    if (p) {
        strcpy(p, "malloc/strcpy work");
        printf("  %s @ %p\n", p, (void *)p);
        free(p);
    }

    printf("  int=%d hex=%08x str=%s\n", 1234, 0xBEEF, "ok");

    for (int i = 0; i < 3; i++) {
        printf("  tick %d at %llu ms\n", i, (unsigned long long)GetTickCount64());
        Sleep(200);
    }

    long t = (long)time(0);
    printf("  time()=%ld\n", t);
    printf("bye, uptime=%llu ms\n", (unsigned long long)GetTickCount64());
    return 0;
}
