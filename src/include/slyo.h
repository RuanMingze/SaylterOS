/* ============================================================
 * slyo.h - SLYO (Saylter Icon Object) 容器格式
 * ------------------------------------------------------------
 * SLYO 是自研图标容器：内部保存一份原始 SVG，外加一份受控的
 * 尺寸白名单。它解决的问题很具体——任务栏要 20px、桌面要 48px、
 * 高分屏要 256px，而设计师只交付一份 SVG；同时要求任何环节都能
 * 把那份 SVG 原样取回来。
 *
 * 本文件只定义格式与内存解码接口，不碰文件系统。文件读写由
 * icon.c 负责，这样 Windows 侧的测试工具可以复用同一份解析逻辑。
 *
 * 二进制布局（全部小端）：
 *   offset 0   u8[4]  magic              "SLYO"
 *   offset 4   u16    version            1
 *   offset 6   u16    flags              bit0 = 尺寸表按面积升序
 *   offset 8   u32    total_size         文件总字节数
 *   offset 12  u32    svg_offset         原始 SVG 偏移
 *   offset 16  u32    svg_length         原始 SVG 长度
 *   offset 20  u32    svg_crc32          SVG 原始字节 CRC-32
 *   offset 24  u32    size_count         尺寸条目数量
 *   offset 28  u32    size_table_offset  尺寸表偏移
 *   offset 32  u32    name_offset        图标名偏移（0 = 无）
 *   offset 36  u32    name_length        图标名字节数
 *   offset 40  u64    reserved           必须为 0
 *   offset 48  ---    尺寸表 size_count × 8 字节
 *                        u16 width / u16 height / u16 flags / u16 reserved
 *   ...              图标名（UTF-8，无 NUL 结尾）
 *   ...              原始 SVG 字节
 *
 * 解析策略是全量校验：任何一条规则不满足都返回 0，并通过
 * slyo_last_error() 给出原因。图标每帧都会被读取，宁可退回内置
 * 图标，也不能拿畸形数据去画。
 * ============================================================ */

#ifndef SLYO_H
#define SLYO_H

#include <stdint.h>

#include "imgcodec.h"

/* 魔数字符（逐字节比较，避免依赖字符串常量布局）。 */
#define SLYO_MAGIC0 'S'
#define SLYO_MAGIC1 'L'
#define SLYO_MAGIC2 'Y'
#define SLYO_MAGIC3 'O'

#define SLYO_VERSION        1
#define SLYO_HEADER_SIZE    48
#define SLYO_SIZE_ENTRY     8
#define SLYO_MAX_SIZES      64
#define SLYO_MAX_DIMENSION  4096
#define SLYO_MAX_SVG_BYTES  (4u * 1024u * 1024u)
#define SLYO_MAX_NAME_BYTES 255

/* 头部字段偏移 */
#define SLYO_OFF_MAGIC        0
#define SLYO_OFF_VERSION      4
#define SLYO_OFF_FLAGS        6
#define SLYO_OFF_TOTAL_SIZE   8
#define SLYO_OFF_SVG_OFFSET   12
#define SLYO_OFF_SVG_LENGTH   16
#define SLYO_OFF_SVG_CRC32    20
#define SLYO_OFF_SIZE_COUNT   24
#define SLYO_OFF_SIZE_TABLE   28
#define SLYO_OFF_NAME_OFFSET  32
#define SLYO_OFF_NAME_LENGTH  36
#define SLYO_OFF_RESERVED     40

/* 头部标志：bit0 表示尺寸表已按面积升序排列。 */
#define SLYO_FLAG_SORTED      0x0001u
#define SLYO_FLAG_KNOWN       0x0001u

/* 尺寸条目标志：bit0 可栅格化，bit1 主尺寸。 */
#define SLYO_SIZE_FLAG_RASTER    0x0001u
#define SLYO_SIZE_FLAG_PRIMARY   0x0002u
#define SLYO_SIZE_FLAG_KNOWN     0x0003u

/* 单个尺寸条目。 */
struct SlyoSize {
    uint16_t w;
    uint16_t h;
    uint16_t flags;
};

/* 解析结果。所有指针都指向调用方传入的缓冲，不做复制。 */
struct SlyoInfo {
    const uint8_t   *data;
    int              size;
    const uint8_t   *svg;
    int              svg_len;
    uint32_t         svg_crc32;
    const char      *name;        /* 指向文件内字节，不是 NUL 结尾 */
    int              name_len;
    struct SlyoSize  sizes[SLYO_MAX_SIZES];
    int              size_count;
    int              primary_index;  /* 主尺寸下标；无标记时为 -1 */
};

/* ---------------- 接口 ---------------- */

/* 只检查魔数，不做完整校验。 */
int slyo_is(const uint8_t *data, int size);

/* 完整解析与校验。成功返回 1 并填满 out；失败返回 0，
 * 原因可通过 slyo_last_error() 取得。 */
int slyo_parse(const uint8_t *data, int size, struct SlyoInfo *out);

/* 只做校验，不保留解析结果。 */
int slyo_verify(const uint8_t *data, int size);

/* 按目标边长挑档：优先"不小于目标的最小档"，没有更大的档时退回
 * 最大档。成功返回 1。 */
int slyo_pick(const struct SlyoInfo *info, int target, struct SlyoSize *out);

/* 取出原始 SVG 字节区间，不做任何改写。 */
int slyo_extract_svg(const uint8_t *data, int size,
                     const uint8_t **svg, int *svg_len);

/* 解析 + 挑档 + 栅格化。color 为 0 时用白色（图标默认按主题色
 * 渲染时由调用方传入主题色）。输出像素由 img_alloc 分配，调用方
 * 用 img_free 释放。 */
int slyo_decode(const uint8_t *data, int size, int target,
                uint32_t color, ImgBitmap *out);

/* CRC-32/ISO-HDLC，与 zlib / PNG 同一个多项式。 */
uint32_t slyo_crc32(const uint8_t *data, int len);

/* 最近一次解析失败的原因（静态字符串）。 */
const char *slyo_last_error(void);

#endif /* SLYO_H */
