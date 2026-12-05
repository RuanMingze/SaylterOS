; ============================================================
; SaylterOS Installer - ISO 光盘版主体（实模式，ORG 0x7E00）
; ------------------------------------------------------------
; 由 El Torito 从光盘启动。BIOS 已经把引导扇区与本体一起加载到
; 0x7C00/0x7E00，因此这里不再读"介质 LBA1"，而是：
;
;   光盘认识 2048 字节扇区：一次读 4 个 = 8KB 到缓冲
;   -> 拆成 16 个 512 字节扇区写入目标 IDE 硬盘
;   -> 再读回校验
;
; 安装内容为完整系统镜像（PAYLOAD_SECTORS 个 512B 扇区），
; 因此不清 SlyzFS 头；只清安装介质标记 LBA8190，并写启动模式
; 标记 LBA8191。
;
; 约定：所有 I/O 函数把结果写进 io_result（0=成功，1=失败）。
; ============================================================

ORG 0x7E00
[BITS 16]

%ifndef CD_PAYLOAD_LBA
%define CD_PAYLOAD_LBA 2048
%endif

%ifndef PAYLOAD_SECTORS
%define PAYLOAD_SECTORS 262144
%endif

BUF_SEG         equ 0x0500      ; 8KB 组缓冲（0x5000..0x7000）
VERIFY_SEG      equ 0x0750      ; 单扇区校验缓冲
STACK_TOP       equ 0x4C00
MEDIA_MARK_LBA  equ 8190
BOOT_MODE_LBA   equ 8191
CD_SECTORS      equ 4           ; 每次读 4 个 2048B 光盘扇区
DISK_SECTORS    equ 16          ; 每组写 16 个 512B 扇区

ATTR_TITLE      equ 0x1F
ATTR_LABEL      equ 0x0F
ATTR_WARN       equ 0x0E
ATTR_ERR        equ 0x0C
ATTR_OK         equ 0x0A
ATTR_BAR        equ 0x2A

; ============================================================
; 入口
; ============================================================
main:
    cli
    xor ax, ax
    mov ds, ax
    mov es, ax
    mov ss, ax
    mov sp, STACK_TOP
    cld
    sti

    mov [boot_drive], dl
    mov byte [cs:io_result], 0

    call enable_a20
    call screen_init
    call draw_header
    call detect_ata
    cmp byte [cs:io_result], 0
    jne .no_disk

    call draw_summary
    call wait_confirm
    cmp byte [confirm], 0
    je .aborted

    call prompt_mode
    call install_phase
    cmp byte [cs:io_result], 0
    jne .write_fail

    call verify_phase
    cmp byte [cs:io_result], 0
    jne .verify_fail

    call clear_media_marker
    cmp byte [cs:io_result], 0
    jne .marker_fail

    call write_boot_mode
    cmp byte [cs:io_result], 0
    jne .marker_fail

    call flush_disk
    call draw_done
    call wait_key
    jmp boot_from_disk

.no_disk:
    mov si, msg_no_disk
    mov dh, 18
    mov dl, 2
    mov bl, ATTR_ERR
    mov cx, msg_no_disk_end - msg_no_disk
    call print_at
    jmp .halt
.aborted:
    mov si, msg_aborted
    mov dh, 18
    mov dl, 2
    mov bl, ATTR_WARN
    mov cx, msg_aborted_end - msg_aborted
    call print_at
    jmp .halt
.write_fail:
    mov si, msg_write_fail
    mov dh, 18
    mov dl, 2
    mov bl, ATTR_ERR
    mov cx, msg_write_fail_end - msg_write_fail
    call print_at
    jmp .halt
.verify_fail:
    mov si, msg_verify_fail
    mov dh, 18
    mov dl, 2
    mov bl, ATTR_ERR
    mov cx, msg_verify_fail_end - msg_verify_fail
    call print_at
    jmp .halt
.marker_fail:
    mov si, msg_marker_fail
    mov dh, 18
    mov dl, 2
    mov bl, ATTR_ERR
    mov cx, msg_marker_fail_end - msg_marker_fail
    call print_at
.halt:
    cli
    hlt
    jmp .halt

; ============================================================
; 屏幕
; ============================================================
screen_init:
    mov ax, 0x0003
    int 0x10
    ret

