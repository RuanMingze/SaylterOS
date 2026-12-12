; ============================================================
; fdtest.asm - ring3 文件句柄测试（Track 01）
; ------------------------------------------------------------
; 验证用户态能通过 int 0x80 完成完整的文件操作闭环：
;   1. open("etc\version") 拿到句柄
;   2. fstat 读到文件元数据
;   3. read 读内容并打印到控制台
;   4. close 之后再 read 必须失败（EBADF）
;   5. open 不存在的文件必须失败（ENOENT）
;   6. readdir("etc") 至少返回一条目录项
; 任何一步不符合预期都会打印 FAIL 并以退出码 1 结束。
;
; 扁平二进制，加载到 USER_BASE（0x400000000000）。
; ============================================================

[BITS 64]

start:
    ; ---- 1. open("etc\version", O_RDONLY) ----
    mov eax, 13                     ; SYS_OPEN
    lea rdi, [rel path_version]
    xor esi, esi                    ; SAYLTER_O_RDONLY
    int 0x80
    mov r12, rax                    ; 保存句柄
    test rax, rax
    js fail_open

    ; ---- 2. fstat(fd, &statbuf) ----
    mov eax, 17                     ; SYS_FSTAT
    mov rdi, r12
    lea rsi, [rel statbuf]
    int 0x80
    test rax, rax
    js fail

    ; ---- 3. read(fd, buf, 64) ----
    mov eax, 14                     ; SYS_READ
    mov rdi, r12
    lea rsi, [rel buf]
    mov edx, 64
    int 0x80
    test rax, rax
    jle fail
    mov r13, rax                    ; 实际读到的字节数

    ; ---- 3b. 把读到的内容打到控制台 ----
    mov eax, 1                      ; SYS_WRITE
    lea rdi, [rel buf]
    mov rsi, r13
    int 0x80

    ; 补一个换行，避免和后续日志粘连
    mov eax, 1
    lea rdi, [rel msg_nl]
    mov esi, 2
    int 0x80

    ; ---- 4. close(fd)，之后 read 必须返回负值 ----
    mov eax, 16                     ; SYS_CLOSE
    mov rdi, r12
    int 0x80
    test rax, rax
    js fail

    mov eax, 14                     ; SYS_READ（已关闭的句柄）
    mov rdi, r12
    lea rsi, [rel buf]
    mov edx, 8
    int 0x80
    test rax, rax
    jns fail

    ; ---- 5. 打开不存在的文件必须失败 ----
    mov eax, 13
    lea rdi, [rel path_missing]
    xor esi, esi
    int 0x80
    test rax, rax
    jns fail

    ; ---- 6. readdir("etc", entries, 8) 至少一条 ----
    mov eax, 18                     ; SYS_READDIR
    lea rdi, [rel path_etc]
    lea rsi, [rel dirents]
    mov edx, 8
    int 0x80
    test rax, rax
    jle fail

    ; ---- 全部通过 ----
    mov eax, 1
    lea rdi, [rel msg_ok]
    mov esi, msg_ok_len
    int 0x80

    xor edi, edi                    ; 退出码 0
    xor eax, eax                    ; SYS_EXIT
    int 0x80
    jmp $

fail_open:
    mov eax, 1
    lea rdi, [rel msg_open]
    mov esi, msg_open_len
    int 0x80
    jmp exit_fail

fail:
    mov eax, 1
    lea rdi, [rel msg_fail]
    mov esi, msg_fail_len
    int 0x80

exit_fail:
    mov edi, 1                      ; 退出码 1
    xor eax, eax                    ; SYS_EXIT
    int 0x80
    jmp $

; ---------------- 只读数据 ----------------

path_version: db "etc\version", 0
path_etc:     db "etc", 0
path_missing: db "etc\no-such-file.bin", 0

msg_nl:       db 13, 10
msg_ok:       db "fdtest: open/read/fstat/readdir OK", 13, 10
msg_ok_len    equ $ - msg_ok
msg_fail:     db "fdtest: FAIL", 13, 10
msg_fail_len  equ $ - msg_fail
msg_open:     db "fdtest: cannot open etc\version", 13, 10
msg_open_len  equ $ - msg_open

; ---------------- 可写缓冲 ----------------

buf:      times 128 db 0            ; 读取缓冲区
statbuf:  times 96  db 0            ; struct SaylterFileStat（4*4 + 64 = 80）
dirents:  times 384 db 0            ; 3 条 struct SaylterDirEntry（每条 120 字节）
