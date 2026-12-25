# SaylterOS

**C 写腻了？这个操作系统自带一门语言。**

从零实现的 x86_64 操作系统：内置自研语言 **Slyz3**、文件系统 **SlyzFS**、三层信任链与独立恢复环境。**在真机上跑，不只是模拟器。**

<p align="center">
  <img src="docs/images/boot-tty.png" width="340" alt="开机默认：文本界面 TTY">
  <img src="docs/images/gui-desktop.png" width="480" alt="执行 bootmode gui 后的图形桌面">
</p>

> **开机默认是文本界面（TTY），需要登录 —— 这不是没装好。**
>
> 左图是装完重启后的真实第一屏，右图是在 TTY 里执行 `bootmode gui` 后重启进入的桌面。
> 图形界面完整可用，默认进入文本模式，两种模式随时可切换。
>
> 想开机直接进桌面：登录后执行 `bootmode gui`，再 `reboot`。想改回来：`bootmode tty`。

## 它有什么不一样

- **应用不用 C 写** —— 内置 Slyz3 语言，`slyz3c` 编译成原生 ELF；桌面五件套正在迁移
- **坏了自己能救** —— 独立恢复卷 `R:`，系统盘损坏也能引导进去
- **三层信任链** —— 引导区验签内核 → 内核验驱动 → 内核验应用
- **真机验证** —— i5-2400 与 Haswell 笔记本上实测，不只跑 QEMU
- **全部自研** —— 引导链、内核、文件系统、图形桌面、网络栈，没有现成内核可借

```powershell
git clone https://github.com/<your-name>/SaylterOS.git
cd SaylterOS
.\build.ps1
```

