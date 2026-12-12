/* ============================================================
 * gui_pe.c - 桌面侧的 Windows PE 图形应用宿主
 * ------------------------------------------------------------
 * 与 gui_slyz.c 的分工：
 *   gui_slyz.c  在**内核虚拟机**里跑 .slyz 应用；
 *   gui_pe.c    在**ring3 进程**里跑真 Windows PE 程序，
 *               应用通过 int 0x80 申请窗口、画内容、收事件。
 *
 * 时间片策略：
 *   桌面每帧调用 gui_pe_frame() 一次。窗口已打开时，真正的绘制
 *   发生在 gui_app_content_render(WIN_EXTERNAL) 里的 render 回调，
 *   这样内容和其它窗口共用同一次合成，不会被后来的脏矩形覆盖。
 *   应用的 GetMessage 在队列空时执行 SYS_YIELD，切片立即回到内核，
 *   因此不会把一帧拖成 55ms。
 * ============================================================ */

#include <stdint.h>

#include "gui_pe.h"
#include "gui.h"
#include "pe.h"
#include "vm.h"
#include "mem.h"
#include "tty.h"
#include "net.h"
#include "saylter_syscall.h"

/* ONE window: 桌面只有一个 WIN_EXTERNAL。 */
#define GUI_PE_MAX        1
#define GUI_PE_EVT_MAX    64
#define GUI_PE_QUOTA      PROC_SVC_QUOTA
#define GUI_PE_CLOSE_WAIT 5000u   /* 请求关闭后等应用自己退出的上限 */

extern void kserial_puts(const char *s);
extern void kserial_dec32(uint32_t v);
extern void kserial_hex32(uint32_t v);

/* 与 shell.c / pe.c 一致的 71 字节目录项，只用到 size。 */
#pragma pack(push, 1)
struct GuiPeDirEntry {
    uint8_t  type;
    uint8_t  flags;
    uint16_t name_len;
    char     name[256];
    uint32_t size;
    uint32_t start_lba;
    uint32_t created_ts;
    uint32_t modified_ts;
    uint16_t mode;
    uint8_t  uid;
    uint8_t  gid;
};
#pragma pack(pop)
extern int   slyzfs_stat(const char *path, struct GuiPeDirEntry *out);
extern void *slyzfs_open(const char *path, const char *mode);
extern int   slyzfs_read(void *fh, uint8_t *buf, int n);
extern void  slyzfs_close(void *fh);

struct GuiPeApp {
    int              used;
    int              window_open;
    int              closing;
    struct Process  *proc;
    char             path[128];
    char             title[SAYLTER_GUI_TITLE_MAX];
    uint32_t         width;
    uint32_t         height;
    uint32_t         paints;
    uint32_t         idle_frames;
    uint32_t         close_t0;
    /* 事件环形队列：键盘/鼠标在渲染之外到达，先入队再交给应用 */
    struct SaylterGuiEvent evts[GUI_PE_EVT_MAX];
    uint32_t         evt_head;
    uint32_t         evt_count;
};

static struct GuiPeApp g_apps[GUI_PE_MAX];
static int g_host_owner = -1;   /* 谁借用了 WIN_EXTERNAL，-1 = 没人 */

/* ============================================================
 * 事件队列
 * ============================================================ */

static void pe_evt_push(struct GuiPeApp *a, uint32_t type, int32_t av,
                        int32_t bv, int32_t cv) {
    if (a->evt_count >= GUI_PE_EVT_MAX) return;   /* 满了丢最新的：PAINT 会补上 */
    uint32_t idx = (a->evt_head + a->evt_count) % GUI_PE_EVT_MAX;
    struct SaylterGuiEvent *e = &a->evts[idx];
    e->type = type;
    e->a = av;
    e->b = bv;
    e->c = cv;
    a->evt_count++;
}

static int pe_evt_pop(struct GuiPeApp *a, struct SaylterGuiEvent *out) {
    if (a->evt_count == 0) return 0;
    *out = a->evts[a->evt_head];
    a->evt_head = (a->evt_head + 1u) % GUI_PE_EVT_MAX;
    a->evt_count--;
    return 1;
}

static struct GuiPeApp *pe_find(struct Process *p) {
    if (!p) return 0;
    for (int i = 0; i < GUI_PE_MAX; i++) {
        if (g_apps[i].used && g_apps[i].proc == p) return &g_apps[i];
    }
    return 0;
}

