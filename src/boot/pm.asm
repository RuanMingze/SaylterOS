; ============================================================
; SaylterOS pm.asm - 实模式 -> 32 位 -> 64 位长模式
; ------------------------------------------------------------
; 职责：
;   1. 实模式：VBE BIOS 模式设置（int 0x10），结果写到 0x7DF0
;   2. 16 -> 32 位保护模式（GDT 0x08 代码 / 0x10 数据）
;   3. 建 4GB 恒等映射页表（PML4 + PDPT + 4 x PD，2MB 大页）
;   4. 32 -> 64 位长模式（CR4.PAE / CR3 / EFER.LME / CR0.PG）
;   5. 建 64 位 IDT + PIC remap + 开中断
;   6. 跳到内核入口 0x10000
;
; 物理内存布局（与 boot.asm / linker.ld 保持一致）：
;   0x06000 - 0x06FFF : 64 位 IDT（256 x 16B）
;   0x07000 - 0x075FF : 页表（PML4 0x70000, PDPT 0x71000, 4 x PD 0x72000..）
;   0x07DF0           : VBE 结果结构（C 层读取）
;   0x08600 - ...     : 本文件（pm.bin，由 stage2 从 0x7E00 跳入）
;   0x09C00 / 0x09E00 : VBE 查询缓冲区（仅实模式使用）
;   0x100000 - ...    : 内核映像（本文件在 32 位模式下用 ATA PIO 搬运）
;   0x3FF000          : 内核初始栈顶（向下增长到内核镜像之上）
;
; 注意：本文件必须以 -f bin 汇编，且代码+数据长度必须小于
;       0x9C00 - 0x8600 = 0x1600 字节（build.ps1 会自检），
;       否则会覆盖 VBE 实模式缓冲区。
;
; 为什么内核改由 ATA PIO 搬运：内核带 AML 解释器后会超过 640KB，
; BIOS int 13h 的实模式段:偏移寻址无法可靠写入 1MB 以上，
; 而 32 位保护模式下 ATA PIO 可以直接写任意物理地址。
; ============================================================

ORG 0x8600

KERNEL_ENTRY   equ 0x100000
KERNEL_LBA     equ 19          ; 内核起始扇区（与 build.ps1 的 SECTOR_KERNEL 一致）
STACK_TOP      equ 0x3FF000    ; 内核初始栈顶（< 内核堆基址 0x400000）

; 内核占用扇区数，由 build.ps1 按 kernel.bin 实际大小计算后 -D 传入
%ifndef KERNEL_SECTORS
%define KERNEL_SECTORS 900
%endif

; 裸日志：VBE 初始化阶段直接写启动盘（不依赖文件系统）。
; 每个槽固定占 1 个扇区，写入即覆盖旧内容，用作"阶段进度表"。
; 槽 0..15 位于内核载荷之后、C 层日志(7296)之前。
; 起点演进：7168 → 7200 → 7248 → 7280。快捷方式模块让内核涨到
; 2,665,408B（loadEnd 0x38AC00 = LBA 7258）；同时把槽数从 128 收到
; 16（实际只用 0..5），腾出的空间让 C 层日志与 crazy 区保持完整。
; 三处必须同步：本文件的 RAW_LOG_LBA、debug.c 的 DBG_RAW_LBA /
; CRAZY_LBA、build.ps1 的 $DBG_RAW_LBA。
%ifdef SAYLTER_DEBUG
%ifndef SAYLTER_DEBUG_BOOT
%define SAYLTER_DEBUG_BOOT
%endif
%endif

RAW_LOG_LBA    equ 7280

; 引导阶段码：pm 每到达一个阶段就往这个内存槽写一个字节。
; 它不占镜像空间，也不依赖任何格式化代码，因此可以无条件执行。
; 与 raw_dump_once 落到 LBA7280 的那一个扇区配合，构成"无串口真机"
; 的证据链：盘上是原始寄存器快照，内核起来之后再补一份可读日志。
BOOT_STAGE_SLOT equ 0x7D9C

; ============================================================
; 启动状态块（裸扇区 LBA17）
; ------------------------------------------------------------
; 为什么要在这里做：恢复环境的触发条件是"连续三次在登录之前启动
; 失败"，而最典型的失败恰恰是文件系统驱动起不来。计数如果写在
; etc\ 下的文件里，文件系统一挂就既读不到也写不进，计数永远停在 0。
; 所以计数必须由引导器用 BIOS 裸扇区 I/O 完成，完全不经过任何
; 文件系统。内核侧（src\kernel\boot_state.c）遵守同一张偏移表。
;
; 位置：LBA17。布局在这里做过一次调整，原因是硬上限：
;   LBA1..4   : stage2
;   LBA5..16  : 本文件（12 扇区 = 6144 字节）
;   LBA17     : 本状态块
;   LBA18     : 版本固化块
;   LBA19 起  : 内核
; 原先本文件只分到 LBA5..12（4096 字节），而 EDID 解析 + VBE 模式
; 优选 + 原始快照一加就顶到 4565 字节，直接把 -Crazy 诊断构建卡死
; 在断言上。把状态块从 LBA13 后移到 LBA17，换来 2KB 余量，代价只是
; 免除清单（T3，尚未实现）暂时没有独立扇区——它落地时按同一张表
; 重新排布即可，与运行期代码无关。
;
; 缓冲放在 0x5000：这是常规内存里没被任何镜像段占用的空闲区，
; 而且不占本文件的镜像预算。
; 内存侧另有更紧的一条限制：本文件长度必须 < 0x9C00 - 0x8600 =
; 5632 字节，否则会压到运行时使用的 VBE 查询缓冲区。build.ps1
; 对两条限制都做了断言。
; ============================================================
BOOT_STATE_LBA equ 17
BOOT_BLK       equ 0x5000     ; 512B 状态块缓冲（不占镜像）
BOOT_DAP       equ 0x4F00     ; 16B 磁盘地址包（不占镜像）
; DAP 的保留字节被借来存 int 13h 功能号：BIOS 忽略该字节，
; 而每次重试都必须重新装载 AH，存在别处就得再占镜像空间。
BOOT_DAP_FN    equ BOOT_DAP + 1

; 引导器 → 内核的快速通道：bit31 = 本槽被引导器写过，
; bit0 = 本次进入恢复环境。内核在块设备就绪之前就能拿到结论，
; 所以即使读盘失败也不会漏进恢复环境。UEFI 引导路径不跑本文件，
; 槽里是固件残留，bit31 就用来把这种残留挡在外面。
RECOVERY_SLOT  equ 0x7D98

; 状态块偏移（与 src\include 无关，必须与 boot_state.h 逐字节一致）
BSB_IN_PROGRESS equ 12
BSB_FAIL_COUNT  equ 13
BSB_HINT_SHOWN  equ 14
BSB_LAST_STAGE  equ 15
BSB_BOOT_SEQ    equ 16
BSB_LAST_FAIL   equ 20
BSB_RECOVERY    equ 21


; 阶段码取值（写进 BOOT_STAGE_SLOT）。内核启动后原样读出并落盘，
; 因此这里的数字是"面板上的刻度"，改动必须与内核 debug 输出同步。
STAGE_REAL_ENTRY   equ 1
STAGE_VBE_4F_DONE  equ 2
STAGE_VBE_SET      equ 3
STAGE_KERNEL_BEGIN equ 4
STAGE_KERNEL_READY equ 5
STAGE_PMODE        equ 6
STAGE_LONG_ENTRY   equ 7

IDT_BASE       equ 0x60000
idt_entries    equ IDT_BASE     ; 256 x 16B，运行时由 build_idt64 填充
PML4_BASE      equ 0x70000
PDPT_BASE      equ 0x71000
PD_BASE        equ 0x72000
VBE_RESULT     equ 0x7DF0
VBE_CTL_BUF    equ 0x9C00   ; 0x9C00 - 0x9DFF (512B)
VBE_MODE_BUF   equ 0x9E00   ; 0x9E00 - 0x9EFF (256B)
; EDID 块 0（128B）。放在 0x9F00 而不是镜像内的静态缓冲，是因为
; pm.bin 的物理上限是 4096B，任何 times 128 db 0 都是纯浪费。
; 前提：pm.bin 长度必须 < 0x1900（0x9F00 - 0x8600），build.ps1 的
; 4096B 断言天然满足这条。
EDID_BUF       equ 0x9F00
; 原始快照落盘缓冲（512B）。0x3000..0x31FF 是常规内存里没人用的空档，
; 既不占镜像，也不与 0x5000 的启动状态块、0x7DF0 的 VBE 结果冲突。
RAW_DUMP_BUF   equ 0x3000

; SCI 回调地址（内核在 ACPICA 初始化完成后写入，0 = 未安装）。
; 放在 VBE_RESULT 之前的 8 字节空隙，避免与引导参数结构冲突。
; ISR 直接间接调用它：SCI 是电平触发，必须在中断上下文里清掉 GPE，
; 否则 EOI 之后电平仍有效会立刻重入，形成中断风暴。
SCI_CALLBACK_ADDR equ 0x7DE8

; #PF 处理函数地址（内核在 vm_init 中写入，0 = 未安装）。
; 与 SCI 一样，pm.asm 是 -f bin 独立镜像，链接期无法解析 C 符号，
; 因此通过低地址函数指针槽间接调用。
PF_HANDLER_ADDR equ 0x7DE0

; 最近一次缺页现场（诊断用）：CR2 / error code / RIP。
; 即使嵌套缺页覆盖了寄存器保存区，这两个槽也能给出最近一次的原始值。
PF_LAST_CR2     equ 0x7DD0
PF_LAST_ERROR   equ 0x7DD8
PF_LAST_RIP     equ 0x7DC8

; 调度回调槽（内核在 sched_init 中写入，0 = 未注册）：
;   0x7DB8 : IRQ0 入口，对应 sched_tick_entry
;   0x7DA8 : int 0x81（主动让出）入口，对应 sched_yield_entry
; 两个槽分开是因为语义不同：时钟 tick 要先扣时间片再决定是否切换，
; 而主动让出必须无条件尝试切换。
TIMER_CALLBACK_ADDR equ 0x7DB8
YIELD_CALLBACK_ADDR equ 0x7DA8



