"use strict";
/**
 * parse.ts - SLYO 解析器。
 *
 * 解析是"全量校验"风格：任何一条规则不满足都抛 SlyoFormatError，绝不
 * 返回半可信结果。理由是图标会被 GUI 每帧读取，一处越界就是内核崩
 * 溃；宁可加载失败退回内置图标，也不要拿畸形数据去画。
 *
 * 校验顺序按"越靠前越便宜"排列：先魔数，再长度，再头部字段，最后
 * CRC。这样面对随机数据时几乎不会扫到大 buffer。
 */
Object.defineProperty(exports, "__esModule", { value: true });
exports.parseSlyo = parseSlyo;
const crc32_js_1 = require("./crc32.js");
const errors_js_1 = require("./errors.js");
const format_js_1 = require("./format.js");
/**
 * 把各种二进制输入统一成 Uint8Array 视图，不做复制。
 */
function toBytes(input) {
    if (input instanceof Uint8Array)
        return input;
    if (input instanceof ArrayBuffer)
        return new Uint8Array(input);
    if (ArrayBuffer.isView(input)) {
        return new Uint8Array(input.buffer, input.byteOffset, input.byteLength);
    }
    throw new TypeError('parseSlyo: 需要 Uint8Array、ArrayBuffer 或 ArrayBufferView');
}
function readU16(data, offset) {
    return data[offset] | (data[offset + 1] << 8);
}
function readU32(data, offset) {
    return ((data[offset] |
        (data[offset + 1] << 8) |
        (data[offset + 2] << 16) |
        (data[offset + 3] << 24)) >>>
        0);
}
function readU64(data, offset) {
    const low = BigInt(readU32(data, offset));
    const high = BigInt(readU32(data, offset + 4));
    return (high << 32n) | low;
}
/**
 * 解析一份 SLYO 文件。
 *
 * 返回的 svg / buffer 都是输入数据的子视图，零拷贝。调用方如果需要在
 * 原始数据被复用后继续持有 SVG 字节，应自行复制一份。
 */
