/**
 * normalize.ts - SVG 文本的最小规范化与形态检查。
 *
 * 这里的"规范化"故意做得非常克制：只做两件在任何情况下都不改变
 * SVG 语义的事——
 *   1. 去掉 UTF-8 BOM。BOM 出现在 SVG 开头会让部分解析器把 '<' 之前
 *      当成文本节点，进而把整份文档当 HTML 处理。
 *   2. 把 CRLF / 单独 CR 统一成 LF。XML 规范本身要求解析器这么做，
 *      提前统一只是让字节比较在跨平台时更稳定。
 *
 * 属性顺序、空白缩进、注释、路径精度一律不动。SLYO 的承诺是"能取回
 * 原版 SVG"，如果规范化顺手重排了属性，这个承诺就成了空话。
 */
/**
 * 去掉开头的 UTF-8 BOM（如果存在）。
 */
export declare function stripBom(bytes: Uint8Array): Uint8Array;
/**
 * 把 CRLF 与单独 CR 统一成 LF。返回新数组，不修改输入。
 */
export declare function normalizeLineEndings(bytes: Uint8Array): Uint8Array;
/**
 * 执行最小规范化：去 BOM + 统一换行。
 */
export declare function normalizeSvgBytes(bytes: Uint8Array): Uint8Array;
/**
 * 判断一段字节是否"看起来像 SVG"。
 *
 * 规则是整个 XML 文档在去掉 BOM、空白、XML 声明、注释、DOCTYPE 之后，
 * 第一个元素必须是 `<svg`。这样既能拦住把 JPEG 当 SVG 塞进来的错误，
 * 又不会因为 XML 声明写法不同而误判。
 */
export declare function looksLikeSvg(bytes: Uint8Array): boolean;
/**
 * 把字符串或字节统一成字节。字符串按 UTF-8 编码。
 */
export declare function toUtf8Bytes(input: string | Uint8Array): Uint8Array;
//# sourceMappingURL=normalize.d.ts.map