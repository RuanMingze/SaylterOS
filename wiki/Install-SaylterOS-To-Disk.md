# 安装到虚拟硬盘

本文对应 SaylterOS **v0.3 RC**（完整版版本号 `0.3-RC-home`；Mini 版版本号 `0.3-RC-mini`）。

这一页讲怎么用安装器 `saylter-installer.iso` 把系统安装到一块**虚拟硬盘文件**里，让设置和文件能够长期保留。整个过程只在虚拟机里进行，不会碰你电脑的真实硬盘。

**注意：** 不要把安装目标指向真实硬盘。安装器会整盘覆盖目标盘，数据无法恢复。只要目标参数写的是虚拟硬盘文件（例如 `target.img`），安装器就不会碰宿主机的真实硬盘。

---

## 先分清两种启动方式

### 方式一：直接启动镜像

把 `saylter-ide.img` 当作硬盘直接启动。这种方式适合"先看看系统长什么样"。

直接启动时，镜像里的改动通常不会保留：仓库里的 `run-ide.ps1` 默认带 `-snapshot` 参数，所有写入在关机后丢弃。想要保留改动，需要使用特殊参数或单独的持久化镜像。

### 方式二：安装到虚拟硬盘

用安装器把完整系统写入一块新的虚拟硬盘文件，例如 `target.img`。之后每次从这块盘启动，设置、用户和文件都会保留。

可以把它理解成：**给虚拟机真的装了一台电脑**。区别只是这台电脑的硬盘是一个文件，坏了可以删掉重来。

### 什么时候需要安装

- 想长期保留桌面设置、壁纸、用户和文件；
- 想体验完整的安装流程；
- 不想每次启动都回到初始状态。

如果只是想临时看看界面，直接启动镜像就够了，不必安装。

---

## 准备工作

需要三样东西：

1. **安装镜像**：`saylter-installer.iso`。
2. **一块新的虚拟硬盘文件**：例如 `target.img`。
3. **QEMU**：已经安装好 `qemu-system-x86_64.exe` 和 `qemu-img.exe`。

建议新建一个单独的文件夹存放它们，例如：

```
D:\SaylterOS
```

把 `saylter-installer.iso` 放进这个文件夹，`target.img` 也在这个文件夹里创建。后面的命令都在这个文件夹里执行，避免路径写错。

### 目标盘要多大

- 文件系统的最低要求是 64 MB；
- 推荐直接创建 160 MB；
- 完整系统安装时，如果安装器提示目标磁盘空间不足，把容量改大，例如 256 MB，然后重新创建。

**注意：** 目标盘会被整盘覆盖。创建 `target.img` 前，确认这个文件名没有被其它重要数据占用；如果已经存在同名文件，先备份或换一个新名字。

---

## 创建虚拟硬盘

### 打开命令行

在 Windows 上可以用"命令提示符"（cmd）或 PowerShell。先进入存放安装镜像的文件夹。

命令提示符：

```
cd /d D:\SaylterOS
```

PowerShell：

```
Set-Location D:\SaylterOS
```

### 创建 target.img

在同一个文件夹里执行：

```
qemu-img create -f raw target.img 160M
```

这条命令会创建一个 160 MB 的 raw 格式虚拟硬盘文件。

如果提示找不到 `qemu-img`，说明 QEMU 没有加入系统 PATH。请把命令里的 `qemu-img` 换成你电脑上 `qemu-img.exe` 的完整路径，再执行一次。

创建完成后，可以用文件管理器确认 `target.img` 已经出现在 `D:\SaylterOS` 里。文件大小应该是 160 MB 左右。

**注意：** 不要用记事本或其它工具"新建一个空文件"来代替 `qemu-img create`。安装器需要一块大小正确的虚拟硬盘，空文件或大小不对的文件会导致安装失败。

---

## 启动安装器

安装器从 ISO 启动，同时把 `target.img` 作为 IDE 硬盘挂给虚拟机。安装器会把系统写入这块 IDE 目标盘。

### 命令提示符（cmd）版本

在 `D:\SaylterOS` 里执行下面的命令。每行末尾的 `^` 是 cmd 的续行符号，必须保留：

```
qemu-system-x86_64.exe -machine pc -cpu qemu64 -smp 3 -m 512 -boot d ^
  -cdrom saylter-installer.iso ^
  -drive format=raw,file=target.img,if=ide ^
  -device e1000,netdev=n0 -netdev user,id=n0 ^
  -display gtk,zoom-to-fit=on
```

### PowerShell 版本

PowerShell 使用反引号续行。反引号必须是一行的最后一个字符，后面不能有空格：

```
qemu-system-x86_64.exe -machine pc -cpu qemu64 -smp 3 -m 512 -boot d `
  -cdrom saylter-installer.iso `
  -drive format=raw,file=target.img,if=ide `
  -device e1000,netdev=n0 -netdev user,id=n0 `
  -display gtk,zoom-to-fit=on
```

### 参数说明

