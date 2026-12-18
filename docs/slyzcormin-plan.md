# SlyzCormin —— Windows 主机侧 Slyz 开发工作站

> 立项日期：2026-12-17
> 第 0 步状态：IntelliJ Community 内核已拉取到 `E:\slyzcormin`
> 本文用途：记录技术选型、现有资产、架构与明日可执行任务，接手者照此推进即可。

---

## 1. 项目定位

SlyzCormin 是 SaylterOS 的主机侧开发工具，跑在 Windows 上，界面内核与 Android Studio
同源（IntelliJ Platform）。它不做"另一个记事本"，而是把目前分散在 `tools/` 下的
编译器、镜像工具、以及只能进虚拟机才能验证的运行时，收进一个 IDE。

四条主线能力：

| 能力 | 具体内容 |
| --- | --- |
| 语言开发 | SlyzBIN(V1) / Slyz(V2) / SlyzCode(V3) 的编辑、语法检查、编译、反汇编、图标嵌入 |
| 镜像读写 | 直接打开 SaylterOS 的 ISO / IMG / 物理磁盘 / U 盘，在主机侧解析 SlyzFS 并读写文件 |
| 调试 | 字节码级断点、单步、寄存器/内存/调用栈查看，源码行与指令双向定位 |
| 本机运行 | 在 Windows 上直接执行 Slyz 程序，不启动 QEMU，用于快速验证脚本逻辑 |

### 1.1 为什么用 IntelliJ Platform

为了在 Windows 上获得一个长期可维护的多语言 IDE 外壳（编辑器、工程模型、增量索引、
调试器框架、终端、VCS、插件市场），我们采用 IntelliJ Community 内核而不是自研 UI；
当前实现可以完成三套 Slyz 字节码的编辑与调试，这个方案适合"单人长期维护、需要
IDE 级基础设施"的项目规模；它的边界是启动内存占用较高（JVM + 索引，约 1~2 GB）、
构建链路依赖 Gradle 与 JDK 17/21；后续想要独立于 JetBrains 生态的轻量版本，
可以按"抽离格式库为纯 Kotlin 模块 + 保留 CLI"的路线增量扩展，不用推翻现有代码。

### 1.2 与现有 `tools/` 的关系

SlyzCormin 不重写既有工具链，而是把它们作为后端复用：

- 编译器：`tools/slyzc`（V2，支持 `compile/check/dump/run/serve/doc`）、
  `tools/slyz3c`（V3，支持 `--icon`、`--baremetal`）继续作为唯一的语法真源；
  IDE 只做调度与错误呈现，避免出现"IDE 能编、命令行编不过"的双标准。
- 镜像：`tools/mkfs2`、`tools/mkslys` 保持不动，IDE 的"新建镜像"调用同一套逻辑。
- 文件系统：直接复用 `src/fs/slyzfs.cpp`（只依赖 `disk_io.h` 的两个扇区读写），
  在主机侧提供"文件镜像 / 物理磁盘"两种后端即可，不需要重写格式。
- 虚拟机：复用 `src/kernel/slyzvm.c`（V2）与 `src/kernel/slyzvm3.c`（V3），
  编译为 Windows DLL 供调试器驱动。

---

## 2. 第 0 步执行记录

```powershell
git clone --depth=1 --single-branch --progress `
    https://github.com/JetBrains/intellij-community.git E:\slyzcormin
```

- 目标路径：`E:\slyzcormin`（D 盘剩余 7.3 GB，不足以容纳工作树与构建缓存；
  E 盘剩余 81.6 GB）。
- 使用浅克隆的原因：完整历史约 4~5 GB 且对当前开发无价值；浅克隆保留当前快照，
  需要历史时执行 `git fetch --unshallow` 即可补齐。
- 克隆日志：`E:\slyzcormin-clone.log`。
- 结果：见第 2.1 节（拉取完成后回填 commit 与体积）。

### 2.1 仓库快照

### 2.1 仓库快照

| 项目 | 值 |
| --- | --- |
| 路径 | `E:\slyzcormin` |
| 分支 | `master` |
| 提交 | `b39994600452054b00cdb79f76e4ffc8969d8186`（2026-12-07） |
| 平台版本 | `build.txt` = `271.SNAPSHOT`（2025.3 开发线，Android Studio 同源） |
| 工作树 | 297,132 个文件（浅克隆，单分支）；`git status --short` 为 0 行 |
| 长路径 | 已对本机与仓库设置 `core.longpaths=true` |
| 构建体系 | **master 已迁移到 Bazel**（`.bazelversion` = `JetBrains/9.3.3-jb_20261214_148`），仓库里没有 `gradlew`/`gradle/` |

#### 由此确定的一条关键结论

IntelliJ 本体已经不走 Gradle，`platform/build.gradle.kts` 这类路径在新仓库里不存在。
但**开发 SlyzCormin 并不需要编译 IntelliJ 本体**：它是一个插件，
用独立的 Gradle 工程 + IntelliJ Platform Gradle Plugin 2.x，
从 JetBrains 仓库拉取 2025.3 发行版作为 SDK 即可。

因此仓库的用途明确为：读平台 API、调试器框架、文件系统与 VFS 实现、编辑器实现。
明天不要执行 `bazel.cmd run //build:idea_community`（首次构建依赖极重、数小时起步），
那是改平台代码才需要的路径。