static struct GuiPeApp *pe_host_app(void) {
    if (g_host_owner < 0 || g_host_owner >= GUI_PE_MAX) return 0;
    struct GuiPeApp *a = &g_apps[g_host_owner];
    return a->used ? a : 0;
}

static void pe_release(struct GuiPeApp *a) {
    int idx = (int)(a - g_apps);
    if (g_host_owner == idx) g_host_owner = -1;
    /* 应用退出后指针形状必须回到箭头，否则桌面上会残留 I 形/等待光标。 */
    gui_cursor_set_shape(GUI_CURSOR_ARROW);
    a->used = 0;
    a->window_open = 0;
    a->closing = 0;
    a->proc = 0;
    a->paints = 0;
    a->idle_frames = 0;
    a->close_t0 = 0;
    a->evt_head = 0;
    a->evt_count = 0;
    a->title[0] = '\0';
    a->path[0] = '\0';
}

/* ============================================================
 * 用户地址空间读写（内核不直接解引用用户指针）
 * ============================================================ */

static int pe_user_ok(uint64_t va, uint32_t n) {
    if (n == 0) return 0;
    if (va < USER_BASE || va >= USER_LIMIT) return 0;
    if (va + n > USER_LIMIT) return 0;
    return 1;
}

static int pe_user_read(struct Process *p, uint64_t va, void *dst, uint32_t n) {
    if (!p || !dst || !pe_user_ok(va, n)) return 0;
    uint8_t *d = (uint8_t *)dst;
    while (n > 0) {
        uint32_t phys = vm_user_phys(p->cr3, va);
        if (!phys) return 0;
        uint32_t in_page = VM_PAGE_SIZE - (uint32_t)(va & (VM_PAGE_SIZE - 1u));
        uint32_t chunk = n < in_page ? n : in_page;
        const uint8_t *s = (const uint8_t *)(uintptr_t)phys;
        for (uint32_t i = 0; i < chunk; i++) d[i] = s[i];
        va += chunk;
        d += chunk;
        n -= chunk;
    }
    return 1;
}

static int pe_user_write(struct Process *p, uint64_t va, const void *src,
                         uint32_t n) {
    if (!p || !src || !pe_user_ok(va, n)) return 0;
    const uint8_t *s = (const uint8_t *)src;
    while (n > 0) {
        uint32_t phys = vm_user_phys(p->cr3, va);
        if (!phys) return 0;
        uint32_t in_page = VM_PAGE_SIZE - (uint32_t)(va & (VM_PAGE_SIZE - 1u));
        uint32_t chunk = n < in_page ? n : in_page;
        uint8_t *d = (uint8_t *)(uintptr_t)phys;
        for (uint32_t i = 0; i < chunk; i++) d[i] = s[i];
        va += chunk;
        s += chunk;
        n -= chunk;
    }
    return 1;
}

/* ============================================================
 * 切片执行
 * ============================================================ */

static void pe_run_slice(struct GuiPeApp *a) {
    if (!a->used || !a->proc) return;
    if (a->proc->state != PROC_READY && a->proc->state != PROC_RUNNING) return;
    struct Process *list[1];
    list[0] = a->proc;
    process_run_batch_resume(list, 1, 1);
}

/* ============================================================
 * GuiExternalHost 回调
 * ============================================================ */

static void pe_host_render(int x, int y, int w, int h) {
    (void)x;
    (void)y;
    struct GuiPeApp *a = pe_host_app();
    if (!a || !a->window_open) return;

    a->width = (uint32_t)w;
    a->height = (uint32_t)h;
    a->paints++;

    /* 每帧投递一次 WM_PAINT：应用在自己的时间片里重画内容区。
     * 前 3 帧与之后每 120 帧打一条串口诊断，便于无显示环境下取证。 */
    if (a->paints <= 3u || (a->paints % 1800u) == 0u) {
        kserial_puts("[GUI-PE] paint ");
        kserial_dec32(a->paints);
        kserial_puts(" content=");
        kserial_dec32((uint32_t)w);
        kserial_puts("x");
        kserial_dec32((uint32_t)h);
        kserial_puts("\r\n");
    }

    pe_evt_push(a, SAYLTER_GUI_EV_PAINT, w, h, 0);
    pe_run_slice(a);
}

static void pe_host_key(int key) {
    struct GuiPeApp *a = pe_host_app();
    if (!a || !a->window_open) return;
    pe_evt_push(a, SAYLTER_GUI_EV_KEY, (int32_t)(uint8_t)key, 0, 0);
}

