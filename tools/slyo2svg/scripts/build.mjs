/**
 * build.mjs - 双产出构建（CJS + ESM）
 *
 * 两个 tsc 配置分别编译到 dist/cjs 与 dist/esm。编译完成后在两个
 * 输出目录里各写一份 package.json，声明该子树的模块类型；否则根
 * package.json 的 "type": "commonjs" 会让 Node 把 dist/esm 里的
 * ESM 文件当成 CommonJS 解析，import 语法直接抛 SyntaxError。
 *
 * 同时检查 CLI 产物是否保留了 shebang：npm 在 POSIX 上依赖它把
 * 脚本当可执行文件运行，tsc 正常情况下会保留，但这一步校验可以
 * 保证在任何 TypeScript 版本下都不会静默丢失。
 */

import { execFileSync } from 'node:child_process';
import { createRequire } from 'node:module';
import { existsSync, readFileSync, writeFileSync, mkdirSync, rmSync } from 'node:fs';
import { dirname, join, resolve } from 'node:path';
import { fileURLToPath } from 'node:url';

const require = createRequire(import.meta.url);
const root = resolve(dirname(fileURLToPath(import.meta.url)), '..');
const tsc = require.resolve('typescript/bin/tsc');

function runTsc(configName) {
  const configPath = join(root, configName);
  if (!existsSync(configPath)) {
    throw new Error(`缺少编译配置：${configName}`);
  }
  execFileSync(process.execPath, [tsc, '-p', configPath], {
    cwd: root,
    stdio: 'inherit',
  });
}

function writeModuleMarker(dir, type) {
  const pkgPath = join(root, dir, 'package.json');
  writeFileSync(pkgPath, `{\n  "type": "${type}"\n}\n`, 'utf8');
}

function assertShebang(relativePath) {
  const full = join(root, relativePath);
  if (!existsSync(full)) {
    throw new Error(`构建产物缺失：${relativePath}`);
  }
  const head = readFileSync(full, 'utf8').slice(0, 64);
  if (!head.startsWith('#!')) {
    writeFileSync(full, `#!/usr/bin/env node\n${readFileSync(full, 'utf8')}`, 'utf8');
  }
}

function assertVersionMatchesPackage() {
  const pkg = JSON.parse(readFileSync(join(root, 'package.json'), 'utf8'));
  const source = readFileSync(join(root, 'src', 'version.ts'), 'utf8');
  const match = /SLYO2SVG_VERSION\s*=\s*'([^']+)'/.exec(source);
  if (!match) {
    throw new Error('src/version.ts 里找不到 SLYO2SVG_VERSION 常量');
  }
  if (match[1] !== pkg.version) {
    throw new Error(
      `版本号不一致：package.json 是 ${pkg.version}，src/version.ts 是 ${match[1]}`,
    );
  }
}

rmSync(join(root, 'dist'), { recursive: true, force: true });
mkdirSync(join(root, 'dist'), { recursive: true });

assertVersionMatchesPackage();

runTsc('tsconfig.cjs.json');
runTsc('tsconfig.esm.json');

writeModuleMarker('dist/cjs', 'commonjs');
writeModuleMarker('dist/esm', 'module');

assertShebang('dist/cjs/src/cli.js');
assertShebang('dist/esm/src/cli.js');

process.stdout.write('slyo2svg: 构建完成（dist/cjs + dist/esm）\n');
