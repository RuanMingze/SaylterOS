# 欢迎使用 SaylterOS

SaylterOS 是一个从零写出来的电脑操作系统。它不是 Windows、不是 Linux，也不是某个现成系统的修改版；它有自己的桌面、自己的文件系统和自己的一套程序。

这份 Wiki 是**给普通用户看的说明书**。你不需要会编程，也不需要懂操作系统原理，只要按顺序照着做，就能在电脑上把 SaylterOS 跑起来看看。

> **先说最重要的一句话**
>
> 请**不要在实体电脑上直接安装 SaylterOS**。它目前还没有完成完整的实机验证，而且文件系统在异常情况下可能会自动格式化目标硬盘，导致数据丢失。正确做法是先在自己的电脑里开一个"虚拟机"，把 SaylterOS 装进虚拟机里玩。虚拟机坏了删掉即可，不会影响你的真实电脑。

---

## 我该从哪里开始？

### 情况一：我完全不懂，只想先看看这个系统长什么样

按这个顺序看：

1. [从这里开始：零基础路线](Start-Here)
2. [什么是虚拟机、实体机](What-Is-A-Virtual-Machine)
3. [QEMU 是什么](What-Is-QEMU)
4. [确认并开启虚拟化](Enable-Virtualization)
5. [在 Windows 上安装 QEMU](Install-QEMU-On-Windows)
6. [下载 SaylterOS](Download-SaylterOS)
7. [在虚拟机里启动 SaylterOS](Run-In-Virtual-Machine)
8. [第一次开机与登录](First-Boot-And-Login)

### 情况二：我已经能进桌面了，想知道怎么用

- [桌面与常用应用](Desktop-Basics)
- [账户与密码](Accounts-And-Passwords)
- [网络与浏览器](Network-Basics)
- [把系统安装到虚拟硬盘](Install-SaylterOS-To-Disk)

### 情况三：我下载的是 Pro 版

先读 [Pro 版说明](Pro-Edition)。Pro 保留完整桌面，并额外提供 **WebDAV 文件共享** 与 **远程控制**，适合内网服务器、文件共享与远程运维。

### 情况四：我下载的是 Mini 版

先读 [Mini 版说明](Mini-Edition)。**Mini 不是精简版日常系统**，它只适合嵌入式设备、触控一体机和"只运行几个应用"的场景。

### 情况五：出问题了

- [常见故障排查](Troubleshooting)
- [常见问题 FAQ](FAQ)
- [如何反馈问题](Get-Help)
- [术语表](Glossary)：所有看不懂的词都在这里

---

## 新手最短路径（只想试一下）

如果你不想看长文档，至少按这五步走：

1. 确认电脑的"虚拟化"已经开启（[怎么确认](Enable-Virtualization)）；
2. 安装 QEMU（[怎么安装](Install-QEMU-On-Windows)）；
3. 下载 `saylter-ide.img`（[下载说明](Download-SaylterOS)）；
4. 用 QEMU 启动这个镜像（[启动命令](Run-In-Virtual-Machine)）；
5. 登录 `root`（密码为空），输入 `bootmode gui`，再输入 `reboot`，就能看到图形桌面。

---

## 文档约定

- **实体机**：你面前那台真实的电脑。
- **虚拟机**：运行在你电脑里的一台"假电脑"，用它来试系统最安全。
- **镜像**：一个文件，里面装着整台电脑硬盘的内容。
- **QEMU**：用来运行虚拟机的软件，本文档使用它。

遇到没解释过的词，先查[术语表](Glossary)。如果文档和你的实际界面不一致，以系统实际显示为准，并按[反馈页](Get-Help)告诉我们。

---

## 重要提醒

- 当前版本为 **v0.3 RC**。三个形态的版本号分别是 Home `0.3-RC-home`、Pro `0.3-RC-pro`、Mini `0.3-RC-mini`。它仍然处于测试阶段，可能崩溃，可能丢数据。
- 请只在虚拟机里运行，不要装到真实硬盘上。
- 不要把重要文件放进 SaylterOS，它还不足以承担数据保管责任。
- 安装、分区、格式化等操作一旦执行无法撤销，请先备份。
