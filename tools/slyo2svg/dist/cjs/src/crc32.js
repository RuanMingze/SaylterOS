"use strict";
/**
 * crc32.ts - CRC-32/ISO-HDLC（与 zlib / PNG 相同的多项式）。
 *
 * SLYO 用它校验"原始 SVG 字节区"是否被就地篡改或截断。选这个
 * 多项式是因为它已经有大量现成实现（内核侧、zlib、浏览器都能算），
 * 交叉验证不需要自己发明算法。
 *
 * 实现用查表法，表在模块加载时生成一次；对图标这种几十 KB 的
 * 数据，速度足够，不需要切片优化。
 */
Object.defineProperty(exports, "__esModule", { value: true });
exports.crc32 = crc32;
exports.crc32Equals = crc32Equals;
exports.formatCrc32 = formatCrc32;
const TABLE = (() => {
    const table = new Uint32Array(256);
    for (let i = 0; i < 256; i++) {
        let c = i;
        for (let bit = 0; bit < 8; bit++) {
            c = (c & 1) !== 0 ? 0xedb88320 ^ (c >>> 1) : c >>> 1;
        }
        table[i] = c >>> 0;
    }
    return table;
})();
/**
 * 计算一段字节的 CRC32，返回无符号 32 位整数。
 *
 * 支持从任意偏移和长度取切片计算，避免调用方为了校验一个 SVG 区
 * 而复制整块数据。
 */
function crc32(data, offset = 0, length = data.length - offset) {
    if (offset < 0 || length < 0 || offset + length > data.length) {
        throw new RangeError('crc32: 偏移或长度越界');
    }
    let c = 0xffffffff;
    const end = offset + length;
    for (let i = offset; i < end; i++) {
        c = TABLE[(c ^ data[i]) & 0xff] ^ (c >>> 8);
    }
    return (c ^ 0xffffffff) >>> 0;
}
/**
 * 校验一段字节的 CRC32 是否等于期望值。
 */
function crc32Equals(data, expected, offset = 0, length = data.length - offset) {
    return crc32(data, offset, length) === expected >>> 0;
}
/**
 * 把 CRC32 格式化为 8 位大写十六进制，用于日志与 CLI 输出。
 */
function formatCrc32(value) {
    return (value >>> 0).toString(16).toUpperCase().padStart(8, '0');
}
//# sourceMappingURL=crc32.js.map