/* ============================================================
 * font_cjk.h - 分页式 CJK 点阵字库（SFONT v2）
 * ------------------------------------------------------------
 * 字库覆盖中日韩统一表意文字基本区与扩展 A/B/C/D/E/F/G，
 * 收录假名与 CJK 标点，总字形约 9 万。整份字库约 16MB，因此
 * 不常驻：内核只保留
 *
 *   1. 索引表（约 1.1MB，连续物理页，vm_alloc_phys_bytes）；
 *   2. 字形缓存（4 路组相联，2048 槽，约 800KB 连续物理页）；
 *   3. 一个常开文件句柄。
 *
 * 字形首次访问用 slyzfs_seek + slyzfs_read 从字库读取，之后命中
 * 缓存即为纯内存访问。这与 Windows 的字体缓存架构等价：
 * 字体文件 = 只读数据源，索引/字形缓存 = GDI EngFntCache，
 * 字形槽 = glyph cache；区别只是裸机没有 GPU 与用户态字体宿主，
 * 所以直接用预栅格化点阵，省掉运行时轮廓栅格化。
 *
 * 文件格式 SFONT v2（小端）：
 *   header 64B
 *     0   char[4] magic "SFON"
 *     4   u16 version 2
 *     6   u16 flags   0
 *     8   u16 cell_lo 32
 *     10  u16 cell_hi 48
 *     12  u32 count
 *     16  u32 index_off (64)
 *     20  u32 index_size
 *     24  u32 data_off
 *     28  u32 data_size
 *     32  u32 index_crc32
 *     36  u32 data_crc32
 *     40  char[24] name
 *   index: count × 12B，按 code 升序
 *     u32 code
 *     u16 flags   bit0 = 该字另有 48×48 档
 *     u16 reserved
 *     u32 offset  相对 data_off
 *   data: 每字先 32×32 档（32 个 u32 = 128B），若 flags.bit0 则紧跟
 *         48×48 档（48 行 × 2 个 u32 = 384B；每行第一个 u32 是左
 *         32 位，第二个 u32 的最高 16 位是右 16 位）。
 *
 * 生成工具：tools/gen_han_font.py（Noto Sans SC/TC/JP 与
 * Plangothic P1/P2，均为 SIL Open Font License 1.1）。
 * ============================================================ */

#ifndef SAYLTER_FONT_CJK_H
#define SAYLTER_FONT_CJK_H

#include <stdint.h>

#define FONT_CJK_W          32
#define FONT_CJK_H          32
#define FONT_CJK_HI_PX      48
#define FONT_CJK_PATH       "system\\fonts\\saylter-han.sfont"
#define FONT_CJK_FILE_MAX   (64u * 1024u * 1024u)
#define FONT_CJK_GLYPH_LO   (FONT_CJK_H * 4u)               /* 128 */
#define FONT_CJK_GLYPH_HI   (FONT_CJK_HI_PX * 2u * 4u)      /* 384 */

/* 加载字库并建立索引与缓存。返回 0 成功；负值失败：
 *   -1 打不开 / 目录项非法 / 系统尚未就绪（可重试）
 *   -2 文件头或索引非法
 *   -3 连续物理页不足
 *   -4 读取不完整
 *   -5 CRC-32 不一致
 * 成功后重复调用直接返回 0。 */
int  font_cjk_load(const char *path);

/* 懒加载：按 FONT_CJK_PATH 加载；暂时失败（例如 vm_init 尚未执行）
 * 会在若干次渲染后重试，永久失败则不再尝试。 */
int  font_cjk_ensure(void);

int  font_cjk_loaded(void);
int  font_cjk_count(void);
const char *font_cjk_error(void);

/* 32×32 档：返回 32 个 u32 的行位图指针（bit31 = 最左像素）。
 * 字库未加载或该码位无字形返回 0。指针指向字形缓存，下一次
 * 不同码位访问后可能被复用，调用方必须立即使用。 */
const uint32_t *font_cjk_bitmap(uint32_t cp);

/* 48×48 档：返回 48 行 × 2 个 u32。该字没有高清档返回 0。 */
const uint32_t *font_cjk_bitmap_hi(uint32_t cp);

/* 兼容旧接口：按 BMP 码位查下标 / 取 32×32 档某一行。 */
int      font_cjk_index(uint16_t cp);
uint32_t font_cjk_row(int idx, int row);

#endif
