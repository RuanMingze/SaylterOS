/**
 * index.ts - slyo2svg 公共入口。
 *
 * 库使用者只需要从这里导入；内部模块的划分（parse / pack / convert /
 * format）是给自己看的，不作为稳定 API 承诺。
 */

export {
  DEFAULT_PRIMARY_SIZE,
  DEFAULT_SIZES,
  SLYO_FLAG_KNOWN,
  SLYO_FLAG_SORTED,
  SLYO_HEADER_SIZE,
  SLYO_MAGIC,
  SLYO_MAGIC_BYTES,
  SLYO_MAX_DIMENSION,
  SLYO_MAX_NAME_BYTES,
  SLYO_MAX_SIZES,
  SLYO_MAX_SVG_BYTES,
  SLYO_SIZE_ENTRY_SIZE,
  SLYO_SIZE_FLAG_KNOWN,
  SLYO_SIZE_FLAG_PRIMARY,
  SLYO_SIZE_FLAG_RASTERIZABLE,
  SLYO_VERSION,
  isSlyo,
  markPrimarySize,
  normalizeSizes,
  pickSize,
  primarySize,
  rasterizableSizes,
  type SlyoImage,
  type SlyoSize,
} from './format.js';

export { crc32, crc32Equals, formatCrc32 } from './crc32.js';

export {
  SlyoArgumentError,
  SlyoFormatError,
  type SlyoErrorCode,
} from './errors.js';

export { parseSlyo, type ParseOptions } from './parse.js';

export {
  packedSize,
  packSlyo,
  type PackOptions,
  type PackResult,
} from './pack.js';

export {
  describeSize,
  extractSvg,
  slyoInfoJson,
  slyoToSvg,
  summarizeSlyo,
  svgToSlyo,
  type ExtractSvgOptions,
  type ExtractSvgResult,
} from './convert.js';

export {
  looksLikeSvg,
  normalizeLineEndings,
  normalizeSvgBytes,
  stripBom,
  toUtf8Bytes,
} from './normalize.js';

export { SLYO2SVG_VERSION } from './version.js';
