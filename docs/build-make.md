# Make 构建（跨平台，独立于 build.ps1）

目标：不依赖 PowerShell、不写死 `D:\`/`E:\`，Windows(msys2) 与 Linux/WSL 同一套 Makefile。

## 环境

```text
X64_ROOT=/opt/cross          # x86_64-elf 工具链根（或把 x86_64-elf-gcc 放进 PATH）
UCRT64_ROOT=D:/msys2-64/ucrt64   # Windows 宿主工具运行库
NASM=nasm
```

Linux 只需 `gcc/g++/nasm` 与 `x86_64-elf-*` 在 PATH。

## 已迁移

```text
make tools      # mkfs2 / mkslys / mkiso / slyz3c
make modules    # slyzfs2.slys (org 0x04000000) + slydxfs.slys (org 0x07000000)
```

产物在 `build/`，与 `build.ps1` 共用同一目录，但两边互不调用。

## 镜像

```text
make image      # build/saylter-make.img（128MB，BIOS 可启动）
```

`tools/mkimage.py` 负责写 boot/stage2/pm/kernel/模块到固定 LBA，
再调用 `mkfs2` 格式化 SFS 并预置 `system\apps\slydxfs.slys` 等文件。
已实测可启动到登录界面。

## 与 build.ps1 的差异（待补）

- UEFI ESP、安装器与 ISO 尚未迁移；
- 预置内容目前是最小集（模块），桌面字体/应用/壁纸等完整预置清单待补；
- 版本固化块（LBA18）由 build.ps1 写入，Make 镜像暂留空。