enable_a20:
    in al, 0x92
    test al, 0x02
    jnz .done
    or al, 0x02
    and al, 0xFE
    out 0x92, al
.done:
    ret

; print_at: DH=行 DL=列 BL=属性 CX=长度 SI=字符串
print_at:
    push ax
    push bx
    push cx
    push dx
    push si
    push di
    push es
    push ds

    xor ax, ax
    mov ds, ax
    mov ax, 0xB800
    mov es, ax

    mov al, dh
    mov ah, 80
    mul ah
    xor dh, dh
    add ax, dx
    shl ax, 1
    mov di, ax

    mov ah, bl
.loop:
    mov al, [cs:si]
    test al, al
    jz .done
    cmp cx, 0
    je .done
    mov [es:di], ax
    add di, 2
    inc si
    dec cx
    jmp .loop
.done:
    pop ds
    pop es
    pop di
    pop si
    pop dx
    pop cx
    pop bx
    pop ax
    ret

; print_num: AX=数值 DH=行 DL=列 BL=属性
print_num:
    push ax
    push bx
    push cx
    push dx
    push si
    push di

    mov [num_row], dh
    mov [num_col], dl
    mov [num_attr], bl

    mov di, dec_buf
    mov bx, 10
    xor cx, cx
.conv:
    xor dx, dx
    div bx
    add dl, '0'
    push dx
    inc cx
    test ax, ax
    jnz .conv

.store:
    pop dx
    mov [di], dl
    inc di
    dec cx
    jnz .store
    mov byte [di], 0

    mov cx, di
    sub cx, dec_buf

    mov si, dec_buf
    mov dh, [num_row]
    mov dl, [num_col]
    mov bl, [num_attr]
    call print_at

    pop di
    pop si
    pop dx
    pop cx
    pop bx
    pop ax
    ret

; ============================================================
; 界面
; ============================================================
draw_header:
    mov ax, 0x0600
    mov bh, ATTR_TITLE
    mov cx, 0x0000
    mov dx, 0x004F
    int 0x10

    mov si, msg_title
    mov dh, 0
    mov dl, 2
    mov bl, ATTR_TITLE
    mov cx, msg_title_end - msg_title
    call print_at

    mov si, msg_rule
    mov dh, 1
    mov dl, 0
    mov bl, ATTR_TITLE
    mov cx, 80
    call print_at
    ret

draw_summary:
    mov si, msg_source
    mov dh, 3
    mov dl, 2
    mov bl, ATTR_LABEL
    mov cx, msg_source_end - msg_source
    call print_at

    mov si, msg_target
    mov dh, 4
    mov dl, 2
    mov bl, ATTR_LABEL
    mov cx, msg_target_end - msg_target
    call print_at

    mov si, msg_payload
    mov dh, 5
    mov dl, 2
    mov bl, ATTR_LABEL
    mov cx, msg_payload_end - msg_payload
    call print_at

    mov ax, PAYLOAD_SECTORS / 2048
    mov dh, 5
    mov dl, 12
    mov bl, ATTR_OK
    call print_num

    mov si, msg_mb
    mov dh, 5
    mov dl, 17
    mov bl, ATTR_LABEL
    mov cx, msg_mb_end - msg_mb
    call print_at

    mov si, msg_warning
    mov dh, 8
    mov dl, 2
    mov bl, ATTR_WARN
    mov cx, msg_warning_end - msg_warning
    call print_at

    mov si, msg_warning2
    mov dh, 9
    mov dl, 2
    mov bl, ATTR_WARN
    mov cx, msg_warning2_end - msg_warning2
    call print_at

    mov si, msg_confirm
    mov dh, 14
    mov dl, 2
    mov bl, ATTR_WARN
    mov cx, msg_confirm_end - msg_confirm
    call print_at
    ret

wait_confirm:
    mov byte [confirm], 0
    mov ah, 0x00
    int 0x16
    cmp al, 'Y'
    je .yes
    cmp al, 'y'
    je .yes
    ret
.yes:
    mov byte [confirm], 1
    ret

wait_key:
    mov ah, 0x00
    int 0x16
    ret

