"use strict";
/**
 * format.ts - SLYO (Saylter Icon Object) 格式定义与尺寸工具。
 *
 * SLYO 是 SaylterOS 自研的图标容器，定位很明确：一个图标文件既能
 * 被任务栏直接贴图，又能无损回吐设计师交付的原版 SVG。它不是通用
 * 图片格式，也不打算取代 SVG；它只解决"图标需要一个受控的尺寸清单，
 * 同时必须保留原始矢量"这一件事。
 *
 * 设计取舍：
 *   1. 只存一份 SVG。多尺寸用"白名单"表达，而不是每个尺寸各存一份
 *      路径——图标通常不需要按尺寸简化路径，重复存储只会让文件膨胀。
 *   2. 所有偏移都显式写进头部。解析器不依赖段落顺序，打包器可以按
 *      任意顺序排版，只要偏移正确。
 *   3. 头部定长 48 字节，字段全部小端。内核侧用一个 struct 直接映射，
 *      不需要额外解析步骤。
 *   4. 两个保留字段必须写 0。未来扩展（例如附加主题色变体、预渲染
 *      位图）用版本号 + 保留位区分，旧解析器遇到未知标志必须拒绝，
 *      而不是猜测。
 *
 * 文件布局：
 *   offset 0   u8[4]  magic              "SLYO"
 *   offset 4   u16    version            1
 *   offset 6   u16    flags              bit0 = 尺寸表按面积升序
 *   offset 8   u32    total_size         文件总字节数（含头）
 *   offset 12  u32    svg_offset         原始 SVG 偏移
 *   offset 16  u32    svg_length         原始 SVG 长度
 *   offset 20  u32    svg_crc32          SVG 原始字节的 CRC-32
 *   offset 24  u32    size_count         尺寸条目数量
 *   offset 28  u32    size_table_offset  尺寸表偏移
 *   offset 32  u32    name_offset        图标名偏移（0 表示无名称）
 *   offset 36  u32    name_length        图标名字节数（UTF-8）
 *   offset 40  u64    reserved           必须为 0
 *   offset 48  ---    尺寸表：size_count × 8 字节
 *                        u16 width        1..4096
 *                        u16 height       1..4096
 *                        u16 flags        bit0 = 可栅格化，bit1 = 主尺寸
 *                        u16 reserved     必须为 0
 *   ...              图标名（UTF-8，无 NUL 结尾）
 *   ...              原始 SVG 字节（一个字节都不改写）
 */