; ============================================================
; 实模式入口
; ============================================================
[BITS 16]

pm_start:
    cli
    xor ax, ax
    mov ds, ax
    mov es, ax
    mov ss, ax
    mov sp, 0x7000

    ; SCI 回调尚未注册
    mov dword [SCI_CALLBACK_ADDR], 0
    mov dword [SCI_CALLBACK_ADDR + 4], 0

    ; 调度回调尚未注册（PIT 中断在 C 层 sched_init 里才开始投递）
    mov dword [TIMER_CALLBACK_ADDR], 0
    mov dword [TIMER_CALLBACK_ADDR + 4], 0
    mov dword [YIELD_CALLBACK_ADDR], 0
    mov dword [YIELD_CALLBACK_ADDR + 4], 0

    ; #PF 处理函数尚未注册
    mov dword [PF_HANDLER_ADDR], 0
    mov dword [PF_HANDLER_ADDR + 4], 0

    ; 缺页现场清零
    mov dword [PF_LAST_CR2], 0
    mov dword [PF_LAST_CR2 + 4], 0
    mov dword [PF_LAST_ERROR], 0
    mov dword [PF_LAST_ERROR + 4], 0
    mov dword [PF_LAST_RIP], 0
    mov dword [PF_LAST_RIP + 4], 0

    ; 引导器提供的 ACPI RSDP 地址（UEFI 路径专用，BIOS 下保持 0）
    mov dword [0x7DC0], 0
    mov dword [0x7DC4], 0
    ; 引导器类型标志：0 = BIOS/legacy，1 = UEFI（UEFI 下不启用 AP）
    mov dword [0x7DBC], 0

    ; 恢复环境快速通道先清空：真正的结论由 boot_state_probe 写入。
    ; 不清的话，同一台机器上一次启动留在低内存里的值会被内核当成本次结果。
    mov dword [RECOVERY_SLOT], 0

    ; 键盘环形缓冲头尾清零（ISR 在进入长模式后才会写）
    mov word [0xA000], 0
    mov word [0xA002], 0

    ; A20 必须打开：内核镜像搬到 1MB 以上，ATA PIO 直接写高地址
    call enable_a20_16

    ; --- 阶段 1：已进入 pm.bin（实模式） ---
    ; 只写一个字节的内存槽：不格式化、不读盘、不依赖任何缓冲，
    ; 因此这一步在任何机器上都不会成为新的失败点。
    mov byte [BOOT_STAGE_SLOT], STAGE_REAL_ENTRY

    ; --- 串口初始化 ---
    ; BIOS 的 VBE / INT 13h 调用可能改写 UART 的 LCR/DLAB，
    ; 每次 BIOS 调用前后都要重新初始化 COM1。
    call serial_init16

    ; --- 启动失败计数 / 恢复环境判定（裸扇区 LBA17） ---
    ; 必须排在读内核之前：即使随后读内核失败、内核镜像损坏，
    ; 或者内核在进入长模式之前就崩了，这次的失败也已经记在盘上。
    ; 这一步只用 BIOS int 13h，不经过任何文件系统，所以
    ; slyzfs2.slys 起不来时计数照常工作（恢复环境的核心前提）。
    call boot_state_probe

    ; --- 用 BIOS INT 13h 把内核从 LBA19 搬到 0x100000 ---
    ; 这样 U 盘 / SATA / NVMe（只要 BIOS/CSM 把它暴露成 INT 13h 盘）
    ; 都能启动；不再依赖 0x1F0 的 ATA PIO。
    ;
    ; 关键顺序：先读盘、后切图形模式。
    ; 早先版本在引导器最前面就设置 VBE，一旦 U 盘读盘失败，屏幕已经
    ; 处于图形模式（纯黑），错误只写了串口；真机没有串口时就是一块
    ; 黑屏。现在读盘失败时屏幕仍是 BIOS 文本模式，可以直接把错误码
    ; 打在屏幕上。
    call load_kernel_bios
    jc .kernel_fail
    mov si, msg_kernel_ok
    call serial_puts16
    jmp .kernel_done
.kernel_fail:
    mov si, msg_kernel_fail
    call serial_puts16
    ; 真机诊断：恢复 80x25 文本模式，把错误与 BIOS 返回码显示出来
    call bios_text_mode
    mov si, msg_kernel_fail_screen
    call bios_puts16
    mov al, [bios_err]
    call bios_hex8
    mov si, msg_crlf_screen
    call bios_puts16
.halt_kernel:
    cli
    hlt
    jmp .halt_kernel
.kernel_done:

    ; --- VBE BIOS 模式设置：终端统一走图形模式 ---
    ; 放到内核加载成功之后再切模式：此时距离跳保护模式只差一步，
    ; 任何 VBE 失败都会由内核回退到 80x25 文本终端。失败时
    ; magic = 0，C 层的 vbe_init() 会自动拒绝这份结果。
    call vbe_init
    call serial_init16

    cmp word [VBE_RESULT], 0xA1B2
    jne .vbe_failed
    mov si, msg_vbe_ok
    call serial_puts16
    jmp .vbe_done
.vbe_failed:
    mov si, msg_vbe_fail
    call serial_puts16
.vbe_done:

    ; 阶段 6：即将切保护模式。此后 BIOS 不可用，所以这是最后一次
    ; 能把"原始证据"写进启动盘的机会。
    ; 只有调试构建（-Debug / -Crazy）才真的写：普通构建连引导器都
    ; 不碰用户介质，只在内存槽里留一个阶段码。
    mov byte [BOOT_STAGE_SLOT], STAGE_PMODE
%ifdef SAYLTER_DEBUG_BOOT
    call raw_dump_once
%endif

    ; --- 进入 32 位保护模式 ---
    lgdt [gdt_descriptor]

    mov eax, cr0
    or eax, 1
    mov cr0, eax

    ; 远跳：EA + 16 位偏移 + 16 位选择子（实模式下编码）
    db 0xEA
    dw pm_entry
    dw 0x0008

; ============================================================
; 打开 A20（Fast A20 Gate，端口 0x92 bit1）
; 保留 bit0（原为快速复位位，写 1 会复位机器）
; ============================================================
enable_a20_16:
    in al, 0x92
    test al, 0x02
    jnz .done
    or al, 0x02
    and al, 0xFE
    out 0x92, al
.done:
    ret

; ============================================================
; BIOS 文本模式输出（真机诊断用）
; ------------------------------------------------------------
; 串口日志在真机上默认不存在；读盘失败/VBE 失败这些"启动早期死路"
; 必须能直接打到屏幕上，否则用户只能看到一块黑屏。
; 这三个函数全部走 INT 10h 的 BIOS 服务，只在 16 位实模式阶段使用。
; ============================================================

; 恢复 80x25 彩色文本模式（INT 10h AX=0003）
bios_text_mode:
    push ax
    mov ax, 0x0003
    int 0x10
    pop ax
    ret

; 以 0 结尾的字符串打到当前光标位置（INT 10h AH=0E）
; 破坏：ax, bx, si
bios_puts16:
    push ax
    push bx
    push si
.next:
    mov al, [si]
    test al, al
    jz .done
    inc si
    mov bh, 0
    mov bl, 0x07
    mov ah, 0x0E
    int 0x10
    jmp .next
.done:
    pop si
    pop bx
    pop ax
    ret

; AL 的 2 位十六进制打到屏幕
; 破坏：ax, bx, cx
bios_hex8:
    push ax
    push bx
    push cx
    mov bl, al
    mov cx, 2
.hex_loop:
    rol bl, 4
    mov al, bl
    and al, 0x0F
    cmp al, 10
    jb .hex_digit
    add al, 'A' - 10
    jmp .hex_emit
.hex_digit:
    add al, '0'
.hex_emit:
    mov bh, 0
    mov ah, 0x0E
    int 0x10
    loop .hex_loop
    pop cx
    pop bx
    pop ax
    ret

; ============================================================
; 16 位串口初始化：COM1 9600 8N1，DTR/RTS/OUT1/OUT2 置位
; 破坏：ax, dx
; ============================================================
serial_init16:
    push ax
    push dx
    mov dx, 0x3F8 + 3    ; LCR: DLAB=1
    mov al, 0x83
    out dx, al
    mov dx, 0x3F8 + 0    ; divisor low = 12 (115200 / 9600)
    mov al, 12
    out dx, al
    mov dx, 0x3F8 + 1    ; divisor high = 0
    xor al, al
    out dx, al
    mov dx, 0x3F8 + 3    ; LCR: DLAB=0, 8N1
    mov al, 0x03
    out dx, al
    mov dx, 0x3F8 + 4    ; MCR: DTR|RTS|OUT1|OUT2
    mov al, 0x0F
    out dx, al
    pop dx
    pop ax
    ret

; ============================================================
; 16 位串口输出（带等待超时，避免 LSR 异常时死循环）
; 入参：AL = 字符
; ============================================================
serial_putc16:
    push ax
    push dx
    push cx
    mov ah, al
    mov cx, 0
.wait:
    mov dx, 0x3FD
    in al, dx
    test al, 0x20
    jnz .ready
    loop .wait
.ready:
    mov dx, 0x3F8
    mov al, ah
    out dx, al
    pop cx
    pop dx
    pop ax
    ret

; 入参：SI = 0 结尾字符串
serial_puts16:
    push ax
    push si
.loop:
    lodsb
    test al, al
    jz .done
    call serial_putc16
    jmp .loop
.done:
    pop si
    pop ax
    ret

