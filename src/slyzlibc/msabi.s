/* ============================================================
 * msabi.s - 模块入口与内核 API 转发
 * ------------------------------------------------------------
 * 历史背景：这个文件原本是 Win64(MS) 与 SysV 之间的调用桥，
 * 因为内核曾用 -mabi=ms 编译，而 musl/port 层用 x86_64-elf
 * gcc 编译（SysV）。内核主体已经统一到 System V AMD64 ABI，
 * 两侧的整型参数寄存器完全一致（rdi, rsi, rdx, rcx, r8, r9），
 * 因此这里的桥接退化成"只做函数指针跳转"的薄壳：
 *
 *   - 模块入口：内核按 SysV 把 SlysKernelApi* 放在 rdi；
 *   - API 转发：fn 是第一个参数（rdi），其余参数已经在
 *     rsi/rdx/rcx/r8/r9 上，只需整体左移一位再跳到 fn。
 *
 * 不再需要 shadow space，也不再需要跨 ABI 的 XMM 处理。
 * ============================================================ */

    .text

/* ------------------------------------------------------------
 * 模块导出入口：内核按 SysV ABI 把 SlysKernelApi* 放在 rdi。
 * ------------------------------------------------------------ */
    .globl slyzposix_entry
    .type  slyzposix_entry,@function
slyzposix_entry:
    jmp  slyz_entry_sysv
    .size slyzposix_entry, .-slyzposix_entry

/* long __slyz_api_call1(const void *fn, long a1) */
    .globl __slyz_api_call0
    .type  __slyz_api_call0,@function
__slyz_api_call0:
    jmp *%rdi
    .size __slyz_api_call0, .-__slyz_api_call0

/* long __slyz_api_call1(const void *fn, long a1) */
    .globl __slyz_api_call1
    .type  __slyz_api_call1,@function
__slyz_api_call1:
    movq %rdi, %rax
    movq %rsi, %rdi
    jmp  *%rax
    .size __slyz_api_call1, .-__slyz_api_call1

/* long __slyz_api_call2(const void *fn, long a1, long a2) */
    .globl __slyz_api_call2
    .type  __slyz_api_call2,@function
__slyz_api_call2:
    movq %rdi, %rax
    movq %rsi, %rdi
    movq %rdx, %rsi
    jmp  *%rax
    .size __slyz_api_call2, .-__slyz_api_call2

/* long __slyz_api_call3(const void *fn, long a1, long a2, long a3) */
    .globl __slyz_api_call3
    .type  __slyz_api_call3,@function
__slyz_api_call3:
    movq %rdi, %rax
    movq %rsi, %rdi
    movq %rdx, %rsi
    movq %rcx, %rdx
    jmp  *%rax
    .size __slyz_api_call3, .-__slyz_api_call3

/* long __slyz_api_call4(const void *fn, long a1..a4) */
    .globl __slyz_api_call4
    .type  __slyz_api_call4,@function
__slyz_api_call4:
    movq %rdi, %rax
    movq %rsi, %rdi
    movq %rdx, %rsi
    movq %rcx, %rdx
    movq %r8,  %rcx
    jmp  *%rax
    .size __slyz_api_call4, .-__slyz_api_call4

/* long __slyz_api_call5(const void *fn, long a1..a5) */
    .globl __slyz_api_call5
    .type  __slyz_api_call5,@function
__slyz_api_call5:
    movq %rdi, %rax
    movq %rsi, %rdi
    movq %rdx, %rsi
    movq %rcx, %rdx
    movq %r8,  %rcx
    movq %r9,  %r8
    jmp  *%rax
    .size __slyz_api_call5, .-__slyz_api_call5

/* long __slyz_api_call6(const void *fn, long a1..a6)
 * a6 在入口的 [rsp+8]。jmp 不改变栈指针，callee 看到的第 7 个
 * 参数位置同样是 [rsp+8]，所以直接把它挪到 r9 即可。 */
    .globl __slyz_api_call6
    .type  __slyz_api_call6,@function
__slyz_api_call6:
    movq %rdi, %rax
    movq 8(%rsp), %r9
    movq %rsi, %rdi
    movq %rdx, %rsi
    movq %rcx, %rdx
    movq %r8,  %rcx
    jmp  *%rax
    .size __slyz_api_call6, .-__slyz_api_call6

    .section .note.GNU-stack,"",@progbits
