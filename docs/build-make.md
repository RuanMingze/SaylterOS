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

## 后续阶段

```text
make services   # rcd / sited / webdav 服务镜像与 objcopy 嵌入
make kernel     # 内核对象 + 链接 kernel.elf/bin
make image      # 版本块、IDE 镜像、SFS 预置、UEFI ESP、ISO
```

镜像阶段将用 Python 脚本 `tools/mkimage.py` 复刻现有组装逻辑，
不再依赖 PowerShell 的 `Write-Sector`/`mkfs2` 调用。
