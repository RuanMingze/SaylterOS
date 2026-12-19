/**
 * build-icons.mjs - 把 assets/icons 下的 SVG 打包成 SLYO。
 *
 * 用法：
 *   node tools/slyo2svg/scripts/build-icons.mjs [源目录] [输出目录]
 *
 * 默认源目录是仓库的 assets/icons，输出目录与源相同（生成同名 .slyo）。
 * 打包参数与系统内的图标查找约定保持一致：
 *   - 尺寸白名单 16/20/24/32/48/64/128/256；
 *   - 主尺寸 32（任务栏与桌面网格都用它）。
 *
 * 该脚本不修改 SVG 内容，打包器默认也不做规范化，因此 .slyo 里保存的
 * 就是仓库里那份 SVG 的原始字节。
 */

import { readdirSync, readFileSync, writeFileSync, mkdirSync } from 'node:fs';
import { dirname, join, resolve, extname, basename } from 'node:path';
import { fileURLToPath } from 'node:url';

import { packSlyo } from '../dist/esm/src/index.js';

const here = dirname(fileURLToPath(import.meta.url));
const repoRoot = resolve(here, '..', '..', '..');

const srcDir = process.argv[2] ? resolve(process.argv[2]) : join(repoRoot, 'assets', 'icons');
const outDir = process.argv[3] ? resolve(process.argv[3]) : srcDir;

const SIZES = [16, 20, 24, 32, 48, 64, 128, 256];
const PRIMARY = 32;

mkdirSync(outDir, { recursive: true });

const files = readdirSync(srcDir).filter((name) => extname(name).toLowerCase() === '.svg');
if (files.length === 0) {
  process.stderr.write(`build-icons: ${srcDir} 下没有找到 .svg\n`);
  process.exit(1);
}

let total = 0;
for (const name of files) {
  const slug = basename(name, extname(name));
  const raw = readFileSync(join(srcDir, name));

  const result = packSlyo(raw, {
    sizes: SIZES,
    primary: PRIMARY,
    name: slug,
    normalize: false,
  });

  const target = join(outDir, `${slug}.slyo`);
  writeFileSync(target, result.bytes);
  total += result.bytes.length;

  process.stdout.write(
    `build-icons: ${slug}.svg → ${slug}.slyo（${result.bytes.length} 字节，` +
      `${result.sizes.length} 档尺寸）\n`,
  );
}

process.stdout.write(`build-icons: 完成，共 ${files.length} 个图标，${total} 字节\n`);
