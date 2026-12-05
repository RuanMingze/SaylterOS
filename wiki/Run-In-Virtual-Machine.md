# 在虚拟机里启动 SaylterOS

这一页教你用 QEMU 把 SaylterOS 镜像跑起来。启动成功后，你会先看到一个文字登录界面，这是正常现象，下一步再看 [第一次开机与登录](First-Boot-And-Login)。

**注意：** 本页所有操作都在 Windows 的虚拟机里进行，不要在实体电脑上安装或写入镜像。镜像文件一旦被 QEMU 直接写入，改动就会保存在文件里；如果指向了错误的磁盘，可能造成数据损失。

---

## 一、启动前检查清单

按顺序确认下面五项，任何一项没完成都可能导致启动失败。

1. **QEMU 已安装。** 打开新的命令提示符，执行：

```bat
qemu-system-x86_64 --version
```

能看到 `QEMU emulator version 8.` 或更高版本即可。没看到就回到 [安装 QEMU（Windows）](Install-QEMU-On-Windows)。

2. **虚拟化已开启（可选，但强烈建议）。** 开启后可以使用硬件加速，速度会明显提升。检查方法见 [开启虚拟化](Enable-Virtualization)。不开启也能运行，只是使用纯软件模拟，速度较慢。

3. **镜像已下载。** 推荐使用 `saylter-ide.img`，大小约 128 MB。下载方法见 [下载 SaylterOS](Download-SaylterOS)。

4. **镜像放在纯英文、无空格的目录。** 例如 `D:\SaylterOS`。不要放在桌面、下载文件夹或包含中文的路径里。

5. **确认文件名完整。** 在文件资源管理器的"查看"菜单里勾选"文件扩展名"，确认文件名确实是 `saylter-ide.img`，而不是 `saylter-ide.img.txt` 或 `saylter-ide`。

---

## 二、方法一：使用项目自带的 run-ide.ps1

如果你下载的是源代码或包含脚本的完整包，可以直接用项目根目录里的 `run-ide.ps1`。

### 第 1 步：打开脚本所在目录

在文件资源管理器里进入项目根目录，确认能看到 `run-ide.ps1`。

### 第 2 步：运行脚本

有两种方式：

方式 A：在 `run-ide.ps1` 上点右键，选择"使用 PowerShell 运行"。如果你的 Windows 没有这一项，改用方式 B。

方式 B：在项目根目录的空白处按住 Shift 点右键，选择"在此处打开 PowerShell 窗口"（Windows 11 也可以选择"在终端中打开"），然后执行：

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File .\run-ide.ps1
```

建议同时把内存调到 512 MB：

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File .\run-ide.ps1 -MemoryMB 512
```

### 第 3 步：了解脚本会做什么

`run-ide.ps1` 会自动完成下面这些事：

- 在 PATH 中查找 `qemu-system-x86_64`。找不到时，会尝试项目里约定的备用路径。
- 检查 `build\saylter-ide.img` 是否存在。不存在时会尝试调用 `build.ps1` 重新构建；重新构建需要完整的编译环境，只下载镜像的用户不会走到这一步。
- 默认使用 3 个 CPU 核心、256 MB 内存。建议按上面的命令改成 512 MB。
- 默认以 `-snapshot` 方式启动，也就是虚拟机的改动不会写回镜像，适合试玩。
- 挂载 e1000 网卡和 QEMU 的 user 网络。
- 把串口日志写入 `build\serial-run.log`，排查黑屏时有用。
- 用 GTK 窗口显示画面，并按窗口大小缩放。

### 第 4 步：需要保存改动时