Object.defineProperty(exports, "__esModule", { value: true });
exports.DEFAULT_PRIMARY_SIZE = exports.DEFAULT_SIZES = exports.SLYO_OFF_RESERVED = exports.SLYO_OFF_NAME_LENGTH = exports.SLYO_OFF_NAME_OFFSET = exports.SLYO_OFF_SIZE_TABLE = exports.SLYO_OFF_SIZE_COUNT = exports.SLYO_OFF_SVG_CRC32 = exports.SLYO_OFF_SVG_LENGTH = exports.SLYO_OFF_SVG_OFFSET = exports.SLYO_OFF_TOTAL_SIZE = exports.SLYO_OFF_FLAGS = exports.SLYO_OFF_VERSION = exports.SLYO_OFF_MAGIC = exports.SLYO_SIZE_FLAG_KNOWN = exports.SLYO_SIZE_FLAG_PRIMARY = exports.SLYO_SIZE_FLAG_RASTERIZABLE = exports.SLYO_FLAG_KNOWN = exports.SLYO_FLAG_SORTED = exports.SLYO_MAX_NAME_BYTES = exports.SLYO_MAX_SVG_BYTES = exports.SLYO_MAX_DIMENSION = exports.SLYO_MAX_SIZES = exports.SLYO_SIZE_ENTRY_SIZE = exports.SLYO_HEADER_SIZE = exports.SLYO_VERSION = exports.SLYO_MAGIC_BYTES = exports.SLYO_MAGIC = void 0;
exports.isSlyo = isSlyo;
exports.normalizeSizes = normalizeSizes;
exports.markPrimarySize = markPrimarySize;
exports.pickSize = pickSize;
exports.rasterizableSizes = rasterizableSizes;
exports.primarySize = primarySize;
exports.rangesOverlap = rangesOverlap;
exports.assertRange = assertRange;
const errors_js_1 = require("./errors.js");
/** 文件魔数。 */
exports.SLYO_MAGIC = 'SLYO';
/** 魔数原始字节，避免字符串编码差异。 */
exports.SLYO_MAGIC_BYTES = new Uint8Array([0x53, 0x4c, 0x59, 0x4f]);
/** 当前格式版本。未知版本必须拒绝解析。 */
exports.SLYO_VERSION = 1;
/** 头部固定长度。 */
exports.SLYO_HEADER_SIZE = 48;
/** 单个尺寸条目长度。 */
exports.SLYO_SIZE_ENTRY_SIZE = 8;
/** 尺寸条目数量上限。图标超过 64 档没有实际意义，只会被滥用。 */
exports.SLYO_MAX_SIZES = 64;
/** 单边尺寸上限。防止畸形文件声明 60000×60000 打爆解码缓冲。 */
exports.SLYO_MAX_DIMENSION = 4096;
/** SVG 载荷上限 4MB。正常图标 SVG 在几 KB 到几十 KB 之间。 */
exports.SLYO_MAX_SVG_BYTES = 4 * 1024 * 1024;
/** 图标名上限 255 字节（UTF-8 编码后）。 */
exports.SLYO_MAX_NAME_BYTES = 255;
/** flags bit0：尺寸表已按面积升序排列。 */
exports.SLYO_FLAG_SORTED = 1 << 0;
/** 当前版本认识的 flags 位；其余位出现时必须拒绝。 */
exports.SLYO_FLAG_KNOWN = exports.SLYO_FLAG_SORTED;
/** 尺寸条目 bit0：该尺寸允许被栅格化使用。 */
exports.SLYO_SIZE_FLAG_RASTERIZABLE = 1 << 0;
/** 尺寸条目 bit1：主尺寸，GUI 默认优先选它。 */
exports.SLYO_SIZE_FLAG_PRIMARY = 1 << 1;
/** 当前版本认识的尺寸条目 flags 位。 */
exports.SLYO_SIZE_FLAG_KNOWN = exports.SLYO_SIZE_FLAG_RASTERIZABLE | exports.SLYO_SIZE_FLAG_PRIMARY;
/** 头部字段偏移。解析与打包共用同一份常量，避免两边写错。 */
exports.SLYO_OFF_MAGIC = 0;
exports.SLYO_OFF_VERSION = 4;
exports.SLYO_OFF_FLAGS = 6;
exports.SLYO_OFF_TOTAL_SIZE = 8;
exports.SLYO_OFF_SVG_OFFSET = 12;
exports.SLYO_OFF_SVG_LENGTH = 16;
exports.SLYO_OFF_SVG_CRC32 = 20;
exports.SLYO_OFF_SIZE_COUNT = 24;
exports.SLYO_OFF_SIZE_TABLE = 28;
exports.SLYO_OFF_NAME_OFFSET = 32;
exports.SLYO_OFF_NAME_LENGTH = 36;
exports.SLYO_OFF_RESERVED = 40;
/**
 * 默认尺寸白名单：覆盖任务栏 20/24、桌面 32/48、开始菜单 64、
 * 高分屏 128/256。全部为方形，图标在这几档之间缩放最不容易失真。
 */
exports.DEFAULT_SIZES = [16, 24, 32, 48, 64, 128, 256];
/** 默认主尺寸：任务栏与桌面网格都用的 32。 */
exports.DEFAULT_PRIMARY_SIZE = 32;
/**
 * 判断一段数据是否是 SLYO 文件（只看魔数，不做完整校验）。
 */
function isSlyo(data) {
    if (data.length < exports.SLYO_HEADER_SIZE)
        return false;
    for (let i = 0; i < exports.SLYO_MAGIC_BYTES.length; i++) {
        if (data[exports.SLYO_OFF_MAGIC + i] !== exports.SLYO_MAGIC_BYTES[i])
            return false;
    }
    return true;
}
/**
 * 把"数字或 SlyoSize"的混合输入规范化为去重、升序的 SlyoSize 列表。
 *
 * 数字表示方形尺寸，自动带"可栅格化"标志；显式 SlyoSize 保留调用方
 * 传入的 flags。重复尺寸（宽高都对上）会被合并，后出现的 flags 覆盖
 * 先出现的，便于调用方先给默认列表再补一个主尺寸标记。
 */
function normalizeSizes(input) {
    if (input.length === 0) {
        throw new errors_js_1.SlyoArgumentError('NO_SIZES', '尺寸列表不能为空');
    }
    if (input.length > exports.SLYO_MAX_SIZES) {
        throw new errors_js_1.SlyoArgumentError('TOO_MANY_SIZES', `尺寸条目超过上限 ${exports.SLYO_MAX_SIZES}`);
    }
    const merged = new Map();
    for (const item of input) {
        const size = typeof item === 'number'
            ? { width: item, height: item, flags: exports.SLYO_SIZE_FLAG_RASTERIZABLE }
            : { width: item.width, height: item.height, flags: item.flags };
        validateDimension(size.width);
        validateDimension(size.height);
        if ((size.flags & ~exports.SLYO_SIZE_FLAG_KNOWN) !== 0) {
            throw new errors_js_1.SlyoArgumentError('BAD_SIZE_FLAGS', `尺寸 ${size.width}×${size.height} 带有未知标志位 0x${size.flags.toString(16)}`);
        }
        const key = `${size.width}x${size.height}`;
        const prev = merged.get(key);
        merged.set(key, {
            width: size.width,
            height: size.height,
            flags: prev ? (prev.flags | size.flags) >>> 0 : size.flags >>> 0,
        });
    }
    const list = [...merged.values()];
    if (list.length > exports.SLYO_MAX_SIZES) {
        throw new errors_js_1.SlyoArgumentError('TOO_MANY_SIZES', `去重后尺寸条目仍超过上限 ${exports.SLYO_MAX_SIZES}`);
    }
    list.sort((a, b) => a.width * a.height - b.width * b.height || a.width - b.width);
    return list;
}
/**
 * 校验单边尺寸范围。
 */
