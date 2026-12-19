#!/usr/bin/env node
"use strict";
/**
 * cli.ts - slyo2svg 命令行入口。
 *
 * 四个动作：
 *   slyo2svg <in.slyo> [-o out.svg] [--normalize]   取出原始 SVG
 *   slyo2svg info <in.slyo> [--json]                查看容器信息
 *   slyo2svg verify <in.slyo>                       只做完整校验
 *   slyo2svg pack <in.svg> [-o out.slyo] [选项]      打包成 SLYO
 *
 * 退出码约定：0 成功，1 用法错误，2 文件格式错误。这样 shell 脚本可以
 * 不解析文本就区分"我参数写错了"和"这个图标坏了"。
 */
Object.defineProperty(exports, "__esModule", { value: true });
exports.SLYO2SVG_VERSION = void 0;
const promises_1 = require("node:fs/promises");
const node_path_1 = require("node:path");
const node_util_1 = require("node:util");
const errors_js_1 = require("./errors.js");
const convert_js_1 = require("./convert.js");
const pack_js_1 = require("./pack.js");
const format_js_1 = require("./format.js");
const parse_js_1 = require("./parse.js");
const version_js_1 = require("./version.js");
Object.defineProperty(exports, "SLYO2SVG_VERSION", { enumerable: true, get: function () { return version_js_1.SLYO2SVG_VERSION; } });
const USAGE = `slyo2svg ${version_js_1.SLYO2SVG_VERSION} — SLYO (Saylter Icon Object) 工具

用法：
  slyo2svg <in.slyo> [-o out.svg] [--normalize] [--json]
      取出容器里的原始 SVG。省略 -o 时写到标准输出。

  slyo2svg info <in.slyo> [--json]
      打印格式版本、尺寸白名单、SVG 偏移与 CRC。

  slyo2svg verify <in.slyo>
      执行完整校验，不产生输出文件。校验通过打印 OK。

  slyo2svg pack <in.svg> [-o out.slyo] [--sizes 16,24,32] [--name 名称]
                [--primary 32] [--normalize]
      把 SVG 打包成 SLYO。省略 -o 时输出同名 .slyo。

选项：
  -o, --output <path>   输出路径
      --normalize       最小规范化（去 BOM、CRLF 统一为 LF）
      --json            以 JSON 输出信息（仅 convert 与 info）
      --sizes <列表>    尺寸白名单，逗号分隔，支持 24 或 24x24
      --name <名称>     图标名，UTF-8，最多 255 字节
      --primary <边长>  主尺寸，必须是白名单中的方形尺寸
  -h, --help            显示本帮助
  -V, --version         显示版本

示例：
  slyo2svg calc.slyo -o calc.svg
  slyo2svg info calc.slyo
  slyo2svg pack calc.svg --sizes 16,24,32,48 --name Calculator -o calc.slyo
`;
/** 统一的错误退出：文件名 + code + 说明。 */
function fail(code, message) {
    process.stderr.write(`${message}\n`);
    process.exit(code);
}
/** 把 CLI 里的尺寸文本解析成 SlyoSize 或方形数字数组。 */
function parseSizes(text) {
    const parts = text
        .split(',')
        .map((s) => s.trim())
        .filter((s) => s.length > 0);
    if (parts.length === 0) {
        throw new errors_js_1.SlyoArgumentError('NO_SIZES', '--sizes 没有解析出任何尺寸');
    }
    const out = [];
    for (const part of parts) {
        const match = /^(\d+)(?:\s*[xX×]\s*(\d+))?$/.exec(part);
        if (!match) {
            throw new errors_js_1.SlyoArgumentError('SIZE_OUT_OF_RANGE', `无法解析尺寸 "${part}"，应为 24 或 24x24`);
        }
        const width = Number(match[1]);
        const height = match[2] === undefined ? width : Number(match[2]);
        out.push({ width, height, flags: 1 });
    }
    return out;
}
/** 读取输入文件；不存在时给出清晰提示而不是抛堆栈。 */
async function readInput(path) {
    try {
        return new Uint8Array(await (0, promises_1.readFile)(path));
    }
    catch (err) {
        const reason = err instanceof Error ? err.message : String(err);
        fail(1, `无法读取 ${path}：${reason}`);
    }
}
/** 写出文件；失败时给出路径与原因。 */
async function writeOutput(path, data) {
    try {
        await (0, promises_1.writeFile)(path, data);
    }
    catch (err) {
        const reason = err instanceof Error ? err.message : String(err);
        fail(1, `无法写入 ${path}：${reason}`);
    }
}
/** 由输入路径推导默认输出路径。 */
function defaultOutputPath(input, ext) {
    const name = (0, node_path_1.basename)(input, (0, node_path_1.extname)(input));
    return (0, node_path_1.join)((0, node_path_1.dirname)((0, node_path_1.resolve)(input)), `${name}${ext}`);
}
/** 处理默认的"SLYO → SVG"动作。 */
async function runConvert(input, output, normalize, json) {
    const bytes = await readInput(input);
    const result = (0, convert_js_1.extractSvg)(bytes, { normalize });
    if (json) {
        const payload = {
            ...(0, convert_js_1.slyoInfoJson)(result.info),
            normalized: result.normalized,
            svgText: result.svgText,
        };
        process.stdout.write(`${JSON.stringify(payload, null, 2)}\n`);
        return;
    }
    if (output) {
        await writeOutput(output, result.svgBytes);
        process.stderr.write(`slyo2svg: ${(0, node_path_1.basename)(input)} → ${output}（${result.svgBytes.length} 字节` +
            `${result.normalized ? '，已规范化' : '，原样提取'}）\n`);
        return;
    }
    process.stdout.write(Buffer.from(result.svgBytes));
}
/** 处理 info 动作。 */
async function runInfo(input, json) {
    const bytes = await readInput(input);
    const info = (0, parse_js_1.parseSlyo)(bytes);
    if (json) {
        process.stdout.write(`${JSON.stringify((0, convert_js_1.slyoInfoJson)(info), null, 2)}\n`);
        return;
    }
    process.stdout.write(`${(0, convert_js_1.summarizeSlyo)(info)}\n`);
}
/** 处理 verify 动作。 */
async function runVerify(input) {
    const bytes = await readInput(input);
    const info = (0, parse_js_1.parseSlyo)(bytes);
    process.stdout.write(`OK  ${(0, node_path_1.basename)(input)}  SLYO v${info.version}  ${info.totalSize} 字节  ` +
        `${info.sizes.length} 档尺寸  SVG ${info.svgLength} 字节\n`);
}
/** 处理 pack 动作。 */
async function runPack(input, output, options) {
    const bytes = await readInput(input);
    if ((0, format_js_1.isSlyo)(bytes)) {
        fail(1, `${input} 已经是 SLYO 文件，不需要再打包`);
    }
    const packOptions = {
        normalize: options.normalize,
    };
    if (options.sizes !== undefined)
        packOptions.sizes = parseSizes(options.sizes);
    if (options.name !== undefined)
        packOptions.name = options.name;
    if (options.primary !== undefined)
        packOptions.primary = Number(options.primary);
    if (options.primary !== undefined) {
        const value = Number(options.primary);
        if (!Number.isInteger(value) || value <= 0) {
            fail(1, `--primary 需要正整数，收到 "${options.primary}"`);
        }
    }
    const result = (0, pack_js_1.packSlyo)(bytes, packOptions);
    const target = output ?? defaultOutputPath(input, '.slyo');
    await writeOutput(target, result.bytes);
    process.stdout.write(`slyo2svg: ${(0, node_path_1.basename)(input)} → ${target}（${result.bytes.length} 字节，` +
        `SVG ${result.svgLength} 字节，${result.sizes.length} 档尺寸` +
        `${result.name ? `，名称 ${result.name}` : ''}）\n`);
}
/**
 * 解析命令行参数。parseArgs 在遇到未知选项或缺失值时会抛错，
 * 这里统一转成"打印用法并退出 1"，避免把堆栈丢给用户。
 */
