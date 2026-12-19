"use strict";
/**
 * version.ts - 包版本号。
 *
 * 单独成文件的原因：CLI（cli.ts）是自执行入口，测试或工具一旦 import
 * 它就会触发一次参数解析。版本号被测试和 CLI 共用，放在这里可以避免
 * 为了读一个常量而引入副作用。
 *
 * 该常量必须与 package.json 的 version 相同，构建脚本会做一致性检查。
 */
Object.defineProperty(exports, "__esModule", { value: true });
exports.SLYO2SVG_VERSION = void 0;
exports.SLYO2SVG_VERSION = '1.0.1';
//# sourceMappingURL=version.js.map