| 参数 | 作用 |
|---|---|
| `-machine pc` | 使用标准 PC 机型 |
| `-cpu qemu64` | 使用 QEMU 的通用 x86_64 CPU 模型 |
| `-smp 3` | 给虚拟机 3 个虚拟 CPU |
| `-m 512` | 给虚拟机 512 MB 内存 |
| `-boot d` | 先从光驱启动，也就是从安装 ISO 启动 |
| `-cdrom saylter-installer.iso` | 挂载安装镜像 |
| `-drive format=raw,file=target.img,if=ide` | 把 target.img 作为 IDE 硬盘挂给虚拟机，这就是安装目标盘 |
| `-device e1000,netdev=n0 -netdev user,id=n0` | 挂载 E1000 网卡并使用 QEMU user 网络 |
| `-display gtk,zoom-to-fit=on` | 打开图形窗口，并让画面按窗口大小缩放 |

如果提示找不到 `qemu-system-x86_64.exe`，把命令里的程序名换成你电脑上该文件的完整路径。

**注意：** 命令里的 `target.img` 必须是虚拟硬盘文件。不要把 `if=ide` 的目标改成 `\\.\PhysicalDrive0` 之类的真实硬盘路径，否则安装会覆盖你电脑的真实硬盘。

---

## 安装过程

启动后，QEMU 窗口里会出现 SaylterOS 安装程序。按屏幕提示一步步操作。

### 第一步：选择地区

安装器显示"选择地区"。地区会同时决定时区与界面语言。点选你所在的地区，然后点"下一步"。

### 第二步：创建用户

安装器要求创建安装后的登录用户：

- 用户名只能使用英文字母、数字和下划线，并且必须以字母开头；
- 用户名不能是 `root`；
- 密码至少 4 个字符；
- 需要输入两次密码，两次必须一致。

填好后点"下一步"。

### 第三步：选择启动模式

安装器提供两种启动模式：

- **图形桌面**：完整图形界面，适合日常使用。
- **TTY 命令行**：只启动文本终端，占用更低。

选择后点"开始安装"。这个选择以后也可以在系统的设置里修改。

### 第四步：确认目标盘

安装器**没有单独的"选择磁盘"列表**。它固定把系统写入你用 `-drive ... if=ide` 挂载的那块 IDE 目标盘。换句话说，"选择目标盘"这一步是在启动 QEMU 时通过 `-drive` 完成的，不是安装器里的一个列表。

所以在点"开始安装"之前，请再确认一次：

- QEMU 命令里的目标文件是 `target.img`；
- 这个文件是你刚创建的虚拟硬盘，不是真实硬盘；
- 这个文件里没有需要保留的数据。

安装器会在写入前检查目标盘容量，容量不足会显示"目标磁盘空间不足"。

### 第五步：等待进度

安装器会依次显示：

- 正在准备账户与配置；
- 正在写入系统文件；
- 正在检查写入结果；
- 正在完成。

进度条走完之前不要关闭 QEMU 窗口，也不要强制结束进程。

### 第六步：完成

看到"安装完成"后，页面会显示摘要（用户、地区、启动模式），并提示移除安装介质后重启。系统默认会在约 10 秒后自动重启，也可以点"立即重启"。

**注意：** 安装完成后，请直接关闭 QEMU 窗口，或者等它重启时关闭。因为启动命令里仍然是 `-boot d` 并且还挂着安装 ISO，重启后可能又进入安装器，而不是进入新系统。等安装器显示"安装完成"时，写入和校验都已经结束，此时关闭窗口不会丢失已安装的系统。请使用 QEMU 窗口自己的关闭按钮，不要在任务管理器里强制结束进程。

---

## 安装完成后从目标盘启动

关闭安装器的 QEMU 窗口后，用下面的命令从 `target.img` 启动。

### 命令提示符（cmd）版本

```
qemu-system-x86_64.exe -machine pc -cpu qemu64 -smp 3 -m 512 -boot c ^
  -drive format=raw,file=target.img,if=ide ^
  -device e1000,netdev=n0 -netdev user,id=n0 ^
  -display gtk,zoom-to-fit=on
```

### PowerShell 版本

```
qemu-system-x86_64.exe -machine pc -cpu qemu64 -smp 3 -m 512 -boot c `
  -drive format=raw,file=target.img,if=ide `
  -device e1000,netdev=n0 -netdev user,id=n0 `
  -display gtk,zoom-to-fit=on
