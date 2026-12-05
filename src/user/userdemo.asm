; ============================================================
; userdemo.asm - 最小 ring3 演示程序（扁平二进制）
; ------------------------------------------------------------
; 加载到 USER_BASE（0x0000400000000000）。
; 流程：
;   1. SYS_WRITE 打印一行字符串（走 int 0x80 进入内核）
;   2. SYS_GETPID 取进程号
;   3. 故意写 0xDEADBEEF（内核映射，U/S=0），触发用户态 #PF
; 预期：内核打印 user fault，进程被杀，桌面/内核继续运行。
; ============================================================

[BITS 64]

start:
    mov eax, 1                  ; SYS_WRITE
    lea rdi, [rel msg]
    mov esi, msg_len
    int 0x80

    mov eax, 2                  ; SYS_GETPID
    int 0x80

    mov rax, 0xDEADBEEF         ; 野指针：内核页不可被 ring3 访问
    mov dword [rax], 1

    jmp $

msg: db "Hello from ring 3 (SaylterOS)!", 13, 10, 0
msg_len equ $ - msg - 1          ; 不把结尾 NUL 传给 SYS_WRITE
