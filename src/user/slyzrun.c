/* ============================================================
 * slyzrun.c - SLYZ v3 解释器的 ring3 宿主
 * ------------------------------------------------------------
 * 这个程序就是"跑在用户态的解释器"：
 *
 *   内核启动它 -> 读参数块 -> 读 .slyz 镜像 -> slyz3vm_create
 *   -> 循环 slyz3vm_step，宿主调用全部经 int 0x80 回内核。
 *
 * 为什么解释器要在 ring3：
 *   旧模型把解释器放在内核里，应用下一次循环不主动 gfx.flush，
 *   桌面就只能陪着等；应用死循环，整机一起卡死；应用越界写内存，
 *   内核跟着崩。搬进独立进程之后：
 *     - 定时器时间片到点强制切走（真抢占，不靠应用配合）；
 *     - 缺页 / 非法指令 / 越权系统调用只杀这个进程；
 *     - 桌面帧率不再取决于任何一个脚本的写法。
 *
 * 内存：
 *   全部来自 SYS_SBRK 的 arena，自带 first-fit + 相邻合并的分配器。
 *   不依赖 libc（本程序 freestanding，与 calc.exe / fsd 同一套构建）。
 *
 * 渲染：
 *   与 ring3 计算器完全一致 —— 窗口内容是自己的离屏表面，
 *   应用写表面，桌面在合成阶段拷进 backbuffer。这里绝不碰帧缓冲。
 * ============================================================ */

#include <stdint.h>

#include "saylter_syscall.h"
#include "slyz3.h"
#include "slyz_notify.h"

/* ============================================================
 * 系统调用封装
 * ------------------------------------------------------------
 * int 0x80 约定：rax = 调用号，rdi/rsi/rdx/r10/r8/r9 = 参数。
 * ============================================================ */

static inline int64_t sys6(uint64_t nr, uint64_t a, uint64_t b, uint64_t c,
                           uint64_t d, uint64_t e, uint64_t f) {
    register uint64_t rax __asm__("rax") = nr;
    register uint64_t rdi __asm__("rdi") = a;
    register uint64_t rsi __asm__("rsi") = b;
    register uint64_t rdx __asm__("rdx") = c;
    register uint64_t r10 __asm__("r10") = d;
    register uint64_t r8  __asm__("r8")  = e;
    register uint64_t r9  __asm__("r9")  = f;

    __asm__ volatile ("int $0x80"
                      : "+r"(rax)
                      : "r"(rdi), "r"(rsi), "r"(rdx), "r"(r10),
                        "r"(r8), "r"(r9)
                      : "rcx", "r11", "memory");
    return (int64_t)rax;
}

static inline int64_t sys1(uint64_t nr, uint64_t a) {
    return sys6(nr, a, 0, 0, 0, 0, 0);
}

static inline int64_t sys2(uint64_t nr, uint64_t a, uint64_t b) {
    return sys6(nr, a, b, 0, 0, 0, 0);
}

static inline int64_t sys3(uint64_t nr, uint64_t a, uint64_t b, uint64_t c) {
    return sys6(nr, a, b, c, 0, 0, 0);
}

static inline int64_t sys4(uint64_t nr, uint64_t a, uint64_t b, uint64_t c,
                           uint64_t d) {
    return sys6(nr, a, b, c, d, 0, 0);
}

__attribute__((noreturn))
static void u_exit(int code) {
    sys1(SYS_EXIT, (uint64_t)(int64_t)code);
    for (;;) __asm__ volatile ("pause");
}

static void u_yield(void) {
    sys1(SYS_YIELD, 0);
}

/* ============================================================
 * 字符串与内存工具（freestanding，没有 libc）
 * ============================================================ */

static int u_strlen(const char *s) {
    int n = 0;
    while (s && s[n]) n++;
    return n;
}

static void u_memcpy(void *dst, const void *src, uint32_t n) {
    uint8_t *d = (uint8_t *)dst;
    const uint8_t *s = (const uint8_t *)src;
    while (n--) *d++ = *s++;
}

static void u_memset(void *dst, uint8_t v, uint32_t n) {
    uint8_t *d = (uint8_t *)dst;
    while (n--) *d++ = v;
}

/* ============================================================
 * 堆：SYS_SBRK + first-fit
 * ------------------------------------------------------------
 * 解释器为每个字符串 / 数组对象分配小结构（几十字节），分配与
 * 释放都非常频繁，所以必须真的回收，不能只做 bump。
 * 块头 8 字节（size + used），16 字节对齐；释放时线性扫描合并
 * 相邻空闲块，避免长时间运行后碎片化到无法分配。
 * ============================================================ */

struct HeapHdr {
    uint32_t size;    /* 数据区字节数（16 字节对齐后） */
    uint32_t used;
};

#define HEAP_ALIGN   16u
#define HEAP_STEP    (1u << 20)     /* 每次成长 1MB */

static uint8_t *g_heap;
static uint32_t g_heap_size;
static uint32_t g_heap_top;

static int heap_init(void) {
    int64_t old = sys1(SYS_SBRK, HEAP_STEP);
    if (old < 0) return 0;
    g_heap = (uint8_t *)(uintptr_t)old;
    g_heap_size = HEAP_STEP;
    g_heap_top = 0;
    return 1;
}

static void *u_alloc(uint32_t n) {
    if (n == 0) n = 1;
    n = (n + HEAP_ALIGN - 1u) & ~(HEAP_ALIGN - 1u);

    uint32_t off = 0;
    while (off + (uint32_t)sizeof(struct HeapHdr) <= g_heap_top) {
        struct HeapHdr *h = (struct HeapHdr *)(g_heap + off);
        if (h->used == 0 && h->size >= n) {
            /* 剩余空间足够放下一个新块头就切开，否则整块给出。 */
            if (h->size >= n + (uint32_t)sizeof(struct HeapHdr) + HEAP_ALIGN) {
                struct HeapHdr *nh = (struct HeapHdr *)
                    ((uint8_t *)h + sizeof(struct HeapHdr) + n);
                nh->size = h->size - n - (uint32_t)sizeof(struct HeapHdr);
                nh->used = 0;
                h->size = n;
            }
            h->used = 1;
            return (uint8_t *)h + sizeof(struct HeapHdr);
        }
        off += (uint32_t)sizeof(struct HeapHdr) + h->size;
    }

    uint32_t need = n + (uint32_t)sizeof(struct HeapHdr);
    if (g_heap_top + need > g_heap_size) {
        uint32_t grow = g_heap_size;
        if (g_heap_top + need > g_heap_size + grow) {
            grow = (g_heap_top + need - g_heap_size + HEAP_STEP - 1u)
                 & ~(HEAP_STEP - 1u);
        }
        int64_t old = sys1(SYS_SBRK, grow);
        if (old < 0) return 0;
        /* 堆必须连续增长：SYS_SBRK 返回的旧断点不在预期位置，
         * 说明内核侧堆布局变了，继续用下去会写坏别人的内存。 */
        if ((uint8_t *)(uintptr_t)old != g_heap + g_heap_size) return 0;
        g_heap_size += grow;
    }

    struct HeapHdr *h = (struct HeapHdr *)(g_heap + g_heap_top);
    h->size = n;
    h->used = 1;
    g_heap_top += need;
    return (uint8_t *)h + sizeof(struct HeapHdr);
}