```

与安装时相比，只改了两处：

1. 把 `-boot d` 改成 `-boot c`，表示从硬盘启动；
2. 删掉 `-cdrom saylter-installer.iso`，不再挂载安装镜像。

`-drive format=raw,file=target.img,if=ide` 仍然指向同一块目标盘。

启动后，用安装时创建的用户名和密码登录。如果安装时选择的是"图形桌面"，会进入图形登录界面；如果选择的是"TTY 命令行"，会进入文本登录。

---

## 数据持久化与备份

### 改动会保存在哪里

只要启动命令里**没有** `-snapshot`，系统对 `target.img` 的改动就会保存到这块虚拟硬盘里。包括：

- 新建和修改的文件；
- 创建的用户和密码；
- 桌面设置、壁纸、语言、时区；
- 安装的应用。

下次再用同样的命令启动，之前的内容还在。

如果启动命令里加了 `-snapshot`，所有改动在关机后丢弃，`target.img` 本身不变。这适合做一次性测试，不适合长期使用。

**注意：** 仓库里的 `run-installed.ps1` 默认带 `-snapshot`，也就是说用脚本启动时改动默认不保存。需要保存时，请给脚本加 `-Persist`，或者使用本文上面的手动命令。

### 怎么备份

1. 关闭 QEMU 虚拟机，确认进程已经退出。
2. 在 Windows 文件管理器里找到 `target.img`。
3. 把它复制到另一个文件夹或另一块硬盘，例如改名为 `target-backup-2026-12-05.img`。
4. 需要恢复时，关闭虚拟机，把备份文件复制回来并改名为 `target.img`。

不要在 QEMU 正在运行时复制虚拟硬盘文件，否则可能得到损坏的备份。

**注意：** 当前是测试版系统，可能崩溃或丢数据。备份虚拟硬盘是唯一可靠的恢复手段，建议在重要操作前复制一份。

---

## 风险与边界

- **不要对真实硬盘执行。** 本文所有命令都只操作虚拟硬盘文件。把 `file=target.img` 换成真实硬盘路径会导致真实数据被覆盖。
- **安装是整盘覆盖。** 安装器不会保留目标盘上的旧分区或旧文件，安装后无法恢复。
- **SlyzFS 在异常情况下可能自动格式化目标盘。** 挂载失败等异常路径可能触发格式化。即使不运行安装器，也不要把有重要数据的盘挂给 SaylterOS。
- **实体机安装尚未完成验证。** 当前主要在 QEMU 中验证，不要按照本文把系统装到真实电脑上。
- **断电可能损坏虚拟盘。** 写入过程中关闭 QEMU、强制结束进程或宿主机断电，都可能让 `target.img` 处于不一致状态。
- **测试版可能崩溃。** 系统崩溃本身也可能造成文件损坏。不要把唯一一份重要数据放在里面。

---

## 出问题怎么办

### QEMU 窗口黑屏

- 确认命令里包含 `-display gtk,zoom-to-fit=on`；
- 确认 `saylter-installer.iso` 在当前目录，文件名没有拼错；
- 等待一段时间，安装器启动需要几秒；
- 如果宿主机的图形环境有问题，先按 [故障排查](Troubleshooting) 检查显示相关设置。

### 提示"没有找到可安装的目标磁盘"

说明安装器没有识别到 IDE 目标盘。检查：

- 命令里是否有 `-drive format=raw,file=target.img,if=ide`；
- `target.img` 是否真的存在；
- 文件路径是否写错，尤其是文件夹名里有空格时；
- `target.img` 是否被其它 QEMU 进程占用。

### 提示"目标磁盘空间不足"

目标盘小于安装所需空间。关闭 QEMU，删除或改名旧的 `target.img`，重新创建一个更大的：

```
qemu-img create -f raw target.img 256M
```

然后重新执行安装命令。

### 提示"安装介质不可用"

`saylter-installer.iso` 可能不完整或损坏。重新下载安装镜像，确认下载完成后大小正常，再启动安装器。

### 安装完成后无法启动

- 确认启动命令使用的是 `-boot c`；
- 确认没有同时挂载 `-cdrom saylter-installer.iso`；
- 确认 `-drive` 指向的是安装时使用的那块 `target.img`；
- 确认 `target.img` 没有被误删、改名或替换成空文件；
- 如果安装时选择的是 TTY 模式，看到的是文本登录界面，不是黑屏。

### 启动后又进入安装器

说明启动命令仍然是 `-boot d`，或者还挂着安装 ISO。改成 `-boot c`，删掉 `-cdrom`，再启动。

### QEMU 提示文件被占用

同一个 `target.img` 不能同时被两个 QEMU 进程使用。关闭其它 QEMU 窗口，确认没有残留进程后再启动。

---

## 安装前检查清单

在按下"开始安装"之前，逐项确认：

- [ ] `saylter-installer.iso` 已下载完整，放在当前文件夹；
- [ ] `target.img` 已用 `qemu-img create` 创建，大小至少 64 MB，推荐 160 MB；
- [ ] QEMU 命令里的 `-drive` 指向的是 `target.img`，不是真实硬盘；
- [ ] `target.img` 里没有需要保留的数据，或者已经备份；
- [ ] 知道安装会整盘覆盖，无法恢复；
- [ ] 安装完成后会用 `-boot c` 从目标盘启动，而不是继续从 ISO 启动；
- [ ] 已经准备好定期备份 `target.img`。

全部确认后，再开始安装。

---

下一步可以继续阅读：

- [第一次开机与登录](First-Boot-And-Login)
- [桌面与常用应用](Desktop-Basics)
- [账户与密码](Accounts-And-Passwords)
- [网络与浏览器](Network-Basics)
- [故障排查](Troubleshooting)
