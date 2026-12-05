; ============================================================
; schedtalk.asm - 打印 3 次后正常退出的用户进程
; ------------------------------------------------------------
; 每次打印之间做一段忙等，用来证明：
;   - 死循环进程不会饿死它；
;   - 定时器抢占能保存/恢复它的用户寄存器与栈；
;   - SYS_EXIT 只结束自己，不影响其他进程。
; ============================================================

[BITS 64]

start:
    mov r12d, 3

.loop:
    mov eax, 1                  ; SYS_WRITE
    lea rdi, [rel msg]
    mov esi, msg_len
    int 0x80

    mov ecx, 0x800000
.delay:
    dec ecx
    jnz .delay

    dec r12d
    jnz .loop

    xor edi, edi                ; SYS_EXIT(0)
    xor eax, eax
    int 0x80

    jmp $

msg: db "T", 10
msg_len equ $ - msg
