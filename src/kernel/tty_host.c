/* ============================================================
 * tty_host.c - TTY Shell 宿主能力（console / diag / sys / net）
 * ------------------------------------------------------------
 * 133–140 只提供"屏幕 + 按键 + 命令透传"，那是给演示程序用的。
 * 一个真正的 Shell 还需要三样东西：
 *
 *   1. 自己读一整行（不依赖内核 shell 的 readline），否则提示符、
 *      历史、补全都被内核决定，Shell 就只是内核命令表的皮肤；
 *   2. 把诊断数据取回来自己排版（ps / mem / svc / gpu / net / df），
 *      否则每条命令都要在内核里再写一遍格式化代码；
 *   3. 对电源、注册表、裸扇区这类"只能在内核做"的动作发起受控请求。
 *
 * 本文件就是这三样东西的宿主实现。划分原则：
 *   - console.*  只搬运字节，不理解命令语义；
 *   - diag.*     只读快照，字段号固定，排版完全由 Slyz3 决定；
 *   - sys.*      内核态动作，带权限与范围校验；
 *   - net.*      网络请求-回调，脚本拿结果，不拿 socket。
 *
 * 所有调用号定义在 src/include/slyz.h 的 141–160 段。
 * ============================================================ */

#include <stdint.h>

#include "slyz3.h"
#include "slyz.h"
#include "tty_host.h"
#include "tty.h"
#include "keyboard.h"
#include "task.h"
#include "mem.h"
#include "sched.h"
#include "net.h"
#include "smp.h"
#include "gpu.h"
#include "blk.h"
#include "process.h"
#include "shell.h"
#include "sysreg.h"
#include "auth.h"
#include "acpi.h"
#include "acpica_glue.h"
#include "reboot.h"
#include "vfs.h"
#include "sgds.h"
#include "slyzfs_part.h"

/* 单行输入上限：Shell 用它拼路径与参数，512 足够覆盖最长的
 * "run C:\system\apps\xxx.slyz" 加上用户误敲的余量。 */
#define TH_LINE_MAX   512

/* 单次裸扇区请求的上限：64 扇区 = 32KB。
 * sys.sector 是特权口子，允许脚本一次刷掉整块盘就等于把 TTY
 * 变成裸盘写工具，因此限制单次范围，长任务由脚本循环发起。 */
#define TH_SECTOR_MAX 64

/* SlyzFS 卷使用量（实现在 slyzfs2_bridge.c，shell 的 df 也用它）。
 * 返回 1 表示卷已挂载并取到数据。 */
extern int slyzfs_usage(uint32_t *total_clusters, uint32_t *used_clusters,
                        uint32_t *cluster_bytes);

/* ============================================================
 * 参数取值
 * ============================================================ */

static int64_t th_arg_int(struct SlyzVal *args, uint16_t argc, int i) {
    if (!args || i < 0 || i >= (int)argc) return 0;
    return slyz_val_int(&args[i]);
}

static const char *th_arg_str(struct SlyzVal *args, uint16_t argc, int i,
                              int *len_out) {
    if (len_out) *len_out = 0;
    if (!args || i < 0 || i >= (int)argc) return 0;
    return slyz_val_str(&args[i], len_out);
}

static int th_strlen(const char *s) {
    int n = 0;
    while (s && s[n]) n++;
    return n;
}

/* 当前会话 uid。登录前没有用户时按 0（安装/救援路径）处理，
 * 与内核 Shell 的默认权限保持一致。 */
int ttyhost_uid(void) {
    const struct AuthUser *u = auth_current();
    return u ? (int)u->uid : 0;
}

static int th_is_root(void) {
    return ttyhost_uid() == 0;
}

/* ============================================================
 * 行输入
 * ------------------------------------------------------------
 * 带回显、退格与 Ctrl+C。方向键与历史由 Shell 自己在按键层做
 * （它有 tty.key_wait，能区分方向键与普通字符）；这里只保证
 * 非交互脚本（fault 实验室、批处理）能"问一句、读一行"。
 *
 * 等待必须真正让出 CPU：kb_read_char 依赖键盘 IRQ 填充缓冲，
 * 忙等会把整核烧掉，反而更容易丢键。
 * ============================================================ */

int ttyhost_read_line(const char *prompt, char *out, int cap, int *ctrl_c) {
    int len = 0;

    if (ctrl_c) *ctrl_c = 0;
    if (!out || cap <= 0) return 0;
    out[0] = '\0';
    if (prompt && *prompt) printk("%s", prompt);

    /* 任务第一次恢复时 IF=0，键盘 IRQ 不会进入；让出一次等 sti。 */
    task_yield();

    for (;;) {
        char c = kb_read_char();

        if (c == 0) {
            tty_tick();
            sched_block(SCHED_WAIT_EVENT, 1u);
            continue;
        }

        if (c == '\r' || c == '\n') {
            printk("\n");
            break;
        }

        if (c == 3) {
            printk("^C\n");
            len = 0;
            if (ctrl_c) *ctrl_c = 1;
            break;
        }

        if (c == '\b' || c == 127) {
            if (len > 0) {
                len--;
                printk("\b \b");
            }
            continue;
        }

        /* 方向键/功能键（0xF0–0xF7）在整行读取里没有意义：
         * 既没有行内光标也没有历史栈，直接丢弃比插入乱码好。 */
        if ((unsigned char)c >= 0xF0) continue;

        if ((unsigned char)c >= 32 && (unsigned char)c < 127 && len < cap - 1) {
            out[len++] = c;
            printk("%c", c);
        }
    }

    out[len] = '\0';
    return len;
}

/* ============================================================
 * console.*
 * ============================================================ */

/* console.write(text[, mode])
 * mode = 0（默认）同时写屏幕与串口，用于正常输出；
 * mode = 1 只写屏幕，用于行编辑重绘——重绘不是"程序输出了什么"，
 * 而是"把屏幕刷成新样子"。若也镜像到串口，每按一个键都会往
 * 串口日志里灌一整行重复内容，远端看日志的人根本无法阅读。 */
static int th_console_write(struct Slyz3Vm *vm, struct SlyzVal *args,
                            uint16_t argc, struct SlyzVal *ret) {
    int len = 0;
    const char *text = th_arg_str(args, argc, 0, &len);
    int mode = (argc >= 2) ? (int)th_arg_int(args, argc, 1) : 0;
    (void)vm;

    if (!text) {
        slyz_ret_int(ret, 0);
        return 1;
    }

    if (mode == 1) {
        for (int i = 0; i < len; i++) tty_putchar_vga(text[i]);
    } else {
        for (int i = 0; i < len; i++) printk("%c", text[i]);
    }
    slyz_ret_int(ret, (int64_t)len);
    return 1;
}

