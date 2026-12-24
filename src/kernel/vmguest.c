/* ============================================================
 * vmguest.c - VMware 客户机集成（backdoor 端口 / vmmouse / 时间同步）
 * ------------------------------------------------------------
 * 规格来源：
 *   - open-vm-tools: lib/include/backdoor_def.h（命令号、magic、端口）
 *   - Linux 主线: drivers/input/mouse/vmmouse.c（ABSPOINTER 寄存器布局、
 *     数据包结构、按钮位、版本串）
 *
 * 三个能力的共同地基是 backdoor 端口：
 *   EAX = 0x564D5868（magic）
 *   EBX = 参数 / 返回值 1
 *   ECX 低 16 位 = 命令号，高 16 位 = 命令的第二参数
 *   EDX = 0x5658（端口，执行 in 时使用；返回后是宿主的第三个返回值）
 *   执行 inl %%dx, %%eax 之后，EAX/EBX/ECX/EDX 都被宿主改写。
 *
 * 不在 VMware 下时（QEMU/KVM TCG），对未映射端口执行 in 读回全 1，
 * 所以 GETVERSION 会拿到 0xFFFFFFFF —— 探测据此如实返回"不在 VMware"，
 * 不会假装成功后再去等一个永远不会来的鼠标数据。
 * ============================================================ */

#include <stdint.h>

#include "vmguest.h"
#include "vmrpci.h"
#include "vmdnd.h"
#include "vbe.h"
#include "mouse.h"
#include "clock.h"
#include "tty.h"

/* ------------------------------------------------------------
 * backdoor 协议常量
 * ------------------------------------------------------------ */

#define VMX_MAGIC            0x564D5868u
#define VMX_PORT             0x5658u

#define VM_CMD_GETVERSION    10u
#define VM_CMD_GETHWVERSION  17u
#define VM_CMD_GETTIMEFULL   46u

/* vmmouse：主命令 */
#define VM_CMD_ABSPOINTER_DATA     39u
#define VM_CMD_ABSPOINTER_STATUS   40u
#define VM_CMD_ABSPOINTER_COMMAND  41u
#define VM_CMD_ABSPOINTER_RESTRICT 86u

/* vmmouse：COMMAND 的子命令（字符常量，宿主机按字节比较） */
#define VMMOUSE_CMD_ENABLE           0x45414552u   /* 'REAE' */
#define VMMOUSE_CMD_DISABLE          0x000000F5u
#define VMMOUSE_CMD_REQUEST_ABSOLUTE 0x53424152u   /* 'RBAS' */

#define VMMOUSE_ERROR        0xFFFF0000u
#define VMMOUSE_VERSION_ID   0x3442554Au   /* 'JB4\0' */
#define VMMOUSE_RELATIVE_PKT 0x00010000u

#define VMMOUSE_LEFT_BUTTON   0x20u
#define VMMOUSE_RIGHT_BUTTON  0x10u
#define VMMOUSE_MIDDLE_BUTTON 0x08u

#define VMMOUSE_RESTRICT_CPL0 0x01u

/* 一帧最多消费的数据包数：宿主机不会无限积压，但消费循环必须有上界，
 * 否则一个异常状态（状态位一直非零）会把整帧卡死在这里。 */
#define VMMOUSE_MAX_PACKETS_PER_POLL 64u

/* 时间同步的合理区间：2020-01-01 .. 2100-01-01。
 * 宿主返回的秒值落在这个区间之外，说明寄存器布局与预期不符或
 * 设备没有应答，宁可不同步也不能把垃圾写进 RTC。 */
#define VM_TIME_MIN_SEC  1577836800ll
#define VM_TIME_MAX_SEC  4102444800ll

/* ------------------------------------------------------------
 * 状态
 * ------------------------------------------------------------ */

static int      g_present;
static uint32_t g_version;
static uint32_t g_hw_version;

static int      g_mouse_ok;
static int      g_mouse_ps2_was_on;
static int      g_have_last;
static int      g_last_px;
static int      g_last_py;
static uint32_t g_mouse_packets;

static uint32_t g_time_syncs;
static uint32_t g_last_ms;
static uint32_t g_raw_ebx;
static uint32_t g_raw_ecx;
static uint32_t g_raw_edx;
static int64_t  g_last_sec;
static char     g_err[64];