默认的 `-snapshot` 不会保存你在系统里做的修改。想保留设置和文件，加 `-Persist`：

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File .\run-ide.ps1 -Persist -MemoryMB 512
```

`-Persist` 会使用 `build\saylter-test.img` 这份测试盘，改动会保存到该文件。

### 第 5 步：需要硬件加速时

`run-ide.ps1` 当前版本默认使用纯软件模拟。需要使用 WHPX 硬件加速时，请按本页第三节手写启动命令，并在命令里加入 `-accel whpx -cpu max`，具体写法见第五节。

---

## 三、方法二：手写启动脚本（推荐只下载镜像的用户）

如果你只下载了 `saylter-ide.img`，没有项目源码，用这个方法最直接。

### 第 1 步：新建批处理文件

1. 打开镜像所在目录，例如 `D:\SaylterOS`。
2. 在空白处点右键，选择"新建"，再选择"文本文档"。
3. 把新文件重命名为 `start-saylter.bat`。
4. 如果系统提示"如果改变文件扩展名，文件可能无法使用"，点"是"。
5. 如果没有看到文件扩展名，先在文件资源管理器的"查看"菜单里勾选"文件扩展名"，再重命名。

### 第 2 步：写入启动命令

右键 `start-saylter.bat`，选择"编辑"或用记事本打开，把下面的内容完整粘贴进去：

```bat
@echo off
cd /d "%~dp0"
qemu-system-x86_64.exe -machine pc -cpu qemu64 -smp 3 -m 512 -boot c ^
  -drive format=raw,file=saylter-ide.img,if=ide ^
  -device e1000,netdev=n0 -netdev user,id=n0 ^
  -display gtk,zoom-to-fit=on
pause
```

保存文件，关闭记事本。

**注意：** `^` 是 cmd 的续行符，必须放在每行末尾，后面不能有多余空格。`pause` 的作用是让窗口在 QEMU 退出后停住，方便你看到报错信息。

### 第 3 步：双击运行

双击 `start-saylter.bat`。会弹出一个黑色命令窗口，随后出现 QEMU 的虚拟机窗口。

如果窗口一闪就消失，说明命令执行失败。不要反复双击，改成在命令提示符里运行这个 bat，或者去掉 `@echo off` 后重新运行，看清报错内容。

### 第 4 步：PowerShell 版本（可选）

如果你更习惯 PowerShell，可以在同一目录新建 `start-saylter.ps1`，写入：

```powershell
Set-Location $PSScriptRoot
& qemu-system-x86_64.exe -machine pc -cpu qemu64 -smp 3 -m 512 -boot c `
  -drive format=raw,file=saylter-ide.img,if=ide `
  -device e1000,netdev=n0 -netdev user,id=n0 `
  -display gtk,zoom-to-fit=on
```

**注意：** PowerShell 的续行符是反引号 `` ` ``，不是 `^`。反引号必须放在行尾，后面不能有空格，否则命令会被截断。

运行方法：在该目录打开 PowerShell，执行：

```powershell
.\start-saylter.ps1
```

如果提示"无法加载文件，因为在此系统上禁止运行脚本"，这是 PowerShell 的执行策略在拦截。可以在当前窗口临时放行：

```powershell
Set-ExecutionPolicy -Scope Process Bypass
.\start-saylter.ps1
```

`-Scope Process` 只影响当前这个 PowerShell 窗口，关闭窗口后就恢复原设置，不会修改整个系统的安全策略。

---

## 四、每个参数是什么意思

下面按出现顺序解释上面那条命令。你不需要背下来，但知道每一段在做什么，出问题时更容易判断。

- `qemu-system-x86_64.exe`：QEMU 的 64 位 x86 虚拟机程序。前面的命令能查到版本，就说明这个名字可用。
- `-machine pc`：模拟一台标准 PC（i440FX 芯片组）。SaylterOS 目前按这种传统 PC 的启动方式验证过，所以用它。
- `-cpu qemu64`：模拟一个通用的 64 位 CPU。兼容性最好，适合纯软件模拟。
- `-smp 3`：给虚拟机 3 个 CPU 核心。建议就用 3 个，不要设成 4 个。纯软件模拟下，第 4 个核心可能超时，导致启动异常。
- `-m 512`：给虚拟机 512 MB 内存。建议 512 MB；低于 192 MB 时，文件系统可能加载失败。
- `-boot c`：从第一块硬盘启动。这里的"硬盘"就是下面挂载的镜像文件。
- `-drive format=raw,file=saylter-ide.img,if=ide`：把镜像当作 IDE 硬盘挂上去。`format=raw` 表示镜像是原始磁盘格式，不需要转换；`if=ide` 表示使用 IDE 接口，和 `-machine pc` 配套。
- `-device e1000,netdev=n0`：给虚拟机加一块 Intel e1000 网卡，并把网卡连接到编号为 `n0` 的网络。
- `-netdev user,id=n0`：使用 QEMU 的 user 网络模式。虚拟机会被固定分配 `10.0.2.15`，网关是 `10.0.2.2`，DNS 是 `10.0.2.3`。只要你的 Windows 能上网，虚拟机一般也能上网。这个网络没有 DHCP，地址是系统内部固定的。
- `-display gtk,zoom-to-fit=on`：用 GTK 窗口显示虚拟机画面，并让画面随窗口大小缩放。

---

## 五、开启硬件加速（WHPX）

Windows 上可以使用 WHPX 硬件加速。开启后，启动和操作会明显变快。

### 前提

先在 Windows 中开启"Windows 虚拟机监控程序平台"等虚拟化相关功能。具体步骤见 [开启虚拟化](Enable-Virtualization)。

### 修改命令

把原来的 `-cpu qemu64` 替换成 `-accel whpx -cpu max`，完整命令如下：

```bat
qemu-system-x86_64.exe -machine pc -accel whpx -cpu max -smp 3 -m 512 -boot c ^
  -drive format=raw,file=saylter-ide.img,if=ide ^
  -device e1000,netdev=n0 -netdev user,id=n0 ^
  -display gtk,zoom-to-fit=on
