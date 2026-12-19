/**
 * convert.ts - 面向使用者的高层 API。
 *
 * 解析器（parse.ts）与打包器（pack.ts）是"格式层"，这里负责把格式层
 * 包装成两个一眼能懂的动作：从 SLYO 取出 SVG、把 SVG 装进 SLYO。
 * CLI 与库调用共用这一层，保证两边行为完全一致。
 */
import { type ParseOptions } from './parse.js';
import { type PackOptions, type PackResult } from './pack.js';
import { type SlyoImage } from './format.js';
/** SVG 提取选项。 */
export interface ExtractSvgOptions extends ParseOptions {
    /**
     * 是否对提取结果做最小规范化（去 BOM、统一换行）。默认 false，即
     * 原样返回容器里存的字节。无论是否规范化，CRC 校验始终针对原始字节。
     */
    normalize?: boolean;
}
/** SVG 提取结果。 */
export interface ExtractSvgResult {
    /** 解析出的容器信息。 */
    info: SlyoImage;
    /** SVG 字节（规范化开启时是新数组，否则是原文件视图）。 */
    svgBytes: Uint8Array;
    /** SVG 文本（UTF-8 解码，非法序列用替换字符表示）。 */
    svgText: string;
    /** 是否执行了规范化。 */
    normalized: boolean;
    /** 原始字节是否与头部 CRC 一致（skipCrc 时为 null）。 */
    crcVerified: boolean | null;
}
/**
 * 从 SLYO 中提取 SVG。
 *
 * 这是"强制解码"的核心：只要文件头校验通过，就一定能把原始 SVG 取
 * 出来；提取过程不重排、不压缩、不重新序列化矢量内容。
 */
export declare function extractSvg(input: Uint8Array | ArrayBuffer | ArrayBufferView, options?: ExtractSvgOptions): ExtractSvgResult;
/** extractSvg 的语义化别名，便于 `slyo2svg` 这个名字直接对应 API。 */
export declare const slyoToSvg: typeof extractSvg;
/** packSlyo 的语义化别名。 */
export declare function svgToSlyo(svg: string | Uint8Array, options?: PackOptions): PackResult;
/**
 * 把尺寸条目格式化成人类可读文本，如 `48×48(可栅格化|主尺寸)`。
 */
export declare function describeSize(size: {
    width: number;
    height: number;
    flags: number;
}): string;
/**
 * 生成一份多行摘要，CLI 的 info 命令直接打印它。
 */
export declare function summarizeSlyo(info: SlyoImage): string;
/**
 * 生成机器可读摘要，字段命名与格式文档保持一致。
 */
export declare function slyoInfoJson(info: SlyoImage): Record<string, unknown>;
//# sourceMappingURL=convert.d.ts.map