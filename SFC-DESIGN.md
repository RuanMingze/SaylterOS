# SaylterOS 系统文件校验与在线修复（sfc）设计

> 状态：Phase 0 已实现（`sfc repair --full`），组件化 P1+ 仍按本文设计推进
> 目标读者：内核/文件系统/网络模块维护者

## 0. Phase 0 实现（2026-12-05）

为了在【还没有 SlyzSxS 组件存储、服务器只托管完整 IDE 镜像】的前提下提供可用修复，
我们采用【`sfc repair --full` 通过 HTTP Range 按需读取服务器完整镜像】的方案；
当前实现可以完成【版本严格匹配校验、引导系统区恢复、system/usr/etc/Programs
目录的文件级恢复，且不触碰 home、账户文件与页文件】；这个方案适合
【0.3 RC 单机修复的当前规模】；它的边界是【服务器镜像必须带 LBA18 版本固化块
并支持 Range；版本不一致时拒绝修复；修复引导区后必须重启】，后续想要
【组件级修复、断点续传与差分补丁】，可以按【P1 的 SlyzSxS 清单 + blob 下载】
的路线增量扩展，不用推翻现有代码。

实现位置：

- `src/include/saylter_version.h`：版本号唯一权威来源（`0.3-RC`）；
- `src/include/version_block.h`：LBA18 512B 版本块（magic/version/arch/build/CRC32）；
- `src/kernel/img_src.c`：HTTP Range 按需读取 + 64KB 窗口缓存；
- `src/kernel/slyzfs_ro.c`：SlyzFS v2 只读解析（卷头/MFT/USA/目录索引/extent）；
- `src/kernel/sfc.c`：`sfc status` 与 `sfc repair --full`；
- `src/kernel/net.c`：`net_http_get_range`（206 Partial Content）；
- `build.ps1`：读取版本头生成版本块写入 LBA18，并预置 `C:\etc\version`；
- `build/sfc-http.py`、`build/sfc-e2e.ps1`：本地 Range 服务器与 QEMU 端到端回归。

保护范围：修复只处理白名单目录（`system`、`usr`、`etc`、`Programs`），
跳过 `home`、`etc\passwd`、`etc\shadow`、`etc\system.cfg`、`etc\pagefile.os`、
`system\logs` 以及带 SlyzFS 保护位的文件。


## 1. 背景

SaylterOS 目前没有类似 Windows `sfc` 的系统文件校验命令。系统文件损坏后
只能重装或重刷整盘镜像，代价过高。

Windows 的做法不是"下载整个系统镜像"，而是：

- 本地有一份受保护文件的权威清单（组件清单 + 哈希 + 版本）；
- `sfc /scannow` 用这份清单在本地校验并从 **WinSxS**（Windows Side-by-Side，
  本地组件存储）恢复；
- 只有组件存储也损坏时，`DISM /RestoreHealth` 才按**文件/组件粒度**
  从 Windows Update 下载缺失内容；
- 服务器端保存的是按组件版本组织的 payload，客户端按需拉取。

SaylterOS 可以做得更简单：**内容寻址 blob + 签名清单**。服务器只存文件，
不存整盘镜像；修复时只下载哈希不匹配的那几个文件。

### 命名

`Slyz` 前缀代表系统，因此本地组件存储命名为 **SlyzSxS**（Slyz Side-by-Side），
与 Windows 的 WinSxS 职责对应：

- 保存系统文件的出厂副本与组件清单；
- 是 `sfc verify / repair` 的首选本地修复源；
- 在线修复只补 SlyzSxS 里也没有或已损坏的文件。

SlyzSxS 按**完整组件化**设计（类 WinSxS）：

- 每个系统文件归属于一个组件，组件身份 =
  `name + version + arch`（可选公钥令牌）；
- payload 按 SHA-256 内容寻址，多版本共享同一份数据，天然去重；
- 系统路径优先用硬链接指向 payload；SlyzFS 不支持硬链接时退化为
  独立副本，对外行为一致，只多占空间；
- 保留当前版本与上一版本，支持修复失败回滚；`sfc cleanup` 按策略清理旧版本。

## 2. 目标与非目标

### 目标

