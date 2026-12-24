/* ============================================================
 * vbe.c - 双缓冲 framebuffer 操作
 * ------------------------------------------------------------
 * VBE BIOS 调用已在 bootloader (pm.asm, Real Mode) 完成
 * 所有绘制写 off-screen backbuffer，vbe_swap() 一次 blit 到 LFB
 * ============================================================ */

#include "vbe.h"
#include "gpu.h"
#include "sgds.h"
#include <emmintrin.h>
#include "font_cjk.h"
#include "unicode.h"
#include "slyertype.h"
#include <stddef.h>

/* GPU 搬运的最小面积：小矩形（光标、单行文本）走 GPU 的提交/等待
 * 开销大于 CPU 直接拷贝，保持在 CPU 路径。128x128 以上才
 * 交给 BCS。 */
#define VBE_GPU_MIN_PIXELS (128u * 128u)

vbe_info_t vbe_current;

/* ---- backbuffer ---- */
/* 分辨率上限 1600x1200x32 = 7.68MB，从 10MB 物理地址开始预留 12MB。
 * 内存布局：内核镜像 1MB..3MB，栈顶 0x3FF000，内核堆 4MB..10MB，
 * 扫描缓冲 10MB..22MB，内核 BSS 固定在 22MB（0x1600000）。
 * 扫描缓冲绝不能和堆/BSS 重叠——逐帧像素写入会把分配块或文件系统
 * 对象清零。
 *
 * 12MB 而不是 8MB：SGDS 双缓冲要两块 1600x900x4 = 5.76MB 的扫描面
 * （合计 11.52MB）。第一块固定在 BACKBUFFER_PHYS，GPU 后端的
 * vertio resource 恒等挂在这一段物理内存上；第二块紧接其后。 */
#define BACKBUFFER_PHYS       0x00A00000
#define BACKBUFFER_MAX_BYTES  (12u * 1024u * 1024u)
static uint32_t *back = NULL;
static uint32_t back_pitch_bytes = 0;   /* 每行 stride (字节) */

/* 当前绘制目标对应哪个 GPU 扫描源 slot：
 *   -1 = 不是 GPU 扫描面（普通 backbuffer / CPU 回退）
 *    0 = 主扫描面（virtio 主 resource 绑定的那块）
 *    1 = 后台扫描面（双缓冲的另一块）
 * 只有 virtio 后端且两块都注册成功时才可能是 0/1。 */
static int back_slot = -1;

/* 平滑字形开关。SlyerType 走逐像素掩码混合，每字符要写 512 次
 * 像素；点阵路径是 16 个 dword/行的查表顺序写，没有混合运算。
 * 桌面/终端重绘时每个字符都要走一次，平滑字体的代价直接体现在
 * 拖窗口与整屏刷新上，因此默认关闭，可用 `ttyfont smooth` 打开。 */
static int g_smooth_text = 0;

/* 是否已经因为"扫描输出被 GPU 接管"而自动打开平滑字体。
 * 只自动执行一次：用户之后用 ttyfont 手动切换，不再被覆盖。 */
static int g_smooth_auto_done = 0;

extern void kserial_puts(const char *s);

void vbe_set_smooth_text(int on) {
    g_smooth_text = on ? 1 : 0;
}

int vbe_smooth_text(void) {
    return g_smooth_text;
}

static inline uint32_t *back_ptr(uint16_t x, uint16_t y) {
    return (uint32_t *)((uint8_t *)back + (uint32_t)y * back_pitch_bytes + (uint32_t)x * 4);
}

/* ---- 快速内存搬运与填充（128 位 SSE2） ----
 * 这段是上屏与整屏填充的热路径。CPU 至少 SSE3，用 movdqu/movdqa
 * 一次搬 16 字节，同样的数据量下访存指令数是逐 dword 的 1/4；
 * 在 QEMU/TCG 下每次访存的固定开销远大于数据量本身，减少指令数
 * 直接换算成上屏延迟。
 *
 * 源/目标都不保证 16 字节对齐（脏矩形起点可能是 4 像素对齐），
 * 因此统一用 loadu/storeu；x86 非对齐 SSE 访存没有额外代价。 */
static void fast_copy_dwords(volatile uint32_t *dst, const uint32_t *src,
                             uint32_t dwords) {
    if (dwords == 0) return;

    uint8_t *d = (uint8_t *)(uintptr_t)dst;
    const uint8_t *s = (const uint8_t *)src;
    uint32_t bytes = dwords * 4u;
    uint32_t i = 0;

    for (; i + 16u <= bytes; i += 16u) {
        __m128i v = _mm_loadu_si128((const __m128i *)(const void *)(s + i));
        _mm_storeu_si128((__m128i *)(void *)(d + i), v);
    }
    if (i + 8u <= bytes) {
        *(uint64_t *)(void *)(d + i) = *(const uint64_t *)(const void *)(s + i);
        i += 8u;
    }
    if (i + 4u <= bytes) {
        *(uint32_t *)(void *)(d + i) = *(const uint32_t *)(const void *)(s + i);
    }
}

/* 反向（从尾部往头部）拷贝同一块内存，用于 backbuffer 内向右/向下
 * 搬移时的重叠区域：正向拷会覆盖尚未读取的源像素。 */
static void fast_copy_dwords_rev(uint32_t *dst, const uint32_t *src,
                                 uint32_t dwords) {
    uint32_t bytes = dwords * 4u;
    uint8_t *d = (uint8_t *)(void *)dst;
    const uint8_t *s = (const uint8_t *)src;

    while (bytes >= 16u) {
        bytes -= 16u;
        __m128i v = _mm_loadu_si128((const __m128i *)(const void *)(s + bytes));
        _mm_storeu_si128((__m128i *)(void *)(d + bytes), v);
    }
    if (bytes >= 8u) {
        bytes -= 8u;
        *(uint64_t *)(void *)(d + bytes) =
            *(const uint64_t *)(const void *)(s + bytes);
    }
    if (bytes >= 4u) {
        bytes -= 4u;
        *(uint32_t *)(void *)(d + bytes) =
            *(const uint32_t *)(const void *)(s + bytes);
    }
}

static void fast_fill_dwords(uint32_t *dst, uint32_t dwords, uint32_t color) {
    if (dwords == 0) return;

    uint8_t *d = (uint8_t *)(void *)dst;
    uint32_t bytes = dwords * 4u;
    uint32_t i = 0;
    __m128i v = _mm_set1_epi32((int)color);

    for (; i + 16u <= bytes; i += 16u) {
        _mm_storeu_si128((__m128i *)(void *)(d + i), v);
    }
    if (i + 8u <= bytes) {
        *(uint64_t *)(void *)(d + i) = ((uint64_t)color << 32) | (uint64_t)color;
        i += 8u;
    }
    if (i + 4u <= bytes) {
        *(uint32_t *)(void *)(d + i) = color;
    }
}


/* ---- backbuffer 内矩形搬移（窗口拖动快速路径） ----
 * 拖动窗口时窗口内容并没有变化，上一帧已经完整画在 backbuffer 上。
 * 直接从旧位置搬到位移后的新位置（含半透明阴影），只需重绘旧位置
 * 露出来的背景，不必把整窗的标题栏/文本/阴影重新画一遍。
 * dx/dy 为位移；源与目标都会裁到屏幕内，保持像素一一对应。 */
void vbe_back_blit_move(int x, int y, int w, int h, int dx, int dy) {
    if (!vbe_is_enabled()) return;
    if (w <= 0 || h <= 0) return;
    if (dx == 0 && dy == 0) return;

    int sw = (int)vbe_current.width;
    int sh = (int)vbe_current.height;
    int x0 = x, y0 = y, x1 = x + w, y1 = y + h;

    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 > sw) x1 = sw;
    if (y1 > sh) y1 = sh;

    /* 目标矩形与源同步收缩，保证 (src + d) 始终落在屏幕内 */
    int tx0 = x0 + dx, ty0 = y0 + dy, tx1 = x1 + dx, ty1 = y1 + dy;
    if (tx0 < 0) { x0 -= tx0; tx0 = 0; }
    if (ty0 < 0) { y0 -= ty0; ty0 = 0; }
    if (tx1 > sw) { x1 -= (tx1 - sw); tx1 = sw; }
    if (ty1 > sh) { y1 -= (ty1 - sh); ty1 = sh; }
    if (x1 <= x0 || y1 <= y0) return;

    uint32_t stride = back_pitch_bytes / 4;
    uint32_t cols = (uint32_t)(x1 - x0);

    /* 重叠搬移必须按方向决定遍历顺序：向右/向下先从后往前，
     * 否则目标会覆盖尚待读取的源像素。 */
    int start_y = (dy > 0) ? (y1 - 1) : y0;
    int end_y = (dy > 0) ? (y0 - 1) : y1;
    int step_y = (dy > 0) ? -1 : 1;

    for (int sy = start_y; sy != end_y; sy += step_y) {
        uint32_t *s = back + (uint32_t)sy * stride + (uint32_t)x0;
        uint32_t *d = back + (uint32_t)(sy + dy) * stride +
                      (uint32_t)(x0 + dx);
        if (dx > 0) {
            fast_copy_dwords_rev(d, s, cols);
        } else {
            fast_copy_dwords(d, s, cols);
        }
    }
}