static int th_console_read(struct Slyz3Vm *vm, struct SlyzVal *args,
                           uint16_t argc, struct SlyzVal *ret) {
    int cap = (int)th_arg_int(args, argc, 0);
    char line[TH_LINE_MAX];
    int ctrl_c = 0;

    if (cap <= 0 || cap > TH_LINE_MAX) cap = TH_LINE_MAX;
    ttyhost_read_line(0, line, cap, &ctrl_c);

    /* Ctrl+C 与"空行"必须区分：前者应当重新出提示符，后者是一次
     * 合法输入（例如用户只按了回车）。用 nil 表示中断。 */
    if (ctrl_c) {
        slyz_ret_nil(ret);
        return 1;
    }
    if (!slyz3_ret_str(vm, ret, line, th_strlen(line))) return -1;
    return 1;
}

/* 整行重绘（console.redraw）。
 * 与内核 readline 的 redraw_line 完全同一套策略：一次 tty_begin_batch,
 * 擦掉旧内容、写新内容、把光标放回插入点，最后一次帧缓冲回写。
 * 逐字符书写会让 40+ 字符的行重绘慢到丢键，因此这条路径不可省。 */
static int th_console_redraw(struct SlyzVal *args, uint16_t argc,
                             struct SlyzVal *ret) {
    int len = 0;
    const char *text = th_arg_str(args, argc, 0, &len);
    int pos = (int)th_arg_int(args, argc, 1);
    int plen = (int)th_arg_int(args, argc, 2);
    int row = (int)th_arg_int(args, argc, 3);
    int prev = (int)th_arg_int(args, argc, 4);
    int cols = (int)tty_get_cols();

    if (!text) {
        slyz_ret_int(ret, -1);
        return 1;
    }
    if (plen < 0) plen = 0;
    if (plen > cols - 2) plen = cols - 2;
    if (row < 0) row = (int)tty_get_cursor_y();

    int avail = cols - plen - 1;
    if (avail < 1) avail = 1;

    int width = (len > prev) ? len : prev;
    if (width > avail) width = avail;

    int shown = (len < avail) ? len : avail;
    if (pos < 0) pos = 0;
    if (pos > shown) pos = shown;

    tty_begin_batch();
    tty_set_cursor((uint16_t)plen, (uint16_t)row);
    for (int i = 0; i <= width; i++) tty_putchar_vga(' ');
    tty_set_cursor((uint16_t)plen, (uint16_t)row);
    for (int i = 0; i < shown; i++) tty_putchar_vga(text[i]);
    tty_set_cursor((uint16_t)(plen + pos), (uint16_t)row);
    tty_end_batch();

    slyz_ret_int(ret, 0);
    return 1;
}

static int th_console_size(struct Slyz3Vm *vm, struct SlyzVal *ret) {    if (!slyz3_ret_arr(vm, ret, 2)) return -1;

    struct SlyzVal v;
    v.type = SLYZ_T_INT;
    v.aux = 0;
    v.u.i = (int64_t)tty_get_cols();
    slyz3_arr_set(vm, ret, 0, v);
    v.u.i = (int64_t)tty_get_rows();
    slyz3_arr_set(vm, ret, 1, v);
    return 1;
}

static int th_console_history(struct Slyz3Vm *vm, struct SlyzVal *args,
                              uint16_t argc, struct SlyzVal *ret) {
    int index = (int)th_arg_int(args, argc, 0);
    const char *text = shell_history_text(index);

    if (!text) {
        slyz_ret_nil(ret);
        return 1;
    }
    if (!slyz3_ret_str(vm, ret, text, th_strlen(text))) return -1;
    return 1;
}

/* ============================================================
 * diag.* - 只读快照
 * ============================================================ */

/* 进程/任务字段。index 是任务槽号（0..TASK_MAX-1），不是 PID；
 * Shell 的 ps 先按槽号扫描、遇到空槽看 STATE 字段判断。 */
static int th_diag_proc(struct SlyzVal *args, uint16_t argc, struct SlyzVal *ret) {
    int index = (int)th_arg_int(args, argc, 0);
    int field = (int)th_arg_int(args, argc, 1);
    struct Task *t = (index >= 0 && index < TASK_MAX) ? task_by_id(index) : 0;

    if (!t) {
        slyz_ret_int(ret, -1);
        return 1;
    }

    int64_t v = -1;
    switch (field) {
        case SLE_PROC_ID:      v = t->id; break;
        case SLE_PROC_STATE:   v = t->state; break;
        case SLE_PROC_STEPS:   v = (int64_t)t->steps; break;
        case SLE_PROC_QUOTA:   v = (int64_t)t->quota; break;
        case SLE_PROC_USED:    v = (int64_t)t->used; break;
        case SLE_PROC_EXIT:    v = t->exit_code; break;
        case SLE_PROC_PRIO:    v = t->prio; break;
        case SLE_PROC_MEM:     v = (int64_t)t->used; break;
        case SLE_PROC_PEAK:    v = (int64_t)t->peak; break;
        case SLE_PROC_ALLOCS:  v = (int64_t)t->allocs; break;
        case SLE_PROC_PREEMPT: v = (int64_t)t->preempt_count; break;
        case SLE_PROC_WAIT:    v = (int64_t)t->wait_reason; break;
        case SLE_PROC_DISK:    v = (int64_t)t->disk_written; break;
        case SLE_PROC_FAULTS:  v = (int64_t)t->faults; break;
        case SLE_PROC_SLICE:   v = (int64_t)t->slice_left; break;
        default: break;
    }

    slyz_ret_int(ret, v);
    return 1;
}

static int th_diag_mem(struct SlyzVal *args, uint16_t argc, struct SlyzVal *ret) {
    int key = (int)th_arg_int(args, argc, 0);
    uint32_t total = 0, used = 0, peak = 0;
    uint32_t allocs = 0, frees = 0, failed = 0;

    mem_stats(&total, &used, &peak, &allocs, &frees, &failed);

    int64_t v = -1;
    switch (key) {
        case SLE_DIAG_MEM_TOTAL:     v = (int64_t)total; break;
        case SLE_DIAG_MEM_USED:      v = (int64_t)used; break;
        case SLE_DIAG_MEM_PEAK:      v = (int64_t)peak; break;
        case SLE_DIAG_MEM_FREE:      v = (int64_t)mem_free_bytes(); break;
        case SLE_DIAG_MEM_ALLOCS:    v = (int64_t)allocs; break;
        case SLE_DIAG_MEM_FREES:     v = (int64_t)frees; break;
        case SLE_DIAG_MEM_FAILED:    v = (int64_t)failed; break;
        case SLE_DIAG_MEM_HEAP_BASE: v = (int64_t)mem_heap_base(); break;
        case SLE_DIAG_MEM_HEAP_SIZE: v = (int64_t)mem_heap_size(); break;
        case SLE_DIAG_MEM_TASK_MEM:  v = (int64_t)task_total_used(); break;
        default: break;
    }

    slyz_ret_int(ret, v);
    return 1;
}