1. `sfc verify`：扫描系统文件，报告缺失、损坏、版本不符。
2. `sfc repair`：从自建服务器按需下载坏文件并原子恢复。
3. `sfc repair --offline`：从安装介质或本地备份修复，断网可用。
4. 服务器只保存文件级 blob，支持多版本共存与去重。
5. 清单可签名，客户端验签后才信任；下载内容用 SHA-256 校验。

### 非目标

- 不做整盘镜像上传/下发。
- 不修复用户数据文件（`/home`、用户文档），只修系统目录。
- 不做系统更新/升级（那是另一套流程，可复用本方案的 manifest 与 blob）。
- 不做实时完整性监控（后续可加）。

## 3. 威胁模型

| 威胁 | 对策 |
|---|---|
| 服务器被劫持，下发恶意文件 | 清单离线签名；客户端内置公钥验签 |
| 传输被篡改 | HTTPS + blob SHA-256 校验 |
| 重放旧版本（含已知漏洞） | manifest 带单调递增 `release_seq`，拒绝降级 |
| 本地清单被篡改 | 清单必须验签；不信任本地未签名清单 |
| 半途掉电导致系统损坏 | 先下载到临时区、全部校验后再两阶段替换 |
| 攻击者用手工文件冒充修复源 | blob 必须匹配清单哈希；离线源同样校验 |

## 4. 总体架构

```
构建机                       你的服务器                     SaylterOS
------                       ----------                     ---------
build.ps1                    nginx 静态目录                  sfc verify
  ├─ 收集系统文件列表   →    /manifests/<release>.json      ├─ 读 SlyzSxS 清单（验签）
  ├─ 计算 SHA-256            /manifests/<release>.json.sig  ├─ 逐文件算哈希
  ├─ 生成组件清单+index      /manifests/components/*.json   └─ 报告差异
  ├─ 私钥签名（离线）   →    内容寻址，天然去重
  └─ 上传脚本（手动）         支持 ETag / Range              sfc repair
                                                            ├─ 先从 SlyzSxS 恢复
                                                            ├─ 缺失再按哈希拉 blob
                                                            ├─ 校验 + 原子替换
                                                            └─ 重启项入待办队列
```

关键点：**服务器的存储量 ≈ 所有版本系统文件的并集**，而不是每个版本一份
完整镜像。相同文件只存一份。

### SlyzSxS 目录

```
/system/slyzsxs/
├── index.json                       # 全局索引：release、release_seq、当前组件表
├── index.json.sig                   # 索引签名
├── components/
│   ├── kernel_0.3-beta2_x86_64.json          # 组件清单（文件、哈希、版本）
│   └── display_0.3-beta2_x86_64.json
├── store/
│   └── <sha256>                     # payload，只读，内容寻址，多版本共享
├── prev/                            # 上一版本索引（用于回滚）
│   └── index.json
├── pending.json                     # 下次启动前待替换项
├── protected.json                   # 受保护路径 → 组件映射
└── log/sfc.log                      # 修复审计日志
```

- 组件清单命名：`<name>_<version>_<arch>.json`，与 WinSxS 的组件目录名
  一一对应，但用文件而不是目录。
- `store/<sha256>` 与服务器 `/blobs/ab/cd/<sha256>` 使用同一套哈希；
  修复时先查本地 SlyzSxS，命中就不再下载。
- 系统路径（如 `/system/kernel.elf`）通过 `protected.json` 映射到组件与
  payload；硬链接由构建期或安装期建立，`sfc verify` 只认 payload 哈希。
- `prev/` 只保留一份索引，payload 仍共享 `store/`，回滚不需要额外下载。

## 5. 清单格式

清单是唯一权威来源，必须验签后再解析。建议 JSON（内核已有轻量解析能力），
也可用二进制格式减少体积。

清单分两级：**全局索引**（`index.json`）+ **组件清单**（`components/*.json`）。
全局索引很小，组件清单按需读取。

### 5.1 全局索引

```json
{
  "index_version": 1,
  "release": "0.3-beta2",
  "release_seq": 2026120501,
  "created_utc": "2026-12-05T00:00:00Z",
  "arch": "x86_64",
  "key_id": "saylter-release-2026",
  "components": [
    {
      "name": "kernel",
      "version": "0.3-beta2",
      "manifest": "kernel_0.3-beta2_x86_64.json",
      "manifest_sha256": "ab12...（组件清单本身的哈希）",
      "critical": true,
      "files": 1
    },
    {
      "name": "display",
      "version": "0.3-beta2",
      "manifest": "display_0.3-beta2_x86_64.json",
      "manifest_sha256": "cd34...",
      "critical": false,
      "files": 2
    }
  ]
}
```