function parseCliArgs() {
    try {
        const parsed = (0, node_util_1.parseArgs)({
            allowPositionals: true,
            options: {
                output: { type: 'string', short: 'o' },
                sizes: { type: 'string' },
                name: { type: 'string' },
                primary: { type: 'string' },
                normalize: { type: 'boolean', default: false },
                json: { type: 'boolean', default: false },
                help: { type: 'boolean', short: 'h', default: false },
                version: { type: 'boolean', short: 'V', default: false },
            },
        });
        return {
            values: parsed.values,
            positionals: parsed.positionals,
        };
    }
    catch (err) {
        const reason = err instanceof Error ? err.message : String(err);
        process.stderr.write(`${reason}\n\n${USAGE}`);
        process.exit(1);
    }
}
/** 主流程。 */
async function main() {
    const { values, positionals } = parseCliArgs();
    if (values.help) {
        process.stdout.write(USAGE);
        return;
    }
    if (values.version) {
        process.stdout.write(`${version_js_1.SLYO2SVG_VERSION}\n`);
        return;
    }
    if (positionals.length === 0) {
        process.stderr.write(USAGE);
        process.exit(1);
    }
    const first = positionals[0];
    const knownCommands = new Set(['info', 'verify', 'pack']);
    let command;
    let inputArg;
    if (knownCommands.has(first)) {
        command = first;
        if (positionals.length < 2) {
            fail(1, `${command} 需要指定输入文件\n\n${USAGE}`);
        }
        inputArg = positionals[1];
    }
    else {
        command = 'convert';
        inputArg = first;
    }
    if (positionals.length > (command === 'convert' ? 1 : 2)) {
        fail(1, `多余的参数：${positionals.slice(command === 'convert' ? 1 : 2).join(' ')}`);
    }
    try {
        if (command === 'convert') {
            await runConvert(inputArg, values.output, values.normalize === true, values.json === true);
        }
        else if (command === 'info') {
            await runInfo(inputArg, values.json === true);
        }
        else if (command === 'verify') {
            await runVerify(inputArg);
        }
        else {
            await runPack(inputArg, values.output, {
                sizes: values.sizes,
                name: values.name,
                primary: values.primary,
                normalize: values.normalize === true,
            });
        }
    }
    catch (err) {
        if (err instanceof errors_js_1.SlyoFormatError) {
            process.stderr.write(`格式错误 [${err.code}]：${err.message}\n`);
            process.exit(2);
        }
        if (err instanceof errors_js_1.SlyoArgumentError) {
            process.stderr.write(`参数错误 [${err.code}]：${err.message}\n`);
            process.exit(1);
        }
        const reason = err instanceof Error ? err.stack ?? err.message : String(err);
        process.stderr.write(`内部错误：${reason}\n`);
        process.exit(1);
    }
}
void main();
//# sourceMappingURL=cli.js.map