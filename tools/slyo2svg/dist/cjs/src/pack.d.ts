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
import { type SlyoSize } from './format.js';
/** 打包选项。 */
export interface PackOptions {
    /**
     * 尺寸白名单。数字表示方形尺寸。默认 16/24/32/48/64/128/256。
     */
    sizes?: ReadonlyArray<number | SlyoSize>;
    /** 图标名（UTF-8，最多 255 字节）。省略则不写名称段。 */
    name?: string;
    /** 主尺寸，必须是白名单中的方形尺寸。默认 32，白名单里没有则取第一项。 */
    primary?: number;
    /**
     * 打包前是否对 SVG 做最小规范化（去 BOM、统一换行）。默认 false，
     * 即严格按传入字节存储。
     */
    normalize?: boolean;
}
/** 打包结果，附带排版信息方便调用方打印。 */
export interface PackResult {
    /** 完整 SLYO 字节。 */
    bytes: Uint8Array;
    /** 实际使用的尺寸表。 */
    sizes: SlyoSize[];
    /** 名称；未设置时为 null。 */
    name: string | null;
    /** SVG 在文件中的偏移。 */
    svgOffset: number;
    /** SVG 字节数。 */
    svgLength: number;
    /** SVG 原始字节的 CRC-32。 */
    svgCrc32: number;
}
/**
 * 把一份 SVG 打包成 SLYO。
 *
 * 输入可以是字符串（按 UTF-8 编码）或字节数组。返回新分配的完整文件
 * 字节，不引用输入缓冲。
 */
export declare function packSlyo(svg: string | Uint8Array, options?: PackOptions): PackResult;
/**
 * 只计算打包后的大小，不分配内存。用于流式写入前预留空间。
 */
export declare function packedSize(svg: string | Uint8Array, options?: Pick<PackOptions, 'sizes' | 'name' | 'normalize'>): number;
//# sourceMappingURL=pack.d.ts.map