### 5.2 组件清单

```json
{
  "component": "kernel",
  "version": "0.3-beta2",
  "arch": "x86_64",
  "files": [
    {
      "path": "/system/kernel.elf",
      "sha256": "9f2c8a...",
      "size": 2510424,
      "mode": "0755",
      "replace_on": "boot"
    }
  ]
}
```

字段说明：

- `path`：SlyzFS 内的绝对路径，统一用 `/`。
- `sha256`：文件内容的 SHA-256，同时就是 payload 在 `store/` 与
  `/blobs/` 里的文件名。
- `size`：字节数，用于快速预检和下载上限。
- `mode`：权限位，修复后一并恢复。
- `critical`：损坏时是否阻止启动/必须修复（在索引层）。
- `replace_on`：
  - `runtime`：可以直接替换；
  - `boot`：正在被内核/驱动使用，只能登记为"下次启动前替换"。

### 5.3 签名与信任链

只对全局索引做 detached 签名，组件清单的哈希写在索引里：

```
/manifests/0.3-beta2.json        # 全局索引
/manifests/0.3-beta2.json.sig    # 对索引原始字节签名
/manifests/components/kernel_0.3-beta2_x86_64.json
```

客户端流程：

1. 读索引与 `.sig` → 内置公钥验签；
2. 按 `manifest_sha256` 校验组件清单；
3. 通过后才读取文件列表。

这样只需一次签名，新增组件不必重新设计签名流程。

## 6. 服务器布局与 HTTP 语义

```
/manifests/latest.json          （可选，指向当前发布；也可让客户端固定版本）
/manifests/0.3-beta2.json
/manifests/0.3-beta2.json.sig
/manifests/components/*.json
/blobs/9f/2c/9f2c8a...（按哈希前 4 位分两级目录）
```

- blob 路径就是内容哈希，因此：
  - 可设置 `Cache-Control: immutable`，CDN/客户端可永久缓存；
  - `ETag` 直接用哈希；
  - 相同文件跨版本只存一份。
- 建议开启 `Accept-Ranges: bytes`，为大文件断点续传留余地。
- 清单体积很小（几千个文件约几百 KB），可整包下载。
- 不需要数据库；nginx 静态目录 + 发布脚本即可。

## 7. 客户端命令

```
sfc verify                     # 只扫描并报告，不改文件
sfc verify --json              # 机器可读输出
sfc repair                     # 在线修复（需 root）
sfc repair --dry-run           # 只显示将要下载/替换什么
sfc repair --offline <mount>   # 从安装介质修复
sfc status                     # 显示当前 release、seq、待重启替换项
sfc list                       # 列出组件、版本与文件数
sfc cleanup [--keep=2]         # 清理旧版本 payload，默认保留当前 + 上一版
```

退出码建议：

- 0：全部正常 / 修复成功
- 1：发现差异（verify）
- 2：参数或权限错误
- 3：网络/服务器错误
- 4：验签失败（拒绝修复）
- 5：修复后仍有文件不一致

## 8. 修复流程

### 8.1 verify

1. 读取 SlyzSxS 的 `/system/slyzsxs/index.json`（其次随安装介质）。
2. 验签索引；按 `manifest_sha256` 校验用到的组件清单。
3. 逐组件、逐文件：
   - `slyzfs_stat` 检查存在性与大小；
   - 流式计算 SHA-256（分块读，不整文件入内存）；
   - 记录 `missing / size_mismatch / hash_mismatch / ok`。
4. 输出报告，按组件分组；`critical` 组件置顶。
5. 附加检查（可选）：硬链接是否仍指向 `store/<sha256>`；不匹配时
   标记为 `link_broken`，修复时重建链接。

### 8.2 repair

1. 执行 verify，得到差异列表。
2. 从服务器拉取 `latest.json`（或用户指定的 release），验签索引；
   若本地 SlyzSxS 已有该版本，直接用本地组件清单。
3. 对每个差异文件：
   - 先查 SlyzSxS 的 `/system/slyzsxs/store/<sha256>`；
   - 未命中再下载到 SlyzSxS（先写 `.part`，完成后校验哈希再改名）。
4. **两阶段提交**：
   - 阶段一：所有 blob 下载并校验通过；
   - 阶段二：逐个替换。