static void pe_host_mouse(int x, int y, int button) {
    struct GuiPeApp *a = pe_host_app();
    if (!a || !a->window_open) return;
    pe_evt_push(a, SAYLTER_GUI_EV_BUTTON, 1, x, y);
    pe_evt_push(a, SAYLTER_GUI_EV_BUTTON, 0, x, y);
    (void)button;
}

static void pe_host_close(void) {
    struct GuiPeApp *a = pe_host_app();
    if (!a) return;
    if (!a->proc) {
        pe_release(a);
        return;
    }
    /* 窗口已经消失：把 CLOSE 事件交给应用，让它自己收尾退出。
     * 应用若无视请求，gui_pe_frame() 在超时后强杀。 */
    a->window_open = 0;
    a->closing = 1;
    if (!a->close_t0) a->close_t0 = net_now_ms();
    pe_evt_push(a, SAYLTER_GUI_EV_CLOSE, 0, 0, 0);
    pe_run_slice(a);
}

static void pe_host_resize(int w, int h) {
    struct GuiPeApp *a = pe_host_app();
    if (!a || !a->window_open) return;
    a->width = (uint32_t)w;
    a->height = (uint32_t)h;
    pe_evt_push(a, SAYLTER_GUI_EV_RESIZE, w, h, 0);
}

static void pe_host_move(int x, int y, int in_window, int down) {
    struct GuiPeApp *a = pe_host_app();
    if (!a || !a->window_open) return;
    pe_evt_push(a, SAYLTER_GUI_EV_MOVE, in_window ? x : -1,
                in_window ? y : -1, down ? 1 : 0);
}

static void pe_host_rclick(int x, int y) {
    struct GuiPeApp *a = pe_host_app();
    if (!a || !a->window_open) return;
    pe_evt_push(a, SAYLTER_GUI_EV_RBUTTON, 1, x, y);
    pe_evt_push(a, SAYLTER_GUI_EV_RBUTTON, 0, x, y);
}

static const GuiExternalHost g_pe_host = {
    pe_host_render,
    pe_host_key,
    pe_host_mouse,
    pe_host_close,
    pe_host_resize,
    pe_host_move,
    pe_host_rclick
};

/* ============================================================
 * 启动 / 每帧推进
 * ============================================================ */

static const char *pe_basename(const char *path) {
    const char *b = path ? path : "";
    for (const char *p = b; *p; p++) {
        if (*p == '\\' || *p == '/') b = p + 1;
    }
    return b;
}

static void pe_copy_str(char *dst, const char *src, uint32_t cap) {
    uint32_t i = 0;
    if (!dst || cap == 0) return;
    if (src) {
        while (src[i] && i + 1u < cap) {
            dst[i] = src[i];
            i++;
        }
    }
    dst[i] = '\0';
}

int gui_pe_active(void) {
    for (int i = 0; i < GUI_PE_MAX; i++) {
        if (g_apps[i].used) return 1;
    }
    return 0;
}

