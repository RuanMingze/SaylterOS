/* sited.ld - 静态网站服务的 Ring3 链接脚本 */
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