extern int  rtc_set_unix(int64_t unix_sec);

static void vmguest_set_err(const char *s) {
    uint32_t i = 0;

    if (!s) {
        g_err[0] = '\0';
        return;
    }
    while (s[i] && i + 1u < (uint32_t)sizeof(g_err)) {
        g_err[i] = s[i];
        i++;
    }
    g_err[i] = '\0';
}

const char *vmguest_last_error(void) {
    return g_err;
}

int vmguest_present(void) {
    return g_present;
}

uint32_t vmguest_version(void) {
    return g_version;
}

uint32_t vmguest_hw_version(void) {
    return g_hw_version;
}

uint32_t vmguest_mouse_packets(void) {
    return g_mouse_packets;
}

uint32_t vmguest_time_syncs(void) {
    return g_time_syncs;
}

int vmguest_mouse_active(void) {
    return g_mouse_ok;
}

/* ------------------------------------------------------------
 * backdoor 调用原语
 * ------------------------------------------------------------ */

typedef struct {
    uint32_t eax;
    uint32_t ebx;
    uint32_t ecx;
    uint32_t edx;
} VmRegs;

/* 执行一条 backdoor 命令。调用前 r->edx 会被改写为端口号；
 * 返回后四个寄存器都是宿主给出的结果。 */
static void vm_backdoor(VmRegs *r) {
    r->edx = VMX_PORT;
    __asm__ volatile (
        "inl %%dx, %%eax"
        : "+a"(r->eax), "+b"(r->ebx), "+c"(r->ecx), "+d"(r->edx)
        :
        : "memory");
}

/* 发一条命令。cmd 走 ECX 低 16 位，ECX 高 16 位与 EBX 是参数。
 *
 * 注意：这里**不能**用"EBX 是否回写 magic"判断命令是否被应答。
 * 那只对 GETVERSION 这类无输出命令成立；GETTIMEFULL 的秒数就放在
 * EBX、ABSPOINTER_DATA 的 y 坐标也放在 EBX，回写 magic 的命令会
 * 把输出覆盖掉。宿主是否应答由调用方按结果合理性/状态位判断。 */
static void vm_cmd(uint32_t cmd, uint32_t in_ebx, uint32_t in_ecx_high,
                   VmRegs *out) {
    VmRegs r;

    r.eax = VMX_MAGIC;
    r.ebx = in_ebx;
    r.ecx = (cmd & 0xFFFFu) | ((in_ecx_high & 0xFFFFu) << 16);
    r.edx = VMX_PORT;

    vm_backdoor(&r);

    if (out) *out = r;
}

/* ------------------------------------------------------------
 * 探测
 * ------------------------------------------------------------ */

int vmguest_probe(void) {
    VmRegs r;

    g_present = 0;
    g_version = 0;
    g_hw_version = 0;

    /* GETVERSION：无输出参数，宿主会把 EBX 回写成 magic；EAX 是 backdoor
     * 协议版本（实测 VMware Workstation 与 QEMU vmport 都回 6），它既不是
     * 产品版本、也不能用来区分虚拟机厂商。
     *
     * 因此这里只判定"backdoor 可用"，具体能力（时间同步 / 绝对指针）
     * 由各自的命令探测决定：QEMU vmport 会应答 GETVERSION 但不实现
     * GETTIMEFULL 与 ABSPOINTER，那两步会各自如实失败，不会被这里
     * 一句"看起来像 VMware"掩盖。 */
    vm_cmd(VM_CMD_GETVERSION, 0, 0, &r);
    if (r.ebx != VMX_MAGIC) {
        vmguest_set_err("backdoor magic not echoed");
        return 0;
    }
    if (r.eax == 0xFFFFFFFFu) {
        vmguest_set_err("backdoor port not mapped (all-ones)");
        return 0;
    }

    g_version = r.eax;
    g_present = 1;

    vm_cmd(VM_CMD_GETHWVERSION, 0, 0, &r);
    g_hw_version = r.eax;
    vmguest_set_err("");
    return 1;
}

/* ------------------------------------------------------------
 * 时间同步
 * ------------------------------------------------------------ */

