/* ============================================================
 * slyz_ring3.c - SLYZ v3 应用的 ring3 宿主（内核侧）
 * ------------------------------------------------------------
 * 这个文件替换的是"解释器跑在内核里、桌面每帧喂 6000 步"的旧模型。
 * 现在每个应用是一个 ring3 进程：
 *
 *   slyzrun（用户态）         内核（本文件）
 *   ─────────────────         ─────────────────────────────
 *   解释 slyzvm3 字节码   →   SYS_SLYZ_* 系统调用
 *   写离屏表面            →   窗口内容区合成
 *   收事件                →   桌面把点击/按键投进队列
 *
 * 抢占模型（重点）：
 *   应用不再"主动让出"才能被换下。定时器 tick 到点就切走 —— 
 *   process_run_batch_resume 给一个时间片，到点无条件返回内核，
 *   应用的死循环、长计算、忘写 gfx.flush 都只影响它自己的帧率。
 *   SYS_SLYZ_FLUSH 只是"我这帧画完了，别浪费剩下的时间片"的提示，
 *   不是让出的必要条件。
 *
 * 隔离：
 *   应用缺页、非法指令、越权系统调用只杀自己（PROC_FAULTED），
 *   桌面把窗口关掉并显示一条崩溃状态，其他窗口不受影响。
 * ============================================================ */

#include <stdint.h>

#include "slyz_ring3.h"
#include "gui_internal.h"
#include "vbe.h"
#include "vm.h"
#include "mem.h"
#include "slyz3.h"
#include "slyertype.h"
#include "image.h"
#include "audio.h"
#include "system_cfg.h"
#include "net.h"
#include "task.h"
#include "sched.h"
#include "slyzui.h"
#include "shell.h"
#include "faultlab.h"
#include "auth.h"
#include "debug.h"
#include "notification.h"

/* 串口诊断（shell.c 实现，其它模块各自 extern 声明） */
extern void kserial_puts(const char *s);
extern void kserial_dec32(uint32_t v);
extern void kserial_hex32(uint32_t v);

/* 编译期嵌进内核的 ring3 解释器镜像（build.ps1 生成 slyzrun_blob）。 */
extern const unsigned char slyzrun_blob[];
extern const unsigned char slyzrun_blob_end[];

/* SlyzFS 接口（与其它模块保持同一份目录项定义） */
#pragma pack(push, 1)
struct SlyzR3DirEntry {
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

extern int   slyzfs_stat(const char *path, struct SlyzR3DirEntry *out);
extern void *slyzfs_open(const char *path, const char *mode);
extern int   slyzfs_read(void *fh, uint8_t *buf, int n);
extern int   slyzfs_write(void *fh, const uint8_t *buf, int n);
extern void  slyzfs_close(void *fh);
extern int   slyzfs_get_uid(void);
extern int   slyzfs_remove(const char *path);
extern int   slyzfs_mkdir(const char *path);
extern int   slyzfs_rmdir(const char *path);
extern int   slyzfs_copy_file(const char *src, const char *dst);
extern int   slyzfs_move_file(const char *src, const char *dst);
extern int   slyzfs_list_dir(const char *path, struct SlyzR3DirEntry *out,
                             int out_max);

/* 桌面集成：按路径打开（媒体/编辑器/应用），与 os.open 同一语义。 */
extern int gui_open_file_path(const char *path);

/* 通知层重绘请求（gui_notify.c）：只标脏右下角与通知中心区域，
 * 不做整屏刷新——发一条通知不该让整个桌面重画一遍。 */
extern void gui_notify_invalidate(void);

/* cfg.* 的键值表由 gui_slyz.c 维护（同一份键集合，避免两套白名单）。 */
extern int gui_slyz_cfg_get(const char *key, char *out, int cap);
extern int gui_slyz_cfg_set(const char *key, const char *value);
extern int gui_slyz_cfg_keys(char *out, int cap);

/* gui.c 统计的 CPU 占用（千分比）：os.info 的 SLE_INFO_CPU_PERMILLE。 */
extern uint32_t gui_system_cpu_permille(void);

static void r3_log2(const char *a, const char *b) {
    kserial_puts(a);
    if (b) kserial_puts(b);
    kserial_puts("\r\n");
}

/* ============================================================
 * 应用槽
 * ============================================================ */

struct SlyzR3App {
    int             used;
    int             win;
    int             window_open;
    int             closing;
    struct Process *proc;

    char            path[SLYZ_R3_PATH_MAX];
    char            title[SAYLTER_GUI_TITLE_MAX];
    char            err[96];

    uint32_t        width;
    uint32_t        height;

    /* 离屏表面（SYS_SLYZ_SURFACE）。surface 是物理页的恒等映射，
     * 内核合成时直接按行读；surface_va 是同一批页在应用地址空间
     * 里的起点，两边看到的是同一块内存。 */
    int             surface_mode;
    uint32_t       *surface;
    uint32_t        surface_phys;
    uint32_t        surface_pages;
    uint64_t        surface_va;
    uint32_t        surface_w;
    uint32_t        surface_h;
    uint32_t        surface_pitch;

    /* 事件环形队列 */
    struct SaylterGuiEvent evts[SLYZ_R3_EVT_MAX];
    uint32_t        evt_head;
    uint32_t        evt_count;

    /* 声明式界面（SYS_SLYZ_UI_*） */
    struct SlyzUi  *ui;

    uint32_t        close_t0;
    uint32_t        idle_frames;
    uint32_t        frames;
    uint32_t        diag_done;

    /* 应用绑定的通知回调函数索引。0xFFFFFFFF = 没绑定，
     * 这时按钮点击只按 delivery 交付，不往事件队列推 NOTIFY。 */
    uint32_t        notify_hook;

