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
#include "vbe.h"
#include "slyertype.h"
#include "saylter_syscall.h"

/* ONE window: 桌面只有一个 WIN_EXTERNAL。 */
#define GUI_PE_MAX        1
#define GUI_PE_EVT_MAX    64
#define GUI_PE_QUOTA      PROC_SVC_QUOTA
#define GUI_PE_CLOSE_WAIT 5000u   /* 请求关闭后等应用自己退出的上限 */

extern void kserial_puts(const char *s);
extern void kserial_dec32(uint32_t v);
extern void kserial_hex32(uint32_t v);

/* 与 src/include/slysfs.h 的 struct SlysDirEntry 逐字节一致（280 字节，
 * SlyzFS v2 模块 ABI）的目录项，这里只用到 size。 */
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

    /* ---- 离屏表面（SYS_WIN_SURFACE）：DX 式渲染 ----
     * surface 指向物理页的恒等映射，内核可直接按行读；
     * surface_va 是同一块内存在应用地址空间里的起点。
     * 两者指向同一批物理页，各自用于合成与写像素。 */
    int              surface_mode;   /* 1 = 应用自己写像素 */
    uint32_t        *surface;
    uint32_t         surface_phys;
    uint32_t         surface_pages;
    uint64_t         surface_va;
    uint32_t         surface_w;
    uint32_t         surface_h;
    uint32_t         surface_pitch;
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

/* ============================================================
 * 离屏表面（DX 式渲染）
 * ------------------------------------------------------------
 * 分配策略：
 *   物理页来自帧池的连续块（vm_alloc_phys_bytes），因此内核侧可以
 *   按行线性读取；同一块页逐页映射进应用地址空间的 USER_SURF_BASE，
 *   应用按 pitch 步进写像素。
 *
 * 回收顺序（很重要）：
 *   必须先 pe_surface_release 解除映射并归还物理页，再 process_destroy；
 *   否则 vm_free_user_space 会把表面页当成普通用户页释放，导致重复
 *   释放帧池页（表现为内存统计乱跳、后续分配拿到同一块页）。
 * ============================================================ */

static void pe_surface_release(struct GuiPeApp *a) {
    if (!a || a->surface_phys == 0) return;

    uint32_t map_bytes = a->surface_pages * VM_PAGE_SIZE;

    if (a->proc) {
        for (uint32_t off = 0; off < map_bytes; off += VM_PAGE_SIZE) {
            vm_unmap_user_page(a->proc->cr3, a->surface_va + off);
        }
        a->proc->used_bytes = a->proc->used_bytes > map_bytes
                            ? a->proc->used_bytes - map_bytes
                            : 0;
    }
    vm_free_phys_bytes(a->surface_phys, map_bytes);

    a->surface = 0;
    a->surface_phys = 0;
    a->surface_pages = 0;
    a->surface_va = 0;
    a->surface_w = 0;
    a->surface_h = 0;
    a->surface_pitch = 0;
}