5. 替换单个文件：

```
写 <path>.sfcnew（0644 临时文件）
   → 校验 SHA-256
   → 保留 <path>.sfcbak（可选，受空间限制）
   → slyzfs_rename(<path>.sfcnew, <path>)
   → 恢复 mode
   → blk_flush()（若文件系统支持）
```

6. `replace_on = boot` 的文件不能热替换：
   - 写入 `/system/slyzsxs/pending.json`；
   - 由启动早期（挂载完成后、启动服务前）执行替换；
   - 替换失败则回退到 `.sfcbak` 并记录日志。

### 8.3 断网与失败处理

- `verify` 完全不依赖网络。
- `repair` 下载失败：单文件重试 3 次（指数退避），整体超时 10s/文件。
- 任一 blob 校验失败：删除 `.part`，不替换任何文件，报告该哈希。
- 阶段一失败：系统保持原状。
- 阶段二中途失败：已替换文件保留（它们已经过校验），未替换文件继续；
  下次 `sfc repair` 会重新检测并补齐。
- 磁盘空间不足：修复前预估总下载大小并检查剩余空间。

## 9. 离线修复

安装介质（U 盘/ISO）内放置：

```
/sfc/index.json
/sfc/index.json.sig
/sfc/components/*.json
/sfc/blobs/<sha256>
```

`sfc repair --offline <挂载点>` 用介质内清单与 blob，流程与在线一致，只是
数据源换成介质路径。建议介质内只带 critical 组件，控制体积。

## 10. 与现有代码的衔接

| 能力 | 现有实现 | 需要做的事 |
|---|---|---|
| SHA-256 | `src/kernel/sha256.c`（流式） | 直接复用 |
| 签名验证 | `crypto.h` 的 RSA-PKCS1 / RSA-PSS / ECDSA P-256/P-384 | 直接复用，选定一种签名算法 |
| HTTP(S) | `net_http_get(_ex)` 只读入内存缓冲 | 新增流式下载到文件或 Range 分块下载 |
| 文件读写 | `slyzfs_open/read/write/stat/rename/remove` | 直接复用；确认 rename 的原子性 |
| 组件存储 | 目前只有整盘镜像 | 新建 SlyzSxS：组件清单 + `store/` payload；先探测硬链接支持，不支持则复制 |
| 配置 | `system_cfg` + `etc/system.cfg` | 增加 `sfc.server`、`sfc.release` 等键 |
| Shell 命令 | `shell.c` 的 builtin/dispatch | 注册 `sfc` 子命令 |
| 启动流程 | `shell_main` / GUI 启动 | 增加 pending 替换的早期执行点 |

网络接口注意：`net_http_get` 的 `cap` 限制决定了它不能用于几 MB 的 blob。
建议新增：

```c
int net_http_get_to_file(const char *url, const char *path,
                         uint32_t max_bytes, uint8_t hash_out[32]);
```

内部按块读取、边写盘边算哈希，避免整文件驻留内存。

## 11. 构建与发布流程

### 构建

`build.ps1` 在生成镜像后追加一步：

1. 读取组件定义（建议放在 `src/sfc/components.txt`）：
   `组件名 版本 文件列表`，例如 `kernel 0.3-beta2 system/kernel.elf`；
2. 对每个文件计算 SHA-256（Windows 侧用 `Get-FileHash` 或工具链）；
3. 生成每个组件清单 `build/sfc/components/<name>_<version>_<arch>.json`；
4. 生成全局索引 `build/sfc/index.json`，写入各组件清单的
   `manifest_sha256`；
5. 对索引签名，得到 `build/sfc/index.json.sig`；
6. 把所有 payload 写入镜像 `/system/slyzsxs/store/<sha256>`，
   索引与组件清单写入 `/system/slyzsxs/`；
7. 建立系统路径 → payload 的硬链接；不支持硬链接时复制，并在
   `protected.json` 里记录 `link=false`。

> 说明：清单里的哈希必须针对**最终写入镜像的字节**计算，避免构建后
> 再被 strip/压缩导致不一致。组件划分建议从粗到细：`kernel`、`drivers`、
> `fs`、`net`、`gui`、`shell`、`apps`。

### 签名与上传（发布机，手动）

