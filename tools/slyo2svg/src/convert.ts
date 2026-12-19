/**
 * convert.ts - 面向使用者的高层 API。
 *
 * 解析器（parse.ts）与打包器（pack.ts）是"格式层"，这里负责把格式层
 * 包装成两个一眼能懂的动作：从 SLYO 取出 SVG、把 SVG 装进 SLYO。
 * CLI 与库调用共用这一层，保证两边行为完全一致。
 */

import { formatCrc32 } from './crc32.js';
import { parseSlyo, type ParseOptions } from './parse.js';
import { packSlyo, type PackOptions, type PackResult } from './pack.js';
import { normalizeSvgBytes } from './normalize.js';
import {
  SLYO_SIZE_FLAG_PRIMARY,
  SLYO_SIZE_FLAG_RASTERIZABLE,
  primarySize,
  type SlyoImage,
} from './format.js';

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
export function extractSvg(
  input: Uint8Array | ArrayBuffer | ArrayBufferView,
  options: ExtractSvgOptions = {},
): ExtractSvgResult {
  const info = parseSlyo(input, { skipCrc: options.skipCrc ?? false });
  const normalized = options.normalize === true;
  const svgBytes = normalized ? normalizeSvgBytes(info.svg) : info.svg;

  return {
    info,
    svgBytes,
    svgText: new TextDecoder('utf-8').decode(svgBytes),
    normalized,
    crcVerified: options.skipCrc ? null : true,
  };
}

/** extractSvg 的语义化别名，便于 `slyo2svg` 这个名字直接对应 API。 */
export const slyoToSvg = extractSvg;

/** packSlyo 的语义化别名。 */
export function svgToSlyo(svg: string | Uint8Array, options: PackOptions = {}): PackResult {
  return packSlyo(svg, options);
}

/**
 * 把尺寸条目格式化成人类可读文本，如 `48×48(可栅格化|主尺寸)`。
 */
export function describeSize(size: { width: number; height: number; flags: number }): string {
  const marks: string[] = [];
  if ((size.flags & SLYO_SIZE_FLAG_RASTERIZABLE) !== 0) marks.push('可栅格化');
  if ((size.flags & SLYO_SIZE_FLAG_PRIMARY) !== 0) marks.push('主尺寸');
  const suffix = marks.length > 0 ? `(${marks.join('|')})` : '(仅声明)';
  return `${size.width}×${size.height}${suffix}`;
}

/**
 * 生成一份多行摘要，CLI 的 info 命令直接打印它。
 */
export function summarizeSlyo(info: SlyoImage): string {
  const lines: string[] = [];
  lines.push(`格式        SLYO v${info.version}`);
  lines.push(`文件大小    ${info.totalSize} 字节`);
  lines.push(`图标名      ${info.name ?? '（未设置）'}`);
  lines.push(
    `SVG 载荷    ${info.svgLength} 字节 @ 偏移 ${info.svgOffset}，CRC-32 ${formatCrc32(info.svgCrc32)}`,
  );
  lines.push(`尺寸白名单  ${info.sizes.length} 档`);
  for (const size of info.sizes) {
    lines.push(`            ${describeSize(size)}`);
  }
  const primary = primarySize(info.sizes);
  if (primary) {
    lines.push(`默认尺寸    ${primary.width}×${primary.height}`);
  }
  return lines.join('\n');
}

/**
 * 生成机器可读摘要，字段命名与格式文档保持一致。
 */
export function slyoInfoJson(info: SlyoImage): Record<string, unknown> {
  return {
    format: 'SLYO',
    version: info.version,
    totalSize: info.totalSize,
    name: info.name,
    svgOffset: info.svgOffset,
    svgLength: info.svgLength,
    svgCrc32: formatCrc32(info.svgCrc32),
    sizes: info.sizes.map((s) => ({
      width: s.width,
      height: s.height,
      rasterizable: (s.flags & SLYO_SIZE_FLAG_RASTERIZABLE) !== 0,
      primary: (s.flags & SLYO_SIZE_FLAG_PRIMARY) !== 0,
    })),
  };
}
