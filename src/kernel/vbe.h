#ifndef VBE_H
#define VBE_H

#include <stdint.h>

/* VBE 结果由 bootloader (pm.asm) 存在 0x7DF0 */
#define VBE_INFO_PTR   ((vbe_info_t *)0x7DF0)
#define VBE_MAGIC_OK   0xA1B2

typedef struct __attribute__((packed)) {
    uint16_t magic;          /* 0xA1B2 = VBE OK */
    uint32_t framebuffer;    /* 物理地址 */
    uint16_t width;
    uint16_t height;
    uint8_t  bpp;
    uint16_t pitch;          /* BytesPerScanLine */
    uint8_t  pad[3];         /* 13..15：对齐到 16，pm.asm 不写这段 */
    uint16_t vbe_status;     /* 16：最后一次 4F00/4F02/4F01 的 AX 返回码 */
    uint16_t mode_number;    /* 18：最终采用（或最后一次尝试）的 VBE 模式号 */
    uint16_t edid_w;         /* 20：EDID 首选时序宽度，0 = 没读到 */
    uint16_t edid_h;         /* 22：EDID 首选时序高度 */
    uint8_t  edid_ok;        /* 24：1 = EDID 校验通过 */
} vbe_info_t;   /* packed: 必须与 pm.asm 的紧凑写入布局逐字节一致 */

/* 引导阶段码（pm.asm 写在 0x7D9C 的一个字节）。
 * 取值 1..7 见 pm.asm 的 STAGE_* 常量；0 表示没走到那一步。
 * 内核读到它就能判断"最后一次失败发生在 BIOS 阶段还是内核阶段"。 */
#define BOOT_STAGE_PTR   ((volatile uint8_t *)0x7D9C)

extern vbe_info_t vbe_current;

/* 读 bootloader 留下的 VBE 信息，填全局 vbe_current */
void vbe_init(void);

/* 全局填充 */
void vbe_fill_color(uint32_t color);
void vbe_fill_sky_blue(void);   /* 0x00BFE8FF */

/* 双缓冲：把 backbuffer 一次性 blit 到 LFB */
void vbe_swap(void);

/* 脏矩形：只 blit (x,y) 起 w×h 区域到 LFB */
void vbe_swap_rect(uint16_t x, uint16_t y, uint16_t w, uint16_t h);

/* backbuffer 内搬移矩形 (dx,dy)，支持重叠。拖动窗口时直接复用的
 * 上一帧像素，省掉整窗重绘。 */
void vbe_back_blit_move(int x, int y, int w, int h, int dx, int dy);

/* 全局裁剪：设置后所有绘制原语只写该矩形内的像素。
 * GUI 局部重绘用它渲染整棵场景树，再配合 vbe_swap_rect 上屏。 */
void vbe_set_clip(int x, int y, int w, int h);
void vbe_clear_clip(void);
int  vbe_clip_active(void);
void vbe_get_clip(int *x, int *y, int *w, int *h);

/* 可嵌套裁剪：与当前裁剪求交，pop 时恢复上一层。
 * 用于"脏矩形重绘 → 窗口 → 内容区"这种多层裁剪。 */
void vbe_push_clip(int x, int y, int w, int h);
void vbe_pop_clip(void);

/* 单像素 */
void vbe_put_pixel(uint16_t x, uint16_t y, uint32_t color);

/* 读 backbuffer 像素（UI 的圆角阴影 / 高光需要做 alpha 混合） */
uint32_t vbe_get_pixel(uint16_t x, uint16_t y);

/* 把 color 以 alpha（0..255）混合到 backbuffer 矩形上 */
void vbe_blend_rect(uint16_t x, uint16_t y, uint16_t w, uint16_t h,
                    uint32_t color, uint8_t alpha);

/* 把一块 32 位像素缓冲按行拷进 backbuffer（遵守全局裁剪）。
 * 桌面壁纸缓存用它按脏矩形上屏，避免每帧重新做整屏缩放。 */
void vbe_blit_argb(const uint32_t *src, int src_stride,
                   int x, int y, int w, int h);

/* 用 8 位覆盖率掩码绘制字形。
 * mask 每字节是一个像素的覆盖率（0..255），stride 是掩码行字节数；
 * buf 版本写 backbuffer 并遵守全局裁剪，fb 版本直接写 LFB 且以 bg
 * 作为混合背景（终端已知底色，不需要回读显存）。 */
void vbe_draw_mask_buf(int x, int y, int w, int h,
                       const uint8_t *mask, int stride, uint32_t fg);
void vbe_draw_mask_fb(int x, int y, int w, int h,
                      const uint8_t *mask, int stride,
                      uint32_t fg, uint32_t bg);

/* 实心矩形 */
void vbe_fill_rect(uint16_t x, uint16_t y, uint16_t w, uint16_t h, uint32_t color);

/* 按行区间填充 backbuffer，供多核并行渲染使用。
 * 只写 [y0, y1) 行、x..x+w 的区域；调用方必须保证多个工作线程的
 * 行区间互不重叠（每个像素只被一个核写）。 */
void vbe_fill_rect_rows(uint16_t x, uint16_t w, uint16_t y0, uint16_t y1,
                        uint32_t color);

/* 光标双缓冲：保存/恢复矩形像素到内存 buf */
void vbe_save_rect(uint16_t x, uint16_t y, uint16_t w, uint16_t h, uint32_t *buf);
void vbe_restore_rect(uint16_t x, uint16_t y, uint16_t w, uint16_t h, const uint32_t *buf);

/* 文本平滑字形开关：关闭后终端/编辑器使用 16×32 点阵（更快）。 */
void vbe_set_smooth_text(int on);
int  vbe_smooth_text(void);

