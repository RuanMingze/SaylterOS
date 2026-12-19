/**
 * errors.ts - SLYO 解析/打包错误类型。
 *
 * 每个错误都带稳定的 code，调用方可以据此分支处理，而不是去匹配
 * 人类可读的错误文本。CLI 也把 code 打进输出，便于脚本化诊断。
 */

export type SlyoErrorCode =
  | 'BAD_MAGIC'
  | 'BAD_VERSION'
  | 'BAD_TOTAL_SIZE'
  | 'TRUNCATED'
  | 'BAD_OFFSET'
  | 'BAD_SVG_LENGTH'
  | 'BAD_SVG_CRC'
  | 'BAD_SIZE_COUNT'
  | 'BAD_SIZE_ENTRY'
  | 'BAD_SIZE_FLAGS'
  | 'BAD_SIZE_RESERVED'
  | 'OVERLAPPING_SEGMENTS'
  | 'BAD_NAME_ENCODING'
  | 'RESERVED_NOT_ZERO'
  | 'UNKNOWN_FLAGS'
  | 'SVG_EMPTY'
  | 'SVG_TOO_LARGE'
  | 'SVG_NOT_SVG'
  | 'NAME_TOO_LONG'
  | 'SIZE_OUT_OF_RANGE'
  | 'DUPLICATE_SIZE'
  | 'NO_SIZES'
  | 'TOO_MANY_SIZES';

/**
 * SLYO 格式错误。message 面向人类阅读，code 面向程序判断。
 */
export class SlyoFormatError extends Error {
  public readonly code: SlyoErrorCode;

  public constructor(code: SlyoErrorCode, message: string) {
    super(message);
    this.name = 'SlyoFormatError';
    this.code = code;
  }
}

/**
 * 打包时的参数错误（与"文件内容不合法"区分开，便于 CLI 给出不同提示）。
 */
export class SlyoArgumentError extends Error {
  public readonly code: SlyoErrorCode;

  public constructor(code: SlyoErrorCode, message: string) {
    super(message);
    this.name = 'SlyoArgumentError';
    this.code = code;
  }
}