/* 服务表。field=SLE_DIAG_SVC_NAME 返回名字文本，
 * field=SLE_DIAG_SVC_COUNT 返回登记总数（忽略 index）。 */
static int th_diag_svc(struct Slyz3Vm *vm, struct SlyzVal *args,
                       uint16_t argc, struct SlyzVal *ret) {
    struct ProcServiceInfo info[8];
    int count = process_service_count(info, 8);
    int index = (int)th_arg_int(args, argc, 0);
    int field = (int)th_arg_int(args, argc, 1);

    if (count < 0) count = 0;

    if (field == SLE_DIAG_SVC_COUNT) {
        slyz_ret_int(ret, (int64_t)count);
        return 1;
    }
    if (index < 0 || index >= count) {
        slyz_ret_int(ret, -1);
        return 1;
    }

    if (field == SLE_DIAG_SVC_NAME) {
        if (!slyz3_ret_str(vm, ret, info[index].name,
                           th_strlen(info[index].name))) return -1;
        return 1;
    }

    int64_t v = -1;
    switch (field) {
        case SLE_DIAG_SVC_STATE:       v = info[index].state; break;
        case SLE_DIAG_SVC_PID:         v = info[index].pid; break;
        case SLE_DIAG_SVC_CAPS:        v = (int64_t)info[index].caps; break;
        case SLE_DIAG_SVC_STARTS:      v = (int64_t)info[index].starts; break;
        case SLE_DIAG_SVC_RESTARTS:    v = (int64_t)info[index].restarts; break;
        case SLE_DIAG_SVC_MAX_RESTART: v = (int64_t)info[index].max_restarts; break;
        case SLE_DIAG_SVC_STATUS:      v = (int64_t)info[index].last_status; break;
        default: break;
    }

    slyz_ret_int(ret, v);
    return 1;
}

static int th_diag_smp(struct SlyzVal *args, uint16_t argc, struct SlyzVal *ret) {
    int key = (int)th_arg_int(args, argc, 0);

    int64_t v = -1;
    switch (key) {
        case SLE_DIAG_SMP_TOTAL:     v = smp_cpu_count(); break;
        case SLE_DIAG_SMP_ONLINE:    v = smp_online_count(); break;
        case SLE_DIAG_SMP_CURRENT:   v = smp_current_cpu(); break;
        case SLE_DIAG_SMP_IOAPICS:   v = smp_ioapic_count(); break;
        case SLE_DIAG_SMP_LAPIC_BASE: v = (int64_t)smp_lapic_base(); break;
        case SLE_DIAG_SMP_PARALLEL:  v = smp_parallel_available(); break;
        case SLE_DIAG_SMP_TIMEOUTS:  v = (int64_t)smp_parallel_timeouts(); break;
        case SLE_DIAG_SMP_WORK:      v = (int64_t)smp_cpu_work_units(smp_current_cpu()); break;
        default: break;
    }

    slyz_ret_int(ret, v);
    return 1;
}

static int th_diag_gpu(struct Slyz3Vm *vm, struct SlyzVal *args,
                       uint16_t argc, struct SlyzVal *ret) {
    int key = (int)th_arg_int(args, argc, 0);
    struct sgds_status st;

    sgds_status(&st);

    if (key == SLE_DIAG_GPU_STATE_NAME) {
        const char *name = sgds_state_name(st.state);
        if (!slyz3_ret_str(vm, ret, name, th_strlen(name))) return -1;
        return 1;
    }
    if (key == SLE_DIAG_GPU_TYPE_NAME) {
        const char *name = gpu_type_name();
        if (!name) name = "";
        if (!slyz3_ret_str(vm, ret, name, th_strlen(name))) return -1;
        return 1;
    }

    int64_t v = -1;
    switch (key) {
        case SLE_DIAG_GPU_READY:      v = sgds_ready(); break;
        case SLE_DIAG_GPU_STATE:      v = (int64_t)st.state; break;
        case SLE_DIAG_GPU_QUEUES:     v = (int64_t)st.queues; break;
        case SLE_DIAG_GPU_CONTEXTS:   v = (int64_t)st.contexts; break;
        case SLE_DIAG_GPU_ALLOCS:     v = (int64_t)st.allocs; break;
        case SLE_DIAG_GPU_SUBMITS:    v = (int64_t)st.submits; break;
        case SLE_DIAG_GPU_FLIPS:      v = (int64_t)st.flips; break;
        case SLE_DIAG_GPU_SUBMIT_US:  v = (int64_t)st.submit_us; break;
        case SLE_DIAG_GPU_FLIP_US:    v = (int64_t)st.flip_us; break;
        case SLE_DIAG_GPU_WAITS_US:   v = (int64_t)st.waits_us; break;
        case SLE_DIAG_GPU_TIMEOUTS:   v = (int64_t)st.timeouts; break;
        case SLE_DIAG_GPU_RESETS:     v = (int64_t)st.resets; break;
        case SLE_DIAG_GPU_FALLBACKS:  v = (int64_t)st.fallbacks; break;
        case SLE_DIAG_GPU_LAST_ERROR: v = (int64_t)st.last_error; break;
        default: break;
    }

    slyz_ret_int(ret, v);
    return 1;
}

static int th_diag_net(struct Slyz3Vm *vm, struct SlyzVal *args,
                       uint16_t argc, struct SlyzVal *ret) {
    int key = (int)th_arg_int(args, argc, 0);
    struct NetInfo *ni = net_info();
    char text[18];

    /* 地址类字段需要格式化；没初始化时给空串，让 Shell 打
     * "未就绪"而不是显示 0.0.0.0。 */
    if (key >= SLE_DIAG_TEXT) {
        text[0] = '\0';
        if (ni) {
            uint32_t ip = 0;
            if (key == SLE_DIAG_NET_IP_TEXT) ip = ni->ip;
            else if (key == SLE_DIAG_NET_MASK_TEXT) ip = ni->netmask;
            else if (key == SLE_DIAG_NET_GW_TEXT) ip = ni->gateway;
            else if (key == SLE_DIAG_NET_DNS_TEXT) ip = ni->dns;

            if (key == SLE_DIAG_NET_MAC_TEXT) {
                net_format_mac(ni->mac, text);
            } else if (ip != 0) {
                net_format_ipv4(ip, text);
            }
        }
        if (!slyz3_ret_str(vm, ret, text, th_strlen(text))) return -1;
        return 1;
    }

    int64_t v = -1;
    if (!ni) {
        if (key == SLE_DIAG_NET_INIT || key == SLE_DIAG_NET_PRESENT ||
            key == SLE_DIAG_NET_LINK) {
            slyz_ret_int(ret, 0);
            return 1;
        }
        slyz_ret_int(ret, -1);
        return 1;
    }

    switch (key) {
        case SLE_DIAG_NET_INIT:      v = ni->initialized; break;
        case SLE_DIAG_NET_PRESENT:   v = ni->present; break;
        case SLE_DIAG_NET_LINK:      v = ni->link_up; break;
        case SLE_DIAG_NET_SPEED:     v = (int64_t)ni->speed_mbps; break;
        case SLE_DIAG_NET_RX_PKT:    v = (int64_t)ni->rx_packets; break;
        case SLE_DIAG_NET_TX_PKT:    v = (int64_t)ni->tx_packets; break;
        case SLE_DIAG_NET_RX_BYTES:  v = (int64_t)ni->rx_bytes; break;
        case SLE_DIAG_NET_TX_BYTES:  v = (int64_t)ni->tx_bytes; break;
        case SLE_DIAG_NET_RX_ERR:    v = (int64_t)ni->rx_errors; break;
        case SLE_DIAG_NET_TX_ERR:    v = (int64_t)ni->tx_errors; break;
        case SLE_DIAG_NET_ARP_MISS:  v = (int64_t)ni->arp_misses; break;
        case SLE_DIAG_NET_IP_RX:     v = (int64_t)ni->ip_rx; break;
        case SLE_DIAG_NET_IP_TX:     v = (int64_t)ni->ip_tx; break;
        case SLE_DIAG_NET_TCP_RX:    v = (int64_t)ni->tcp_rx; break;
        case SLE_DIAG_NET_TCP_TX:    v = (int64_t)ni->tcp_tx; break;
        case SLE_DIAG_NET_UDP_RX:    v = (int64_t)ni->udp_rx; break;
        case SLE_DIAG_NET_UDP_TX:    v = (int64_t)ni->udp_tx; break;
        default: break;
    }

    slyz_ret_int(ret, v);
    return 1;
}