clear_line:
    mov si, msg_blank
    mov dh, 16
    xor dl, dl
    mov bl, ATTR_LABEL
    mov cx, 79
    call print_at
    ret

; ============================================================
; ATA
; ============================================================
detect_ata:
    mov byte [cs:io_result], 0

    mov dx, 0x1F6
    mov al, 0xA0
    out dx, al

    mov dx, 0x1F7
    in al, dx
    in al, dx
    in al, dx
    in al, dx

    mov cx, 0
.wait_ready:
    mov dx, 0x1F7
    in al, dx
    mov [cs:ata_status], al
    test al, 0x80
    jnz .next
    test al, 0x40
    jnz .ok
    test al, 0x01
    jnz .bad
.next:
    loop .wait_ready
    jmp .bad
.ok:
    mov byte [cs:io_result], 0
    ret
.bad:
    mov byte [cs:io_result], 1
    ret

ata_wait_not_busy:
    push ax
    push cx
    push dx
    mov cx, 0
.loop:
    mov dx, 0x1F7
    in al, dx
    test al, 0x80
    jz .ok
    loop .loop
    mov byte [cs:io_result], 1
    jmp .out
.ok:
    mov byte [cs:io_result], 0
.out:
    pop dx
    pop cx
    pop ax
    ret

ata_wait_bsy:
    push ax
    push cx
    push dx
    mov cx, 0
.loop:
    mov dx, 0x1F7
    in al, dx
    test al, 0x80
    jz .ready
    loop .loop
    mov byte [cs:io_result], 1
    jmp .out
.ready:
    test al, 0x01
    jnz .err
    mov byte [cs:io_result], 0
    jmp .out
.err:
    mov byte [cs:io_result], 1
.out:
    pop dx
    pop cx
    pop ax
    ret

ata_wait_drq:
    push ax
    push cx
    push dx
    mov cx, 0
.loop:
    mov dx, 0x1F7
    in al, dx
    test al, 0x80
    jnz .next
    test al, 0x08
    jnz .ok
    test al, 0x01
    jnz .err
.next:
    loop .loop
.err:
    mov byte [cs:io_result], 1
    jmp .out
.ok:
    mov byte [cs:io_result], 0
.out:
    pop dx
    pop cx
    pop ax
    ret

; ata_setup_lba: EAX=LBA（完整 24 位），写 0x1F6/0x1F2/0x1F3..0x1F5
ata_setup_lba:
    push ebx
    push dx

    mov ebx, eax

    mov eax, ebx
    shr eax, 24
    and al, 0x0F
    or al, 0xE0
    mov dx, 0x1F6
    out dx, al

    mov dx, 0x1F2
    mov al, 1
    out dx, al

    mov dx, 0x1F3
    mov al, bl
    out dx, al

    mov dx, 0x1F4
    mov al, bh
    out dx, al

    mov dx, 0x1F5
    mov eax, ebx
    shr eax, 16
    out dx, al

    pop dx
    pop ebx
    ret

ata_write_sector:
    push eax
    push bx
    push cx
    push dx
    push si

    call ata_wait_not_busy
    cmp byte [cs:io_result], 0
    jne .out

    call ata_setup_lba

    mov dx, 0x1F7
    mov al, 0x30
    out dx, al

    call ata_wait_drq
    cmp byte [cs:io_result], 0
    jne .out

    mov cx, 256
    mov dx, 0x1F0
    cld
    rep outsw

    call ata_wait_bsy
    cmp byte [cs:io_result], 0
    jne .out

    mov byte [cs:io_result], 0
.out:
    pop si
    pop dx
    pop cx
    pop bx
    pop eax
    ret

ata_read_sector:
    push eax
    push bx
    push cx
    push dx
    push di

    call ata_wait_not_busy
    cmp byte [cs:io_result], 0
    jne .out

    call ata_setup_lba

    mov dx, 0x1F7
    mov al, 0x20
    out dx, al

    call ata_wait_drq
    cmp byte [cs:io_result], 0
    jne .out

    mov cx, 256
    mov dx, 0x1F0
    cld
    rep insw

    call ata_wait_bsy
    cmp byte [cs:io_result], 0
    jne .out

    mov byte [cs:io_result], 0
