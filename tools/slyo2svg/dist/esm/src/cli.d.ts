#!/usr/bin/env node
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
import { SLYO2SVG_VERSION } from './version.js';
export { SLYO2SVG_VERSION };
//# sourceMappingURL=cli.d.ts.map