/* ---- 全局裁剪矩形 ----
 * GUI 的局部重绘依赖它：渲染整棵场景树，但只有落在裁剪矩形内的像素
 * 会真正写入 backbuffer，然后只把该矩形 blit 到 LFB。
 * TTY 走 vbe_fb_* 直写路径，不经过这里，不受影响。 */
static int g_clip_active = 0;
static int g_clip_x0 = 0;
static int g_clip_y0 = 0;
static int g_clip_x1 = 0;
static int g_clip_y1 = 0;

void vbe_set_clip(int x, int y, int w, int h) {
    int x1 = x + w;
    int y1 = y + h;

    if (x < 0) x = 0;
    if (y < 0) y = 0;
    if (x1 > (int)vbe_current.width) x1 = (int)vbe_current.width;
    if (y1 > (int)vbe_current.height) y1 = (int)vbe_current.height;
    if (x1 < x) x1 = x;
    if (y1 < y) y1 = y;

    g_clip_x0 = x;
    g_clip_y0 = y;
    g_clip_x1 = x1;
    g_clip_y1 = y1;
    g_clip_active = 1;
}

void vbe_clear_clip(void) {
    g_clip_active = 0;
}

int vbe_clip_active(void) {
    return g_clip_active;
}

void vbe_get_clip(int *x, int *y, int *w, int *h) {
    if (x) *x = g_clip_active ? g_clip_x0 : 0;
    if (y) *y = g_clip_active ? g_clip_y0 : 0;
    if (w) *w = g_clip_active ? (g_clip_x1 - g_clip_x0) : (int)vbe_current.width;
    if (h) *h = g_clip_active ? (g_clip_y1 - g_clip_y0) : (int)vbe_current.height;
}

/* ---- 裁剪栈 ----
 * 浏览器这类嵌套内容需要在既有脏矩形裁剪里再裁一层。直接调
 * vbe_set_clip 会覆盖外层矩形，clear 之后外层裁剪就丢了，后续表面
 * 会画到脏矩形外面。push/pop 让内层裁剪与外层求交，退出时恢复。 */

#define VBE_CLIP_STACK 6

struct VbeClipFrame {
    int active;
    int x0;
    int y0;
    int x1;
    int y1;
};

static struct VbeClipFrame g_clip_stack[VBE_CLIP_STACK];
static int g_clip_sp = 0;

void vbe_push_clip(int x, int y, int w, int h) {
    if (g_clip_sp < VBE_CLIP_STACK) {
        struct VbeClipFrame *f = &g_clip_stack[g_clip_sp++];
        f->active = g_clip_active;
        f->x0 = g_clip_x0;
        f->y0 = g_clip_y0;
        f->x1 = g_clip_x1;
        f->y1 = g_clip_y1;
    }

    vbe_set_clip(x, y, w, h);
}

void vbe_pop_clip(void) {
    if (g_clip_sp > 0) {
        struct VbeClipFrame *f = &g_clip_stack[--g_clip_sp];
        g_clip_active = f->active;
        g_clip_x0 = f->x0;
        g_clip_y0 = f->y0;
        g_clip_x1 = f->x1;
        g_clip_y1 = f->y1;
    } else {
        g_clip_active = 0;
    }
}

void vbe_init(void) {
    vbe_info_t *src = VBE_INFO_PTR;
    vbe_current.magic = 0;
    back = NULL;
    back_pitch_bytes = 0;

    /* 诊断字段无论成败都先抄一份。真机黑屏时"为什么没切成图形"
     * 全靠这几个数：4F00/4F02 的返回码、最后尝试的模式号、
     * EDID 有没有读到。只有成功时才整体拷贝的话，失败现场就只剩
     * 一个 magic=0，等于什么都没说。 */
    vbe_current.vbe_status = src->vbe_status;
    vbe_current.mode_number = src->mode_number;
    vbe_current.edid_w = src->edid_w;
    vbe_current.edid_h = src->edid_h;
    vbe_current.edid_ok = src->edid_ok;

    if (src->magic != VBE_MAGIC_OK) return;

    /* 只接受 32bpp 线性帧缓冲：绘制路径按 4 字节像素写，
     * 其它色深会让整屏颜色错位。 */
    if (src->bpp != 32) return;
    if (src->width == 0 || src->height == 0) return;
    if (src->framebuffer == 0) return;
    if (src->pitch < (uint16_t)(src->width * 4u)) return;

    uint32_t back_bytes = (uint32_t)src->pitch * src->height;
    if (back_bytes == 0 || back_bytes > BACKBUFFER_MAX_BYTES) return;

    vbe_current = *src;
    back = (uint32_t *)BACKBUFFER_PHYS;
    back_pitch_bytes = vbe_current.pitch;
    g_clip_active = 0;

    /* 清掉上一轮（bootloader/BIOS）残留在物理内存里的像素，
     * 否则首次 swap 会把随机内容闪到屏幕上。 */
    vbe_fill_color(0x00000000u);
}

uint8_t vbe_is_enabled(void) {
    return vbe_current.magic == VBE_MAGIC_OK && back != NULL;
}

/* ---- backbuffer 物理信息（GPU 后端用） ----
 * 扫描源固定放在 BACKBUFFER_PHYS：virtio 的 resource 在 gpu_start 时
 * 就挂在这段物理内存上，之后不能再搬家。因此这里恒返回扫描源基址，
 * 与 CPU 当前绘制目标（vbe_set_backbuffer 可能切到第二块）无关；
 * 两者不同时由 vbe_swap() 负责先同步到扫描源再上屏。 */
uint32_t vbe_backbuffer_phys(void) {
    if (!vbe_is_enabled()) return 0;
    return BACKBUFFER_PHYS;
}

uint32_t vbe_backbuffer_stride(void) {
    if (!vbe_is_enabled()) return 0;
    return back_pitch_bytes;
}

uint32_t vbe_backbuffer_bytes(void) {
    if (!vbe_is_enabled()) return 0;
    return back_pitch_bytes * (uint32_t)vbe_current.height;
}

/* ---- 双缓冲第二块（后台块） ----
 * 紧接当前模式扫描面之后、4KB 对齐。放不下（模式太大或预留区不够）
 * 返回 0，调用方据此退回单缓冲，不得假装有第二块。 */
uint32_t vbe_second_buffer_phys(void) {
    uint32_t frame;
    uint32_t base;

    if (!vbe_is_enabled()) return 0;
    frame = (uint32_t)vbe_current.pitch * (uint32_t)vbe_current.height;
    if (frame == 0) return 0;
    base = BACKBUFFER_PHYS + ((frame + 0xFFFu) & ~0xFFFu);
    if (base < BACKBUFFER_PHYS) return 0;
    if (base > BACKBUFFER_PHYS + BACKBUFFER_MAX_BYTES) return 0;
    if (frame > (BACKBUFFER_PHYS + BACKBUFFER_MAX_BYTES) - base) return 0;
    return base;
}

/* ---- 切换 CPU 绘制目标 ----
 * 只改"画到哪"，不改"GPU 从哪读"（后者恒为 BACKBUFFER_PHYS）。
 * 任何越界、步长不足、未启用都直接忽略：调用方已经算过落点，
 * 这里再挡一次是因为像素写越界会安静地毁掉 BSS。 */
void vbe_set_backbuffer(uint32_t *ptr, uint32_t stride_bytes) {
    uint32_t need;
    uint32_t p;

    if (!vbe_is_enabled() || !ptr) return;
    if (stride_bytes < (uint32_t)vbe_current.width * 4u) return;

    need = stride_bytes * (uint32_t)vbe_current.height;
    if (need == 0) return;
    p = (uint32_t)(uintptr_t)ptr;
    if (p < BACKBUFFER_PHYS) return;
    if (p > BACKBUFFER_PHYS + BACKBUFFER_MAX_BYTES) return;
    if (need > (BACKBUFFER_PHYS + BACKBUFFER_MAX_BYTES) - p) return;

    back = ptr;
    back_pitch_bytes = stride_bytes;
    back_slot = -1;
}