.out:
    pop di
    pop dx
    pop cx
    pop bx
    pop eax
    ret

flush_disk:
    call ata_wait_not_busy
    cmp byte [cs:io_result], 0
    jne .out
    mov dx, 0x1F7
    mov al, 0xE7
    out dx, al
    call ata_wait_bsy
.out:
    ret

; ============================================================
; 光盘读取
; cd_read: EAX=光盘 LBA（2048B 单位），ES:DI=缓冲，CX=扇区数
; ============================================================
cd_read:
    push ax
    push dx
    push si

    mov [cs:dap_lba], eax
    mov dword [cs:dap_lba + 4], 0
    mov [cs:dap_count], cx
    mov [cs:dap_off], di
    mov ax, es
    mov [cs:dap_seg], ax

    mov si, dap
    mov dl, [boot_drive]
    mov ah, 0x42
    int 0x13
    jc .bad

    mov byte [cs:io_result], 0
    jmp .out
.bad:
    mov byte [cs:io_result], 1
.out:
    pop si
    pop dx
    pop ax
    ret

; ============================================================
; 安装阶段
; ============================================================
install_phase:
    mov si, msg_writing
    mov dh, 15
    mov dl, 2
    mov bl, ATTR_LABEL
    mov cx, msg_writing_end - msg_writing
    call print_at

    mov dword [written], 0
    mov dword [cd_lba], CD_PAYLOAD_LBA

.outer:
    mov ax, BUF_SEG
    mov es, ax
    xor di, di
    mov eax, [cd_lba]
    mov cx, CD_SECTORS
    call cd_read
    cmp byte [cs:io_result], 0
    jne .read_fail

    xor bx, bx
.write_loop:
    mov ax, bx
    shl ax, 9
    mov si, ax

    movzx eax, bx
    add eax, [written]

    push ds
    mov dx, BUF_SEG
    mov ds, dx
    call ata_write_sector
    pop ds

    cmp byte [cs:io_result], 0
    jne .write_fail

    inc bx
    cmp bx, DISK_SECTORS
    jb .write_loop

    add dword [written], DISK_SECTORS
    add dword [cd_lba], CD_SECTORS
    call draw_progress

    mov eax, [written]
    cmp eax, PAYLOAD_SECTORS
    jb .outer

    mov byte [cs:io_result], 0
    ret
.read_fail:
    mov byte [cs:io_result], 1
    ret
.write_fail:
    mov byte [cs:io_result], 1
    ret

; ============================================================
; 校验阶段
; ============================================================
verify_phase:
    mov si, msg_verifying
    mov dh, 15
    mov dl, 2
    mov bl, ATTR_LABEL
    mov cx, msg_verifying_end - msg_verifying
    call print_at

    mov dword [written], 0
    mov dword [cd_lba], CD_PAYLOAD_LBA

.outer:
    mov ax, BUF_SEG
    mov es, ax
    xor di, di
    mov eax, [cd_lba]
    mov cx, CD_SECTORS
    call cd_read
    cmp byte [cs:io_result], 0
    jne .read_fail

    xor bx, bx
.verify_loop:
    movzx eax, bx
    add eax, [written]

    push bx
    mov cx, VERIFY_SEG
    mov es, cx
    xor di, di
    call ata_read_sector
    pop bx
    cmp byte [cs:io_result], 0
    jne .read_disk_fail

    mov ax, bx
    shl ax, 9

    push ds
    push es
    mov dx, VERIFY_SEG
    mov es, dx
    mov dx, BUF_SEG
    mov ds, dx
    mov si, ax
    xor di, di
    mov cx, 256
    cld
    repe cmpsw
    pop es
    pop ds
    jne .mismatch

    inc bx
    cmp bx, DISK_SECTORS
    jb .verify_loop

    add dword [written], DISK_SECTORS
    add dword [cd_lba], CD_SECTORS
    call draw_progress

    mov eax, [written]
    cmp eax, PAYLOAD_SECTORS
    jb .outer

    mov byte [cs:io_result], 0
    ret
.read_fail:
    mov byte [cs:io_result], 1
    ret
.read_disk_fail:
    mov byte [cs:io_result], 1
    ret
.mismatch:
    mov byte [cs:io_result], 1
    ret