int gui_pe_launch(const char *path) {
    if (!path || !*path) return 0;
    if (gui_pe_active()) {
        printk("runexe: a PE window app is already running\n");
        return 0;
    }

    struct GuiPeDirEntry ent;
    for (uint32_t i = 0; i < sizeof(ent); i++) ((uint8_t *)&ent)[i] = 0;
    if (!slyzfs_stat(path, &ent)) {
        printk("runexe: %s: no such file\n", path);
        return 0;
    }
    if (ent.size == 0 || ent.size > 4u * 1024u * 1024u) {
        printk("runexe: %s: invalid size\n", path);
        return 0;
    }

    void *fh = slyzfs_open(path, "r");
    if (!fh) {
        printk("runexe: %s: permission denied\n", path);
        return 0;
    }
    uint8_t *buf = (uint8_t *)kmalloc(ent.size);
    if (!buf) {
        slyzfs_close(fh);
        printk("runexe: out of memory\n");
        return 0;
    }
    uint32_t got = 0;
    while (got < ent.size) {
        int n = slyzfs_read(fh, buf + got, (int)(ent.size - got));
        if (n <= 0) break;
        got += (uint32_t)n;
    }
    slyzfs_close(fh);
    if (got == 0) {
        kfree(buf);
        printk("runexe: read failed\n");
        return 0;
    }

    struct GuiPeApp *slot = 0;
    for (int i = 0; i < GUI_PE_MAX; i++) {
        if (!g_apps[i].used) { slot = &g_apps[i]; break; }
    }
    if (!slot) {
        kfree(buf);
        printk("runexe: no free window slot\n");
        return 0;
    }

    const char *base = pe_basename(path);
    /* 图形程序同样要读文件：打开/保存对话框要列目录、读写用户选中的文件。
     * CAP_FS 是普通用户进程的默认能力，不是特权。 */
    struct Process *p = process_create_caps(base, GUI_PE_QUOTA, SAYLTER_CAP_FS);
    if (!p) {
        kfree(buf);
        printk("runexe: process_create failed\n");
        return 0;
    }
    uint64_t entry = pe_prepare_process(p, base, buf, got);
    kfree(buf);
    if (!entry) {
        process_destroy(p);
        return 0;
    }
    p->user_rip = entry;
    p->ctx.rip = entry;

    pe_release(slot);
    slot->used = 1;
    slot->proc = p;
    slot->width = 760;
    slot->height = 520;
    pe_copy_str(slot->path, path, (uint32_t)sizeof(slot->path));
    pe_copy_str(slot->title, base, SAYLTER_GUI_TITLE_MAX);

    kserial_puts("[GUI-PE] hosted ");
    kserial_puts(base);
    kserial_puts(" pid=");
    kserial_dec32((uint32_t)p->pid);
    kserial_puts(" entry=0x");
    kserial_hex32((uint32_t)(entry & 0xFFFFFFFFu));
    kserial_puts("\r\n");

    /* 第一片：让应用跑到 CreateWindowEx / SYS_GUI_WIN_OPEN。
     * 应用自己决定标题与内容区尺寸，桌面随后把窗口开出来。 */
    pe_run_slice(slot);
    return 1;
}

void gui_pe_frame(void) {
    for (int i = 0; i < GUI_PE_MAX; i++) {
        struct GuiPeApp *a = &g_apps[i];
        if (!a->used) continue;

        if (a->proc &&
            (a->proc->state == PROC_EXITED || a->proc->state == PROC_FAULTED)) {
            int faulted = (a->proc->state == PROC_FAULTED);
            kserial_puts("[GUI-PE] app ");
            kserial_puts(faulted ? "crashed" : "exited");
            kserial_puts(" pid=");
            kserial_dec32((uint32_t)a->proc->pid);
            kserial_puts(" paints=");
            kserial_dec32(a->paints);
            kserial_puts("\r\n");
            process_destroy(a->proc);
            a->proc = 0;
            a->window_open = 0;
            g_host_owner = -1;
            gui_external_close();
            pe_release(a);
            continue;
        }

        if (a->closing) {
            /* 已经请求关闭：继续给时间片让应用收尾，超时则强杀。 */
            if (a->close_t0 && net_now_ms() - a->close_t0 > GUI_PE_CLOSE_WAIT) {
                kserial_puts("[GUI-PE] close timeout, terminating pid=");
                kserial_dec32((uint32_t)(a->proc ? a->proc->pid : 0));
                kserial_puts("\r\n");
                if (a->proc) {
                    process_destroy(a->proc);
                    a->proc = 0;
                }
                pe_release(a);
                continue;
            }
            pe_run_slice(a);
            continue;
        }

        if (!a->window_open) {
            /* 还没开窗：继续给时间片，让它执行到 CreateWindowEx。 */
            pe_run_slice(a);
            continue;
        }

        /* 内容区只在"有事发生"时重画：有新事件（键/鼠标/尺寸）或距上次
         * 重画超过安全间隔。应用每帧重画整块内容区在 QEMU 的软件渲染下
         * 会白白吃掉帧预算，静态界面尤其明显。 */
        a->idle_frames++;
        if (a->evt_count > 0 || a->idle_frames >= 30u) {
            a->idle_frames = 0;
            gui_ext_invalidate();
        }
    }
}

/* ============================================================
 * 系统调用入口
 * ============================================================ */

