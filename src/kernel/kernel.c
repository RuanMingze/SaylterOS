/* ============================================================
 * kernel.c - SaylterOS C Kernel Main
 * ============================================================ */

#include <stdint.h>
#include <stddef.h>
#include "tty.h"
#include "shell.h"
#include "io.h"
#include "acpi.h"
#include "acpica_glue.h"
#include "vbe.h"
#include "ui.h"
#include "gpu.h"
#include "sgds.h"
#include "vmguest.h"
#include "vmci.h"
#include "clipboard.h"
#include "blk.h"
#include "smp.h"
#include "debug.h"
#include "boot_screen.h"
#include "boot_state.h"
#include "clock.h"
#include "sched.h"

/* 串口原语定义在 shell.c；启动失败提示必须在图形画面之外也留证据。 */
extern void kserial_puts(const char *s);

/* linker.ld 定义的 BSS 边界 */
extern char _bss_start[];
extern char _bss_end[];

static void kernel_delay(uint32_t count) {
    while (count--) __asm__ volatile ("nop");
}

/* PC 蜂鸣器在不少主板上不存在（无蜂鸣器/无源），这里不再依赖声音。
 * 启动画面统一为"上方 Logo + 下方旋转圆点"，与 GUI 开机画面同一套视觉。 */

/* ACPI 最小支持（S5 / 电源键）与 AML 解释器初始化。
 * 日志只走串口；此时屏幕输出已静音，启动画面保持干净。 */
static void kernel_boot_acpi(void) {
    (void)acpi_init();
    (void)acpica_init();
}

/* 整数平方根：用于画实心圆/圆环，避免浮点（构建禁用 SSE）。 */
static int kernel_isqrt(int v) {
    int r = 0;
    while ((r + 1) * (r + 1) <= v) r++;
    return r;
}

static void kernel_fill_circle(int cx, int cy, int r, uint32_t color) {
    for (int dy = -r; dy <= r; dy++) {
        int half = kernel_isqrt(r * r - dy * dy);
        if (half <= 0) continue;
        vbe_fill_rect((uint16_t)(cx - half), (uint16_t)(cy + dy),
                      (uint16_t)(half * 2), 1, color);
    }
}

/* 一帧：黑底 + 居中旋转圆点 + 阶段文字 + 进度条。
 * 供各个启动阶段复用，避免早期画面停在最后一帧后长时间不再更新。 */
void boot_screen_stage(const char *label, int percent) {
    int w = (int)vbe_current.width;
    int h = (int)vbe_current.height;
    if (!vbe_is_enabled() || w <= 0 || h <= 0) return;

    if (percent < 0) percent = 0;
    if (percent > 100) percent = 100;

    vbe_fill_rect(0, 0, (uint16_t)w, (uint16_t)h, 0x000000);

    static const int dx[8] = { 100, 71, 0, -71, -100, -71, 0, 71 };
    static const int dy[8] = { 0, 71, 100, 71, 0, -71, -100, -71 };
    static int spin = 0;
    int scx = w / 2;
    int scy = h / 2 - 90;
    for (int i = 7; i >= 0; i--) {
        int phase = (spin - i) & 7;
        if (phase < 0) phase += 8;
        int level = 245 - phase * 26;
        if (level < 40) level = 40;
        uint32_t color = ((uint32_t)level << 16) |
                         ((uint32_t)level << 8) | (uint32_t)level;
        kernel_fill_circle(scx + dx[i] * 46 / 100,
                           scy + dy[i] * 46 / 100, 5, color);
    }
    spin++;

    if (label) {
        int tw = ui_text_width(label);
        ui_text_transparent(scx - tw / 2, h / 2 - 10, label, 0xB8B8B8);
    }

    int bw = 520;
    if (bw > w - 80) bw = w - 80;
    if (bw < 120) bw = 120;
    int bx = scx - bw / 2;
    int by = h / 2 + 60;
    int bh = 18;

    ui_round_fill((ui_rect){ bx, by, bw, bh }, 9, 0x242424);
    int fill = bw * percent / 100;
    if (fill > 0) {
        ui_round_fill((ui_rect){ bx, by, fill, bh }, 9, 0xE4572E);
        if (fill > 8) {
            ui_round_fill((ui_rect){ bx + 3, by + 3, fill - 6, bh / 2 },
                          4, 0xF06A43);
        }
    }

    char pct[8];
    int p = 0;
    if (percent >= 100) {
        pct[p++] = '1';
        pct[p++] = '0';
        pct[p++] = '0';
    } else {
        if (percent >= 10) pct[p++] = (char)('0' + percent / 10);
        pct[p++] = (char)('0' + percent % 10);
    }
    pct[p++] = '%';
    pct[p] = '\0';
    int pw = ui_text_width(pct);
    ui_text_transparent(scx - pw / 2, by + 34, pct, 0xE6E6E6);

    ui_swap();

    /* 疯狂模式：每帧把 LFB 与 backbuffer 缩略图裸写到启动盘。
     * 未开启 SAYLTER_CRAZY 时这里是空内联，无额外开销。 */
    debug_crazy_tick();
}

