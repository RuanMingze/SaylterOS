"use strict";
/**
 * convert.ts - 面向使用者的高层 API。
 *
 * 解析器（parse.ts）与打包器（pack.ts）是"格式层"，这里负责把格式层
 * 包装成两个一眼能懂的动作：从 SLYO 取出 SVG、把 SVG 装进 SLYO。
 * CLI 与库调用共用这一层，保证两边行为完全一致。
 */
Object.defineProperty(exports, "__esModule", { value: true });
exports.slyoToSvg = void 0;
exports.extractSvg = extractSvg;
exports.svgToSlyo = svgToSlyo;
exports.describeSize = describeSize;
exports.summarizeSlyo = summarizeSlyo;
exports.slyoInfoJson = slyoInfoJson;
const crc32_js_1 = require("./crc32.js");
const parse_js_1 = require("./parse.js");
const pack_js_1 = require("./pack.js");
const normalize_js_1 = require("./normalize.js");
const format_js_1 = require("./format.js");
/**
 * 从 SLYO 中提取 SVG。
 *
 * 这是"强制解码"的核心：只要文件头校验通过，就一定能把原始 SVG 取
 * 出来；提取过程不重排、不压缩、不重新序列化矢量内容。
 */
function extractSvg(input, options = {}) {
    const info = (0, parse_js_1.parseSlyo)(input, { skipCrc: options.skipCrc ?? false });
    const normalized = options.normalize === true;
    const svgBytes = normalized ? (0, normalize_js_1.normalizeSvgBytes)(info.svg) : info.svg;
    return {
        info,
        svgBytes,
        svgText: new TextDecoder('utf-8').decode(svgBytes),
        normalized,
        crcVerified: options.skipCrc ? null : true,
    };
}
/** extractSvg 的语义化别名，便于 `slyo2svg` 这个名字直接对应 API。 */
exports.slyoToSvg = extractSvg;
/** packSlyo 的语义化别名。 */
function svgToSlyo(svg, options = {}) {
    return (0, pack_js_1.packSlyo)(svg, options);
}
/**
 * 把尺寸条目格式化成人类可读文本，如 `48×48(可栅格化|主尺寸)`。
 */
function describeSize(size) {
    const marks = [];
    if ((size.flags & format_js_1.SLYO_SIZE_FLAG_RASTERIZABLE) !== 0)
        marks.push('可栅格化');
    if ((size.flags & format_js_1.SLYO_SIZE_FLAG_PRIMARY) !== 0)
        marks.push('主尺寸');
    const suffix = marks.length > 0 ? `(${marks.join('|')})` : '(仅声明)';
    return `${size.width}×${size.height}${suffix}`;
}
/**
 * 生成一份多行摘要，CLI 的 info 命令直接打印它。
 */
function summarizeSlyo(info) {
    const lines = [];
    lines.push(`格式        SLYO v${info.version}`);
    lines.push(`文件大小    ${info.totalSize} 字节`);
    lines.push(`图标名      ${info.name ?? '（未设置）'}`);
    lines.push(`SVG 载荷    ${info.svgLength} 字节 @ 偏移 ${info.svgOffset}，CRC-32 ${(0, crc32_js_1.formatCrc32)(info.svgCrc32)}`);
    lines.push(`尺寸白名单  ${info.sizes.length} 档`);
    for (const size of info.sizes) {
        lines.push(`            ${describeSize(size)}`);
    }
    const primary = (0, format_js_1.primarySize)(info.sizes);
    if (primary) {
        lines.push(`默认尺寸    ${primary.width}×${primary.height}`);
    }
    return lines.join('\n');
}
/**
 * 生成机器可读摘要，字段命名与格式文档保持一致。
 */
function slyoInfoJson(info) {
    return {
        format: 'SLYO',
        version: info.version,
        totalSize: info.totalSize,
        name: info.name,
        svgOffset: info.svgOffset,
        svgLength: info.svgLength,
        svgCrc32: (0, crc32_js_1.formatCrc32)(info.svgCrc32),
        sizes: info.sizes.map((s) => ({
            width: s.width,
            height: s.height,
            rasterizable: (s.flags & format_js_1.SLYO_SIZE_FLAG_RASTERIZABLE) !== 0,
            primary: (s.flags & format_js_1.SLYO_SIZE_FLAG_PRIMARY) !== 0,
        })),
    };
}
//# sourceMappingURL=convert.js.map