; ============================================================
; 清安装介质标记（LBA8190）+ 写启动模式（LBA8191）
; ============================================================
clear_media_marker:
    push ds
    push es
    push di
    push cx

    mov ax, VERIFY_SEG
    mov es, ax
    xor di, di
    xor ax, ax
    mov cx, 256
    cld
    rep stosw

    mov ax, VERIFY_SEG
    mov ds, ax
    xor si, si
    mov eax, MEDIA_MARK_LBA
    call ata_write_sector

    pop cx
    pop di
    pop es
    pop ds
    ret

prompt_mode:
    call clear_line
    mov si, msg_mode
    mov dh, 16
    mov dl, 2
    mov bl, ATTR_LABEL
    mov cx, msg_mode_end - msg_mode
    call print_at

    mov ah, 0x00
    int 0x16
    cmp al, '1'
    je .gui
    mov byte [boot_mode], 0
    jmp .show
.gui:
    mov byte [boot_mode], 1
.show:
    call clear_line
    mov si, msg_mode_show
    mov dh, 16
    mov dl, 2
    mov bl, ATTR_OK
    mov cx, msg_mode_show_end - msg_mode_show
    call print_at
    ret

write_boot_mode:
    push ds
    push es
    push si
    push di
    push cx

    mov ax, VERIFY_SEG
    mov es, ax
    xor di, di
    xor ax, ax
    mov cx, 256
    cld
    rep stosw

    xor ax, ax
    mov ds, ax
    mov si, bootmagic
    xor di, di
    mov cx, 9
    cld
    rep movsb

    mov ax, VERIFY_SEG
    mov ds, ax
    xor si, si
    mov eax, BOOT_MODE_LBA
    call ata_write_sector

    pop cx
    pop di
    pop si
    pop es
    pop ds
    ret

; ============================================================
; 进度
; ============================================================
draw_progress:
    push ax
    push bx
    push cx
    push dx
    push si
    push di

    mov eax, [written]
    imul eax, eax, 100
    xor edx, edx
    mov ebx, PAYLOAD_SECTORS
    div ebx
    mov [percent], ax

    mov ax, [percent]
    mov dh, 15
    mov dl, 13
    mov bl, ATTR_OK
    call print_num

    mov si, msg_pct
    mov dh, 15
    mov dl, 16
    mov bl, ATTR_LABEL
    mov cx, msg_pct_end - msg_pct
    call print_at

    mov ax, [percent]
    mov bx, 20
    mul bx
    xor dx, dx
    mov bx, 100
    div bx
    mov [bar_fill], ax

    mov di, bar_buf
    mov cx, 20
    xor bx, bx
.copy:
    cmp bx, [bar_fill]
    jb .filled
    mov al, ' '
    jmp .store
.filled:
    mov al, '#'
.store:
    mov [di], al
    inc di
    inc bx
    loop .copy
    mov byte [di], 0

    mov si, bar_buf
    mov dh, 17
    mov dl, 2
    mov bl, ATTR_BAR
    mov cx, 20
    call print_at

    pop di
    pop si
    pop dx
    pop cx
    pop bx
    pop ax
    ret

; ============================================================
; 完成 / 从目标盘启动
; ============================================================
draw_done:
    mov si, msg_done
    mov dh, 19
    mov dl, 2
    mov bl, ATTR_OK
    mov cx, msg_done_end - msg_done
    call print_at

    mov si, msg_reboot
    mov dh, 21
    mov dl, 2
    mov bl, ATTR_LABEL
    mov cx, msg_reboot_end - msg_reboot
    call print_at
    ret

boot_from_disk:
    push es
    xor ax, ax
    mov es, ax
    mov di, 0x7C00
    xor eax, eax
    call ata_read_sector
    pop es

    cmp byte [cs:io_result], 0
    jne .fail

    mov byte [bios_drive], 0x80
.try_drive:
    mov dl, [bios_drive]
    call bios_read_lba0
    cmp byte [cs:io_result], 0
    jne .next_drive

    push ds
    push es
    mov ax, BUF_SEG
    mov ds, ax
    xor si, si
    xor ax, ax
    mov es, ax
    mov di, 0x7C00
    mov cx, 256
    cld
    repe cmpsw
    pop es
    pop ds
    jne .next_drive

    mov dl, [bios_drive]
    cli
    xor ax, ax
    mov ds, ax
    mov es, ax
    mov ss, ax
    mov sp, 0x7C00
    db 0xEA
    dw 0x7C00
    dw 0x0000

