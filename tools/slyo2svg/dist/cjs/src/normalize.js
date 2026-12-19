"use strict";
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
Object.defineProperty(exports, "__esModule", { value: true });
exports.stripBom = stripBom;
exports.normalizeLineEndings = normalizeLineEndings;
exports.normalizeSvgBytes = normalizeSvgBytes;
exports.looksLikeSvg = looksLikeSvg;
exports.toUtf8Bytes = toUtf8Bytes;
/** UTF-8 BOM 的字节序列。 */
const BOM = new Uint8Array([0xef, 0xbb, 0xbf]);
/**
 * 去掉开头的 UTF-8 BOM（如果存在）。
 */
function stripBom(bytes) {
    if (bytes.length >= BOM.length &&
        bytes[0] === BOM[0] &&
        bytes[1] === BOM[1] &&
        bytes[2] === BOM[2]) {
        return bytes.subarray(BOM.length);
    }
    return bytes;
}
/**
 * 把 CRLF 与单独 CR 统一成 LF。返回新数组，不修改输入。
 */
function normalizeLineEndings(bytes) {
    let needsWork = false;
    for (let i = 0; i < bytes.length; i++) {
        if (bytes[i] === 0x0d) {
            needsWork = true;
            break;
        }
    }
    if (!needsWork)
        return bytes;
    const out = new Uint8Array(bytes.length);
    let w = 0;
    for (let i = 0; i < bytes.length; i++) {
        const b = bytes[i];
        if (b === 0x0d) {
            out[w++] = 0x0a;
            if (i + 1 < bytes.length && bytes[i + 1] === 0x0a)
                i++;
        }
        else {
            out[w++] = b;
        }
    }
    return out.subarray(0, w);
}
/**
 * 执行最小规范化：去 BOM + 统一换行。
 */
function normalizeSvgBytes(bytes) {
    return normalizeLineEndings(stripBom(bytes));
}
/**
 * 判断一段字节是否"看起来像 SVG"。
 *
 * 规则是整个 XML 文档在去掉 BOM、空白、XML 声明、注释、DOCTYPE 之后，
 * 第一个元素必须是 `<svg`。这样既能拦住把 JPEG 当 SVG 塞进来的错误，
 * 又不会因为 XML 声明写法不同而误判。
 */
function looksLikeSvg(bytes) {
    const body = stripBom(bytes);
    let i = 0;
    while (i < body.length) {
        const c = body[i];
        if (c === 0x20 || c === 0x09 || c === 0x0a || c === 0x0d) {
            i++;
            continue;
        }
        if (c !== 0x3c)
            return false;
        if (matchesAscii(body, i, '<?')) {
            const end = indexOfAscii(body, i + 2, '?>');
            if (end < 0)
                return false;
            i = end + 2;
            continue;
        }
        if (matchesAscii(body, i, '<!--')) {
            const end = indexOfAscii(body, i + 4, '-->');
            if (end < 0)
                return false;
            i = end + 3;
            continue;
        }
        if (matchesAscii(body, i, '<!DOCTYPE') || matchesAscii(body, i, '<!doctype')) {
            const end = findDoctypeEnd(body, i + 9);
            if (end < 0)
                return false;
            i = end + 1;
            continue;
        }
        if (matchesAscii(body, i, '<svg')) {
            const after = i + 4;
            if (after >= body.length)
                return true;
            const next = body[after];
            return next === 0x20 || next === 0x09 || next === 0x0a || next === 0x0d ||
                next === 0x3e || next === 0x2f;
        }
        return false;
    }
    return false;
}
function matchesAscii(bytes, offset, text) {
    if (offset + text.length > bytes.length)
        return false;
    for (let i = 0; i < text.length; i++) {
        if (bytes[offset + i] !== text.charCodeAt(i))
            return false;
    }
    return true;
}
function indexOfAscii(bytes, from, text) {
    const last = bytes.length - text.length;
    for (let i = from; i <= last; i++) {
        if (matchesAscii(bytes, i, text))
            return i;
    }
    return -1;
}
/**
 * 找到 DOCTYPE 的结束位置。DOCTYPE 内部可能有方括号内的内部子集，
 * 简单找 '>' 会提前截断，因此这里跟踪方括号深度与引号状态。
 */
function findDoctypeEnd(bytes, from) {
    let depth = 0;
    let quote = 0;
    for (let i = from; i < bytes.length; i++) {
        const c = bytes[i];
        if (quote !== 0) {
            if (c === quote)
                quote = 0;
            continue;
        }
        if (c === 0x22 || c === 0x27) {
            quote = c;
            continue;
        }
        if (c === 0x5b) {
            depth++;
            continue;
        }
        if (c === 0x5d) {
            if (depth > 0)
                depth--;
            continue;
        }
        if (c === 0x3e && depth === 0)
            return i;
    }
    return -1;
}
/**
 * 把字符串或字节统一成字节。字符串按 UTF-8 编码。
 */
function toUtf8Bytes(input) {
    if (typeof input === 'string')
        return new TextEncoder().encode(input);
    return input;
}
//# sourceMappingURL=normalize.js.map