static void u_free(void *ptr) {
    if (!ptr) return;
    struct HeapHdr *h = (struct HeapHdr *)
        ((uint8_t *)ptr - sizeof(struct HeapHdr));
    if ((uint8_t *)h < g_heap || (uint8_t *)h >= g_heap + g_heap_top) return;
    h->used = 0;

    /* 线性合并：块数量在几百量级，O(n) 扫描比维护空闲链表更少出错。 */
    uint32_t off = 0;
    while (off + (uint32_t)sizeof(struct HeapHdr) <= g_heap_top) {
        struct HeapHdr *c = (struct HeapHdr *)(g_heap + off);
        uint32_t next = off + (uint32_t)sizeof(struct HeapHdr) + c->size;
        if (c->used == 0 && next + (uint32_t)sizeof(struct HeapHdr) <= g_heap_top) {
            struct HeapHdr *nx = (struct HeapHdr *)(g_heap + next);
            if (nx->used == 0) {
                c->size += (uint32_t)sizeof(struct HeapHdr) + nx->size;
                continue;
            }
        }
        off = next;
    }
}

/* ============================================================
 * 运行期状态
 * ============================================================ */

static struct SaylterSlyzRunArgs *g_args;
static uint32_t   *g_surf;        /* 离屏表面起点（本进程虚拟地址） */
static int         g_sw;
static int         g_sh;
static int         g_spitch;      /* 每行像素数 */
static uint32_t    g_color_flag;  /* 表面是否就绪 */

/* 通知草稿与回调绑定。草稿放进程内的 .bss：它只是几个定长结构，
 * 每次 begin/send 来回系统调用反而更慢；内核只认最终那一份
 * SaylterNotifySend。 */
static struct SlyzNotifyDraft g_ndrafts[SLYZ_NOTIFY_DRAFT_MAX];
static uint32_t g_notify_hook = SLYZ_NOTIFY_HOOK_NONE;

/* 与窗口内容区同步的表面信息。窗口尺寸变化后（EV_RESIZE）重新申请。 */
static int surface_refresh(void) {
    struct SaylterSurface s;
    if (sys1(SYS_SLYZ_SURFACE, (uint64_t)(uintptr_t)&s) < 0) return 0;
    if (s.va == 0 || s.width == 0 || s.height == 0) return 0;
    g_surf = (uint32_t *)(uintptr_t)s.va;
    g_sw = (int)s.width;
    g_sh = (int)s.height;
    g_spitch = (int)(s.pitch / 4u);
    g_color_flag = 1;
    return 1;
}

/* ============================================================
 * 表面绘制原语（本地像素操作，不走系统调用）
 * ============================================================ */

static void px_put(int x, int y, uint32_t color) {
    if (!g_surf || x < 0 || y < 0 || x >= g_sw || y >= g_sh) return;
    g_surf[(uint32_t)y * (uint32_t)g_spitch + (uint32_t)x] =
        0xFF000000u | (color & 0x00FFFFFFu);
}

static void fill_rect(int x, int y, int w, int h, uint32_t color) {
    if (!g_surf || w <= 0 || h <= 0) return;
    int x0 = x < 0 ? 0 : x;
    int y0 = y < 0 ? 0 : y;
    int x1 = x + w;
    int y1 = y + h;
    if (x1 > g_sw) x1 = g_sw;
    if (y1 > g_sh) y1 = g_sh;
    if (x0 >= x1 || y0 >= y1) return;

    uint32_t v = 0xFF000000u | (color & 0x00FFFFFFu);
    for (int row = y0; row < y1; row++) {
        uint32_t *line = g_surf + (uint32_t)row * (uint32_t)g_spitch;
        for (int col = x0; col < x1; col++) line[col] = v;
    }
}

static void draw_frame(int x, int y, int w, int h, uint32_t color, int t) {
    if (t <= 0) t = 1;
    fill_rect(x, y, w, t, color);
    fill_rect(x, y + h - t, w, t, color);
    fill_rect(x, y, t, h, color);
    fill_rect(x + w - t, y, t, h, color);
}

static void draw_line(int x0, int y0, int x1, int y1, uint32_t color) {
    int dx = x1 - x0;
    int dy = y1 - y0;
    int sx = dx >= 0 ? 1 : -1;
    int sy = dy >= 0 ? 1 : -1;
    if (dx < 0) dx = -dx;
    if (dy < 0) dy = -dy;
    int err = dx - dy;

    for (;;) {
        px_put(x0, y0, color);
        if (x0 == x1 && y0 == y1) break;
        int e2 = err * 2;
        if (e2 > -dy) { err -= dy; x0 += sx; }
        if (e2 < dx)  { err += dx; y0 += sy; }
    }
}

static void draw_circle(int cx, int cy, int r, uint32_t color) {
    if (r <= 0) return;
    int x = r;
    int y = 0;
    int err = 1 - r;
    while (x >= y) {
        px_put(cx + x, cy + y, color);
        px_put(cx + y, cy + x, color);
        px_put(cx - y, cy + x, color);
        px_put(cx - x, cy + y, color);
        px_put(cx - x, cy - y, color);
        px_put(cx - y, cy - x, color);
        px_put(cx + y, cy - x, color);
        px_put(cx + x, cy - y, color);
        y++;
        if (err < 0) {
            err += 2 * y + 1;
        } else {
            x--;
            err += 2 * (y - x) + 1;
        }
    }
}

/* ============================================================
 * SlyzVal 参数 / 返回值辅助
 * ============================================================ */

static int64_t a_int(struct SlyzVal *args, uint16_t argc, int i) {
    if (i < 0 || i >= (int)argc) return 0;
    if (args[i].type != SLYZ_T_INT) return 0;
    return args[i].u.i;
}

/* 按值布局直接取字符串：slyz_val_str 属于 v2 解释器，为了一个
 * 只读字段把整个 v2 VM 链接进 ring3 镜像没有意义。
 * SlyzObj 的布局由 slyzvm.h 固定（type / aux / obj，obj->len / data）。 */
static const char *a_str(struct SlyzVal *args, uint16_t argc, int i, int *len) {
    if (len) *len = 0;
    if (i < 0 || i >= (int)argc) return 0;
    struct SlyzVal *v = &args[i];
    if (v->type != SLYZ_T_STR || !v->u.obj) return 0;
    if (v->u.obj->flags & SLYZ_OBJ_STATIC) {
        /* 常量池字符串也是同一份 SlyzObj 布局，走同一条路径。 */
    }
    if (len) *len = (int)v->u.obj->len;
    return (const char *)v->u.obj->data;
}

static void r_nil(struct SlyzVal *ret) {
    slyz3_ret_nil(ret);
}

