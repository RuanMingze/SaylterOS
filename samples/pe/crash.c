/* ============================================================
 * samples/pe/crash.c - EXE 兼容 Phase 1 的崩溃隔离验证
 * ------------------------------------------------------------
 * 故意写空指针：应当只杀死这个 ring3 进程，内核与 shell 继续运行，
 * 不出现蓝屏。编译/运行：
 *   gcc -O2 -o crash.exe samples\pe\crash.c
 *   runexe C:\system\apps\crash.exe
 * ============================================================ */

#include <stdio.h>

int main(void) {
    printf("crash test: about to write to a null pointer\n");
    volatile int *p = (volatile int *)0x10;
    *p = 1;
    printf("unreachable\n");
    return 0;
}