; ============================================================
; 启动状态块判定（裸扇区 LBA17）
; ------------------------------------------------------------
; 判定顺序与 src\kernel\boot_state.h 顶部注释一一对应：
;   1. magic/CRC 不对 → 当作全新状态。扇区是垃圾时绝不把用户
;      锁进恢复环境，这是"安全侧"选择。
;   2. 上次 boot_in_progress==1（没走到盖章就断了）：
;        a. hint_shown==1 → 用户是在"即将进入恢复环境"的提示阶段
;           强关的，意思是不进恢复环境 → 计数作废；
;        b. 否则 fail_count++，并把上次停在的阶段搬进 last_fail_stage。
;   3. fail_count>=3 → 本次进恢复环境，并置 hint_shown=1，
;      让"提示阶段再强关一次就作废"这条逃生门只对这一次有效。
;   4. 写回 boot_in_progress=1 / boot_seq++ / last_stage=EARLY。
;
; 本函数刻意不做任何屏幕/串口输出：pm.bin 在盘上占 LBA5..16（12 扇区），
; LBA17 就是状态块本身，多占一个字节就会自己踩自己。
; "第几次失败、下一步会进恢复环境"这类可读提示由内核在 VBE 启动
; 画面上显示（它读同一块扇区 + 0x7D98 的快速通道标志），串口证据
; 也由内核补齐。这里只保证一件事：判定与落盘一定发生，且发生在
; 读内核之前——内核镜像坏了也照样计数。
;
; 破坏：ax, bp, si, flags。DS/ES 必须为 0（调用点已保证）。
; ============================================================
boot_state_probe:
    cld
    mov ah, 0x42                    ; int 13h extended read
    call boot_io_block
    jc .unreadable
    call boot_check
    jnc .judge
    call boot_fresh
    jmp .judge

.unreadable:
    ; 读不出来就不写：在坏盘上盲写只会扩大损坏面。
    ; 代价是这次启动不计数，但"还能启动"比"计数准确"重要得多。
    call boot_fresh
    ret

.judge:
    cmp byte [BOOT_BLK + BSB_IN_PROGRESS], 0
    je .store

    ; 上次没走到盖章：先记下停在哪一阶段，供 bootinfo 诊断
    mov al, [BOOT_BLK + BSB_LAST_STAGE]
    mov [BOOT_BLK + BSB_LAST_FAIL], al

    cmp byte [BOOT_BLK + BSB_HINT_SHOWN], 0
    je .count_fail

    ; 提示阶段被强关 → 累计计数作废，回正常启动流程继续试原系统
    mov byte [BOOT_BLK + BSB_FAIL_COUNT], 0
    mov byte [BOOT_BLK + BSB_HINT_SHOWN], 0
    jmp .store

.count_fail:
    inc byte [BOOT_BLK + BSB_FAIL_COUNT]

.store:
    ; recovery_requested 每次都重算，绝不沿用旧值：否则上一次
    ; 盖章失败留下的 1 会让下一次启动莫名其妙进恢复环境。
    mov al, [BOOT_BLK + BSB_FAIL_COUNT]
    cmp al, 3
    setae al                        ; 不改变标志位
    mov [BOOT_BLK + BSB_RECOVERY], al
    jb .stamp
    mov byte [BOOT_BLK + BSB_HINT_SHOWN], 1

.stamp:
    mov byte [BOOT_BLK + BSB_IN_PROGRESS], 1
    mov byte [BOOT_BLK + BSB_LAST_STAGE], 1      ; BOOT_STAGE_EARLY
    inc dword [BOOT_BLK + BSB_BOOT_SEQ]

    call boot_crc32
    mov dword [BOOT_BLK + 8], eax

    mov ah, 0x43                    ; int 13h extended write
    call boot_io_block

    ; 快速通道：bit31 = 本槽有效，bit0 = 本次进入恢复环境。
    ; 无论写盘成功与否都写这个槽：内核据此决定是否进恢复环境，
    ; 是"本次启动"的结论；状态块是"下次启动"的输入，两者独立。
    movzx eax, byte [BOOT_BLK + BSB_RECOVERY]
    or eax, 0x80000000
    mov [RECOVERY_SLOT], eax
    ret

; ============================================================
; 读写 LBA17 与 BOOT_BLK
; 入参：AH = 0x42（读）/ 0x43（写）
; 出参：CF = 0 成功 / CF = 1 失败（5 次重试后仍失败）
; ============================================================
boot_io_block:
    push ax
    push bp
    cld
    ; 16 字节 DAP 内容全是常量（目标恒为 LBA17 / 0x5000），
    ; 用一条 rep movsw 从模板抄过去，比逐字段 mov 省下约 20 字节。
    mov si, boot_dap_tpl
    mov di, BOOT_DAP
    mov cx, 8
    rep movsw
    mov [BOOT_DAP_FN], ah                   ; 功能号借住在 DAP 保留字节
    mov bp, 5
.retry:
    mov ah, [BOOT_DAP_FN]
    mov dl, [0x0500]                        ; MBR 保存的 BIOS 启动盘号
    mov si, BOOT_DAP
    int 0x13
    jnc .ok
    dec bp
    jnz .retry
    stc
    jmp .done
.ok:
    clc
.done:
    pop bp
    pop ax
    ret

; ============================================================
; 校验 BOOT_BLK 的 magic + CRC32
; 出参：CF = 0 有效 / CF = 1 无效
; ============================================================
boot_check:
    cmp dword [BOOT_BLK], 0x53424C53        ; 'S','L','B','S'
    jne .bad
    cmp byte [BOOT_BLK + 4], '1'
    jne .bad
    call boot_crc32
    cmp eax, dword [BOOT_BLK + 8]
    jne .bad
    clc
    ret
.bad:
    stc
    ret

; ============================================================
; 计算 BOOT_BLK 偏移 12..511 的 CRC32
; （IEEE 802.3 反射多项式 0xEDB88320，初值与结果取反与内核一致）
; 入参：无（固定算 BOOT_BLK 偏移 12..511）
; 出参：EAX = CRC32
; 只保存 EBX / ECX：其余寄存器在调用点都当作易失，省下两次 32 位
; 压栈操作数前缀（本文件只剩 4096 字节预算，一个字节都要算）。
; ============================================================
boot_crc32:
    push ebx
    push ecx
    mov eax, 0xFFFFFFFF
    mov si, BOOT_BLK + 12
    mov cx, 500                             ; 512 - 12
.byte_loop:
    movzx edx, byte [si]
    xor eax, edx
    mov bl, 8
.bit_loop:
    mov edx, eax
    and edx, 1
    shr eax, 1
    test edx, edx
    jz .no_xor
    xor eax, 0xEDB88320
.no_xor:
    dec bl
    jnz .bit_loop
    inc si
    loop .byte_loop
    not eax
    pop ecx
    pop ebx
    ret

; ============================================================
; 在 BOOT_BLK 里构造一份全新状态（magic 正确、计数全零）
; 破坏：ax, cx, di（调用点不依赖这三个寄存器）
; ============================================================
boot_fresh:
    cld
    mov di, BOOT_BLK
    mov cx, 512
    xor ax, ax
    rep stosb
    mov dword [BOOT_BLK], 0x53424C53
    mov byte [BOOT_BLK + 4], '1'
    ret

; ============================================================
; BIOS INT 13h 把内核从 LBA19 搬到 0x100000
; ------------------------------------------------------------
; 每次读 64 扇区（32KB）到 0x1000:0000，然后进入 unreal mode
; （设 PE -> 装载 4GB 平坦数据段 -> 清 PE，保留段描述符缓存），
; 用 32 位 rep movsd 搬到目标物理地址。
; 盘号取自 stage2 在 0x7DB0 保存的 BIOS 启动盘号，因此 U 盘、
; SATA、以及与 CSM 映射为 INT 13h 盘的介质都能启动。
; 出参：CF=0 成功 / CF=1 读盘失败
; ============================================================
load_kernel_bios:
    ; VBE 调用可能留下非零 ES/DS，先强制归零
    xor ax, ax
    mov ds, ax
    mov es, ax

    ; 阶段 4：开始用 BIOS 读内核
    mov byte [BOOT_STAGE_SLOT], STAGE_KERNEL_BEGIN

    pusha

    mov si, msg_drv
    call serial_puts16
    mov al, [0x0500]
    call serial_hex8_16
    mov si, msg_crlf
    call serial_puts16

    mov eax, KERNEL_LBA
    mov [bios_lba], eax
    mov dword [bios_dst], KERNEL_ENTRY
    mov word [bios_left], KERNEL_SECTORS

    mov si, msg_load
    call serial_puts16

.next_chunk:
    mov ax, [bios_left]
    test ax, ax
    jz .done

    cmp ax, 64
    jbe .count_ready
    mov ax, 64
.count_ready:
    mov [bios_secs], ax
    sub word [bios_left], ax

    mov word [bios_dap + 2], ax
    mov word [bios_dap + 4], 0
    mov word [bios_dap + 6], 0x1000
    mov eax, [bios_lba]
    mov dword [bios_dap + 8], eax
    mov dword [bios_dap + 12], 0

    mov bp, 5
.retry:
    mov ah, 0x42
    mov dl, [0x0500]
    mov si, bios_dap
    int 0x13
    jnc .read_ok

    mov [bios_err], ah
    xor ah, ah
    mov dl, [0x0500]
    int 0x13
    dec bp
    jnz .retry
    jmp .fail

.read_ok:
    call unreal_copy_high

    movzx eax, word [bios_secs]
    add dword [bios_lba], eax

    movzx eax, word [bios_secs]
    shl eax, 9
    add dword [bios_dst], eax

    jmp .next_chunk

.done:
    ; 阶段 5：内核读取成功
    mov byte [BOOT_STAGE_SLOT], STAGE_KERNEL_READY
    popa
    clc
    ret
.fail:
    mov si, msg_bios_err
    call serial_puts16
    mov al, [bios_err]
    call serial_hex8_16
    mov si, msg_crlf
    call serial_puts16

    popa
    stc
    ret

; 16 位十六进制输出（AL）
serial_hex8_16:
    push ax
    push bx
    mov bl, al
    shr al, 4
    call .nibble
    mov al, bl
    and al, 0x0F
    call .nibble
    pop bx
    pop ax
    ret