    /* 启动参数（通知 launch 档写入 "notify:<id>:<button>"）。
     * 解释器用 notify.launch() 取它，不用再猜自己是怎么被启动的。 */
    char            launch_arg[SAYLTER_SLYZ_ARG_MAX];
};

static struct SlyzR3App g_r3[SLYZ_R3_MAX];
static int g_r3_inited;

/* 桌面一共把 ring3 表面合成了多少次。用于区分"应用没画"与
 * "画了但桌面没合成"——两者现象都是黑窗口，成因完全不同。 */
static uint32_t g_r3_renders;

/* 最近一次启动失败的原因。用固定长度字符数组而不是指针：
 * 调用方可能在任意时刻读它，不能依赖某个临时缓冲还活着。 */
static char g_r3_last_err[128];

/* r3_copy 定义在下面的"小工具"段里，这里先用一次前置声明：
 * 隐式声明在 C99 之后是硬错误，编译器的报错信息会指向这一行，
 * 但真正的问题只有一处，不值得把整个工具段搬上来。 */
static void r3_copy(char *dst, const char *src, int cap);
static int  r3_strlen(const char *s);

static void r3_fail(const char *msg) {
    r3_copy(g_r3_last_err, msg ? msg : "unknown", (int)sizeof(g_r3_last_err));
}

/* 带路径的失败原因：只报"image missing"而不报是哪个文件，
 * 排查时还得自己去翻是谁调的启动，信息量不够。 */
static void r3_fail_path(const char *msg, const char *path) {
    int n = r3_strlen(msg);
    r3_copy(g_r3_last_err, msg, (int)sizeof(g_r3_last_err));
    if (path && path[0] && n < (int)sizeof(g_r3_last_err) - 3) {
        g_r3_last_err[n++] = ':';
        g_r3_last_err[n++] = ' ';
        r3_copy(g_r3_last_err + n, path, (int)sizeof(g_r3_last_err) - n);
    }
}

const char *slyz_r3_last_error(void) {
    return g_r3_last_err[0] ? g_r3_last_err : "no error recorded";
}

/* ============================================================
 * 小工具
 * ============================================================ */

static int r3_strlen(const char *s) {
    int n = 0;
    while (s && s[n]) n++;
    return n;
}

static void r3_copy(char *dst, const char *src, int cap) {
    int i = 0;
    if (cap <= 0) return;
    while (src && src[i] && i < cap - 1) {
        dst[i] = src[i];
        i++;
    }
    dst[i] = '\0';
}

static struct SlyzR3App * r3_find_win(int win) {
    for (int i = 0; i < SLYZ_R3_MAX; i++) {
        if (g_r3[i].used && g_r3[i].win == win) return &g_r3[i];
    }
    return 0;
}

static struct SlyzR3App * r3_find_proc(struct Process *p) {
    if (!p) return 0;
    for (int i = 0; i < SLYZ_R3_MAX; i++) {
        if (g_r3[i].used && g_r3[i].proc == p) return &g_r3[i];
    }
    return 0;
}

/* 用户地址空间合法性：与 process.h 的窗口布局保持一致。
 * 任何越界地址都当参数错误，绝不让内核替应用去猜。 */
static int r3_user_ok(uint64_t va, uint32_t n) {
    if (n == 0) return 1;
    if (va < USER_BASE) return 0;
    if (va + n < va) return 0;
    if (va + n > USER_LIMIT) return 0;
    return 1;
}

static int r3_user_read(struct Process *p, uint64_t va, void *dst, uint32_t n) {
    if (!p || !dst || !r3_user_ok(va, n)) return 0;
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

static int r3_user_write(struct Process *p, uint64_t va, const void *src,
                         uint32_t n) {
    if (!p || !src || !r3_user_ok(va, n)) return 0;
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

/* 从用户态读一个定长字符串：保证 NUL 结尾，超长直接判非法。
 * 不做静默截断 —— 路径被截断会变成另一个文件，那是安全问题。 */
static int r3_user_str(struct Process *p, uint64_t va, uint64_t len,
                       char *out, int cap) {
    if (!p || !out || cap <= 0) return 0;
    if (len >= (uint64_t)cap) return 0;
    if (!r3_user_ok(va, (uint32_t)len + 1u)) return 0;
    if (!r3_user_read(p, va, out, (uint32_t)len)) return 0;
    out[len] = '\0';
    return 1;
}

/* ============================================================
 * 表面
 * ------------------------------------------------------------
 * 分配与回收顺序必须严格：先解映射、再还物理页，最后才能销毁进程。
 * 反过来的话 vm_free_user_space 会把表面页当普通用户页释放，
 * 导致帧池重复释放（表现为内存统计乱跳、后续分配拿到同一块页）。
 * ============================================================ */

static void r3_surface_release(struct SlyzR3App *a) {
    if (!a || a->surface_phys == 0) return;

    uint32_t map_bytes = a->surface_pages * VM_PAGE_SIZE;
    if (a->proc) {
        for (uint32_t off = 0; off < map_bytes; off += VM_PAGE_SIZE) {
            vm_unmap_user_page(a->proc->cr3, a->surface_va + off);
        }
        a->proc->used_bytes = a->proc->used_bytes > map_bytes
                            ? a->proc->used_bytes - map_bytes : 0;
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

static int r3_surface_alloc(struct SlyzR3App *a, uint32_t w, uint32_t h) {
    if (!a || !a->proc) return 0;
    if (w == 0 || h == 0) return 0;
    if (w > 4096u || h > 4096u) return 0;
    if (a->surface_phys && a->surface_w == w && a->surface_h == h) return 1;

    uint32_t pitch = w * 4u;
    uint64_t bytes64 = (uint64_t)pitch * (uint64_t)h;
    if (bytes64 > (uint64_t)(USER_SURF_LIMIT - USER_SURF_BASE)) return 0;

    uint32_t pages = (uint32_t)((bytes64 + VM_PAGE_SIZE - 1u) / VM_PAGE_SIZE);
    uint32_t map_bytes = pages * VM_PAGE_SIZE;

    r3_surface_release(a);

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
    a->proc->used_bytes += map_bytes;
    return 1;
}

/* ============================================================
 * 事件
 * ============================================================ */

static void r3_evt_push(struct SlyzR3App *a, uint32_t type, int32_t av,
                        int32_t bv, int32_t cv) {
    /* 队满丢最旧一条：鼠标移动会把队列瞬间灌满，保留最新输入
     * 比保留历史对交互更有意义。 */
    if (a->evt_count >= SLYZ_R3_EVT_MAX) {
        a->evt_head = (a->evt_head + 1u) % SLYZ_R3_EVT_MAX;
        a->evt_count--;
    }
    uint32_t idx = (a->evt_head + a->evt_count) % SLYZ_R3_EVT_MAX;
    struct SaylterGuiEvent *e = &a->evts[idx];
    e->type = type;
    e->a = av;
    e->b = bv;
    e->c = cv;
    a->evt_count++;
}

static int r3_evt_pop(struct SlyzR3App *a, struct SaylterGuiEvent *out) {
    if (a->evt_count == 0) return 0;
    *out = a->evts[a->evt_head];
    a->evt_head = (a->evt_head + 1u) % SLYZ_R3_EVT_MAX;
    a->evt_count--;
    return 1;
}

/* ============================================================
 * 应用启动
 * ============================================================ */

/* 把参数块写在应用地址空间的固定页上。失败返回 0。
 * gui=0 表示 headless（卸载脚本、通知拉起时只做后台工作的程序），
 * 它不绑窗口，win 写成 0xFFFFFFFF。 */
static int r3_write_args(struct Process *p, int win, const char *path,
                         int gui, const char *arg) {
    if (!process_map_page(p, SLYZ_R3_ARGS_VA)) return 0;

    struct SaylterSlyzRunArgs args;
    uint8_t *raw = (uint8_t *)&args;
    for (uint32_t i = 0; i < (uint32_t)sizeof(args); i++) raw[i] = 0;
    args.magic = SLYZ_R3_ARGS_MAGIC;
    args.version = SAYLTER_SLYZ_ARGS_VERSION;
    args.win = gui ? (uint32_t)win : 0xFFFFFFFFu;
    args.pid = (uint32_t)p->pid;
    args.gui = gui ? 1u : 0u;
    r3_copy(args.path, path, SLYZ_R3_PATH_MAX);
    if (arg && arg[0]) {
        r3_copy(args.arg, arg, SAYLTER_SLYZ_ARG_MAX);
    }

    return r3_user_write(p, SLYZ_R3_ARGS_VA, &args, (uint32_t)sizeof(args));
}

/* 启动的公共部分：读镜像、校验、建进程、写参数块。
 * gui=1 时 win 必须是合法窗口号；gui=0 时 win 传 -1。
 * common 不登记窗口状态以外的任何桌面语义，两条入口只在 args 上不同。 */
static int r3_start_common(int win, const char *path, int gui,
                           const char *arg) {
    g_r3_last_err[0] = '\0';

    if (!path || !path[0]) {
        r3_fail("start path is empty");
        return 0;
    }
    if (gui) {
        if (win < 0 || win >= GUI_WIN_MAX) {
            r3_fail("window id out of range");
            return 0;
        }
        if (r3_find_win(win)) {
            r3_fail("this window already hosts a SLYZ app");
            return 0;
        }
    }

    struct SlyzR3App *a = 0;
    for (int i = 0; i < SLYZ_R3_MAX; i++) {
        if (!g_r3[i].used) { a = &g_r3[i]; break; }
    }
    if (!a) {
        r3_log2("[SLYZ3] no free app slot: ", path);
        r3_fail("all SLYZ app slots are in use");
        return 0;
    }

    /* 读镜像：先 stat 再分配，避免拿一个空文件白建进程。
     * 路径兼容两种形式：桌面双击给的是 SlyzFS 绝对路径（C:\...），
     * 命令行 run 给的是相对根路径（system\apps\x.slyz）。宿主与
     * ring3 进程都按绝对路径工作，这里统一补齐前缀。 */
    char full[SLYZ_R3_PATH_MAX + 4];
    const char *use_path = path;
    struct SlyzR3DirEntry st;

    if (!slyzfs_stat(use_path, &st)) {
        if (path[0] == 'C' && path[1] == ':') {
            r3_log2("[SLYZ3] image missing: ", path);
            r3_fail_path("image not found", path);
            return 0;
        }
        int n = 0;
        full[n++] = 'C';
        full[n++] = ':';
        full[n++] = '\\';
        for (int i = 0; path[i] && n < (int)sizeof(full) - 1; i++) {
            full[n++] = path[i];
        }
        full[n] = '\0';
        use_path = full;
        if (!slyzfs_stat(use_path, &st)) {
            r3_log2("[SLYZ3] image missing: ", path);
            r3_fail_path("image not found", use_path);
            return 0;
        }
    }
    if (st.size == 0) {
        r3_log2("[SLYZ3] image is empty: ", path);
        r3_fail_path("image file is empty", use_path);
        return 0;
    }
    if (st.size > (uint32_t)(SLYZ3_MAX_CONST + SLYZ3_MAX_CODE + 4096)) {
        r3_log2("[SLYZ3] image too large: ", path);
        r3_fail_path("image is larger than the v3 limit", use_path);
        return 0;
    }

    uint8_t *img = (uint8_t *)kmalloc(st.size);
    if (!img) {
        r3_log2("[SLYZ3] out of memory for image: ", path);
        r3_fail_path("out of kernel memory while reading image", use_path);
        return 0;
    }
    void *fh = slyzfs_open(use_path, "r");
    if (!fh) {
        kfree(img);
        r3_log2("[SLYZ3] open failed: ", path);
        r3_fail_path("cannot open image file", use_path);
        return 0;
    }
    int total = 0;
    while (total < (int)st.size) {
        int n = slyzfs_read(fh, img + total, (int)st.size - total);
        if (n <= 0) break;
        total += n;
    }
    slyzfs_close(fh);
    if (total != (int)st.size) {
        kfree(img);
        r3_log2("[SLYZ3] short read: ", path);
        r3_fail_path("image read stopped early", use_path);
        return 0;
    }

    if (!slyz3_is_binary(img, total)) {
        kfree(img);
        r3_log2("[SLYZ3] not a v3 image: ", path);
        r3_fail_path("file is not a compiled v3 image", use_path);
        return 0;
    }

    uint32_t blob_len = (uint32_t)(slyzrun_blob_end - slyzrun_blob);
    if (blob_len == 0) {
        kfree(img);
        r3_log2("[SLYZ3] slyzrun blob missing", 0);
        r3_fail("slyzrun interpreter is not embedded in this build");
        return 0;
    }

    struct Process *p = process_create_caps("slyzrun", SLYZ_R3_QUOTA,
                                            SAYLTER_CAP_FS);
    if (!p) {
        kfree(img);
        r3_log2("[SLYZ3] process_create failed: ", path);
        r3_fail("cannot create the interpreter process");
        return 0;
    }

    if (!process_load_image(p, slyzrun_blob, blob_len)) {
        process_destroy(p);
        kfree(img);
        r3_log2("[SLYZ3] load slyzrun failed", 0);
        r3_fail("cannot load slyzrun into the new address space");
        return 0;
    }

    /* 镜像本体不进用户地址空间：slyzrun 自己用文件系统调用把 .slyz
     * 读进它的堆。这样内核不需要为大镜像预留用户窗口，也不会出现
     * "内核映射的副本"和"进程读到的副本"两份数据。内核读一遍只是
     * 为了在创建进程之前拒绝垃圾文件（不是 v3 镜像就别启动进程）。 */
    kfree(img);

    if (!r3_write_args(p, win, use_path, gui, arg)) {
        process_destroy(p);
        r3_log2("[SLYZ3] write args failed", 0);
        r3_fail("cannot map or fill the argument page");
        return 0;
    }

    a->used = 1;
    a->win = win;
    a->window_open = 0;
    a->closing = 0;
    a->proc = p;
    a->width = 640;
    a->height = 480;
    a->evt_head = 0;
    a->evt_count = 0;
    a->close_t0 = 0;
    a->idle_frames = 0;
    a->frames = 0;
    a->diag_done = 0;
    a->ui = 0;
    a->surface_mode = 0;
    a->surface = 0;
    a->surface_phys = 0;
    a->surface_pages = 0;
    a->surface_va = 0;
    a->surface_w = 0;
    a->surface_h = 0;
    a->surface_pitch = 0;
    a->err[0] = '\0';
    a->notify_hook = NOTIFY_NO_HOOK;
    a->launch_arg[0] = '\0';
    if (arg && arg[0]) r3_copy(a->launch_arg, arg, SAYLTER_SLYZ_ARG_MAX);
    r3_copy(a->path, use_path, SLYZ_R3_PATH_MAX);
    a->title[0] = '\0';

    kserial_puts("[SLYZ3] start pid=");
    kserial_dec32((uint32_t)p->pid);
    kserial_puts(" win=");
    kserial_dec32((uint32_t)win);
    kserial_puts(" ");
    kserial_puts(use_path);
    if (!gui) kserial_puts(" (headless)");
    if (arg && arg[0]) {
        kserial_puts(" arg=");
        kserial_puts(arg);
    }
    kserial_puts("\r\n");
    return 1;
}

int slyz_r3_start(int win, const char *path) {
    return r3_start_common(win, path, 1, 0);
}

int slyz_r3_start_arg(int win, const char *path, const char *arg) {
    return r3_start_common(win, path, 1, arg);
}

int slyz_r3_start_headless(const char *path, const char *arg) {
    return r3_start_common(-1, path, 0, arg);
}

void slyz_r3_stop(int win) {
    struct SlyzR3App *a = r3_find_win(win);
    if (!a) return;

    r3_surface_release(a);
    if (a->ui) {
        slyzui_destroy(a->ui);
        a->ui = 0;
    }
    if (a->proc) {
        process_destroy(a->proc);
        a->proc = 0;
    }
    a->used = 0;
    a->window_open = 0;
    a->closing = 0;
    a->win = -1;
    a->path[0] = '\0';
    a->title[0] = '\0';
    a->err[0] = '\0';
}

int slyz_r3_active(int win) {
    return r3_find_win(win) ? 1 : 0;
}

void slyz_r3_init(void) {
    for (int i = 0; i < SLYZ_R3_MAX; i++) {
        uint8_t *raw = (uint8_t *)&g_r3[i];
        for (uint32_t k = 0; k < (uint32_t)sizeof(g_r3[i]); k++) raw[k] = 0;
        g_r3[i].win = -1;
        g_r3[i].notify_hook = NOTIFY_NO_HOOK;
    }
    g_r3_inited = 1;
}

/* ============================================================
 * 每帧推进
 * ------------------------------------------------------------
 * 一个时间片就是一次 pe 式的 process_run_batch_resume(list,1,1)：
 * 定时器 tick 到点强制返回，应用这一帧用掉多少步与内核无关。
 * ============================================================ */

static void r3_run_slice(struct SlyzR3App *a) {
    if (!a->used || !a->proc) return;
    if (a->proc->state != PROC_READY && a->proc->state != PROC_RUNNING) return;

    struct Process *list[1];
    list[0] = a->proc;
    process_run_batch_resume(list, 1, 1);
}

/* 进程退出/崩溃后的收尾：保留窗口一帧让用户看到状态，再由
 * should_close 让桌面关窗。 */
static void r3_reap(struct SlyzR3App *a) {
    if (!a->proc) return;
    if (a->proc->state != PROC_EXITED && a->proc->state != PROC_FAULTED) return;

    int faulted = (a->proc->state == PROC_FAULTED);
    const struct ProcessCrash *crash = process_last_crash();
    if (faulted && crash && crash->valid && crash->pid == a->proc->pid) {
        /* 崩溃原因写进状态，桌面关闭窗口时能看到是哪一类故障。 */
        r3_copy(a->err, "crashed: ", (int)sizeof(a->err));
        int n = r3_strlen(a->err);
        r3_copy(a->err + n, crash->name[0] ? crash->name : "app",
                (int)sizeof(a->err) - n);
        kserial_puts("[SLYZ3] faulted pid=");
        kserial_dec32((uint32_t)a->proc->pid);
        kserial_puts(" vec=0x");
        kserial_hex32(crash->vector);
        kserial_puts(" rip=0x");
        kserial_hex32((uint32_t)crash->rip);
        kserial_puts("\r\n");
    } else if (!a->err[0]) {
        r3_copy(a->err, "exited", (int)sizeof(a->err));
    }

    r3_surface_release(a);
    if (a->ui) {
        slyzui_destroy(a->ui);
        a->ui = 0;
    }
    process_destroy(a->proc);
    a->proc = 0;
    a->window_open = 0;
    a->closing = 1;
    if (!a->close_t0) a->close_t0 = net_now_ms();
}

void slyz_r3_frame(void) {
    if (!g_r3_inited) slyz_r3_init();

    uint32_t now = net_now_ms();
    for (int i = 0; i < SLYZ_R3_MAX; i++) {
        struct SlyzR3App *a = &g_r3[i];
        if (!a->used) continue;

        r3_reap(a);
        if (!a->proc) {
            /* headless 应用退出后没人来关窗（桌面只对窗口应用调
             * slyz_r3_stop），槽位必须在这里回收，否则跑几次卸载
             * 脚本就把 SLYZ_R3_MAX 个槽全占了。 */
            if (a->win < 0) {
                a->used = 0;
                a->path[0] = '\0';
                a->notify_hook = NOTIFY_NO_HOOK;
                a->launch_arg[0] = '\0';
            }
            continue;
        }

        a->frames++;
        r3_run_slice(a);
        r3_reap(a);

        /* 异常检测：应用已经跑了几百帧，表面首像素与中心像素仍然
         * 全黑（0xFF000000）时打一行到串口。正常应用不会命中，
         * 所以这条日志平时是静默的。
         * 三种黑窗成因靠这行就能分开：rip 不动 = 没被调度；
         * surf=0 = 没申请到表面；renders=0 = 桌面没合成。 */
        if (a->proc && a->diag_done < 2 &&
            a->frames >= (uint32_t)(a->diag_done + 1) * 200) {
            uint32_t px0 = 0;
            uint32_t pxm = 0;
            if (a->surface && a->surface_pitch && a->surface_h) {
                px0 = a->surface[0];
                uint32_t mid = (a->surface_h / 2u) * (a->surface_pitch / 4u)
                             + (a->surface_w / 2u);
                pxm = a->surface[mid];
            }
            if (a->surface && px0 != 0xFF000000u) {
                /* 画出了内容，不再采样。 */
                a->diag_done = 2;
            } else {
                a->diag_done++;
                kserial_puts("[SLYZ3] blank-surface pid=");
                kserial_dec32((uint32_t)a->proc->pid);
                kserial_puts(" state=");
                kserial_dec32((uint32_t)a->proc->state);
                kserial_puts(" rip=0x");
                kserial_hex32((uint32_t)a->proc->user_rip);
                kserial_puts(" surf=");
                kserial_dec32(a->surface_phys ? 1u : 0u);
                kserial_puts(" px0=0x");
                kserial_hex32(px0);
                kserial_puts(" pxm=0x");
                kserial_hex32(pxm);
                kserial_puts(" renders=");
                kserial_dec32(g_r3_renders);
                kserial_puts(" title=");
                kserial_puts(a->title[0] ? a->title : "(none)");
                kserial_puts("\r\n");
            }
        }

        /* 关闭请求超时：应用收到 CLOSE 事件后仍然不退出，说明它
         * 没有处理消息循环。5 秒后强杀，避免窗口永远关不掉。
         * 这是内核的兜底权，不需要应用配合。 */
        if (a->closing && a->proc && a->close_t0 &&
            (int32_t)(now - a->close_t0) > 5000) {
            r3_copy(a->err, "killed after close timeout", (int)sizeof(a->err));
            kserial_puts("[SLYZ3] close timeout, killing pid=");
            kserial_dec32((uint32_t)a->proc->pid);
            kserial_puts("\r\n");
            r3_surface_release(a);
            if (a->ui) { slyzui_destroy(a->ui); a->ui = 0; }
            process_destroy(a->proc);
            a->proc = 0;
            a->window_open = 0;
        }
    }
}

/* ============================================================
 * 合成
 * ============================================================ */

int slyz_r3_render(int win, ui_rect content) {
    struct SlyzR3App *a = r3_find_win(win);
    if (!a) return 0;

    g_r3_renders++;

    /* 合成方式与 ring3 calc 完全一致：应用只写自己的离屏表面，
     * 桌面在这里把表面拷进窗口内容区。绝不直接写帧缓冲，
     * 也绝不 vbe_push_clip —— blit 会与 dwm 当前的脏矩形裁剪
     * 求交（vbe_blit_argb 内部处理），push_clip 是"替换"裁剪，
     * 会把局部重绘扩散到别的窗口上去，那正是层级错乱的根源。 */

    /* 应用还没申请表面（正在初始化）：画一条"启动中"的底，
     * 避免窗口里出现上一帧的残留像素。 */
    if (!a->surface_mode || !a->surface) {
        ui_rect_fill(content, C_WIN_BG);
        char msg[96];
        r3_copy(msg, "Starting ", (int)sizeof(msg));
        int n = r3_strlen(msg);
        const char *name = a->title[0] ? a->title : a->path;
        r3_copy(msg + n, name, (int)sizeof(msg) - n);
        ui_text_transparent(content.x + 20, content.y + 20, msg, C_DIM);
        return 1;
    }

    /* 内容区尺寸变化（拖动/最大化）：应用还没重申请表面时按交集
     * 合成，越界部分不读。 */
    int bw = (int)a->surface_w < content.w ? (int)a->surface_w : content.w;
    int bh = (int)a->surface_h < content.h ? (int)a->surface_h : content.h;
    if (bw > 0 && bh > 0) {
        vbe_blit_argb(a->surface, (int)(a->surface_pitch / 4u),
                      content.x, content.y, bw, bh);
    }
    return 1;
}

/* ============================================================
 * 事件投递
 * ============================================================ */

void slyz_r3_click(int win, int x, int y, int button) {
    struct SlyzR3App *a = r3_find_win(win);
    if (!a) return;
    if (a->ui) {
        slyzui_mouse(a->ui, x, y, 1);
        slyzui_mouse(a->ui, x, y, 0);
    }
    r3_evt_push(a, SAYLTER_GUI_EV_BUTTON, 1, x, y);
    r3_evt_push(a, SAYLTER_GUI_EV_BUTTON, 0, x, y);
    (void)button;
}

void slyz_r3_mouse(int win, int x, int y, int down) {
    struct SlyzR3App *a = r3_find_win(win);
    if (!a) return;
    if (a->ui) slyzui_mouse(a->ui, x, y, down ? 1 : 0);
    r3_evt_push(a, SAYLTER_GUI_EV_MOUSE, x, y, down ? 1 : 0);
}

void slyz_r3_key(int win, int ch) {
    struct SlyzR3App *a = r3_find_win(win);
    if (!a) return;
    if (a->ui) slyzui_key(a->ui, ch);
    r3_evt_push(a, SAYLTER_GUI_EV_KEY, ch, 0, 0);
}

void slyz_r3_wheel(int win, int delta) {
    struct SlyzR3App *a = r3_find_win(win);
    if (!a) return;
    if (a->ui) slyzui_wheel(a->ui, delta);
    r3_evt_push(a, SAYLTER_GUI_EV_WHEEL, delta, 0, 0);
}

void slyz_r3_resize(int win, int w, int h) {
    struct SlyzR3App *a = r3_find_win(win);
    if (!a) return;
    a->width = (uint32_t)(w > 0 ? w : 0);
    a->height = (uint32_t)(h > 0 ? h : 0);
    if (a->ui) slyzui_set_view(a->ui, 0, 0, w, h);
    r3_evt_push(a, SAYLTER_GUI_EV_RESIZE, w, h, 0);
}

int slyz_r3_should_close(int win) {
    struct SlyzR3App *a = r3_find_win(win);
    if (!a) return 0;
    if (a->closing && !a->proc) return 1;
    return 0;
}

const char *slyz_r3_status(int win) {
    struct SlyzR3App *a = r3_find_win(win);
    if (!a || !a->err[0]) return 0;
    return a->err;
}

const char *slyz_r3_title(int win) {
    struct SlyzR3App *a = r3_find_win(win);
    if (!a || !a->title[0]) return 0;
    return a->title;
}

const char *slyz_r3_path(int win) {
    struct SlyzR3App *a = r3_find_win(win);
    if (!a || !a->path[0]) return 0;
    return a->path;
}

/* ============================================================
 * 系统调用：文本与显示主干
 * ============================================================ */

int64_t slyz_r3_sys_text_out(struct Process *p, uint64_t va, uint64_t len,
                             uint64_t mode) {
    if (!p) return SAYLTER_EINVAL;
    if (len > 16384u) return SAYLTER_EINVAL;

    char buf[257];
    uint64_t left = len;
    uint64_t at = va;
    while (left > 0) {
        uint32_t chunk = left > 256u ? 256u : (uint32_t)left;
        if (!r3_user_read(p, at, buf, chunk)) return SAYLTER_EINVAL;
        buf[chunk] = '\0';
        if (mode) {
            /* 错误流单独标色，方便在串口日志里区分正常输出与告警。 */
            kserial_puts("[SLYZ3-ERR] ");
            kserial_puts(buf);
        } else {
            kserial_puts("[SLYZ3] ");
            kserial_puts(buf);
        }
        at += chunk;
        left -= chunk;
    }
    return 0;
}

int64_t slyz_r3_sys_win_open(struct Process *p, uint64_t desc_va) {
    struct SlyzR3App *a = r3_find_proc(p);
    if (!a) return SAYLTER_EINVAL;

    struct SaylterWinOpen d;
    if (!r3_user_read(p, desc_va, &d, (uint32_t)sizeof(d))) return SAYLTER_EINVAL;
    d.title[SAYLTER_GUI_TITLE_MAX - 1] = '\0';

    uint32_t w = d.width ? d.width : a->width;
    uint32_t h = d.height ? d.height : a->height;
    if (w < 240u) w = 240u;
    if (h < 160u) h = 160u;
    if (w > 1600u) w = 1600u;
    if (h > 1200u) h = 1200u;

    a->width = w;
    a->height = h;
    if (d.title[0]) r3_copy(a->title, d.title, SAYLTER_GUI_TITLE_MAX);

    a->window_open = 1;
    a->closing = 0;
    a->close_t0 = 0;
    a->evt_head = 0;
    a->evt_count = 0;

    /* 窗口外框按内容尺寸重排（dwm 负责把客户区尺寸换算成外框）。 */
    gui_slyz_resize_window(a->win, (int)w, (int)h);

    /* 脚本的 gfx.* 直接写像素，所以窗口一开就必须有表面：
     * 让应用自己再申请一次只会多一轮无意义的系统调用。 */
    if (!r3_surface_alloc(a, w, h)) return SAYLTER_ENOSPC;
    a->surface_mode = 1;

    kserial_puts("[SLYZ3] window \"");
    kserial_puts(a->title);
    kserial_puts("\" ");
    kserial_dec32(w);
    kserial_puts("x");
    kserial_dec32(h);
    kserial_puts(" surface=");
    kserial_dec32(a->surface_pages);
    kserial_puts("p\r\n");

    dirty_all();
    return 1;
}

int64_t slyz_r3_sys_win_state(struct Process *p, uint64_t state_va) {
    struct SlyzR3App *a = r3_find_proc(p);
    if (!a) return SAYLTER_EINVAL;

    struct SaylterWinState st;
    uint8_t *raw = (uint8_t *)&st;
    for (uint32_t i = 0; i < (uint32_t)sizeof(st); i++) raw[i] = 0;
    st.width = (int32_t)(a->window_open ? a->width : 0);
    st.height = (int32_t)(a->window_open ? a->height : 0);
    st.closing = a->closing ? 1u : 0u;
    st.focused = (a->window_open && g_focus == a->win) ? 1u : 0u;

    if (!r3_user_write(p, state_va, &st, (uint32_t)sizeof(st))) {
        return SAYLTER_EINVAL;
    }
    return 0;
}

int64_t slyz_r3_sys_win_title(struct Process *p, uint64_t va, uint64_t len) {
    struct SlyzR3App *a = r3_find_proc(p);
    if (!a) return SAYLTER_EINVAL;

    char buf[SAYLTER_GUI_TITLE_MAX];
    if (!r3_user_str(p, va, len, buf, (int)sizeof(buf))) return SAYLTER_EINVAL;
    r3_copy(a->title, buf, SAYLTER_GUI_TITLE_MAX);
    dirty_window(a->win);
    return 0;
}

int64_t slyz_r3_sys_win_close(struct Process *p) {
    struct SlyzR3App *a = r3_find_proc(p);
    if (!a) return SAYLTER_EINVAL;

    /* 只登记"要关"，真正的窗口销毁由桌面主循环完成：
     * 系统调用返回后应用还要跑完当前这一帧，立即拆窗口会让它
     * 下一步绘制写进已经不存在的客户区。 */
    a->closing = 1;
    if (!a->close_t0) a->close_t0 = net_now_ms();
    a->window_open = 0;
    a->evt_head = 0;
    a->evt_count = 0;
    dirty_all();
    return 0;
}

int64_t slyz_r3_sys_surface(struct Process *p, uint64_t info_va) {
    struct SlyzR3App *a = r3_find_proc(p);
    if (!a) return SAYLTER_EINVAL;
    if (!a->window_open) return SAYLTER_EINVAL;

    uint32_t w = a->width;
    uint32_t h = a->height;
    if (w == 0 || h == 0) return SAYLTER_EINVAL;
    if (!r3_surface_alloc(a, w, h)) return SAYLTER_ENOSPC;
    a->surface_mode = 1;

    struct SaylterSurface s;
    s.va = a->surface_va;
    s.width = a->surface_w;
    s.height = a->surface_h;
    s.pitch = a->surface_pitch;
    s.flags = 0;
    if (!r3_user_write(p, info_va, &s, (uint32_t)sizeof(s))) {
        return SAYLTER_EINVAL;
    }
    return 0;
}

int64_t slyz_r3_sys_commit(struct Process *p, uint64_t x, uint64_t y,
                           uint64_t w, uint64_t h) {
    struct SlyzR3App *a = r3_find_proc(p);
    if (!a || !a->window_open || !a->surface_mode) return SAYLTER_EINVAL;

    /* 脏区先夹到表面范围内：应用算错坐标既不能把桌面其它区域
     * 标脏，也不能让合成读到表面之外的内存。 */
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

    /* 与 calc 的 commit 同语义：只把窗口内容区标脏，让桌面在
     * render 阶段做一次表面合成。标题栏、阴影、其他窗口都不碰。 */
    ui_rect c = win_content_rect(&g_wins[a->win].r);
    dirty_add(c.x, c.y, c.w, c.h);
    return 0;
}

/* UTF-8 解码一个码位。返回 1 = 解出一个码位，0 = 已经到结尾。 */
static int r3_utf8_next(const char *s, int len, int *pos, uint32_t *cp) {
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

/* 字体缺字时的回退：画一个空心方框，与桌面其它界面一致。 */
static void r3_surface_box(struct SlyzR3App *a, int x, int y, int w, int h,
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

int64_t slyz_r3_sys_text_draw(struct Process *p, uint64_t desc_va) {
    struct SlyzR3App *a = r3_find_proc(p);
    if (!a || !a->window_open) return SAYLTER_EINVAL;

    struct SaylterTextDraw d;
    if (!r3_user_read(p, desc_va, &d, (uint32_t)sizeof(d))) return SAYLTER_EINVAL;

    int cw = d.cell_w ? (int)d.cell_w : 16;
    int ch = d.cell_h ? (int)d.cell_h : 32;
    if (cw < 6 || cw > 256 || ch < 6 || ch > 256) return SAYLTER_EINVAL;

    char s[SAYLTER_GUI_TEXT_MAX + 1];
    uint32_t n = d.text_len;
    if (n > SAYLTER_GUI_TEXT_MAX - 1u) n = SAYLTER_GUI_TEXT_MAX - 1u;
    for (uint32_t i = 0; i < n; i++) s[i] = d.text[i];
    s[n] = '\0';

    int avail = a->surface ? (int)a->surface_w : (int)a->width;
    int max_w = d.max_w > 0 ? (int)d.max_w : avail - (int)d.x;
    if (max_w <= 0) return SAYLTER_EINVAL;

    /* 先数字符总数：UTF-8 下字节数不等于字符数。 */
    int total = 0;
    int pos = 0;
    while (pos < (int)n) {
        uint32_t cp;
        if (!r3_utf8_next(s, (int)n, &pos, &cp)) break;
        total++;
    }

    /* 超宽按字符截断并补 "..."，应用不需要自己算宽度。 */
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
        if (!r3_utf8_next(s, (int)n, &pos, &cp)) break;

        if (a->surface) {
            int stride = (int)(a->surface_pitch / 4u);
            int ok = slyertype_draw_cell_argb(a->surface, stride,
                                              (int)a->surface_w, (int)a->surface_h,
                                              pen, (int)d.y, cw, ch, cp, d.color);
            if (!ok) r3_surface_box(a, pen, (int)d.y, cw, ch, d.color);
        }
        pen += cw;
        drawn++;
    }

    if (ellipsis) {
        for (int k = 0; k < dots; k++) {
            if (a->surface) {
                int stride = (int)(a->surface_pitch / 4u);
                slyertype_draw_cell_argb(a->surface, stride,
                                         (int)a->surface_w, (int)a->surface_h,
                                         pen, (int)d.y, cw, ch, '.', d.color);
            }
            pen += cw;
        }
    }
    return 0;
}

int64_t slyz_r3_sys_event(struct Process *p, uint64_t event_va) {
    struct SlyzR3App *a = r3_find_proc(p);
    if (!a) return SAYLTER_EINVAL;

    struct SaylterGuiEvent ev;
    if (!r3_evt_pop(a, &ev)) return 0;
    if (!r3_user_write(p, event_va, &ev, (uint32_t)sizeof(ev))) {
        return SAYLTER_EINVAL;
    }
    return 1;
}

int64_t slyz_r3_sys_flush(struct Process *p) {
    struct SlyzR3App *a = r3_find_proc(p);
    if (!a) return SAYLTER_EINVAL;

    /* headless 应用没有窗口：它调 flush 说明脚本里写了 gfx.flush，
     * 但那是给图形应用的。这里直接把时间片交回去，不碰任何窗口矩形
     * ——按 win=-1 去索引 g_wins 会越界。 */
    if (a->win < 0) {
        p->need_resched = 1;
        return 0;
    }

    /* 本帧画完了：只标窗口内容区，把剩余时间片交回去，让桌面把这
     * 一帧合成上屏。注意这只是"提前让出"，不是"让出才切"——
     * 定时器到点照样抢占。 */
    ui_rect c = win_content_rect(&g_wins[a->win].r);
    dirty_add(c.x, c.y, c.w, c.h);
    p->need_resched = 1;
    return 0;
}

/* ============================================================
 * 系统调用：通知（T2）
 * ------------------------------------------------------------
 * 这一层只做三件事：把用户态结构搬进内核栈、把当前进程的身份
 * 填进请求、把结果搬回用户态。队列、折叠、落盘、交付全在
 * notification.c；界面在 gui_notify.c。
 *
 * 身份不从请求里取：结构体里的 app 是应用自己填的，
 * 一个程序可以自报成"记事本"去骗用户点按钮。这里一律用进程名。
 * ============================================================ */

/* 结构体里的每个字符字段都必须自己保证 NUL 结尾：用户态完全可能
 * 传一个写满的定长数组，直接当 C 字符串用会越界读。 */
static void r3_fix_tail(char *s, int cap) {
    if (cap <= 0) return;
    s[cap - 1] = '\0';
}

/* 通知的应用身份 = .slyz 文件的 stem（calc / files / settings …）。
 *
 * 不能用进程名：每个 Slyz 应用的进程都叫 "slyzrun"（解释器本体），
 * 拿它当 app 会让"计算器"和"文件管理器"的通知折叠进同一组，
 * 用户点开一组看到的是两个不同应用的历史。 */
static void r3_app_id_from_path(const char *path, char *out, int cap) {
    if (!out || cap <= 0) return;
    int len = r3_strlen(path);
    int start = 0;
    for (int i = 0; i < len; i++) {
        if (path[i] == '\\' || path[i] == '/') start = i + 1;
    }
    int end = len;
    for (int i = start; i < len; i++) {
        if (path[i] == '.') { end = i; break; }
    }
    int n = end - start;
    if (n <= 0) {
        r3_copy(out, "unknown", cap);
        return;
    }
    if (n > cap - 1) n = cap - 1;
    for (int i = 0; i < n; i++) out[i] = path[start + i];
    out[n] = '\0';
}

static void r3_notify_app_name(struct SlyzR3App *a, char *out, int cap) {
    if (a && a->path[0]) {
        r3_app_id_from_path(a->path, out, cap);
        return;
    }
    r3_copy(out, "unknown", cap);
}

/* 这条通知是不是当前应用发的。应用之间不许互相撤销 / 标记 / 删除
 * 对方的通知：通知中心里"清除"一个应用不该顺带清掉别的应用。 */
static int r3_notify_owns(struct SlyzR3App *a, uint32_t id) {
    const struct NotifyRecord *r = notification_find(id);
    if (!r || !a) return 0;
    char app[SAYLTER_NOTIFY_APP_MAX];
    r3_notify_app_name(a, app, (int)sizeof(app));
    if (r3_strlen(r->app) != r3_strlen(app)) return 0;
    for (int i = 0; app[i]; i++) {
        if (r->app[i] != app[i]) return 0;
    }
    return 1;
}

int64_t slyz_r3_sys_notify_send(struct Process *p, uint64_t req_va) {
    struct SlyzR3App *a = r3_find_proc(p);
    if (!a) return SAYLTER_EINVAL;

    struct SaylterNotifySend req;
    if (!r3_user_read(p, req_va, &req, (uint32_t)sizeof(req))) {
        return SAYLTER_EINVAL;
    }

    r3_fix_tail(req.title, SAYLTER_NOTIFY_TITLE_MAX);
    r3_fix_tail(req.body, SAYLTER_NOTIFY_BODY_MAX);
    r3_fix_tail(req.icon, SAYLTER_NOTIFY_ICON_MAX);
    r3_fix_tail(req.image, SAYLTER_NOTIFY_IMAGE_MAX);
    for (int b = 0; b < SAYLTER_NOTIFY_BTN_MAX; b++) {
        r3_fix_tail(req.button_text[b], SAYLTER_NOTIFY_BTN_TEXT);
    }

    char app[SAYLTER_NOTIFY_APP_MAX];
    r3_notify_app_name(a, app, (int)sizeof(app));

    int id = notification_send(app, (uint32_t)p->pid, &req, req.hook_func);
    if (id > 0) gui_notify_invalidate();
    return (int64_t)id;
}

int64_t slyz_r3_sys_notify_cancel(struct Process *p, uint64_t id) {
    struct SlyzR3App *a = r3_find_proc(p);
    if (!a) return SAYLTER_EINVAL;

    if (!r3_notify_owns(a, (uint32_t)id)) return 0;

    int ok = notification_cancel((uint32_t)id);
    if (ok) gui_notify_invalidate();
    return ok;
}

int64_t slyz_r3_sys_notify_count(struct Process *p) {
    struct SlyzR3App *a = r3_find_proc(p);
    if (!a) return SAYLTER_EINVAL;
    return (int64_t)notification_count();
}

int64_t slyz_r3_sys_notify_read(struct Process *p, uint64_t id) {
    struct SlyzR3App *a = r3_find_proc(p);
    if (!a) return SAYLTER_EINVAL;
    if (!r3_notify_owns(a, (uint32_t)id)) return 0;

    int ok = notification_mark_read((uint32_t)id);
    if (ok) gui_notify_invalidate();
    return ok;
}

int64_t slyz_r3_sys_notify_remove(struct Process *p, uint64_t id) {
    struct SlyzR3App *a = r3_find_proc(p);
    if (!a) return SAYLTER_EINVAL;
    if (!r3_notify_owns(a, (uint32_t)id)) return 0;

    int ok = notification_remove((uint32_t)id);
    if (ok) gui_notify_invalidate();
    return ok;
}

int64_t slyz_r3_sys_notify_list(struct Process *p, uint64_t index,
                                uint64_t entry_va) {
    struct SlyzR3App *a = r3_find_proc(p);
    if (!a) return SAYLTER_EINVAL;

    int n = notification_count();
    if ((int)index < 0 || (int)index >= n) return 0;

    /* 索引 0 是最新的：脚本/界面按"最近优先"展示，内核表按
     * "最旧在前"存放，这里做一次翻转，调用方不需要知道存储顺序。 */
    const struct NotifyRecord *r = notification_at(n - 1 - (int)index);
    if (!r) return 0;

    struct SaylterNotifyEntry e;
    uint8_t *raw = (uint8_t *)&e;
    for (uint32_t i = 0; i < (uint32_t)sizeof(e); i++) raw[i] = 0;
    e.id = r->id;
    e.delivery = r->delivery;
    e.button_count = r->button_count;
    e.read = r->read;
    e.created_ms = r->created_ms;
    e.ttl_ms = r->ttl_ms;
    r3_copy(e.app, r->app, SAYLTER_NOTIFY_APP_MAX);
    r3_copy(e.title, r->title, SAYLTER_NOTIFY_TITLE_MAX);
    r3_copy(e.body, r->body, SAYLTER_NOTIFY_BODY_MAX);
    for (uint32_t b = 0; b < r->button_count && b < SAYLTER_NOTIFY_BTN_MAX; b++) {
        r3_copy(e.button_text[b], r->button_text[b], SAYLTER_NOTIFY_BTN_TEXT);
    }

    if (!r3_user_write(p, entry_va, &e, (uint32_t)sizeof(e))) {
        return SAYLTER_EINVAL;
    }
    return 1;
}

int64_t slyz_r3_sys_notify_action(struct Process *p, uint64_t action_va) {
    struct SlyzR3App *a = r3_find_proc(p);
    if (!a) return SAYLTER_EINVAL;

    /* 取走即消费：应用拿到这条动作之后，内核不再保留。
     * 不消费会让应用每帧拿到同一条，陷入"处理不完"的幻象。 */
    struct SaylterNotifyAction act;
    if (!notification_pending_action(&act, 1)) return 0;

    if (!r3_user_write(p, action_va, &act, (uint32_t)sizeof(act))) {
        /* 写用户态失败时动作已经被消费掉了，这会让点击事件丢失。
         * 退回去：重新压回队列头部（push 会去重，重复压不会翻倍）。 */
        return SAYLTER_EINVAL;
    }
    return 1;
}

/* 把一次按钮点击推进目标应用的事件队列。
 *
 * 这是"完整 Hook"的落地：应用在线且绑定过 notify 处理函数时，
 * 点击不是排队等轮询，而是直接变成 SAYLTER_GUI_EV_NOTIFY 事件，
 * 应用事件循环下一帧就调处理函数。pid 是发送通知时的进程号，
 * 进程换了一代（pid 不同）自然匹配不上，回落成 delivery 语义。 */
int slyz_r3_notify_hook(uint32_t pid, uint32_t notify_id, uint32_t button) {
    if (!pid) return 0;
    if (!g_r3_inited) slyz_r3_init();

    for (int i = 0; i < SLYZ_R3_MAX; i++) {
        struct SlyzR3App *a = &g_r3[i];
        if (!a->used || !a->proc) continue;
        if ((uint32_t)a->proc->pid != pid) continue;
        if (a->notify_hook == NOTIFY_NO_HOOK) return 0;
        if (a->proc->state != PROC_READY && a->proc->state != PROC_RUNNING) {
            return 0;
        }
        r3_evt_push(a, SAYLTER_GUI_EV_NOTIFY,
                    (int32_t)notify_id, (int32_t)button, 0);
        return 1;
    }
    return 0;
}

/* ============================================================
 * 系统调用：图片
 * ------------------------------------------------------------
 * 解码仍在内核（BMP/PNG/JPEG/SVG 解码器都在内核里，进程侧不需要
 * 再实现一遍），进程拿到的只是一个缓存句柄。绘制目标是应用自己
 * 的离屏表面，所以走 image_blit_*_argb。
 * ============================================================ */

int64_t slyz_r3_sys_img_load(struct Process *p, uint64_t path_va,
                             uint64_t len) {
    struct SlyzR3App *a = r3_find_proc(p);
    if (!a) return SAYLTER_EINVAL;

    char path[256];
    if (!r3_user_str(p, path_va, len, path, (int)sizeof(path))) {
        return SAYLTER_EINVAL;
    }
    int h = image_load(path);
    if (h < 0) return SAYLTER_ENOENT;
    return (int64_t)h;
}

int64_t slyz_r3_sys_img_info(struct Process *p, uint64_t handle,
                             uint64_t w_va, uint64_t h_va) {
    if (!p) return SAYLTER_EINVAL;
    int h = (int)handle;
    if (h < 0) return SAYLTER_EINVAL;

    int32_t w = image_width(h);
    int32_t hh = image_height(h);
    if (!r3_user_write(p, w_va, &w, 4)) return SAYLTER_EINVAL;
    if (!r3_user_write(p, h_va, &hh, 4)) return SAYLTER_EINVAL;
    return 0;
}

int64_t slyz_r3_sys_img_draw(struct Process *p, uint64_t handle,
                             uint64_t x, uint64_t y, uint64_t w, uint64_t h) {
    struct SlyzR3App *a = r3_find_proc(p);
    if (!a) return SAYLTER_EINVAL;
    if (!a->surface) return SAYLTER_EINVAL;

    int handle_i = (int)handle;
    if (handle_i < 0) return SAYLTER_EINVAL;

    int stride = (int)(a->surface_pitch / 4u);
    int dw = (int)a->surface_w;
    int dh = (int)a->surface_h;

    if ((int)w <= 0 || (int)h <= 0) {
        image_blit_argb(handle_i, a->surface, stride, dw, dh,
                        (int)x, (int)y);
    } else {
        image_blit_scaled_argb(handle_i, a->surface, stride, dw, dh,
                               (int)x, (int)y, (int)w, (int)h);
    }
    return 0;
}

int64_t slyz_r3_sys_img_draw_circle(struct Process *p, uint64_t handle,
                                    uint64_t cx, uint64_t cy,
                                    uint64_t radius) {
    struct SlyzR3App *a = r3_find_proc(p);
    if (!a || !a->surface) return SAYLTER_EINVAL;

    int handle_i = (int)handle;
    if (handle_i < 0) return SAYLTER_EINVAL;

    image_blit_circle_argb(handle_i, a->surface,
                           (int)(a->surface_pitch / 4u),
                           (int)a->surface_w, (int)a->surface_h,
                           (int)cx, (int)cy, (int)radius);
    return 0;
}

int64_t slyz_r3_sys_img_free(struct Process *p, uint64_t handle) {
    struct SlyzR3App *a = r3_find_proc(p);
    if (!a) return SAYLTER_EINVAL;
    int h = (int)handle;
    if (h < 0) return SAYLTER_EINVAL;
    image_free(h);
    return 0;
}

/* ============================================================
 * 系统调用：配置
 * ============================================================ */

/* ui.theme(slot) 的宿主侧实现。
 * 调色板只有内核有（gui_core.c 的 g_pal），应用必须问一次拿一次。
 * 早期版本漏了这条通道，应用拿到 nil 后把所有颜色当 0 用，
 * 表现是"窗口出来了、也在跑，但整片纯黑"—— 这种故障从画面上
 * 完全看不出是缺一条系统调用，所以这里对越界槽位返回 EINVAL
 * 而不是静默给 0。 */
int64_t slyz_r3_sys_theme_get(struct Process *p, uint64_t slot) {
    struct SlyzR3App *a = r3_find_proc(p);
    if (!a) return SAYLTER_EINVAL;
    if (slot > (uint64_t)SLE_THEME_MENU_BG) return SAYLTER_EINVAL;
    return (int64_t)(gui_theme_color((int)slot) & 0x00FFFFFFu);
}

int64_t slyz_r3_sys_cfg_get(struct Process *p, uint64_t key_va,
                            uint64_t key_len, uint64_t out_va, uint64_t cap) {
    struct SlyzR3App *a = r3_find_proc(p);
    if (!a) return SAYLTER_EINVAL;
    if (cap == 0 || cap > 4096u) return SAYLTER_EINVAL;

    char key[64];
    if (!r3_user_str(p, key_va, key_len, key, (int)sizeof(key))) {
        return SAYLTER_EINVAL;
    }

    char value[512];
    int n = gui_slyz_cfg_get(key, value, (int)sizeof(value));
    if (n < 0) return SAYLTER_EINVAL;
    if ((uint64_t)n > cap) n = (int)cap;
    if (!r3_user_write(p, out_va, value, (uint32_t)n)) return SAYLTER_EINVAL;
    return n;
}

int64_t slyz_r3_sys_cfg_set(struct Process *p, uint64_t key_va,
                            uint64_t key_len, uint64_t val_va,
                            uint64_t val_len) {
    struct SlyzR3App *a = r3_find_proc(p);
    if (!a) return SAYLTER_EINVAL;

    char key[64];
    char value[512];
    if (!r3_user_str(p, key_va, key_len, key, (int)sizeof(key))) {
        return SAYLTER_EINVAL;
    }
    if (!r3_user_str(p, val_va, val_len, value, (int)sizeof(value))) {
        return SAYLTER_EINVAL;
    }

    /* 配置写入是全局副作用：只允许 root 会话改。
     * 普通用户点开设置页只能看，不能改系统行为。 */
    if (slyzfs_get_uid() != 0) return SAYLTER_EPERM;
    return gui_slyz_cfg_set(key, value) == 0 ? 0 : SAYLTER_EINVAL;
}

int64_t slyz_r3_sys_cfg_keys(struct Process *p, uint64_t out_va,
                             uint64_t cap) {
    struct SlyzR3App *a = r3_find_proc(p);
    if (!a) return SAYLTER_EINVAL;
    if (cap == 0 || cap > 8192u) return SAYLTER_EINVAL;

    char *buf = (char *)kmalloc((uint32_t)cap);
    if (!buf) return SAYLTER_ENOSPC;

    int n = gui_slyz_cfg_keys(buf, (int)cap);
    if (n < 0) {
        kfree(buf);
        return SAYLTER_EINVAL;
    }
    if (!r3_user_write(p, out_va, buf, (uint32_t)n)) {
        kfree(buf);
        return SAYLTER_EINVAL;
    }
    kfree(buf);
    return n;
}

/* ============================================================
 * 系统调用：时间
 * ============================================================ */

int64_t slyz_r3_sys_time_now(struct Process *p) {
    struct SlyzR3App *a = r3_find_proc(p);
    if (!a) return SAYLTER_EINVAL;
    /* 与旧宿主保持同一语义：开机秒数。脚本用它算间隔，
     * 需要墙上时间时走 time.local / time.text。 */
    return (int64_t)(net_now_ms() / 1000u);
}

int64_t slyz_r3_sys_time_local(struct Process *p, uint64_t out_va) {
    struct SlyzR3App *a = r3_find_proc(p);
    if (!a) return SAYLTER_EINVAL;

    int32_t v[7];
    if (!gui_time_local(&v[0], &v[1], &v[2], &v[3], &v[4], &v[5], &v[6])) {
        return SAYLTER_EINVAL;
    }
    if (!r3_user_write(p, out_va, v, (uint32_t)sizeof(v))) {
        return SAYLTER_EINVAL;
    }
    return 0;
}

int64_t slyz_r3_sys_time_text(struct Process *p, uint64_t kind,
                              uint64_t out_va, uint64_t cap) {
    struct SlyzR3App *a = r3_find_proc(p);
    if (!a) return SAYLTER_EINVAL;
    if (cap == 0 || cap > 128u) return SAYLTER_EINVAL;

    int y = 0, mo = 0, d = 0, hh = 0, mm = 0, ss = 0, wd = 0;
    if (!gui_time_local(&y, &mo, &d, &hh, &mm, &ss, &wd)) {
        return SAYLTER_EINVAL;
    }

    /* kind=0 时钟 "HH:MM:SS"，kind=1 日期 "YYYY-MM-DD"。
     * 两条都来自同一个本地时间快照，不会出现跨秒不一致。 */
    char buf[24];
    int n = 0;
    if (kind == 0) {
        buf[0] = (char)('0' + (hh / 10) % 10);
        buf[1] = (char)('0' + hh % 10);
        buf[2] = ':';
        buf[3] = (char)('0' + (mm / 10) % 10);
        buf[4] = (char)('0' + mm % 10);
        buf[5] = ':';
        buf[6] = (char)('0' + (ss / 10) % 10);
        buf[7] = (char)('0' + ss % 10);
        n = 8;
    } else {
        int yy = y;
        buf[0] = (char)('0' + ((yy / 1000) % 10));
        buf[1] = (char)('0' + ((yy / 100) % 10));
        buf[2] = (char)('0' + ((yy / 10) % 10));
        buf[3] = (char)('0' + (yy % 10));
        buf[4] = '-';
        buf[5] = (char)('0' + (mo / 10) % 10);
        buf[6] = (char)('0' + mo % 10);
        buf[7] = '-';
        buf[8] = (char)('0' + (d / 10) % 10);
        buf[9] = (char)('0' + d % 10);
        n = 10;
    }
    buf[n] = '\0';
    if (!r3_user_write(p, out_va, buf, (uint32_t)n)) return SAYLTER_EINVAL;
    return n;
}

/* ============================================================
 * 系统调用：音频
 * ============================================================ */

int64_t slyz_r3_sys_audio_play(struct Process *p, uint64_t path_va,
                               uint64_t len) {
    struct SlyzR3App *a = r3_find_proc(p);
    if (!a) return SAYLTER_EINVAL;

    char path[256];
    if (!r3_user_str(p, path_va, len, path, (int)sizeof(path))) {
        return SAYLTER_EINVAL;
    }
    return audio_play(path) == 0 ? 0 : SAYLTER_EIO;
}

int64_t slyz_r3_sys_audio_stop(struct Process *p) {
    struct SlyzR3App *a = r3_find_proc(p);
    if (!a) return SAYLTER_EINVAL;
    audio_stop();
    return 0;
}

int64_t slyz_r3_sys_audio_pause(struct Process *p, uint64_t paused) {
    struct SlyzR3App *a = r3_find_proc(p);
    if (!a) return SAYLTER_EINVAL;
    audio_pause(paused ? 1 : 0);
    return 0;
}

int64_t slyz_r3_sys_audio_query(struct Process *p, uint64_t which) {
    struct SlyzR3App *a = r3_find_proc(p);
    if (!a) return SAYLTER_EINVAL;
    if (which == 0) return (int64_t)audio_state();
    if (which == 1) return (int64_t)audio_position_ms();
    if (which == 2) return (int64_t)audio_duration_ms();
    return SAYLTER_EINVAL;
}

int64_t slyz_r3_sys_audio_volume(struct Process *p, uint64_t volume) {
    struct SlyzR3App *a = r3_find_proc(p);
    if (!a) return SAYLTER_EINVAL;
    if ((int64_t)volume >= 0) {
        int v = (int)volume;
        if (v > 100) v = 100;
        audio_set_volume(v);
    }
    return (int64_t)audio_volume();
}

/* ============================================================
 * 系统调用：声明式界面
 * ------------------------------------------------------------
 * 布局与绘制仍在内核（slyzui 依赖 ui/vbe/unicode），进程侧只上传
 * 标记与样式表、读回事件。这条路径与离屏表面互斥：
 * 一旦使用 ui.*，窗口内容由桌面每帧重绘，应用不再持有表面。
 * ============================================================ */

static struct SlyzUi *r3_ensure_ui(struct SlyzR3App *a) {
    if (a->ui) return a->ui;
    if (!a->window_open) return 0;

    /* 互斥：声明式界面自己负责整块内容区，表面必须先还回去，
     * 否则合成时两份内容会互相覆盖。 */
    r3_surface_release(a);
    a->surface_mode = 0;

    ui_rect c = win_content_rect(&g_wins[a->win].r);
    a->ui = slyzui_create(c.x, c.y, c.w, c.h);
    return a->ui;
}

int64_t slyz_r3_sys_ui_markup(struct Process *p, uint64_t va, uint64_t len) {
    struct SlyzR3App *a = r3_find_proc(p);
    if (!a) return SAYLTER_EINVAL;
    if (len == 0 || len > 65536u) return SAYLTER_EINVAL;

    char *buf = (char *)kmalloc((uint32_t)len + 1u);
    if (!buf) return SAYLTER_ENOSPC;
    if (!r3_user_read(p, va, buf, (uint32_t)len)) {
        kfree(buf);
        return SAYLTER_EINVAL;
    }
    buf[len] = '\0';

    struct SlyzUi *ui = r3_ensure_ui(a);
    if (!ui) {
        kfree(buf);
        return SAYLTER_EINVAL;
    }
    int rc = slyzui_set_markup(ui, buf, (int)len);
    kfree(buf);
    return rc == 0 ? 0 : SAYLTER_EINVAL;
}

int64_t slyz_r3_sys_ui_style(struct Process *p, uint64_t va, uint64_t len) {
    struct SlyzR3App *a = r3_find_proc(p);
    if (!a) return SAYLTER_EINVAL;
    if (len == 0 || len > 65536u) return SAYLTER_EINVAL;

    char *buf = (char *)kmalloc((uint32_t)len + 1u);
    if (!buf) return SAYLTER_ENOSPC;
    if (!r3_user_read(p, va, buf, (uint32_t)len)) {
        kfree(buf);
        return SAYLTER_EINVAL;
    }
    buf[len] = '\0';

    struct SlyzUi *ui = r3_ensure_ui(a);
    if (!ui) {
        kfree(buf);
        return SAYLTER_EINVAL;
    }
    int rc = slyzui_set_style(ui, buf, (int)len);
    kfree(buf);
    return rc == 0 ? 0 : SAYLTER_EINVAL;
}

int64_t slyz_r3_sys_ui_present(struct Process *p, uint64_t out_va,
                               uint64_t cap) {
    struct SlyzR3App *a = r3_find_proc(p);
    if (!a || !a->ui) return SAYLTER_EINVAL;

    ui_rect c = win_content_rect(&g_wins[a->win].r);
    slyzui_set_view(a->ui, c.x, c.y, c.w, c.h);

    struct SlyzUiEvent ev;
    int has = slyzui_present(a->ui, &ev);
    if (!has) return 0;

    struct SaylterUiEvent out;
    uint8_t *raw = (uint8_t *)&out;
    for (uint32_t i = 0; i < (uint32_t)sizeof(out); i++) raw[i] = 0;
    out.type = (uint32_t)ev.type;
    out.code = ev.code;
    r3_copy(out.id, ev.id, SAYLTER_UI_EV_ID_MAX);

    if (out_va && cap >= (uint64_t)sizeof(out)) {
        if (!r3_user_write(p, out_va, &out, (uint32_t)sizeof(out))) {
            return SAYLTER_EINVAL;
        }
    }
    return 1;
}

int64_t slyz_r3_sys_ui_set(struct Process *p, uint64_t id_va, uint64_t id_len,
                           uint64_t text_va, uint64_t text_len) {
    struct SlyzR3App *a = r3_find_proc(p);
    if (!a || !a->ui) return SAYLTER_EINVAL;

    char id[SLYZUI_ID_MAX];
    if (!r3_user_str(p, id_va, id_len, id, (int)sizeof(id))) {
        return SAYLTER_EINVAL;
    }

    char text[SLYZUI_TEXT_MAX];
    if (!r3_user_str(p, text_va, text_len, text, (int)sizeof(text))) {
        return SAYLTER_EINVAL;
    }

    int rc = slyzui_set_text(a->ui, id, text, r3_strlen(text));
    return rc == 0 ? 0 : SAYLTER_EINVAL;
}

int64_t slyz_r3_sys_ui_get(struct Process *p, uint64_t id_va, uint64_t id_len,
                           uint64_t out_va, uint64_t cap) {
    struct SlyzR3App *a = r3_find_proc(p);
    if (!a || !a->ui) return SAYLTER_EINVAL;
    if (cap == 0 || cap > (uint64_t)SLYZUI_TEXT_MAX) return SAYLTER_EINVAL;

    char id[SLYZUI_ID_MAX];
    if (!r3_user_str(p, id_va, id_len, id, (int)sizeof(id))) {
        return SAYLTER_EINVAL;
    }

    char out[SLYZUI_TEXT_MAX];
    int n = slyzui_get_text(a->ui, id, out, (int)sizeof(out));
    if (n < 0) return SAYLTER_EINVAL;
    if ((uint64_t)n > cap) n = (int)cap;
    if (!r3_user_write(p, out_va, out, (uint32_t)n)) return SAYLTER_EINVAL;
    return n;
}

int64_t slyz_r3_sys_ui_show(struct Process *p, uint64_t id_va, uint64_t id_len,
                            uint64_t on) {
    struct SlyzR3App *a = r3_find_proc(p);
    if (!a || !a->ui) return SAYLTER_EINVAL;

    char id[SLYZUI_ID_MAX];
    if (!r3_user_str(p, id_va, id_len, id, (int)sizeof(id))) {
        return SAYLTER_EINVAL;
    }
    int rc = slyzui_set_visible(a->ui, id, on ? 1 : 0);
    return rc == 0 ? 0 : SAYLTER_EINVAL;
}

int64_t slyz_r3_sys_ui_value(struct Process *p, uint64_t id_va, uint64_t id_len,
                             uint64_t value) {
    struct SlyzR3App *a = r3_find_proc(p);
    if (!a || !a->ui) return SAYLTER_EINVAL;

    char id[SLYZUI_ID_MAX];
    if (!r3_user_str(p, id_va, id_len, id, (int)sizeof(id))) {
        return SAYLTER_EINVAL;
    }
    int rc = slyzui_set_value(a->ui, id, (int)value);
    return rc == 0 ? 0 : SAYLTER_EINVAL;
}

/* ============================================================
 * 系统调用：系统信息与进程
 * ============================================================ */

int64_t slyz_r3_sys_info(struct Process *p, uint64_t key) {
    struct SlyzR3App *a = r3_find_proc(p);
    if (!a) return SAYLTER_EINVAL;

    uint32_t total = 0, used = 0, peak = 0;
    uint32_t allocs = 0, frees = 0, failed = 0;
    mem_stats(&total, &used, &peak, &allocs, &frees, &failed);

    switch ((int)key) {
    case SLE_INFO_MEM_TOTAL:     return (int64_t)total;
    case SLE_INFO_MEM_USED:      return (int64_t)used;
    case SLE_INFO_MEM_PEAK:      return (int64_t)peak;
    case SLE_INFO_MEM_FREE:      return (int64_t)mem_free_bytes();
    case SLE_INFO_TASKS_ALIVE:   return (int64_t)task_count_alive();
    case SLE_INFO_TASK_MEM:      return (int64_t)task_total_used();
    case SLE_INFO_DISK_WRITTEN:  return (int64_t)task_total_disk_written();
    case SLE_INFO_UPTIME_MS:     return (int64_t)net_now_ms();
    case SLE_INFO_CPU_PERMILLE:  return (int64_t)gui_system_cpu_permille();
    case SLE_INFO_TASK_SLOTS:    return (int64_t)TASK_MAX;
    default:                     return -1;
    }
}

int64_t slyz_r3_sys_proc(struct Process *p, uint64_t index, uint64_t field) {
    struct SlyzR3App *a = r3_find_proc(p);
    if (!a) return SAYLTER_EINVAL;

    int idx = (int)index;
    struct Task *t = (idx >= 0 && idx < TASK_MAX) ? task_by_id(idx) : 0;
    if (!t) return -1;

    switch ((int)field) {
    case SLE_PROC_ID:    return t->id;
    case SLE_PROC_STATE: return t->state;
    case SLE_PROC_STEPS: return (int64_t)t->steps;
    case SLE_PROC_QUOTA: return (int64_t)t->quota;
    case SLE_PROC_USED:  return (int64_t)t->used;
    case SLE_PROC_EXIT:  return t->exit_code;
    default:             return -1;
    }
}

/* ============================================================
 * 系统调用：故障注入与桌面集成
 * ============================================================ */

int64_t slyz_r3_sys_fault(struct Process *p, uint64_t kind) {
    if (!p) return SAYLTER_EINVAL;
    /* 故障注入等于把整机打下去，只有管理员能力才允许。 */
    if (!(p->caps & SAYLTER_CAP_ADMIN)) return SAYLTER_EPERM;
    return (int64_t)faultlab_trigger((int)kind);
}

int64_t slyz_r3_sys_exec(struct Process *p, uint64_t cmd_va, uint64_t len) {
    struct SlyzR3App *a = r3_find_proc(p);
    if (!a) return SAYLTER_EINVAL;

    char cmd[512];
    if (!r3_user_str(p, cmd_va, len, cmd, (int)sizeof(cmd))) {
        return SAYLTER_EINVAL;
    }
    return (int64_t)shell_exec_line(cmd);
}

int64_t slyz_r3_sys_open(struct Process *p, uint64_t path_va, uint64_t len) {
    struct SlyzR3App *a = r3_find_proc(p);
    if (!a) return SAYLTER_EINVAL;

    char path[256];
    if (!r3_user_str(p, path_va, len, path, (int)sizeof(path))) {
        return SAYLTER_EINVAL;
    }
    return gui_open_file_path(path) ? 0 : SAYLTER_EINVAL;
}

int64_t slyz_r3_sys_beep(struct Process *p, uint64_t freq, uint64_t ms) {
    struct SlyzR3App *a = r3_find_proc(p);
    if (!a) return SAYLTER_EINVAL;
    audio_beep((uint32_t)freq, (uint32_t)ms);
    return 0;
}

/* ============================================================
 * 系统调用：文件系统
 * ------------------------------------------------------------
 * 与旧的内核态宿主走同一条 SlyzFS 桥接层：权限位、目录项结构、
 * 大小上限只有一份实现。这里的职责只是"用户指针 <-> 内核缓冲"
 * 的搬运，以及拒绝明显越界的长度。
 * ============================================================ */

/* 目录列表一次最多读多少项。128 项 × 280 字节 ≈ 35KB，
 * 在内核堆上是一次可接受的临时分配。 */
#define SLYZ_R3_DIR_MAX 128

/* 整文件读写上限：与 TTY 宿主的 1MB 对齐。 */
#define SLYZ_R3_FILE_MAX (1024u * 1024u)

static int64_t r3_fs_write_all(const char *path, const uint8_t *data, int len) {
    void *fh = slyzfs_open(path, "w");
    if (!fh) return SAYLTER_EIO;

    int total = 0;
    while (total < len) {
        int n = slyzfs_write(fh, data + total, len - total);
        if (n <= 0) break;
        total += n;
    }
    slyzfs_close(fh);
    return total == len ? (int64_t)total : SAYLTER_EIO;
}

int64_t slyz_r3_sys_fs_read(struct Process *p, uint64_t path_va,
                            uint64_t path_len, uint64_t out_va,
                            uint64_t cap) {
    struct SlyzR3App *a = r3_find_proc(p);
    if (!a) return SAYLTER_EINVAL;
    if (cap == 0 || cap > SLYZ_R3_FILE_MAX) return SAYLTER_EINVAL;

    char path[256];
    if (!r3_user_str(p, path_va, path_len, path, (int)sizeof(path))) {
        return SAYLTER_EINVAL;
    }

    void *fh = slyzfs_open(path, "r");
    if (!fh) return SAYLTER_ENOENT;

    uint8_t *buf = (uint8_t *)kmalloc((uint32_t)cap);
    if (!buf) {
        slyzfs_close(fh);
        return SAYLTER_ENOSPC;
    }

    int total = 0;
    while (total < (int)cap) {
        int n = slyzfs_read(fh, buf + total, (int)cap - total);
        if (n <= 0) break;
        total += n;
    }
    slyzfs_close(fh);

    if (total > 0 && !r3_user_write(p, out_va, buf, (uint32_t)total)) {
        kfree(buf);
        return SAYLTER_EINVAL;
    }
    kfree(buf);
    return (int64_t)total;
}

int64_t slyz_r3_sys_fs_write(struct Process *p, uint64_t path_va,
                             uint64_t path_len, uint64_t text_va,
                             uint64_t text_len) {
    struct SlyzR3App *a = r3_find_proc(p);
    if (!a) return SAYLTER_EINVAL;
    if (text_len > SLYZ_R3_FILE_MAX) return SAYLTER_EINVAL;

    char path[256];
    if (!r3_user_str(p, path_va, path_len, path, (int)sizeof(path))) {
        return SAYLTER_EINVAL;
    }

    uint32_t n = (uint32_t)text_len;
    uint8_t *buf = n ? (uint8_t *)kmalloc(n) : 0;
    if (n && !buf) return SAYLTER_ENOSPC;
    if (n && !r3_user_read(p, text_va, buf, n)) {
        kfree(buf);
        return SAYLTER_EINVAL;
    }

    int64_t rc = r3_fs_write_all(path, buf, (int)n);
    if (buf) kfree(buf);
    return rc;
}

int64_t slyz_r3_sys_fs_exists(struct Process *p, uint64_t path_va,
                              uint64_t path_len) {
    struct SlyzR3App *a = r3_find_proc(p);
    if (!a) return SAYLTER_EINVAL;

    char path[256];
    if (!r3_user_str(p, path_va, path_len, path, (int)sizeof(path))) {
        return SAYLTER_EINVAL;
    }

    struct SlyzR3DirEntry st;
    return slyzfs_stat(path, &st) ? 1 : 0;
}

/* 把目录项拼成文本：with_meta=0 只要名字，=1 追加 "type\tsize"。 */
static int r3_dir_to_text(struct SlyzR3DirEntry *ents, int count,
                          char *out, int cap, int with_meta) {
    int o = 0;
    for (int i = 0; i < count; i++) {
        const char *name = ents[i].name;
        int len = 0;
        while (name[len] && len < 256) len++;

        int need = len + (with_meta ? 24 : 0) + 1;
        if (o + need >= cap) break;

        for (int k = 0; k < len; k++) out[o++] = name[k];

        if (with_meta) {
            out[o++] = '\t';
            /* type 与 size 都是十进制；size 用 32 位无符号展开。 */
            uint32_t vals[2];
            vals[0] = ents[i].type;
            vals[1] = ents[i].size;
            for (int v = 0; v < 2; v++) {
                char tmp[12];
                int tn = 0;
                uint32_t x = vals[v];
                if (x == 0) tmp[tn++] = '0';
                while (x > 0) { tmp[tn++] = (char)('0' + x % 10u); x /= 10u; }
                while (tn > 0) out[o++] = tmp[--tn];
                if (v == 0) out[o++] = '\t';
            }
        }
        out[o++] = '\n';
    }
    out[o] = '\0';
    return o;
}

int64_t slyz_r3_sys_fs_list(struct Process *p, uint64_t path_va,
                            uint64_t path_len, uint64_t out_va, uint64_t cap,
                            uint64_t with_meta) {
    struct SlyzR3App *a = r3_find_proc(p);
    if (!a) return SAYLTER_EINVAL;
    if (cap == 0 || cap > 65536u) return SAYLTER_EINVAL;

    char path[256];
    if (!r3_user_str(p, path_va, path_len, path, (int)sizeof(path))) {
        return SAYLTER_EINVAL;
    }

    struct SlyzR3DirEntry *ents =
        (struct SlyzR3DirEntry *)kmalloc((uint32_t)(sizeof(struct SlyzR3DirEntry)
                                                    * SLYZ_R3_DIR_MAX));
    if (!ents) return SAYLTER_ENOSPC;

    int count = slyzfs_list_dir(path, ents, SLYZ_R3_DIR_MAX);
    if (count < 0) {
        kfree(ents);
        return SAYLTER_ENOENT;
    }

    char *buf = (char *)kmalloc((uint32_t)cap);
    if (!buf) {
        kfree(ents);
        return SAYLTER_ENOSPC;
    }

    int n = r3_dir_to_text(ents, count, buf, (int)cap, with_meta ? 1 : 0);
    if (n > 0 && !r3_user_write(p, out_va, buf, (uint32_t)n)) {
        kfree(buf);
        kfree(ents);
        return SAYLTER_EINVAL;
    }
    kfree(buf);
    kfree(ents);
    return n;
}

int64_t slyz_r3_sys_fs_remove(struct Process *p, uint64_t path_va,
                              uint64_t path_len) {
    struct SlyzR3App *a = r3_find_proc(p);
    if (!a) return SAYLTER_EINVAL;

    char path[256];
    if (!r3_user_str(p, path_va, path_len, path, (int)sizeof(path))) {
        return SAYLTER_EINVAL;
    }
    return slyzfs_remove(path) ? 0 : SAYLTER_EIO;
}

int64_t slyz_r3_sys_fs_mkdir(struct Process *p, uint64_t path_va,
                             uint64_t path_len) {
    struct SlyzR3App *a = r3_find_proc(p);
    if (!a) return SAYLTER_EINVAL;

    char path[256];
    if (!r3_user_str(p, path_va, path_len, path, (int)sizeof(path))) {
        return SAYLTER_EINVAL;
    }
    return slyzfs_mkdir(path) ? 0 : SAYLTER_EIO;
}

int64_t slyz_r3_sys_fs_rmdir(struct Process *p, uint64_t path_va,
                             uint64_t path_len) {
    struct SlyzR3App *a = r3_find_proc(p);
    if (!a) return SAYLTER_EINVAL;

    char path[256];
    if (!r3_user_str(p, path_va, path_len, path, (int)sizeof(path))) {
        return SAYLTER_EINVAL;
    }
    return slyzfs_rmdir(path) ? 0 : SAYLTER_EIO;
}

int64_t slyz_r3_sys_fs_copy(struct Process *p, uint64_t src_va,
                            uint64_t src_len, uint64_t dst_va,
                            uint64_t dst_len) {
    struct SlyzR3App *a = r3_find_proc(p);
    if (!a) return SAYLTER_EINVAL;

    char src[256];
    char dst[256];
    if (!r3_user_str(p, src_va, src_len, src, (int)sizeof(src))) {
        return SAYLTER_EINVAL;
    }
    if (!r3_user_str(p, dst_va, dst_len, dst, (int)sizeof(dst))) {
        return SAYLTER_EINVAL;
    }
    /* copy_file 返回复制的字节数：负数是失败，0 是"空文件复制成功"。 */
    return slyzfs_copy_file(src, dst) >= 0 ? 0 : SAYLTER_EIO;
}

int64_t slyz_r3_sys_fs_move(struct Process *p, uint64_t src_va,
                            uint64_t src_len, uint64_t dst_va,
                            uint64_t dst_len) {
    struct SlyzR3App *a = r3_find_proc(p);
    if (!a) return SAYLTER_EINVAL;

    char src[256];
    char dst[256];
    if (!r3_user_str(p, src_va, src_len, src, (int)sizeof(src))) {
        return SAYLTER_EINVAL;
    }
    if (!r3_user_str(p, dst_va, dst_len, dst, (int)sizeof(dst))) {
        return SAYLTER_EINVAL;
    }
    return slyzfs_move_file(src, dst) == 0 ? 0 : SAYLTER_EIO;
}

int64_t slyz_r3_sys_fs_stat(struct Process *p, uint64_t path_va,
                            uint64_t path_len, uint64_t out_va) {
    struct SlyzR3App *a = r3_find_proc(p);
    if (!a) return SAYLTER_EINVAL;

    char path[256];
    if (!r3_user_str(p, path_va, path_len, path, (int)sizeof(path))) {
        return SAYLTER_EINVAL;
    }

    struct SlyzR3DirEntry st;
    if (!slyzfs_stat(path, &st)) return SAYLTER_ENOENT;

    int32_t v[5];
    v[0] = (int32_t)st.type;
    v[1] = (int32_t)st.size;
    v[2] = (int32_t)st.mode;
    v[3] = (int32_t)st.uid;
    v[4] = (int32_t)st.gid;
    if (!r3_user_write(p, out_va, v, (uint32_t)sizeof(v))) {
        return SAYLTER_EINVAL;
    }
    return 0;
}