/* 申请（或复用）内容区表面。尺寸不变时直接复用，应用不必每帧重建。 */
static int pe_surface_alloc(struct GuiPeApp *a, uint32_t w, uint32_t h) {
    if (!a || !a->proc) return 0;
    if (w == 0 || h == 0) return 0;
    /* 单窗口上限 4096x4096：再大就不是桌面窗口，而是全屏渲染，
     * 应该走 SYS_FB_MAP 的专用合成路径。 */
    if (w > 4096u || h > 4096u) return 0;

    if (a->surface_phys && a->surface_w == w && a->surface_h == h) return 1;

    uint32_t pitch = w * 4u;
    uint64_t bytes64 = (uint64_t)pitch * (uint64_t)h;
    if (bytes64 > (uint64_t)(USER_SURF_LIMIT - USER_SURF_BASE)) return 0;

    uint32_t pages = (uint32_t)((bytes64 + VM_PAGE_SIZE - 1u) / VM_PAGE_SIZE);
    uint32_t map_bytes = pages * VM_PAGE_SIZE;

    pe_surface_release(a);

    uint32_t phys = vm_alloc_phys_bytes(map_bytes);
    if (!phys) return 0;

    for (uint32_t off = 0; off < map_bytes; off += VM_PAGE_SIZE) {
        if (!vm_map_page(a->proc->cr3, USER_SURF_BASE + off, phys + off,
                         VM_MAP_PRESENT | VM_MAP_WRITE | VM_MAP_USER)) {
            for (uint32_t back = 0; back < off; back += VM_PAGE_SIZE) {
                vm_unmap_user_page(a->proc->cr3, USER_SURF_BASE + back);
            }
            vm_free_phys_bytes(phys, map_bytes);
            return 0;
        }
    }

    /* 清零：应用可能只画一部分，未写入的像素不能是上一轮的脏数据。 */
    uint8_t *raw = (uint8_t *)(uintptr_t)phys;
    for (uint32_t i = 0; i < map_bytes; i++) raw[i] = 0;

    a->surface = (uint32_t *)(uintptr_t)phys;
    a->surface_phys = phys;
    a->surface_pages = pages;
    a->surface_va = USER_SURF_BASE;
    a->surface_w = w;
    a->surface_h = h;
    a->surface_pitch = pitch;

    /* 表面计入进程配额：任务管理器的 MEMORY 列因此能看到真实占用。 */
    a->proc->used_bytes += map_bytes;
    return 1;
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
    a->surface_mode = 0;
    if (a->surface_phys) {
        /* 走到这里说明回收路径漏了 surface：此时进程已经销毁，
         * vm_free_user_space 已把表面页还给帧池，绝不能再 free 一次，
         * 只清零账目并留一条诊断。 */
        kserial_puts("[GUI-PE] surface leak guard\r\n");
        a->surface = 0;
        a->surface_phys = 0;
        a->surface_pages = 0;
        a->surface_va = 0;
        a->surface_w = 0;
        a->surface_h = 0;
        a->surface_pitch = 0;
    }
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
    struct GuiPeApp *a = pe_host_app();
    if (!a || !a->window_open) return;

    a->width = (uint32_t)w;
    a->height = (uint32_t)h;
    a->paints++;

    /* DX 式：应用已经把像素写好，桌面只做合成。
     * 尺寸不一致说明应用还没为新内容区重新申请表面，先按交集
     * 合成，避免越界读整块表面。 */
    if (a->surface_mode && a->surface) {
        int bw = w < (int)a->surface_w ? w : (int)a->surface_w;
        int bh = h < (int)a->surface_h ? h : (int)a->surface_h;
        if (bw > 0 && bh > 0) {
            vbe_blit_argb(a->surface, (int)(a->surface_pitch / 4u),
                          x, y, bw, bh);
        }
        return;
    }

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
     * 应用若无视请求，gui_pe_frame() 在超时后强杀。
     *
     * 这里绝不能调用 pe_run_slice：本函数既可能由桌面主循环调用，
     * 也可能由应用自己的 SYS_GUI_WIN_CLOSE 系统调用路径调用；
     * 后者正处于该进程的内核栈上，再嵌套 process_run_batch_resume
     * 会破坏调度上下文（表现为关闭窗口时内核 #GP 蓝屏）。
     * 时间片统一由 gui_pe_frame 在桌面帧里推进。 */
    a->window_open = 0;
    a->closing = 1;
    if (!a->close_t0) a->close_t0 = net_now_ms();
    pe_evt_push(a, SAYLTER_GUI_EV_CLOSE, 0, 0, 0);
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
    uint8_t *buf = (uint8_t *)kmalloc_tag(ent.size, "pe-image");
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
    /* 两种镜像共用同一套窗口宿主：
     *   "MZ" 开头 = Windows PE，由 pe_prepare_process 解析映射；
     *   其余 = 原生 ring3 扁平镜像，链接在 USER_BASE，入口即镜像起点。
     * 后者是为了让 SLYZ 生态之外的原生 GUI 程序也能在独立进程里跑，
     * 拿到与 PE 程序完全相同的地址空间隔离。 */
    uint64_t entry = 0;
    if (got >= 2u && buf[0] == 'M' && buf[1] == 'Z') {
        entry = pe_prepare_process(p, base, buf, got);
    } else if (process_load_image(p, buf, got)) {
        entry = USER_BASE;
    }
    kfree(buf);
    if (!entry) {
        process_destroy(p);
        printk("runexe: %s: load failed\n", base);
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
            /* 顺序不能反：表面页必须先解除映射并归还帧池，
             * 再销毁进程（process_destroy 会回收页表里的全部用户页）。 */
            pe_surface_release(a);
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
                    pe_surface_release(a);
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

        /* DX 式（离屏表面）：应用自己维护画面，桌面只在 render 阶段
         * 合成，因此时间片必须在这里给——不能指望 PAINT 回调再跑。
         * 有新事件时标脏内容区，让合成把最新像素上屏。 */
        if (a->surface_mode) {
            if (a->evt_count > 0) gui_ext_invalidate();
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

int64_t gui_pe_sys_surface(struct Process *p, uint64_t info_va) {
    struct GuiPeApp *a = pe_find(p);
    if (!a || !a->window_open) return SAYLTER_EINVAL;
    if (!pe_user_ok(info_va, (uint32_t)sizeof(struct SaylterSurface))) {
        return SAYLTER_EINVAL;
    }

    uint32_t w = a->width;
    uint32_t h = a->height;
    if (w == 0 || h == 0) return SAYLTER_EINVAL;
    if (!pe_surface_alloc(a, w, h)) return SAYLTER_ENOSPC;

    a->surface_mode = 1;

    struct SaylterSurface s;
    s.va = a->surface_va;
    s.width = a->surface_w;
    s.height = a->surface_h;
    s.pitch = a->surface_pitch;
    s.flags = 0;
    if (!pe_user_write(p, info_va, &s, (uint32_t)sizeof(s))) {
        return SAYLTER_EINVAL;
    }

    kserial_puts("[GUI-PE] surface ");
    kserial_dec32(a->surface_w);
    kserial_puts("x");
    kserial_dec32(a->surface_h);
    kserial_puts(" pages=");
    kserial_dec32(a->surface_pages);
    kserial_puts("\r\n");
    return 0;
}

int64_t gui_pe_sys_commit(struct Process *p, uint64_t x, uint64_t y,
                          uint64_t w, uint64_t h) {
    struct GuiPeApp *a = pe_find(p);
    if (!a || !a->window_open || !a->surface_mode) return SAYLTER_EINVAL;

    /* 脏区先夹到表面范围内：应用算错坐标既不能把桌面其它区域标脏，
     * 也不能让合成阶段读到表面之外的内存。 */
    int32_t dx = (int32_t)x;
    int32_t dy = (int32_t)y;
    int32_t dw = (int32_t)w;
    int32_t dh = (int32_t)h;
    if (dw <= 0 || dh <= 0) return 0;
    if (dx < 0) { dw += dx; dx = 0; }
    if (dy < 0) { dh += dy; dy = 0; }
    if (dx >= (int32_t)a->surface_w || dy >= (int32_t)a->surface_h) return 0;
    if (dx + dw > (int32_t)a->surface_w) dw = (int32_t)a->surface_w - dx;
    if (dy + dh > (int32_t)a->surface_h) dh = (int32_t)a->surface_h - dy;
    if (dw <= 0 || dh <= 0) return 0;

    gui_ext_invalidate();
    return 0;
}

/* UTF-8 解码一个码位。返回 1 = 解出一个码位，0 = 已经到结尾。 */
static int pe_utf8_next(const char *s, int len, int *pos, uint32_t *cp) {
    int i = *pos;
    if (i >= len) return 0;

    uint8_t c = (uint8_t)s[i];
    if (c < 0x80u) {
        *cp = c;
        *pos = i + 1;
        return 1;
    }

    int need;
    uint32_t v;
    if ((c & 0xE0u) == 0xC0u) { need = 1; v = c & 0x1Fu; }
    else if ((c & 0xF0u) == 0xE0u) { need = 2; v = c & 0x0Fu; }
    else if ((c & 0xF8u) == 0xF0u) { need = 3; v = c & 0x07u; }
    else { *cp = '?'; *pos = i + 1; return 1; }

    for (int k = 1; k <= need; k++) {
        if (i + k >= len) { *cp = '?'; *pos = i + 1; return 1; }
        uint8_t cc = (uint8_t)s[i + k];
        if ((cc & 0xC0u) != 0x80u) { *cp = '?'; *pos = i + 1; return 1; }
        v = (v << 6) | (uint32_t)(cc & 0x3Fu);
    }

    *cp = v;
    *pos = i + need + 1;
    return 1;
}

/* 表面上画一个空心方框：字体缺字时的回退，与桌面行为一致。 */
static void pe_surface_box(struct GuiPeApp *a, int x, int y, int w, int h,
                           uint32_t color) {
    if (!a->surface || w <= 0 || h <= 0) return;

    int stride = (int)(a->surface_pitch / 4u);
    uint32_t fg = 0xFF000000u | (color & 0x00FFFFFFu);

    for (int i = 0; i < w; i++) {
        int px = x + i;
        if (px < 0 || px >= (int)a->surface_w) continue;
        if (y >= 0 && y < (int)a->surface_h) a->surface[y * stride + px] = fg;
        int by = y + h - 1;
        if (by >= 0 && by < (int)a->surface_h) a->surface[by * stride + px] = fg;
    }
    for (int j = 0; j < h; j++) {
        int py = y + j;
        if (py < 0 || py >= (int)a->surface_h) continue;
        if (x >= 0 && x < (int)a->surface_w) a->surface[py * stride + x] = fg;
        int rx = x + w - 1;
        if (rx >= 0 && rx < (int)a->surface_w) a->surface[py * stride + rx] = fg;
    }
}

int64_t gui_pe_sys_text(struct Process *p, uint64_t desc_va) {
    struct GuiPeApp *a = pe_find(p);
    if (!a || !a->window_open) return SAYLTER_EINVAL;

    struct SaylterTextDraw d;
    if (!pe_user_read(p, desc_va, &d, (uint32_t)sizeof(d))) return SAYLTER_EINVAL;

    int cw = d.cell_w ? (int)d.cell_w : 16;
    int ch = d.cell_h ? (int)d.cell_h : 32;
    if (cw < 6 || cw > 256 || ch < 6 || ch > 256) return SAYLTER_EINVAL;

    char s[SAYLTER_GUI_TEXT_MAX + 1];
    uint32_t n = d.text_len;
    if (n > SAYLTER_GUI_TEXT_MAX - 1u) n = SAYLTER_GUI_TEXT_MAX - 1u;
    for (uint32_t i = 0; i < n; i++) s[i] = d.text[i];
    s[n] = '\0';

    int avail = (a->surface_mode && a->surface)
              ? (int)a->surface_w : (int)a->width;
    int max_w = d.max_w > 0 ? (int)d.max_w : avail - (int)d.x;
    if (max_w <= 0) return SAYLTER_EINVAL;

    /* 先数字符总数：UTF-8 下字节数不等于字符数。 */
    int total = 0;
    int pos = 0;
    while (pos < (int)n) {
        uint32_t cp;
        if (!pe_utf8_next(s, (int)n, &pos, &cp)) break;
        total++;
    }

    /* 超宽时按字符截断，尾部补 "..."，应用不需要自己算宽度。 */
    const int dots = 3;
    int fit = max_w / cw;
    int show = total;
    int ellipsis = 0;
    if (total > fit) {
        show = fit > dots ? fit - dots : fit;
        ellipsis = 1;
    }
    if (show < 0) show = 0;

    int text_px = (show + (ellipsis ? dots : 0)) * cw;
    int start = (int)d.x;
    if (d.align == 1) start = (int)d.x + (max_w - text_px) / 2;
    else if (d.align == 2) start = (int)d.x + max_w - text_px;
    if (start < 0) start = 0;

    int pen = start;
    int drawn = 0;
    pos = 0;
    while (drawn < show && pos < (int)n) {
        uint32_t cp;
        if (!pe_utf8_next(s, (int)n, &pos, &cp)) break;

        if (a->surface_mode && a->surface) {
            int stride = (int)(a->surface_pitch / 4u);
            int ok = slyertype_draw_cell_argb(a->surface, stride,
                                              (int)a->surface_w, (int)a->surface_h,
                                              pen, (int)d.y, cw, ch, cp, d.color);
            if (!ok) pe_surface_box(a, pen, (int)d.y, cw, ch, d.color);
        } else {
            /* 指令流模式：画到桌面 backbuffer 的窗口内容区里。 */
            int cx = 0, cy = 0, cwid = 0, chei = 0;
            if (gui_ext_content_bounds(&cx, &cy, &cwid, &chei)) {
                vbe_push_clip(cx, cy, cwid, chei);
                slyertype_draw_cell_buf(cx + pen, cy + (int)d.y,
                                        cw, ch, cp, d.color);
                vbe_pop_clip();
            }
        }
        pen += cw;
        drawn++;
    }

    if (ellipsis) {
        for (int k = 0; k < dots; k++) {
            if (a->surface_mode && a->surface) {
                int stride = (int)(a->surface_pitch / 4u);
                slyertype_draw_cell_argb(a->surface, stride,
                                         (int)a->surface_w, (int)a->surface_h,
                                         pen, (int)d.y, cw, ch, '.', d.color);
            } else {
                int cx = 0, cy = 0, cwid = 0, chei = 0;
                if (gui_ext_content_bounds(&cx, &cy, &cwid, &chei)) {
                    vbe_push_clip(cx, cy, cwid, chei);
                    slyertype_draw_cell_buf(cx + pen, cy + (int)d.y,
                                            cw, ch, '.', d.color);
                    vbe_pop_clip();
                }
            }
            pen += cw;
        }
    }

    /* 文字写进了表面：标脏让桌面下一次合成把它带上屏。 */
    if (a->surface_mode) gui_ext_invalidate();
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