int vmguest_time_sync(void) {
    VmRegs r;
    int64_t sec = -1;

    if (!g_present) {
        vmguest_set_err("not running under VMware");
        return 0;
    }

    vm_cmd(VM_CMD_GETTIMEFULL, 0, 0, &r);

    g_raw_ebx = r.ebx;
    g_raw_ecx = r.ecx;
    g_raw_edx = r.edx;

    /* GETTIMEFULL 的实测布局（VMware Workstation / hw4）：
     *   EDX = UTC 秒          （实测 0x6B278255 = 2026-12-20）
     *   EBX = 亚秒计数
     *   ECX = 每秒的亚秒单位数（实测 1000000，即微秒）
     *
     * 不同 VMX 版本把"秒"摆在 EBX 或 EDX 的情况都出现过，所以这里按
     * 候选顺序取第一个落在合理区间的值，并把原始寄存器留在诊断里——
     * 布局再变时现场能直接看到原始值，而不是一个悄悄写坏的时间。 */
    if ((int64_t)r.edx >= VM_TIME_MIN_SEC && (int64_t)r.edx < VM_TIME_MAX_SEC) {
        sec = (int64_t)r.edx;
    } else if ((int64_t)r.ebx >= VM_TIME_MIN_SEC &&
               (int64_t)r.ebx < VM_TIME_MAX_SEC) {
        sec = (int64_t)r.ebx;
    } else if ((int64_t)r.ecx >= VM_TIME_MIN_SEC &&
               (int64_t)r.ecx < VM_TIME_MAX_SEC) {
        sec = (int64_t)r.ecx;
    } else if ((int64_t)r.eax >= VM_TIME_MIN_SEC &&
               (int64_t)r.eax < VM_TIME_MAX_SEC) {
        sec = (int64_t)r.eax;
    }

    if (sec <= 0) {
        vmguest_set_err("GETTIMEFULL returned implausible time");
        return 0;
    }

    if (!rtc_set_unix(sec)) {
        vmguest_set_err("RTC write failed");
        return 0;
    }

    g_last_sec = sec;
    g_time_syncs++;
    vmguest_set_err("");
    return 1;
}

void vmguest_time_raw(uint32_t *out_ebx, uint32_t *out_ecx,
                      uint32_t *out_edx, int64_t *out_sec) {
    if (out_ebx) *out_ebx = g_raw_ebx;
    if (out_ecx) *out_ecx = g_raw_ecx;
    if (out_edx) *out_edx = g_raw_edx;
    if (out_sec) *out_sec = g_last_sec;
}

/* ------------------------------------------------------------
 * vmmouse
 * ------------------------------------------------------------ */

void vmguest_mouse_disable(void) {
    VmRegs r;

    if (!g_present || !g_mouse_ok) return;

    (void)vm_cmd(VM_CMD_ABSPOINTER_COMMAND, VMMOUSE_CMD_DISABLE, 0, &r);
    g_mouse_ok = 0;
    g_have_last = 0;

    /* 恢复 PS/2 相对设备：vmmouse 一旦不可用，用户至少还有鼠标。 */
    if (g_mouse_ps2_was_on) {
        (void)ps2_mouse_init();
        g_mouse_ps2_was_on = 0;
    }
}