.nibble:
    cmp al, 10
    jb .digit
    add al, 'A' - 10
    jmp .out
.digit:
    add al, '0'
.out:
    call serial_putc16
    ret

; 建立 unreal mode，从 0x10000 拷贝 [bios_secs]*512 字节到 [bios_dst]
unreal_copy_high:
    movzx ecx, word [bios_secs]
    shl ecx, 9
    shr ecx, 2

    lgdt [gdt_descriptor]
    mov eax, cr0
    or eax, 1
    mov cr0, eax
    jmp short $+2
    mov ax, 0x10
    mov ds, ax
    mov es, ax

    mov eax, cr0
    and eax, 0xFFFFFFFE
    mov cr0, eax
    jmp 0:unreal_here
unreal_here:
    mov esi, 0x10000
    mov edi, [bios_dst]
    a32 rep movsd

    xor ax, ax
    mov ds, ax
    mov es, ax
    ret

; ============================================================
; 32 位保护模式入口
; ============================================================
[BITS 32]

pm_entry:
    mov ax, 0x10
    mov ds, ax
    mov es, ax
    mov ss, ax
    mov esp, 0x09FFF0
    cld

    mov esi, msg_pm32
    call serial_puts32

    ; 内核已在 16 位阶段由 BIOS INT 13h 加载到 0x100000
    mov esi, msg_loaded
    call serial_puts32

    call build_page_tables

    mov esi, msg_paging
    call serial_puts32

    ; ---------- 打开 PAE + SSE/SSE2 支持 + 装入 PML4 ----------
    ; CR4.OSFXSR / OSXMMEXCPT 未置位时，任何 SSE 指令（movaps、pxor、
    ; movdqa…）都会触发 #UD。x86-64 System V ABI 要求用 XMM 传递和
    ; 保存浮点参数，libc（musl -O2）一定会生成 SSE2 指令，所以必须在
    ; 进入长模式前打开。内核自身仍以 -mno-sse 编译，不受影响。
    ; 同时清 CR0.EM/TS 并置 MP，保证 x87 与 SSE 状态切换合法。
    mov eax, cr0
    and eax, 0xFFFFFFF3        ; 清 EM(bit2)、TS(bit3)
    or  eax, 0x2               ; MP(bit1) = 1
    mov cr0, eax

    mov eax, cr4
    or eax, 0x600              ; OSFXSR | OSXMMEXCPT
    or eax, 0x20               ; PAE
    mov cr4, eax

    mov eax, PML4_BASE
    mov cr3, eax

    ; ---------- EFER.LME = 1 ----------
    mov ecx, 0xC0000080
    rdmsr
    or eax, 0x100
    wrmsr

    ; ---------- CR0.PG = 1，正式进入长模式 ----------
    mov eax, cr0
    or eax, 0x80000000
    mov cr0, eax

    ; 远跳进 64 位代码段（0x18，L=1）：EA + 32 位偏移 + 16 位选择子
    db 0xEA
    dd long_mode_entry
    dw 0x0018

; 内核加载已移到 16 位阶段的 load_kernel_bios（BIOS INT 13h），
; 不再使用 0x1F0 的 ATA PIO，因此 U 盘也能启动。

; ============================================================
; 建 4GB 恒等映射页表，2MB 大页
;   PML4[0]  -> PDPT
;   PDPT[0..3] -> 4 个 PD（每个覆盖 1GB）
;   每个 PD 512 项，每项 2MB
; 破坏：eax/ecx/edx/edi（已用 pushad 保护）
; ============================================================
build_page_tables:
    pushad
    cld

    ; 清零 5 个页（PML4 + PDPT + 4 个 PD = 0x70000..0x75FFF）
    mov edi, PML4_BASE
    xor eax, eax
    mov ecx, (5 * 4096) / 4
    rep stosd

    ; PML4[0] = PDPT | P | RW
    mov dword [PML4_BASE], (PDPT_BASE + 0x03)

    ; PDPT[0..3] = 4 个 PD | P | RW
    mov edi, PDPT_BASE
    mov eax, PD_BASE
    mov ecx, 4
.pdpt_loop:
    mov edx, eax
    or edx, 0x03
    mov [edi], edx
    add edi, 8
    add eax, 0x1000
    dec ecx
    jnz .pdpt_loop

    ; 4 x 512 项：phys N*2MB | P | RW | PS
    mov edi, PD_BASE
    mov eax, 0x00000083
    mov ecx, 2048
.pd_loop:
    mov edx, eax
    mov [edi], edx
    mov dword [edi + 4], 0
    add edi, 8
    add eax, 0x200000
    dec ecx
    jnz .pd_loop

    popad
    ret

; ============================================================
; 32 位串口输出
; ============================================================
serial_putc32:
    push eax
    push edx
    push ecx
    mov ah, al
    mov ecx, 0x10000
.wait:
    mov dx, 0x3FD
    in al, dx
    test al, 0x20
    jnz .ready
    dec ecx
    jnz .wait
.ready:
    mov dx, 0x3F8
    mov al, ah
    out dx, al
    pop ecx
    pop edx
    pop eax
    ret

; 入参：ESI = 0 结尾字符串
serial_puts32:
    push eax
    push esi
.loop:
    lodsb
    test al, al
    jz .done
    call serial_putc32
    jmp .loop
.done:
    pop esi
    pop eax
    ret

; ============================================================
; 64 位长模式入口
; ============================================================
[BITS 64]
default abs

long_mode_entry:
    ; 长模式入口第一件事关中断。
    ; 这里不能依赖"前序阶段已经 cli"：16 位阶段调用过 BIOS INT 13h，
    ; BIOS 内部会开中断，而 PIT 此时仍是 BIOS 的分频与旧的 PIC 映射，
    ; 一旦在 lidt 之后、pic_remap64 完成之前到达，就会以向量 0x08
    ; （未重映射的 IRQ0）闯进 IDT —— 那里是 double fault 门，表现为
    ; "64-bit IDT loaded" 之后随机 #DF。实测与内核体积相关（加载耗时
    ; 改变 PIT 相位），必须从根上把这条窗口关掉。
    cli
    mov ax, 0x20
    mov ds, ax
    mov es, ax
    mov ss, ax
    mov rsp, STACK_TOP
    cld

    ; 阶段 7：已进入 64 位长模式。此刻 BIOS 已经不可用，写不了盘，
    ; 所以改用"看得见"的方式留证据：在 LFB 左上角画一块 96x96 白块。
    ; 黑屏现场因此有三种可区分的形态——
    ;   全黑       : VBE 失败，或者根本没进长模式；
    ;   一直白块   : 进了长模式，但内核在早期（块设备就绪前）崩了；
    ;   白块一闪   : 内核跑起来了，之后自己清屏重绘。
    mov byte [BOOT_STAGE_SLOT], STAGE_LONG_ENTRY
    cmp word [VBE_RESULT], 0xA1B2
    jne .mark_done
    ; 必须是 4 字节加载再零扩展：VBE_RESULT+2 处只有 4 字节帧缓冲地址，
    ; 紧跟其后的是 width/height。用 mov rsi,[...] 会把宽度一起读进来，
    ; 指针瞬间飞到 0x3C0xxxxxx，写第一个像素就 #PF —— 而此刻 IDT 还没
    ; 装上，直接三重故障，现场表现就是"page tables ready"之后一片黑。
    mov esi, [VBE_RESULT + 2]
    cmp esi, 0x100000
    jb .mark_done
    cmp esi, 0xF0000000
    jae .mark_done
    movzx ecx, word [VBE_RESULT + 11]
    test ecx, ecx
    jz .mark_done
    mov r9d, 96
.mark_row:
    mov rax, rsi
    mov edx, 96
.mark_px:
    mov dword [rax], 0x00FFFFFF
    add rax, 4
    dec edx
    jnz .mark_px
    add rsi, rcx
    dec r9d
    jnz .mark_row
.mark_done:

    mov rsi, msg_long
    call serial_puts64

    call build_idt64
    lidt [idtr64]

    mov rsi, msg_idt
    call serial_puts64

    call pic_remap64

    mov rsi, msg_irq
    call serial_puts64

    sti

    mov rax, KERNEL_ENTRY
    jmp rax

; ============================================================
; 64 位串口输出
; ============================================================
serial_putc64:
    push rax
    push rdx
    push rcx
    mov ah, al
    mov ecx, 0x10000
.wait:
    mov dx, 0x3FD
    in al, dx
    test al, 0x20
    jnz .ready
    dec ecx
    jnz .wait
.ready:
    mov dx, 0x3F8
    mov al, ah
    out dx, al
    pop rcx
    pop rdx
    pop rax
    ret

; 入参：RSI = 0 结尾字符串
serial_puts64:
    push rax
    push rsi
.loop:
    lodsb
    test al, al
    jz .done
    call serial_putc64
    jmp .loop
.done:
    pop rsi
    pop rax
    ret

; ============================================================
; 构建 256 项 64 位 IDT（16B/项，位于 0x60000）
;   - 0..31   : 异常诊断入口（打印向量号后停机）
;   - 0x20    : PIT 定时器
;   - 0x21    : PS/2 键盘
;   - 其余    : 忽略型默认门（EOI 双 PIC + iretq）
; ============================================================
build_idt64:
    push rdi
    push rsi
    push rcx
    push rdx
    push rax

    lea rdi, [idt_entries]
    mov ecx, 256
.fill:
    mov rax, isr_default
    call set_gate64
    add rdi, 16
    dec ecx
    jnz .fill

    ; 32 个异常入口（地址表在 exc_table）
    lea rsi, [exc_table]
    xor ecx, ecx
