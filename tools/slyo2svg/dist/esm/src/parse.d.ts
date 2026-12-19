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
import { type SlyoImage } from './format.js';
/** 解析选项。 */
export interface ParseOptions {
    /**
     * 跳过 CRC 校验。仅在流式扫描或已知数据可信时使用；默认不跳过。
     */
    skipCrc?: boolean;
}
/**
 * 解析一份 SLYO 文件。
 *
 * 返回的 svg / buffer 都是输入数据的子视图，零拷贝。调用方如果需要在
 * 原始数据被复用后继续持有 SVG 字节，应自行复制一份。
 */
export declare function parseSlyo(input: Uint8Array | ArrayBuffer | ArrayBufferView, options?: ParseOptions): SlyoImage;
//# sourceMappingURL=parse.d.ts.map