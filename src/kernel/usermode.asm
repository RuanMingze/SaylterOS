; ============================================================
; usermode.asm - ring 3 入口 / 退出 / 系统调用 / 异常桩
; ------------------------------------------------------------
; 与 process.c 配合：
;   struct Process 的前 8 个字段偏移在这里硬编码，
;   process.c 用 _Static_assert 保证一致。
;
; 为什么放在内核 ELF 里而不是 pm.asm：
;   pm.asm 是 -f bin 独立镜像，长度上限只有 0x1600 字节，
;   再塞 TSS/系统调用入口会覆盖 VBE 缓冲区。内核 ELF 没有这个限制。
; ============================================================

[BITS 64]
default rel

section .text

extern exception_dispatch
extern syscall_dispatch
extern sched_timer
extern sched_timer_ipi
extern smp_tlb_ipi_handler
extern smp_ap_wake_handler

global process_enter
global process_enter_frame
global process_abort_to_kernel
global isr_syscall_entry
global isr_sched_timer
global isr_sched_ipi
global isr_tlb_ipi
global isr_ap_wake

; ---- struct Process 固定偏移 ----
%define P_KERNEL_RSP  0
%define P_CR3         8
%define P_KERNEL_CR3  16
%define P_USER_RIP    24
%define P_USER_RSP    32
%define P_USER_RFLAGS 40
%define P_USER_CS     48
%define P_USER_SS     56

; ============================================================
; int process_enter(struct Process *p)
; ------------------------------------------------------------
; 在调用者的内核栈上压入 iretq 帧并切到 ring 3。
; 用户态结束时不会正常返回到这里，而是由
; process_abort_to_kernel() 恢复下面保存的内核栈并 ret，
; 因此 process_enter 的 C 调用者能拿到退出码。
; ============================================================
process_enter:
    push rbp
    push rbx
    push r12
    push r13
    push r14
    push r15
    mov [rcx + P_KERNEL_RSP], rsp

    mov rax, [rcx + P_CR3]
    mov cr3, rax

    ; 用户态数据段。64 位模式下段基址被忽略，但 DPL 检查仍然生效：
    ; 继续用 0x20（DPL0）会在用户态访问数据时触发 #GP。
    mov ax, 0x2B
    mov ds, ax
    mov es, ax

    push qword [rcx + P_USER_SS]
    push qword [rcx + P_USER_RSP]
    push qword [rcx + P_USER_RFLAGS]
    push qword [rcx + P_USER_CS]
    push qword [rcx + P_USER_RIP]

    ; 用户程序从干净的寄存器状态开始（iretq 不恢复通用寄存器，
    ; 不清零会把内核当前的 GPR 值泄漏给用户态）。
    xor eax, eax
    xor ebx, ebx
    xor ecx, ecx
    xor edx, edx
    xor esi, esi
    xor edi, edi
    xor ebp, ebp
    xor r8d, r8d
    xor r9d, r9d
    xor r10d, r10d
    xor r11d, r11d
    xor r12d, r12d
    xor r13d, r13d
    xor r14d, r14d
    xor r15d, r15d
    iretq

; ============================================================
process_enter_frame:
    push rbp
    push rbx
    push r12
    push r13
    push r14
    push r15
    mov [rcx + P_KERNEL_RSP], rsp

    mov rax, [rcx + P_CR3]
    mov cr3, rax

    mov ax, 0x2B
    mov ds, ax
    mov es, ax

    mov rsp, rdx
    jmp sched_resume_frame

; void process_abort_to_kernel(struct Process *p, int status)
; ------------------------------------------------------------
; 从系统调用或异常上下文直接终止当前进程：
;   1. 切回内核 CR3
;   2. 恢复 process_enter 保存的内核栈
;   3. 弹出 callee-saved 寄存器，ret 回到 process_enter 的调用者
; status 通过 rax 返回给 process_run。
; 不返回。
; ============================================================
process_abort_to_kernel:
    mov rax, [rcx + P_KERNEL_CR3]
    mov cr3, rax

    mov ax, 0x20
    mov ds, ax
    mov es, ax

    mov rsp, [rcx + P_KERNEL_RSP]
    mov rax, rdx

    pop r15
    pop r14
    pop r13
    pop r12
    pop rbx
    pop rbp
    sti
    ret