int64_t gui_pe_sys_open(struct Process *p, uint64_t desc_va) {
    struct GuiPeApp *a = pe_find(p);
    if (!a) return SAYLTER_EINVAL;

    struct SaylterWinOpen d;
    if (!pe_user_read(p, desc_va, &d, (uint32_t)sizeof(d))) return SAYLTER_EINVAL;
    d.title[SAYLTER_GUI_TITLE_MAX - 1] = '\0';

    uint32_t w = d.width ? d.width : a->width;
    uint32_t h = d.height ? d.height : a->height;
    if (w < 240u) w = 240u;
    if (h < 160u) h = 160u;
    if (w > 1600u) w = 1600u;
    if (h > 1200u) h = 1200u;

    a->width = w;
    a->height = h;
    if (d.title[0]) pe_copy_str(a->title, d.title, SAYLTER_GUI_TITLE_MAX);

    a->window_open = 1;
    a->paints = 0;
    a->idle_frames = 0;
    g_host_owner = (int)(a - g_apps);
    a->evt_head = 0;
    a->evt_count = 0;

    kserial_puts("[GUI-PE] window \"");
    kserial_puts(a->title);
    kserial_puts("\" ");
    kserial_dec32(w);
    kserial_puts("x");
    kserial_dec32(h);
    kserial_puts("\r\n");

    if (!gui_external_open(a->title, (int)w, (int)h, &g_pe_host)) {
        a->window_open = 0;
        g_host_owner = -1;
        return SAYLTER_EINVAL;
    }
    return 1;
}

int64_t gui_pe_sys_draw(struct Process *p, uint64_t draw_va) {
    struct GuiPeApp *a = pe_find(p);
    if (!a) return SAYLTER_EINVAL;

    struct SaylterDraw d;
    if (!pe_user_read(p, draw_va, &d, (uint32_t)sizeof(d))) return SAYLTER_EINVAL;
    if (!a->window_open) return SAYLTER_EINVAL;

    uint32_t color = d.color & 0x00FFFFFFu;

    switch (d.op) {
    case SAYLTER_DRAW_FILL:
        if (d.w > 0 && d.h > 0) {
            gui_ext_fill_rect(d.x, d.y, d.w, d.h, color);
        }
        return 0;

    case SAYLTER_DRAW_FRAME:
        if (d.w > 0 && d.h > 0) {
            gui_ext_draw_frame(d.x, d.y, d.w, d.h, color);
        }
        return 0;

    case SAYLTER_DRAW_LINE:
        gui_ext_draw_line(d.x, d.y, d.w, d.h, color);
        return 0;

    case SAYLTER_DRAW_TEXT: {
        char s[SAYLTER_GUI_TEXT_MAX + 1];
        uint32_t n = d.text_len;
        if (n >= SAYLTER_GUI_TEXT_MAX) n = SAYLTER_GUI_TEXT_MAX - 1u;
        for (uint32_t i = 0; i < n; i++) s[i] = d.text[i];
        s[n] = '\0';
        gui_ext_draw_text(d.x, d.y, s, color);
        return 0;
    }

    default:
        return SAYLTER_EINVAL;
    }
}

int64_t gui_pe_sys_event(struct Process *p, uint64_t event_va) {
    struct GuiPeApp *a = pe_find(p);
    if (!a) return SAYLTER_EINVAL;

    struct SaylterGuiEvent ev;
    if (!pe_evt_pop(a, &ev)) return 0;
    if (!pe_user_write(p, event_va, &ev, (uint32_t)sizeof(ev))) {
        return SAYLTER_EINVAL;
    }
    return 1;
}

int64_t gui_pe_sys_state(struct Process *p, uint64_t state_va) {
    struct GuiPeApp *a = pe_find(p);
    if (!a) return SAYLTER_EINVAL;

    struct SaylterWinState st;
    for (uint32_t i = 0; i < sizeof(st); i++) ((uint8_t *)&st)[i] = 0;
    st.width = (int32_t)(a->window_open ? a->width : 0);
    st.height = (int32_t)(a->window_open ? a->height : 0);
    st.closing = a->closing ? 1u : 0u;
    st.focused = (a->window_open && gui_external_focused()) ? 1u : 0u;
    if (!pe_user_write(p, state_va, &st, (uint32_t)sizeof(st))) {
        return SAYLTER_EINVAL;
    }
    return 0;
}

int64_t gui_pe_sys_close(struct Process *p) {
    struct GuiPeApp *a = pe_find(p);
    if (!a) return SAYLTER_EINVAL;
    a->closing = 1;
    if (!a->close_t0) a->close_t0 = net_now_ms();
    a->window_open = 0;
    a->evt_head = 0;
    a->evt_count = 0;
    gui_external_close();
    return 0;
}

int64_t gui_pe_sys_cursor(struct Process *p, uint64_t shape) {
    struct GuiPeApp *a = pe_find(p);
    if (!a || !a->window_open) return SAYLTER_EINVAL;
    int s = (int)shape;
    if (s < 0 || s >= GUI_CURSOR_SHAPES) s = GUI_CURSOR_ARROW;
    gui_cursor_set_shape(s);
    return 0;
}