/* 把 0..255 的十进制写进缓冲区（无前导零），返回写入长度。
 * 内核没有 snprintf，启动提示只有这一处需要拼数字，手写更省事。 */
static int kernel_fmt_u8(char *out, unsigned int v) {
    int n = 0;
    if (v >= 100) {
        out[n++] = (char)('0' + (v / 100) % 10);
        out[n++] = (char)('0' + (v / 10) % 10);
        out[n++] = (char)('0' + (v % 10));
    } else if (v >= 10) {
        out[n++] = (char)('0' + (v / 10) % 10);
        out[n++] = (char)('0' + (v % 10));
    } else {
        out[n++] = (char)('0' + (v % 10));
    }
    return n;
}

/* 启动失败提示：需求要求"进入恢复环境之前，早期加载条必须明确提示
 * 当前累计几次、这次是第几次、下一步会发生什么"。
 * 在 VBE 启动画面上画一帧完整文案并停留，同时写串口：真机没串口时
 * 看屏幕，无人值守时看串口，两条证据链都留。
 * 状态块由 pm.asm 在进入内核之前就写好，本函数只负责展示，不改变
 * 任何计数（hint_shown 由引导器在判定"本次进恢复环境"时置位）。 */
static void kernel_boot_notice(void) {
    struct BootStateInfo st;
    boot_state_info(&st);
    if (!st.valid || st.fail_count == 0) return;

    char line[72];
    int n = 0;
    const char *head = "Boot failure ";
    while (*head) line[n++] = *head++;
    n += kernel_fmt_u8(line + n, (unsigned int)st.fail_count);
    line[n++] = '/';
    line[n++] = '3';

    const char *tail = st.recovery_requested
        ? " - entering recovery environment"
        : " - recovery environment next boot";
    for (const char *p = tail; *p; p++) line[n++] = *p;
    line[n] = '\0';

    if (vbe_is_enabled()) {
        boot_screen_stage(line, 55);
        kernel_delay(8000000);
    } else {
        /* 80x25 文本回退：既然没有图形画面，就直接打到终端上，
         * 不能让提示只存在于串口里。 */
        printk("[BOOT] %s\n", line);
    }

    kserial_puts("[BOOT] ");
    kserial_puts(line);
    kserial_puts("\r\n");
}

/* 启动画面 + 在动画期间完成 ACPI/AML 初始化。 */
static void kernel_splash_run(void) {
    if (!vbe_is_enabled()) return;
    for (int i = 0; i < 24; i++) {
        int pct = 6 + i * 16 / 23;
        boot_screen_stage("Initializing hardware", pct);
        if (i == 4) kernel_boot_acpi();
        kernel_delay(1500000);
    }
}

/* 在 asm _start 之前调用，清 BSS — 按指针宽度快速清零
 * 0xA00000 由 linker.ld 的 ALIGN 保证 8 字节对齐；尾部不足一个字的
 * 部分再逐字节补齐，避免越界写入 _bss_end 之后的物理内存。 */
void _bss_init(void) {
    uintptr_t start = (uintptr_t)_bss_start;
    uintptr_t end = (uintptr_t)_bss_end;
    uint8_t *byte = (uint8_t *)start;

    while ((uintptr_t)byte < end && (((uintptr_t)byte) & (uintptr_t)7u)) {
        *byte++ = 0;
    }

    uint64_t *word = (uint64_t *)byte;
    while ((uintptr_t)word + (uintptr_t)8u <= end) {
        *word++ = 0;
    }

    byte = (uint8_t *)word;
    while ((uintptr_t)byte < end) {
        *byte++ = 0;
    }
}