.exc:
    mov rax, [rsi + rcx * 8]
    mov rdi, rcx
    shl rdi, 4
    add rdi, idt_entries
    call set_gate64
    inc ecx
    cmp ecx, 32
    jb .exc

    ; IRQ0 / IRQ1
    mov rax, isr_timer
    mov rdi, idt_entries + 0x20 * 16
    call set_gate64

    ; 向量 0x81：主动让出（内核用 int $0x81 触发上下文切换）
    mov rax, isr_yield
    mov rdi, idt_entries + 0x81 * 16
    call set_gate64

    mov rax, isr_keyboard
    mov rdi, idt_entries + 0x21 * 16
    call set_gate64

    ; IRQ9 = SCI（从片 IRQ1 → 主片 IRQ2 级联 → 向量 0x29）
    mov rax, isr_sci
    mov rdi, idt_entries + 0x29 * 16
    call set_gate64

    ; 向量 0xFF：LAPIC spurious（SVR 中配置的向量号）
    mov rax, isr_spurious
    mov rdi, idt_entries + 0xFF * 16
    call set_gate64

    ; 向量 0xF0：AP 工作唤醒 IPI（fixed delivery）
    mov rax, isr_ipi
    mov rdi, idt_entries + 0xF0 * 16
    call set_gate64

    pop rax
    pop rdx
    pop rcx
    pop rsi
    pop rdi
    ret

; ============================================================
; 写一个中断门
; 入参：RAX = handler 地址，RDI = 门结构地址
; 破坏：RAX
; ============================================================
set_gate64:
    mov [rdi], ax
    mov word [rdi + 2], 0x0018      ; CS = 64 位代码段
    mov byte [rdi + 4], 0           ; IST = 0
    mov byte [rdi + 5], 0x8E        ; P=1, DPL=0, 64 位中断门
    shr rax, 16
    mov [rdi + 6], ax
    shr rax, 16
    mov [rdi + 8], eax
    mov dword [rdi + 12], 0
    ret

; ============================================================
; PIC 8259 重映射：IRQ0-7 -> 0x20-0x27，IRQ8-15 -> 0x28-0x2F
;   主片开放 IRQ0(timer) / IRQ1(keyboard) / IRQ2(cascade)
;   从片只开放 IRQ9(SCI)
;   ELCR 把 IRQ9 设为电平触发：ACPI SCI 是低电平有效、共享的，
;   边沿触发会漏事件（QEMU 的 PIIX4 与真实芯片组都遵循这条）。
; ============================================================
pic_remap64:
    mov al, 0x11
    out 0x20, al
    mov al, 0x20
    out 0x21, al
    mov al, 0x04
    out 0x21, al
    mov al, 0x01
    out 0x21, al
    mov al, 0xF8                ; IRQ0/1/2 开放
    out 0x21, al

    mov al, 0x11
    out 0xA0, al
    mov al, 0x28
    out 0xA1, al
    mov al, 0x02
    out 0xA1, al
    mov al, 0x01
    out 0xA1, al
    mov al, 0xFD                ; 只开放 IRQ9
    out 0xA1, al

    ; ELCR（0x4D0 主片 / 0x4D1 从片）：IRQ9 = 从片 bit1
    ; 注意端口号 > 0xFF，必须放 DX 用 in/out dx 访问，
    ; `out 0x4D1, al` 会被 NASM 截断成 0xD1 并写坏 DMA 控制器。
    mov dx, 0x4D1
    in al, dx
    or al, 0x02
    out dx, al
    ret

; ============================================================
; 中断 / 异常入口
; ------------------------------------------------------------
; #PF（14）有独立的入口：CPU 会额外压入 error code，而且必须能够在
; C 层修复后 iretq 续跑，不能走"打印后停机"的统一出口。
; 其余异常仍然只用于诊断，因此共用 exc_common。
; ============================================================
%macro EXC_STUB 1
isr_exc%1:
    push qword %1
    jmp exc_common
%endmacro

%assign exc_index 0
%rep 32
%if exc_index != 14
    EXC_STUB exc_index
%endif
%assign exc_index exc_index + 1
%endrep

; 异常统一出口：串口打印向量号与现场 RIP 后停机（不做恢复，异常即内核 bug）
; 进入时栈顶布局（由 EXC_STUB 压入向量号后）：
;   [rsp+0] 向量号  [rsp+8] rip  [rsp+16] cs  [rsp+24] rflags
; 只打印 RIP：定位"哪条指令非法"最短路径就是它，CS/RFLAGS 在 ring0 恒为
; 0x18/固定值，没有诊断增量。
exc_common:
    pop rdi
    mov rsi, msg_exc
    call serial_puts64
    mov al, dil
    shr al, 4
    call hex_nibble64
    mov al, dil
    and al, 0x0F
    call hex_nibble64

    mov rsi, msg_exc_rip
    call serial_puts64
    ; 硬件帧（同一特权级）从栈顶依次是：错误码（仅部分异常）、RIP、
    ; CS、RFLAGS。这里把 4 个 qword 原样打出来，避免因为"有没有错误码"
    ; 判断失误而把错误码当成 RIP 解释，误导定位。
    mov rbx, rsp
    mov rbp, 4
.frame_q:
    mov rdx, [rbx]
    mov ecx, 16
.q_hex:
    rol rdx, 4
    mov al, dl
    and al, 0x0F
    call hex_nibble64
    loop .q_hex
    mov al, ' '
    call serial_putc64
    add rbx, 8
    dec rbp
    jnz .frame_q

    mov al, 10
    call serial_putc64
.halt:
    cli
    hlt
    jmp .halt

; ============================================================
; #PF（向量 14）专用入口
; ------------------------------------------------------------
; CPU 压栈顺序（从栈顶向高地址）：
;   [rsp+0]  error_code
;   [rsp+8]  rip
;   [rsp+16] cs
;   [rsp+24] rflags
;   [rsp+32] rsp（CPL 变化时压入；本内核异常始终来自 ring0）
;   [rsp+40] ss
;
; 调用 C 处理函数前必须满足 System V AMD64 ABI：
;   - 没有 shadow space
;   - call 指令执行时 rsp 16 字节对齐
; 中断可能发生在任意指令边界，进入时 rsp 不保证对齐，
; 因此保存现场后用 and rsp, -16 动态对齐，调用结束再回到 rbp。
;
; C 签名：
;   int page_fault_handler(uint64_t cr2, uint64_t error, uint64_t rip)
; 返回 1 = 映射已建立，恢复现场后 iretq 重新执行触发缺页的指令。
;
; 保存 r12/r13 是必须的：它们属于 SysV 的 callee-saved 寄存器，
; 被中断的代码可能正在使用；不保存会在成功续跑后悄悄改坏调用者状态。
; ============================================================
isr_exc14:
    push rbp
    push rax
    push rcx
    push rdx
    push rsi
    push rdi
    push r8
    push r9
    push r10
    push r11
    push r12
    push r13

    mov rbp, rsp
    mov r12, [rbp + 96]          ; error code（12 个 push = 96 字节）
    mov r13, [rbp + 104]         ; rip

    ; 在调用 C 之前固化现场，避免嵌套缺页覆盖寄存器保存区后无法排障
    mov rax, cr2
    mov [PF_LAST_CR2], rax
    mov [PF_LAST_ERROR], r12
    mov [PF_LAST_RIP], r13

    mov rax, [PF_HANDLER_ADDR]
    test rax, rax
    jz .fatal

    and rsp, -16
    mov rdi, cr2
    mov rsi, r12
    mov rdx, r13
    call rax
    mov rsp, rbp

    test eax, eax
    jz .fatal

    pop r13
    pop r12
    pop r11
    pop r10
    pop r9
    pop r8
    pop rdi
    pop rsi
    pop rdx
    pop rcx
    pop rax
    pop rbp
    add rsp, 8                   ; 丢弃 error code
    iretq

.fatal:
    mov rsp, rbp
    pop r13
    pop r12
    pop r11
    pop r10
    pop r9
    pop r8
    pop rdi
    pop rsi
    pop rdx
    pop rcx
    pop rax
    pop rbp
    add rsp, 8                   ; 丢弃 error code

    mov rsi, msg_pf
    call serial_puts64
    mov rsi, msg_pf_cr2
    call serial_puts64
    mov rax, [PF_LAST_CR2]
    call serial_hex64
    mov rsi, msg_pf_err
    call serial_puts64
    mov rax, [PF_LAST_ERROR]
    call serial_hex64
    mov rsi, msg_pf_rip
    call serial_puts64
    mov rax, [PF_LAST_RIP]
    call serial_hex64
    mov al, 13
    call serial_putc64
    mov al, 10
    call serial_putc64
.halt_pf:
    cli
    hlt
    jmp .halt_pf

; 输出 RAX 的 16 位十六进制（大写，无前缀）
serial_hex64:
    push rax
    push rcx
    push rdx
    push rbx
    mov rbx, rax
    mov ecx, 16
.loop:
    mov rax, rbx
    shr rax, 60
    cmp al, 10
    jb .digit
    add al, 'A' - 10
    jmp .emit
.digit:
    add al, '0'
.emit:
    call serial_putc64
    shl rbx, 4
    dec ecx
    jnz .loop
    pop rbx
    pop rdx
    pop rcx
    pop rax
    ret

hex_nibble64:
    cmp al, 10
    jb .digit
    add al, 'A' - 10
    jmp serial_putc64
.digit:
    add al, '0'
    jmp serial_putc64

; 未注册向量：EOI 双 PIC 后直接返回
isr_default:
    push rax
    push rdx
    mov al, 0x20
    out 0x20, al
    out 0xA0, al
    pop rdx
    pop rax
    iretq

; LAPIC spurious 中断（向量 0xFF）专用：直接返回。
; spurious 不需要任何 EOI；更不能写 8259 的 EOI，否则会把 BSP
; 正在服务的 PIC 中断提前清掉，导致后续 IRQ 丢失。
isr_spurious:
    iretq

; LAPIC fixed IPI（向量 0xF0）：唤醒 AP 去取并行工作。
; fixed-delivery IPI 也必须在处理完后写 LAPIC EOI（0xFEE000B0），
; 否则 ISR 对应位一直挂起，后续同优先级 IPI 全部被阻塞：
; 表现为 AP 只响应第一次唤醒，之后再发 0xF0 都无效。
; 只能写 LAPIC EOI，绝不能写 8259 的 EOI（AP 与 BSP 共享 8259，
; 误清会让 BSP 丢失正在处理的键盘/定时器中断）。
isr_ipi:
    push rax
    mov eax, 0xFEE000B0
    mov dword [rax], 0
    pop rax
    iretq