产物在 `build/`，写盘用 `tools/mkusb.ps1`。完整依赖与步骤见下方 [快速开始](#快速开始)，第一次接触请看 [Wiki 使用手册](wiki/Home.md)。

---

## 版本形态

| 形态 | 版本号 | 定位 | 状态 |
|---|---|---|---|
| **SaylterOS-Home** | `0.3-RC-home` | 完整桌面，日常使用 | 当前主线 |
| **SaylterOS-Mini** | `0.3-RC-mini` | 嵌入式 / 交互设备，全屏单应用式 | `mini` 分支 |
| SaylterOS-Dev | — | 程序员专用（内置开发工具） | 规划中 |
| SaylterOS-Pro | `0.3-RC-pro` | 服务器 / 高级用户（WebDAV、远程控制、RAID 规划中） | `pro` 分支，可用 |
| SaylterOS-Server | — | 无桌面服务器 | 规划中 |

> ⚠️ **Mini 不是精简版日用系统**
>
> `SaylterOS-Mini` 面向嵌入式 / 触控一体机 / 取用机：所有窗口强制全屏、无标题栏，只保留 SlyzFRun / Terminal / Files 三个应用，开机免登录。**功能少是设计目标，不是还没做完。**
>
> 想要能日常使用的系统，请下载 Home 的 `saylter-installer.iso` 或 `saylter-ide.img`，不要下载 Mini 镜像。

版本口径与阶段规则见 [docs/version-policy.md](docs/version-policy.md)。

> 当前 Home 与 Mini 共用内核、SlyzFS 与大部分源码，差异通过 `SAYLTER_MINI` 构建宏与分支管理。
> 两者差异处于"中等"区间：还不足以拆成独立仓库，也不适合长期挤在同一分支。
> 后续差异继续扩大后，会迁移到独立的 Saylter 组织仓库，而不是现在强行拆分。

---

## 功能概览

| 模块 | 状态 |
|---|---|
| 自研引导链（MBR → Stage2 → 保护模式 → 长模式 → 内核） | 可用 |
| UEFI 启动（`BOOTX64.EFI`，安装 ISO 支持 BIOS + UEFI） | 可用 |
| VGA 文本模式 TTY Shell | 可用 |
| 完整图形桌面（窗口管理、任务栏、搜索、截图、文件管理器、编辑器、终端、浏览器、设置、任务管理器、计算器、媒体播放器） | 可用 |
| 用户账户、图形登录、口令哈希、文件权限与保护位 | 可用 |
| SlyzFS 文件系统（目录、文件、权限、受保护文件） | 可用 |
| SlyzFS v2（文件系统本体为 `.slys` 模块，内核只保留桥接层） | 可用 |
| ring 3 进程、独立 PML4、`int 0x80` 系统调用、用户指针校验 | 可用 |
| PE32+（x86-64）加载器、重定位、导入绑定与 peruntime shim | 可用 |
| Slyz v3 语言与虚拟机（兼容 Slyz v2 程序） | 可用 |
| musl 静态应用（`.slys` 模块，SysV/Win64 ABI thunk） | 可用 |
| JavaScript 引擎 + DOM + 事件系统（GUI 浏览器） | 可用 |
| E1000 有线网络（ARP / IPv4 / ICMP / UDP / DNS / TCP） | 可用 |
| HTTP / HTTPS 客户端（TLS + X.509，内置公共根证书） | 可用 |
| 存储：ATA PIO、AHCI、NVMe、USB 大容量设备（xHCI / EHCI） | 可用 |
| 图片解码（BMP / PNG / JPEG / SVG）与 MP3 音频 | 可用 |
| 图形安装器（USB 安装介质 → 目标盘整盘安装） | 可用 |
| SFC 系统文件修复（整镜像修复 + 版本块校验） | 可用 |
| SMP 多核启动与并行工作池 | 可用（QEMU 3 vCPU 验证） |
| 4KB 分页、按需分页、swap 文件 | 可用 |
| ACPI S5 关机与电源键识别 | 可用 |

### Mini 形态额外说明

| 能力 | 说明 |
|---|---|
| 应用集合 | 只有 `SlyzFRun`、`Terminal`、`Files` |
| 桌面 | 无任务栏、无壁纸，仅保留三个固定快捷方式 |
| 窗口 | 全部全屏、无标题栏、不可拖动/缩放/最小化 |
| 应用切换 | `Alt+Tab` 在已打开的全屏窗口间循环 |
| 应用分发 | SlyzFRun 读取 `apps/index.json`，下载 `.slyz` 后立即全屏运行 |
| 屏幕键盘 | 右侧常驻把手，点击展开 QWERTY / 符号 / 大写页，再点收回 |
| 触控 | 触摸屏驱动仍在开发；当前可用鼠标或触控板操作 |

应用服务器格式、上传流程与客户端边界见 [docs/app-server.md](docs/app-server.md)。

---

## 快速开始

### 依赖

构建脚本面向 Windows + PowerShell 5.1+，工具路径写在 [build.ps1](build.ps1) 顶部，需要按自己的环境修改：

| 工具 | 用途 |
|---|---|
| NASM | 汇编引导链 |
| x86_64-elf GCC 15.2 | 编译内核与 Slyz 运行时（MS ABI） |
| i686-elf GCC 15.2 | 编译 32 位引导辅助与文件系统模块 |
| ucrt64 gcc / g++ | 编译宿主机工具（`slyz3c`、`mkasset` 等） |
| objcopy / nm / size | ELF → 纯二进制、入口校验 |
| dd | 拼接镜像 |
| QEMU（x86_64） | 运行与自动化测试 |

> 仓库默认路径来自开发机（例如 `D:\msys2-64`、`E:\dev\x86_64-elf-tools-windows`），
> 请务必改成你自己的路径。构建脚本会校验入口地址、装载上界与工具链版本。

### 构建

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File build.ps1
```

产物：

| 文件 | 说明 |
|---|---|
| `build/saylter-ide.img` | 完整系统盘（IDE 启动） |
| `build/saylter-installer.img` | 图形安装器镜像（USB 启动，整盘安装到目标盘） |
| `build/saylter-installer.iso` | BIOS + UEFI 双启动安装 ISO |
| `build/saylter-installer-legacy.img` | 旧文本安装器（16 MB） |

Mini 分支使用独立入口：

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File build-mini.ps1
# 产物：build\saylter-mini.img
```

> 每次构建都会**重新创建** `saylter-ide.img`，其中的用户与文件会丢失。
> 需要保留数据请使用安装器安装到独立目标盘。

### 运行

| 脚本 | 用途 |
|---|---|
| `run-ide.ps1` | 直接以 IDE 硬盘启动完整系统 |
| `run-install.ps1` | 启动安装器，把系统安装到目标盘 |
| `run-installed.ps1` | 启动已安装的目标盘 |
| `run-uefi.ps1` | 以 UEFI 方式启动 |

详细参数见各脚本头部注释。

---

## 登录与账户

图形版启动后进入图形登录页；纯终端模式使用文本登录。首次启动检测不到 `etc\passwd` 时，会自动创建账户库并写入一个**无密码的 root**：

```
SaylterOS login: root
Password: (none)
```

创建用户（需要 root）：

```
root@os:~# useradd alice
root@os:~# passwd alice
```

账户存储：

- `etc\passwd`（0644）：`name:uid:gid:home`
- `etc\shadow`（0600）：`name:salt:hash`，hash 为 `SHA-256(salt + password)`

root 的 hash 为空表示无密码。普通用户读取 `\etc\shadow` 会被文件系统直接拒绝。

---

## 命令参考

| 命令 | 说明 |
|---|---|
| `help` / `min` | 帮助 / 精简命令列表 |
| `clear` / `cls` | 清屏 |
| `echo <text>` | 输出文本 |
| `dir` / `ls` | 列出当前目录 |
| `pwd` / `cd <path>` | 当前目录 / 切换目录 |
| `mkdir` / `rmdir` / `rm` | 目录与文件操作 |
| `df` | 文件系统容量 |
| `cat <file>` | 输出文件内容 |
| `nano <file>` / `edit` | 全屏编辑器 |
| `run <file>` | 执行 Slyz 镜像或文本脚本 |
| `bg <file>` | 后台任务运行 Slyz |
| `app <file.slys>` | 加载 `.slys` 模块（musl 静态应用 / 驱动） |
| `runexe <file.exe>` | 运行 PE32+ 程序 |
| `vizcormin` | 启动原生预装应用 VizCormin |
| `kill <pid>` | 终止任务 |
| `ps` | 任务列表 |
| `proc` / `procselftest` | 进程与 ring 3 自检 |
| `usertest` / `schedtest` / `smpusertest` | 用户态调度与 SMP 自检 |
| `sfc status` | 系统文件状态 |
| `sfc repair --full [url]` | 从镜像源整镜像修复（仅 root，版本必须一致） |
| `useradd` / `passwd` / `su` / `logout` | 账户操作 |
| `chmod` / `chown` | 权限与 owner |
| `ip` / `curl` / `ping` / `nslookup` | 网络诊断与 HTTP(S) 请求 |
| `date` / `version` / `uname` / `systeminfo` | 系统信息 |
| `mem` / `vm` / `swap` / `pfa` | 内存、分页与 swap |
| `smp` / `cpu` | CPU 与多核信息 |
| `acpi` / `powercfg` / `poweroff` / `reboot` | ACPI 与电源 |
| `bootmode` / `mouse` / `ime` / `gpu` | 启动模式、指针、输入法、图形信息 |
| `guibench` / `ttybench` / `textbench` / `winbench` / `dragbench` | 性能基准 |
| `exit` / `quit` | 退出 Shell |

更多命令请在系统里输入 `help`。编辑器快捷键：方向键、Home/End、PageUp/PageDown，Backspace/Delete 删除，Tab 插入 4 空格。

---

## 目录结构

```
SaylterOS/
├── build.ps1                     主构建入口（Home）
├── build-mini.ps1                Mini 构建入口（mini 分支）
├── run-ide.ps1 / run-install.ps1 / run-installed.ps1 / run-uefi.ps1
├── linker.ld                     内核链接脚本（起始 0x100000）
├── src/
│   ├── boot/                     MBR、Stage2、保护模式/长模式、UEFI
│   ├── kernel/
│   │   ├── kernel.c              kernel_main
│   │   ├── gui*.c                桌面、窗口管理、任务栏、对话框、安装器 UI
│   │   ├── shell.c / tty.c       命令分发、登录会话、字符终端
│   │   ├── process.c / vm.c      ring 3 进程、独立 PML4、分页与 swap
│   │   ├── pe.c                  PE32+ 加载器与导入绑定
│   │   ├── js_*.c                JavaScript 引擎、DOM 与浏览器宿主
│   │   ├── slyzvm.c / slyzvm3.c  Slyz v2 / v3 虚拟机
│   │   ├── slys.c                `.slys` 模块加载（musl / 驱动）
│   │   ├── net.c / tls.c / x509.c  网络栈与 HTTPS
│   │   ├── sfc.c / slyzfs_ro.c   系统文件修复与只读镜像解析
│   │   ├── install_*.c           安装写入与首次启动承接
│   │   └── ...                   音频、图片、字体、输入法、ACPI、SMP 等
│   └── fs/                       SlyzFS 实现与 v2 桥接
├── docs/                         版本规范、Slyz 参考、应用服务器规范
├── third_party/acpica/           AML 解释器
├── samples/                      Slyz / GUI 示例程序
├── tools/                        slyz3c、字体与资源生成工具
└── slyz-vscode-extension/        .slyz 语法扩展
```

---

## 架构概览

### 引导链

```
BIOS: MBR(boot.asm) → Stage2 → pm.asm（A20/页表/长模式） → entry64.asm → kernel_main
UEFI: BOOTX64.EFI → 同一内核入口
```

内核装载在 `0x100000`（64 KB 对齐），系统盘布局固定：

| LBA | 内容 |
|---|---|
| 0 | MBR |
| 1–18 | Stage2 / 保护模式 / 引导辅助 |
| 19 | `kernel.bin` |
| 8192 | SlyzFS 超级块与数据区 |

构建阶段会把版本块写到 LBA18，`sfc` 用它判断镜像是否与当前系统同版本。

### 内存与进程

- 内核堆固定在 `0x400000` 起 6 MB，first-fit + 相邻空闲块合并；
- 4 KB 页帧池、按需分页与 swap 文件；
- 每个进程独立 PML4，用户窗口映射到高半区，内核映射共享；
- GDT 增加用户段与 64 位 TSS，`int 0x80` 门 DPL=3；
- 用户态异常只杀进程，内核异常进入蓝屏；
- 系统调用参数全部做用户指针校验。

### SlyzFS

链式 FAT 文件系统，支持目录、文件、权限位、受保护文件与时间戳。系统盘在 LBA8192 格式化，`etc`、`home`、`system` 分层组织。SlyzFS v2 的文件系统本体由 `src/fs/slyzfs2.slyz3` 编译成 `.slys` 模块，在固定 LBA 加载；内核不包含 FS 实现，只提供扇区读写与 `SFS_OP_*` 桥接。

> ⚠️ 挂载失败时，正常启动路径会自动格式化目标盘（调试安全模式下会禁用）。
> 在实体机上运行前请确认目标盘没有需要保留的数据。

### 网络与 HTTPS

E1000 驱动 + 同步轮询 TCP/IP 栈，支持 ARP、IPv4、ICMP、UDP、DNS、TCP、HTTP 与 HTTPS。
HTTPS 使用内置 X.509 校验与公共根证书包（`system\certs\ca.pem`），不跟随重定向，不支持代理与认证。

### Slyz 与 JavaScript

- `.slyz` 由 `slyz3c` 编译为 SLYZ3BIN，内核虚拟机执行；同时兼容 Slyz v2；
- JavaScript 引擎包含词法/语法分析、闭包、原型链、内置对象、DOM、事件冒泡与定时器，供内置浏览器使用；
- `.slys` 模块可承载 musl 静态应用或驱动（音频驱动即运行在模块中）。

### Mini 构建

`-DSAYLTER_MINI=1` 控制以下差异：

- 免登录，直接进入全屏桌面；
- 无任务栏、无壁纸，只保留三个固定快捷方式；
- 窗口全屏、无标题栏、无阴影，禁止拖动/缩放/最小化；
- 关闭动画，降低整屏合成开销；
- 默认打开 SlyzFRun，应用清单地址可在界面中修改；
- 右侧屏幕键盘把手常驻，键位通过统一键盘路径注入。

---

## 已知限制

- 当前主要在 QEMU 验证，尚未完成全量实机回归；实机运行请自担数据风险。
- SlyzFS 在挂载失败且非调试安全模式下会自动格式化目标盘。
- SMP 仅在 3 vCPU 的 QEMU 环境验证；跨核 TLB shootdown 尚未实现。
- 网络为同步轮询实现，静态 IP，无 DHCP、无代理。
- PE 只支持 PE32+ x86-64，导入函数由 peruntime shim 提供，不是完整 Win32。
- 口令哈希为单轮 SHA-256，无 PBKDF2/Argon2；无 `sudo`、用户组与 setuid。
- Mini 的应用下载单文件上限 256 KB，不支持断点续传、HTTP 重定向与服务器鉴权。
- Mini 的 USB 触摸屏驱动尚未完成；屏幕键盘可用鼠标/触控板操作。
- 每次运行 `build.ps1` 都会重建 `saylter-ide.img`，其中的用户与文件会被清空。

---

## 版本历史

| 版本 | 主要内容 |
|---|---|
| v0.3 RC | ring 3 进程隔离与系统调用、PE32+ 运行器与 peruntime shim、JavaScript 引擎与 DOM 浏览器、图形安装器与整盘安装、SFC 整镜像修复与版本块、SlyzFS v2、HTTPS/TLS；Mini 分支加入 SlyzFRun、屏幕键盘与全屏形态 |
| v0.3 Beta2 | GUI 优化、SlyzFS v2、Slyz v3 编程语言、丰富系统软件与 UI 交互、UEFI 与 IFS 驱动 |
| v0.3 Beta1 | 完整 GUI、SMP 多核并行工作池、4KB 分页与 swap、E1000 网络栈、ACPI 电源管理、致命缺页接入蓝屏 |
| v0.0.3-Alpha3 | SlyzFS 接入 Shell、用户账户与权限、nano 编辑器、ACPI S5 与电源键、动态提示符与安全区 |
| v0.0.3-Alpha2 | VBE 图形界面、字体渲染、鼠标支持 |
| v0.0.3-Alpha1 | 保护模式、中断、C 内核与基础 Shell |

---

## 许可

此项目为混合许可证，具体内容见下表。

| 项目名称 | 许可证 |
|---|---|
| SaylterOS 本体 | GPL-3.0-Only |
| ACPICA | BSD-3-Clause OR GPL-2.0-only |
| musl libc | MIT |
| 字模数据 | Bitstream Vera / DejaVu |
| Slyz VS Code 扩展 | GPL-3.0-Only |