function validateDimension(value) {
    if (!Number.isInteger(value) || value < 1 || value > exports.SLYO_MAX_DIMENSION) {
        throw new errors_js_1.SlyoArgumentError('SIZE_OUT_OF_RANGE', `尺寸 ${value} 超出范围 1..${exports.SLYO_MAX_DIMENSION}`);
    }
}
/**
 * 为一组尺寸设置主尺寸标记；未匹配任何条目时抛错，避免调用方以为
 * 标记生效了。
 */
function markPrimarySize(sizes, primary) {
    const matched = sizes.some((s) => s.width === primary && s.height === primary);
    if (!matched) {
        throw new errors_js_1.SlyoArgumentError('SIZE_OUT_OF_RANGE', `主尺寸 ${primary} 不在尺寸白名单中，无法标记`);
    }
    return sizes.map((s) => {
        const isPrimary = s.width === primary && s.height === primary;
        const flags = isPrimary
            ? s.flags | exports.SLYO_SIZE_FLAG_PRIMARY
            : s.flags & ~exports.SLYO_SIZE_FLAG_PRIMARY;
        return { width: s.width, height: s.height, flags: flags >>> 0 };
    });
}
/**
 * 按目标边长挑最合适的尺寸条目。
 *
 * 规则与内核解码器保持一致：
 *   1. 优先挑"大于等于目标"里最小的那一档（缩小比放大清晰）；
 *   2. 没有更大的档，就退回最大档（宁可放大也不返回空）；
 *   3. 尺寸表为空时返回 null。
 *
 * 比较用面积，同面积再比宽度，保证结果稳定。
 */
function pickSize(sizes, target) {
    if (sizes.length === 0)
        return null;
    if (!Number.isFinite(target) || target <= 0) {
        throw new errors_js_1.SlyoArgumentError('SIZE_OUT_OF_RANGE', `目标尺寸 ${target} 必须是正数`);
    }
    const wanted = Math.ceil(target);
    let bestLarger = null;
    let largest = null;
    for (const size of sizes) {
        const side = Math.max(size.width, size.height);
        if (side >= wanted) {
            if (bestLarger === null || side < Math.max(bestLarger.width, bestLarger.height)) {
                bestLarger = size;
            }
        }
        if (largest === null || side > Math.max(largest.width, largest.height)) {
            largest = size;
        }
    }
    return bestLarger ?? largest;
}
/**
 * 只保留带"可栅格化"标志的尺寸；若一个都没有，原样返回（容错优先，
 * 不因为标志写错就让整个图标不可用）。
 */
function rasterizableSizes(sizes) {
    const filtered = sizes.filter((s) => (s.flags & exports.SLYO_SIZE_FLAG_RASTERIZABLE) !== 0);
    return filtered.length > 0 ? filtered : [...sizes];
}
/**
 * 取主尺寸；没有标记时退回公认为"中等"的一档，再退回最大档。
 */
function primarySize(sizes) {
    if (sizes.length === 0)
        return null;
    const marked = sizes.find((s) => (s.flags & exports.SLYO_SIZE_FLAG_PRIMARY) !== 0);
    if (marked)
        return marked;
    const fallback = sizes.find((s) => s.width >= exports.DEFAULT_PRIMARY_SIZE && s.height >= exports.DEFAULT_PRIMARY_SIZE);
    return fallback ?? sizes[sizes.length - 1];
}
/**
 * 检查两个区间是否重叠（半开区间 [aStart, aEnd)）。
 */
function rangesOverlap(aStart, aEnd, bStart, bEnd) {
    if (aEnd <= aStart || bEnd <= bStart)
        return false;
    return aStart < bEnd && bStart < aEnd;
}
/**
 * 解析/打包共用的边界断言：区间必须完整落在文件内。
 */
function assertRange(label, start, length, total, code = 'BAD_OFFSET') {
    if (!Number.isInteger(start) || start < 0 || !Number.isInteger(length) || length < 0) {
        throw new errors_js_1.SlyoFormatError(code, `${label} 的偏移或长度不是合法整数`);
    }
    if (start + length > total) {
        throw new errors_js_1.SlyoFormatError(code, `${label} 越过文件末尾：区间 [${start}, ${start + length}) 超出 ${total} 字节`);
    }
}
//# sourceMappingURL=format.js.map