/* 切换绘制目标到某个 GPU 扫描源 slot。
 * slot 校验交给 GPU 后端（它会拒绝未注册的 slot），这里只保证
 * 指针/步长合法；失败时保持原状，不让半切状态进入绘制路径。 */
void vbe_set_backbuffer_slot(uint32_t *ptr, uint32_t stride_bytes, int slot) {
    vbe_set_backbuffer(ptr, stride_bytes);
    if ((uint32_t *)(uintptr_t)ptr == back && slot >= 0 && slot <= 1) {
        back_slot = slot;
    }
}

int vbe_backbuffer_slot(void) {
    return back_slot;
}

/* 当前 CPU 绘制目标是否就是扫描源（GUI 据此判断是否需要额外同步） */
int vbe_backbuffer_is_scanout(void) {
    if (!vbe_is_enabled()) return 0;
    return (uint32_t)(uintptr_t)back == BACKBUFFER_PHYS ? 1 : 0;
}

/* ---- 同步：把 CPU 绘制目标整帧搬到扫描源 ----
 * 绘制目标与扫描源一致时是空操作。GPU 后端只认扫描源那一段
 * （virtio resource 在 gpu_start 时就挂上去了），不先同步就会把
 * 上一帧的旧像素搬上屏，表现为画面卡住。 */
void vbe_sync_backbuffer(void) {
    uint32_t *scan;
    uint32_t stride;
    uint32_t height;

    if (!vbe_is_enabled()) return;
    if (vbe_backbuffer_is_scanout()) return;

    scan = (uint32_t *)(uintptr_t)BACKBUFFER_PHYS;
    stride = back_pitch_bytes / 4u;
    height = vbe_current.height;

    for (uint32_t y = 0; y < height; y++) {
        fast_copy_dwords(scan + y * stride, back + y * stride, stride);
    }
}

/* ---- 上屏：把扫描源整帧送到 LFB ----
 * 只做"扫描源 → 屏幕"，不同步、不改绘制目标。SGDS 的 FLIP 与
 * vbe_swap 都复用它，保证两条路径的像素结果完全一致。 */
/* 当前扫描源（上一帧）的物理基址；没有第二块时返回 0。 */
static const uint8_t *vbe_front_base(void) {
    int front;

    if (!vbe_is_enabled()) return 0;
    front = gpu_scanout_slot_index();
    if (front == 0) {
        return (const uint8_t *)(uintptr_t)vbe_backbuffer_phys();
    }
    return (const uint8_t *)(uintptr_t)vbe_second_buffer_phys();
}

/* 把当前扫描源整帧复制到 CPU 绘制目标。
 * 整帧帧切缓冲时用：新块必须先等于上一帧，随后按行 diff 才能只传
 * 真正变化的行带，而不是整屏 5.6MB。 */
void vbe_copy_front_to_back(void) {
    const uint8_t *src;
    uint32_t stride;
    uint32_t height;

    if (!vbe_is_enabled() || back == 0) return;
    if (back_slot < 0) return;
    if (back_slot == gpu_scanout_slot_index()) return;

    src = vbe_front_base();
    if (!src) return;

    stride = back_pitch_bytes;
    height = vbe_current.height;
    if (stride == 0 || height == 0) return;
    fast_copy_dwords(back, (const uint32_t *)src, (stride / 4u) * height);
}

/* 逐行比较绘制目标与扫描源，只上传不同的行带。
 * 返回上传的行带数量；负值表示需要调用方回退到整屏上传。
 *
 * 桌面一帧的变化通常只有几个窗口区域，按行合并成连续带之后真正上传
 * 的字节数往往不到整屏的十分之一；比较本身是纯内存读，比宿主往返
 * 便宜一个数量级。 */
static int vbe_upload_diff_rows(int slot) {
    const uint8_t *cur = (const uint8_t *)back;
    const uint8_t *ref = vbe_front_base();
    uint32_t stride = back_pitch_bytes;
    uint32_t width4 = (uint32_t)vbe_current.width * 4u;
    uint32_t height = vbe_current.height;
    int run = -1;
    int last_diff = -1;
    int bands = 0;

    if (!cur || !ref || stride == 0 || width4 == 0 || height == 0) return -1;

    gpu_batch_begin();
    for (uint32_t y = 0; y < height; y++) {
        const uint64_t *a = (const uint64_t *)(const void *)(cur + (uint64_t)y * stride);
        const uint64_t *b = (const uint64_t *)(const void *)(ref + (uint64_t)y * stride);
        uint32_t qwords = width4 / 8u;
        int same = 1;

        for (uint32_t i = 0; i < qwords; i++) {
            if (a[i] != b[i]) {
                same = 0;
                break;
            }
        }
        if (same && (width4 & 7u) != 0u) {
            uint32_t off = qwords * 8u;
            for (uint32_t i = off; i < width4; i++) {
                if (cur[(uint64_t)y * stride + i] != ref[(uint64_t)y * stride + i]) {
                    same = 0;
                    break;
                }
            }
        }

        if (!same) {
            if (run < 0) run = (int)y;
            last_diff = (int)y;
        } else if (run >= 0 && ((int)y - last_diff) > 12) {
            /* 间隙不超过 12 行就并入同一条带：带数直接决定批处理里
             * 的传输命令条数，带太多会把批次挤爆、退化成多次同步等待。 */
            if (gpu_scanout_upload_slot(slot, 0, (uint16_t)run,
                                        vbe_current.width,
                                        (uint16_t)(last_diff + 1 - run), 1) != 0) {
                gpu_batch_end();
                return -1;
            }
            bands++;
            run = -1;
        }
    }
    if (run >= 0) {
        if (gpu_scanout_upload_slot(slot, 0, (uint16_t)run, vbe_current.width,
                                    (uint16_t)(last_diff + 1 - run), 1) != 0) {
            gpu_batch_end();
            return -1;
        }
        bands++;
    }
    /* 异步提交：宿主往返与下一帧的 CPU 工作重叠。 */
    gpu_batch_end_async();
    return bands;
}

void vbe_present_scanout(void) {
    volatile uint32_t *fb32;
    uint32_t height;
    uint32_t lfb_stride;
    uint32_t back_stride;
    const uint32_t *src;

    if (!vbe_is_enabled()) return;

    /* 双缓冲 slot 模式：
     *   局部帧 —— 绘制目标就是扫描源，脏矩形早已上传，这里无事可做；
     *   整帧帧 —— 先按行 diff 只上传变化的行带，再切扫描输出。
     * 两种情况都不做整屏搬运，"每帧 5.6MB 上传"这一项彻底消失。 */
    if (back_slot >= 0 && gpu_scanout_slots() == 2) {
        if (back_slot != gpu_scanout_slot_index()) {
            if (vbe_upload_diff_rows(back_slot) >= 0) {
                (void)gpu_scanout_switch_slot(back_slot, 1);
            }
        }
        return;
    }

    /* 整屏搬运优先交给 GPU；任何失败（未启用/超时）都落回下面的
     * CPU 拷贝路径，行为与没有 GPU 时完全一致。 */
    if (gpu_copy_all() == 0) return;

    fb32 = (volatile uint32_t *)(uintptr_t)vbe_current.framebuffer;
    height = vbe_current.height;
    lfb_stride = vbe_current.pitch / 4;
    back_stride = back_pitch_bytes / 4;
    src = (const uint32_t *)(uintptr_t)BACKBUFFER_PHYS;

    if (lfb_stride == back_stride) {
        fast_copy_dwords(fb32, src, back_stride * height);
        return;
    }

    for (uint32_t y = 0; y < height; y++) {
        fast_copy_dwords(fb32 + y * lfb_stride, src + y * back_stride,
                         vbe_current.width);
    }
}

/* ---- 核心：把 backbuffer 全量 blit 到 LFB ----
 * SGDS 提交路径就绪时优先交给 sgds_present()：它负责统计与
 * "扫描面 → 屏幕"的统一出口；未就绪时走这条等价的老路径。 */
void vbe_swap(void) {
    if (!vbe_is_enabled()) return;

    if (sgds_present()) return;

    vbe_sync_backbuffer();
    vbe_present_scanout();
}

