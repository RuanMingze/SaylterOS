"use strict";
/**
 * errors.ts - SLYO 解析/打包错误类型。
 *
 * 每个错误都带稳定的 code，调用方可以据此分支处理，而不是去匹配
 * 人类可读的错误文本。CLI 也把 code 打进输出，便于脚本化诊断。
 */
Object.defineProperty(exports, "__esModule", { value: true });
exports.SlyoArgumentError = exports.SlyoFormatError = void 0;
/**
 * SLYO 格式错误。message 面向人类阅读，code 面向程序判断。
 */
class SlyoFormatError extends Error {
    code;
    constructor(code, message) {
        super(message);
        this.name = 'SlyoFormatError';
        this.code = code;
    }
}
exports.SlyoFormatError = SlyoFormatError;
/**
 * 打包时的参数错误（与"文件内容不合法"区分开，便于 CLI 给出不同提示）。
 */
class SlyoArgumentError extends Error {
    code;
    constructor(code, message) {
        super(message);
        this.name = 'SlyoArgumentError';
        this.code = code;
    }
}
exports.SlyoArgumentError = SlyoArgumentError;
//# sourceMappingURL=errors.js.map