int vmguest_mouse_enable(void) {
    VmRegs r;
    uint32_t status;

    if (!g_present) {
        vmguest_set_err("not running under VMware");
        return 0;
    }
    if (g_mouse_ok) return 1;

    /* 1. 清空可能残留的旧包，避免把上一轮的数据当成版本号。 */
    for (uint32_t guard = 0; guard < 16u; guard++) {
        vm_cmd(VM_CMD_ABSPOINTER_STATUS, 0, 0, &r);
        if ((r.eax & 0xFFFFu) == 0u) break;
        vm_cmd(VM_CMD_ABSPOINTER_DATA, 4, 0, &r);
    }

    /* 2. 启用设备。 */
    vm_cmd(VM_CMD_ABSPOINTER_COMMAND, VMMOUSE_CMD_ENABLE, 0, &r);

    /* 3. 读状态：低 16 位是队列字节数，为 0 或带 ERROR 位说明设备没应答。 */
    vm_cmd(VM_CMD_ABSPOINTER_STATUS, 0, 0, &r);
    status = r.eax;
    if ((status & VMMOUSE_ERROR) == VMMOUSE_ERROR || (status & 0xFFFFu) == 0u) {
        vmguest_set_err("vmmouse did not report queues after enable");
        return 0;
    }

    /* 4. 读版本串：不对就说明这不是 vmmouse 设备（或已被别的驱动占用）。 */
    vm_cmd(VM_CMD_ABSPOINTER_DATA, 1, 0, &r);
    if (r.eax != VMMOUSE_VERSION_ID) {
        vm_cmd(VM_CMD_ABSPOINTER_COMMAND, VMMOUSE_CMD_DISABLE, 0, &r);
        vmguest_set_err("vmmouse version mismatch");
        return 0;
    }

    /* 5. 限制端口访问到 CPL0；失败不致命（老版本 VMX 没有这个命令）。 */
    vm_cmd(VM_CMD_ABSPOINTER_RESTRICT, VMMOUSE_RESTRICT_CPL0, 0, &r);

    /* 6. 请求绝对模式：宿主此后上报的坐标是屏幕绝对值。 */
    vm_cmd(VM_CMD_ABSPOINTER_COMMAND, VMMOUSE_CMD_REQUEST_ABSOLUTE, 0, &r);

    /* 7. 停用 PS/2 相对设备：两路同时上报会让指针速度翻倍。 */
    ps2_mouse_disable();
    g_mouse_ps2_was_on = 1;
    g_mouse_ok = 1;
    g_have_last = 0;
    g_mouse_packets = 0;
    vmguest_set_err("");
    return 1;
}

/* 把一个绝对包转换成统一鼠标事件。
 * 坐标是 0..0xFFFF 的屏幕归一化值，按当前 VBE 模式缩放到像素。 */
static void vmguest_emit_absolute(uint32_t x, uint32_t y,
                                  uint32_t z, uint32_t flags) {
    int w = (int)vbe_current.width;
    int h = (int)vbe_current.height;
    int px;
    int py;
    int dx;
    int dy;
    int wheel;
    uint8_t buttons = 0;

    if (w <= 0 || h <= 0) return;

    px = (int)(((uint64_t)(x & 0xFFFFu) * (uint64_t)w) / 65535ull);
    py = (int)(((uint64_t)(y & 0xFFFFu) * (uint64_t)h) / 65535ull);
    if (px < 0) px = 0;
    if (py < 0) py = 0;
    if (px > w - 1) px = w - 1;
    if (py > h - 1) py = h - 1;

    if (!g_have_last) {
        /* 首个包只建立基准：否则会从 (0,0) 到目标点甩出一大段位移，
         * 桌面会看到光标"从左上角飞过来"。 */
        g_last_px = px;
        g_last_py = py;
        g_have_last = 1;
        dx = 0;
        dy = 0;
    } else {
        dx = px - g_last_px;
        dy = py - g_last_py;
        g_last_px = px;
        g_last_py = py;
    }

    if (flags & VMMOUSE_LEFT_BUTTON)   buttons |= 1u;
    if (flags & VMMOUSE_RIGHT_BUTTON)  buttons |= 2u;
    if (flags & VMMOUSE_MIDDLE_BUTTON) buttons |= 4u;

    /* 滚轮：vmmouse 的 z 是有符号字节，正负方向与系统约定相反。 */
    wheel = -(int)(int8_t)(uint8_t)(z & 0xFFu);

    if (dx == 0 && dy == 0 && wheel == 0 && buttons == 0) {
        /* 完全无变化的包不投递：宿主会周期性重复发送同一位置。 */
        return;
    }
    ps2_mouse_post_event(dx, dy, wheel, buttons);
}