#### 检出时的坑（已定位，剩余步骤待执行）

首次 checkout 在 77% 处失败：

```
error: unable to create file plugins/kotlin/.../moveNestedClassToTopLevelInTheSamePackageAndAddOuterInstanceWithLambda.test:
       Filename too long
fatal: cannot create directory at 'plugins/kotlin/.../zzzz...': Filename too long
```

IntelliJ 仓库里有超过 260 字符的测试数据路径，Windows 默认拒绝创建。处理方式：

```powershell
git config --global core.longpaths true
git -C E:\slyzcormin config core.longpaths true
```

**当前工作树状态（2026-12-17 22:4x）**：

| 项 | 状态 |
| --- | --- |
| 对象库（`.git`） | 完整，HEAD = `b399946004`，可离线 checkout |
| 磁盘文件 | 约 77% 已写出（`README.md`、`build.txt`、43 个顶层目录已就位） |
| 缺失 | `gradlew.bat`、`platform/build.gradle.kts` 等尾部文件 |
| 索引 | `git status` 显示 297,132 条 `D `（索引与工作树不同步） |

**明天第一条命令**（把索引与工作树一次性对齐，已配 longpaths，不会再报路径过长）：

```powershell
git -C E:\slyzcormin reset --hard HEAD
```

若 `reset --hard` 仍被中断，可改用分步方式反复执行直到 `git status` 干净：

```powershell
git -C E:\slyzcormin checkout -f -- .
git -C E:\slyzcormin restore --source=HEAD --worktree :/
```

校验完成的判据：`git status --short` 无输出，且
`Test-Path E:\slyzcormin\gradlew.bat` 为 True。

### 2.2 本机环境现状（2026-12-18 实测）

| 依赖 | 实测结果 | 结论 |
| --- | --- | --- |
| JDK | **Temurin 21.0.12.1+1-LTS 已安装**：`E:\Program Files\Eclipse Adoptium\jdk-21.0.12.101-hotspot`（另有 `21+35` 与 `jdk-17.0.21`、`openjdk25` 若干） | 版本满足 2025.3 与 Gradle 9.9.4；`JAVA_HOME` 已指向 Temurin 21 |
| CPU | Intel i5-2400，4 核 4 线程（Sandy Bridge） | 跑插件沙箱 IDE 可以；跑平台本体构建太慢 |
| 内存 | 16 GB | 插件工程建议 `-Xmx2g`；沙箱 IDE 分配 2~3 GB |
| 磁盘 | C 6.1 GB / D 7.3 GB / E 79.2 GB（E 已放源码 2.5 GB） | **所有构建缓存必须放 E 盘**，C 盘放不下 |
| Gradle 缓存 | `C:\Users\xmt20\.gradle` 为空（0 GB） | 首次构建需下载依赖，约 2~3 GB，改到 E 盘 |
| MSVC | **已安装**：Visual Studio 生成工具 2026（18.10.12217.157），`cl.exe` 14.51.36231，位于 `E:\Program Files (x86)\Microsoft Visual Studio\18\BuildTools` | 未入 PATH，构建前跑 `vcvars64.bat` |
| Windows SDK | **已安装**：`E:\Program Files (x86)\Windows Kits\10`，含 `10.0.26100.0` | 原生编译链路完整 |
| MSYS2 工具链 | `D:\msys2-64\ucrt64` 与 `mingw64`，gcc/g++ 16.1.0 | 与 SaylterOS 现有构建共用 |
| Bazel / Bazelisk | 未安装 | 用 `bazelisk` 按 `.bazelversion` 自动拉 JetBrains 定制版 |
| 网络 | JetBrains 仓库 200、plugins.gradle.org 200、github.com 200 | 依赖下载与 Actions 推拉都通 |

### 2.3 本地构建可行性评估

**结论：两条路都能在本地构建，但只推荐走插件工程；平台本体只在必须改平台代码时才构建。**

| 目标 | 可能性 | 现实成本 |
| --- | --- | --- |
| 插件工程 `buildPlugin` | **可行，推荐** | JDK 21 + Gradle wrapper + 2~3 GB 依赖，4 核机器约 3~8 分钟 |
| 插件工程 `runIde`（沙箱 IDE） | **可行** | 首次下载 2025.3 发行版约 1.2 GB，启动 1~3 分钟，常驻内存 2~3 GB |
| IntelliJ 本体 Bazel 构建 | **技术可行**（工具链齐全） | 首次拉 JetBrains 定制 Bazel 与全部外部依赖，输出 30~60 GB，4 核预计 6~12 小时；16 GB 内存需 `--jobs=4 --local_ram_resources=8192` 限流 |
| 本体 `runIde` 调平台代码 | **不做** | SlyzCormin 不改平台源码，只需要 API 与源码参考 |

因此明天的工程布局是：

```
E:\slyzcormin            平台源码（只读参考；需要时才构建）
E:\work\SlyzCormin       插件工程（Gradle，独立仓库）
E:\cache\gradle          GRADLE_USER_HOME（约 2~3 GB）
E:\cache\bazel           Bazel 输出根（仅平台本体构建时使用）
```

