"use strict";
/**
 * pack.ts - SLYO 打包器。
 *
 * 排版固定为「头部 → 尺寸表 → 图标名 → SVG」，偏移显式写入头部。
 * 固定顺序的好处是：内核侧可以在不解析偏移的情况下假设"SVG 就在
 * 文件尾部"，从而用一次 seek 直接读载荷；偏移字段则保留给未来可能
 * 的乱序排版与校验。
 *
 * 打包器会校验输入，但校验强度与解析器对齐：尺寸范围、名称长度、
 * SVG 大小、SVG 形态都检查，CRC 由打包器自己算，不存在"输入 CRC
 * 不对"的情况。
 */
Object.defineProperty(exports, "__esModule", { value: true });
exports.packSlyo = packSlyo;
exports.packedSize = packedSize;
const crc32_js_1 = require("./crc32.js");
const errors_js_1 = require("./errors.js");
const format_js_1 = require("./format.js");
const normalize_js_1 = require("./normalize.js");
/**
 * 把一份 SVG 打包成 SLYO。
 *
 * 输入可以是字符串（按 UTF-8 编码）或字节数组。返回新分配的完整文件
 * 字节，不引用输入缓冲。
 */
function packSlyo(svg, options = {}) {
    const raw = (0, normalize_js_1.toUtf8Bytes)(svg);
    const payload = options.normalize ? (0, normalize_js_1.normalizeSvgBytes)(raw) : raw;
    if (payload.length === 0) {
        throw new errors_js_1.SlyoArgumentError('SVG_EMPTY', 'SVG 内容为空');
    }
    if (payload.length > format_js_1.SLYO_MAX_SVG_BYTES) {
        throw new errors_js_1.SlyoArgumentError('SVG_TOO_LARGE', `SVG 有 ${payload.length} 字节，超过上限 ${format_js_1.SLYO_MAX_SVG_BYTES}`);
    }
    if (!(0, normalize_js_1.looksLikeSvg)(payload)) {
        throw new errors_js_1.SlyoArgumentError('SVG_NOT_SVG', '输入看起来不是 SVG（去掉声明与注释后找不到 <svg> 根元素）');
    }
    const baseSizes = (0, format_js_1.normalizeSizes)(options.sizes ?? format_js_1.DEFAULT_SIZES);
    let name = null;
    let nameBytes = new Uint8Array(0);
    if (options.name !== undefined) {
        const trimmed = options.name.trim();
        if (trimmed.length > 0) {
            nameBytes = new TextEncoder().encode(trimmed);
            if (nameBytes.length > format_js_1.SLYO_MAX_NAME_BYTES) {
                throw new errors_js_1.SlyoArgumentError('NAME_TOO_LONG', `图标名 ${nameBytes.length} 字节，超过上限 ${format_js_1.SLYO_MAX_NAME_BYTES}`);
            }
            name = trimmed;
        }
    }
    let primary = options.primary;
    if (primary === undefined) {
        const hasDefault = baseSizes.some((s) => s.width === format_js_1.DEFAULT_PRIMARY_SIZE && s.height === format_js_1.DEFAULT_PRIMARY_SIZE);
        primary = hasDefault ? format_js_1.DEFAULT_PRIMARY_SIZE : baseSizes[0].width;
    }
    const hasPrimary = baseSizes.some((s) => s.width === primary && s.height === primary);
    const sizes = hasPrimary ? (0, format_js_1.markPrimarySize)(baseSizes, primary) : baseSizes;
    const sizeTableOffset = format_js_1.SLYO_HEADER_SIZE;
    const sizeTableLength = sizes.length * format_js_1.SLYO_SIZE_ENTRY_SIZE;
    const nameOffset = nameBytes.length > 0 ? sizeTableOffset + sizeTableLength : 0;
    const svgOffset = sizeTableOffset + sizeTableLength + nameBytes.length;
    const totalSize = svgOffset + payload.length;
    const out = new Uint8Array(totalSize);
    const view = new DataView(out.buffer, out.byteOffset, out.byteLength);
    for (let i = 0; i < format_js_1.SLYO_MAGIC.length; i++) {
        out[format_js_1.SLYO_OFF_MAGIC + i] = format_js_1.SLYO_MAGIC.charCodeAt(i);
    }
    view.setUint16(format_js_1.SLYO_OFF_VERSION, format_js_1.SLYO_VERSION, true);
    view.setUint16(format_js_1.SLYO_OFF_FLAGS, format_js_1.SLYO_FLAG_SORTED, true);
    view.setUint32(format_js_1.SLYO_OFF_TOTAL_SIZE, totalSize, true);
    view.setUint32(format_js_1.SLYO_OFF_SVG_OFFSET, svgOffset, true);
    view.setUint32(format_js_1.SLYO_OFF_SVG_LENGTH, payload.length, true);
    view.setUint32(format_js_1.SLYO_OFF_SVG_CRC32, (0, crc32_js_1.crc32)(payload), true);
    view.setUint32(format_js_1.SLYO_OFF_SIZE_COUNT, sizes.length, true);
    view.setUint32(format_js_1.SLYO_OFF_SIZE_TABLE, sizeTableOffset, true);
    view.setUint32(format_js_1.SLYO_OFF_NAME_OFFSET, nameOffset, true);
    view.setUint32(format_js_1.SLYO_OFF_NAME_LENGTH, nameBytes.length, true);
    view.setBigUint64(format_js_1.SLYO_OFF_RESERVED, 0n, true);
    for (let i = 0; i < sizes.length; i++) {
        const base = sizeTableOffset + i * format_js_1.SLYO_SIZE_ENTRY_SIZE;
        view.setUint16(base, sizes[i].width, true);
        view.setUint16(base + 2, sizes[i].height, true);
        view.setUint16(base + 4, sizes[i].flags, true);
        view.setUint16(base + 6, 0, true);
    }
    if (nameBytes.length > 0) {
        out.set(nameBytes, nameOffset);
    }
    out.set(payload, svgOffset);
    return {
        bytes: out,
        sizes,
        name,
        svgOffset,
        svgLength: payload.length,
        svgCrc32: (0, crc32_js_1.crc32)(payload),
    };
}
/**
 * 只计算打包后的大小，不分配内存。用于流式写入前预留空间。
 */
function packedSize(svg, options = {}) {
    const raw = (0, normalize_js_1.toUtf8Bytes)(svg);
    const payload = options.normalize ? (0, normalize_js_1.normalizeSvgBytes)(raw) : raw;
    const sizes = (0, format_js_1.normalizeSizes)(options.sizes ?? format_js_1.DEFAULT_SIZES);
    const nameBytes = options.name && options.name.trim().length > 0
        ? new TextEncoder().encode(options.name.trim())
        : new Uint8Array(0);
    return format_js_1.SLYO_HEADER_SIZE + sizes.length * format_js_1.SLYO_SIZE_ENTRY_SIZE + nameBytes.length + payload.length;
}
//# sourceMappingURL=pack.js.map