/* ---- 脏矩形：只 blit 一个矩形区域 ---- */
void vbe_swap_rect(uint16_t x, uint16_t y, uint16_t w, uint16_t h) {
    if (!vbe_is_enabled()) return;

    /* GPU 后端降级后需要一次整屏 CPU 重画：virtio 的扫描输出已经
     * 交还 VGA，屏幕上是 GPU 接管前的旧内容，只补当前脏矩形会在
     * 画面上留下明显的断层。整屏重画一次，之后恢复按矩形刷新。 */
    if (gpu_take_full_swap_request()) {
        vbe_swap();
        return;
    }

    if ((uint32_t)x + w > vbe_current.width) w = (uint16_t)(vbe_current.width - x);
    if ((uint32_t)y + h > vbe_current.height) h = (uint16_t)(vbe_current.height - y);
    if (w == 0 || h == 0) return;

    /* 双缓冲 slot 模式：矩形直接上传到"绘制目标所在 slot"的 device
     * resource，异步提交后立刻返回。宿主往返与下一帧的 CPU 工作重叠，
     * 这是"有 GPU 但仍然不跟手"的主要解法。
     * 前提是绘制目标就是当前扫描源（局部帧不切缓冲），否则内容会传到
     * 一块没在显示的 resource 上。 */
    if (back_slot >= 0 && gpu_scanout_slots() == 2 &&
        back_slot == gpu_scanout_slot_index()) {
        if (gpu_scanout_upload_slot(back_slot, x, y, w, h, 1) == 0) return;
    }

    /* 绘制目标不是扫描源时，先把这一块同步过去：GPU 只认扫描源那一段，
     * 不同步就会把旧像素刷到屏幕上（光标/局部刷新尤其明显）。 */
    uint32_t *scan_src = (uint32_t *)(uintptr_t)BACKBUFFER_PHYS;
    if (!vbe_backbuffer_is_scanout()) {
        uint32_t sstride = back_pitch_bytes / 4u;
        for (uint16_t row = 0; row < h; row++) {
            fast_copy_dwords(scan_src + (uint32_t)(y + row) * sstride + x,
                             back + (uint32_t)(y + row) * sstride + x, w);
        }
    }

    /* 大面积脏矩形交给 GPU 的 XY_SRC_COPY_BLT；失败自动回退。
     * virtio 扫描输出激活时 CPU 写 LFB 不再显示，所以小矩形也必须
     * 走 GPU——此时 GPU 是不可替代的呈现通路，不是可选的加速。 */
    if ((uint32_t)w * (uint32_t)h >= VBE_GPU_MIN_PIXELS ||
        gpu_scanout_active()) {
        if (gpu_copy_rect(x, y, w, h) == 0) return;
    }

    volatile uint32_t *fb32 = (volatile uint32_t *)(uintptr_t)vbe_current.framebuffer;
    uint32_t lfb_stride = vbe_current.pitch / 4;
    uint32_t back_stride = back_pitch_bytes / 4;

    /* 整行宽度且两张缓冲步长一致时，矩形在内存里是连续的，
     * 一次连续搬完成，省掉每行一次循环与函数调用开销。
     * 这是壁纸/最大化窗口/任务栏整列最常见的形态。 */
    if (x == 0 && lfb_stride == back_stride && w >= vbe_current.width) {
        fast_copy_dwords(fb32 + (uint32_t)y * lfb_stride, scan_src + (uint32_t)y * back_stride,
                         back_stride * (uint32_t)h);
        return;
    }

    for (uint16_t row = 0; row < h; row++) {
        fast_copy_dwords(fb32 + (uint32_t)(y + row) * lfb_stride + x,
                         scan_src + (uint32_t)(y + row) * back_stride + x, w);
    }
}

/* ---- 所有绘制都写 backbuffer ---- */

void vbe_fill_color(uint32_t color) {
    if (!vbe_is_enabled()) return;
    /* 按行填充：pitch 可能大于 width*4（硬件对齐），
     * 线性填会错位并越过 backbuffer 尾部。 */
    uint32_t stride = back_pitch_bytes / 4;
    for (uint32_t y = 0; y < vbe_current.height; y++) {
        fast_fill_dwords(back + y * stride, vbe_current.width, color);
    }
}

void vbe_fill_sky_blue(void) {
    vbe_fill_color(0x00BFE8FF);
}

/* 多核并行填充的行区间入口。
 * 与 vbe_fill_rect 的区别：不接收 y/h 而是 [y0,y1)，让调用方按行切片；
 * 仍遵守全局裁剪矩形，否则局部重绘时并行填充会把窗外的桌面涂掉。 */
void vbe_fill_rect_rows(uint16_t x, uint16_t w, uint16_t y0, uint16_t y1,
                        uint32_t color) {
    if (!vbe_is_enabled()) return;
    if (w == 0 || y1 <= y0) return;

    int x0 = (int)x;
    int x1 = (int)x + (int)w;
    int yy0 = (int)y0;
    int yy1 = (int)y1;

    if (g_clip_active) {
        if (x0 < g_clip_x0) x0 = g_clip_x0;
        if (x1 > g_clip_x1) x1 = g_clip_x1;
        if (yy0 < g_clip_y0) yy0 = g_clip_y0;
        if (yy1 > g_clip_y1) yy1 = g_clip_y1;
    }
    if (x1 > (int)vbe_current.width) x1 = (int)vbe_current.width;
    if (yy1 > (int)vbe_current.height) yy1 = (int)vbe_current.height;
    if (x0 >= x1 || yy0 >= yy1) return;

    uint32_t stride = back_pitch_bytes / 4;
    for (int yy = yy0; yy < yy1; yy++) {
        uint32_t *row = back + (uint32_t)yy * stride;
        /* 用展开的 64 位写填充整行区间：逐像素 C 循环在 QEMU TCG 下
         * 会产生 2 倍以上的指令数，壁纸背景每次局部重绘都要走这里。 */
        fast_fill_dwords(row + x0, (uint32_t)(x1 - x0), color);
    }
}

void vbe_put_pixel(uint16_t x, uint16_t y, uint32_t color) {
    if (!vbe_is_enabled()) return;
    if (x >= vbe_current.width || y >= vbe_current.height) return;
    if (g_clip_active) {
        if ((int)x < g_clip_x0 || (int)x >= g_clip_x1 ||
            (int)y < g_clip_y0 || (int)y >= g_clip_y1) {
            return;
        }
    }
    *back_ptr(x, y) = color;
}

uint32_t vbe_get_pixel(uint16_t x, uint16_t y) {
    if (!vbe_is_enabled()) return 0;
    if (x >= vbe_current.width || y >= vbe_current.height) return 0;
    return *back_ptr(x, y);
}

void vbe_blend_rect(uint16_t x, uint16_t y, uint16_t w, uint16_t h,
                    uint32_t color, uint8_t alpha) {
    if (!vbe_is_enabled() || alpha == 0) return;
    if (alpha == 255) {
        vbe_fill_rect(x, y, w, h, color);
        return;
    }

    int x0 = x;
    int y0 = y;
    int x1 = (int)x + w;
    int y1 = (int)y + h;

    if (g_clip_active) {
        if (x0 < g_clip_x0) x0 = g_clip_x0;
        if (y0 < g_clip_y0) y0 = g_clip_y0;
        if (x1 > g_clip_x1) x1 = g_clip_x1;
        if (y1 > g_clip_y1) y1 = g_clip_y1;
    }
    if (x0 >= x1 || y0 >= y1 || x0 >= (int)vbe_current.width ||
        y0 >= (int)vbe_current.height) {
        return;
    }

    uint32_t a = alpha;
    uint32_t ia = 255u - a;
    uint32_t sr = ((color >> 16) & 0xFFu) * a / 255u;
    uint32_t sg = ((color >> 8) & 0xFFu) * a / 255u;
    uint32_t sb = (color & 0xFFu) * a / 255u;

    /* 目标分量乘 ia/255 用查表代替逐像素整数除法：阴影与半透明面板
     * 是窗口重绘里面积最大的混合操作，每像素 3 次除法会直接吃掉
     * 几十毫秒。表只有 256 项，每次调用重建一次即可。 */
    uint8_t mul[256];
    for (uint32_t i = 0; i < 256u; i++) {
        mul[i] = (uint8_t)(i * ia / 255u);
    }

    for (int row = y0; row < y1; row++) {
        uint32_t *line = back_ptr((uint16_t)x0, (uint16_t)row);
        for (int col = x0; col < x1; col++) {
            uint32_t d = line[col - x0];
            uint32_t dr = mul[(d >> 16) & 0xFFu];
            uint32_t dg = mul[(d >> 8) & 0xFFu];
            uint32_t db = mul[d & 0xFFu];
            line[col - x0] = 0xFF000000u | ((dr + sr) << 16) | ((dg + sg) << 8) | (db + sb);
        }
    }
}