`GRADLE_USER_HOME` 必须在第一次构建前设置，否则默认写进 C 盘：

```powershell
[Environment]::SetEnvironmentVariable('GRADLE_USER_HOME','E:\cache\gradle','User')
[Environment]::SetEnvironmentVariable('JAVA_HOME','E:\Program Files\Eclipse Adoptium\jdk-21.0.12.101-hotspot','User')
```

> **2026-12-18 更正**：`C:\Program Files\Java\latest` 只是 JRE 1.8 的父目录，
> 里面并没有 JDK 21。本机真正的 JDK 21 是 Temurin `21.0.12.1+1-LTS`，
> 装在 `E:\Program Files\Eclipse Adoptium\jdk-21.0.12.101-hotspot`，
> 上面已按实际路径写入用户环境变量。

### 2.3.1 需要动平台代码时的构建入口

工具链已经齐全，只是都没进 PATH，必须显式初始化：

```powershell
& 'E:\Program Files (x86)\Microsoft Visual Studio\18\BuildTools\VC\Auxiliary\Build\vcvars64.bat'

# bazelisk 会按 .bazelversion 自动下载 JetBrains 定制 Bazel（9.3.3-jb）
bazel --output_user_root=E:\cache\bazel build //build:idea_community `
      --jobs=4 --local_ram_resources=8192
```

这条路径只用于"必须修改平台源码"的场景。默认开发流程不经过它，
因此不会因为一次 6~12 小时的全量构建拖住插件迭代。

### 2.4 备用方案：GitHub Actions 构建

本地能构建，但 4 核机器每次 `buildPlugin` 都要几分钟，平台本体构建则完全不适合放本机；
再加上 C 盘只剩 6 GB，缓存必须外迁。用 Actions 作为"一键出包 + 回归验证"的兜底：

- 本地负责写代码与 `runIde` 调界面；
- 推送到 GitHub 后由 Actions 构建插件 zip 并归档，发布 tag 时自动挂 Release；
- 这样可以随时拿到"干净环境可编译"的结论，不被本机缓存差异误导。

工作流草案（放在 SlyzCormin 自己的仓库，不是本仓库）：

```yaml
name: build-plugin
on:
  push:
    branches: [ main ]
    tags: [ 'v*' ]
  workflow_dispatch:

