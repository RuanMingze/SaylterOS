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

import { crc32 } from './crc32.js';
import { SlyoArgumentError } from './errors.js';
import {
  DEFAULT_PRIMARY_SIZE,
  DEFAULT_SIZES,
  SLYO_FLAG_SORTED,
  SLYO_HEADER_SIZE,
  SLYO_MAX_NAME_BYTES,
  SLYO_MAX_SVG_BYTES,
  SLYO_MAGIC,
  SLYO_OFF_FLAGS,
  SLYO_OFF_MAGIC,
  SLYO_OFF_NAME_LENGTH,
  SLYO_OFF_NAME_OFFSET,
  SLYO_OFF_RESERVED,
  SLYO_OFF_SIZE_COUNT,
  SLYO_OFF_SIZE_TABLE,
  SLYO_OFF_SVG_CRC32,
  SLYO_OFF_SVG_LENGTH,
  SLYO_OFF_SVG_OFFSET,
  SLYO_OFF_TOTAL_SIZE,
  SLYO_OFF_VERSION,
  SLYO_SIZE_ENTRY_SIZE,
  SLYO_VERSION,
  markPrimarySize,
  normalizeSizes,
  type SlyoSize,
} from './format.js';
import { looksLikeSvg, normalizeSvgBytes, toUtf8Bytes } from './normalize.js';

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
export function packSlyo(svg: string | Uint8Array, options: PackOptions = {}): PackResult {
  const raw = toUtf8Bytes(svg);
  const payload = options.normalize ? normalizeSvgBytes(raw) : raw;

  if (payload.length === 0) {
    throw new SlyoArgumentError('SVG_EMPTY', 'SVG 内容为空');
  }
  if (payload.length > SLYO_MAX_SVG_BYTES) {
    throw new SlyoArgumentError(
      'SVG_TOO_LARGE',
      `SVG 有 ${payload.length} 字节，超过上限 ${SLYO_MAX_SVG_BYTES}`,
    );
  }
  if (!looksLikeSvg(payload)) {
    throw new SlyoArgumentError(
      'SVG_NOT_SVG',
      '输入看起来不是 SVG（去掉声明与注释后找不到 <svg> 根元素）',
    );
  }

  const baseSizes = normalizeSizes(options.sizes ?? DEFAULT_SIZES);

  let name: string | null = null;
  let nameBytes = new Uint8Array(0);
  if (options.name !== undefined) {
    const trimmed = options.name.trim();
    if (trimmed.length > 0) {
      nameBytes = new TextEncoder().encode(trimmed);
      if (nameBytes.length > SLYO_MAX_NAME_BYTES) {
        throw new SlyoArgumentError(
          'NAME_TOO_LONG',
          `图标名 ${nameBytes.length} 字节，超过上限 ${SLYO_MAX_NAME_BYTES}`,
        );
      }
      name = trimmed;
    }
  }

  let primary = options.primary;
  if (primary === undefined) {
    const hasDefault = baseSizes.some(
      (s) => s.width === DEFAULT_PRIMARY_SIZE && s.height === DEFAULT_PRIMARY_SIZE,
    );
    primary = hasDefault ? DEFAULT_PRIMARY_SIZE : baseSizes[0].width;
  }
  const hasPrimary = baseSizes.some((s) => s.width === primary && s.height === primary);
  const sizes = hasPrimary ? markPrimarySize(baseSizes, primary) : baseSizes;

  const sizeTableOffset = SLYO_HEADER_SIZE;
  const sizeTableLength = sizes.length * SLYO_SIZE_ENTRY_SIZE;
  const nameOffset = nameBytes.length > 0 ? sizeTableOffset + sizeTableLength : 0;
  const svgOffset = sizeTableOffset + sizeTableLength + nameBytes.length;
  const totalSize = svgOffset + payload.length;

  const out = new Uint8Array(totalSize);
  const view = new DataView(out.buffer, out.byteOffset, out.byteLength);

  for (let i = 0; i < SLYO_MAGIC.length; i++) {
    out[SLYO_OFF_MAGIC + i] = SLYO_MAGIC.charCodeAt(i);
  }
  view.setUint16(SLYO_OFF_VERSION, SLYO_VERSION, true);
  view.setUint16(SLYO_OFF_FLAGS, SLYO_FLAG_SORTED, true);
  view.setUint32(SLYO_OFF_TOTAL_SIZE, totalSize, true);
  view.setUint32(SLYO_OFF_SVG_OFFSET, svgOffset, true);
  view.setUint32(SLYO_OFF_SVG_LENGTH, payload.length, true);
  view.setUint32(SLYO_OFF_SVG_CRC32, crc32(payload), true);
  view.setUint32(SLYO_OFF_SIZE_COUNT, sizes.length, true);
  view.setUint32(SLYO_OFF_SIZE_TABLE, sizeTableOffset, true);
  view.setUint32(SLYO_OFF_NAME_OFFSET, nameOffset, true);
  view.setUint32(SLYO_OFF_NAME_LENGTH, nameBytes.length, true);
  view.setBigUint64(SLYO_OFF_RESERVED, 0n, true);

  for (let i = 0; i < sizes.length; i++) {
    const base = sizeTableOffset + i * SLYO_SIZE_ENTRY_SIZE;
    view.setUint16(base, sizes[i].width, true);
    view.setUint16(base + 2, sizes[i].height, true);
    view.setUint16(base + 4, sizes[i].flags, true);
    view.setUint16(base + 6, 0, true);
  }

  if (nameBytes.length > 0) {
    out.set(nameBytes, nameOffset);
  }
  out.set(payload, svgOffset);

  return {
    bytes: out,
    sizes,
    name,
    svgOffset,
    svgLength: payload.length,
    svgCrc32: crc32(payload),
  };
}

/**
 * 只计算打包后的大小，不分配内存。用于流式写入前预留空间。
 */
export function packedSize(
  svg: string | Uint8Array,
  options: Pick<PackOptions, 'sizes' | 'name' | 'normalize'> = {},
): number {
  const raw = toUtf8Bytes(svg);
  const payload = options.normalize ? normalizeSvgBytes(raw) : raw;
  const sizes = normalizeSizes(options.sizes ?? DEFAULT_SIZES);
  const nameBytes =
    options.name && options.name.trim().length > 0
      ? new TextEncoder().encode(options.name.trim())
      : new Uint8Array(0);
  return SLYO_HEADER_SIZE + sizes.length * SLYO_SIZE_ENTRY_SIZE + nameBytes.length + payload.length;
}