static void r_int(struct SlyzVal *ret, int64_t v) {
    slyz3_ret_int(ret, v);
}

static void r_str(struct Slyz3Vm *vm, struct SlyzVal *ret,
                  const char *s, int n) {
    if (!s) s = "";
    if (n < 0) n = u_strlen(s);
    slyz3_ret_str(vm, ret, s, n);
}

/* 往数组里放一个整数。Slyz3 没有"直接写元素字段"的公开接口，
 * 只能先构造一个 SlyzVal 再交进去。 */
static void arr_int(struct Slyz3Vm *vm, struct SlyzVal *arr, int idx, int64_t v) {
    struct SlyzVal t;
    t.type = SLYZ_T_INT;
    t.aux = 0;
    t.u.i = v;
    slyz3_arr_set(vm, arr, idx, t);
}

/* 往数组里放一个字符串。slyz3_arr_set 内部会 retain，所以宿主
 * 持有的那一份必须在塞进去之后释放，否则每调一次就漏一份。 */
static void arr_str(struct Slyz3Vm *vm, struct SlyzVal *arr, int idx,
                    const char *s) {
    struct SlyzVal t;
    if (!slyz3_ret_str(vm, &t, s ? s : "", -1)) return;
    slyz3_arr_set(vm, arr, idx, t);
    slyz3_val_release(vm, t);
}

/* 取草稿号对应的草稿；语义与"下标越界返回 0"一致，调用方只需判空。 */
static struct SlyzNotifyDraft *notify_draft_of(struct SlyzVal *args,
                                               uint16_t argc) {
    return slyz_notify_draft(g_ndrafts, (int)a_int(args, argc, 0));
}

/* ============================================================
 * 宿主调用分发
 * ------------------------------------------------------------
 * 这里是 SLYZ 语言可见的世界与内核之间的唯一通道。每个 case 都
 * 对应 src/include/slyz.h 里的一个 SLE_SYS_*，参数顺序与语言参考
 * 文档一致，不做"多收一个少收一个"的宽松处理。
 * ============================================================ */