static int th_diag_disk(struct Slyz3Vm *vm, struct SlyzVal *args,
                        uint16_t argc, struct SlyzVal *ret) {
    int key = (int)th_arg_int(args, argc, 0);

    if (key == SLE_DIAG_DISK_BACKEND) {
        const char *name = blk_backend();
        if (!name) name = "";
        if (!slyz3_ret_str(vm, ret, name, th_strlen(name))) return -1;
        return 1;
    }

    uint32_t total_clusters = 0, used_clusters = 0, cluster_bytes = 0;
    int mounted = slyzfs_usage(&total_clusters, &used_clusters, &cluster_bytes);

    if (key == SLE_DIAG_DISK_CLUSTERS) {
        slyz_ret_int(ret, mounted ? (int64_t)total_clusters : -1);
        return 1;
    }
    if (key == SLE_DIAG_DISK_USED) {
        slyz_ret_int(ret, mounted ? (int64_t)used_clusters : -1);
        return 1;
    }
    if (key == SLE_DIAG_DISK_CLUSTER_B) {
        slyz_ret_int(ret, mounted ? (int64_t)cluster_bytes : -1);
        return 1;
    }
    if (key == SLE_DIAG_DISK_TOTAL_KB) {
        slyz_ret_int(ret, (mounted && cluster_bytes)
                              ? (int64_t)((total_clusters * cluster_bytes) / 1024u)
                              : -1);
        return 1;
    }
    if (key == SLE_DIAG_DISK_USED_KB) {
        slyz_ret_int(ret, (mounted && cluster_bytes)
                              ? (int64_t)((used_clusters * cluster_bytes) / 1024u)
                              : -1);
        return 1;
    }

    int64_t v = -1;
    switch (key) {
        case SLE_DIAG_DISK_PRESENT: v = blk_present(); break;
        case SLE_DIAG_DISK_SECTORS: v = (int64_t)blk_total_sectors(); break;
        case SLE_DIAG_DISK_READS:
        case SLE_DIAG_DISK_WRITES: {
            uint32_t reads = 0, writes = 0;
            blk_stats(&reads, &writes);
            v = (key == SLE_DIAG_DISK_READS) ? (int64_t)reads : (int64_t)writes;
            break;
        }
        case SLE_DIAG_DISK_VOLUMES: {
            struct SlyzPartInfo info[4];
            int n = slyzfs_part_list(info, 4);
            v = (n < 0) ? 0 : n;
            break;
        }
        default: break;
    }

    slyz_ret_int(ret, v);
    return 1;
}

/* ============================================================
 * sys.* - 只能在内核完成的动作
 * ============================================================ */

/* 电源动作。reboot / poweroff / halt 正常情况下不返回；
 * 硬件忽略 S5 时打印一行原因后转入停机，绝不"假装成功再回提示符"。 */