/* 16×32 字符绘制 */
void vbe_draw_char(uint16_t cx, uint16_t cy, char c, uint32_t fg, uint32_t bg);
void vbe_draw_string(const char *s, uint16_t cx, uint16_t cy, uint32_t fg, uint32_t bg);

/* 像素坐标文本（GUI 用）：每个字形 16×32 像素，不返回边界外 */
void vbe_draw_text_px(uint16_t x, uint16_t y, const char *s, uint32_t fg, uint32_t bg);

/* ---- UTF-8 / 中文 ----
 * ASCII 占 16×32，汉字占 32×32（一个字占两个字符格）。
 * 点阵来自外置字库 system\fonts\saylter-han.sfont（见 font_cjk.h），
 * 未收录的字画 1px 空心方框，明确表示缺字。 */
int  font_cjk_index(uint16_t cp);   /* 字库下标，未收录返回 -1 */
uint16_t vbe_utf8_width_px(const char *s);
void vbe_draw_utf8_px(uint16_t x, uint16_t y, const char *s, uint32_t fg, uint32_t bg);
uint16_t vbe_draw_utf8_max_px(uint16_t x, uint16_t y, const char *s,
                              uint16_t max_px, uint32_t fg, uint32_t bg);
void vbe_draw_cjk_px(uint16_t x, uint16_t y, uint32_t cp, uint32_t fg, uint32_t bg);
void vbe_draw_cjk_transparent(uint16_t x, uint16_t y, uint32_t cp, uint32_t fg);
void vbe_draw_utf8_transparent(uint16_t x, uint16_t y, const char *s, uint32_t fg);

/* ---- 文本终端专用：直写帧缓冲（单缓冲，不经过 backbuffer） ----
 * 终端字符量大、颜色固定，双缓冲会让每个字符多一次 2KB 的 LFB 复制；
 * 直接写 LFB 可以省掉这一半的显存流量。GUI 仍使用 backbuffer + swap。 */
void vbe_fb_clear(uint32_t color);
void vbe_fb_fill_rect(uint16_t x, uint16_t y, uint16_t w, uint16_t h, uint32_t color);
void vbe_fb_draw_char(uint16_t cx, uint16_t cy, char c, uint32_t fg, uint32_t bg);
void vbe_fb_draw_cjk(uint16_t cx, uint16_t cy, uint32_t cp, uint32_t fg, uint32_t bg);
void vbe_fb_scroll_up(uint16_t pixel_rows, uint32_t fill_color);

/* 把 vbe_fb_* 累积的脏矩形一次性上屏。
 * 无 GPU 时是空操作（直写 LFB 已经生效）；virtio 扫描输出激活时
 * 由 tty 的 gfx_present() 调用，合并成一次 GPU transfer+flush。
 * 调用方应在一次完整的终端刷新（一行输出、一次滚动、一次清屏）
 * 之后调用，而不是每个字符调用。 */
void vbe_fb_present(void);

/* 状态 */
uint8_t vbe_is_enabled(void);

/* backbuffer 物理信息：GPU 后端需要把这块内存映射进 GGTT 才能搬运。
 * 未启用时全部返回 0。vbe_backbuffer_phys() 恒返回扫描源基址
 * （GPU resource 挂靠的那一段），与 CPU 当前绘制目标无关。 */
uint32_t vbe_backbuffer_phys(void);
uint32_t vbe_backbuffer_stride(void);
uint32_t vbe_backbuffer_bytes(void);

/* ---- 双缓冲（SGDS FLIP 用） ----
 * 第二块扫描面的物理起点：紧接当前模式第一块之后、4KB 对齐。
 * 放不下返回 0（此时调用方必须退回单缓冲，不得假装有第二块）。 */
uint32_t vbe_second_buffer_phys(void);

/* 切换 CPU 绘制目标（像素写到哪里）。只改绘制目标，不改 GPU 扫描源：
 * vbe_swap() 在两者不一致时会先把绘制目标整帧同步到扫描源。
 * 步长不足或落点越界时直接忽略本次切换。 */
void vbe_set_backbuffer(uint32_t *ptr, uint32_t stride_bytes);

/* 切换绘制目标并声明它对应的 GPU 扫描源 slot（0/1）。
 * 之后局部刷新会直接上传到该 slot 的 device resource（异步），
 * 整帧呈现会切扫描输出而不是搬运像素。 */
void vbe_set_backbuffer_slot(uint32_t *ptr, uint32_t stride_bytes, int slot);

/* 当前绘制目标对应的 GPU 扫描源 slot；-1 表示普通 backbuffer。 */
int  vbe_backbuffer_slot(void);

/* 把当前扫描源（上一帧）整帧复制到 CPU 绘制目标。整帧帧切缓冲后
 * 必须调用它，让新块等于上一帧，随后按行 diff 才能只传变化带。 */
void vbe_copy_front_to_back(void);

/* 当前绘制目标是否就是扫描源。 */
int  vbe_backbuffer_is_scanout(void);

/* 把 CPU 绘制目标整帧同步到扫描源（绘制目标即扫描源时为空操作）。 */
void vbe_sync_backbuffer(void);

/* 把扫描源整帧送到 LFB（GPU 优先，失败回退 CPU）。SGDS 的 FLIP 与
 * vbe_swap 共用这一个出口，保证两条路径像素结果一致。 */
void vbe_present_scanout(void);

/* 辅助：命中检测 */
static inline uint8_t point_in_rect(int16_t px, int16_t py,
                                    uint16_t rx, uint16_t ry,
                                    uint16_t rw, uint16_t rh) {
    return (px >= (int16_t)rx && px < (int16_t)(rx + rw) &&
            py >= (int16_t)ry && py < (int16_t)(ry + rh));
}

#endif /* VBE_H */
