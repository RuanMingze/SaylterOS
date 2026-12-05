/* ============================================================
 * samples/pe/clock.c - EXE 兼容 Phase 1 的"简易时钟应用"
 * ------------------------------------------------------------
 * 编译：
 *   gcc -O2 -o clock.exe samples\pe\clock.c
 * 运行：
 *   runexe C:\system\apps\clock.exe
 *
 * 只依赖 printf / Sleep / time，用来验证长时间循环、异步 Sleep
 * 和 CRT 启动代码在 SaylterOS 上都能正常工作。
 * ============================================================ */

#include <stdio.h>
#include <time.h>
#include <windows.h>

int main(void) {
    printf("SaylterOS PE clock (10 ticks)\n");
    for (int i = 0; i < 10; i++) {
        long t = (long)time(0);
        int hh = (int)((t / 3600) % 24);
        int mm = (int)((t / 60) % 60);
        int ss = (int)(t % 60);
        printf("[%02d:%02d:%02d] uptime=%llu ms\n",
               hh, mm, ss, (unsigned long long)GetTickCount64());
        Sleep(500);
    }
    printf("clock done\n");
    return 0;
}