static int th_sys_power(struct SlyzVal *args, uint16_t argc, struct SlyzVal *ret) {
    int action = (int)th_arg_int(args, argc, 0);

    if (action == SLE_POWER_REBOOT) {
        reboot();
        slyz_ret_int(ret, -1);
        return 1;
    }

    if (action == SLE_POWER_HALT) {
        printk("[SHELL] halt requested\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }

    if (action == SLE_POWER_OFF) {
        if (!acpi_available() && !acpica_ready()) {
            printk("[SHELL] poweroff: ACPI not available, halting\n");
            for (;;) __asm__ volatile ("cli; hlt");
        }
        if (acpica_ready()) {
            acpica_request_s5();
        }
        acpi_power_off();
        printk("[SHELL] poweroff: S5 ignored by hardware, halting\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }

    if (action >= SLE_POWER_SLEEP_1 && action <= SLE_POWER_SLEEP_1 + 4) {
        uint8_t state = (uint8_t)(action - SLE_POWER_SLEEP_1 + 1);
        if (!acpica_ready()) {
            slyz_ret_int(ret, -2);
            return 1;
        }
        slyz_ret_int(ret, (int64_t)acpica_enter_sleep(state));
        return 1;
    }

    slyz_ret_int(ret, -1);
    return 1;
}

/* 注册表：1 个参数是读，2 个参数是写。
 * 只放行 sysreg 认识的两类键（sys.* 与 app.*），其它键返回 -1，
 * 避免 Shell 成为"随便往配置文件里写东西"的后门。 */
static int th_sys_registry(struct Slyz3Vm *vm, struct SlyzVal *args,
                           uint16_t argc, struct SlyzVal *ret) {
    int klen = 0;
    const char *key = th_arg_str(args, argc, 0, &klen);
    (void)klen;

    if (!key || !*key) {
        slyz_ret_int(ret, -1);
        return 1;
    }

    if (argc >= 2) {
        if (!th_is_root()) {
            slyz_ret_int(ret, -1);
            return 1;
        }
        int vlen = 0;
        const char *value = th_arg_str(args, argc, 1, &vlen);
        (void)vlen;
        slyz_ret_int(ret, (int64_t)sysreg_set(key, value ? value : ""));
        return 1;
    }

    char value[128];
    int n = sysreg_get(key, value, (int)sizeof(value));
    if (n < 0) {
        slyz_ret_nil(ret);
        return 1;
    }
    if (!slyz3_ret_str(vm, ret, value, n)) return -1;
    return 1;
}

/* 裸扇区读写：dd 的底层。只允许 root，单次最多 TH_SECTOR_MAX 个扇区，
 * 且必须落在设备容量内——三条限制缺一条，TTY 就成了裸盘写工具。
 *
 * op: 1 = 读（返回以文本承载的二进制内容），2 = 写（写入 text 的前
 * count*512 字节），3 = 刷新写缓存。 */
static int th_sys_sector(struct Slyz3Vm *vm, struct SlyzVal *args,
                         uint16_t argc, struct SlyzVal *ret) {
    int op = (int)th_arg_int(args, argc, 0);
    uint32_t lba = (uint32_t)th_arg_int(args, argc, 1);
    uint32_t count = (uint32_t)th_arg_int(args, argc, 2);
    int tlen = 0;
    const char *text = th_arg_str(args, argc, 3, &tlen);

    if (!th_is_root()) {
        slyz_ret_int(ret, -1);
        return 1;
    }
    if (!blk_present()) {
        slyz_ret_int(ret, -1);
        return 1;
    }

    if (op == 3) {
        slyz_ret_int(ret, (int64_t)blk_flush());
        return 1;
    }

    if (count == 0 || count > TH_SECTOR_MAX) {
        slyz_ret_int(ret, -1);
        return 1;
    }
    uint32_t total = blk_total_sectors();
    if (lba >= total || count > total - lba) {
        slyz_ret_int(ret, -1);
        return 1;
    }

    uint32_t bytes = count * 512u;

    if (op == 1) {
        uint8_t *buf = (uint8_t *)kmalloc_tag(bytes, "ttyhost-sector");
        if (!buf) {
            slyz_ret_int(ret, -1);
            return 1;
        }
        int ok = blk_read_multi(lba, count, buf);
        if (!ok) {
            kfree(buf);
            slyz_ret_int(ret, -1);
            return 1;
        }
        int rc = slyz3_ret_str(vm, ret, (const char *)buf, (int)bytes);
        kfree(buf);
        return rc ? 1 : -1;
    }

    if (op == 2) {
        if (!text || tlen <= 0) {
            slyz_ret_int(ret, -1);
            return 1;
        }
        uint8_t *buf = (uint8_t *)kmalloc_tag(bytes, "ttyhost-sector");
        if (!buf) {
            slyz_ret_int(ret, -1);
            return 1;
        }
        /* 不足一扇区的尾部补 0：写入必须是整扇区，
         * 否则最后一块会带着缓冲区里的旧数据落盘。 */
        for (uint32_t i = 0; i < bytes; i++) {
            buf[i] = (i < (uint32_t)tlen) ? (uint8_t)text[i] : 0;
        }
        int ok = blk_write_multi(lba, count, buf);
        kfree(buf);
        slyz_ret_int(ret, ok ? (int64_t)count : -1);
        return 1;
    }

    slyz_ret_int(ret, -1);
    return 1;
}

/* 自检：把内核里已有的判定器暴露给 Shell，脚本只负责打印结果。
 * user 用例会故意让 ring3 程序踩野指针，属于"期望中的崩溃"，
 * 因此默认不在这里跑，只有显式请求才执行。 */
static int th_sys_selftest(struct SlyzVal *args, uint16_t argc, struct SlyzVal *ret) {
    int which = (int)th_arg_int(args, argc, 0);
    int ok = 0;

    switch (which) {
        case SLE_SELFTEST_PROC:    ok = process_selftest(); break;
        case SLE_SELFTEST_FD:      ok = process_fd_selftest(); break;
        case SLE_SELFTEST_RING3:   ok = process_ring3_selftest(); break;
        case SLE_SELFTEST_SERVICE: ok = process_service_selftest(); break;
        case SLE_SELFTEST_SMP:     ok = process_smp_selftest(); break;
        case SLE_SELFTEST_VFS:     ok = vfs_selftest(); break;
        case SLE_SELFTEST_USER:    ok = (process_run_usertest() != 0); break;
        default:
            slyz_ret_int(ret, -1);
            return 1;
    }

    slyz_ret_int(ret, ok ? 1 : 0);
    return 1;
}

/* Shell 选择：只认编译期白名单里的两个 slug。
 * 具体的落盘、启动分发与 SHA-256 校验在 T7 阶段接入；这里先把
 * "参数不合规直接拒绝"的语义立起来，任何其它程序名都返回 -1。 */
static int th_sys_shell(struct Slyz3Vm *vm, struct SlyzVal *args,
                        uint16_t argc, struct SlyzVal *ret) {
    int len = 0;
    const char *slug = th_arg_str(args, argc, 0, &len);

    if (!slug || len <= 0) {
        const char *current = shell_active_program();
        if (!current) current = "";
        if (!slyz3_ret_str(vm, ret, current, th_strlen(current))) return -1;
        return 1;
    }

    if (!shell_program_allowed(slug)) {
        slyz_ret_int(ret, -1);
        return 1;
    }

    slyz_ret_int(ret, shell_program_request(slug));
    return 1;
}

/* ============================================================
 * 权限位与卷用量
 * ------------------------------------------------------------
 * chmod / chown / protect / df 的"怎么解析参数、怎么提示"属于
 * Shell；"改哪个字节、拒绝谁"属于文件系统。这里只做后者。
 * ============================================================ */

extern int slyzfs_chmod(const char *path, int mode);
extern int slyzfs_chown(const char *path, int uid);
extern int slyzfs_set_protected(const char *path, int on);
extern int slyzfs_is_protected(const char *path);

static int th_fs_chmod(struct SlyzVal *args, uint16_t argc, struct SlyzVal *ret) {
    const char *path = th_arg_str(args, argc, 0, 0);
    int mode = (int)th_arg_int(args, argc, 1);

    if (!path || !*path || mode < 0 || mode > 07777) {
        slyz_ret_int(ret, -1);
        return 1;
    }
    slyz_ret_int(ret, slyzfs_chmod(path, mode) ? 1 : -1);
    return 1;
}

static int th_fs_chown(struct SlyzVal *args, uint16_t argc, struct SlyzVal *ret) {
    const char *path = th_arg_str(args, argc, 0, 0);
    int uid = (int)th_arg_int(args, argc, 1);

    if (!path || !*path || uid < 0 || uid > 255) {
        slyz_ret_int(ret, -1);
        return 1;
    }
    slyz_ret_int(ret, slyzfs_chown(path, uid) ? 1 : -1);
    return 1;
}

/* protect <path>              查询，返回 0/1
 * protect <path> <on>         设置，1 成功 / -1
 * protect <path> <off> <force> 解除，必须显式给 force=1
 * 保护位是"连 root 也不能删"的最后一道闸，所以解除它需要单独一个
 * 参数，不能靠状态自动推断。 */
static int th_fs_protect(struct SlyzVal *args, uint16_t argc, struct SlyzVal *ret) {
    const char *path = th_arg_str(args, argc, 0, 0);

    if (!path || !*path) {
        slyz_ret_int(ret, -1);
        return 1;
    }

    if (argc < 2) {
        slyz_ret_int(ret, slyzfs_is_protected(path) ? 1 : 0);
        return 1;
    }

    if (!th_is_root()) {
        slyz_ret_int(ret, -1);
        return 1;
    }

    int on = (int)th_arg_int(args, argc, 1);
    if (!on) {
        int force = (argc >= 3) ? (int)th_arg_int(args, argc, 2) : 0;
        if (!force) {
            slyz_ret_int(ret, -1);
            return 1;
        }
    }

    slyz_ret_int(ret, slyzfs_set_protected(path, on ? 1 : 0) ? 1 : -1);
    return 1;
}

static int th_fs_usage(struct Slyz3Vm *vm, struct SlyzVal *ret) {
    uint32_t total = 0, used = 0, cluster = 0;

    if (!slyzfs_usage(&total, &used, &cluster)) {
        slyz_ret_nil(ret);
        return 1;
    }
    if (!slyz3_ret_arr(vm, ret, 3)) return -1;

    struct SlyzVal v;
    v.type = SLYZ_T_INT;
    v.aux = 0;
    v.u.i = (int64_t)total;
    slyz3_arr_set(vm, ret, 0, v);
    v.u.i = (int64_t)used;
    slyz3_arr_set(vm, ret, 1, v);
    v.u.i = (int64_t)cluster;
    slyz3_arr_set(vm, ret, 2, v);
    return 1;
}

/* ============================================================
 * sys.call - 请求 Ring0 执行一行命令，把输出回调成文本
 * ------------------------------------------------------------
 * 诊断类命令（vm / proc / acpi / sgds / sfc / serial / swap / pfa /
 * bench）的数据采集与格式化在内核里已经完备。与其用 diag.* 把同一
 * 份逻辑再写一遍（两份实现必然漂移），不如让 Shell 请求内核执行并
 * 拿回文本：分页、过滤、写入文件、决定是否显示，全部由 Shell 决定。
 *
 * 这不是"命令跑在内核里"：命令的选择、参数、呈现、退出处理都在
 * Slyz3 侧；内核只是执行它本来就拥有的能力并把结果交回来。
 * 需要逐字段计算的命令仍然走 diag.*。
 *
 * 捕获缓冲 48KB：足够装下 vm/proc/sgds 这类最长输出；超出时截断，
 * 并在末尾追加显式提示，绝不静默丢一半。
 * ============================================================ */

#define TH_CALL_MAX (48 * 1024)

static char g_call_text[TH_CALL_MAX];
static int  g_call_len;
static int  g_call_truncated;
static int  g_call_depth;

static void th_capture(const char *s, int len) {
    if (!s || len <= 0) return;
    for (int i = 0; i < len; i++) {
        if (g_call_len >= TH_CALL_MAX - 1) {
            g_call_truncated = 1;
            break;
        }
        g_call_text[g_call_len++] = s[i];
    }
    g_call_text[g_call_len] = '\0';
}

static int th_sys_call(struct Slyz3Vm *vm, struct SlyzVal *args,
                       uint16_t argc, struct SlyzVal *ret) {
    int len = 0;
    const char *cmd = th_arg_str(args, argc, 0, &len);
    int capture = (argc >= 2) ? ((int)th_arg_int(args, argc, 1) != 0) : 1;

    if (!cmd || len <= 0) {
        slyz_ret_int(ret, -1);
        return 1;
    }
    /* 回调里再回调会把两层 shell 的栈叠在一起：一层已经足够危险，
     * 这里直接拒绝，让脚本显式串行调用。 */
    if (g_call_depth > 0) {
        slyz_ret_int(ret, -1);
        return 1;
    }

    char line[TH_LINE_MAX];
    int n = (len < TH_LINE_MAX) ? len : TH_LINE_MAX - 1;
    for (int i = 0; i < n; i++) line[i] = cmd[i];
    line[n] = '\0';

    g_call_depth++;
    g_call_len = 0;
    g_call_truncated = 0;
    g_call_text[0] = '\0';

    if (capture) tty_set_output_hook(th_capture);
    int rc = shell_exec_line(line);
    if (capture) tty_set_output_hook(0);

    g_call_depth--;

    if (!capture) {
        slyz_ret_int(ret, (int64_t)rc);
        return 1;
    }
    if (rc == 0) {
        slyz_ret_nil(ret);
        return 1;
    }

    if (g_call_truncated) {
        const char *note = "\n[slyztty] output truncated\n";
        for (int i = 0; note[i] && g_call_len < TH_CALL_MAX - 1; i++) {
            g_call_text[g_call_len++] = note[i];
        }
        g_call_text[g_call_len] = '\0';
    }

    if (!slyz3_ret_str(vm, ret, g_call_text, g_call_len)) return -1;
    return 1;
}

/* ============================================================
 * 账户：whoami / useradd / passwd / su / logout
 * ------------------------------------------------------------
 * 口令输入、校验、账户库格式全部留在内核（认证明明属于不可绕过的
 * 原语）；"什么时候问、问几次、失败怎么提示"由 Shell 决定。
 * ============================================================ */

static int th_auth_info(struct Slyz3Vm *vm, struct SlyzVal *args,
                        uint16_t argc, struct SlyzVal *ret) {
    int key = (int)th_arg_int(args, argc, 0);
    const struct AuthUser *u = auth_current();

    switch (key) {
        case SLE_AUTH_NAME: {
            const char *name = u ? u->name : "";
            if (!slyz3_ret_str(vm, ret, name, th_strlen(name))) return -1;
            return 1;
        }
        case SLE_AUTH_HOME: {
            const char *home = (u && u->home[0]) ? u->home : "\\";
            if (!slyz3_ret_str(vm, ret, home, th_strlen(home))) return -1;
            return 1;
        }
        case SLE_AUTH_UID:
            slyz_ret_int(ret, u ? (int64_t)u->uid : 0);
            return 1;
        case SLE_AUTH_GID:
            slyz_ret_int(ret, u ? (int64_t)u->gid : 0);
            return 1;
        case SLE_AUTH_COUNT:
            slyz_ret_int(ret, (int64_t)auth_user_count());
            return 1;
        default:
            slyz_ret_int(ret, -1);
            return 1;
    }
}

static int th_auth_useradd(struct SlyzVal *args, uint16_t argc, struct SlyzVal *ret) {
    const char *name = th_arg_str(args, argc, 0, 0);
    if (!name || !*name) {
        slyz_ret_int(ret, -1);
        return 1;
    }
    slyz_ret_int(ret, auth_useradd(name) ? 1 : -1);
    return 1;
}

static int th_auth_passwd(struct SlyzVal *args, uint16_t argc, struct SlyzVal *ret) {
    const char *name = th_arg_str(args, argc, 0, 0);
    slyz_ret_int(ret, auth_passwd(name && *name ? name : 0) ? 1 : -1);
    return 1;
}

static int th_auth_su(struct SlyzVal *args, uint16_t argc, struct SlyzVal *ret) {
    const char *name = th_arg_str(args, argc, 0, 0);
    if (!name || !*name) name = "root";
    slyz_ret_int(ret, auth_switch_to(name) ? 1 : -1);
    return 1;
}

/* 注销后必须重新登录。登录循环由 Shell 负责调用 auth.login 之后再
 * 刷新提示符，所以这里只负责让账户系统退出登录状态。 */
static int th_auth_logout(struct SlyzVal *ret) {
    auth_logout();
    slyz_ret_int(ret, 1);
    return 1;
}

/* ============================================================
 * 口令与确认框
 * ============================================================ */

/* 不回显地读一行。控制台回显会把手敲的口令留在屏幕与串口日志里，
 * 这是任何人都不该接受的默认行为。 */
static int th_console_passwd(struct Slyz3Vm *vm, struct SlyzVal *args,
                             uint16_t argc, struct SlyzVal *ret) {
    int plen = 0;
    const char *prompt = th_arg_str(args, argc, 0, &plen);
    char line[128];
    int len = 0;
    int cancelled = 0;
    (void)plen;

    if (prompt) printk("%s", prompt);
    task_yield();

    line[0] = '\0';
    for (;;) {
        char c = kb_read_char();
        if (c == 0) {
            tty_tick();
            sched_block(SCHED_WAIT_EVENT, 1u);
            continue;
        }
        if (c == '\r' || c == '\n') {
            printk("\n");
            break;
        }
        if (c == 3) {
            printk("^C\n");
            cancelled = 1;
            break;
        }
        if (c == '\b' || c == 127) {
            if (len > 0) len--;
            continue;
        }
        if ((unsigned char)c >= 32 && (unsigned char)c < 127 &&
            len < (int)sizeof(line) - 1) {
            line[len++] = c;
        }
    }
    line[len] = '\0';

    if (cancelled) {
        slyz_ret_nil(ret);
        return 1;
    }
    if (!slyz3_ret_str(vm, ret, line, len)) return -1;
    return 1;
}

/* Y/N 确认。y/n 立即返回，其它键忽略，Ctrl+C 视为取消。
 * 与内核 read_yes_no 的差别是这里不打印 "y"/"n" 之外的任何东西，
 * 提示文本由 Shell 决定。 */
static int th_sys_ask(struct SlyzVal *args, uint16_t argc, struct SlyzVal *ret) {
    int plen = 0;
    const char *prompt = th_arg_str(args, argc, 0, &plen);
    (void)plen;

    if (prompt && *prompt) printk("%s [Y/N] ", prompt);
    task_yield();

    for (;;) {
        char c = kb_read_char();
        if (c == 0) {
            tty_tick();
            sched_block(SCHED_WAIT_EVENT, 1u);
            continue;
        }
        if (c == 3) {
            printk("^C\n");
            slyz_ret_int(ret, -1);
            return 1;
        }
        if (c == 'y' || c == 'Y') {
            printk("y\n");
            slyz_ret_int(ret, 1);
            return 1;
        }
        if (c == 'n' || c == 'N' || c == '\r' || c == '\n') {
            printk("n\n");
            slyz_ret_int(ret, 0);
            return 1;
        }
    }
}

/* ============================================================
 * 任务：后台启动、结束、编辑器
 * ============================================================ */

static int th_sys_spawn(struct SlyzVal *args, uint16_t argc, struct SlyzVal *ret) {
    const char *name = th_arg_str(args, argc, 0, 0);
    if (!name || !*name) {
        slyz_ret_int(ret, -1);
        return 1;
    }
    slyz_ret_int(ret, (int64_t)shell_run_background(name));
    return 1;
}

static int th_sys_kill(struct SlyzVal *args, uint16_t argc, struct SlyzVal *ret) {
    int pid = (int)th_arg_int(args, argc, 0);

    if (!th_is_root()) {
        slyz_ret_int(ret, -1);
        return 1;
    }
    if (pid <= 0 || pid >= TASK_MAX) {
        slyz_ret_int(ret, -1);
        return 1;
    }

    struct Task *t = task_by_id(pid);
    if (!t || t->state == TASK_FREE || t->state == TASK_DEAD) {
        slyz_ret_int(ret, -1);
        return 1;
    }
    slyz_ret_int(ret, task_kill(pid) ? 1 : -1);
    return 1;
}

static int th_sys_editor(struct SlyzVal *args, uint16_t argc, struct SlyzVal *ret) {
    const char *path = th_arg_str(args, argc, 0, 0);
    if (!path || !*path) {
        slyz_ret_int(ret, -1);
        return 1;
    }
    slyz_ret_int(ret, (int64_t)shell_editor_open(path));
    return 1;
}

/* ============================================================
 * net.*
 * ============================================================ */

static int th_net_ifconfig(struct Slyz3Vm *vm, struct SlyzVal *args,
                           uint16_t argc, struct SlyzVal *ret) {
    if (argc == 0) {
        struct NetInfo *ni = net_info();
        if (!slyz3_ret_arr(vm, ret, 4)) return -1;

        char text[18];
        uint32_t fields[4] = { 0, 0, 0, 0 };
        if (ni) {
            fields[0] = ni->ip;
            fields[1] = ni->netmask;
            fields[2] = ni->gateway;
            fields[3] = ni->dns;
        }
        for (int i = 0; i < 4; i++) {
            text[0] = '\0';
            if (fields[i]) net_format_ipv4(fields[i], text);
            struct SlyzVal item;
            if (!slyz3_ret_str(vm, &item, text, th_strlen(text))) return -1;
            slyz3_arr_set(vm, ret, i, item);
        }
        return 1;
    }

    if (argc < 4) {
        slyz_ret_int(ret, -1);
        return 1;
    }

    uint32_t ip = 0, mask = 0, gw = 0, dns = 0;
    const char *s_ip = th_arg_str(args, argc, 0, 0);
    const char *s_mask = th_arg_str(args, argc, 1, 0);
    const char *s_gw = th_arg_str(args, argc, 2, 0);
    const char *s_dns = th_arg_str(args, argc, 3, 0);

    if (!s_ip || !net_parse_ipv4(s_ip, &ip)) { slyz_ret_int(ret, -1); return 1; }
    if (!s_mask || !net_parse_ipv4(s_mask, &mask)) { slyz_ret_int(ret, -1); return 1; }
    if (!s_gw || !net_parse_ipv4(s_gw, &gw)) { slyz_ret_int(ret, -1); return 1; }
    if (!s_dns) dns = 0;
    else if (!net_parse_ipv4(s_dns, &dns)) { slyz_ret_int(ret, -1); return 1; }

    net_set_config(ip, mask, gw, dns);
    slyz_ret_int(ret, 0);
    return 1;
}

static int th_net_resolve(struct Slyz3Vm *vm, struct SlyzVal *args,
                          uint16_t argc, struct SlyzVal *ret) {
    int len = 0;
    const char *host = th_arg_str(args, argc, 0, &len);
    uint32_t ip = 0;

    if (!host || len <= 0 || !net_ready()) {
        slyz_ret_nil(ret);
        return 1;
    }

    /* 已经是点分地址就不用查 DNS：nslookup 之外的命令常把
     * "主机名或 IP" 一起丢进来。 */
    if (net_parse_ipv4(host, &ip)) {
        char text[18];
        net_format_ipv4(ip, text);
        if (!slyz3_ret_str(vm, ret, text, th_strlen(text))) return -1;
        return 1;
    }

    if (!net_dns_resolve(host, &ip, 5000u)) {
        slyz_ret_nil(ret);
        return 1;
    }

    char text[18];
    net_format_ipv4(ip, text);
    if (!slyz3_ret_str(vm, ret, text, th_strlen(text))) return -1;
    return 1;
}

static int th_net_ping(struct Slyz3Vm *vm, struct SlyzVal *args,
                       uint16_t argc, struct SlyzVal *ret) {
    int len = 0;
    const char *host = th_arg_str(args, argc, 0, &len);
    int count = (int)th_arg_int(args, argc, 1);
    uint32_t ip = 0;

    if (count <= 0) count = 4;
    if (count > 16) count = 16;
    if (!host || len <= 0 || !net_ready()) {
        slyz_ret_nil(ret);
        return 1;
    }

    if (!net_parse_ipv4(host, &ip)) {
        if (!net_dns_resolve(host, &ip, 5000u)) {
            slyz_ret_nil(ret);
            return 1;
        }
    }

    uint32_t sent = 0, received = 0;
    uint32_t min_ms = 0xFFFFFFFFu, max_ms = 0;
    uint32_t total_ms = 0;

    for (int i = 0; i < count; i++) {
        uint32_t rtt = 0;
        sent++;
        if (net_ping(ip, 1000u, &rtt)) {
            received++;
            total_ms += rtt;
            if (rtt < min_ms) min_ms = rtt;
            if (rtt > max_ms) max_ms = rtt;
        }
        /* 每发一个包让出一次 CPU：count=16 时连续等待会累积到
         * 十几秒，期间键盘与其它任务都要有机会运行。 */
        task_yield();
    }

    if (!slyz3_ret_arr(vm, ret, 5)) return -1;

    struct SlyzVal v;
    v.type = SLYZ_T_INT;
    v.aux = 0;
    v.u.i = (int64_t)sent;
    slyz3_arr_set(vm, ret, 0, v);
    v.u.i = (int64_t)received;
    slyz3_arr_set(vm, ret, 1, v);
    v.u.i = (received > 0 && min_ms != 0xFFFFFFFFu) ? (int64_t)min_ms : -1;
    slyz3_arr_set(vm, ret, 2, v);
    v.u.i = (received > 0) ? (int64_t)(total_ms / received) : -1;
    slyz3_arr_set(vm, ret, 3, v);
    v.u.i = (received > 0) ? (int64_t)max_ms : -1;
    slyz3_arr_set(vm, ret, 4, v);
    return 1;
}

/* ============================================================
 * 分发
 * ============================================================ */

int ttyhost_sys(struct Slyz3Vm *vm, uint16_t id,
                struct SlyzVal *args, uint16_t argc,
                struct SlyzVal *ret) {
    switch (id) {
        case SLE_SYS_CONSOLE_WRITE:   return th_console_write(vm, args, argc, ret);
        case SLE_SYS_CONSOLE_READ:    return th_console_read(vm, args, argc, ret);
        case SLE_SYS_CONSOLE_SIZE:    return th_console_size(vm, ret);
        case SLE_SYS_CONSOLE_REDRAW:  return th_console_redraw(args, argc, ret);
        case SLE_SYS_CONSOLE_HISTORY: return th_console_history(vm, args, argc, ret);

        case SLE_SYS_DIAG_PROC: return th_diag_proc(args, argc, ret);
        case SLE_SYS_DIAG_MEM:  return th_diag_mem(args, argc, ret);
        case SLE_SYS_DIAG_SVC:  return th_diag_svc(vm, args, argc, ret);
        case SLE_SYS_DIAG_SMP:  return th_diag_smp(args, argc, ret);
        case SLE_SYS_DIAG_GPU:  return th_diag_gpu(vm, args, argc, ret);
        case SLE_SYS_DIAG_NET:  return th_diag_net(vm, args, argc, ret);
        case SLE_SYS_DIAG_DISK: return th_diag_disk(vm, args, argc, ret);

        case SLE_SYS_SYS_POWER:    return th_sys_power(args, argc, ret);
        case SLE_SYS_SYS_REGISTRY: return th_sys_registry(vm, args, argc, ret);
        case SLE_SYS_SYS_SECTOR:   return th_sys_sector(vm, args, argc, ret);
        case SLE_SYS_SYS_SELFTEST: return th_sys_selftest(args, argc, ret);
        case SLE_SYS_SYS_SHELL:    return th_sys_shell(vm, args, argc, ret);

        case SLE_SYS_SYS_CALL:     return th_sys_call(vm, args, argc, ret);
        case SLE_SYS_SYS_SPAWN:    return th_sys_spawn(args, argc, ret);
        case SLE_SYS_SYS_KILL:     return th_sys_kill(args, argc, ret);
        case SLE_SYS_SYS_ASK:      return th_sys_ask(args, argc, ret);
        case SLE_SYS_SYS_EDITOR:   return th_sys_editor(args, argc, ret);

        case SLE_SYS_FS_CHMOD:     return th_fs_chmod(args, argc, ret);
        case SLE_SYS_FS_CHOWN:     return th_fs_chown(args, argc, ret);
        case SLE_SYS_FS_PROTECT:   return th_fs_protect(args, argc, ret);
        case SLE_SYS_FS_USAGE:     return th_fs_usage(vm, ret);

        case SLE_SYS_AUTH_INFO:    return th_auth_info(vm, args, argc, ret);
        case SLE_SYS_AUTH_USERADD: return th_auth_useradd(args, argc, ret);
        case SLE_SYS_AUTH_PASSWD:  return th_auth_passwd(args, argc, ret);
        case SLE_SYS_AUTH_SU:      return th_auth_su(args, argc, ret);
        case SLE_SYS_AUTH_LOGOUT:  return th_auth_logout(ret);
        case SLE_SYS_CONSOLE_PASSWD: return th_console_passwd(vm, args, argc, ret);

        case SLE_SYS_NET_IFCONFIG: return th_net_ifconfig(vm, args, argc, ret);
        case SLE_SYS_NET_RESOLVE:  return th_net_resolve(vm, args, argc, ret);
        case SLE_SYS_NET_PING:     return th_net_ping(vm, args, argc, ret);

        default:
            return 0;
    }
}