```

### 报错时怎么办

如果 QEMU 窗口一闪而过，或者命令行里出现包含 `whpx`、`WHPX`、`not available`、`failed` 字样的报错，说明这台电脑当前无法使用 WHPX。

处理方式：

1. 把 `-accel whpx -cpu max` 去掉，恢复成 `-cpu qemu64`。
2. 不要保留 `-accel` 参数，让 QEMU 使用默认的纯软件模拟（TCG）。
3. 纯软件模拟只是慢，功能不受影响。启动时间可能从几秒变成几十秒，请耐心等待。

**注意：** 加速不可用不代表安装失败，也不代表镜像损坏。多数情况下只是 Windows 的虚拟化功能没有开启，或者被其他虚拟化软件占用了。

---

## 六、启动后你会看到什么

1. 先出现一个标题类似 `QEMU` 的窗口。
2. 窗口里先显示 BIOS 自检文字，然后出现从硬盘启动的提示。
3. 接着是 SaylterOS 自己的启动信息，最后停在一个文字登录提示，类似：

```text
SaylterOS login:
```

看到这个提示就说明系统已经启动成功，不是黑屏，也不是坏了。

**注意：** 纯软件模拟下，从双击到出现登录提示可能需要几十秒。期间不要连续点击窗口，也不要反复按键。如果画面长时间没有任何变化，先等满一分钟，再按 [故障排查](Troubleshooting) 处理。

第一次启动默认进入文字模式。登录和切换图形桌面的步骤在 [第一次开机与登录](First-Boot-And-Login)。

---

## 七、鼠标、键盘和窗口

### 鼠标被"抓"进虚拟机

在 QEMU 窗口里点一下鼠标，鼠标就会被虚拟机捕获，此时鼠标指针只能在窗口内移动。

想还给 Windows，按：

```text
Ctrl + Alt + G
```

这是 QEMU 的"释放鼠标"快捷键，任何时候都可以用。

### 全屏与缩放

- 命令里的 `zoom-to-fit=on` 已经让画面随窗口大小缩放。
- 按 `Ctrl + Alt + F` 可以在全屏和窗口模式之间切换。
- 也可以拖动 QEMU 窗口边缘调整大小，画面会跟着缩放。

### 正确的关闭方式

不要在系统还在运行的时候直接点窗口右上角的关闭按钮，尤其是在镜像没有使用 `-snapshot` 时。直接关窗口可能让磁盘写入中断。

正确顺序：

1. 在 SaylterOS 图形桌面点击空白处，让当前没有窗口获得焦点，再按 `Alt + F4`，打开电源菜单。
2. 在菜单里选择 **Power off**（关机）。
3. 等待系统关闭，QEMU 窗口会自行消失。
4. 如果窗口没有消失，再点关闭按钮。

也可以在终端或文字界面输入：

```text
poweroff
```

回车后等待关机完成。详细说明见 [第一次开机与登录](First-Boot-And-Login)。

---

## 八、常见启动失败与处理

### 窗口一闪而过

说明 QEMU 启动后立刻退出了。最常见的原因是找不到程序、镜像路径不对，或者参数写错。

处理方法：

1. 不要双击 bat，改为打开命令提示符，进入镜像目录，手动执行 bat：

```bat
cd /d D:\SaylterOS
start-saylter.bat
```

2. 如果 bat 里有 `@echo off`，暂时删掉这一行，让窗口保留完整输出。
3. 也可以直接在命令提示符里粘贴完整 QEMU 命令，观察最后几行报错。
4. 检查 `qemu-system-x86_64 --version` 是否能正常运行。

### 提示镜像被占用

通常是已经有一个 QEMU 在运行，或者上次的 QEMU 进程没有完全退出。

处理方法：

1. 打开任务管理器，在"详细信息"里找到 `qemu-system-x86_64.exe`。
2. 结束这个进程。
3. 确认只有一个 QEMU 在使用该镜像，再重新启动。

**注意：** 同一个镜像文件不要同时开两个 QEMU 窗口，否则可能损坏文件系统。

### 提示 accel 不可用

按第五节的说明，去掉 `-accel whpx -cpu max`，恢复 `-cpu qemu64`，使用纯软件模拟。

### 黑屏

先等待一分钟。纯软件模拟启动较慢，黑屏可能只是还在初始化。

如果仍然黑屏：

- 如果你用的是 `run-ide.ps1`，查看 `build\serial-run.log`，里面会有串口输出。
- 确认镜像文件大小正常，约 128 MB。
- 确认没有把 `.iso` 当成 `.img` 使用。
- 按 [故障排查](Troubleshooting) 逐项检查。

### 提示找不到镜像文件

报错通常包含 `Could not open` 或文件名。检查：

1. 命令里的文件名是否和实际文件完全一致，包括 `.img` 后缀。
2. bat 是否和镜像放在同一个目录。命令开头的 `cd /d "%~dp0"` 会自动切换到 bat 所在目录。
3. 路径里是否有中文或空格。有的话，把整个文件夹移动到 `D:\SaylterOS`。

### 虚拟机只有 1 个核心或内存很小

检查命令里是否有 `-smp 3` 和 `-m 512`。内存不要低于 192 MB，CPU 不要设成 4 核。纯软件模拟下，4 核可能触发超时。

---

## 九、关于 -snapshot

`-snapshot` 的作用是：虚拟机运行期间的所有磁盘改动都只保存在临时文件里，QEMU 退出后全部丢弃，原镜像保持不变。

适合的场景：

- 第一次试玩，不想留下任何改动。
- 测试某个操作，担心把系统弄坏。

不适合的场景：

- 你要保存文件、修改设置并希望下次还在。
- 你要把系统安装到虚拟硬盘。安装过程写入的内容也会被丢弃。
- 你在排查"重启后设置是否保留"这类问题。

需要保存改动时，去掉 `-snapshot`，或者使用 `run-ide.ps1 -Persist`。

---

## 十、安全提醒

- **不要在实体机上安装 SaylterOS。** 本页只使用镜像文件启动虚拟机。
- **SlyzFS 异常时可能自动格式化目标盘。** 不要把真实硬盘挂给 QEMU。
- **不要把重要文件放进虚拟机。** 当前是 v0.3 RC 测试版，可能崩溃或无法启动。
- **安装到虚拟硬盘会清空目标盘。** 目标必须是一块专门创建的虚拟硬盘，详细步骤见 [安装到虚拟硬盘](Install-SaylterOS-To-Disk)。

启动成功并看到登录提示后，继续看 [第一次开机与登录](First-Boot-And-Login)。
