/**
 * clean.mjs - 删除构建产物。
 *
 * 只清 dist，不碰任何源码或 pnpm 的 node_modules，避免误删依赖导致
 * 重新安装。
 */

import { rmSync } from 'node:fs';
import { dirname, join, resolve } from 'node:path';
import { fileURLToPath } from 'node:url';

const root = resolve(dirname(fileURLToPath(import.meta.url)), '..');
rmSync(join(root, 'dist'), { recursive: true, force: true });
process.stdout.write('slyo2svg: 已删除 dist\n');