void vmguest_mouse_poll(void) {
    if (!g_present || !g_mouse_ok) return;

    for (uint32_t i = 0; i < VMMOUSE_MAX_PACKETS_PER_POLL; i++) {
        VmRegs r;
        uint32_t status;
        uint32_t qlen;

        vm_cmd(VM_CMD_ABSPOINTER_STATUS, 0, 0, &r);
        status = r.eax;
        if ((status & VMMOUSE_ERROR) == VMMOUSE_ERROR) {
            /* 设备报错：关掉绝对模式并把 PS/2 还回去，保证用户还有鼠标。 */
            vmguest_set_err("vmmouse reported error");
            vmguest_mouse_disable();
            return;
        }

        qlen = status & 0xFFFFu;
        if (qlen == 0u) return;
        if ((qlen & 3u) != 0u) {
            /* 长度不是 4 的倍数说明队列错位，只能丢弃并重新对齐。 */
            vmguest_set_err("vmmouse queue misaligned");
            return;
        }

        /* size = 4：一次取一个完整包（x, y, z, flags）。 */
        vm_cmd(VM_CMD_ABSPOINTER_DATA, 4, 0, &r);

        g_mouse_packets++;

        if (r.edx & VMMOUSE_RELATIVE_PKT) {
            /* 相对包：x 是 dx、y 是 dy（y 轴方向相反）。 */
            ps2_mouse_post_event((int)(int32_t)r.eax,
                                 -(int)(int32_t)r.ebx,
                                 -(int)(int8_t)(uint8_t)(r.ecx & 0xFFu),
                                 0);
        } else {
            vmguest_emit_absolute(r.eax, r.ebx, r.ecx, r.edx);
        }
    }
}

/* ------------------------------------------------------------
 * 周期任务与初始化
 * ------------------------------------------------------------ */

void vmguest_poll(void) {
    static uint32_t last_ms;
    static int started;
    uint32_t now;

    if (!g_present) return;

    /* 空闲轮询会被登录界面与终端读行以很高频率调用（每轮几万次空转），
     * 这里节流到 5ms：既保证宿主事件在 200Hz 内被取走，也不会让
     * backdoor 的 inl 把 CPU 占满。 */
    now = clock_ms();
    if (started && (uint32_t)(now - last_ms) < 5u) return;
    last_ms = now;
    started = 1;

    /* 宿主主动下发的命令（拖拽/剪贴板事件）必须及时收走：通道里积压
     * 会让宿主认为 guest 不响应，进而停掉整条 DnD 通道。 */
    vmrpci_poll();
    vmdnd_poll();
}

void vmguest_tick(void) {
    uint32_t now;

    if (!g_present) return;

    vmguest_poll();

    now = clock_ms();
    /* 首次（g_last_ms == 0）也走一次，保证启动后很快完成第一次校时。 */
    if (g_last_ms != 0u && (uint32_t)(now - g_last_ms) < 1000u) return;
    g_last_ms = now ? now : 1u;

    (void)vmguest_time_sync();
}

int vmguest_init(void) {
    if (!vmguest_probe()) {
        printk("[VMG] no VMware backdoor: %s\n", vmguest_last_error());
        return 0;
    }

    printk("[VMG] VMware backdoor v%u.%u hw%u\n",
           (unsigned)((g_version >> 16) & 0xFFFFu),
           (unsigned)(g_version & 0xFFFFu),
           (unsigned)g_hw_version);

    if (vmguest_time_sync()) {
        printk("[VMG] host time synced to RTC (unix %u)\n",
               (unsigned)(uint32_t)g_last_sec);
    } else {
        printk("[VMG] time sync failed: %s (ebx=%x ecx=%x edx=%x)\n",
               vmguest_last_error(), (unsigned)g_raw_ebx,
               (unsigned)g_raw_ecx, (unsigned)g_raw_edx);
    }

    if (vmguest_mouse_enable()) {
        printk("[VMG] vmmouse absolute pointer enabled\n");
    } else {
        printk("[VMG] vmmouse not available: %s (PS/2 kept)\n",
               vmguest_last_error());
    }

    /* RPCI 通道是拖拽/剪贴板的通路（DnDCP 走 GuestRpc，不走 vsock），
     * 打不开也不影响前三项能力，只是 DnD 用不了。 */
    if (vmrpci_init()) {
        /* 通道通了才谈协议：版本协商失败（例如宿主只给 V3）时
         * vmdnd_init 会如实返回 0，剪贴板就此关闭，不影响其它能力。 */
        if (!vmdnd_init()) {
            printk("[DND] clipboard sync unavailable: %s\n",
                   vmdnd_last_error());
        }
    }
    return 1;
}
