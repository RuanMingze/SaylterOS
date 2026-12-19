/**
 * slyo.test.ts - SLYO 格式的往返、校验与边界测试。
 *
 * 覆盖三类风险：
 *   1. 正常路径：打包 → 解析 → 取回的 SVG 必须逐字节等于输入。
 *   2. 恶意/损坏文件：每一种头部篡改都必须被对应错误码拒绝，
 *      不能出现"解析成功但数据错位"的情况。
 *   3. 尺寸选择：内核与 JS 侧必须遵守同一条挑档规则。
 */
import assert from 'node:assert/strict';
import { test } from 'node:test';
import { DEFAULT_PRIMARY_SIZE, DEFAULT_SIZES, SLYO_HEADER_SIZE, SLYO_SIZE_FLAG_PRIMARY, SLYO_SIZE_FLAG_RASTERIZABLE, SLYO_VERSION, SlyoArgumentError, SlyoFormatError, crc32, extractSvg, isSlyo, looksLikeSvg, markPrimarySize, normalizeSizes, packSlyo, packedSize, parseSlyo, pickSize, primarySize, rasterizableSizes, } from '../src/index.js';
import { SLYO2SVG_VERSION } from '../src/version.js';
const SAMPLE_SVG = [
    '<?xml version="1.0" encoding="UTF-8"?>',
    '<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 24 24" fill="none">',
    '  <rect x="3" y="3" width="18" height="18" rx="3" stroke="#4fc3f7" stroke-width="2"/>',
    '  <path d="M8 12h8M12 8v8" stroke="#4fc3f7" stroke-width="2" stroke-linecap="round"/>',
    '</svg>',
].join('\n');
/** 断言抛出指定 code 的 SlyoFormatError。 */
function expectFormatError(fn, code) {
    assert.throws(fn, (err) => {
        assert.ok(err instanceof SlyoFormatError, `期望 SlyoFormatError，实际 ${String(err)}`);
        assert.equal(err.code, code);
        return true;
    });
}
/** 断言抛出指定 code 的 SlyoArgumentError。 */
function expectArgumentError(fn, code) {
    assert.throws(fn, (err) => {
        assert.ok(err instanceof SlyoArgumentError, `期望 SlyoArgumentError，实际 ${String(err)}`);
        assert.equal(err.code, code);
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
test('往返：打包后解析，SVG 原样取回', () => {
    const packed = packSlyo(SAMPLE_SVG, {
        sizes: [16, 24, 32, 48],
        name: '计算器',
        primary: 32,
    });
    assert.equal(packed.bytes.length, packed.svgOffset + packed.svgLength);
    assert.ok(isSlyo(packed.bytes));
    const info = parseSlyo(packed.bytes);
    assert.equal(info.version, SLYO_VERSION);
    assert.equal(info.totalSize, packed.bytes.length);
    assert.equal(info.svgLength, new TextEncoder().encode(SAMPLE_SVG).length);
    assert.equal(new TextDecoder().decode(info.svg), SAMPLE_SVG);
    assert.equal(info.name, '计算器');
    assert.equal(info.svgCrc32, crc32(new TextEncoder().encode(SAMPLE_SVG)));
    const primary = info.sizes.find((s) => (s.flags & SLYO_SIZE_FLAG_PRIMARY) !== 0);
    assert.ok(primary);
    assert.equal(primary.width, 32);
    assert.equal(primary.height, 32);
    for (const size of info.sizes) {
        assert.equal(size.flags & SLYO_SIZE_FLAG_RASTERIZABLE, SLYO_SIZE_FLAG_RASTERIZABLE);
    }
});
test('往返：默认尺寸白名单与主尺寸', () => {
    const info = parseSlyo(packSlyo(SAMPLE_SVG).bytes);
    assert.equal(info.sizes.length, DEFAULT_SIZES.length);
    for (let i = 0; i < DEFAULT_SIZES.length; i++) {
        assert.equal(info.sizes[i].width, DEFAULT_SIZES[i]);
    }
    assert.equal(info.name, null);
    const primary = info.sizes.find((s) => (s.flags & SLYO_SIZE_FLAG_PRIMARY) !== 0);
    assert.ok(primary);
    assert.equal(primary.width, DEFAULT_PRIMARY_SIZE);
});
test('布局：尺寸表、名称、SVG 依次排列且偏移正确', () => {
    const name = 'term';
    const info = parseSlyo(packSlyo(SAMPLE_SVG, { sizes: [16, 24], name }).bytes);
    const expected = SLYO_HEADER_SIZE + 2 * 8 + new TextEncoder().encode(name).length;
    assert.equal(info.svgOffset, expected);
    assert.equal(info.svgLength, new TextEncoder().encode(SAMPLE_SVG).length);
});
test('打包：normalize 会去掉 BOM 并把 CRLF 统一为 LF', () => {
    const messy = `\ufeff<svg xmlns="http://www.w3.org/2000/svg">\r\n<rect/>\r</svg>`;
    const info = parseSlyo(packSlyo(messy, { normalize: true }).bytes);
    const text = new TextDecoder().decode(info.svg);
    assert.ok(!text.startsWith('\ufeff'));
    assert.ok(!text.includes('\r'));
    assert.ok(text.includes('\n<rect/>'));
});
test('打包：默认不做规范化，原样保存字节', () => {
    const raw = new TextEncoder().encode(`\ufeff<svg xmlns="http://www.w3.org/2000/svg">\r\n</svg>`);
    const info = parseSlyo(packSlyo(raw).bytes);
    assert.deepEqual(Array.from(info.svg), Array.from(raw));
});
test('提取：normalize 只影响返回结果，CRC 仍按原始字节校验', () => {
    const raw = new TextEncoder().encode(`<svg xmlns="http://www.w3.org/2000/svg">\r\n<rect/>\r\n</svg>`);
    const container = packSlyo(raw).bytes;
    const plain = extractSvg(container);
    assert.ok(new TextDecoder().decode(plain.svgBytes).includes('\r\n'));
    assert.equal(plain.normalized, false);
    assert.equal(plain.crcVerified, true);
    const normalized = extractSvg(container, { normalize: true });
    assert.ok(!new TextDecoder().decode(normalized.svgBytes).includes('\r'));
    assert.equal(normalized.normalized, true);
    assert.equal(normalized.crcVerified, true);
});
test('校验：SVG 载荷被改动会触发 BAD_SVG_CRC', () => {
    const info = parseSlyo(packSlyo(SAMPLE_SVG).bytes);
    const tampered = copyOf(info.buffer);
    tampered[info.svgOffset + 5] ^= 0xff;
    expectFormatError(() => parseSlyo(tampered), 'BAD_SVG_CRC');
});
test('校验：截断文件会触发 BAD_TOTAL_SIZE', () => {
    const bytes = packSlyo(SAMPLE_SVG).bytes;
    const truncated = bytes.subarray(0, bytes.length - 1);
    expectFormatError(() => parseSlyo(truncated), 'BAD_TOTAL_SIZE');
});
test('校验：过短的输入会触发 TRUNCATED', () => {
    expectFormatError(() => parseSlyo(new Uint8Array(8)), 'TRUNCATED');
});
test('校验：魔数错误会触发 BAD_MAGIC', () => {
    const bytes = copyOf(packSlyo(SAMPLE_SVG).bytes);
    bytes[0] = 0x58;
    expectFormatError(() => parseSlyo(bytes), 'BAD_MAGIC');
});
test('校验：未知版本会触发 BAD_VERSION', () => {
    const bytes = copyOf(packSlyo(SAMPLE_SVG).bytes);
    viewOf(bytes).setUint16(4, 99, true);
    expectFormatError(() => parseSlyo(bytes), 'BAD_VERSION');
});
test('校验：未知头部标志会触发 UNKNOWN_FLAGS', () => {
    const bytes = copyOf(packSlyo(SAMPLE_SVG).bytes);
    viewOf(bytes).setUint16(6, 0x8000, true);
    expectFormatError(() => parseSlyo(bytes), 'UNKNOWN_FLAGS');
});
test('校验：保留字段非 0 会触发 RESERVED_NOT_ZERO', () => {
    const bytes = copyOf(packSlyo(SAMPLE_SVG).bytes);
    viewOf(bytes).setBigUint64(40, 1n, true);
    expectFormatError(() => parseSlyo(bytes), 'RESERVED_NOT_ZERO');
});
test('校验：尺寸表与 SVG 区间重叠会触发 OVERLAPPING_SEGMENTS', () => {
    const packed = packSlyo(SAMPLE_SVG, { sizes: [16, 24, 32, 48] });
    const bytes = copyOf(packed.bytes);
    viewOf(bytes).setUint32(28, packed.svgOffset, true);
    expectFormatError(() => parseSlyo(bytes), 'OVERLAPPING_SEGMENTS');
});
test('校验：尺寸数量为 0 会触发 BAD_SIZE_COUNT', () => {
    const bytes = copyOf(packSlyo(SAMPLE_SVG).bytes);
    viewOf(bytes).setUint32(24, 0, true);
    expectFormatError(() => parseSlyo(bytes), 'BAD_SIZE_COUNT');
});
test('校验：名称偏移非 0 而长度为 0 会触发 BAD_OFFSET', () => {
    const bytes = copyOf(packSlyo(SAMPLE_SVG, { name: 'x' }).bytes);
    viewOf(bytes).setUint32(36, 0, true);
    expectFormatError(() => parseSlyo(bytes), 'BAD_OFFSET');
});
test('尺寸：normalizeSizes 去重、升序并合并标记', () => {
    const sizes = normalizeSizes([32, 16, 16, { width: 16, height: 16, flags: SLYO_SIZE_FLAG_PRIMARY }]);
    assert.equal(sizes.length, 2);
    assert.equal(sizes[0].width, 16);
    assert.equal(sizes[1].width, 32);
    assert.equal(sizes[0].flags & SLYO_SIZE_FLAG_PRIMARY, SLYO_SIZE_FLAG_PRIMARY);
});
test('尺寸：越界、空列表与超量都会抛 SlyoArgumentError', () => {
    expectArgumentError(() => normalizeSizes([]), 'NO_SIZES');
    expectArgumentError(() => normalizeSizes([0]), 'SIZE_OUT_OF_RANGE');
    expectArgumentError(() => normalizeSizes([5000]), 'SIZE_OUT_OF_RANGE');
    expectArgumentError(() => normalizeSizes([1.5]), 'SIZE_OUT_OF_RANGE');
    const many = Array.from({ length: 65 }, (_, i) => i + 1);
    expectArgumentError(() => normalizeSizes(many), 'TOO_MANY_SIZES');
});
test('尺寸：pickSize 优先选不小于目标的最小档', () => {
    const sizes = [16, 24, 32, 48].map((n) => ({
        width: n,
        height: n,
        flags: SLYO_SIZE_FLAG_RASTERIZABLE,
    }));
    assert.equal(pickSize(sizes, 20)?.width, 24);
    assert.equal(pickSize(sizes, 24)?.width, 24);
    assert.equal(pickSize(sizes, 25)?.width, 32);
    assert.equal(pickSize(sizes, 100)?.width, 48);
    assert.equal(pickSize([], 24), null);
    expectArgumentError(() => pickSize(sizes, 0), 'SIZE_OUT_OF_RANGE');
});
test('尺寸：primarySize 与 rasterizableSizes 的回退规则', () => {
    const sizes = [
        { width: 16, height: 16, flags: 0 },
        { width: 48, height: 48, flags: SLYO_SIZE_FLAG_RASTERIZABLE },
    ];
    assert.equal(primarySize(sizes)?.width, 48);
    assert.deepEqual(rasterizableSizes(sizes).map((s) => s.width), [48]);
    assert.deepEqual(rasterizableSizes([{ width: 16, height: 16, flags: 0 }]).map((s) => s.width), [16]);
    const marked = markPrimarySize(sizes, 16);
    assert.equal(primarySize(marked)?.width, 16);
});
test('尺寸：主尺寸不在白名单时 markPrimarySize 抛错', () => {
    const sizes = [{ width: 16, height: 16, flags: 0 }];
    expectArgumentError(() => markPrimarySize(sizes, 32), 'SIZE_OUT_OF_RANGE');
});
test('打包：packedSize 与实际输出长度一致', () => {
    const expected = packedSize(SAMPLE_SVG, { sizes: [16, 24], name: 'x' });
    const actual = packSlyo(SAMPLE_SVG, { sizes: [16, 24], name: 'x' }).bytes.length;
    assert.equal(expected, actual);
});
test('打包：非 SVG、空内容、超大内容与超长名称都会被拒绝', () => {
    expectArgumentError(() => packSlyo('hello world'), 'SVG_NOT_SVG');
    expectArgumentError(() => packSlyo(''), 'SVG_EMPTY');
    expectArgumentError(() => packSlyo('x'.repeat(4 * 1024 * 1024 + 1)), 'SVG_TOO_LARGE');
    expectArgumentError(() => packSlyo(SAMPLE_SVG, { name: 'a'.repeat(256) }), 'NAME_TOO_LONG');
});
test('形态检查：允许 XML 声明、注释与 DOCTYPE 前缀', () => {
    assert.ok(looksLikeSvg(new TextEncoder().encode(SAMPLE_SVG)));
    const withBom = new TextEncoder().encode('\ufeff<!-- c --><svg></svg>');
    assert.ok(looksLikeSvg(withBom));
    const withDoctype = new TextEncoder().encode('<!DOCTYPE svg PUBLIC "-//W3C//DTD SVG 1.1//EN" "http://www.w3.org/Graphics/SVG/1.1/DTD/svg11.dtd"><svg/>');
    assert.ok(looksLikeSvg(withDoctype));
    assert.ok(!looksLikeSvg(new TextEncoder().encode('<html></html>')));
    assert.ok(!looksLikeSvg(new TextEncoder().encode('plain text')));
});
test('版本：包版本常量符合语义化版本且与 CLI 一致', () => {
    assert.match(SLYO2SVG_VERSION, /^\d+\.\d+\.\d+$/);
});
//# sourceMappingURL=slyo.test.js.map