1. 用离线私钥对 `index.json` 签名，生成 `.sig`；
2. 运行发布脚本：
   - 对索引与所有组件清单里的每个 `sha256`，若服务器 `/blobs` 不存在
     则上传；
   - 上传 `index.json`、`.sig` 与 `components/*.json`；
   - 更新 `latest.json`。
3. 私钥永不进仓库、不上服务器。

## 12. 容量估算

设系统文件 N 个、平均大小 S：

- 服务器单版本 ≈ N × S（压缩后约 30%~50%）；
- 多版本增量只新增变化文件，未变化的 payload 共享；
- 示例：2000 个文件 × 平均 100KB = 200MB 原始，压缩后约 60~100MB；
- 实际 SaylterOS 系统文件更少，预计低于 100MB；
- 本地 SlyzSxS 若支持硬链接，系统路径不额外占空间；否则约为
  系统文件体积的两倍（当前 + 上一版）。

清理策略：`sfc cleanup` 默认保留当前版本与上一版本，删除其余 payload；
构建机与服务器可保留更多版本。客户端缓存上限建议可配置（默认 256MB）。

## 13. 安全清单

- [ ] 清单必须验签，且验签失败时拒绝任何替换。
- [ ] blob 必须校验 SHA-256，且与清单一致。
- [ ] 公钥编译进内核，或放在受保护路径并参与自身校验。
- [ ] `release_seq` 单调递增，默认拒绝降级（root 可显式覆盖）。
- [ ] 修复过程要求 root 权限。
- [ ] 记录审计日志：时间、文件、旧/新哈希、结果。
- [ ] 修复临时文件使用不可预测名称，完成后清理。
- [ ] 服务器只提供只读静态内容，禁止目录列表。

## 14. 实施阶段

### P0：组件化与本地校验（无网络）

- 组件划分与索引/组件清单生成（构建期）；
- SlyzFS 硬链接能力探测（不支持则走复制模式）；
- `sfc verify` 扫描与报告、`sfc list`；
- 单元测试：篡改/删除/正常、硬链接断裂。

### P1：在线修复

- `net_http_get_to_file` 流式下载；
- blob 缓存与两阶段替换；
- `sfc repair`、`sfc status`；
- pending 队列 + 启动早期替换。

### P2：离线与优化

- `sfc repair --offline`；
- 断点续传（Range）；
- 差分补丁（xdelta/bsdiff，可选）；
- `sfc cleanup` 与本地缓存 LRU。

## 15. 测试计划

| 用例 | 预期 |
|---|---|
| 修改一个字节 | verify 报 hash_mismatch；repair 后恢复 |
| 删除系统文件 | verify 报 missing；repair 后恢复 |
| 清单签名被改 | verify/repair 拒绝，退出码 4 |
| blob 内容错误 | 拒绝替换，退出码 4/5 |
| 断网执行 repair | 明确报错，系统不变 |
| 修复内核（boot 项） | 登记 pending，重启后生效 |
| 替换过程中断电 | 重启后 verify 仍能发现并补齐 |
| 磁盘不足 | 下载前拒绝，给出所需空间 |
| 服务器返回 404 | 单文件重试后报告缺失 |
| 旧版本清单 | 默认拒绝降级 |
| 组件清单哈希不符 | 拒绝该组件，退出码 4 |
| 硬链接被断开 | verify 报 link_broken；repair 重建链接 |
| `sfc cleanup` | 只保留当前与上一版 payload |

## 16. 未决问题

1. **组件划分粒度**：按模块（kernel/drivers/fs/net/gui/shell）还是
   每个程序一个组件？建议先按模块，后续可细化。
2. **硬链接支持**：SlyzFS 是否支持硬链接与链接计数？不支持时是否值得
   实现（节省约一倍空间），还是先用复制模式。
3. **签名算法**：ECDSA P-256（体积小）还是 RSA-PKCS1（实现简单）？
   现有代码两者都有，建议 P-256。
4. **清单存放位置**：SlyzSxS 的 `/system/slyzsxs/index.json` 是否受
   保护文件机制（`slyzfs_set_protected`）保护？
5. **与注册表重定向的关系**：`system.cfg` 是否纳入组件清单？
   建议纳入，但标记为 `replace_on = runtime`。
6. **发布服务器**：自建 HTTPS + 备用镜像；是否需要国内 CDN？
7. **多架构**：当前 x86_64 单架构，组件身份里的 `arch` 先固定。
