/* ============================================================
 * rcd.ld - 远程控制被控端的 Ring3 链接脚本
 * ------------------------------------------------------------
 * 与 slyzd.ld 相同：镜像固定加载到 USER_BASE
 * (0x400000000000)，使用 large 代码模型避免 ±2GB 重定位。
 * ============================================================ */

ENTRY(_start)

SECTIONS
{
    . = 0x400000000000;

    .text : ALIGN(16) {
        *(.text.start)
        *(.text*)
    }

    .rodata : ALIGN(16) {
        *(.rodata*)
    }

    .data : ALIGN(16) {
        *(.data*)
    }

    __bss_start = .;
    .bss : ALIGN(16) {
        *(.bss*)
        *(COMMON)
    }
    __bss_end = .;

    /DISCARD/ : {
        *(.eh_frame*)
        *(.note*)
        *(.comment*)
    }
}