; ============================================================
; 系统调用入口：int 0x80（DPL=3，64 位中断门）
; CPU 压入：ss, rsp, rflags, cs, rip
; ============================================================
isr_syscall_entry:
    push r15
    push r14
    push r13
    push r12
    push r11
    push r10
    push r9
    push r8
    push rbp
    push rdi
    push rsi
    push rdx
    push rcx
    push rbx
    push rax

    mov rbp, rsp
    and rsp, -16
    sub rsp, 32
    mov rcx, rbp
    call syscall_dispatch
    mov rsp, rbp

    ; C 返回新进程的内核栈帧指针（0 = 原样返回）。
    ; 每颗 CPU 各自返回自己的帧，避免 SMP 下共享全局变量。
    test rax, rax
    jnz .sc_switch

    pop rax
    pop rbx
    pop rcx
    pop rdx
    pop rsi
    pop rdi
    pop rbp
    pop r8
    pop r9
    pop r10
    pop r11
    pop r12
    pop r13
    pop r14
    pop r15
    iretq

.sc_switch:
    mov rsp, rax
    jmp sched_resume_frame

; ============================================================
; 异常入口
; ------------------------------------------------------------
; 有硬件错误码的向量不补 push，无错误码的补 0，保证所有异常
; 的栈帧布局统一：
;   [GPR x15][vec][err][rip][cs][rflags][rsp][ss]
; 这样 C 侧只需要一个 struct ExcFrame。
; ============================================================

%macro EXC_NOERR 1
global isr_ex%1
isr_ex%1:
    push qword 0
    push qword %1
    jmp exc_common
%endmacro

%macro EXC_ERR 1
global isr_ex%1
isr_ex%1:
    push qword %1
    jmp exc_common
%endmacro

EXC_NOERR 0
EXC_NOERR 1
EXC_NOERR 2
EXC_NOERR 3
EXC_NOERR 4
EXC_NOERR 5
EXC_NOERR 6
EXC_NOERR 7
EXC_ERR   8
EXC_NOERR 9
EXC_ERR   10
EXC_ERR   11
EXC_ERR   12
EXC_ERR   13
EXC_ERR   14
EXC_NOERR 15
EXC_NOERR 16
EXC_ERR   17
EXC_NOERR 18
EXC_NOERR 19
EXC_NOERR 20
EXC_ERR   21
EXC_NOERR 22
EXC_NOERR 23
EXC_NOERR 24
EXC_NOERR 25
EXC_NOERR 26
EXC_NOERR 27
EXC_NOERR 28
EXC_ERR   29
EXC_ERR   30
EXC_NOERR 31

exc_common:
    push r15
    push r14
    push r13
    push r12
    push r11
    push r10
    push r9
    push r8
    push rbp
    push rdi
    push rsi
    push rdx
    push rcx
    push rbx
    push rax

    mov rbp, rsp
    and rsp, -16
    sub rsp, 32
    mov rcx, rbp
    call exception_dispatch
    mov rsp, rbp

    ; C 返回新进程内核栈帧指针（0 = 继续当前进程）。
    test rax, rax
    jnz .ex_switch

    pop rax
    pop rbx
    pop rcx
    pop rdx
    pop rsi
    pop rdi
    pop rbp
    pop r8
    pop r9
    pop r10
    pop r11
    pop r12
    pop r13
    pop r14
    pop r15
    add rsp, 16
    iretq

.ex_switch:
    mov rsp, rax
    jmp sched_resume_frame

; ============================================================
; 定时器抢占入口（IRQ0）
; ------------------------------------------------------------
; 与异常共用 ExcFrame 布局；C 侧 sched_timer 返回目标进程的
; 内核栈帧指针（0 = 不切换）。
; ============================================================
isr_sched_timer:
    push qword 0
    push qword 0x20
    jmp sched_timer_common

