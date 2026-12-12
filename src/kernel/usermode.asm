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
; struct UserContext ctx 的偏移（process.c 用 offsetof 静态断言）。
; 字段顺序：rax,rbx,rcx,rdx,rsi,rdi,rbp,r8..r15,rip,cs,rflags,rsp,ss
%define P_CTX         128
%define CTX_RAX       (P_CTX + 0*8)
%define CTX_RBX       (P_CTX + 1*8)
%define CTX_RCX       (P_CTX + 2*8)
%define CTX_RDX       (P_CTX + 3*8)
%define CTX_RSI       (P_CTX + 4*8)
%define CTX_RDI       (P_CTX + 5*8)
%define CTX_RBP       (P_CTX + 6*8)
%define CTX_R8        (P_CTX + 7*8)
%define CTX_R9        (P_CTX + 8*8)
%define CTX_R10       (P_CTX + 9*8)
%define CTX_R11       (P_CTX + 10*8)
%define CTX_R12       (P_CTX + 11*8)
%define CTX_R13       (P_CTX + 12*8)
%define CTX_R14       (P_CTX + 13*8)
%define CTX_R15       (P_CTX + 14*8)

; ============================================================
; int process_enter(struct Process *p)
; ------------------------------------------------------------
; System V AMD64 ABI：第一个参数在 rdi。
; 在调用者的内核栈上压入 iretq 帧并切到 ring 3。
; 用户态结束时不会正常返回到这里，而是由
; process_abort_to_kernel() 恢复下面保存的内核栈并 ret，
; 因此 process_enter 的 C 调用者能拿到退出码。
; ============================================================
process_enter:
    push rbp
    push rbx
    push rdi
    push rsi
    push r12
    push r13
    push r14
    push r15
    mov [rdi + P_KERNEL_RSP], rsp

    mov rax, [rdi + P_CR3]
    mov cr3, rax

    ; 用户态数据段。64 位模式下段基址被忽略，但 DPL 检查仍然生效：
    ; 继续用 0x20（DPL0）会在用户态访问数据时触发 #GP。
    mov ax, 0x2B
    mov ds, ax
    mov es, ax

    push qword [rdi + P_USER_SS]
    push qword [rdi + P_USER_RSP]
    push qword [rdi + P_USER_RFLAGS]
    push qword [rdi + P_USER_CS]
    push qword [rdi + P_USER_RIP]

    ; 用户程序从"上次让出时的完整寄存器上下文"继续：
    ; iretq 不恢复通用寄存器，而服务进程会在任意指令中间被时间片
    ; 抢占（例如字符串循环把指针放在 r8），重新进入时必须把
    ; callee-saved 与 caller-saved 一起恢复；只恢复 rbp/rbx 会让
    ; 循环里的指针变成 0，下一次解引用直接缺页。
    ; 首次进入时 ctx 全 0，等价于旧版"清零寄存器"的语义。
    mov r11, rdi
    mov rax, [r11 + CTX_RAX]
    mov rbx, [r11 + CTX_RBX]
    mov rdx, [r11 + CTX_RDX]
    mov rsi, [r11 + CTX_RSI]
    mov rdi, [r11 + CTX_RDI]
    mov rbp, [r11 + CTX_RBP]
    mov r8,  [r11 + CTX_R8]
    mov r9,  [r11 + CTX_R9]
    mov r10, [r11 + CTX_R10]
    mov r12, [r11 + CTX_R12]
    mov r13, [r11 + CTX_R13]
    mov r14, [r11 + CTX_R14]
    mov r15, [r11 + CTX_R15]
    mov rcx, [r11 + CTX_RCX]
    mov r11, [r11 + CTX_R11]
    iretq

; ============================================================
; void process_abort_to_kernel(struct Process *p, int status)
; ------------------------------------------------------------
; System V AMD64 ABI：p 在 rdi，status 在 esi。
; 从系统调用或异常上下文直接终止当前进程：
;   1. 切回内核 CR3
;   2. 恢复 process_enter 保存的内核栈
;   3. 弹出 callee-saved 寄存器，ret 回到 process_enter 的调用者
; status 通过 rax 返回给 process_run。
; 不返回。
; ============================================================
process_abort_to_kernel:
    mov rax, [rdi + P_KERNEL_CR3]
    mov cr3, rax

    mov ax, 0x20
    mov ds, ax
    mov es, ax

    mov rsp, [rdi + P_KERNEL_RSP]
    mov rax, rsi

    pop r15
    pop r14
    pop r13
    pop r12
    pop rsi
    pop rdi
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
    mov rdi, rbp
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
    mov rdi, rbp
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
    mov rdi, rbp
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
    mov rdi, rbp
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