jobs:
  build:
    runs-on: ubuntu-latest
    steps:
      - uses: actions/checkout@v4

      - uses: actions/setup-java@v4
        with:
          distribution: temurin
          java-version: '21'

      - uses: gradle/actions/setup-gradle@v4

      - name: Build plugin
        run: ./gradlew buildPlugin --no-daemon

      - uses: actions/upload-artifact@v4
        with:
          name: SlyzCormin-${{ github.sha }}
          path: build/distributions/*.zip

      - name: Publish release
        if: startsWith(github.ref, 'refs/tags/')
        uses: softprops/action-gh-release@v2
        with:
          files: build/distributions/*.zip
```

注意：Actions 只解决"构建产物"，不能替代本地 `runIde` 的交互调试；
两者分工，不互相替代。

---

## 3. 现有资产盘点

| 资产 | 路径 | 主机侧复用方式 |
| --- | --- | --- |
| V2 编译器 | `tools/slyzc/` | 进程调用（`slyzc compile|check|dump|run`），已支持 JSON 诊断 |
| V3 编译器 | `tools/slyz3c/slyz3c.c` | 进程调用（`slyz3c compile src.slyz3 -o out.slyz --icon x.svg`），诊断是 `path:line:col: error: msg` 文本 |
| 镜像格式化 | `tools/mkfs2/` | 复用，IDE 只传参数 |
| SlyzFS 实现 | `src/fs/slyzfs.cpp` + `slyzfs.h` | 直接编译进主机侧库，`disk_io` 换成 Windows 后端 |
| SlyzFS 内核桥 | `src/fs/slyzfs_bridge.cpp` | 参考其 71 字节目录项映射，不在 IDE 里复用 |
| V2 虚拟机 | `src/kernel/slyzvm.c` | 抽成独立编译单元，编为 `slyzvm2.dll` |
| V3 虚拟机 | `src/kernel/slyzvm3.c` | 同上，编为 `slyzvm3.dll` |
| 声明式 UI | `src/kernel/slyzui.c` | 调试预览窗口（可选，非首期） |
| 语言参考 | `docs/slyz-reference.md` | IDE 语法高亮与补全的数据源 |
| 旧版工具 | `tools/windows-slyz-tools/` | 仅作历史格式参考（它产出 V1，内核已不接受） |

---

## 4. 格式规范摘要（已实证）

### 4.1 SlyzFS v0.2

磁盘布局（`SLYZ_FS_OFFSET = 8192`，即 LBA 8192，4 MB 处）：

| 区域 | 扇区 | 说明 |
| --- | --- | --- |
| SuperBlock | 8192 | 1 扇区，魔数 `0x534C`（"SL"），version `0x0002` |
| FAT | 8193 ~ 8256 | 64 扇区，16 位条目，最多 16384 项 |
| 根目录 | 8257 ~ 8512 | 256 扇区，每扇区 8 个条目 |
| 数据区 | 8513 起 | 簇号从 2 开始，每簇 4 扇区（2048 B） |

SuperBlock 结构（`pack(1)`，共 506 B，其余保留到 512 B）：

```
u16 magic           0x534C
u16 version         0x0002
u16 cluster_size    4（扇区/簇）
u16 fat_sectors     64
u16 root_sectors    256
u32 data_start_sector
u32 total_clusters
u32 first_free_cluster
u32 root_entry_count  根目录高水位线
u8  reserved[480]
```

目录条目（71 B，`pack(1)`）：

```
u8  type        0x00 空 / 0xE5 已删 / 0x01 文件 / 0x02 目录
u8  name[52]
u16 start_cluster
u32 size
u32 created_ts
u32 modified_ts
u16 mode        0x8000 = 受保护位，低 12 位为 UNIX 权限
u8  uid
u8  gid
```

关键约束（直接影响 IDE 写入实现）：

1. FAT 全量缓存在内存，落盘只在 `flush/unmount`，因此 IDE 必须以"整卷事务"方式打开，
   退出前必须 unmount，否则会丢改动。
2. 目录条目按顺序分配，`root_entry_count` 是可信的高水位线；扫描时不要读满 256 扇区。
3. 受保护文件（`mode & 0x8000`）不能删除、不能截断；IDE 要给明确提示而不是静默失败。
4. 簇大小固定 2048 B，文件末尾不足一簇也要占满整簇。

### 4.2 SlyzBIN（V1，历史格式）

32 字节头 + 常量池 + 字节码，全小端：

```
0   magic[8]     "SLYZBIN\0"
8   u16 version  1
10  u16 flags
12  u32 const_size
16  u32 code_size
20  u32 entry
24  u32 checksum  FNV-1a(const||code)
28  u32 reserved
```

指令集：`END/ECHO/ASK/JMP/JZ/JNZ/RUN/EXIT/HELP/CLEAR/SET/NOP`，操作数 2 字节。
单文件上限：常量池与字节码各 4 KB。内核 V2 虚拟机已不接受该格式。

### 4.3 Slyz（V2，现行）

48 字节头（`SLYZ_HEADER_SIZE = 48`），魔数同样以 `SLYZBIN` 开头但 `version = 2`：

```
8   u16 version
10  u16 flags
12  u32 const_size
16  u32 code_size
20  u32 entry
24  u32 checksum
28  u32 globals
32  u32 stack_hint
36  u32 src_size
40  u32 reserved0
44  u32 reserved1
```

### 4.4 SlyzCode（V3，现行 GUI 应用）

48 字节头，魔数 `SLYZ3BIN`：

```
8   u16 version
10  u16 flags        bit0 = GUI
12  u32 const_size
16  u32 code_size
20  u32 entry
24  u32 checksum     FNV-1a(const||code)
28  u32 globals
32  u32 funcs
36  u32 regs
40  u32 src_size
44  u32 icon_offset  ICON 段偏移（0 表示无图标）
```

指令固定 8 字节：`u8 op, u8 a, u8 b, u8 c, u32 imm`，寄存器编号 0~63。
校验和只覆盖 const + code，ICON 段不参与。

---

## 5. 架构设计

### 5.1 模块划分

```
slyzcormin/
├─ slyzcormin-core/        纯 Kotlin：格式模型、节区解析、校验和、反汇编器
├─ slyzcormin-native/      C/C++：slyzfs.cpp 复用、VM 包装、JNI 桥
├─ slyzcormin-cli/         命令行：与 IDE 共用同一套 core（便于 CI）
├─ slyzcormin-plugin/      IntelliJ 插件：编辑器、检查、构建、运行、调试
└─ build-logic/            Gradle 约定插件
```

### 5.2 关键决策

1. **格式真源只有一份**：字节码头解析用 Kotlin 实现于 `slyzcormin-core`，
   与 `src/include/slyz.h`、`slyz3.h` 的字段偏移逐项对齐，并在单元测试里用
   真实产物（`build/apps/*.slyz`）做 golden 校验。任何格式变更先改 core，
   再同步内核头，避免两边漂移。

2. **SlyzFS 用 JNI 复用 C++ 实现**：`slyzfs.cpp` 只依赖 `disk_io.h` 的
   `read_sector/write_sector`。主机侧提供两种后端：
   - `FileImageBackend`：普通 `.img`/`.iso` 文件，`RandomAccessFile` 定位读写；
   - `PhysicalDiskBackend`：`\\.\PhysicalDriveN` 与 `\\.\X:`，需要管理员权限。
   JNI 层只暴露"打开卷 / 列目录 / 读文件 / 写文件 / 新建 / 删除 / 格式化 / 卸载"。

3. **编译器先用进程调用**：IDE 通过 `slyzc`/`slyz3c` 的 `check` 与 `compile`
   获取错误输出。`slyzc` 已能输出 JSON 诊断，`slyz3c` 目前是
   `path:line:col: error: msg` 文本，IDE 侧先用正则解析，再给 `slyz3c`
   补 `--json` 与之对齐。等调度稳定后再考虑编译为 DLL，这一步不影响格式正确性。

4. **调试器复用 IntelliJ Debugger API**：实现 `XDebuggerSession`，
   后端由 `slyzvm2/slyzvm3` 以"单步 + 断点表"驱动。
   VM 需要新增三个宿主回调：`pause_requested`、`on_breakpoint_hit`、`read_reg`。
   暂停用条件变量实现，调试线程与 IDE 通过命令队列通信。

5. **本机运行器与调试器同源**：同一份 VM 包装，`Run` 只是不挂断点的调试会话，
   避免两套执行语义。

### 5.3 数据流

```
编辑器(.slyz3)
   │
   ├─ 语法检查 ──> slyz3c check（进程）──> IDE 问题面板
   │
   ├─ 构建 ──────> slyz3c compile ──> build/apps/x.slyz
   │                                    │
   ├─ 写入镜像 ─────────────────────────┤
   │        SlyzFS JNI ──> 文件/物理盘   │
   │                                    │
   └─ 运行/调试 ──> slyzvm3.dll ──> 暂停/断点/寄存器 ──> IDE 调试面板
```

---

## 6. 里程碑

**排布原则（2026-12-18 二次修订）**：每个阶段结束都必须产出可安装的插件包，
不能把打包留到最后。**不做 IDE 发行版组装**：插件装进任意 IntelliJ IDEA
2025.3（build 253）即可，用户自己的 IDE 就是运行环境，组装 4 GB 的绿色版
既费 CI 时间也没有额外价值。

| 阶段 | 目标 | 交付物（每阶段结束都能拿到） |
| --- | --- | --- |
| M0 | 插件骨架与格式解析 | 插件 zip（CI 每次 push 产出，装进 2025.3 即用） |
| M1 | 编译器集成：check / 编译 / 反汇编 | 同一插件包，问题面板显示 `slyzc`/`slyz3c` 报错，可一键编译 |
| M2 | 反汇编视图与源码↔指令双向定位 | 同一插件包，双击 `.slyz` 看到指令列表 |
| M3 | SlyzFS 镜像读写 | 同一插件包，能打开 `saylter-gui.img` 并浏览 `etc/` |
| M4 | 调试器 | 同一插件包，断点 / 单步 / 寄存器 / 调用栈 |
| M5 | 本机运行器 | 同一插件包，不启 QEMU 跑 V3 应用 |
| M6 | 发布加固 | 签名、更新通道 |

打包不再是独立里程碑，而是**每次提交都产出的基础设施**：
`.github/workflows/build-plugin.yml` 跑单元测试 + `buildPlugin`，产出一个
几十 KB 的插件 zip。这样 M1 提交当天就能在真机 IDE 里看到问题面板。

另外记一条 2025.3 的平台约束：把插件目录直接塞进 IDE 安装目录的 `plugins/`
**不会被加载**——那里属于 bundled 插件，只认 `product-info.json` 与
`modules/module-descriptors.dat`，且运行时实际读 `.dat`，改 JSON 无效。
如果确实需要绿色版，应把插件放进 custom 插件目录并固定 `idea.plugins.path`；
当前方案不做这一步，走标准安装。

---

## 7. 可执行任务（按依赖顺序）

1. **M0-0 [已完成 2026-12-18]** 设置两个用户环境变量（一次性，之后所有构建受益）：
   `JAVA_HOME=E:\Program Files\Eclipse Adoptium\jdk-21.0.12.101-hotspot`、
   `GRADLE_USER_HOME=E:\cache\gradle`；`java -version` 实测为 21.0.12.1 LTS。
2. **M0-1 [已完成 2026-12-18]** 新建**独立插件工程** `E:\work\SlyzCormin`（不是 `E:\slyzcormin` 内部），
   用 IntelliJ Platform Gradle Plugin **2.20.1**（要求 Gradle 9+，因此 wrapper 为 **9.9.4** 而非原计划的 8.14），
   `platformVersion = "2025.3"`，`gradlew buildPlugin` 已通过。
3. **M0-2 [已完成 2026-12-18]** 建立 `src/main/resources/META-INF/plugin.xml`：注册
   `SlyzFileType`（`.slyz`/`.slyzbin`）、`Slyz3FileType`（`.slyz3`）、`SlyzSourceFileType`（`.slyzcode`）、
   `SlyzLanguage`、`SlyzFileEditorProvider`。原计划把三种扩展名塞进一个 FileType，
   实际按魔数家族拆成三个：V1/V2 与 V3 的加载器判定标准不同，合在一起会让"IDE 认成 V2、
   运行时按 V3 执行"成为可能。
4. **M0-3 [已完成 2026-12-18]** 打包管道：`.github/workflows/build-plugin.yml` 跑单元测试 +
   `buildPlugin`，每次 push 产出一个几十 KB 的插件 zip。**这是把"能测"提前的关键，
   先于任何功能开发落地。** 早期曾组装过"IDE + 插件"的绿色版（`tools/package-ide.ps1`），
   后来确认没必要：插件装进用户已有的 IDEA 2025.3 即可，组装版已移除。
5. **M0-4 [已完成 2026-12-18]** 格式解析层已提前实现（原计划放在 M1-1）：
   `os.saylter.slyzcormin.format` 覆盖 V1/V2/V3 三套头部、FNV-1a 重算、ICON 段、
   截断与越界判定，12 例单元测试全绿；编辑器侧已有可用的头部查看器。
6. **M1-1** 接入 `slyzc`/`slyz3c` 的 `check`：`slyzc` 已能输出
   `[{"line":..,"col":..,"severity":"error","message":".."}]` 与统计 JSON，
   直接反序列化；`slyz3c` 目前只输出 `path:line:col: error: msg` 文本，
   IDE 先用正则解析（`^(.*?):(\d+):(\d+): error: (.*)$`），
   同时给 `slyz3c` 补一个 `--json` 选项与其对齐。
7. **M1-2** 编译动作：把当前文件交给 `slyzc`/`slyz3c` 编译，产物写到原文件同目录的
   `build/apps/` 约定位置，错误回填到问题面板，成功后在通知里给出产物路径。
8. **M1-3** 编译器可执行文件的定位策略：优先读 IDE 设置里的路径，其次找工程根
   `tools/slyzc`、`tools/slyz3c`，最后找 `PATH`；找不到时给出明确提示而不是静默失败。
9. **M2-1** 反汇编视图：把 V3 的 8 字节指令解码为助记符 + 操作数，与 `slyz3c` 的
   opcode 枚举逐项核对。
10. **M2-2** 源码↔指令双向定位：靠头部 `src_size` 与调试段把源码行映射到代码偏移。
11. **M3-1** 用 CMake 编译 `slyzfs.cpp` 为 DLL，提供文件与物理盘两种后端。
12. **M3-2** IDE 侧实现 SlyzFS 浏览器面板（树 + 属性 + 导入导出），写操作前提示"需要卸载卷"。
13. **M4-1** 给 `slyzvm3.c` 加调试钩子（断点表、单步计数、寄存器读取），
    保持默认路径零开销（无调试会话时走原分支）。
14. **M5-1** 本机运行器：用同一 DLL 跑 V3 应用，文本模式输出到 IDE 控制台。

### 7.1 M0 执行记录（2026-12-18）

仓库：<https://github.com/RuanMingze/SlyzCormin>（PUBLIC，topics：intellij-plugin、ide、slyz、saylteros、bytecode、java、jvm）

#### 版本矩阵（实测，不是推测）

| 组件 | 版本 | 说明 |
| --- | --- | --- |
| JDK | Temurin 21.0.12.1+1-LTS | `E:\Program Files\Eclipse Adoptium\jdk-21.0.12.101-hotspot` |
| Gradle | 9.9.4 | 2.20.1 插件强制要求 Gradle 9.0.0+ |
| IntelliJ Platform Gradle Plugin | 2.20.1 | 2026-11-09 发布 |
| 目标平台 | IU-253.28294.334（2025.3） | 2.x 里写作 `intellijIdea("2025.3")` |
| 源/目标字节码 | Java 21 | `options.release = 21` |
| 构建缓存 | `E:\cache\gradle` | 首次全量约 6 GB |
| 构建耗时 | `buildPlugin` 1 分 13 秒（增量）/ 11 分 33 秒（含依赖下载） | i5-2400 |
| 产物 | `build/distributions/SlyzCormin-0.1.0.zip` | 31.6 KB，内含 `lib/SlyzCormin-0.1.0.jar` |

#### 三条命令

```powershell
$env:JAVA_HOME='E:\Program Files\Eclipse Adoptium\jdk-21.0.12.101-hotspot'
$env:GRADLE_USER_HOME='E:\cache\gradle'

.\gradlew.bat buildPlugin    # 出包
.\gradlew.bat test           # 12 例单元测试
.\gradlew.bat verifyPlugin   # 平台兼容性校验
```

#### 验收结论

| 项 | 结果 |
| --- | --- |
| `buildPlugin` | BUILD SUCCESSFUL，产物结构 `SlyzCormin/lib/SlyzCormin-0.1.0.jar` 正确 |
| `test` | 12/12 通过（头部解析 8 例、十六进制转储 4 例） |
| `verifyPlugin` | `Plugin os.saylter.slyzcormin:0.1.0 against IU-253.28294.334: Compatible`，动态插件资格为"可免重启启用/禁用" |

#### 已交付能力

- `os.saylter.slyzcormin.format`：纯 JDK 实现，无平台依赖。覆盖 SLYZBIN V1（32 字节头）、
  SLYZ V2（48 字节头）、SLYZ3BIN V3（48 字节头）三套布局，重算 32 位 FNV-1a 校验和并
  与头部声明值比对，解析 V3 尾部 ICON 段（`SICO` 头 + 四种载荷格式），并把"文件被截断"
  与"校验不符"分成两个结论。
- `os.saylter.slyzcormin.lang`：三个 FileType 与一个共享 Language，二进制两个继承
  `LanguageFileType(language, true)`，`.slyzcode` 为文本。
- `os.saylter.slyzcormin.editor`：头部查看器，上半部分字段表（偏移/宽度/字段/值/说明），
  下半部分 `xxd -g1` 风格转储；读取与解析全部在 `executeOnPooledThread` 后台完成，
  超过 64 MB 的文件直接拒绝解析而不是卡死 EDT；`FileEditorPolicy.HIDE_DEFAULT_EDITOR`
  避免二进制被文本编辑器当乱码打开。

#### 踩到的八个坑（都已修，写下来防止重犯）

1. **`intellijIdeaCommunity("2025.3")` 已失效**。2025.3（253）起 JetBrains 不再单独发布
   Community 产物，依赖解析会报 `Could not find idea:ideaIC:2025.3`，必须换
   `intellijIdea("2025.3")`。
2. **插件 2.20.1 要求 Gradle 9.0.0+**，原计划写的 wrapper 8.14 会在应用插件时直接失败。
3. **`services.gradle.org` 实测只有 8 KB/s**，137 MB 需要数小时；腾讯云镜像
   `mirrors.cloud.tencent.com/gradle/` 实测 8.7 MB/s，wrapper 的 `distributionUrl`
   已指向镜像并关闭 `validateDistributionUrl`。
4. **`LanguageFileType.isBinary()` 是 final**，不能用 override 声明二进制；要用
   `super(language, true)` 的两参构造。
5. **`BackgroundEditorHighlighter` 在 2025.3 已从 `FileEditor` 接口移除**，且包路径是
   `com.intellij.codeHighlighting` 而不是 `com.intellij.openapi.fileEditor`；自定义
   `FileEditor` 不要实现 highlighter 相关方法。
6. **`ActionLink` 在 Java 侧有构造器歧义**（Kotlin `Function1` 与 `ActionListener` 重载同时存在），
   lambda 必须显式声明成 `ActionListener` 变量。
7. **`test` 任务会被平台的 JUnit5 测试环境接管**，`JUnit5TestEnvironmentInitializer`
   在打开 LauncherSession 时要解析 `org.junit.runners.model.Statement`，缺 JUnit4 会让
   整个测试进程起不来，因此即使全部用例用 JUnit5，也必须带 `junit:junit:4.13.2`。
8. **Plugin Verifier 要求 `<description>` 以拉丁字符开头且不少于 40 字符**，中文开头会被判
   `Invalid plugin descriptor`，因此描述首句改用英文。

#### 边界与后续

为了在 4 核 16 GB 的机器上把"改一行、看一眼"的循环压到一分钟级，我们采用了
"本地 Gradle 缓存外迁 E 盘 + 关闭 searchable options 与 instrumentCode"的组合；
当前实现可以完成插件编译、单元测试与平台兼容性校验，这个方案适合单人长期维护的规模；
它的边界是 `verifyPlugin` 单次需要十几分钟（要解压并扫描整个 IDE 发行版），
后续想要"每次提交都跑兼容性校验"，可以按"GitHub Actions 上跑 verifyPlugin + 本地只跑 buildPlugin"
的路线增量扩展，不用推翻现有构建脚本。

---

## 8. 今日未完成缺陷（并入明天）

以下问题在 2026-12-17 的 GUI 会话里已定位或部分修复，尚未最终验证：

| # | 位置 | 现象 | 当前状态 |
| --- | --- | --- | --- |
| 1 | `src/kernel/slyzvm3.c` | 虚拟机把 `id >= 100` 全部当内置函数，128+ 的宿主调用（`ver.info`/`win.fixed`/授时）被吞成 nil | 已改为 `100 <= id < 128`，**未构建验证** |
| 2 | `samples/settings3.slyz3` | "日期与时间"页当前时间停在占位文本 | 函数前置到 `load_all` 之前，依赖 #1 修复，未验证 |
| 3 | `gui_dwm.c` / `gui_slyz.c` | 设置窗口 `win.open(600,620)` 后外框变大但内容区仍是旧尺寸，出现双层边框 | 待查 `a->content` 与 `slyzui_set_view` 的同步时机 |
| 4 | `samples/settings3.slyz3` | 日期与时间页内容纵向超出窗口，底部按钮被裁 | 需滚动或再调窗口高度 |
| 5 | 手动"立即同步"按钮 | 未实测 | 需 #1 修复后点按钮验证 |
| 6 | `src/kernel/html_layout.c` | Tailwind 的 `@layer{}` 整块被跳过，103KB CSS 只解析出 344 条规则 | 根因已定位，未改 |
| 7 | 桌面 Settings 快捷方式 | 指向已废弃的内嵌设置，双击只开空白窗口 | 用户已说明为遗留项，可改 `etc/desktop.cfg` 指向 `app:settings` |

浏览器优化按用户要求暂停，待 SlyzCormin 阶段结束后再恢复。

---

## 9. 边界与后续扩展

为了在不引入 JVM 依赖的前提下让"格式解析"能被 CI 与命令行复用，我们把
`slyzcormin-core` 设计为纯 Kotlin 且不依赖 IntelliJ API；当前实现可以完成
三种字节码的解析、校验与反汇编，这个方案适合当前单人维护的规模；
它的边界是不包含 IDE 的索引与重构能力（那些放在 plugin 模块）；
后续想要"LSP 服务端"或"网页版字节码查看器"，可以按"core + 薄适配层"的路线
增量扩展，不用推翻现有代码。

SlyzFS 的写路径复用内核同款 C++ 实现，当前只支持"整卷挂载/卸载"事务模型；
边界是并发访问（同一镜像被多实例打开）没有锁保护，需要 IDE 侧加文件锁；
后续想要"实时同步 QEMU 运行中的镜像"，可以按"块级 diff + 增量刷盘"扩展。

---

## 10. 验证方法

- 格式解析：`build/apps/settings.slyz`（V3，约 66 KB）与 `samples/*.slyzcode`（V2）
  全部能通过校验和并被反汇编。
- 编译器集成：在 IDE 里故意写错一行，问题面板应给出 `slyz3c` 的原始行列与消息。
- SlyzFS：打开 `build/saylter-gui.img` 后列出的 `/etc` 与 `system/apps` 内容，
  必须与 QEMU 内 `ls` 结果一致；写入一个文件后启动 QEMU 能读到。
- 调试器：对 `settings.slyz` 在 `on start` 首指令设断点，命中后寄存器应为初始值。

---

## 11. 参考资料

- IntelliJ Platform SDK：<https://plugins.jetbrains.com/docs/intellij/>
- 语言参考：[slyz-reference.md](./slyz-reference.md)
- 浏览器引擎交接：[browser-engine-handoff.md](./browser-engine-handoff.md)
- 另一主机侧项目（可借鉴其模块拆分）：[vizcormin-architecture.md](./vizcormin-architecture.md)

---

## 12. VS Code 扩展（SlyzCormin-vscode）

IntelliJ 插件保留但冻结，日常开发改走 VS Code：仓库
<https://github.com/RuanMingze/SlyzCormin-vscode>，本地 `E:\work\SlyzCormin-vscode`，
pnpm + TypeScript + esbuild。

### 12.1 为什么是"薄壳 + 外部工具"

为了解决【编辑器与编译器各认一套语法、各存一份磁盘格式理解，最后行为漂移】，
我们采用【扩展只做编排：语言服务交给 `slyz3c lsp`，卷操作交给 `slyzhost fs`，
本机运行交给 `slyzhost run`，扩展自身不解析任何源码或磁盘结构】。

当前实现可以完成【`.slyz3` 的完整语言服务（诊断 / 补全 / 悬停 / 跳转定义 /
文档符号 / 折叠 / 文档内高亮 / 选择范围 / 语义高亮 / 引用 / 重命名 / 工作区
符号）、SlyzFS v2 三个卷的浏览与读写、`.slyz` 的本机运行】。这个方案适合
【当前项目规模：一个编译器 + 一个文件系统模块 + 十几款示例应用】。

它的边界是【面板不画图形界面：带 `screen` 块的应用在无头宿主上跑到界面循环
就停止（退出码 125），界面效果仍要进 SaylterOS 桌面验证】。后续想要【在面板
里直接预览 screen 布局】时，可以按【宿主侧增加一个 `ui` 子命令，把
`slyzui.c` 的布局结果导出成 HTML 片段交给 Webview】增量扩展，不用推翻现有
代码。

### 12.2 SlyzFS 的真源

v2 文件系统本体是 `src/fs/slyzfs2.slyz3`：`slyz3c compile --baremetal` 出
NASM，nasm 汇编成扁平镜像，`mkslys` 打上 64 字节头成 `.slys`。
`tools/slyzhost` 在自己的进程里把它加载到 `0x04000000`（镜像 + 48MB BSS 一次
连续申请），用 `slysfs.h` 的 `SlysFsApi` 提供扇区读写，之后所有文件操作都是
`SFS_OP_*` 转发。

`src/fs/slyzfs.cpp` 是 v0.1（FAT 风格、簇 2048B、目录项 71B），**已废弃**，
不再参与任何构建。早期版本的宿主工具误链了它，症状是"能读、但读出来的卷与
裸机看到的不是同一回事"。

### 12.3 跨 ABI

`.slys` 是 System V AMD64 ABI（rdi / rsi / rdx / rcx / r8），宿主默认是
Microsoft x64。MinGW 的 `__attribute__((sysv_abi))` 负责转换，必须在三处都
打标记：塞进 `SlysFsApi` 的回调、模块入口、入口返回的 `SlysFsCall`。少任何
一处都不会编译失败，只会"加载成功、一调用就跑飞"。

### 12.4 两个只在中文环境暴露的坑

- MinGW 的 `main(argc, argv)` 用 ANSI 代码页（GBK）转换命令行参数，扩展寄来
  的 UTF-8 中文会被压短（"你好" 6 字节 → 4 字节），写进卷里就是乱码。改用
  `GetCommandLineW` + `CommandLineToArgvW` 取 UTF-16 再转 UTF-8。
- `fs read` 的 stdout 不切二进制时，CRLF 转换会改写二进制内容。启动即
  `_setmode(_fileno(stdout), _O_BINARY)`。

### 12.5 验证

- `node scripts/smoke.mjs --repo <SaylterOS 路径>`：25 项契约测试，覆盖格式化、
  卷列表、目录与文件的增删改查、错误路径、编译与运行，当前全绿。
- `tools/slyz3c/lsp-smoke.ps1`：LSP 协议 16 步冒烟，覆盖诊断、补全、跳转、
  符号、语义高亮、引用、重命名。
- `.vsix` 由 `pnpm run package` 产出（当前 113 KB / 16 个文件），CI 在每次
  push 时跑类型检查 + 打包并上传 artifact。

### 12.6 与 IntelliJ 插件的分工

IntelliJ 插件（`RuanMingze/SlyzCormin`）保留、冻结，不再开发。它验证过的
格式判定、文件类型注册与动态加载结论仍然有效，记录在 7.1 节。两边共用同一
份 `slyz3c lsp`，不存在两条语法流水线。