void vbe_blit_argb(const uint32_t *src, int src_stride,
                   int x, int y, int w, int h) {
    if (!vbe_is_enabled() || !src || w <= 0 || h <= 0) return;

    int x0 = x;
    int y0 = y;
    int x1 = x + w;
    int y1 = y + h;

    if (x1 > (int)vbe_current.width) x1 = (int)vbe_current.width;
    if (y1 > (int)vbe_current.height) y1 = (int)vbe_current.height;

    if (g_clip_active) {
        if (x0 < g_clip_x0) x0 = g_clip_x0;
        if (y0 < g_clip_y0) y0 = g_clip_y0;
        if (x1 > g_clip_x1) x1 = g_clip_x1;
        if (y1 > g_clip_y1) y1 = g_clip_y1;
    }
    if (x0 >= x1 || y0 >= y1 || x0 >= (int)vbe_current.width ||
        y0 >= (int)vbe_current.height) {
        return;
    }

    for (int row = y0; row < y1; row++) {
        uint32_t *dst = back_ptr((uint16_t)x0, (uint16_t)row);
        const uint32_t *s = src + (uint32_t)(row - y) * (uint32_t)src_stride +
                            (uint32_t)(x0 - x);
        fast_copy_dwords((volatile uint32_t *)dst, s, (uint32_t)(x1 - x0));
    }
}

void vbe_fill_rect(uint16_t x, uint16_t y, uint16_t w, uint16_t h, uint32_t color) {    if (!vbe_is_enabled()) return;

    int x0 = x;
    int y0 = y;
    int x1 = (int)x + (int)w;
    int y1 = (int)y + (int)h;

    if (x1 > (int)vbe_current.width) x1 = (int)vbe_current.width;
    if (y1 > (int)vbe_current.height) y1 = (int)vbe_current.height;
    if (g_clip_active) {
        if (x0 < g_clip_x0) x0 = g_clip_x0;
        if (y0 < g_clip_y0) y0 = g_clip_y0;
        if (x1 > g_clip_x1) x1 = g_clip_x1;
        if (y1 > g_clip_y1) y1 = g_clip_y1;
    }
    if (x0 >= x1 || y0 >= y1 || x0 >= (int)vbe_current.width ||
        y0 >= (int)vbe_current.height) {
        return;
    }

    for (int row = y0; row < y1; row++) {
        uint32_t *r = back_ptr((uint16_t)x0, (uint16_t)row);
        fast_fill_dwords(r, (uint32_t)(x1 - x0), color);
    }
}

/* save/restore 保留 —— 纯 RAM 操作，还能用 */
void vbe_save_rect(uint16_t x, uint16_t y, uint16_t w, uint16_t h, uint32_t *buf) {
    if (!vbe_is_enabled() || !buf) return;
    uint32_t idx = 0;
    for (uint16_t row = 0; row < h; row++) {
        uint32_t *src = back_ptr(x, y + row);
        for (uint16_t col = 0; col < w; col++) {
            buf[idx++] = src[col];
        }
    }
}

void vbe_restore_rect(uint16_t x, uint16_t y, uint16_t w, uint16_t h, const uint32_t *buf) {
    if (!vbe_is_enabled() || !buf) return;
    for (uint16_t row = 0; row < h; row++) {
        uint32_t *dst = back_ptr(x, y + row);
        fast_copy_dwords((volatile uint32_t *)dst, buf + (uint32_t)row * w, w);
    }
}

/* ============================================================
 * 覆盖率掩码绘制（SlyerType 字形上屏）
 * ------------------------------------------------------------
 * 掩码来自平滑光栅器：每个字节代表一个像素的字形覆盖率。
 * 背景已知时（终端）直接用 bg 参与混合，避免回读 uncached 显存；
 * GUI 的透明文本才需要读取 backbuffer 现有像素。
 * ============================================================ */

/* 除以 255 的精确快速形式（x <= 65025）：用乘法移位代替整数除法。
 * 逐像素混合里每像素有 3 次除法，换成这个后字形/阴影混合快很多。 */
static inline uint32_t div255(uint32_t x) {
    return (x * 257u + 32768u) >> 16;
}

static inline uint32_t blend_over(uint32_t dst, uint32_t src, uint32_t a) {
    if (a == 0) return dst;
    if (a >= 255) return src;

    uint32_t dr = (dst >> 16) & 0xFFu;
    uint32_t dg = (dst >> 8) & 0xFFu;
    uint32_t db = dst & 0xFFu;
    uint32_t sr = (src >> 16) & 0xFFu;
    uint32_t sg = (src >> 8) & 0xFFu;
    uint32_t sb = src & 0xFFu;
    uint32_t inv = 255u - a;

    uint32_t r = div255(sr * a + dr * inv + 127u);
    uint32_t g = div255(sg * a + dg * inv + 127u);
    uint32_t b = div255(sb * a + db * inv + 127u);
    return (r << 16) | (g << 8) | b;
}

void vbe_draw_mask_buf(int x, int y, int w, int h,
                       const uint8_t *mask, int stride, uint32_t fg) {
    if (!vbe_is_enabled() || !mask || w <= 0 || h <= 0 || stride < w) return;

    int x0 = x;
    int y0 = y;
    int x1 = x + w;
    int y1 = y + h;
    int mx = 0;
    int my = 0;

    if (x0 < 0) { mx = -x0; x0 = 0; }
    if (y0 < 0) { my = -y0; y0 = 0; }
    if (x1 > (int)vbe_current.width) x1 = (int)vbe_current.width;
    if (y1 > (int)vbe_current.height) y1 = (int)vbe_current.height;

    if (g_clip_active) {
        if (x0 < g_clip_x0) { mx += g_clip_x0 - x0; x0 = g_clip_x0; }
        if (y0 < g_clip_y0) { my += g_clip_y0 - y0; y0 = g_clip_y0; }
        if (x1 > g_clip_x1) x1 = g_clip_x1;
        if (y1 > g_clip_y1) y1 = g_clip_y1;
    }
    if (x0 >= x1 || y0 >= y1) return;

    uint32_t back_stride = back_pitch_bytes / 4;
    for (int row = y0; row < y1; row++) {
        const uint8_t *m = mask + (uint32_t)(my + row - y) * (uint32_t)stride
                           + (uint32_t)mx;
        uint32_t *line = back + (uint32_t)row * back_stride;
        for (int col = x0; col < x1; col++) {
            uint32_t a = m[col - x0];
            if (a != 0) {
                line[col] = blend_over(line[col], fg, a);
            }
        }
    }
}

void vbe_draw_mask_fb(int x, int y, int w, int h,
                      const uint8_t *mask, int stride,
                      uint32_t fg, uint32_t bg) {
    if (!vbe_is_enabled() || !mask || w <= 0 || h <= 0 || stride < w) return;

    int x0 = x;
    int y0 = y;
    int x1 = x + w;
    int y1 = y + h;
    int mx = 0;
    int my = 0;

    if (x0 < 0) { mx = -x0; x0 = 0; }
    if (y0 < 0) { my = -y0; y0 = 0; }
    if (x1 > (int)vbe_current.width) x1 = (int)vbe_current.width;
    if (y1 > (int)vbe_current.height) y1 = (int)vbe_current.height;
    if (x0 >= x1 || y0 >= y1) return;

    for (int row = y0; row < y1; row++) {
        const uint8_t *m = mask + (uint32_t)(my + row - y) * (uint32_t)stride
                           + (uint32_t)mx;
        volatile uint32_t *line =
            (volatile uint32_t *)((uint8_t *)(uintptr_t)vbe_current.framebuffer +
                                  (uint32_t)row * vbe_current.pitch);
        for (int col = x0; col < x1; col++) {
            uint32_t a = m[col - x0];
            if (a != 0) {
                line[col] = blend_over(bg, fg, a);
            }
        }
    }
}

/* ============================================================
 * 16x32 bitmap font
 * ============================================================ */
extern const uint8_t font16x32[256][32][2];
#define FONT16_W  16
#define FONT16_H  32

/* 行位图 → 像素查表。
 * 终端底色/前景色长时间不变，逐像素判断"这一位是前景还是背景"
 * 在 TCG/无 GPU 环境下是主要开销；把 256 种字节值展开成 8 个 dword
 * 后，每行字模只需要 2 次查表 + 16 次顺序写。
 * 表只在颜色变化时重建（2KB dword × 8 = 8KB）。 */
static uint32_t g_lut_fg = 0xFFFFFFFFu;
static uint32_t g_lut_bg = 0xFFFFFFFFu;
static uint32_t g_row_lut[256][8];
/* 128 位版本：每行 16 像素 = 64 字节 = 4 次 16B 写（原来是 16 次 4B 写）。
 * QEMU/TCG 下每次显存写都有固定开销，指令数降到 1/4 直接换算成
 * 文本输出的延迟。LUT 本身按 16 字节对齐。 */
static __m128i g_row_lut128[256][2] __attribute__((aligned(16)));