; ============================================================
; PIT 定时器（IRQ0 / 向量 0x20）—— 抢占式调度的时钟源
; ------------------------------------------------------------
; 必须保存完整通用寄存器现场：中断可能发生在任意指令处，被中断的
; 代码仍然依赖 caller-saved 寄存器（rax/rcx/rdx/rsi/rdi/r8-r11），
; 只保存 callee-saved 会被 C 回调改写后静默算错。
;
; 帧布局（高 -> 低）：
;   ss rsp rflags cs rip | rax rbx rcx rdx rsi rdi rbp r8..r15
; 栈顶（最低地址）是 r15，与下面的 pop 顺序严格镜像。
;
; sched_tick_entry 返回 0 表示继续当前任务；非 0 是要恢复的帧地址，
; 直接换栈指针即可——保存与恢复的代码完全对称，因此支持在中断
; 出口切换到任意一个此前被同样方式保存过的任务。
;
; EOI 放在切换之后：8259 的状态与栈无关，切换后发 EOI 语义相同。
; 用特定 EOI（0x60 | 0）：非特定 EOI 在 IRQ2 级联服务期间会清错位。
; ============================================================
isr_timer:
    push rax
    push rbx
    push rcx
    push rdx
    push rsi
    push rdi
    push rbp
    push r8
    push r9
    push r10
    push r11
    push r12
    push r13
    push r14
    push r15

    mov rdi, rsp                     ; 完整现场帧指针
    mov rax, [TIMER_CALLBACK_ADDR]
    test rax, rax
    jz .eoi
    call rax
    test rax, rax
    jz .eoi
    mov rsp, rax                     ; 切换到下一个任务的帧

.eoi:
    mov al, 0x60
    out 0x20, al

    pop r15
    pop r14
    pop r13
    pop r12
    pop r11
    pop r10
    pop r9
    pop r8
    pop rbp
    pop rdi
    pop rsi
    pop rdx
    pop rcx
    pop rbx
    pop rax
    iretq

; ============================================================
; 软中断 0x81 —— 主动让出 CPU
; ------------------------------------------------------------
; 长模式下 int n 与硬件中断压入完全相同的 iret 帧
; （rip/cs/rflags/rsp/ss），所以这里可以复用与 isr_timer 相同的
; 保存/恢复序列，只是不发 EOI（8259 没有参与本次中断）。
;
; 为什么需要独立向量：时钟 tick 要先扣时间片再决定切不切，而主动
; 让出必须无条件尝试切换；共用向量会让 let-yield 变成"时间片没
; 用完就不切"。
; ============================================================
isr_yield:
    push rax
    push rbx
    push rcx
    push rdx
    push rsi
    push rdi
    push rbp
    push r8
    push r9
    push r10
    push r11
    push r12
    push r13
    push r14
    push r15

    mov rdi, rsp
    mov rax, [YIELD_CALLBACK_ADDR]
    test rax, rax
    jz .done
    call rax
    test rax, rax
    jz .done
    mov rsp, rax

.done:
    pop r15
    pop r14
    pop r13
    pop r12
    pop r11
    pop r10
    pop r9
    pop r8
    pop rbp
    pop rdi
    pop rsi
    pop rdx
    pop rcx
    pop rbx
    pop rax
    iretq

; PS/2 键盘：扫描码写入环形缓冲（C 层轮询消费）
;   0xA000 : head（本 ISR 写）
;   0xA002 : tail（C 层写）
;   0xA010 : 64 字节环形缓冲
; 单字节 mailbox 在连续扫描码（如 Ctrl+S = ctrl down / s down / s up /
; ctrl up 四个事件）时会互相覆盖，导致修饰键状态错乱，因此改为环形缓冲。
KB_HEAD_ADDR equ 0xA000
KB_TAIL_ADDR equ 0xA002
KB_BUF_ADDR  equ 0xA010
KB_BUF_MASK  equ 63

isr_keyboard:
    push rax
    push rcx
    push rdx
    push rsi
    ; 8042 输出缓冲只有一个字节，键盘和鼠标共用。
    ; 只有"OBF=1 且 AUX=0"才是键盘数据。
    ; AUX=1 的鼠标字节必须读走丢弃：TTY 模式没有鼠标轮询者，
    ; 不读的话输出缓冲会一直被鼠标包占住，键盘中断再也取不到
    ; 数据，表现为"从 GUI 退出到 TTY 后键盘完全没反应"。
    in al, 0x64
    mov cl, al
    and cl, 0x21                ; bit0=OBF, bit5=AUX
    cmp cl, 0x01
    jne .not_kbd
    in al, 0x60
    movzx esi, word [KB_HEAD_ADDR]
    lea edx, [esi + 1]
    and edx, KB_BUF_MASK
    movzx ecx, word [KB_TAIL_ADDR]
    cmp edx, ecx
    je .drop                       ; 缓冲满：丢弃最新扫描码
    mov [KB_BUF_ADDR + rsi], al
    mov [KB_HEAD_ADDR], dx
    jmp .drop
.not_kbd:
    test al, 0x01                  ; OBF=0 就没什么可读
    jz .drop
    in al, 0x60                    ; 鼠标字节：读走丢弃
.drop:
    mov al, 0x61                ; 特定 EOI：主片 IRQ1
    out 0x20, al
    pop rsi
    pop rdx
    pop rcx
    pop rax
    iretq

; ============================================================
; IRQ9 = SCI：转交内核注册的 ACPI 分发器
; ------------------------------------------------------------
; 回调地址由内核在 ACPICA 初始化完成后写入 SCI_CALLBACK_ADDR。
; 必须在中断上下文里清掉 GPE（ACPICA 的 SCI handler 会做），
; 否则 EOI 之后 SCI 电平仍然有效，会立刻再次进入本 ISR。
;
; SysV ABI：被调函数不需要 shadow space，但要求 call 指令处
; 16 字节对齐；9 个 push（72 字节）刚好把 RSP 从 8 mod 16 对齐到
; 0 mod 16。
; ============================================================
isr_sci:
    push rax
    push rcx
    push rdx
    push rsi
    push rdi
    push r8
    push r9
    push r10
    push r11

    mov rax, [SCI_CALLBACK_ADDR]
    test rax, rax
    jz .no_handler
    call rax

.no_handler:
    ; IRQ9 在从片：必须用特定 EOI（OCW2 = 0x60 | IRQ 位）。
    ; 非特定 EOI（0x20）清的是 PIC 中"当前最高优先级 ISR 位"：
    ; 定时器 IRQ0 若在 SCI 服务期间触发，会把 IRQ2 的 ISR 位留下，
    ; 主片从此屏蔽级联，后续从片中断（包括下一次电源键）全部丢失。
    mov al, 0x61                ; 从片 IRQ1（= IRQ9）
    out 0xA0, al
    mov al, 0x62                ; 主片 IRQ2（级联）
    out 0x20, al

    pop r11
    pop r10
    pop r9
    pop r8
    pop rdi
    pop rsi
    pop rdx
    pop rcx
    pop rax
    iretq

; ============================================================
; VBE BIOS 初始化（实模式）
; 按优先级挑选 32bpp + 线性帧缓冲模式，结果写 0x7DF0
; 破坏：ax, bx, cx, dx, di, si, es
; ============================================================
[BITS 16]

vbe_init:
    ; 结果结构必须先清零。0x7DF0 是 BIOS 低内存，上一次启动或固件残留
    ; 里完全可能碰巧出现 0xA1B2；内核只认 magic，一旦认到就会拿着一堆
    ; 垃圾参数去映射帧缓冲，症状正是"能进内核却全黑"。
    mov word [VBE_RESULT], 0
    mov dword [VBE_RESULT + 16], 0
    mov dword [VBE_RESULT + 20], 0
    mov byte [VBE_RESULT + 24], 0
    mov byte [vbe_edid_only], 0

    ; VBE 2.0+：控制块前 4 字节必须写 "VBE2"，否则部分 BIOS
    ; （VMware / Phoenix）只返回 VBE 1.x 模式列表，看不到 LFB 模式。
    mov dword [VBE_CTL_BUF], 0x32454256

    xor ax, ax
    mov es, ax

    mov ax, 0x4F00
    mov di, VBE_CTL_BUF
    int 0x10
    cmp ax, 0x004F
    je .vbe_4f_ok
    mov [VBE_RESULT + 16], ax             ; 阶段状态：4F00 返回码
    push ax
    mov si, msg_vbe_4f_fail
    call serial_puts16
    pop ax
    call serial_hex_ax16
    mov si, msg_crlf
    call serial_puts16
    jmp .vbe_fail
.vbe_4f_ok:
    mov byte [BOOT_STAGE_SLOT], STAGE_VBE_4F_DONE
    mov si, msg_vbe_4f_ok
    call serial_puts16

    ; ---------- EDID：先问显示器"你原生多少" ----------
    ; 拉伸的根因不是"分辨率不够高"，而是"送过去的信号不是面板原生像素"。
    ; BIOS 的模式列表里通常同时有 1920x1080 与 1600x900，我们以前写死优先
    ; 前者之外的 1600x900，显示器只能自己放大，画面就糊了。
    ; 这里通过 VBE 4F15 读 EDID 块 0，拿首选时序的分辨率作为唯一目标。
    call vbe_read_edid
    jc .prefer_start
    mov byte [VBE_RESULT + 24], 1
    mov ax, [vbe_native_w]
    mov [VBE_RESULT + 20], ax
    mov ax, [vbe_native_h]
    mov [VBE_RESULT + 22], ax

    ; EDID 有效：只试原生分辨率。选不出来就直接跳到"面积最大"，
    ; 绝不回退到写死的优先表——那等于把拉伸重新装回去。
    mov byte [vbe_edid_only], 1
    mov ax, [vbe_native_w]
    mov [vbe_want_w], ax
    mov ax, [vbe_native_h]
    mov [vbe_want_h], ax
    xor bx, bx
    jmp .mode_loop