; AP 由 BSP 通过 0xF3 IPI 驱动的抢占入口（没有 PIC EOI）
isr_sched_ipi:
    push qword 0
    push qword 0xF3
    jmp sched_ipi_common

sched_timer_common:
    push r15
    push r14
    push r13
    push r12
    push r11
    push r10
    push r9
    push r8
    push rbp
    push rdi
    push rsi
    push rdx
    push rcx
    push rbx
    push rax

    mov rbp, rsp
    and rsp, -16
    sub rsp, 32
    mov rcx, rbp
    call sched_timer
    mov rsp, rbp

    test rax, rax
    jnz .tm_switch

    pop rax
    pop rbx
    pop rcx
    pop rdx
    pop rsi
    pop rdi
    pop rbp
    pop r8
    pop r9
    pop r10
    pop r11
    pop r12
    pop r13
    pop r14
    pop r15
    add rsp, 16
    iretq

.tm_switch:
    mov rsp, rax
    jmp sched_resume_frame

sched_ipi_common:
    push r15
    push r14
    push r13
    push r12
    push r11
    push r10
    push r9
    push r8
    push rbp
    push rdi
    push rsi
    push rdx
    push rcx
    push rbx
    push rax

    mov rbp, rsp
    and rsp, -16
    sub rsp, 32
    mov rcx, rbp
    call sched_timer_ipi
    mov rsp, rbp

    test rax, rax
    jnz .ip_switch

    pop rax
    pop rbx
    pop rcx
    pop rdx
    pop rsi
    pop rdi
    pop rbp
    pop r8
    pop r9
    pop r10
    pop r11
    pop r12
    pop r13
    pop r14
    pop r15
    add rsp, 16
    iretq

.ip_switch:
    mov rsp, rax
    jmp sched_resume_frame

; ============================================================
; AP 并行池唤醒 IPI（0xF0）：仅做 LAPIC EOI。
; 不 EOI 会让 LAPIC 的 ISR 位一直挂起，后续同优先级 IPI 全部
; 被阻塞（表现为 AP 只响应第一次唤醒）。
; ============================================================
isr_ap_wake:
    push rax
    push rcx
    push rdx
    push rsi
    push rdi
    push rbp
    push r8
    push r9
    push r10
    push r11
    mov rbp, rsp
    and rsp, -16
    sub rsp, 32
    call smp_ap_wake_handler
    mov rsp, rbp
    pop r11
    pop r10
    pop r9
    pop r8
    pop rbp
    pop rdi
    pop rsi
    pop rdx
    pop rcx
    pop rax
    iretq

; ============================================================
; TLB shootdown IPI（0xF1）：保存现场后调用 C 处理函数
; ============================================================
isr_tlb_ipi:
    push qword 0
    push qword 0xF1
    push r15
    push r14
    push r13
    push r12
    push r11
    push r10
    push r9
    push r8
    push rbp
    push rdi
    push rsi
    push rdx
    push rcx
    push rbx
    push rax

    mov rbp, rsp
    and rsp, -16
    sub rsp, 32
    call smp_tlb_ipi_handler
    mov rsp, rbp

    pop rax
    pop rbx
    pop rcx
    pop rdx
    pop rsi
    pop rdi
    pop rbp
    pop r8
    pop r9
    pop r10
    pop r11
    pop r12
    pop r13
    pop r14
    pop r15
    add rsp, 16
    iretq

; sched_switch_to() 在目标进程内核栈上准备好的完整帧：
;   rax..r15, vec, err, rip, cs, rflags, rsp, ss
sched_resume_frame:
    pop rax
    pop rbx
    pop rcx
    pop rdx
    pop rsi
    pop rdi
    pop rbp
    pop r8
    pop r9
    pop r10
    pop r11
    pop r12
    pop r13
    pop r14
    pop r15
    add rsp, 16
    iretq