static void build_row_lut(uint32_t fg, uint32_t bg) {
    if (fg == g_lut_fg && bg == g_lut_bg) return;
    for (int b = 0; b < 256; b++) {
        uint32_t *row = g_row_lut[b];
        for (int i = 0; i < 8; i++) {
            row[i] = (b & (0x80 >> i)) ? fg : bg;
        }
        g_row_lut128[b][0] = _mm_set_epi32((int)row[3], (int)row[2],
                                           (int)row[1], (int)row[0]);
        g_row_lut128[b][1] = _mm_set_epi32((int)row[7], (int)row[6],
                                           (int)row[5], (int)row[4]);
    }
    g_lut_fg = fg;
    g_lut_bg = bg;
}

void vbe_draw_char(uint16_t cx, uint16_t cy, char c, uint32_t fg, uint32_t bg) {
    if (!vbe_is_enabled()) return;
    uint16_t px = (uint16_t)(cx * FONT16_W);
    uint16_t py = (uint16_t)(cy * FONT16_H);
    if ((uint32_t)px + FONT16_W > vbe_current.width) return;
    if ((uint32_t)py + FONT16_H > vbe_current.height) return;

    /* 平滑字体优先；字体不覆盖该码位时回退点阵。 */
    if (g_smooth_text &&
        slyertype_draw_cell_buf_opaque(px, py, FONT16_W, FONT16_H,
                                       (uint32_t)(uint8_t)c, fg, bg)) {
        return;
    }

    build_row_lut(fg, bg);

    const uint8_t (*glyph)[2] = font16x32[(uint8_t)c];
    uint32_t back_stride = back_pitch_bytes / 4;
    for (int row = 0; row < FONT16_H; row++) {
        uint8_t *line = (uint8_t *)(void *)(back +
                         (uint32_t)(py + row) * back_stride + px);
        __m128i l0 = g_row_lut128[glyph[row][0]][0];
        __m128i l1 = g_row_lut128[glyph[row][0]][1];
        __m128i r0 = g_row_lut128[glyph[row][1]][0];
        __m128i r1 = g_row_lut128[glyph[row][1]][1];
        _mm_storeu_si128((__m128i *)(void *)line, l0);
        _mm_storeu_si128((__m128i *)(void *)(line + 16), l1);
        _mm_storeu_si128((__m128i *)(void *)(line + 32), r0);
        _mm_storeu_si128((__m128i *)(void *)(line + 48), r1);
    }
}

void vbe_draw_string(const char *s, uint16_t cx, uint16_t cy, uint32_t fg, uint32_t bg) {
    if (!vbe_is_enabled()) return;
    while (*s) {
        vbe_draw_char(cx, cy, *s++, fg, bg);
        cx++;
    }
}

/* 像素坐标单字符绘制（backbuffer + 裁剪）。ASCII 与 UTF-8 两条路径共用。 */
static void draw_ascii_px(uint16_t x, uint16_t y, uint8_t ch,
                          uint32_t fg, uint32_t bg) {
    if ((uint32_t)x + FONT16_W > vbe_current.width) return;
    if ((uint32_t)y + FONT16_H > vbe_current.height) return;

    if (g_smooth_text &&
        slyertype_draw_cell_buf_opaque(x, y, FONT16_W, FONT16_H,
                                       (uint32_t)ch, fg, bg)) {
        return;
    }

    uint32_t stride = back_pitch_bytes / 4;
    const uint8_t (*glyph)[2] = font16x32[ch];

    for (int row = 0; row < FONT16_H; row++) {
        int py = (int)y + row;
        if (g_clip_active && (py < g_clip_y0 || py >= g_clip_y1)) continue;

        uint32_t *line = back + (uint32_t)py * stride + x;
        uint8_t left = glyph[row][0];
        uint8_t right = glyph[row][1];
        for (int i = 0; i < 16; i++) {
            int pxx = (int)x + i;
            if (g_clip_active && (pxx < g_clip_x0 || pxx >= g_clip_x1)) continue;
            uint8_t bit = (i < 8) ? (uint8_t)((left >> (7 - i)) & 1u)
                                  : (uint8_t)((right >> (15 - i)) & 1u);
            line[i] = bit ? fg : bg;
        }
    }
}

/* 像素坐标文本：GUI 组件需要 16px 网格之外的位置。
 * 不走 g_row_lut：GUI 的前景/背景色组合多，缓存会频繁重建；
 * 直接逐位写 dword，文本量小，开销可以接受。 */
void vbe_draw_text_px(uint16_t x, uint16_t y, const char *s, uint32_t fg, uint32_t bg) {
    if (!vbe_is_enabled()) return;

    uint16_t px = x;
    while (*s) {
        if ((uint32_t)px + FONT16_W > vbe_current.width) return;
        if ((uint32_t)y + FONT16_H > vbe_current.height) return;
        draw_ascii_px(px, y, (uint8_t)(*s), fg, bg);
        px = (uint16_t)(px + FONT16_W);
        s++;
    }
}

/* UTF-8 文本宽度（像素）：GUI 布局计算用，不写像素 */
uint16_t vbe_utf8_width_px(const char *s) {
    if (!s) return 0;
    int cols = 0;
    int i = 0;
    while (s[i]) {
        uint32_t cp = 0;
        int used = utf8_decode((const uint8_t *)s + i, 4, &cp);
        if (used <= 0) { i++; continue; }
        cols += utf32_width(cp);
        i += used;
    }
    return (uint16_t)(cols * FONT16_W);
}

/* UTF-8 文本绘制：ASCII 16px，汉字 32px，遇到非法字节跳过 1 字节 */
void vbe_draw_utf8_px(uint16_t x, uint16_t y, const char *s, uint32_t fg, uint32_t bg) {
    if (!vbe_is_enabled() || !s) return;

    uint16_t px = x;
    int i = 0;
    while (s[i]) {
        uint32_t cp = 0;
        int used = utf8_decode((const uint8_t *)s + i, 4, &cp);
        if (used <= 0) { i++; continue; }

        int w = utf32_width(cp);
        if (w == 0) { i += used; continue; }

        if (w == 2) {
            if ((uint32_t)px + FONT_CJK_W > vbe_current.width) return;
            vbe_draw_cjk_px(px, y, cp, fg, bg);
            px = (uint16_t)(px + FONT_CJK_W);
        } else {
            if ((uint32_t)px + FONT16_W > vbe_current.width) return;
            draw_ascii_px(px, y, (uint8_t)cp, fg, bg);
            px = (uint16_t)(px + FONT16_W);
        }
        i += used;
    }
}

/* 透明背景的 ASCII 绘制：只写前景像素 */
static void draw_ascii_transparent(uint16_t x, uint16_t y, uint8_t ch, uint32_t fg) {
    if ((uint32_t)x + FONT16_W > vbe_current.width) return;
    if ((uint32_t)y + FONT16_H > vbe_current.height) return;

    if (g_smooth_text &&
        slyertype_draw_cell_buf(x, y, FONT16_W, FONT16_H,
                                (uint32_t)ch, fg)) {
        return;
    }

    uint32_t stride = back_pitch_bytes / 4;
    const uint8_t (*glyph)[2] = font16x32[ch];

    for (int row = 0; row < FONT16_H; row++) {
        int py = (int)y + row;
        if (g_clip_active && (py < g_clip_y0 || py >= g_clip_y1)) continue;

        uint32_t *line = back + (uint32_t)py * stride + x;
        uint8_t left = glyph[row][0];
        uint8_t right = glyph[row][1];
        for (int i = 0; i < 16; i++) {
            int pxx = (int)x + i;
            if (g_clip_active && (pxx < g_clip_x0 || pxx >= g_clip_x1)) continue;
            uint8_t bit = (i < 8) ? (uint8_t)((left >> (7 - i)) & 1u)
                                  : (uint8_t)((right >> (15 - i)) & 1u);
            if (bit) line[i] = fg;
        }
    }
}

void vbe_draw_utf8_transparent(uint16_t x, uint16_t y, const char *s, uint32_t fg) {
    if (!vbe_is_enabled() || !s) return;

    uint16_t px = x;
    int i = 0;
    while (s[i]) {
        uint32_t cp = 0;
        int used = utf8_decode((const uint8_t *)s + i, 4, &cp);
        if (used <= 0) { i++; continue; }

        int w = utf32_width(cp);
        if (w == 0) { i += used; continue; }

        if (w == 2) {
            if ((uint32_t)px + FONT_CJK_W > vbe_current.width) return;
            vbe_draw_cjk_transparent(px, y, cp, fg);
            px = (uint16_t)(px + FONT_CJK_W);
        } else {
            if ((uint32_t)px + FONT16_W > vbe_current.width) return;
            draw_ascii_transparent(px, y, (uint8_t)cp, fg);
            px = (uint16_t)(px + FONT16_W);
        }
        i += used;
    }
}

/* 带宽度上限的 UTF-8 绘制：超出 max_px 就停下，宁可少画也不越界。
 * 返回实际绘制的像素宽度，调用方据此决定是否补 "..."。 */