.prefer_start:
    mov si, vbe_prefer
.prefer_loop:
    mov ax, [si]                  ; 期望宽度（0 = 优先级表结束）
    test ax, ax
    jz .fallback_start
    mov [vbe_want_w], ax
    mov ax, [si + 2]              ; 期望高度
    mov [vbe_want_h], ax

    xor bx, bx                    ; 模式列表字节偏移
.mode_loop:
    push es
    les di, [VBE_CTL_BUF + 0x0E]  ; VideoModePtr 在 0x0E
    mov dx, [es:di + bx]
    pop es
    cmp dx, 0xFFFF
    je .next_pref

    mov ax, 0x4F01
    mov cx, dx
    mov di, VBE_MODE_BUF
    push bx                       ; BIOS 可能踩 BX，保住循环偏移
    int 0x10
    pop bx
    cmp ax, 0x004F
    jne .next_mode

    ; 模式必须满足：支持线性帧缓冲、直接色、32bpp
    test byte [VBE_MODE_BUF + 0x00], 0x80   ; ModeAttributes.bit7 = LFB
    jz .next_mode
    cmp byte [VBE_MODE_BUF + 0x1B], 6       ; MemoryModel = Direct Color
    jne .next_mode
    cmp byte [VBE_MODE_BUF + 0x19], 32      ; BitsPerPixel
    jne .next_mode

    mov ax, [vbe_want_w]
    cmp word [VBE_MODE_BUF + 0x12], ax      ; XResolution
    jne .next_mode
    mov ax, [vbe_want_h]
    cmp word [VBE_MODE_BUF + 0x14], ax      ; YResolution
    jne .next_mode

    ; ---------- 命中：设置模式（置 LFB bit），再查一次模式信息 ----------
    push dx                       ; 保住原始模式号（不带 0x4000）
    mov [VBE_RESULT + 18], dx     ; 候选模式号：4F02 若卡死/失败也留在盘上
    mov bx, dx
    or bx, 0x4000
    mov ax, 0x4F02
    int 0x10
    pop dx
    mov [VBE_RESULT + 16], ax     ; 4F02 返回码
    cmp ax, 0x004F
    jne .next_pref

    mov ax, 0x4F01
    mov cx, dx
    mov di, VBE_MODE_BUF
    int 0x10
    mov [VBE_RESULT + 16], ax     ; 4F01 复查返回码
    cmp ax, 0x004F
    jne .next_pref

    ; ---------- 存结果到 0x7DF0（C 层直接读） ----------
    mov word [VBE_RESULT], 0xA1B2          ; magic = OK
    mov eax, [VBE_MODE_BUF + 0x28]         ; FrameBufferBase (phys) @ 0x28
    mov [VBE_RESULT + 2], eax
    mov ax, [VBE_MODE_BUF + 0x12]          ; XResolution @ 0x12
    mov [VBE_RESULT + 6], ax
    mov ax, [VBE_MODE_BUF + 0x14]          ; YResolution @ 0x14
    mov [VBE_RESULT + 8], ax
    mov al, [VBE_MODE_BUF + 0x19]          ; BitsPerPixel @ 0x19
    mov [VBE_RESULT + 10], al
    mov ax, [VBE_MODE_BUF + 0x10]          ; BytesPerScanLine @ 0x10
    mov [VBE_RESULT + 11], ax
    mov byte [BOOT_STAGE_SLOT], STAGE_VBE_SET
    ret

.next_mode:
    add bx, 2
    jmp .mode_loop

.next_pref:
    ; EDID 路径只有"原生分辨率"一个目标，没命中就直接让位给
    ; "面积最大"兜底，不再去翻写死的优先表。
    cmp byte [vbe_edid_only], 0
    jne .fallback_start
    add si, 4
    jmp .prefer_loop

; ---------- 兜底：优先表没有匹配时，选面积最大的 32bpp LFB 模式 ----------
.fallback_start:
    xor bx, bx
    mov word [vbe_best_mode], 0xFFFF
    mov dword [vbe_best_bytes], 0

.fb_mode_loop:
    push es
    les di, [VBE_CTL_BUF + 0x0E]
    mov dx, [es:di + bx]
    pop es
    cmp dx, 0xFFFF
    je .fb_done

    mov ax, 0x4F01
    mov cx, dx
    mov di, VBE_MODE_BUF
    push bx
    int 0x10
    pop bx
    cmp ax, 0x004F
    jne .fb_next

    test byte [VBE_MODE_BUF + 0x00], 0x80
    jz .fb_next
    cmp byte [VBE_MODE_BUF + 0x1B], 6
    jne .fb_next
    cmp byte [VBE_MODE_BUF + 0x19], 32
    jne .fb_next

    ; bytes = pitch * height，必须 <= 8MB（backbuffer 上限）
    movzx eax, word [VBE_MODE_BUF + 0x10]
    movzx ecx, word [VBE_MODE_BUF + 0x14]
    imul eax, ecx
    cmp eax, 8*1024*1024
    ja .fb_next

    cmp eax, [vbe_best_bytes]
    jbe .fb_next
    mov [vbe_best_bytes], eax
    mov [vbe_best_mode], dx

.fb_next:
    add bx, 2
    jmp .fb_mode_loop

.fb_done:
    mov dx, [vbe_best_mode]
    cmp dx, 0xFFFF
    jne .fb_set
    mov si, msg_vbe_nomode
    call serial_puts16
    jmp .vbe_fail
.fb_set:
    push dx
    mov [VBE_RESULT + 18], dx     ; 兜底选中的模式号
    mov bx, dx
    or bx, 0x4000
    mov ax, 0x4F02
    int 0x10
    pop dx
    mov [VBE_RESULT + 16], ax
    cmp ax, 0x004F
    jne .vbe_fail

    mov ax, 0x4F01
    mov cx, dx
    mov di, VBE_MODE_BUF
    int 0x10
    mov [VBE_RESULT + 16], ax
    cmp ax, 0x004F
    jne .vbe_fail

    mov word [VBE_RESULT], 0xA1B2
    mov eax, [VBE_MODE_BUF + 0x28]
    mov [VBE_RESULT + 2], eax
    mov ax, [VBE_MODE_BUF + 0x12]
    mov [VBE_RESULT + 6], ax
    mov ax, [VBE_MODE_BUF + 0x14]
    mov [VBE_RESULT + 8], ax
    mov al, [VBE_MODE_BUF + 0x19]
    mov [VBE_RESULT + 10], al
    mov ax, [VBE_MODE_BUF + 0x10]
    mov [VBE_RESULT + 11], ax
    mov byte [BOOT_STAGE_SLOT], STAGE_VBE_SET
    ret

.vbe_fail:
    mov word [VBE_RESULT], 0x0000          ; magic = fail
    mov byte [VBE_RESULT + 24], 0          ; EDID 结论一并作废

    ; 部分 BIOS 在 4F02 返回失败后仍会停留在图形模式。显式恢复
    ; 80x25 文本模式，保证内核的文本终端真的看得见，而不是黑屏。
    call bios_text_mode
    ret

; 期望模式表：宽, 高（按优先级，0,0 结束）
; 16x32 字体下：1600x900 → 100x28 字符，1440x900 → 90x28，
; 1280x720 → 80x22，1024x768 → 64x24。改这张表即可改默认终端尺寸。
vbe_prefer:
    dw 1600, 900
    dw 1440, 900
    dw 1280, 720
    dw 1024, 768
    dw 0, 0
vbe_want_w: dw 0
vbe_want_h: dw 0
vbe_best_mode:  dw 0xFFFF
vbe_best_bytes: dd 0

msg_vbe_4f_ok:   db '[PM] VBE 4F00 ok', 13, 10, 0
msg_vbe_4f_fail: db '[PM] VBE 4F00 ax=', 0
msg_vbe_nomode:  db '[PM] VBE no 32bpp LFB mode', 13, 10, 0

; AX 的 4 位十六进制输出（16 位实模式串口）
serial_hex_ax16:
    push ax
    push bx
    push cx
    mov bx, ax
    mov cx, 4
.hx_loop:
    rol bx, 4
    mov al, bl
    and al, 0x0F
    cmp al, 10
    jb .hx_digit
    add al, 'A' - 10
    jmp .hx_out
.hx_digit:
    add al, '0'
.hx_out:
    call serial_putc16
    loop .hx_loop
    pop cx
    pop bx
    pop ax
    ret

; ============================================================
; GDT
;   0x08 : 32 位代码（用于 16->32 跳转）
;   0x10 : 32 位数据
;   0x18 : 64 位代码（L=1, D=0）
;   0x20 : 数据（长模式下平坦寻址）
; ============================================================
ALIGN 8
gdt_start:
    dq 0x0000000000000000      ; Null

    ; 0x08: 32-bit Code
    dw 0xFFFF
    dw 0x0000
    db 0x00
    db 0x9A                    ; P=1, DPL=0, S=1, Code/Readable
    db 0xCF                    ; G=1, D=1, LimitH=0xF
    db 0x00

    ; 0x10: 32-bit Data
    dw 0xFFFF
    dw 0x0000
    db 0x00
    db 0x92                    ; P=1, DPL=0, S=1, Data/Writable
    db 0xCF
    db 0x00

    ; 0x18: 64-bit Code
    dw 0xFFFF
    dw 0x0000
    db 0x00
    db 0x9A
    db 0xAF                    ; G=1, D=0, L=1, LimitH=0xF
    db 0x00

    ; 0x20: Data（长模式）
    dw 0xFFFF
    dw 0x0000
    db 0x00
    db 0x92
    db 0xCF
    db 0x00
gdt_end:

gdt_descriptor:
    dw gdt_end - gdt_start - 1
    dd gdt_start