function parseSlyo(input, options = {}) {
    const data = toBytes(input);
    if (data.length < format_js_1.SLYO_HEADER_SIZE) {
        throw new errors_js_1.SlyoFormatError('TRUNCATED', `文件只有 ${data.length} 字节，不足以容纳 ${format_js_1.SLYO_HEADER_SIZE} 字节头部`);
    }
    for (let i = 0; i < format_js_1.SLYO_MAGIC_BYTES.length; i++) {
        if (data[format_js_1.SLYO_OFF_MAGIC + i] !== format_js_1.SLYO_MAGIC_BYTES[i]) {
            throw new errors_js_1.SlyoFormatError('BAD_MAGIC', '这不是 SLYO 文件（魔数不是 "SLYO"）');
        }
    }
    const version = readU16(data, format_js_1.SLYO_OFF_VERSION);
    if (version !== format_js_1.SLYO_VERSION) {
        throw new errors_js_1.SlyoFormatError('BAD_VERSION', `不支持的版本 ${version}，当前解析器只认识 ${format_js_1.SLYO_VERSION}`);
    }
    const flags = readU16(data, format_js_1.SLYO_OFF_FLAGS);
    if ((flags & ~format_js_1.SLYO_FLAG_KNOWN) !== 0) {
        throw new errors_js_1.SlyoFormatError('UNKNOWN_FLAGS', `头部带有未知标志位 0x${(flags & ~format_js_1.SLYO_FLAG_KNOWN).toString(16)}`);
    }
    const totalSize = readU32(data, format_js_1.SLYO_OFF_TOTAL_SIZE);
    if (totalSize !== data.length) {
        throw new errors_js_1.SlyoFormatError('BAD_TOTAL_SIZE', `头部声明 ${totalSize} 字节，实际 ${data.length} 字节（截断或尾部有附加数据）`);
    }
    const reserved = readU64(data, format_js_1.SLYO_OFF_RESERVED);
    if (reserved !== 0n) {
        throw new errors_js_1.SlyoFormatError('RESERVED_NOT_ZERO', '保留字段必须为 0，当前文件可能由非标准工具生成');
    }
    const svgOffset = readU32(data, format_js_1.SLYO_OFF_SVG_OFFSET);
    const svgLength = readU32(data, format_js_1.SLYO_OFF_SVG_LENGTH);
    const svgCrc32 = readU32(data, format_js_1.SLYO_OFF_SVG_CRC32);
    const sizeCount = readU32(data, format_js_1.SLYO_OFF_SIZE_COUNT);
    const sizeTableOffset = readU32(data, format_js_1.SLYO_OFF_SIZE_TABLE);
    const nameOffset = readU32(data, format_js_1.SLYO_OFF_NAME_OFFSET);
    const nameLength = readU32(data, format_js_1.SLYO_OFF_NAME_LENGTH);
    if (sizeCount === 0 || sizeCount > format_js_1.SLYO_MAX_SIZES) {
        throw new errors_js_1.SlyoFormatError('BAD_SIZE_COUNT', `尺寸条目数量 ${sizeCount} 不在 1..${format_js_1.SLYO_MAX_SIZES} 范围内`);
    }
    if (sizeTableOffset < format_js_1.SLYO_HEADER_SIZE) {
        throw new errors_js_1.SlyoFormatError('BAD_OFFSET', `尺寸表偏移 ${sizeTableOffset} 落在头部区域内（头部占 ${format_js_1.SLYO_HEADER_SIZE} 字节）`);
    }
    (0, format_js_1.assertRange)('尺寸表', sizeTableOffset, sizeCount * format_js_1.SLYO_SIZE_ENTRY_SIZE, totalSize);
    if (svgLength === 0) {
        throw new errors_js_1.SlyoFormatError('BAD_SVG_LENGTH', 'SVG 载荷长度为 0');
    }
    if (svgLength > format_js_1.SLYO_MAX_SVG_BYTES) {
        throw new errors_js_1.SlyoFormatError('BAD_SVG_LENGTH', `SVG 载荷 ${svgLength} 字节超过上限 ${format_js_1.SLYO_MAX_SVG_BYTES}`);
    }
    if (svgOffset < format_js_1.SLYO_HEADER_SIZE) {
        throw new errors_js_1.SlyoFormatError('BAD_OFFSET', `SVG 偏移 ${svgOffset} 落在头部区域内（头部占 ${format_js_1.SLYO_HEADER_SIZE} 字节）`);
    }
    (0, format_js_1.assertRange)('SVG 载荷', svgOffset, svgLength, totalSize, 'BAD_SVG_LENGTH');
    if (nameOffset !== 0) {
        if (nameOffset < format_js_1.SLYO_HEADER_SIZE) {
            throw new errors_js_1.SlyoFormatError('BAD_OFFSET', `名称偏移 ${nameOffset} 落在头部区域内（头部占 ${format_js_1.SLYO_HEADER_SIZE} 字节）`);
        }
        if (nameLength === 0) {
            throw new errors_js_1.SlyoFormatError('BAD_OFFSET', '名称偏移非 0 但长度为 0');
        }
        if (nameLength > format_js_1.SLYO_MAX_NAME_BYTES) {
            throw new errors_js_1.SlyoFormatError('NAME_TOO_LONG', `名称 ${nameLength} 字节超过上限 ${format_js_1.SLYO_MAX_NAME_BYTES}`);
        }
        (0, format_js_1.assertRange)('图标名', nameOffset, nameLength, totalSize);
    }
    else if (nameLength !== 0) {
        throw new errors_js_1.SlyoFormatError('BAD_OFFSET', '名称偏移为 0 但长度不为 0');
    }
    const sizeTableEnd = sizeTableOffset + sizeCount * format_js_1.SLYO_SIZE_ENTRY_SIZE;
    const svgEnd = svgOffset + svgLength;
    const nameEnd = nameOffset === 0 ? 0 : nameOffset + nameLength;
    if ((0, format_js_1.rangesOverlap)(sizeTableOffset, sizeTableEnd, svgOffset, svgEnd)) {
        throw new errors_js_1.SlyoFormatError('OVERLAPPING_SEGMENTS', '尺寸表与 SVG 载荷区间重叠');
    }
    if (nameOffset !== 0) {
        if ((0, format_js_1.rangesOverlap)(nameOffset, nameEnd, svgOffset, svgEnd)) {
            throw new errors_js_1.SlyoFormatError('OVERLAPPING_SEGMENTS', '图标名与 SVG 载荷区间重叠');
        }
        if ((0, format_js_1.rangesOverlap)(nameOffset, nameEnd, sizeTableOffset, sizeTableEnd)) {
            throw new errors_js_1.SlyoFormatError('OVERLAPPING_SEGMENTS', '图标名与尺寸表区间重叠');
        }
    }
    const sizes = [];
    for (let i = 0; i < sizeCount; i++) {
        const base = sizeTableOffset + i * format_js_1.SLYO_SIZE_ENTRY_SIZE;
        const width = readU16(data, base);
        const height = readU16(data, base + 2);
        const sizeFlags = readU16(data, base + 4);
        const sizeReserved = readU16(data, base + 6);
        if (width < 1 || width > format_js_1.SLYO_MAX_DIMENSION || height < 1 || height > format_js_1.SLYO_MAX_DIMENSION) {
            throw new errors_js_1.SlyoFormatError('BAD_SIZE_ENTRY', `第 ${i} 个尺寸 ${width}×${height} 超出 1..${format_js_1.SLYO_MAX_DIMENSION}`);
        }
        if ((sizeFlags & ~format_js_1.SLYO_SIZE_FLAG_KNOWN) !== 0) {
            throw new errors_js_1.SlyoFormatError('BAD_SIZE_FLAGS', `第 ${i} 个尺寸带有未知标志位 0x${(sizeFlags & ~format_js_1.SLYO_SIZE_FLAG_KNOWN).toString(16)}`);
        }
        if (sizeReserved !== 0) {
            throw new errors_js_1.SlyoFormatError('BAD_SIZE_RESERVED', `第 ${i} 个尺寸的保留字段不为 0`);
        }
        for (const prev of sizes) {
            if (prev.width === width && prev.height === height) {
                throw new errors_js_1.SlyoFormatError('BAD_SIZE_ENTRY', `尺寸 ${width}×${height} 在表中重复出现`);
            }
        }
        sizes.push({ width, height, flags: sizeFlags });
    }
    if (!options.skipCrc) {
        const actual = (0, crc32_js_1.crc32)(data, svgOffset, svgLength);
        if (actual !== svgCrc32) {
            throw new errors_js_1.SlyoFormatError('BAD_SVG_CRC', `SVG 载荷 CRC-32 不匹配：头部 0x${svgCrc32.toString(16)}，实际 0x${actual.toString(16)}`);
        }
    }
    let name = null;
    if (nameOffset !== 0) {
        const raw = data.subarray(nameOffset, nameOffset + nameLength);
        try {
            name = new TextDecoder('utf-8', { fatal: true }).decode(raw);
        }
        catch {
            throw new errors_js_1.SlyoFormatError('BAD_NAME_ENCODING', '图标名不是合法的 UTF-8');
        }
    }
    return {
        version,
        flags,
        totalSize,
        svgOffset,
        svgLength,
        svgCrc32,
        sizes,
        name,
        svg: data.subarray(svgOffset, svgOffset + svgLength),
        buffer: data,
    };
}
//# sourceMappingURL=parse.js.map