uint16_t vbe_draw_utf8_max_px(uint16_t x, uint16_t y, const char *s,
                              uint16_t max_px, uint32_t fg, uint32_t bg) {
    if (!vbe_is_enabled() || !s) return 0;

    uint16_t px = x;
    int i = 0;
    while (s[i]) {
        uint32_t cp = 0;
        int used = utf8_decode((const uint8_t *)s + i, 4, &cp);
        if (used <= 0) { i++; continue; }

        int w = utf32_width(cp);
        if (w == 0) { i += used; continue; }

        uint16_t need = (uint16_t)(w * FONT16_W);
        if ((uint32_t)(px - x) + need > max_px) break;

        if (w == 2) {
            vbe_draw_cjk_px(px, y, cp, fg, bg);
        } else {
            draw_ascii_px(px, y, (uint8_t)cp, fg, bg);
        }
        px = (uint16_t)(px + need);
        i += used;
    }
    return (uint16_t)(px - x);
}

/* ============================================================
 * 文本终端直写帧缓冲
 * ============================================================ */

static inline volatile uint32_t *fb_ptr(uint16_t x, uint16_t y) {
    return (volatile uint32_t *)((uint8_t *)(uintptr_t)vbe_current.framebuffer +
                                 (uint32_t)y * vbe_current.pitch +
                                 (uint32_t)x * 4u);
}

/* ---- GPU 扫描输出激活时的终端呈现 ----
 * virtio-vga 一旦 SET_SCANOUT 就永久离开 VGA 兼容模式，CPU 直写
 * LFB 不再显示。此时把 vbe_fb_* 的绘制目标改成 backbuffer，累积
 * 脏矩形；tty 的 gfx_present() 在合适的粒度调 vbe_fb_present()，
 * 一次 GPU transfer+flush 把整块脏区送上屏。
 *
 * 没有 GPU 时 fb_gpu_mode() 恒为 0，所有函数保持原来的直写 LFB
 * 路径，行为与之前完全一致。 */
static int      fb_dirty;
static uint16_t fb_dx0, fb_dy0, fb_dx1, fb_dy1;

static inline int fb_gpu_mode(void) {
    return gpu_scanout_active();
}

static void fb_mark_dirty(int x, int y, int w, int h) {
    if (w <= 0 || h <= 0) {
        return;
    }
    int x1 = x + w;
    int y1 = y + h;
    if (x < 0) x = 0;
    if (y < 0) y = 0;
    if (x1 > (int)vbe_current.width) x1 = (int)vbe_current.width;
    if (y1 > (int)vbe_current.height) y1 = (int)vbe_current.height;
    if (x >= x1 || y >= y1) {
        return;
    }

    if (!fb_dirty) {
        fb_dx0 = (uint16_t)x;
        fb_dy0 = (uint16_t)y;
        fb_dx1 = (uint16_t)x1;
        fb_dy1 = (uint16_t)y1;
        fb_dirty = 1;
        return;
    }

    if (x < (int)fb_dx0) fb_dx0 = (uint16_t)x;
    if (y < (int)fb_dy0) fb_dy0 = (uint16_t)y;
    if (x1 > (int)fb_dx1) fb_dx1 = (uint16_t)x1;
    if (y1 > (int)fb_dy1) fb_dy1 = (uint16_t)y1;
}

/* 把累积的脏矩形一次性交给 GPU 上屏。
 * 没有脏区时是空操作；非 GPU 模式下 fb_dirty 永远为 0。 */
void vbe_fb_present(void) {
    if (!fb_dirty) {
        return;
    }
    fb_dirty = 0;
    vbe_swap_rect(fb_dx0, fb_dy0,
                  (uint16_t)(fb_dx1 - fb_dx0),
                  (uint16_t)(fb_dy1 - fb_dy0));

    /* virtio-gpu 的扫描输出是在"第一次真正上屏"时才接管的，所以
     * gpu_start() 返回时 gpu_scanout_active() 还是 0。把平滑字体的
     * 自动切换挂在接管发生的那一刻，任何引导路径、任何首次刷新时机
     * 都能命中。接管后字形合成走 GPU 上屏，抗锯齿不再额外消耗 CPU
     * 逐像素混合；没有 GPU 时永远走不到这里，保持点阵字体。 */
    if (!g_smooth_auto_done && gpu_scanout_active()) {
        g_smooth_auto_done = 1;
        if (!g_smooth_text) {
            g_smooth_text = 1;
            kserial_puts("[GPU] scanout taken, smooth text on\n");
        }
    }
}

void vbe_fb_clear(uint32_t color) {
    if (!vbe_is_enabled()) return;

    if (fb_gpu_mode()) {
        uint32_t bstride = back_pitch_bytes / 4u;
        for (uint32_t y = 0; y < vbe_current.height; y++) {
            fast_fill_dwords(back + y * bstride, vbe_current.width, color);
        }
        fb_mark_dirty(0, 0, vbe_current.width, vbe_current.height);
        return;
    }

    uint32_t stride = vbe_current.pitch / 4;
    volatile uint32_t *fb = (volatile uint32_t *)(uintptr_t)vbe_current.framebuffer;
    for (uint32_t y = 0; y < vbe_current.height; y++) {
        /* 逐像素 volatile 写在 QEMU TCG 下要执行上百万条指令，
         * rep stosq 一条指令填完整行。 */
        fast_fill_dwords((uint32_t *)(uintptr_t)(fb + y * stride),
                         vbe_current.width, color);
    }
}

void vbe_fb_fill_rect(uint16_t x, uint16_t y, uint16_t w, uint16_t h, uint32_t color) {
    if (!vbe_is_enabled()) return;
    if ((uint32_t)x + w > vbe_current.width) return;
    if ((uint32_t)y + h > vbe_current.height) return;

    if (fb_gpu_mode()) {
        vbe_fill_rect(x, y, w, h, color);
        fb_mark_dirty(x, y, w, h);
        return;
    }

    uint32_t stride = vbe_current.pitch / 4;
    volatile uint32_t *fb = (volatile uint32_t *)(uintptr_t)vbe_current.framebuffer;
    for (uint16_t row = 0; row < h; row++) {
        fast_fill_dwords(
            (uint32_t *)(uintptr_t)(fb + (uint32_t)(y + row) * stride + x),
            w, color);
    }
}

void vbe_fb_draw_char(uint16_t cx, uint16_t cy, char c, uint32_t fg, uint32_t bg) {
    if (!vbe_is_enabled()) return;
    uint16_t px = (uint16_t)(cx * FONT16_W);
    uint16_t py = (uint16_t)(cy * FONT16_H);
    if ((uint32_t)px + FONT16_W > vbe_current.width) return;
    if ((uint32_t)py + FONT16_H > vbe_current.height) return;

    if (fb_gpu_mode()) {
        /* 复用 backbuffer 版本：平滑字形与点阵回退都在里面 */
        vbe_draw_char(cx, cy, c, fg, bg);
        fb_mark_dirty(px, py, FONT16_W, FONT16_H);
        return;
    }

    /* 终端直写优先走 SlyerType 平滑字形。字形掩码由引擎按
     * (码位, 字号, 单元格) 缓存，重复字符不会重新光栅化，
     * 因此这里只付一次掩码混合的代价，而不是每字符解析轮廓。
     * 字体未就绪 / 未覆盖的字符回退 16×32 点阵。 */
    if (g_smooth_text && slyertype_available() &&
        slyertype_draw_cell_fb((int)px, (int)py, FONT16_W, FONT16_H,
                               (uint32_t)(uint8_t)c, fg, bg)) {
        return;
    }

    /* 回退：16×32 点阵查表直写。 */
    build_row_lut(fg, bg);

    /* 先把整行拼到局部缓冲，再用 rep movsq 搬到显存。
     * QEMU 对 rep movsq 走块搬运快速路径，而针对显存的单条 16B
     * store 每次都要走慢路径；终端每字符 32 行，用 rep 明显更快。 */
    const uint8_t (*glyph)[2] = font16x32[(uint8_t)c];
    uint8_t rowbuf[FONT16_W * 4];

    for (int row = 0; row < FONT16_H; row++) {
        _mm_storeu_si128((__m128i *)(void *)(rowbuf + 0),
                         g_row_lut128[glyph[row][0]][0]);
        _mm_storeu_si128((__m128i *)(void *)(rowbuf + 16),
                         g_row_lut128[glyph[row][0]][1]);
        _mm_storeu_si128((__m128i *)(void *)(rowbuf + 32),
                         g_row_lut128[glyph[row][1]][0]);
        _mm_storeu_si128((__m128i *)(void *)(rowbuf + 48),
                         g_row_lut128[glyph[row][1]][1]);

        uint8_t *d = (uint8_t *)(void *)fb_ptr(px, (uint16_t)(py + row));
        const uint8_t *s = rowbuf;
        uint64_t qwords = (FONT16_W * 4u) / 8u;
        __asm__ volatile ("cld\n\trep movsq"
                          : "+D"(d), "+S"(s), "+c"(qwords)
                          :
                          : "memory");
    }
}