; ============================================================
; 64 位 IDT 描述符与异常地址表
; IDT 本体在 0x60000，这里只放 10 字节的 IDTR 与 32 个入口地址
; ============================================================
ALIGN 8
idtr64:
    dw 256 * 16 - 1
    dq IDT_BASE

exc_table:
    dq isr_exc0
    dq isr_exc1
    dq isr_exc2
    dq isr_exc3
    dq isr_exc4
    dq isr_exc5
    dq isr_exc6
    dq isr_exc7
    dq isr_exc8
    dq isr_exc9
    dq isr_exc10
    dq isr_exc11
    dq isr_exc12
    dq isr_exc13
    dq isr_exc14
    dq isr_exc15
    dq isr_exc16
    dq isr_exc17
    dq isr_exc18
    dq isr_exc19
    dq isr_exc20
    dq isr_exc21
    dq isr_exc22
    dq isr_exc23
    dq isr_exc24
    dq isr_exc25
    dq isr_exc26
    dq isr_exc27
    dq isr_exc28
    dq isr_exc29
    dq isr_exc30
    dq isr_exc31

; ============================================================
; 串口诊断消息（全部纯 ASCII）
; ============================================================
msg_vbe_ok:   db '[PM] VBE mode set', 13, 10, 0
msg_vbe_fail: db '[PM] VBE unavailable, text fallback', 13, 10, 0
msg_pm32:     db '[PM] 32-bit protected mode', 13, 10, 0
msg_load:       db '[PM] loading kernel via BIOS INT 13h', 13, 10, 0
msg_loaded:     db '[PM] kernel loaded at 0x100000', 13, 10, 0
msg_kernel_ok:  db '[PM] kernel transfer complete', 13, 10, 0
msg_kernel_fail: db '[PM] KERNEL LOAD FAILED (INT 13h)', 13, 10, 0
; 真机屏幕版本：读盘失败时直接打在 BIOS 文本模式屏幕上
msg_kernel_fail_screen: db 'SaylterOS: KERNEL LOAD FAILED (INT 13h err=0x', 0
msg_crlf_screen:        db ')', 13, 10, 0
msg_drv:        db '[PM] boot drive=0x', 0
msg_bios_err:   db '[PM] int13h AH=', 0
msg_crlf:       db 13, 10, 0

; 状态块 DAP 模板：16 字节常量，boot_io_block 用 rep movsw 抄到 0x4F00。
; 偏移 1 是保留字节，运行时被改写成 int 13h 功能号（BIOS 忽略该字节）。
ALIGN 2
boot_dap_tpl:
    db 0x10, 0x00
    dw 1
    dw BOOT_BLK
    dw 0
    dq BOOT_STATE_LBA
msg_paging:   db '[PM] page tables ready', 13, 10, 0
msg_long:     db '[PM] 64-bit long mode', 13, 10, 0
msg_idt:      db '[PM] 64-bit IDT loaded', 13, 10, 0
msg_irq:      db '[PM] IRQ0/IRQ1/IRQ9 enabled', 13, 10, 0
msg_exc:      db '[PM] EXCEPTION vector=0x', 0
msg_exc_rip:  db ' rip=', 0
msg_pf:       db '[PM] PAGE FAULT cr2=', 0

; ============================================================
; BIOS 内核加载状态
; ============================================================
ALIGN 4
bios_dap:
    db 0x10
    db 0x00
    dw 0            ; 扇区数
    dw 0            ; 目标偏移
    dw 0x1000       ; 目标段
    dq 0            ; LBA

bios_lba:   dd 0
bios_dst:   dd 0
bios_left:  dw 0
bios_secs:  dw 0
bios_err:   db 0
msg_pf_cr2:   db '0x', 0
msg_pf_err:   db ' error=', 0
msg_pf_rip:   db ' rip=', 0

; ============================================================
; 启动盘原始快照（BIOS INT 13h AH=43h）—— 仅调试/疯狂构建
; ------------------------------------------------------------
; 只写 [0x500] 保存的 BIOS 启动盘号，绝不枚举/写入其它磁盘。
; 每次启动写一次，内容是低内存里那 64 字节的原始快照：
;   +0x00 : 0x7D90..0x7DEF（阶段码 / 恢复槽 / 缺页现场 / 回调槽）
;   +0x60 : 0x7DF0..0x7E0F（VBE 结果 + EDID 结论）
; 刻意不做格式化。之前那套十六进制 + 字符串日志把调试镜像顶到
; 5970B，而 pm 在盘上只有 LBA5..16（6144B）、在内存里只有 5632B，
; 结果 -Crazy 构建根本通不过，真机黑屏反而一条证据都留不下。
;
; 为什么必须限定在 SAYLTER_DEBUG_BOOT：普通构建绝不写用户介质。
; 诊断镜像是"要排查时才烧一张"，不是每次开机都往 U 盘上刻一笔。
; ============================================================
%ifdef SAYLTER_DEBUG_BOOT

raw_dump_once:
    pusha
    push ds
    push es
    xor ax, ax
    mov ds, ax
    mov es, ax

    ; 目标缓冲 0x3000..0x31FF：常规内存空档，不占镜像预算。
    ; 先清零，保证尾部是确定的 0，而不是上一轮残留。
    mov di, RAW_DUMP_BUF
    xor ax, ax
    mov cx, 256
    rep stosw

    ; 两个块原样抄过去：
    ;   +0x00 : 0x7D90..0x7DEF（阶段码 / 恢复槽 / 缺页现场 / 回调槽）
    ;   +0x60 : 0x7DF0..0x7E0F（VBE 结果 + EDID 结论）
    ; 起点取 0x7D90 而不是 0x7DD0，是为了把 0x7D9C 的阶段码一起带上：
    ; "最后走到哪一步"比"具体卡在哪个函数"更常用。
    mov si, 0x7D90
    mov di, RAW_DUMP_BUF
    mov cx, 48
    rep movsw
    mov si, VBE_RESULT
    mov di, RAW_DUMP_BUF + 0x60
    mov cx, 16
    rep movsw

    mov word [raw_dap + 2], 1
    mov word [raw_dap + 4], RAW_DUMP_BUF
    mov word [raw_dap + 6], 0
    mov ax, RAW_LOG_LBA
    mov [raw_dap + 8], ax
    mov word [raw_dap + 10], 0
    mov word [raw_dap + 12], 0
    mov word [raw_dap + 14], 0

    mov bp, 3
.retry:
    xor ax, ax
    mov ds, ax
    mov es, ax
    mov ax, 0x4300
    mov dl, [0x0500]
    mov si, raw_dap
    int 0x13
    jnc .ok
    xor ax, ax
    mov ds, ax
    xor ah, ah
    mov dl, [0x0500]
    int 0x13
    dec bp
    jnz .retry
.ok:
    pop es
    pop ds
    popa
    ret

; 格式化日志（字符串 / 十六进制）已经整体移除：
; 内核起来之后由 debug.c 负责可读日志，pm 只保证"原始快照一定落盘"。

ALIGN 16
raw_dap:
    db 0x10
    db 0x00
    dw 1
    dw 0
    dw 0
    dq 0

%endif  ; SAYLTER_DEBUG_BOOT

; ============================================================
; 读 EDID（VBE 4F15h / BL=01h），解析首选时序的原生分辨率
; ------------------------------------------------------------
; 出参：CF=0 有效，[vbe_native_w] / [vbe_native_h] 已填；
;       CF=1 无效（BIOS 不支持 DDC、校验和错、首选描述符是
;       显示器描述符而不是时序）。
; 只取第一个 Detailed Timing Descriptor（偏移 54）：EDID 规范
; 保证它就是首选时序，正好等于面板原生像素。
; ============================================================
vbe_read_edid:
    pusha
    push es

    xor ax, ax
    mov es, ax

    ; 先清零 128 字节：有些 BIOS 4F15 返回成功但一个字节都不写。
    mov di, EDID_BUF
    xor ax, ax
    mov cx, 64
    rep stosw

    mov ax, 0x4F15
    mov bx, 0x0001                ; BL=01h 读 EDID，BH=0 段 0
    mov cx, 0                     ; 块号 0
    mov dx, 0                     ; 显示器单元 0
    mov di, EDID_BUF
    int 0x10
    cmp ax, 0x004F
    jne .bad

    ; 头部 8 字节：00 FF FF FF FF FF FF 00
    cmp byte [EDID_BUF + 0], 0x00
    jne .bad
    mov si, EDID_BUF + 1
    mov cx, 6
.magic:
    cmp byte [si], 0xFF
    jne .bad
    inc si
    dec cx
    jnz .magic
    cmp byte [EDID_BUF + 7], 0x00
    jne .bad

    ; 校验和：128 字节按字节累加，低 8 位必须为 0
    mov si, EDID_BUF
    xor bx, bx
    mov cx, 128
.sum:
    mov al, [si]
    add bl, al
    inc si
    dec cx
    jnz .sum
    test bl, bl
    jnz .bad

    ; 首选时序描述符的像素时钟非 0 才代表"这是时序而不是描述符"
    mov ax, [EDID_BUF + 54]
    test ax, ax
    jz .bad

    ; HActive = ((b[58] & 0xF0) << 4) | b[56]
    movzx eax, byte [EDID_BUF + 58]
    and al, 0xF0
    shl ax, 4
    movzx dx, byte [EDID_BUF + 56]
    or ax, dx
    mov [vbe_native_w], ax

    ; VActive = ((b[61] & 0xF0) << 4) | b[59]
    movzx eax, byte [EDID_BUF + 61]
    and al, 0xF0
    shl ax, 4
    movzx dx, byte [EDID_BUF + 59]
    or ax, dx
    mov [vbe_native_h], ax

    ; 合理性下限：低于 320x200 的值一定是解析错位
    cmp word [vbe_native_w], 320
    jb .bad
    cmp word [vbe_native_h], 200
    jb .bad

    pop es
    popa
    clc
    ret
.bad:
    pop es
    popa
    stc
    ret

vbe_native_w:  dw 0
vbe_native_h:  dw 0
vbe_edid_only: db 0
