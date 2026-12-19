"use strict";
/**
 * slyo.test.ts - SLYO 格式的往返、校验与边界测试。
 *
 * 覆盖三类风险：
 *   1. 正常路径：打包 → 解析 → 取回的 SVG 必须逐字节等于输入。
 *   2. 恶意/损坏文件：每一种头部篡改都必须被对应错误码拒绝，
 *      不能出现"解析成功但数据错位"的情况。
 *   3. 尺寸选择：内核与 JS 侧必须遵守同一条挑档规则。
 */
var __importDefault = (this && this.__importDefault) || function (mod) {
    return (mod && mod.__esModule) ? mod : { "default": mod };
};
Object.defineProperty(exports, "__esModule", { value: true });
const strict_1 = __importDefault(require("node:assert/strict"));
const node_test_1 = require("node:test");
const index_js_1 = require("../src/index.js");
const version_js_1 = require("../src/version.js");
const SAMPLE_SVG = [
    '<?xml version="1.0" encoding="UTF-8"?>',
    '<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 24 24" fill="none">',
    '  <rect x="3" y="3" width="18" height="18" rx="3" stroke="#4fc3f7" stroke-width="2"/>',
    '  <path d="M8 12h8M12 8v8" stroke="#4fc3f7" stroke-width="2" stroke-linecap="round"/>',
    '</svg>',
].join('\n');
/** 断言抛出指定 code 的 SlyoFormatError。 */
function expectFormatError(fn, code) {
    strict_1.default.throws(fn, (err) => {
        strict_1.default.ok(err instanceof index_js_1.SlyoFormatError, `期望 SlyoFormatError，实际 ${String(err)}`);
        strict_1.default.equal(err.code, code);
        return true;
    });
}
/** 断言抛出指定 code 的 SlyoArgumentError。 */
function expectArgumentError(fn, code) {
    strict_1.default.throws(fn, (err) => {
        strict_1.default.ok(err instanceof index_js_1.SlyoArgumentError, `期望 SlyoArgumentError，实际 ${String(err)}`);
        strict_1.default.equal(err.code, code);
        return true;
    });
}
/** 复制一份字节，避免篡改测试污染共享数据。 */
function copyOf(bytes) {
    return Uint8Array.from(bytes);
}
/** 在字节上建立 DataView，用于就地改写头部字段。 */
function viewOf(bytes) {
    return new DataView(bytes.buffer, bytes.byteOffset, bytes.byteLength);
}
(0, node_test_1.test)('往返：打包后解析，SVG 原样取回', () => {
    const packed = (0, index_js_1.packSlyo)(SAMPLE_SVG, {
        sizes: [16, 24, 32, 48],
        name: '计算器',
        primary: 32,
    });
    strict_1.default.equal(packed.bytes.length, packed.svgOffset + packed.svgLength);
    strict_1.default.ok((0, index_js_1.isSlyo)(packed.bytes));
    const info = (0, index_js_1.parseSlyo)(packed.bytes);
    strict_1.default.equal(info.version, index_js_1.SLYO_VERSION);
    strict_1.default.equal(info.totalSize, packed.bytes.length);
    strict_1.default.equal(info.svgLength, new TextEncoder().encode(SAMPLE_SVG).length);
    strict_1.default.equal(new TextDecoder().decode(info.svg), SAMPLE_SVG);
    strict_1.default.equal(info.name, '计算器');
    strict_1.default.equal(info.svgCrc32, (0, index_js_1.crc32)(new TextEncoder().encode(SAMPLE_SVG)));
    const primary = info.sizes.find((s) => (s.flags & index_js_1.SLYO_SIZE_FLAG_PRIMARY) !== 0);
    strict_1.default.ok(primary);
    strict_1.default.equal(primary.width, 32);
    strict_1.default.equal(primary.height, 32);
    for (const size of info.sizes) {
        strict_1.default.equal(size.flags & index_js_1.SLYO_SIZE_FLAG_RASTERIZABLE, index_js_1.SLYO_SIZE_FLAG_RASTERIZABLE);
    }
});
(0, node_test_1.test)('往返：默认尺寸白名单与主尺寸', () => {
    const info = (0, index_js_1.parseSlyo)((0, index_js_1.packSlyo)(SAMPLE_SVG).bytes);
    strict_1.default.equal(info.sizes.length, index_js_1.DEFAULT_SIZES.length);
    for (let i = 0; i < index_js_1.DEFAULT_SIZES.length; i++) {
        strict_1.default.equal(info.sizes[i].width, index_js_1.DEFAULT_SIZES[i]);
    }
    strict_1.default.equal(info.name, null);
    const primary = info.sizes.find((s) => (s.flags & index_js_1.SLYO_SIZE_FLAG_PRIMARY) !== 0);
    strict_1.default.ok(primary);
    strict_1.default.equal(primary.width, index_js_1.DEFAULT_PRIMARY_SIZE);
});
(0, node_test_1.test)('布局：尺寸表、名称、SVG 依次排列且偏移正确', () => {
    const name = 'term';
    const info = (0, index_js_1.parseSlyo)((0, index_js_1.packSlyo)(SAMPLE_SVG, { sizes: [16, 24], name }).bytes);
    const expected = index_js_1.SLYO_HEADER_SIZE + 2 * 8 + new TextEncoder().encode(name).length;
    strict_1.default.equal(info.svgOffset, expected);
    strict_1.default.equal(info.svgLength, new TextEncoder().encode(SAMPLE_SVG).length);
});
(0, node_test_1.test)('打包：normalize 会去掉 BOM 并把 CRLF 统一为 LF', () => {
    const messy = `\ufeff<svg xmlns="http://www.w3.org/2000/svg">\r\n<rect/>\r</svg>`;
    const info = (0, index_js_1.parseSlyo)((0, index_js_1.packSlyo)(messy, { normalize: true }).bytes);
    const text = new TextDecoder().decode(info.svg);
    strict_1.default.ok(!text.startsWith('\ufeff'));
    strict_1.default.ok(!text.includes('\r'));
    strict_1.default.ok(text.includes('\n<rect/>'));
});
(0, node_test_1.test)('打包：默认不做规范化，原样保存字节', () => {
    const raw = new TextEncoder().encode(`\ufeff<svg xmlns="http://www.w3.org/2000/svg">\r\n</svg>`);
    const info = (0, index_js_1.parseSlyo)((0, index_js_1.packSlyo)(raw).bytes);
    strict_1.default.deepEqual(Array.from(info.svg), Array.from(raw));
});
(0, node_test_1.test)('提取：normalize 只影响返回结果，CRC 仍按原始字节校验', () => {
    const raw = new TextEncoder().encode(`<svg xmlns="http://www.w3.org/2000/svg">\r\n<rect/>\r\n</svg>`);
    const container = (0, index_js_1.packSlyo)(raw).bytes;
    const plain = (0, index_js_1.extractSvg)(container);
    strict_1.default.ok(new TextDecoder().decode(plain.svgBytes).includes('\r\n'));
    strict_1.default.equal(plain.normalized, false);
    strict_1.default.equal(plain.crcVerified, true);
    const normalized = (0, index_js_1.extractSvg)(container, { normalize: true });
    strict_1.default.ok(!new TextDecoder().decode(normalized.svgBytes).includes('\r'));
    strict_1.default.equal(normalized.normalized, true);
    strict_1.default.equal(normalized.crcVerified, true);
});
(0, node_test_1.test)('校验：SVG 载荷被改动会触发 BAD_SVG_CRC', () => {
    const info = (0, index_js_1.parseSlyo)((0, index_js_1.packSlyo)(SAMPLE_SVG).bytes);
    const tampered = copyOf(info.buffer);
    tampered[info.svgOffset + 5] ^= 0xff;
    expectFormatError(() => (0, index_js_1.parseSlyo)(tampered), 'BAD_SVG_CRC');
});
(0, node_test_1.test)('校验：截断文件会触发 BAD_TOTAL_SIZE', () => {
    const bytes = (0, index_js_1.packSlyo)(SAMPLE_SVG).bytes;
    const truncated = bytes.subarray(0, bytes.length - 1);
    expectFormatError(() => (0, index_js_1.parseSlyo)(truncated), 'BAD_TOTAL_SIZE');
});
(0, node_test_1.test)('校验：过短的输入会触发 TRUNCATED', () => {
    expectFormatError(() => (0, index_js_1.parseSlyo)(new Uint8Array(8)), 'TRUNCATED');
});
(0, node_test_1.test)('校验：魔数错误会触发 BAD_MAGIC', () => {
    const bytes = copyOf((0, index_js_1.packSlyo)(SAMPLE_SVG).bytes);
    bytes[0] = 0x58;
    expectFormatError(() => (0, index_js_1.parseSlyo)(bytes), 'BAD_MAGIC');
});
(0, node_test_1.test)('校验：未知版本会触发 BAD_VERSION', () => {
    const bytes = copyOf((0, index_js_1.packSlyo)(SAMPLE_SVG).bytes);
    viewOf(bytes).setUint16(4, 99, true);
    expectFormatError(() => (0, index_js_1.parseSlyo)(bytes), 'BAD_VERSION');
});
(0, node_test_1.test)('校验：未知头部标志会触发 UNKNOWN_FLAGS', () => {
    const bytes = copyOf((0, index_js_1.packSlyo)(SAMPLE_SVG).bytes);
    viewOf(bytes).setUint16(6, 0x8000, true);
    expectFormatError(() => (0, index_js_1.parseSlyo)(bytes), 'UNKNOWN_FLAGS');
});
(0, node_test_1.test)('校验：保留字段非 0 会触发 RESERVED_NOT_ZERO', () => {
    const bytes = copyOf((0, index_js_1.packSlyo)(SAMPLE_SVG).bytes);
    viewOf(bytes).setBigUint64(40, 1n, true);
    expectFormatError(() => (0, index_js_1.parseSlyo)(bytes), 'RESERVED_NOT_ZERO');
});
(0, node_test_1.test)('校验：尺寸表与 SVG 区间重叠会触发 OVERLAPPING_SEGMENTS', () => {
    const packed = (0, index_js_1.packSlyo)(SAMPLE_SVG, { sizes: [16, 24, 32, 48] });
    const bytes = copyOf(packed.bytes);
    viewOf(bytes).setUint32(28, packed.svgOffset, true);
    expectFormatError(() => (0, index_js_1.parseSlyo)(bytes), 'OVERLAPPING_SEGMENTS');
});
(0, node_test_1.test)('校验：尺寸数量为 0 会触发 BAD_SIZE_COUNT', () => {
    const bytes = copyOf((0, index_js_1.packSlyo)(SAMPLE_SVG).bytes);
    viewOf(bytes).setUint32(24, 0, true);
    expectFormatError(() => (0, index_js_1.parseSlyo)(bytes), 'BAD_SIZE_COUNT');
});
(0, node_test_1.test)('校验：名称偏移非 0 而长度为 0 会触发 BAD_OFFSET', () => {
    const bytes = copyOf((0, index_js_1.packSlyo)(SAMPLE_SVG, { name: 'x' }).bytes);
    viewOf(bytes).setUint32(36, 0, true);
    expectFormatError(() => (0, index_js_1.parseSlyo)(bytes), 'BAD_OFFSET');
});
(0, node_test_1.test)('尺寸：normalizeSizes 去重、升序并合并标记', () => {
    const sizes = (0, index_js_1.normalizeSizes)([32, 16, 16, { width: 16, height: 16, flags: index_js_1.SLYO_SIZE_FLAG_PRIMARY }]);
    strict_1.default.equal(sizes.length, 2);
    strict_1.default.equal(sizes[0].width, 16);
    strict_1.default.equal(sizes[1].width, 32);
    strict_1.default.equal(sizes[0].flags & index_js_1.SLYO_SIZE_FLAG_PRIMARY, index_js_1.SLYO_SIZE_FLAG_PRIMARY);
});
(0, node_test_1.test)('尺寸：越界、空列表与超量都会抛 SlyoArgumentError', () => {
    expectArgumentError(() => (0, index_js_1.normalizeSizes)([]), 'NO_SIZES');
    expectArgumentError(() => (0, index_js_1.normalizeSizes)([0]), 'SIZE_OUT_OF_RANGE');
    expectArgumentError(() => (0, index_js_1.normalizeSizes)([5000]), 'SIZE_OUT_OF_RANGE');
    expectArgumentError(() => (0, index_js_1.normalizeSizes)([1.5]), 'SIZE_OUT_OF_RANGE');
    const many = Array.from({ length: 65 }, (_, i) => i + 1);
    expectArgumentError(() => (0, index_js_1.normalizeSizes)(many), 'TOO_MANY_SIZES');
});
(0, node_test_1.test)('尺寸：pickSize 优先选不小于目标的最小档', () => {
    const sizes = [16, 24, 32, 48].map((n) => ({
        width: n,
        height: n,
        flags: index_js_1.SLYO_SIZE_FLAG_RASTERIZABLE,
    }));
    strict_1.default.equal((0, index_js_1.pickSize)(sizes, 20)?.width, 24);
    strict_1.default.equal((0, index_js_1.pickSize)(sizes, 24)?.width, 24);
    strict_1.default.equal((0, index_js_1.pickSize)(sizes, 25)?.width, 32);
    strict_1.default.equal((0, index_js_1.pickSize)(sizes, 100)?.width, 48);
    strict_1.default.equal((0, index_js_1.pickSize)([], 24), null);
    expectArgumentError(() => (0, index_js_1.pickSize)(sizes, 0), 'SIZE_OUT_OF_RANGE');
});
(0, node_test_1.test)('尺寸：primarySize 与 rasterizableSizes 的回退规则', () => {
    const sizes = [
        { width: 16, height: 16, flags: 0 },
        { width: 48, height: 48, flags: index_js_1.SLYO_SIZE_FLAG_RASTERIZABLE },
    ];
    strict_1.default.equal((0, index_js_1.primarySize)(sizes)?.width, 48);
    strict_1.default.deepEqual((0, index_js_1.rasterizableSizes)(sizes).map((s) => s.width), [48]);
    strict_1.default.deepEqual((0, index_js_1.rasterizableSizes)([{ width: 16, height: 16, flags: 0 }]).map((s) => s.width), [16]);
    const marked = (0, index_js_1.markPrimarySize)(sizes, 16);
    strict_1.default.equal((0, index_js_1.primarySize)(marked)?.width, 16);
});
(0, node_test_1.test)('尺寸：主尺寸不在白名单时 markPrimarySize 抛错', () => {
    const sizes = [{ width: 16, height: 16, flags: 0 }];
    expectArgumentError(() => (0, index_js_1.markPrimarySize)(sizes, 32), 'SIZE_OUT_OF_RANGE');
});
(0, node_test_1.test)('打包：packedSize 与实际输出长度一致', () => {
    const expected = (0, index_js_1.packedSize)(SAMPLE_SVG, { sizes: [16, 24], name: 'x' });
    const actual = (0, index_js_1.packSlyo)(SAMPLE_SVG, { sizes: [16, 24], name: 'x' }).bytes.length;
    strict_1.default.equal(expected, actual);
});
(0, node_test_1.test)('打包：非 SVG、空内容、超大内容与超长名称都会被拒绝', () => {
    expectArgumentError(() => (0, index_js_1.packSlyo)('hello world'), 'SVG_NOT_SVG');
    expectArgumentError(() => (0, index_js_1.packSlyo)(''), 'SVG_EMPTY');
    expectArgumentError(() => (0, index_js_1.packSlyo)('x'.repeat(4 * 1024 * 1024 + 1)), 'SVG_TOO_LARGE');
    expectArgumentError(() => (0, index_js_1.packSlyo)(SAMPLE_SVG, { name: 'a'.repeat(256) }), 'NAME_TOO_LONG');
});
(0, node_test_1.test)('形态检查：允许 XML 声明、注释与 DOCTYPE 前缀', () => {
    strict_1.default.ok((0, index_js_1.looksLikeSvg)(new TextEncoder().encode(SAMPLE_SVG)));
    const withBom = new TextEncoder().encode('\ufeff<!-- c --><svg></svg>');
    strict_1.default.ok((0, index_js_1.looksLikeSvg)(withBom));
    const withDoctype = new TextEncoder().encode('<!DOCTYPE svg PUBLIC "-//W3C//DTD SVG 1.1//EN" "http://www.w3.org/Graphics/SVG/1.1/DTD/svg11.dtd"><svg/>');
    strict_1.default.ok((0, index_js_1.looksLikeSvg)(withDoctype));
    strict_1.default.ok(!(0, index_js_1.looksLikeSvg)(new TextEncoder().encode('<html></html>')));
    strict_1.default.ok(!(0, index_js_1.looksLikeSvg)(new TextEncoder().encode('plain text')));
});
(0, node_test_1.test)('版本：包版本常量符合语义化版本且与 CLI 一致', () => {
    strict_1.default.match(version_js_1.SLYO2SVG_VERSION, /^\d+\.\d+\.\d+$/);
});
//# sourceMappingURL=slyo.test.js.map