/* ============================================================
 * 32x32 中文点阵
 * ------------------------------------------------------------
 * 汉字在终端里占两个 16px 单元格（32px 宽）、正好 32px 高。
 * 字形数据按 Unicode 升序存放，二分查找；未收录的字画一个
 * 1px 空心方框，明确告诉用户"这里缺字"，而不是留白造成错觉。
 * ============================================================ */

/* 缺字占位框的第 row 行位图 */
static inline uint32_t missing_row_bits(int row) {
    if (row == 0 || row == FONT_CJK_H - 1) return 0xFFFFFFFFu;
    return 0x80000001u;
}

void vbe_fb_draw_cjk(uint16_t cx, uint16_t cy, uint32_t cp, uint32_t fg, uint32_t bg) {
    if (!vbe_is_enabled()) return;
    uint32_t px = (uint32_t)cx * FONT16_W;
    uint32_t py = (uint32_t)cy * FONT16_H;
    if (px + FONT_CJK_W > vbe_current.width) return;
    if (py + FONT_CJK_H > vbe_current.height) return;

    if (fb_gpu_mode()) {
        /* 复用 backbuffer 版本（平滑字形 + 点阵回退 + 缺字方框） */
        vbe_draw_cjk_px((uint16_t)px, (uint16_t)py, cp, fg, bg);
        fb_mark_dirty((int)px, (int)py, FONT_CJK_W, FONT_CJK_H);
        return;
    }

    /* 与 ASCII 直写一致：优先平滑字形，缺字再回退 32×32 点阵。 */
    if (cp != 0 && g_smooth_text && slyertype_available() &&
        slyertype_draw_cell_fb((int)px, (int)py, FONT_CJK_W, FONT_CJK_H,
                               cp, fg, bg)) {
        return;
    }

    const uint32_t *bm = font_cjk_bitmap(cp);
    for (int row = 0; row < FONT_CJK_H; row++) {
        uint32_t bits = bm ? bm[row] : missing_row_bits(row);
        volatile uint32_t *line = fb_ptr((uint16_t)px, (uint16_t)(py + row));
        if (bits == 0) {
            for (int i = 0; i < FONT_CJK_W; i++) line[i] = bg;
            continue;
        }
        if (bits == 0xFFFFFFFFu) {
            for (int i = 0; i < FONT_CJK_W; i++) line[i] = fg;
            continue;
        }
        for (int i = 0; i < FONT_CJK_W; i++) {
            line[i] = (bits & (0x80000000u >> i)) ? fg : bg;
        }
    }
}

void vbe_draw_cjk_px(uint16_t x, uint16_t y, uint32_t cp, uint32_t fg, uint32_t bg) {
    if (!vbe_is_enabled()) return;
    if ((uint32_t)x + FONT_CJK_W > vbe_current.width) return;
    if ((uint32_t)y + FONT_CJK_H > vbe_current.height) return;

    if (slyertype_draw_cell_buf_opaque(x, y, FONT_CJK_W, FONT_CJK_H,
                                       cp, fg, bg)) {
        return;
    }

    const uint32_t *bm = font_cjk_bitmap(cp);
    uint32_t stride = back_pitch_bytes / 4;

    for (int row = 0; row < FONT_CJK_H; row++) {
        int py = (int)y + row;
        if (g_clip_active && (py < g_clip_y0 || py >= g_clip_y1)) continue;
        uint32_t bits = bm ? bm[row] : missing_row_bits(row);
        uint32_t *line = back + (uint32_t)py * stride + x;
        for (int i = 0; i < FONT_CJK_W; i++) {
            int pxx = (int)x + i;
            if (g_clip_active && (pxx < g_clip_x0 || pxx >= g_clip_x1)) continue;
            line[i] = (bits & (0x80000000u >> i)) ? fg : bg;
        }
    }
}

/* 透明背景版本：只写前景像素。
 * GUI 的选区高亮、渐变背景、候选窗底色都需要"字形叠加"，
 * 用不透明版本会把底下的高亮整块盖掉。 */
void vbe_draw_cjk_transparent(uint16_t x, uint16_t y, uint32_t cp, uint32_t fg) {
    if (!vbe_is_enabled()) return;
    if ((uint32_t)x + FONT_CJK_W > vbe_current.width) return;
    if ((uint32_t)y + FONT_CJK_H > vbe_current.height) return;

    if (g_smooth_text &&
        slyertype_draw_cell_buf(x, y, FONT_CJK_W, FONT_CJK_H, cp, fg)) {
        return;
    }

    const uint32_t *bm = font_cjk_bitmap(cp);
    if (!bm) {
        /* 缺字：只画一个 1px 方框，保留底色 */
        for (int row = 0; row < FONT_CJK_H; row++) {
            uint32_t bits = missing_row_bits(row);
            int py = (int)y + row;
            if (g_clip_active && (py < g_clip_y0 || py >= g_clip_y1)) continue;
            uint32_t *line = back + (uint32_t)py * (back_pitch_bytes / 4) + x;
            for (int i = 0; i < FONT_CJK_W; i++) {
                int pxx = (int)x + i;
                if (g_clip_active && (pxx < g_clip_x0 || pxx >= g_clip_x1)) continue;
                if (bits & (0x80000000u >> i)) line[i] = fg;
            }
        }
        return;
    }

    uint32_t stride = back_pitch_bytes / 4;
    for (int row = 0; row < FONT_CJK_H; row++) {
        uint32_t bits = bm[row];
        if (!bits) continue;
        int py = (int)y + row;
        if (g_clip_active && (py < g_clip_y0 || py >= g_clip_y1)) continue;
        uint32_t *line = back + (uint32_t)py * stride + x;
        for (int i = 0; i < FONT_CJK_W; i++) {
            int pxx = (int)x + i;
            if (g_clip_active && (pxx < g_clip_x0 || pxx >= g_clip_x1)) continue;
            if (bits & (0x80000000u >> i)) line[i] = fg;
        }
    }
}

void vbe_fb_scroll_up(uint16_t pixel_rows, uint32_t fill_color) {
    if (!vbe_is_enabled() || pixel_rows == 0) return;
    if (pixel_rows >= vbe_current.height) {
        vbe_fb_clear(fill_color);
        return;
    }

    if (fb_gpu_mode()) {
        uint32_t bstride = back_pitch_bytes / 4u;
        uint32_t width = vbe_current.width;
        uint32_t height = vbe_current.height;
        uint32_t rows = height - pixel_rows;

        /* 步长等于宽度时整屏在内存里连续，一次搬完；否则逐行。
         * 5.6MB 的整屏搬移在 QEMU TCG 下是终端滚屏的主要成本，
         * 真机的 SSE2 拷贝带宽足以把它压到亚毫秒级。 */
        if (bstride == width) {
            fast_copy_dwords(back,
                             back + (uint32_t)pixel_rows * bstride,
                             rows * bstride);
        } else {
            for (uint32_t y = 0; y < rows; y++) {
                fast_copy_dwords(back + y * bstride,
                                 back + (y + pixel_rows) * bstride, width);
            }
        }
        for (uint32_t y = rows; y < height; y++) {
            fast_fill_dwords(back + y * bstride, width, fill_color);
        }
        fb_mark_dirty(0, 0, (int)width, (int)height);
        return;
    }

    uint32_t stride = vbe_current.pitch / 4;
    uint32_t width = vbe_current.width;
    uint32_t height = vbe_current.height;
    volatile uint32_t *fb = (volatile uint32_t *)(uintptr_t)vbe_current.framebuffer;
    uint32_t rows = height - pixel_rows;

    /* 直写 LFB 的滚动同样按"整屏连续一次搬"处理：
     * 步长等于宽度时 1600×900 的屏幕在显存里就是一段连续内存。 */
    if (stride == width) {
        fast_copy_dwords(fb,
                         (const uint32_t *)(uintptr_t)(fb + (uint32_t)pixel_rows * stride),
                         rows * stride);
    } else {
        for (uint32_t y = 0; y < rows; y++) {
            fast_copy_dwords(fb + y * stride,
                             (const uint32_t *)(uintptr_t)(fb + (y + pixel_rows) * stride),
                             width);
        }
    }
    for (uint32_t y = rows; y < height; y++) {
        fast_fill_dwords((uint32_t *)(uintptr_t)(fb + y * stride), width, fill_color);
    }
}