.next_drive:
    inc byte [bios_drive]
    cmp byte [bios_drive], 0x90
    jb .try_drive

.fail:
    mov si, msg_boot_fail
    mov dh, 17
    mov dl, 2
    mov bl, ATTR_ERR
    mov cx, msg_boot_fail_end - msg_boot_fail
    call print_at
.halt:
    cli
    hlt
    jmp .halt

bios_read_lba0:
    push ax
    push bx
    push cx
    push dx
    push si

    xor ax, ax
    mov ds, ax

    mov ah, 0x41
    mov bx, 0x55AA
    int 0x13
    jc .bad
    cmp bx, 0xAA55
    jne .bad

    xor ax, ax
    mov ds, ax
    mov word [cs:dap_count], 1
    mov word [cs:dap_off], 0
    mov word [cs:dap_seg], BUF_SEG
    mov dword [cs:dap_lba], 0
    mov dword [cs:dap_lba + 4], 0

    mov si, dap
    mov dl, [bios_drive]
    mov ah, 0x42
    int 0x13
    jc .bad

    xor ax, ax
    mov ds, ax
    mov byte [cs:io_result], 0
    jmp .out
.bad:
    xor ax, ax
    mov ds, ax
    mov byte [cs:io_result], 1
.out:
    pop si
    pop dx
    pop cx
    pop bx
    pop ax
    ret

; ============================================================
; 数据
; ============================================================
boot_drive:     db 0
bios_drive:     db 0
ata_status:     db 0
confirm:        db 0
io_result:      db 0
written:        dd 0
cd_lba:         dd 0
percent:        dw 0
bar_fill:       dw 0
num_row:        db 0
num_col:        db 0
num_attr:       db 0

dap:
                db 0x10, 0
dap_count:      dw 1
dap_off:        dw 0
dap_seg:        dw 0
dap_lba:        dd 0
                dd 0
dec_buf:        times 8 db 0
bar_buf:        times 24 db 0

msg_title:      db ' SaylterOS Installer (CD) '
msg_title_end:
msg_rule:       times 80 db 0x2D
msg_rule_end:
msg_source:     db 'Source : installation CD (2048B sectors)'
msg_source_end:
msg_target:     db 'Target : IDE primary master (0x1F0)'
msg_target_end:
msg_payload:    db 'Payload:'
msg_payload_end:
msg_mb:         db 'MB'
msg_mb_end:
msg_warning:    db 'WARNING: target disk will be overwritten.'
msg_warning_end:
msg_warning2:   db '         Full system image will be copied.'
msg_warning2_end:
msg_confirm:    db 'Press Y to install, any other key aborts.'
msg_confirm_end:
msg_writing:    db 'Writing   '
msg_writing_end:
msg_verifying:  db 'Verify    '
msg_verifying_end:
msg_pct:        db '%'
msg_pct_end:
msg_done:       db 'Installation complete.'
msg_done_end:
msg_reboot:     db 'Remove the CD, then press any key to boot from disk.'
msg_reboot_end:
msg_boot_fail:  db 'ERROR: cannot boot from installed disk.'
msg_boot_fail_end:
msg_no_disk:    db 'ERROR: no IDE disk on primary channel.'
msg_no_disk_end:
msg_aborted:    db 'Installation aborted by user.'
msg_aborted_end:
msg_write_fail: db 'ERROR: disk write failed.'
msg_write_fail_end:
msg_verify_fail: db 'ERROR: verification failed.'
msg_verify_fail_end:
msg_marker_fail: db 'ERROR: marker write failed.'
msg_marker_fail_end:
msg_mode:       db 'Startup mode:  [1] GUI    [2] TTY'
msg_mode_end:
msg_mode_show:  db 'Startup mode selected.        '
msg_mode_show_end:
msg_blank:      times 79 db ' '
msg_blank_end:

bootmagic:      db 'SLYBMODE'
boot_mode:      db 0

times 16384 - ($ - $$) db 0