void kernel_main(void) {
    /* 调度回调槽必须先清空：UEFI 引导时 pm.asm 没有运行过，
     * 低地址槽里是固件残留，IRQ0 万一提前到来会 call 到随机地址。 */
    sched_early_init();

    /* --- 初始化 COM1 串口（QEMU serial log） --- */
    outb(0x3F8 + 3, 0x80);   /* DLAB on */
    outb(0x3F8 + 0, 115200 / 9600);    /* 9600 baud low */
    outb(0x3F8 + 1, 0);                /* 9600 baud high */
    outb(0x3F8 + 3, 0x03);   /* DLAB off, 8N1 */
    outb(0x3F8 + 1, 0x00);   /* interrupts off */

    /* 校准 TSC 必须在 PIT 被重编程为 1 kHz 之前完成：
     * 此时通道 0 还是 BIOS 留下的 65536 分频（约 55 ms 一圈），
     * 校准循环有最宽裕的采样窗口。之后所有计时都只依赖 TSC。 */
    clock_init();

    /* 启动图形栈：VBE → GPU → 文本控制台。
     * 屏幕输出随后静音，内核日志只走串口，屏幕上只保留图形启动画面。 */
    vbe_init();
    gpu_init();
    tty_init();
    tty_set_screen_output(0);
    boot_screen_stage("Starting SaylterOS", 4);

    /* 调试模式：在正常内核启动之前运行早期控制台。
     * 此时 SlyzFS 尚未挂载；用户输入 next 后才继续下面的启动流程。 */
    debug_early_console();

    /* --- 早期启动画面：黑底 + 居中旋转进度 ---
     * 取代 boot/stage2/pm 的 VGA 文字与内核日志；不渲染 Logo。
     * ACPI/AML 初始化在动画期间完成，之后由 shell_main 恢复
     * 经典 ASCII banner + 启动信息 + 登录。 */
    kernel_splash_run();

    /* --- 多核 ---
     * 解析 MADT -> 初始化 BSP LAPIC -> INIT-SIPI-SIPI 拉起所有 AP。
     * 单个 AP 的启动超时是 400ms，最坏情况下这里会短暂停顿。 */
    int cpus;
    if (*(volatile uint32_t *)(uintptr_t)0x7DBC) {
        /* UEFI 引导：AP trampoline 依赖 pm.asm 的实模式入口，UEFI 下
         * 没有这套环境，强制单核以保证稳定。 */
        printk("[KERNEL] UEFI boot: SMP disabled\n");
        cpus = 1;
    } else {
        cpus = smp_init();
    }
    if (cpus > 1) {
        printk("[KERNEL] SMP: %d CPUs online, local APIC at 0x%x\n",
               cpus, smp_lapic_base());
    } else {
        printk("[KERNEL] SMP: single-core mode (no MADT or one CPU)\n");
    }
    boot_screen_stage("Starting processors", 30);

    if (vbe_is_enabled()) {
        printk("[KERNEL] VBE %ux%u %ubpp @ phys 0x%x\n",
               vbe_current.width, vbe_current.height, vbe_current.bpp,
               vbe_current.framebuffer);
        printk("[KERNEL] VBE mode=0x%x status=0x%x edid=%d native=%ux%u\n",
               vbe_current.mode_number, vbe_current.vbe_status,
               (int)vbe_current.edid_ok,
               vbe_current.edid_w, vbe_current.edid_h);
        printk("[KERNEL] Terminal %ux%u chars (16x32 ROM font, %u KB framebuffer)\n",
               tty_get_cols(), tty_get_rows(),
               (unsigned int)(((uint32_t)vbe_current.pitch * vbe_current.height) / 1024u));
    } else {
        /* 失败路径也要说清楚"卡在 BIOS 的哪一步"：4F00 返回码、
         * 候选模式号、EDID 是否读到，全部来自 pm.asm 写在 0x7DF0 的字段。
         * 没有这行，真机黑屏时只能靠猜。 */
        printk("[KERNEL] VBE unavailable - 80x25 text mode fallback "
               "(status=0x%x mode=0x%x edid=%d)\n",
               vbe_current.vbe_status, vbe_current.mode_number,
               (int)vbe_current.edid_ok);
    }

    /* --- ACPI 与 AML 解释器已在启动画面播放期间初始化完成 --- */

    /* --- GPU 2D 后端：GGTT / ring / 自测 ---
     * 放在这里是因为它要用 kmalloc（堆已在 ACPI 初始化时建立）和
     * printk（tty 已就绪）。硬件不存在或自测失败时 gpu_start 直接
     * 返回 0，图形栈继续走原来的 CPU 路径。 */
    gpu_start();
    /* 扫描输出由 GPU 接管后，终端与界面的字形合成都通过 GPU 上屏，
     * 抗锯齿（平滑）字体不再额外消耗 CPU 逐像素混合，默认打开。
     * 没有 GPU 扫描输出时保持点阵字体：CPU 直写 LFB 的路径下平滑
     * 字形要回读背景做混合，反而更慢。用户仍可用 ttyfont 命令覆盖。 */
    if (gpu_scanout_active()) {
        vbe_set_smooth_text(1);
    }
    /* 诊断：确认后端选择、扫描输出接管与字体模式。这行只走串口，
     * 屏幕上不显示，便于无人值守启动时远程核对。 */
    printk("[GPU] scanout=%d smooth=%d\n",
           (int)gpu_scanout_active(), vbe_smooth_text());
    /* SGDS 的启动公告必须排在 gpu_start() 之后：在它之前后端还没自测，
     * 状态机只会读出 disabled，那是假象。这行只走串口。 */
    sgds_core_init();

    /* --- VMware 客户机集成：backdoor 探测 + vmmouse + 宿主时间同步 ---
     * 必须排在 vbe_init 之后：vmmouse 的绝对坐标要按当前模式缩放；
     * 排在这里也让鼠标在第一次进入 GUI/TTY 前就已在绝对模式下。
     * 剪贴板要先于它初始化：vmdnd 的握手完成时可能立刻收到宿主的
     * 剪贴板推送，没有缓冲就会丢第一条。 */
    clipboard_init();
    vmguest_init();

    /* --- VMCI 设备：vsock 的物理地基 ---
     * 宿主投递拖拽/剪贴板事件走 vsock（guest 侧监听 975/976），
     * 而 vsock 建立在 VMCI 之上。设备不存在时如实报告，不影响其它能力。 */
    if (vmci_init()) {
        printk("[VMCI] device ready: context 0x%x caps 0x%x\n",
               (unsigned)vmci_context_id(), (unsigned)vmci_caps());
    } else {
        printk("[VMCI] unavailable: %s\n", vmci_last_error());
    }

    boot_screen_stage("Initializing graphics", 40);

    /* --- 块设备后端：USB xHCI MSC 优先，失败回退 ATA PIO ---
     * 必须在 shell_main 之前完成：SlyzFS、auth、swap 都会在 shell
     * 初始化阶段访问磁盘。 */
    blk_init();
    debug_storage_ready();
    printk("[KERNEL] block device: %s\n", blk_backend());
    /* 后端选择的直接证据：哪个控制器上真有设备（位图），以及选中的
     * 那块盘上有没有本系统的模块签名。第二项为 0 就意味着 SlyzFS
     * 一定会挂载失败——这不是文件系统的错，是选错了盘。
     * 只打印，不写盘：裸日志仅在 -Debug / -Crazy 构建里开启。 */
    printk("[KERNEL] block probe mask=0x%x bootsig=%d boot_stage=%u\n",
           (unsigned)blk_probe_mask(), blk_boot_sig_ok(),
           (unsigned)*BOOT_STAGE_PTR);
    boot_screen_stage("Detecting storage", 55);

    /* ---- 启动状态块（裸扇区 LBA17） ----
     * 必须排在 blk_init 之后：读状态块要用块设备，而这一步不需要
     * 文件系统。加载成功后立刻推进到"存储就绪"阶段并显示失败提示，
     * 提示如果不是 0/3 就说明前几次启动在登录之前断掉了。 */
    boot_state_load();
    boot_state_set_stage(BOOT_STAGE_STORAGE);
    kernel_boot_notice();

    shell_main();

    /* shell_main 不应返回 */
    while (1) __asm__ volatile ("cli; hlt");
}
