/* SaylterOS Kernel Linker Script (x86_64)
 * 支持 ACPICA 之后的布局（内核镜像上限 3MB，堆 6MB）
 *
 * 物理内存布局：
 *   0x00010000 - 0x0009FFFF  引导（MBR / stage2 / pm.bin）
 *   0x00060000 - 0x00060FFF  64 位 IDT（pm.asm 运行时填充）
 *   0x00070000 - 0x00075FFF  页表（pm.asm 运行时填充）
 *   0x00100000 - 0x003F0000  内核镜像 .text/.rodata/.data/.reloc（上限 3MB）
 *   0x003F0000 - 0x00400000  内核初始栈顶（rsp = 0x3FF000，向下增长）
 *   0x00400000 - 0x00A00000  内核堆（mem.c，6MB）
 *   0x00A00000 - 0x01600000  VBE 扫描缓冲（12MB，两块 1600x900 双缓冲）
 *   0x01600000 - 0x01800000  内核 .bss（硬上限 24MB，之上是模块竞技场）
 *
 * 内核镜像必须留在 1MB 以上：640KB 传统内存已被 boot/stage2/pm 与
 * VGA/BIOS 区占满，装不下带 AML 解释器的内核。
 * .bss 必须放在扫描缓冲之上：1600x1200 的扫描缓冲占 7.68MB，
 * 若 BSS 与扫描缓冲重叠，会被逐帧像素写入整片清零，
 * 表现为文件系统对象/账户表随机丢失。
 *
 * 12MB 而不是 8MB 的原因：SGDS 双缓冲需要两块 1600x900x4 = 5.76MB
 * 的扫描面（合计 11.52MB）。BSS 起点相应后移到 22MB，仍给 [22MB, 24MB)
 * 留 2MB 增长空间——24MB 是 vm.c 模块竞技场的硬边界，不能再往上让。
 */

ENTRY(_start)

SECTIONS {
    . = 0x100000;

    .text ALIGN(16) : {
        *(.multiboot)
        *(.text*)
    }

    .rodata ALIGN(16) : {
        *(.rodata*)
        *(.rdata*)          /* MinGW const 大数组在这里 */
        *(.rdata$*)         /* MinGW 子段 */
    }

    .data ALIGN(16) : {
        *(.data*)
    }

    /* PE 重定位段：基址固定，运行时不需要。显式放在低地址，
     * 避免它被排到高位 BSS 之后把 kernel.bin 撑到几十 MB。 */
    .reloc ALIGN(16) : {
        *(.reloc)
    }

    /* BSS 固定在 22MB，位于 12MB 扫描缓冲之后 */
    _bss_start = 0x01600000;
    .bss _bss_start (NOLOAD) : {
        *(.bss*)
        *(COMMON)
    }
    _bss_end = .;

    end = .;
}