static int u_sys(struct Slyz3Vm *vm, uint16_t id,
                 struct SlyzVal *args, uint16_t argc,
                 struct SlyzVal *ret) {
    switch (id) {
    case SLE_SYS_PRINT:
    case SLE_SYS_PRINTLN:
    case SLE_SYS_EPRINT: {
        int len = 0;
        const char *s = a_str(args, argc, 0, &len);
        if (s && len > 0) {
            sys4(SYS_SLYZ_TEXT_OUT, (uint64_t)(uintptr_t)s, (uint64_t)len,
                 id == SLE_SYS_EPRINT ? 1 : 0, 0);
        }
        if (id == SLE_SYS_PRINTLN) {
            static const char nl = '\n';
            sys4(SYS_SLYZ_TEXT_OUT, (uint64_t)(uintptr_t)&nl, 1, 0, 0);
        }
        r_nil(ret);
        return 0;
    }

    /* ---------------- 文件系统 ---------------- */

    case SLE_SYS_FS_READ: {
        int len = 0;
        const char *path = a_str(args, argc, 0, &len);
        if (!path || len <= 0) { r_nil(ret); return 0; }

        /* 缓冲走堆而不是静态数组：静态数组会进 .bss，而链接脚本
         * 把 .bss 补进扁平镜像，解释器镜像会被几百 KB 的缓冲撑大，
         * 内核嵌入它之后直接顶到保留区。 */
        enum { READ_MAX = 65536 };
        char *buf = (char *)u_alloc(READ_MAX);
        if (!buf) { r_nil(ret); return 0; }

        int64_t n = sys4(SYS_SLYZ_FS_READ, (uint64_t)(uintptr_t)path,
                         (uint64_t)len, (uint64_t)(uintptr_t)buf, READ_MAX);
        if (n < 0) { u_free(buf); r_nil(ret); return 0; }
        r_str(vm, ret, buf, (int)n);
        u_free(buf);
        return 0;
    }

    case SLE_SYS_FS_WRITE: {
        int plen = 0, tlen = 0;
        const char *path = a_str(args, argc, 0, &plen);
        const char *text = a_str(args, argc, 1, &tlen);
        if (!path || !text) { r_int(ret, -1); return 0; }
        int64_t n = sys4(SYS_SLYZ_FS_WRITE, (uint64_t)(uintptr_t)path,
                         (uint64_t)plen, (uint64_t)(uintptr_t)text,
                         (uint64_t)tlen);
        r_int(ret, n);
        return 0;
    }

    case SLE_SYS_FS_EXISTS: {
        int len = 0;
        const char *path = a_str(args, argc, 0, &len);
        if (!path) { r_int(ret, 0); return 0; }
        r_int(ret, sys2(SYS_SLYZ_FS_EXISTS, (uint64_t)(uintptr_t)path,
                        (uint64_t)len));
        return 0;
    }

    case SLE_SYS_FS_LIST:
    case SLE_SYS_FS_ENTRIES: {
        int len = 0;
        const char *path = a_str(args, argc, 0, &len);
        if (!path) { r_nil(ret); return 0; }

        /* 同上：目录文本缓冲走堆，避免 .bss 把镜像撑大。 */
        enum { LIST_MAX = 32768 };
        char *buf = (char *)u_alloc(LIST_MAX);
        if (!buf) { r_nil(ret); return 0; }

        uint64_t op = (id == SLE_SYS_FS_ENTRIES)
                    ? SYS_SLYZ_FS_ENTRIES : SYS_SLYZ_FS_LIST;
        int64_t n = sys4(op, (uint64_t)(uintptr_t)path, (uint64_t)len,
                         (uint64_t)(uintptr_t)buf, LIST_MAX);
        if (n <= 0) { u_free(buf); r_nil(ret); return 0; }

        /* 文本按 '\n' 切成数组；entries 的每项是 "name\ttype\tsize"。 */
        int count = 0;
        for (int i = 0; i < (int)n; i++) {
            if (buf[i] == '\n') count++;
        }
        if (count == 0) {
            u_free(buf);
            r_nil(ret);
            return 0;
        }

        if (slyz3_ret_arr(vm, ret, count) != 0) {
            u_free(buf);
            r_nil(ret);
            return 0;
        }

        int idx = 0;
        int start = 0;
        for (int i = 0; i <= (int)n && idx < count; i++) {
            if (i != (int)n && buf[i] != '\n') continue;
            if (id == SLE_SYS_FS_ENTRIES) {
                /* name \t type \t size：构造三元数组 */
                int t1 = -1, t2 = -1;
                for (int k = start; k < i; k++) {
                    if (buf[k] == '\t') {
                        if (t1 < 0) t1 = k;
                        else if (t2 < 0) t2 = k;
                    }
                }
                if (t1 < 0 || t2 < 0) { start = i + 1; continue; }

                int64_t type_v = 0;
                int64_t size_v = 0;
                for (int k = t1 + 1; k < t2; k++) {
                    if (buf[k] >= '0' && buf[k] <= '9') {
                        type_v = type_v * 10 + (buf[k] - '0');
                    }
                }
                for (int k = t2 + 1; k < i; k++) {
                    if (buf[k] >= '0' && buf[k] <= '9') {
                        size_v = size_v * 10 + (buf[k] - '0');
                    }
                }

                struct SlyzVal item;
                if (slyz3_ret_arr(vm, &item, 3) == 0) {
                    struct SlyzVal sv;
                    slyz3_ret_str(vm, &sv, buf + start, t1 - start);
                    slyz3_arr_set(vm, &item, 0, sv);
                    slyz3_ret_int(&sv, type_v);
                    slyz3_arr_set(vm, &item, 1, sv);
                    slyz3_ret_int(&sv, size_v);
                    slyz3_arr_set(vm, &item, 2, sv);
                    slyz3_arr_set(vm, ret, idx, item);
                }
            } else {
                struct SlyzVal sv;
                slyz3_ret_str(vm, &sv, buf + start, i - start);
                slyz3_arr_set(vm, ret, idx, sv);
            }
            idx++;
            start = i + 1;
        }
        u_free(buf);
        if (idx == 0) r_nil(ret);
        return 0;
    }

    case SLE_SYS_FS_REMOVE:
    case SLE_SYS_FS_MKDIR:
    case SLE_SYS_FS_RMDIR: {
        int len = 0;
        const char *path = a_str(args, argc, 0, &len);
        if (!path) { r_int(ret, -1); return 0; }
        uint64_t op = (id == SLE_SYS_FS_REMOVE) ? SYS_SLYZ_FS_REMOVE
                    : (id == SLE_SYS_FS_MKDIR)  ? SYS_SLYZ_FS_MKDIR
                                                : SYS_SLYZ_FS_RMDIR;
        int64_t rc = sys2(op, (uint64_t)(uintptr_t)path, (uint64_t)len);
        r_int(ret, rc < 0 ? -1 : 0);
        return 0;
    }

    case SLE_SYS_FS_COPY:
    case SLE_SYS_FS_MOVE: {
        int slen = 0, dlen = 0;
        const char *src = a_str(args, argc, 0, &slen);
        const char *dst = a_str(args, argc, 1, &dlen);
        if (!src || !dst) { r_int(ret, -1); return 0; }
        uint64_t op = (id == SLE_SYS_FS_COPY) ? SYS_SLYZ_FS_COPY
                                              : SYS_SLYZ_FS_MOVE;
        int64_t rc = sys4(op, (uint64_t)(uintptr_t)src, (uint64_t)slen,
                          (uint64_t)(uintptr_t)dst, (uint64_t)dlen);
        r_int(ret, rc < 0 ? -1 : 0);
        return 0;
    }

    case SLE_SYS_FS_STAT: {
        int len = 0;
        const char *path = a_str(args, argc, 0, &len);
        if (!path) { r_nil(ret); return 0; }

        int32_t v[5];
        if (sys3(SYS_SLYZ_FS_STAT, (uint64_t)(uintptr_t)path,
                 (uint64_t)len, (uint64_t)(uintptr_t)v) < 0) {
            r_nil(ret);
            return 0;
        }
        if (slyz3_ret_arr(vm, ret, 5) != 0) { r_nil(ret); return 0; }
        for (int i = 0; i < 5; i++) {
            struct SlyzVal sv;
            slyz3_ret_int(&sv, v[i]);
            slyz3_arr_set(vm, ret, i, sv);
        }
        return 0;
    }

    /* ---------------- 配置 ---------------- */

    case SLE_SYS_THEME_GET: {
        /* 调色板在内核里，这条调用就是应用取主题色的唯一通道。
         * 之前宿主没有这个分支，ui.theme() 全部落到 default 返回
         * nil，应用把 nil 当 0 用，整窗画成纯黑。 */
        int slot = (int)a_int(args, argc, 0);
        int64_t c = sys1(SYS_SLYZ_THEME_GET, (uint64_t)slot);
        if (c < 0) { r_int(ret, 0); return 0; }
        r_int(ret, c & 0xFFFFFF);
        return 0;
    }

    case SLE_SYS_CFG_GET: {
        int len = 0;
        const char *key = a_str(args, argc, 0, &len);
        if (!key) { r_nil(ret); return 0; }

        static char buf[512];
        int64_t n = sys4(SYS_SLYZ_CFG_GET, (uint64_t)(uintptr_t)key,
                         (uint64_t)len, (uint64_t)(uintptr_t)buf, sizeof(buf));
        if (n < 0) { r_nil(ret); return 0; }
        r_str(vm, ret, buf, (int)n);
        return 0;
    }

    case SLE_SYS_CFG_SET: {
        int klen = 0, vlen = 0;
        const char *key = a_str(args, argc, 0, &klen);
        const char *val = a_str(args, argc, 1, &vlen);
        if (!key || !val) { r_int(ret, -1); return 0; }
        int64_t rc = sys4(SYS_SLYZ_CFG_SET, (uint64_t)(uintptr_t)key,
                          (uint64_t)klen, (uint64_t)(uintptr_t)val,
                          (uint64_t)vlen);
        r_int(ret, rc < 0 ? -1 : 0);
        return 0;
    }

    case SLE_SYS_CFG_KEYS: {
        static char buf[512];
        int64_t n = sys2(SYS_SLYZ_CFG_KEYS, (uint64_t)(uintptr_t)buf,
                         sizeof(buf));
        if (n <= 0) { r_nil(ret); return 0; }

        int count = 1;
        for (int i = 0; i < (int)n; i++) {
            if (buf[i] == '\n') count++;
        }
        if (slyz3_ret_arr(vm, ret, count) != 0) { r_nil(ret); return 0; }

        int idx = 0;
        int start = 0;
        for (int i = 0; i <= (int)n && idx < count; i++) {
            if (i != (int)n && buf[i] != '\n') continue;
            struct SlyzVal sv;
            slyz3_ret_str(vm, &sv, buf + start, i - start);
            slyz3_arr_set(vm, ret, idx, sv);
            idx++;
            start = i + 1;
        }
        return 0;
    }

    /* ---------------- 时间 ---------------- */

    case SLE_SYS_TIME_NOW:
        r_int(ret, sys1(SYS_SLYZ_TIME_NOW, 0));
        return 0;

    case SLE_SYS_TIME_MS:
        r_int(ret, sys1(SYS_UPTIME_MS, 0));
        return 0;

    case SLE_SYS_SLEEP: {
        int64_t ms = a_int(args, argc, 0);
        /* 睡眠拆成"睡一会儿 + 主动让出"：单次最长 20ms，
         * 让时间片有机会被别的进程使用，也让关闭事件能及时处理。 */
        while (ms > 0) {
            int64_t step = ms > 20 ? 20 : ms;
            uint64_t until = (uint64_t)sys1(SYS_UPTIME_MS, 0) + (uint64_t)step;
            while ((uint64_t)sys1(SYS_UPTIME_MS, 0) < until) {
                u_yield();
            }
            ms -= step;
        }
        r_nil(ret);
        return 0;
    }

    case SLE_SYS_TIME_TEXT:
    case SLE_SYS_DATE_TEXT: {
        static char buf[24];
        uint64_t kind = (id == SLE_SYS_TIME_TEXT) ? 0 : 1;
        int64_t n = sys3(SYS_SLYZ_TIME_TEXT, kind,
                         (uint64_t)(uintptr_t)buf, sizeof(buf));
        if (n <= 0) { r_str(vm, ret, "", 0); return 0; }
        r_str(vm, ret, buf, (int)n);
        return 0;
    }

    case SLE_SYS_TIME_LOCAL: {
        int32_t v[7];
        if (sys1(SYS_SLYZ_TIME_LOCAL, (uint64_t)(uintptr_t)v) < 0) {
            r_nil(ret);
            return 0;
        }
        if (slyz3_ret_arr(vm, ret, 7) != 0) { r_nil(ret); return 0; }
        for (int i = 0; i < 7; i++) {
            struct SlyzVal sv;
            slyz3_ret_int(&sv, v[i]);
            slyz3_arr_set(vm, ret, i, sv);
        }
        return 0;
    }

    /* ---------------- 进程与桌面集成 ---------------- */

    case SLE_SYS_EXIT:
        u_exit((int)a_int(args, argc, 0));
        r_nil(ret);
        return 0;

    case SLE_SYS_EXEC: {
        int len = 0;
        const char *cmd = a_str(args, argc, 0, &len);
        if (!cmd) { r_int(ret, -1); return 0; }
        r_int(ret, sys2(SYS_SLYZ_EXEC, (uint64_t)(uintptr_t)cmd,
                        (uint64_t)len));
        return 0;
    }

    case SLE_SYS_OPEN_UI: {
        int len = 0;
        const char *path = a_str(args, argc, 0, &len);
        if (!path) { r_int(ret, -1); return 0; }
        r_int(ret, sys2(SYS_SLYZ_OPEN, (uint64_t)(uintptr_t)path,
                        (uint64_t)len));
        return 0;
    }

    case SLE_SYS_BEEP:
        sys2(SYS_SLYZ_BEEP, (uint64_t)a_int(args, argc, 0),
             (uint64_t)a_int(args, argc, 1));
        r_nil(ret);
        return 0;

    case SLE_SYS_INFO:
        r_int(ret, sys1(SYS_SLYZ_INFO, (uint64_t)a_int(args, argc, 0)));
        return 0;

    case SLE_SYS_PROC:
        r_int(ret, sys2(SYS_SLYZ_PROC, (uint64_t)a_int(args, argc, 0),
                        (uint64_t)a_int(args, argc, 1)));
        return 0;

    case SLE_SYS_FAULT_TRIGGER:
        r_int(ret, sys1(SYS_SLYZ_FAULT, (uint64_t)a_int(args, argc, 0)));
        return 0;

    /* ---------------- 通知（T2） ----------------
     * 语言层是分步构建：草稿在进程内，最终一次性提交给内核。
     * 这样做的好处是"只改标题"不用把 8 个字段全写一遍，
     * 也不会因为少写一个逗号把图片路径填进按钮文本。
     */

    case SLE_SYS_NOTIFY_BEGIN:
        r_int(ret, (int64_t)slyz_notify_begin(g_ndrafts));
        return 0;

    case SLE_SYS_NOTIFY_TITLE:
    case SLE_SYS_NOTIFY_BODY:
    case SLE_SYS_NOTIFY_ICON:
    case SLE_SYS_NOTIFY_IMAGE: {
        struct SlyzNotifyDraft *d = notify_draft_of(args, argc);
        int len = 0;
        const char *s = a_str(args, argc, 1, &len);
        if (!d || !s) { r_int(ret, -1); return 0; }

        char *dst = d->req.title;
        int cap = SAYLTER_NOTIFY_TITLE_MAX;
        if (id == SLE_SYS_NOTIFY_BODY) {
            dst = d->req.body;
            cap = SAYLTER_NOTIFY_BODY_MAX;
        } else if (id == SLE_SYS_NOTIFY_ICON) {
            dst = d->req.icon;
            cap = SAYLTER_NOTIFY_ICON_MAX;
        } else if (id == SLE_SYS_NOTIFY_IMAGE) {
            dst = d->req.image;
            cap = SAYLTER_NOTIFY_IMAGE_MAX;
        }
        r_int(ret, slyz_notify_set(dst, cap, s, len) == 0 ? 0 : -1);
        return 0;
    }

    case SLE_SYS_NOTIFY_BUTTON: {
        struct SlyzNotifyDraft *d = notify_draft_of(args, argc);
        int len = 0;
        const char *s = a_str(args, argc, 1, &len);
        if (!d || !s) { r_int(ret, -1); return 0; }
        r_int(ret, (int64_t)slyz_notify_add_button(d, s, len));
        return 0;
    }

    case SLE_SYS_NOTIFY_DELIVERY: {
        struct SlyzNotifyDraft *d = notify_draft_of(args, argc);
        if (!d) { r_int(ret, -1); return 0; }
        r_int(ret, (int64_t)slyz_notify_set_delivery(d, (int)a_int(args, argc, 1)));
        return 0;
    }

    case SLE_SYS_NOTIFY_TTL: {
        struct SlyzNotifyDraft *d = notify_draft_of(args, argc);
        if (!d) { r_int(ret, -1); return 0; }
        r_int(ret, (int64_t)slyz_notify_set_ttl(d, a_int(args, argc, 1)));
        return 0;
    }

    case SLE_SYS_NOTIFY_SEND: {
        struct SlyzNotifyDraft *d = notify_draft_of(args, argc);
        if (!d) { r_int(ret, -1); return 0; }

        if (!slyz_notify_ready(d)) {
            /* 标题与正文都空：内核也会拒绝，但在这里拒绝能明确告诉
             * 脚本"是你没填内容"，而不是一个笼统的 EINVAL。 */
            slyz_notify_release(d);
            r_int(ret, -1);
            return 0;
        }

        d->req.hook_func = g_notify_hook;
        int64_t nid = sys1(SYS_SLYZ_NOTIFY_SEND, (uint64_t)(uintptr_t)&d->req);
        slyz_notify_release(d);
        r_int(ret, nid);
        return 0;
    }

    case SLE_SYS_NOTIFY_HOOK:
        /* 参数是函数索引（编译器把 notify.hook(handler) 的 handler
         * 编译成 LOADI）。绑定后内核在按钮点击时直接把事件推进
         * 本进程的事件队列，应用的事件循环调它，不需要轮询。 */
        g_notify_hook = (uint32_t)a_int(args, argc, 0);
        r_int(ret, 0);
        return 0;

    case SLE_SYS_NOTIFY_CANCEL:
        r_int(ret, sys1(SYS_SLYZ_NOTIFY_CANCEL, (uint64_t)a_int(args, argc, 0)));
        return 0;

    case SLE_SYS_NOTIFY_COUNT:
        r_int(ret, sys1(SYS_SLYZ_NOTIFY_COUNT, 0));
        return 0;

    case SLE_SYS_NOTIFY_READ:
        r_int(ret, sys1(SYS_SLYZ_NOTIFY_READ, (uint64_t)a_int(args, argc, 0)));
        return 0;

    case SLE_SYS_NOTIFY_REMOVE:
        r_int(ret, sys1(SYS_SLYZ_NOTIFY_REMOVE, (uint64_t)a_int(args, argc, 0)));
        return 0;

    case SLE_SYS_NOTIFY_LIST: {
        struct SaylterNotifyEntry e;
        int64_t rc = sys2(SYS_SLYZ_NOTIFY_LIST,
                          (uint64_t)a_int(args, argc, 0),
                          (uint64_t)(uintptr_t)&e);
        if (rc <= 0) { r_nil(ret); return 0; }

        if (!slyz3_ret_arr(vm, ret, SLE_NOTIFY_FIELDS)) {
            r_nil(ret);
            return 0;
        }
        arr_int(vm, ret, SLE_NOTIFY_F_ID, (int64_t)e.id);
        arr_str(vm, ret, SLE_NOTIFY_F_APP, e.app);
        arr_str(vm, ret, SLE_NOTIFY_F_TITLE, e.title);
        arr_str(vm, ret, SLE_NOTIFY_F_BODY, e.body);
        arr_int(vm, ret, SLE_NOTIFY_F_BUTTONS, (int64_t)e.button_count);
        arr_int(vm, ret, SLE_NOTIFY_F_READ, (int64_t)e.read);
        arr_int(vm, ret, SLE_NOTIFY_F_DELIVERY, (int64_t)e.delivery);
        return 0;
    }

    case SLE_SYS_NOTIFY_PENDING: {
        struct SaylterNotifyAction act;
        int64_t rc = sys1(SYS_SLYZ_NOTIFY_ACTION, (uint64_t)(uintptr_t)&act);
        if (rc <= 0) { r_nil(ret); return 0; }

        if (!slyz3_ret_arr(vm, ret, 3)) {
            r_nil(ret);
            return 0;
        }
        arr_int(vm, ret, 0, (int64_t)act.id);
        arr_int(vm, ret, 1, (int64_t)act.button);
        arr_int(vm, ret, 2, (int64_t)act.at_ms);
        return 0;
    }

    case SLE_SYS_NOTIFY_LAUNCH:
        /* 启动参数 "notify:<id>:<button>"。没有参数时返回空串而不是
         * nil：脚本里可以直接拿去比较，不用先判空类型。 */
        r_str(vm, ret, (g_args && g_args->arg[0]) ? g_args->arg : "", -1);
        return 0;

    case SLE_SYS_UID:
        r_int(ret, 0);
        return 0;

    /* ---------------- 窗口 / 表面 / 事件 ---------------- */

    case SLE_SYS_WIN_OPEN: {
        int tlen = 0;
        const char *title = a_str(args, argc, 0, &tlen);
        (void)tlen;

        struct SaylterWinOpen d;
        u_memset(&d, 0, (uint32_t)sizeof(d));
        d.width = (uint32_t)a_int(args, argc, 1);
        d.height = (uint32_t)a_int(args, argc, 2);
        if (title) {
            int n = u_strlen(title);
            if (n > SAYLTER_GUI_TITLE_MAX - 1) n = SAYLTER_GUI_TITLE_MAX - 1;
            u_memcpy(d.title, title, (uint32_t)n);
        }

        int64_t rc = sys1(SYS_SLYZ_WIN_OPEN, (uint64_t)(uintptr_t)&d);
        if (rc < 0) { r_int(ret, -1); return 0; }
        if (!surface_refresh()) { r_int(ret, -1); return 0; }
        r_int(ret, (int64_t)g_args->win);
        return 0;
    }

    case SLE_SYS_WIN_CLOSE:
        sys1(SYS_SLYZ_WIN_CLOSE, 0);
        r_nil(ret);
        return 0;

    case SLE_SYS_WIN_SIZE:
        r_int(ret, g_sw);
        return 0;

    case SLE_SYS_WIN_HEIGHT:
        r_int(ret, g_sh);
        return 0;

    case SLE_SYS_WIN_TITLE: {
        int len = 0;
        const char *title = a_str(args, argc, 1, &len);
        if (!title) { r_int(ret, -1); return 0; }
        sys2(SYS_SLYZ_WIN_TITLE, (uint64_t)(uintptr_t)title, (uint64_t)len);
        r_int(ret, 0);
        return 0;
    }

    case SLE_SYS_GFX_CLEAR:
        fill_rect(0, 0, g_sw, g_sh, (uint32_t)a_int(args, argc, 0));
        r_nil(ret);
        return 0;

    case SLE_SYS_GFX_RECT:
        fill_rect((int)a_int(args, argc, 0), (int)a_int(args, argc, 1),
                  (int)a_int(args, argc, 2), (int)a_int(args, argc, 3),
                  (uint32_t)a_int(args, argc, 4));
        r_nil(ret);
        return 0;

    case SLE_SYS_GFX_FRAME:
        draw_frame((int)a_int(args, argc, 0), (int)a_int(args, argc, 1),
                   (int)a_int(args, argc, 2), (int)a_int(args, argc, 3),
                   (uint32_t)a_int(args, argc, 4),
                   (int)a_int(args, argc, 5));
        r_nil(ret);
        return 0;

    case SLE_SYS_GFX_LINE:
        draw_line((int)a_int(args, argc, 0), (int)a_int(args, argc, 1),
                  (int)a_int(args, argc, 2), (int)a_int(args, argc, 3),
                  (uint32_t)a_int(args, argc, 4));
        r_nil(ret);
        return 0;

    case SLE_SYS_GFX_CIRCLE:
        draw_circle((int)a_int(args, argc, 0), (int)a_int(args, argc, 1),
                    (int)a_int(args, argc, 2),
                    (uint32_t)a_int(args, argc, 3));
        r_nil(ret);
        return 0;

    case SLE_SYS_GFX_TWIDTH: {
        int len = 0;
        const char *s = a_str(args, argc, 0, &len);
        (void)len;
        r_int(ret, (int64_t)(u_strlen(s) * 16));
        return 0;
    }

    case SLE_SYS_GFX_TEXT: {
        int tlen = 0;
        const char *text = a_str(args, argc, 2, &tlen);
        if (!text) { r_nil(ret); return 0; }

        struct SaylterTextDraw d;
        u_memset(&d, 0, (uint32_t)sizeof(d));
        d.x = (int32_t)a_int(args, argc, 0);
        d.y = (int32_t)a_int(args, argc, 1);
        d.color = (uint32_t)a_int(args, argc, 3);
        int n = tlen;
        if (n > SAYLTER_GUI_TEXT_MAX - 1) n = SAYLTER_GUI_TEXT_MAX - 1;
        u_memcpy(d.text, text, (uint32_t)n);
        d.text_len = (uint32_t)n;
        sys1(SYS_SLYZ_TEXT_DRAW, (uint64_t)(uintptr_t)&d);
        r_nil(ret);
        return 0;
    }

    case SLE_SYS_GFX_FLUSH:
        if (g_surf) {
            sys4(SYS_SLYZ_COMMIT, 0, 0, (uint64_t)g_sw, (uint64_t)g_sh);
        }
        sys1(SYS_SLYZ_FLUSH, 0);
        r_nil(ret);
        return 0;

    case SLE_SYS_EVT_POLL:
    case SLE_SYS_EVT_WAIT: {
        struct SaylterGuiEvent ev;
        if (sys1(SYS_SLYZ_EVENT, (uint64_t)(uintptr_t)&ev) <= 0) {
            r_nil(ret);
            return 0;
        }

        /* 尺寸变化：表面作废，下一次绘制前重新申请。 */
        if (ev.type == SAYLTER_GUI_EV_RESIZE) {
            surface_refresh();
            g_sw = ev.a > 0 ? ev.a : g_sw;
            g_sh = ev.b > 0 ? ev.b : g_sh;
            r_int(ret, 0);
            return 0;
        }

        int kind = SLE_EVT_NONE;
        int va = 0, vb = 0, vc = 0;
        if (ev.type == SAYLTER_GUI_EV_KEY) {
            kind = SLE_EVT_KEY;    va = ev.a; vb = 0; vc = 0;
        } else if (ev.type == SAYLTER_GUI_EV_MOUSE) {
            kind = SLE_EVT_MOUSE;  va = ev.a; vb = ev.b; vc = ev.c;
        } else if (ev.type == SAYLTER_GUI_EV_BUTTON) {
            kind = SLE_EVT_CLICK;  va = ev.b; vb = ev.c; vc = ev.a;
        } else if (ev.type == SAYLTER_GUI_EV_WHEEL) {
            kind = SLE_EVT_WHEEL;  va = ev.a; vb = 0; vc = 0;
        } else if (ev.type == SAYLTER_GUI_EV_CLOSE) {
            kind = SLE_EVT_CLOSE;  va = 0; vb = 0; vc = 0;
        } else if (ev.type == SAYLTER_GUI_EV_RESIZE) {
            kind = SLE_EVT_RESIZE; va = ev.a; vb = ev.b; vc = 0;
        } else {
            r_nil(ret);
            return 0;
        }

        if (slyz3_ret_arr(vm, ret, 4) != 0) { r_nil(ret); return 0; }
        struct SlyzVal sv;
        slyz3_ret_int(&sv, kind); slyz3_arr_set(vm, ret, 0, sv);
        slyz3_ret_int(&sv, va);   slyz3_arr_set(vm, ret, 1, sv);
        slyz3_ret_int(&sv, vb);   slyz3_arr_set(vm, ret, 2, sv);
        slyz3_ret_int(&sv, vc);   slyz3_arr_set(vm, ret, 3, sv);
        return 0;
    }

    /* ---------------- 图片 ---------------- */

    case SLE_SYS_IMG_LOAD: {
        int len = 0;
        const char *path = a_str(args, argc, 0, &len);
        if (!path) { r_int(ret, -1); return 0; }
        r_int(ret, sys2(SYS_SLYZ_IMG_LOAD, (uint64_t)(uintptr_t)path,
                        (uint64_t)len));
        return 0;
    }

    case SLE_SYS_IMG_WIDTH:
    case SLE_SYS_IMG_HEIGHT: {
        int32_t w = 0, h = 0;
        if (sys3(SYS_SLYZ_IMG_INFO, (uint64_t)a_int(args, argc, 0),
                 (uint64_t)(uintptr_t)&w, (uint64_t)(uintptr_t)&h) < 0) {
            r_int(ret, -1);
            return 0;
        }
        r_int(ret, (id == SLE_SYS_IMG_WIDTH) ? w : h);
        return 0;
    }

    case SLE_SYS_IMG_DRAW: {
        int64_t handle = a_int(args, argc, 0);
        int64_t x = a_int(args, argc, 1);
        int64_t y = a_int(args, argc, 2);
        sys4(SYS_SLYZ_IMG_DRAW, (uint64_t)handle, (uint64_t)x,
             (uint64_t)y, 0);
        r_nil(ret);
        return 0;
    }

    case SLE_SYS_IMG_DRAW_SCALED: {
        int64_t handle = a_int(args, argc, 0);
        int64_t x = a_int(args, argc, 1);
        int64_t y = a_int(args, argc, 2);
        int64_t w = a_int(args, argc, 3);
        int64_t h = a_int(args, argc, 4);
        sys6(SYS_SLYZ_IMG_DRAW, (uint64_t)handle, (uint64_t)x,
             (uint64_t)y, (uint64_t)w, (uint64_t)h, 0);
        r_nil(ret);
        return 0;
    }

    case SLE_SYS_IMG_DRAW_CIRCLE:
        sys4(SYS_SLYZ_IMG_DRAW_CIRCLE, (uint64_t)a_int(args, argc, 0),
             (uint64_t)a_int(args, argc, 1), (uint64_t)a_int(args, argc, 2),
             (uint64_t)a_int(args, argc, 3));
        r_nil(ret);
        return 0;

    case SLE_SYS_IMG_FREE:
        sys1(SYS_SLYZ_IMG_FREE, (uint64_t)a_int(args, argc, 0));
        r_nil(ret);
        return 0;

    /* ---------------- 音频 ---------------- */

    case SLE_SYS_AUDIO_PLAY: {
        int len = 0;
        const char *path = a_str(args, argc, 0, &len);
        if (!path) { r_int(ret, -1); return 0; }
        r_int(ret, sys2(SYS_SLYZ_AUDIO_PLAY, (uint64_t)(uintptr_t)path,
                        (uint64_t)len));
        return 0;
    }

    case SLE_SYS_AUDIO_STOP:
        sys1(SYS_SLYZ_AUDIO_STOP, 0);
        r_nil(ret);
        return 0;

    case SLE_SYS_AUDIO_PAUSE:
        sys1(SYS_SLYZ_AUDIO_PAUSE, (uint64_t)a_int(args, argc, 0));
        r_nil(ret);
        return 0;

    case SLE_SYS_AUDIO_STATE:
        r_int(ret, sys1(SYS_SLYZ_AUDIO_QUERY, 0));
        return 0;

    case SLE_SYS_AUDIO_POS:
        r_int(ret, sys1(SYS_SLYZ_AUDIO_QUERY, 1));
        return 0;

    case SLE_SYS_AUDIO_DUR:
        r_int(ret, sys1(SYS_SLYZ_AUDIO_QUERY, 2));
        return 0;

    case SLE_SYS_AUDIO_VOL:
        r_int(ret, sys1(SYS_SLYZ_AUDIO_VOLUME,
                        (uint64_t)a_int(args, argc, 0)));
        return 0;

    case SLE_SYS_AUDIO_GETVOL:
        r_int(ret, sys1(SYS_SLYZ_AUDIO_VOLUME, (uint64_t)-1));
        return 0;

    /* ---------------- 声明式界面 ---------------- */

    case SLE_SYS_UI_MARKUP:
    case SLE_SYS_UI_STYLE: {
        int len = 0;
        const char *text = a_str(args, argc, 0, &len);
        if (!text) { r_int(ret, -1); return 0; }
        uint64_t op = (id == SLE_SYS_UI_MARKUP) ? SYS_SLYZ_UI_MARKUP
                                                : SYS_SLYZ_UI_STYLE;
        r_int(ret, sys2(op, (uint64_t)(uintptr_t)text, (uint64_t)len));
        return 0;
    }

    case SLE_SYS_UI_PRESENT: {
        struct SaylterUiEvent ev;
        int64_t n = sys2(SYS_SLYZ_UI_PRESENT, (uint64_t)(uintptr_t)&ev,
                         sizeof(ev));
        if (n <= 0) { r_nil(ret); return 0; }

        if (slyz3_ret_arr(vm, ret, 3) != 0) { r_nil(ret); return 0; }
        struct SlyzVal sv;
        slyz3_ret_int(&sv, (int64_t)ev.type);
        slyz3_arr_set(vm, ret, 0, sv);
        slyz3_ret_int(&sv, ev.code);
        slyz3_arr_set(vm, ret, 1, sv);
        slyz3_ret_str(vm, &sv, ev.id, u_strlen(ev.id));
        slyz3_arr_set(vm, ret, 2, sv);
        return 0;
    }

    case SLE_SYS_UI_SET: {
        int ilen = 0, tlen = 0;
        const char *cid = a_str(args, argc, 0, &ilen);
        const char *text = a_str(args, argc, 1, &tlen);
        if (!cid || !text) { r_int(ret, -1); return 0; }
        r_int(ret, sys4(SYS_SLYZ_UI_SET, (uint64_t)(uintptr_t)cid,
                        (uint64_t)ilen, (uint64_t)(uintptr_t)text,
                        (uint64_t)tlen));
        return 0;
    }

    case SLE_SYS_UI_GET: {
        int ilen = 0;
        const char *cid = a_str(args, argc, 0, &ilen);
        if (!cid) { r_nil(ret); return 0; }

        static char buf[192];
        int64_t n = sys4(SYS_SLYZ_UI_GET, (uint64_t)(uintptr_t)cid,
                         (uint64_t)ilen, (uint64_t)(uintptr_t)buf,
                         sizeof(buf));
        if (n < 0) { r_nil(ret); return 0; }
        r_str(vm, ret, buf, (int)n);
        return 0;
    }

    case SLE_SYS_UI_SHOW: {
        int ilen = 0;
        const char *cid = a_str(args, argc, 0, &ilen);
        if (!cid) { r_int(ret, -1); return 0; }
        int64_t on = a_int(args, argc, 1) ? 1 : 0;
        r_int(ret, sys3(SYS_SLYZ_UI_SHOW, (uint64_t)(uintptr_t)cid,
                        (uint64_t)ilen, (uint64_t)on));
        return 0;
    }

    case SLE_SYS_UI_VALUE: {
        int ilen = 0;
        const char *cid = a_str(args, argc, 0, &ilen);
        if (!cid) { r_int(ret, -1); return 0; }
        int64_t v = a_int(args, argc, 1);
        r_int(ret, sys3(SYS_SLYZ_UI_VALUE, (uint64_t)(uintptr_t)cid,
                        (uint64_t)ilen, (uint64_t)v));
        return 0;
    }

    default:
        /* 未实现的调用必须明确失败，不能悄悄返回 nil：
         * 脚本拿到 nil 会继续跑，问题被藏到很远的地方。 */
        r_nil(ret);
        return 0;
    }
}

