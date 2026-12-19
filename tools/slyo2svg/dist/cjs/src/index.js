"use strict";
/**
 * index.ts - slyo2svg 公共入口。
 *
 * 库使用者只需要从这里导入；内部模块的划分（parse / pack / convert /
 * format）是给自己看的，不作为稳定 API 承诺。
 */
Object.defineProperty(exports, "__esModule", { value: true });
exports.SLYO2SVG_VERSION = exports.toUtf8Bytes = exports.stripBom = exports.normalizeSvgBytes = exports.normalizeLineEndings = exports.looksLikeSvg = exports.svgToSlyo = exports.summarizeSlyo = exports.slyoToSvg = exports.slyoInfoJson = exports.extractSvg = exports.describeSize = exports.packSlyo = exports.packedSize = exports.parseSlyo = exports.SlyoFormatError = exports.SlyoArgumentError = exports.formatCrc32 = exports.crc32Equals = exports.crc32 = exports.rasterizableSizes = exports.primarySize = exports.pickSize = exports.normalizeSizes = exports.markPrimarySize = exports.isSlyo = exports.SLYO_VERSION = exports.SLYO_SIZE_FLAG_RASTERIZABLE = exports.SLYO_SIZE_FLAG_PRIMARY = exports.SLYO_SIZE_FLAG_KNOWN = exports.SLYO_SIZE_ENTRY_SIZE = exports.SLYO_MAX_SVG_BYTES = exports.SLYO_MAX_SIZES = exports.SLYO_MAX_NAME_BYTES = exports.SLYO_MAX_DIMENSION = exports.SLYO_MAGIC_BYTES = exports.SLYO_MAGIC = exports.SLYO_HEADER_SIZE = exports.SLYO_FLAG_SORTED = exports.SLYO_FLAG_KNOWN = exports.DEFAULT_SIZES = exports.DEFAULT_PRIMARY_SIZE = void 0;
var format_js_1 = require("./format.js");
Object.defineProperty(exports, "DEFAULT_PRIMARY_SIZE", { enumerable: true, get: function () { return format_js_1.DEFAULT_PRIMARY_SIZE; } });
Object.defineProperty(exports, "DEFAULT_SIZES", { enumerable: true, get: function () { return format_js_1.DEFAULT_SIZES; } });
Object.defineProperty(exports, "SLYO_FLAG_KNOWN", { enumerable: true, get: function () { return format_js_1.SLYO_FLAG_KNOWN; } });
Object.defineProperty(exports, "SLYO_FLAG_SORTED", { enumerable: true, get: function () { return format_js_1.SLYO_FLAG_SORTED; } });
Object.defineProperty(exports, "SLYO_HEADER_SIZE", { enumerable: true, get: function () { return format_js_1.SLYO_HEADER_SIZE; } });
Object.defineProperty(exports, "SLYO_MAGIC", { enumerable: true, get: function () { return format_js_1.SLYO_MAGIC; } });
Object.defineProperty(exports, "SLYO_MAGIC_BYTES", { enumerable: true, get: function () { return format_js_1.SLYO_MAGIC_BYTES; } });
Object.defineProperty(exports, "SLYO_MAX_DIMENSION", { enumerable: true, get: function () { return format_js_1.SLYO_MAX_DIMENSION; } });
Object.defineProperty(exports, "SLYO_MAX_NAME_BYTES", { enumerable: true, get: function () { return format_js_1.SLYO_MAX_NAME_BYTES; } });
Object.defineProperty(exports, "SLYO_MAX_SIZES", { enumerable: true, get: function () { return format_js_1.SLYO_MAX_SIZES; } });
Object.defineProperty(exports, "SLYO_MAX_SVG_BYTES", { enumerable: true, get: function () { return format_js_1.SLYO_MAX_SVG_BYTES; } });
Object.defineProperty(exports, "SLYO_SIZE_ENTRY_SIZE", { enumerable: true, get: function () { return format_js_1.SLYO_SIZE_ENTRY_SIZE; } });
Object.defineProperty(exports, "SLYO_SIZE_FLAG_KNOWN", { enumerable: true, get: function () { return format_js_1.SLYO_SIZE_FLAG_KNOWN; } });
Object.defineProperty(exports, "SLYO_SIZE_FLAG_PRIMARY", { enumerable: true, get: function () { return format_js_1.SLYO_SIZE_FLAG_PRIMARY; } });
Object.defineProperty(exports, "SLYO_SIZE_FLAG_RASTERIZABLE", { enumerable: true, get: function () { return format_js_1.SLYO_SIZE_FLAG_RASTERIZABLE; } });
Object.defineProperty(exports, "SLYO_VERSION", { enumerable: true, get: function () { return format_js_1.SLYO_VERSION; } });
Object.defineProperty(exports, "isSlyo", { enumerable: true, get: function () { return format_js_1.isSlyo; } });
Object.defineProperty(exports, "markPrimarySize", { enumerable: true, get: function () { return format_js_1.markPrimarySize; } });
Object.defineProperty(exports, "normalizeSizes", { enumerable: true, get: function () { return format_js_1.normalizeSizes; } });
Object.defineProperty(exports, "pickSize", { enumerable: true, get: function () { return format_js_1.pickSize; } });
Object.defineProperty(exports, "primarySize", { enumerable: true, get: function () { return format_js_1.primarySize; } });
Object.defineProperty(exports, "rasterizableSizes", { enumerable: true, get: function () { return format_js_1.rasterizableSizes; } });
var crc32_js_1 = require("./crc32.js");
Object.defineProperty(exports, "crc32", { enumerable: true, get: function () { return crc32_js_1.crc32; } });
Object.defineProperty(exports, "crc32Equals", { enumerable: true, get: function () { return crc32_js_1.crc32Equals; } });
Object.defineProperty(exports, "formatCrc32", { enumerable: true, get: function () { return crc32_js_1.formatCrc32; } });
var errors_js_1 = require("./errors.js");
Object.defineProperty(exports, "SlyoArgumentError", { enumerable: true, get: function () { return errors_js_1.SlyoArgumentError; } });
Object.defineProperty(exports, "SlyoFormatError", { enumerable: true, get: function () { return errors_js_1.SlyoFormatError; } });
var parse_js_1 = require("./parse.js");
Object.defineProperty(exports, "parseSlyo", { enumerable: true, get: function () { return parse_js_1.parseSlyo; } });
var pack_js_1 = require("./pack.js");
Object.defineProperty(exports, "packedSize", { enumerable: true, get: function () { return pack_js_1.packedSize; } });
Object.defineProperty(exports, "packSlyo", { enumerable: true, get: function () { return pack_js_1.packSlyo; } });
var convert_js_1 = require("./convert.js");
Object.defineProperty(exports, "describeSize", { enumerable: true, get: function () { return convert_js_1.describeSize; } });
Object.defineProperty(exports, "extractSvg", { enumerable: true, get: function () { return convert_js_1.extractSvg; } });
Object.defineProperty(exports, "slyoInfoJson", { enumerable: true, get: function () { return convert_js_1.slyoInfoJson; } });
Object.defineProperty(exports, "slyoToSvg", { enumerable: true, get: function () { return convert_js_1.slyoToSvg; } });
Object.defineProperty(exports, "summarizeSlyo", { enumerable: true, get: function () { return convert_js_1.summarizeSlyo; } });
Object.defineProperty(exports, "svgToSlyo", { enumerable: true, get: function () { return convert_js_1.svgToSlyo; } });
var normalize_js_1 = require("./normalize.js");
Object.defineProperty(exports, "looksLikeSvg", { enumerable: true, get: function () { return normalize_js_1.looksLikeSvg; } });
Object.defineProperty(exports, "normalizeLineEndings", { enumerable: true, get: function () { return normalize_js_1.normalizeLineEndings; } });
Object.defineProperty(exports, "normalizeSvgBytes", { enumerable: true, get: function () { return normalize_js_1.normalizeSvgBytes; } });
Object.defineProperty(exports, "stripBom", { enumerable: true, get: function () { return normalize_js_1.stripBom; } });
Object.defineProperty(exports, "toUtf8Bytes", { enumerable: true, get: function () { return normalize_js_1.toUtf8Bytes; } });
var version_js_1 = require("./version.js");
Object.defineProperty(exports, "SLYO2SVG_VERSION", { enumerable: true, get: function () { return version_js_1.SLYO2SVG_VERSION; } });
//# sourceMappingURL=index.js.map