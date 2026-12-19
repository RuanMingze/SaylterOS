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
/**
 * 计算一段字节的 CRC32，返回无符号 32 位整数。
 *
 * 支持从任意偏移和长度取切片计算，避免调用方为了校验一个 SVG 区
 * 而复制整块数据。
 */
export declare function crc32(data: Uint8Array, offset?: number, length?: number): number;
/**
 * 校验一段字节的 CRC32 是否等于期望值。
 */
export declare function crc32Equals(data: Uint8Array, expected: number, offset?: number, length?: number): boolean;
/**
 * 把 CRC32 格式化为 8 位大写十六进制，用于日志与 CLI 输出。
 */
export declare function formatCrc32(value: number): string;
//# sourceMappingURL=crc32.d.ts.map