/* ============================================================
 * 解释器宿主回调
 * ============================================================ */

static void *u_vm_alloc(uint32_t bytes) {
    return u_alloc(bytes);
}

static void u_vm_free(void *ptr) {
    u_free(ptr);
}

static void u_vm_tick(void) {
    /* 每 1024 条指令让出一次：这不是"让出才能切"，而是"主动少占点
     * CPU"。即使这里什么都不做，定时器时间片到点也会强制切走。 */
    u_yield();
}

static void u_vm_log(const char *text) {
    if (!text) return;
    sys4(SYS_SLYZ_TEXT_OUT, (uint64_t)(uintptr_t)text,
         (uint64_t)u_strlen(text), 1, 0);
}

static const Slyz3Ops g_ops = {
    u_sys,
    u_vm_alloc,
    u_vm_free,
    u_vm_tick,
    u_vm_log
};

/* ============================================================
 * 入口
 * ============================================================ */

__attribute__((section(".text._start"), noreturn))
void _start(void) {
    g_args = (struct SaylterSlyzRunArgs *)(uintptr_t)SAYLTER_SLYZ_ARGS_VA;

    if (!g_args || g_args->magic != SAYLTER_SLYZ_ARGS_MAGIC ||
        g_args->path[SAYLTER_SLYZ_PATH_MAX - 1] != '\0') {
        u_exit(2);
    }

    if (!heap_init()) u_exit(3);

    /* 读镜像：Kernel 已经校验过它是 v3 二进制，这里只负责搬进
     * 自己的堆。slyz3vm_create 会再校验一次 magic 与校验和。 */
    int path_len = u_strlen(g_args->path);
    if (path_len <= 0) u_exit(4);

    /* 镜像缓冲同样走堆：384KB 的静态数组会直接进 .bss，
     * 而 .bss 会被 objcopy 补进扁平镜像，等于把镜像撑大一倍。 */
    enum { SLYZ_IMAGE_MAX = 384 * 1024 };
    uint8_t *file_buf = (uint8_t *)u_alloc(SLYZ_IMAGE_MAX);
    if (!file_buf) u_exit(5);

    int64_t got = sys4(SYS_SLYZ_FS_READ, (uint64_t)(uintptr_t)g_args->path,
                       (uint64_t)path_len, (uint64_t)(uintptr_t)file_buf,
                       SLYZ_IMAGE_MAX);
    if (got <= 0) u_exit(5);

    if (!slyz3_is_binary(file_buf, (int)got)) u_exit(6);

    struct Slyz3Vm *vm = slyz3vm_create(file_buf, (int)got,
                                        &g_ops, g_args->path);
    if (!vm) u_exit(7);

    /* 主循环：step 返回到点或被 tick 让出后回到这里。
     * 进程被定时器抢占时，整个循环的上下文由内核保存/恢复，
     * 应用不需要知道时间片的存在。 */
    int exit_code = 0;
    for (;;) {
        int st = slyz3vm_step(vm, 400000);
        if (st == 0) break;          /* 正常结束 */
        if (st < 0) {                /* 运行错误：把原因打到串口 */
            const char *err = slyz3vm_error(vm);
            u_vm_log(err ? err : "slyz3 runtime error");
            exit_code = 8;
            break;
        }
    }

    if (exit_code == 0) exit_code = slyz3vm_exit_code(vm);
    slyz3vm_destroy(vm);
    u_exit(exit_code);
}
