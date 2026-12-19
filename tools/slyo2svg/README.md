# slyo2svg

**SLYO (Saylter Icon Object)** 的读写工具与 SVG 提取器。

SLYO 是 [SaylterOS](https://github.com/RuanMingze/SaylterOS) 自研的图标容器格式：一份文件里保存**一份原始 SVG**，外加一份**受控的尺寸白名单**。它解决的是"任务栏要 20×20、桌面网格要 48×48、高分屏要 256×256，而设计师只给了一份 SVG"这件事，同时保证任何工具都不能偷偷改写那份 SVG。

- 零依赖，同时提供 CommonJS 与 ESM 入口
- 解析器做全量校验，损坏文件只会得到明确错误码，不会得到半可信结果
- 提取时逐字节回吐原始 SVG，CRC-32 用来证明"这确实是你放进去的那份"
- 与 SaylterOS 内核的 C 解码器共享同一套字段布局与挑档规则

## 安装

```bash
pnpm add @ruanmingze/slyo2svg
# 或
npm i @ruanmingze/slyo2svg
```

命令行工具随包提供（命令名仍是 `slyo2svg`）：

```bash
npx slyo2svg --help
```

## 为什么不是直接用 SVG 或 PNG

| 方案 | 问题 |
| --- | --- |
| 只给 SVG | 每帧绘制小图标都要扫一遍路径并栅格化，任务栏 8 个图标就是 8 次重复劳动 |
| 只给 PNG | 只有一种尺寸，缩到 16 会糊，放到 256 会马赛克 |
| SVG + 多张 PNG | 分发时容易漏文件；PNG 里的矢量信息已经丢了，改主题色要重新导出 |
| 图标字体 | 无法表达多色图标，无障碍语义也差 |

SLYO 的取舍是：**矢量只存一份，尺寸只声明清单**。绘制方按清单挑档，栅格化结果由绘制方自己缓存；容器本身不做像素级承诺，因此文件很小，也不会因为某个尺寸缺失而"掉图标"。

## 格式规格

所有整数均为小端。

### 头部（固定 48 字节）

| 偏移 | 类型 | 字段 | 说明 |
| --- | --- | --- | --- |
| 0 | u8[4] | `magic` | 固定 `SLYO` |
| 4 | u16 | `version` | 当前为 `1`，未知版本必须拒绝 |
| 6 | u16 | `flags` | bit0 = 尺寸表按面积升序；其余位必须为 0 |
| 8 | u32 | `total_size` | 文件总字节数，必须等于实际长度 |
| 12 | u32 | `svg_offset` | 原始 SVG 偏移，必须 ≥ 48 |
| 16 | u32 | `svg_length` | 原始 SVG 字节数，1..4194304 |
| 20 | u32 | `svg_crc32` | SVG 原始字节的 CRC-32/ISO-HDLC |
| 24 | u32 | `size_count` | 尺寸条目数量，1..64 |
| 28 | u32 | `size_table_offset` | 尺寸表偏移，必须 ≥ 48 |
| 32 | u32 | `name_offset` | 图标名偏移，`0` 表示无名称 |
| 36 | u32 | `name_length` | 图标名字节数，`0..255` |
| 40 | u64 | `reserved` | 必须为 `0` |

### 尺寸条目（`size_count` × 8 字节）

| 偏移 | 类型 | 字段 | 说明 |
| --- | --- | --- | --- |
| 0 | u16 | `width` | 1..4096 |
| 2 | u16 | `height` | 1..4096 |
| 4 | u16 | `flags` | bit0 = 可栅格化，bit1 = 主尺寸 |
| 6 | u16 | `reserved` | 必须为 `0` |

### 正文

按「尺寸表 → 图标名（UTF-8，无 NUL 结尾）→ 原始 SVG 字节」排列。解析器不依赖这个顺序，一切以头部偏移为准；但打包器固定按此顺序输出，便于内核侧用一次顺序读取出 SVG。

### 挑档规则

请求边长 `target` 时：

1. 在"最大边 ≥ target"的条目里挑**最小**的一档（缩小比放大清晰）；
2. 没有更大的档，退回**最大**的一档；
3. 尺寸表为空则无可用尺寸（解析器不会允许空表存在）。

JS 侧用 `pickSize()`，内核侧用 `slyo_pick_size()`，两者规则逐字对应。

### 最小规范化

SLYO 承诺"取回原版 SVG"。默认提取结果与原始字节完全一致。

可选的 `normalize` 只做两件不改变 SVG 语义的事：

- 去掉 UTF-8 BOM；
- 把 `CRLF` / 单独 `CR` 统一为 `LF`。

属性顺序、缩进、注释、路径精度一律不动。无论是否规范化，CRC-32 始终针对**原始存储字节**计算。

## 命令行

```bash
# 取出原始 SVG（默认写到标准输出）
slyo2svg calc.slyo -o calc.svg

# 取出并顺便做最小规范化
slyo2svg calc.slyo --normalize -o calc.svg

# 查看容器信息
slyo2svg info calc.slyo
slyo2svg info calc.slyo --json

# 只校验，不产出文件
slyo2svg verify calc.slyo

# 打包
slyo2svg pack calc.svg --sizes 16,24,32,48,64,128,256 --name Calculator --primary 32 -o calc.slyo
```

退出码：`0` 成功，`1` 用法/参数错误，`2` 文件格式错误。

## API

```ts
import {
  parseSlyo,
  packSlyo,
  extractSvg,
  pickSize,
  SlyoFormatError,
} from '@ruanmingze/slyo2svg';

// 打包：默认尺寸白名单 16/24/32/48/64/128/256，主尺寸 32
const packed = packSlyo(svgText, {
  sizes: [16, 24, 32, 48],
  name: 'Calculator',
  primary: 32,
});
await writeFile('calc.slyo', packed.bytes);

// 解析：全量校验，失败抛 SlyoFormatError
const info = parseSlyo(await readFile('calc.slyo'));
console.log(info.name, info.svgLength, info.sizes);

// 提取：原样回吐 SVG
const { svgText: original } = extractSvg(await readFile('calc.slyo'));

// 挑档：请求 20×20
const size = pickSize(info.sizes, 20); // → 24×24
```

### 主要导出

| 名称 | 作用 |
| --- | --- |
| `parseSlyo(data, options?)` | 解析并全量校验，返回 `SlyoImage` |
| `packSlyo(svg, options?)` | 打包成 SLYO，返回 `PackResult` |
| `packedSize(svg, options?)` | 只算打包后大小，不分配内存 |
| `extractSvg(data, options?)` | 提取 SVG（可选最小规范化） |
| `slyoToSvg` / `svgToSlyo` | 上面两个动作的语义化别名 |
| `pickSize` / `primarySize` / `rasterizableSizes` | 尺寸选择工具 |
| `normalizeSizes` / `markPrimarySize` | 尺寸表构造工具 |
| `isSlyo` / `looksLikeSvg` | 快速形态判断 |
| `crc32` / `formatCrc32` | CRC-32 计算与格式化 |
| `summarizeSlyo` / `slyoInfoJson` | 人类可读摘要与 JSON 摘要 |
| `SlyoFormatError` / `SlyoArgumentError` | 带稳定 `code` 的错误类型 |

## 错误码

| code | 触发条件 |
| --- | --- |
| `TRUNCATED` | 文件短于 48 字节头部 |
| `BAD_MAGIC` | 魔数不是 `SLYO` |
| `BAD_VERSION` | 版本不是 1 |
| `BAD_TOTAL_SIZE` | `total_size` 与实际长度不一致 |
| `RESERVED_NOT_ZERO` | 头部保留字段非 0 |
| `UNKNOWN_FLAGS` | 头部出现未知标志位 |
| `BAD_SIZE_COUNT` | 尺寸数量不在 1..64 |
| `BAD_SIZE_ENTRY` | 尺寸越界或重复 |
| `BAD_SIZE_FLAGS` | 尺寸条目出现未知标志位 |
| `BAD_SIZE_RESERVED` | 尺寸条目保留字段非 0 |
| `BAD_OFFSET` | 偏移越界或落在头部区域内 |
| `BAD_SVG_LENGTH` | SVG 长度为 0、越界或超过 4MB |
| `BAD_SVG_CRC` | SVG 载荷 CRC-32 不匹配 |
| `OVERLAPPING_SEGMENTS` | 尺寸表 / 名称 / SVG 区间互相重叠 |
| `BAD_NAME_ENCODING` | 图标名不是合法 UTF-8 |
| `SVG_EMPTY` / `SVG_TOO_LARGE` / `SVG_NOT_SVG` | 打包输入不合法 |
| `NAME_TOO_LONG` | 图标名超过 255 字节 |
| `SIZE_OUT_OF_RANGE` / `DUPLICATE_SIZE` / `NO_SIZES` / `TOO_MANY_SIZES` | 尺寸参数不合法 |

## 兼容性

- 解析器遇到未知 `version`、未知 `flags` 一律拒绝，而不是猜测语义。新增能力必须升版本号。
- 尺寸条目上限 64、单边上限 4096、SVG 上限 4MB，都是硬限制。这些值在 SaylterOS 内核侧有同源常量，改动必须两侧同步。
- `total_size` 要求严格等于实际长度，因此**不能**把 SLYO 嵌入到更大的容器里直接解析；需要先切出准确长度的那一段。

## 许可

GPL-3.0-only。与 SaylterOS 主仓库一致。
