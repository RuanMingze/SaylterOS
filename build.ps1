param(
    [switch]$Debug,
    [switch]$Crazy,
    [int]$ImageSizeGB = 0,
    [string]$ImagePath = '',
    [switch]$LegacyInstaller,
    [switch]$SiteTest
)

$bld = 'build'
if (!(Test-Path $bld)) { New-Item -ItemType Directory -Path $bld | Out-Null }

# ============================================================
# 编译参数（x86_64 / 长模式 / 无运行时）
# ------------------------------------------------------------
# -mno-red-zone      : 中断与任务切换会覆盖红区，必须禁用
# -fno-pic / -fno-pie: ELF 目标固定链接地址，不能生成 GOT/PLT
# -fcf-protection=none: 裸机内核不使用 CET 属性段
# -fno-stack-protector  : 避免引入 __stack_chk_fail
# -mcmodel=small     : 所有地址 < 2GB，使用 32 位绝对寻址
#
# -mno-sse*：QEMU TCG 逐条翻译 SIMD 指令，SSE2 编译的热路径在
# 虚拟机上实测反而更慢（显示与解码都是如此）。真机上 SSE2 有收益，
# 但在得到可对比的帧时间数据之前不再全局启用。pm.asm 仍然设置
# CR0.MP 与 CR4.OSFXSR/OSXMMEXCPT，为将来按 CPU 能力分组编译留好
# 硬件前提；当前没有代码生成 SSE 指令。
# ============================================================
$dbgDefine = ''
# 疯狂模式（-Crazy）：用于真机 VBE 初始化后黑屏的定位。
# 它强制打开调试控制台（SAYLTER_DEBUG=1），并额外定义 SAYLTER_CRAZY=1，
# 让内核把当前 VBE 画面与 backbuffer 的缩略帧实时裸写进启动盘。
if ($Crazy) {
    $Debug = $true
    Write-Host '===== CRAZY MODE =====' -ForegroundColor Magenta
    Write-Host '  VBE frame raw dump + forced debug console' -ForegroundColor Magenta
}
if ($Debug) {
    $dbgDefine = ' -DSAYLTER_DEBUG=1'
    Write-Host '===== DEBUG MODE =====' -ForegroundColor Yellow
    Write-Host '  early console + serial dump + HUD + safe format' -ForegroundColor Yellow
}
if ($Crazy) {
    $dbgDefine += ' -DSAYLTER_CRAZY=1'
}

$cf = '-ffreestanding -m64 -mabi=ms -nostdlib -nostartfiles -fno-builtin -O0 ' +
      '-Isrc\include -Isrc\include\freestanding ' +
      '-fno-exceptions -fno-asynchronous-unwind-tables -fno-unwind-tables ' +
      '-fno-stack-protector -mno-red-zone ' +
      '-mno-sse -mno-sse2 -mno-mmx -mno-3dnow -mcmodel=small ' +
      '-fno-pic -fno-pie -fcf-protection=none' + $dbgDefine
$cfVbe = $cf + ' -DSAYLTER_VBE=1'
$cfArgs = $cf.Split(' ')
$cfVbeArgs = $cfVbe.Split(' ')

# 绘制热路径用 -O2：tty/vbe/editor 的像素循环在 -O0 下慢一个数量级。
# -fno-tree-loop-distribute-patterns 防止循环被改写成 memcpy/memset 调用。
$cfFast = $cf + ' -O2 -fno-tree-loop-distribute-patterns'
$cfVbeFast = $cfVbe + ' -O2 -fno-tree-loop-distribute-patterns'
$cfFastArgs = $cfFast.Split(' ')
$cfVbeFastArgs = $cfVbeFast.Split(' ')

# SysV x86-64 ABI 用 XMM 传递/返回浮点参数；内核全部代码（含 NASM
# 胶水与 .slys 模块）沿用 Microsoft x64 ABI（-mabi=ms）。含 float/double
# 的文件单独启用 SSE2，其余保持 -mno-sse。
$cfFp = $cf + ' -msse2 -mfpmath=sse -fno-tree-vectorize'
$cfFpArgs = $cfFp.Split(' ')

# vbe.c 的像素热路径用 128 位 SSE 写（每行 2 次 16B 写代替 16 次 4B 写）。
# CPU 至少 SSE3，SSE2 指令永远可用；只影响这一个文件。
$cfVbeFastSse = $cfVbe + ' -O2 -msse2 -mfpmath=sse -fno-tree-loop-distribute-patterns'
$cfVbeFastSseArgs = $cfVbeFastSse.Split(' ')
$cfFastFp = $cfFast + ' -msse2 -mfpmath=sse -fno-tree-vectorize'
$cfFastFpArgs = $cfFastFp.Split(' ')

$gcc = 'D:\msys2-64\ucrt64\bin\gcc.exe'
$gpp = 'D:\msys2-64\ucrt64\bin\g++.exe'
$nasm = 'D:\msys2-64\mingw64\bin\nasm.exe'
$objcopy = 'D:\msys2-64\ucrt64\bin\objcopy.exe'
$nm = 'D:\msys2-64\ucrt64\bin\nm.exe'
$size = 'D:\msys2-64\ucrt64\bin\size.exe'
$dd = 'D:\msys2-64\usr\bin\dd.exe'

# ============================================================
# 目标代码（内核 / 驱动 / 模块 / 用户态 ELF）使用真正的 ELF 交叉工具链，
# 不再用 Windows 版 ucrt64 gcc + --image-base=0 伪装 ELF。
# 工具链在 Ruanftrix-Dev.vhdx（挂载为 E:）：
#   E:\dev\x86_64-elf-tools-windows   -> x86_64-elf-gcc
#   E:\dev\i686-elf-tools-windows     -> i686-elf-gcc（32 位目标）
# 主机侧工具（mkfs2 / mkslys / slyzc / mktools）仍然用 ucrt64 gcc，
# 因为它们需要在 Windows 上直接运行。
# ============================================================
$elfRoot = 'E:\dev\x86_64-elf-tools-windows'
$elf32Root = 'E:\dev\i686-elf-tools-windows'
$x64gcc = "$elfRoot\bin\x86_64-elf-gcc.exe"
$x64gpp = "$elfRoot\bin\x86_64-elf-g++.exe"
$x64objcopy = "$elfRoot\bin\x86_64-elf-objcopy.exe"
$x64nm = "$elfRoot\bin\x86_64-elf-nm.exe"
$x64size = "$elfRoot\bin\x86_64-elf-size.exe"
$i686gcc = "$elf32Root\bin\i686-elf-gcc.exe"
if (!(Test-Path $x64gcc) -or !(Test-Path $x64objcopy)) {
    Write-Host '  ELF TOOLCHAIN MISSING: mount Ruanftrix-Dev.vhdx as E: (x86_64-elf-tools-windows)' -ForegroundColor Red
    exit 1
}
if (!(Test-Path $i686gcc)) {
    Write-Host '  ELF32 TOOLCHAIN MISSING: mount Ruanftrix-Dev.vhdx as E: (i686-elf-tools-windows)' -ForegroundColor Red
    exit 1
}

# g++/gcc 生成的构建期工具（slyzc / mkasset / mkfs2 / mkslys）动态链接
# ucrt64 运行库。若 PATH 里先命中 mingw64 或 mingw32 的同名 DLL，进程会
# 以 0xC0000139（ENTRYPOINT_NOT_FOUND）退出，表现为"工具明明编译成功却
# 跑不起来"。这里把 ucrt64\bin 固定放到 PATH 最前面。
$ucrtBin = 'D:\msys2-64\ucrt64\bin'
if ((Test-Path $ucrtBin) -and (($env:PATH -split ';') -notcontains $ucrtBin)) {
    $env:PATH = "$ucrtBin;$env:PATH"
}

# ============================================================
# 系统版本（唯一权威来源：src\include\saylter_version.h）
# ------------------------------------------------------------
# 同一个版本字符串会写入两处：
#   1. 镜像 LBA18 的 512B 版本固化块（sfc repair --full 读取）；
#   2. 镜像内 C:\etc\version（离线核对与 sfc status）。
# 修改版本只需要改头文件，构建脚本负责解析和落盘。
# ============================================================
$verHeaderPath = 'src\include\saylter_version.h'
if (!(Test-Path -LiteralPath $verHeaderPath)) {
    Write-Host '  VERSION HEADER MISSING: src\include\saylter_version.h' -ForegroundColor Red
    exit 1
}
$verHeader = Get-Content -LiteralPath $verHeaderPath -Raw
$mVer = [regex]::Match($verHeader, '(?m)^#define\s+SAYLTER_VERSION\s+"([^"]+)"')
$mArch = [regex]::Match($verHeader, '(?m)^#define\s+SAYLTER_VERSION_ARCH\s+"([^"]+)"')
if (-not $mVer.Success) {
    Write-Host '  VERSION PARSE FAILED: SAYLTER_VERSION not found' -ForegroundColor Red
    exit 1
}
$OsVersion = $mVer.Groups[1].Value
$OsArch = if ($mArch.Success) { $mArch.Groups[1].Value } else { 'x86_64' }
$OsBuild = (Get-Date).ToString('yyyyMMdd')
Write-Host ("  version: {0} ({1}) build {2}" -f $OsVersion, $OsArch, $OsBuild)

$SECTOR_BOOT   = 0
$SECTOR_STAGE2 = 1
$SECTOR_PM     = 5
$SECTOR_VERSION = 18       # 版本固化块（stage2 占 LBA1..4，pm 占 LBA5..11）
$SECTOR_KERNEL = 19
$SECTOR_MODULE = 6144      # SlyzFS v2 .slys 原始模块（内核载荷之后）
$SECTOR_FS     = 8192
# 默认 128MB；-ImageSizeGB 可生成稀疏大镜像（1GB = 2097152 个 512B 扇区）。
$IDE_SECTORS   = 262144
if ($ImageSizeGB -gt 0) {
    $IDE_SECTORS = [int64]$ImageSizeGB * 2097152
}
$ideImg = if ($ImagePath -ne '') { $ImagePath } else { "$bld\saylter-ide.img" }

$KERNEL_BASE   = 0x100000     # linker.ld 的加载地址（1MB，64KB 对齐）
$LOAD_END_MAX  = 0x3F0000     # 0x3FF000 是内核初始栈顶，镜像不能顶到栈
$BSS_END_MAX   = 0x01800000   # BSS 从 18MB 起，驱动固定在 32MB，留 8MB 间隔
$PM_MAX_BYTES  = 0x1600       # 0x9C00 - 0x8600，VBE 实模式缓冲区起点

function Write-Sector($src, $dstImg, $lba) {
    & $dd "if=$src" "of=$dstImg" "bs=512" "seek=$lba" "conv=notrunc,sparse,fsync" 2>$null
}

# ============================================================
# 版本固化块（与 src\include\version_block.h 逐字节一致）
# ------------------------------------------------------------
# 布局：magic[8] + version[24] + arch[12] + build[24] +
#       block_version/image_sectors/kernel_sectors/flags 各 4B +
#       reserved[424] + crc32（前 508 字节）。
# ============================================================
function Get-Crc32([byte[]]$data, [int]$offset, [int]$len) {
    # 全部使用十进制常量：PowerShell 会把大于 0x7FFFFFFF 的十六进制
    # 字面量解析成负的 Int32，直接用会得到错误的 CRC。
    [int64]$c = 4294967295
    for ($i = 0; $i -lt $len; $i++) {
        $c = [int64]([int64]$c -bxor [int64]$data[$offset + $i])
        for ($k = 0; $k -lt 8; $k++) {
            if (($c -band [int64]1) -ne 0) {
                $c = [int64](([int64]$c -shr 1) -bxor [int64]3988292384)
            } else {
                $c = [int64](([int64]$c -shr 1))
            }
        }
    }
    return [uint32]([int64](([int64]$c) -bxor [int64]4294967295))
}

function Set-AsciiField([byte[]]$buf, [int]$off, [int]$len, [string]$text) {
    # 先清零再按字段容量写满：magic 是 8 字节定长且不带结尾 NUL，
    # 版本/架构/日期等字符串由剩余零字节自然终止。
    for ($i = 0; $i -lt $len; $i++) { $buf[$off + $i] = 0 }
    $n = [Math]::Min($text.Length, $len)
    for ($i = 0; $i -lt $n; $i++) {
        $buf[$off + $i] = [byte][char]$text[$i]
    }
}

function Set-U32Field([byte[]]$buf, [int]$off, [uint32]$v) {
    $buf[$off]     = [byte]($v -band 0xFF)
    $buf[$off + 1] = [byte](($v -shr 8) -band 0xFF)
    $buf[$off + 2] = [byte](($v -shr 16) -band 0xFF)
    $buf[$off + 3] = [byte](($v -shr 24) -band 0xFF)
}

function New-VersionBlockFile([string]$path, [string]$version, [string]$arch,
                              [string]$build, [uint32]$imageSectors,
                              [uint32]$kernelSectors) {
    $buf = New-Object byte[] 512
    Set-AsciiField $buf 0 8 'SLYVER01'
    Set-AsciiField $buf 8 24 $version
    Set-AsciiField $buf 32 12 $arch
    Set-AsciiField $buf 44 24 $build
    Set-U32Field $buf 68 ([uint32]1)
    Set-U32Field $buf 72 $imageSectors
    Set-U32Field $buf 76 $kernelSectors
    Set-U32Field $buf 80 ([uint32]0)
    Set-U32Field $buf 508 (Get-Crc32 $buf 0 508)
    [IO.File]::WriteAllBytes($path, $buf)
}

# 创建稀疏镜像：先标记 sparse，再 SetLength。
# 这样 512GB 的"地狱盘"在磁盘上只占用实际写入的几十 MB。
function New-SparseImage($path, [int64]$bytes) {
    if ((Test-Path -LiteralPath $path) -and ((Get-Item -LiteralPath $path).Length -eq $bytes)) {
        return
    }
    Remove-Item $path -ErrorAction SilentlyContinue
    # 镜像被重建时文件系统区域为空：清掉增量标记，强制 mkfs2 重新格式化。
    $fsStampNow = "$bld\.fsstamp"
    if (Test-Path -LiteralPath $fsStampNow) { Remove-Item -LiteralPath $fsStampNow -Force }
    $fs = [IO.File]::Create($path)
    $fs.Close()
    & fsutil sparse setflag $path 2>$null | Out-Null
    $fs = [IO.File]::Open($path, [IO.FileMode]::Open, [IO.FileAccess]::ReadWrite)
    $fs.SetLength($bytes)
    $fs.Close()
}

function Build-IdeImg($outPath, $pmBin, $kernelBin) {
    New-SparseImage $outPath ([int64]$IDE_SECTORS * 512)
    Write-Sector "$bld\boot.bin"   $outPath $SECTOR_BOOT
    Write-Sector "$bld\stage2.bin" $outPath $SECTOR_STAGE2
    Write-Sector $pmBin             $outPath $SECTOR_PM
    Write-Sector $kernelBin         $outPath $SECTOR_KERNEL
    if (Test-Path "$bld\slyzfs2.slys") {
        Write-Sector "$bld\slyzfs2.slys" $outPath $SECTOR_MODULE
    }
}

Write-Host '===== compile ====='

& $nasm -f bin -o "$bld\stage2.bin" "src\boot\stage2.asm" 2>&1 | Out-Null
& $nasm -f elf64 -o "$bld\entry64.o" "src\boot\entry64.asm" 2>&1
if (!(Test-Path "$bld\entry64.o")) {
    Write-Host '  NASM FAILED (entry64)' -ForegroundColor Red
    exit 1
}

# AP 启动引导：16 位实模式 -> 32 位 -> 64 位，作为内核 .text 的一部分，
# 运行时由 smp.c 复制到 0x7000 再发 SIPI。
& $nasm -f elf64 -o "$bld\ap_tramp.o" "src\boot\ap_tramp.asm" 2>&1
if (!(Test-Path "$bld\ap_tramp.o")) {
    Write-Host '  NASM FAILED (ap_tramp)' -ForegroundColor Red
    exit 1
}

# ring3 入口 / 系统调用 / 异常桩（进程地址空间，Phase 0/1）
& $nasm -f elf64 -o "$bld\usermode.o" "src\kernel\usermode.asm" 2>&1
if (!(Test-Path "$bld\usermode.o")) {
    Write-Host '  NASM FAILED (usermode)' -ForegroundColor Red
    exit 1
}
# pm.asm 需要内核扇区数，等 kernel.bin 生成后再汇编（见下方）

$stage2Size = (Get-Item "$bld\stage2.bin").Length
if ($stage2Size -ne 2048) {
    Write-Host ("  STAGE2 SIZE: {0}B (expected 2048B)" -f $stage2Size) -ForegroundColor Red
    exit 1
}

# ---- 内嵌 Ubuntu Mono（所有构建） ----
# 全新安装的系统文件系统是空的，没有 system\fonts 下的 TTF；如果只有
# 调试版内嵌字体会导致安装后 SlyerType 关闭、文字回退点阵（"狗啃字"）。
# 因此发布版同样把字体作为只读资源链接进内核（205KB）。
$fontEmbedObj = @()
Copy-Item 'fonts\ubuntu-mono\UbuntuMono-Regular.ttf' "$bld\stfont.bin" -Force
& $x64objcopy -I binary -O elf64-x86-64 -B i386:x86-64 `
    --rename-section '.data=.rodata,alloc,load,readonly,data,contents' `
    --redefine-sym '_binary_build_stfont_bin_start=slyertype_embedded_ttf' `
    --redefine-sym '_binary_build_stfont_bin_end=slyertype_embedded_ttf_end' `
    "$bld\stfont.bin" "$bld\font_embed.o" 2>&1 | Out-Null
if (!(Test-Path "$bld\font_embed.o")) {
    Write-Host '  FONT EMBED FAILED' -ForegroundColor Red
    exit 1
}
$fontEmbedObj = @("$bld\font_embed.o")
Write-Host '  embedded Ubuntu Mono (all builds)'

# ---- 内嵌 ring3 演示镜像 ----
# 用户程序是扁平二进制，加载到 USER_BASE（0x400000000000）。
# 用 objcopy 变成 .rodata 目标文件，C 侧直接引用符号，
# 避免在源码里维护一大段机器码数组。
$userBlobNames = @('userdemo', 'schedspin', 'schedtalk')
foreach ($blobName in $userBlobNames) {
    $bin = "$bld\$blobName.bin"
    $obj = "$bld\${blobName}_blob.o"
    & $nasm -f bin -o $bin "src\user\$blobName.asm" 2>&1
    if (!(Test-Path $bin)) {
        Write-Host ("  NASM FAILED ({0})" -f $blobName) -ForegroundColor Red
        exit 1
    }
    & $x64objcopy -I binary -O elf64-x86-64 -B i386:x86-64 `
        --rename-section '.data=.rodata,alloc,load,readonly,data,contents' `
        --redefine-sym "_binary_build_${blobName}_bin_start=${blobName}_blob" `
        --redefine-sym "_binary_build_${blobName}_bin_end=${blobName}_blob_end" `
        $bin $obj 2>&1 | Out-Null
    if (!(Test-Path $obj)) {
        Write-Host ("  USER BLOB EMBED FAILED ({0})" -f $blobName) -ForegroundColor Red
        exit 1
    }
    Write-Host ("  embedded {0}.bin ({1} bytes)" -f $blobName, (Get-Item $bin).Length)
}

# ---- Ring3 常驻服务宿主（slyzd） ----
# 宿主把 SlyzVM3 解释器编译进用户态程序，加载到 USER_BASE 后运行
# system\services\webdav.slyz3。镜像前加 32 字节 SaylterServiceHeader，
# 与 src\include\saylter_syscall.h 的定义保持一致。
$svcCflags = @(
    '-ffreestanding', '-nostdlib', '-m64', '-mcmodel=large',
    '-fno-pic', '-fno-pie', '-fno-builtin', '-fno-stack-protector',
    '-mno-red-zone', '-mno-sse', '-mno-sse2', '-mno-mmx', '-mno-3dnow',
    '-fno-exceptions', '-fno-asynchronous-unwind-tables', '-fno-unwind-tables',
    '-O2', '-Isrc\include', '-Isrc\kernel'
)
$svcBuildFailed = $false
& $x64gcc @svcCflags -c -o "$bld\slyzd_host.o" 'src\user\slyzd.c' 2>&1 | ForEach-Object { Write-Host $_ }
if (!(Test-Path "$bld\slyzd_host.o")) { $svcBuildFailed = $true }
& $x64gcc @svcCflags -c -o "$bld\slyzvm3_user.o" 'src\kernel\slyzvm3.c' 2>&1 | ForEach-Object { Write-Host $_ }
if (!(Test-Path "$bld\slyzvm3_user.o")) { $svcBuildFailed = $true }
if ($svcBuildFailed) {
    Write-Host '  RING3 SERVICE HOST COMPILE FAILED' -ForegroundColor Red
    exit 1
}

$svcElf = "$bld\slyzd.elf"
$svcRaw = "$bld\slyzd.raw.bin"
& $x64gcc '-nostdlib', '-m64', '-no-pie', '-Wl,--build-id=none' `
    '-T', 'src\user\slyzd.ld' `
    -o $svcElf "$bld\slyzd_host.o" "$bld\slyzvm3_user.o" 2>&1 | ForEach-Object { Write-Host $_ }
if (!(Test-Path $svcElf)) {
    Write-Host '  RING3 SERVICE HOST LINK FAILED' -ForegroundColor Red
    exit 1
}
& $x64objcopy -O binary $svcElf $svcRaw 2>&1 | Out-Null
if (!(Test-Path $svcRaw)) {
    Write-Host '  RING3 SERVICE HOST OBJCOPY FAILED' -ForegroundColor Red
    exit 1
}

$svcSyms = @{}
foreach ($line in (& $x64nm $svcElf)) {
    if ($line -match '^([0-9A-Fa-f]+)\s+\S\s+(\S+)$') {
        $svcSyms[$Matches[2]] = [Convert]::ToUInt64($Matches[1], 16)
    }
}
foreach ($sym in @('_start', '__bss_start', '__bss_end')) {
    if (-not $svcSyms.ContainsKey($sym)) {
        Write-Host ("  RING3 SERVICE HOST MISSING SYMBOL: {0}" -f $sym) -ForegroundColor Red
        exit 1
    }
}
$svcLoad = [Convert]::ToUInt64('400000000000', 16)
$svcImageSize = (Get-Item $svcRaw).Length
$svcEntryOff = $svcSyms['_start'] - $svcLoad
$svcBssSize = $svcSyms['__bss_end'] - $svcSyms['__bss_start']
if ($svcSyms['_start'] -lt $svcLoad -or $svcEntryOff -ge $svcImageSize) {
    Write-Host '  RING3 SERVICE HOST ENTRY OUT OF RANGE' -ForegroundColor Red
    exit 1
}
if ($svcImageSize -gt ($svcSyms['__bss_start'] - $svcLoad)) {
    Write-Host '  RING3 SERVICE HOST IMAGE CROSSES BSS' -ForegroundColor Red
    exit 1
}

$svcPacked = "$bld\slyzd.bin"
$rawBytes = [System.IO.File]::ReadAllBytes((Resolve-Path $svcRaw).Path)
$hdr = New-Object byte[] 40
$magic = [System.Text.Encoding]::ASCII.GetBytes('SLYZSVC1')
[Array]::Copy($magic, 0, $hdr, 0, 8)
[Array]::Copy([BitConverter]::GetBytes([uint32]1), 0, $hdr, 8, 4)
[Array]::Copy([BitConverter]::GetBytes([uint32]40), 0, $hdr, 12, 4)
[Array]::Copy([BitConverter]::GetBytes([uint64]0x400000000000), 0, $hdr, 16, 8)
[Array]::Copy([BitConverter]::GetBytes([uint32]$svcImageSize), 0, $hdr, 24, 4)
[Array]::Copy([BitConverter]::GetBytes([uint32]$svcBssSize), 0, $hdr, 28, 4)
[Array]::Copy([BitConverter]::GetBytes([uint32]$svcEntryOff), 0, $hdr, 32, 4)
[Array]::Copy([BitConverter]::GetBytes([uint32]0), 0, $hdr, 36, 4)
$svcOut = New-Object byte[] (40 + $rawBytes.Length)
[Array]::Copy($hdr, 0, $svcOut, 0, 40)
[Array]::Copy($rawBytes, 0, $svcOut, 40, $rawBytes.Length)
[System.IO.File]::WriteAllBytes((Join-Path (Get-Location) $svcPacked), $svcOut)

& $x64objcopy -I binary -O elf64-x86-64 -B i386:x86-64 `
    --rename-section '.data=.rodata,alloc,load,readonly,data,contents' `
    --redefine-sym "_binary_build_slyzd_bin_start=slyzd_blob" `
    --redefine-sym "_binary_build_slyzd_bin_end=slyzd_blob_end" `
    $svcPacked "$bld\slyzd_blob.o" 2>&1 | Out-Null
if (!(Test-Path "$bld\slyzd_blob.o")) {
    Write-Host '  RING3 SERVICE HOST EMBED FAILED' -ForegroundColor Red
    exit 1
}
Write-Host ("  OK slyzd service host (image {0}, bss {1}, entry +0x{2:X})" -f `
            $svcImageSize, $svcBssSize, $svcEntryOff)

# ---- Ring3 远程控制被控端（rcd） ----
# 被控端把 TLS 1.3 PSK、画面采集、差分编码全部放在 ring 3；
# 内核只提供只读屏幕映射、输入注入与 kickall 计数。镜像同样
# 加 40 字节 SaylterServiceHeader，加载到 USER_BASE。
$rcdSources = @(
    @{ Src = 'src\user\rcd.c';        Obj = "$bld\rcd_main.o" },
    @{ Src = 'src\user\remote_tls.c'; Obj = "$bld\rcd_tls.o" },
    @{ Src = 'src\user\rcd_screen.c'; Obj = "$bld\rcd_screen.o" },
    @{ Src = 'src\kernel\crypto.c';   Obj = "$bld\rcd_crypto.o" }
)
$rcdObjs = @()
$rcdBuildFailed = $false
foreach ($item in $rcdSources) {
    & $x64gcc @svcCflags -c -o $item.Obj $item.Src 2>&1 | ForEach-Object { Write-Host $_ }
    if (!(Test-Path $item.Obj)) { $rcdBuildFailed = $true }
    $rcdObjs += $item.Obj
}
if ($rcdBuildFailed) {
    Write-Host '  REMOTE CONTROL DAEMON COMPILE FAILED' -ForegroundColor Red
    exit 1
}

$rcdElf = "$bld\rcd.elf"
$rcdRaw = "$bld\rcd.raw.bin"
& $x64gcc '-nostdlib', '-m64', '-no-pie', '-Wl,--build-id=none' `
    '-T', 'src\user\rcd.ld' `
    -o $rcdElf @rcdObjs 2>&1 | ForEach-Object { Write-Host $_ }
if (!(Test-Path $rcdElf)) {
    Write-Host '  REMOTE CONTROL DAEMON LINK FAILED' -ForegroundColor Red
    exit 1
}
& $x64objcopy -O binary $rcdElf $rcdRaw 2>&1 | Out-Null
if (!(Test-Path $rcdRaw)) {
    Write-Host '  REMOTE CONTROL DAEMON OBJCOPY FAILED' -ForegroundColor Red
    exit 1
}

$rcdSyms = @{}
foreach ($line in (& $x64nm $rcdElf)) {
    if ($line -match '^([0-9A-Fa-f]+)\s+\S\s+(\S+)$') {
        $rcdSyms[$Matches[2]] = [Convert]::ToUInt64($Matches[1], 16)
    }
}
foreach ($sym in @('_start', '__bss_start', '__bss_end')) {
    if (-not $rcdSyms.ContainsKey($sym)) {
        Write-Host ("  REMOTE CONTROL DAEMON MISSING SYMBOL: {0}" -f $sym) -ForegroundColor Red
        exit 1
    }
}
$rcdLoad = [Convert]::ToUInt64('400000000000', 16)
$rcdImageSize = (Get-Item $rcdRaw).Length
$rcdEntryOff = $rcdSyms['_start'] - $rcdLoad
$rcdBssSize = $rcdSyms['__bss_end'] - $rcdSyms['__bss_start']
if ($rcdSyms['_start'] -lt $rcdLoad -or $rcdEntryOff -ge $rcdImageSize) {
    Write-Host '  REMOTE CONTROL DAEMON ENTRY OUT OF RANGE' -ForegroundColor Red
    exit 1
}
if ($rcdImageSize -gt ($rcdSyms['__bss_start'] - $rcdLoad)) {
    Write-Host '  REMOTE CONTROL DAEMON IMAGE CROSSES BSS' -ForegroundColor Red
    exit 1
}

$rcdPacked = "$bld\rcd.bin"
$rcdRawBytes = [System.IO.File]::ReadAllBytes((Resolve-Path $rcdRaw).Path)
$rcdHdr = New-Object byte[] 40
$rcdMagic = [System.Text.Encoding]::ASCII.GetBytes('SLYZSVC1')
[Array]::Copy($rcdMagic, 0, $rcdHdr, 0, 8)
[Array]::Copy([BitConverter]::GetBytes([uint32]1), 0, $rcdHdr, 8, 4)
[Array]::Copy([BitConverter]::GetBytes([uint32]40), 0, $rcdHdr, 12, 4)
[Array]::Copy([BitConverter]::GetBytes([uint64]0x400000000000), 0, $rcdHdr, 16, 8)
[Array]::Copy([BitConverter]::GetBytes([uint32]$rcdImageSize), 0, $rcdHdr, 24, 4)
[Array]::Copy([BitConverter]::GetBytes([uint32]$rcdBssSize), 0, $rcdHdr, 28, 4)
[Array]::Copy([BitConverter]::GetBytes([uint32]$rcdEntryOff), 0, $rcdHdr, 32, 4)
[Array]::Copy([BitConverter]::GetBytes([uint32]0), 0, $rcdHdr, 36, 4)
$rcdOut = New-Object byte[] (40 + $rcdRawBytes.Length)
[Array]::Copy($rcdHdr, 0, $rcdOut, 0, 40)
[Array]::Copy($rcdRawBytes, 0, $rcdOut, 40, $rcdRawBytes.Length)
[System.IO.File]::WriteAllBytes((Join-Path (Get-Location) $rcdPacked), $rcdOut)

& $x64objcopy -I binary -O elf64-x86-64 -B i386:x86-64 `
    --rename-section '.data=.rodata,alloc,load,readonly,data,contents' `
    --redefine-sym "_binary_build_rcd_bin_start=rcd_blob" `
    --redefine-sym "_binary_build_rcd_bin_end=rcd_blob_end" `
    $rcdPacked "$bld\rcd_blob.o" 2>&1 | Out-Null
if (!(Test-Path "$bld\rcd_blob.o")) {
    Write-Host '  REMOTE CONTROL DAEMON EMBED FAILED' -ForegroundColor Red
    exit 1
}
Write-Host ("  OK rcd remote daemon (image {0}, bss {1}, entry +0x{2:X})" -f `
            $rcdImageSize, $rcdBssSize, $rcdEntryOff)

# ---- Ring3 静态网站服务（sited，Pro） ----
$siteSources = @(
    @{ Src = 'src\user\sited.c';      Obj = "$bld\sited_main.o" },
    @{ Src = 'src\user\site_pem.c';   Obj = "$bld\sited_pem.o" },
    @{ Src = 'src\user\remote_tls.c'; Obj = "$bld\sited_tls.o" },
    @{ Src = 'src\kernel\crypto.c';   Obj = "$bld\sited_crypto.o" }
)
$siteCflags = @($svcCflags | Where-Object { $_ -ne '-O2' }) +
    @('-Os', '-flto', '-ffunction-sections', '-fdata-sections',
      '-DSITE_TLS_CERT', '-DSITE_TLS_X25519_ONLY')
$siteObjs = @()
$siteBuildFailed = $false
foreach ($item in $siteSources) {
    & $x64gcc @siteCflags -c -o $item.Obj $item.Src 2>&1 | ForEach-Object { Write-Host $_ }
    if (!(Test-Path $item.Obj)) { $siteBuildFailed = $true }
    $siteObjs += $item.Obj
}
if ($siteBuildFailed) {
    Write-Host '  SITE DAEMON COMPILE FAILED' -ForegroundColor Red
    exit 1
}

$siteElf = "$bld\sited.elf"
$siteRaw = "$bld\sited.raw.bin"
& $x64gcc '-nostdlib', '-m64', '-no-pie', '-Wl,--build-id=none' `
    '-flto', '-Wl,--gc-sections' `
    '-T', 'src\user\sited.ld' `
    -o $siteElf @siteObjs 2>&1 | ForEach-Object { Write-Host $_ }
if (!(Test-Path $siteElf)) {
    Write-Host '  SITE DAEMON LINK FAILED' -ForegroundColor Red
    exit 1
}
& $x64objcopy -O binary $siteElf $siteRaw 2>&1 | Out-Null

$siteSyms = @{}
foreach ($line in (& $x64nm $siteElf)) {
    if ($line -match '^([0-9A-Fa-f]+)\s+\S\s+(\S+)$') {
        $siteSyms[$Matches[2]] = [Convert]::ToUInt64($Matches[1], 16)
    }
}
foreach ($sym in @('_start', '__bss_start', '__bss_end')) {
    if (-not $siteSyms.ContainsKey($sym)) {
        Write-Host ("  SITE DAEMON MISSING SYMBOL: {0}" -f $sym) -ForegroundColor Red
        exit 1
    }
}
$siteLoad = [Convert]::ToUInt64('400000000000', 16)
$siteImageSize = (Get-Item $siteRaw).Length
$siteEntryOff = $siteSyms['_start'] - $siteLoad
$siteBssSize = $siteSyms['__bss_end'] - $siteSyms['__bss_start']
if ($siteSyms['_start'] -lt $siteLoad -or $siteEntryOff -ge $siteImageSize) {
    Write-Host '  SITE DAEMON ENTRY OUT OF RANGE' -ForegroundColor Red
    exit 1
}

$sitePacked = "$bld\sited.bin"
$siteRawBytes = [System.IO.File]::ReadAllBytes((Resolve-Path $siteRaw).Path)
$siteHdr = New-Object byte[] 40
[Array]::Copy([System.Text.Encoding]::ASCII.GetBytes('SLYZSVC1'), 0, $siteHdr, 0, 8)
[Array]::Copy([BitConverter]::GetBytes([uint32]1), 0, $siteHdr, 8, 4)
[Array]::Copy([BitConverter]::GetBytes([uint32]40), 0, $siteHdr, 12, 4)
[Array]::Copy([BitConverter]::GetBytes([uint64]0x400000000000), 0, $siteHdr, 16, 8)
[Array]::Copy([BitConverter]::GetBytes([uint32]$siteImageSize), 0, $siteHdr, 24, 4)
[Array]::Copy([BitConverter]::GetBytes([uint32]$siteBssSize), 0, $siteHdr, 28, 4)
[Array]::Copy([BitConverter]::GetBytes([uint32]$siteEntryOff), 0, $siteHdr, 32, 4)
$siteOut = New-Object byte[] (40 + $siteRawBytes.Length)
[Array]::Copy($siteHdr, 0, $siteOut, 0, 40)
[Array]::Copy($siteRawBytes, 0, $siteOut, 40, $siteRawBytes.Length)
[System.IO.File]::WriteAllBytes((Join-Path (Get-Location) $sitePacked), $siteOut)

& $x64objcopy -I binary -O elf64-x86-64 -B i386:x86-64 `
    --rename-section '.data=.rodata,alloc,load,readonly,data,contents' `
    --redefine-sym "_binary_build_sited_bin_start=sited_blob" `
    --redefine-sym "_binary_build_sited_bin_end=sited_blob_end" `
    $sitePacked "$bld\sited_blob.o" 2>&1 | Out-Null
if (!(Test-Path "$bld\sited_blob.o")) {
    Write-Host '  SITE DAEMON EMBED FAILED' -ForegroundColor Red
    exit 1
}
Write-Host ("  OK sited static site (image {0}, bss {1}, entry +0x{2:X})" -f `
            $siteImageSize, $siteBssSize, $siteEntryOff)

# ---- Windows PE64 运行时 shim + 示例 exe（EXE 兼容 Phase 1） ----
# peruntime.dll 是用户态 libc/kernel32 的替身，固定加载到 0x400001000000；
# 内核通过导出表把 exe 的导入符号绑定到它。示例 exe 用同一套 ucrt64
# gcc 正常编译（带 CRT），用来验证"Windows 编译的简易程序直接可跑"。
$peShim = "$bld\peruntime.dll"
$peShimLog = & $gcc '-O2' '-shared' '-nostdlib' '-mno-red-zone' `
    '-fno-builtin' '-fno-stack-protector' '-fno-asynchronous-unwind-tables' '-fno-ident' `
    '-Isrc\include' '-Wl,--image-base,0x400001000000' `
    '-Wl,--export-all-symbols' '-Wl,--entry,pe_shim_start' `
    '-o' $peShim 'src\user\peruntime.c' 2>&1
if ($LASTEXITCODE -ne 0 -or !(Test-Path $peShim)) {
    Write-Host '  PE RUNTIME BUILD FAILED' -ForegroundColor Red
    $peShimLog | Select-Object -Last 20 | ForEach-Object { Write-Host "    $_" }
    exit 1
}
Write-Host ("  OK peruntime.dll ({0} bytes)" -f (Get-Item $peShim).Length)

$peHello = "$bld\pehello.exe"
$peHelloLog = & $gcc '-O2' '-o' $peHello 'samples\pe\hello.c' 2>&1
if (!(Test-Path $peHello)) {
    Write-Host '  PE SAMPLE BUILD FAILED' -ForegroundColor Red
    $peHelloLog | Select-Object -Last 20 | ForEach-Object { Write-Host "    $_" }
    exit 1
}
Write-Host ("  OK pehello.exe ({0} bytes)" -f (Get-Item $peHello).Length)

$peClock = "$bld\peclock.exe"
$peClockLog = & $gcc '-O2' '-o' $peClock 'samples\pe\clock.c' 2>&1
if (!(Test-Path $peClock)) {
    Write-Host '  PE CLOCK BUILD FAILED' -ForegroundColor Red
    $peClockLog | Select-Object -Last 20 | ForEach-Object { Write-Host "    $_" }
    exit 1
}
Write-Host ("  OK peclock.exe ({0} bytes)" -f (Get-Item $peClock).Length)

$peCrash = "$bld\pecrash.exe"
$peCrashLog = & $gcc '-O2' '-o' $peCrash 'samples\pe\crash.c' 2>&1
if (!(Test-Path $peCrash)) {
    Write-Host '  PE CRASH SAMPLE BUILD FAILED' -ForegroundColor Red
    $peCrashLog | Select-Object -Last 20 | ForEach-Object { Write-Host "    $_" }
    exit 1
}
Write-Host ("  OK pecrash.exe ({0} bytes)" -f (Get-Item $peCrash).Length)

$peReg = "$bld\peregtest.exe"
$peRegLog = & $gcc '-O2' '-o' $peReg 'samples\pe\regtest.c' 2>&1
if (!(Test-Path $peReg)) {
    Write-Host '  PE REGISTRY SAMPLE BUILD FAILED' -ForegroundColor Red
    $peRegLog | Select-Object -Last 20 | ForEach-Object { Write-Host "    $_" }
    exit 1
}
Write-Host ("  OK peregtest.exe ({0} bytes)" -f (Get-Item $peReg).Length)

foreach ($pair in @(@('peruntime_pe', 'peruntime.dll'), @('pehello', 'pehello.exe'))) {
    $sym = $pair[0]
    $file = "$bld\$($pair[1])"
    $obj = "$bld\${sym}_blob.o"
    $symBase = ("build\$($pair[1])" -replace '[^A-Za-z0-9]', '_')
    & $x64objcopy -I binary -O elf64-x86-64 -B i386:x86-64 `
        --rename-section '.data=.rodata,alloc,load,readonly,data,contents' `
        --redefine-sym "_binary_${symBase}_start=${sym}_blob" `
        --redefine-sym "_binary_${symBase}_end=${sym}_blob_end" `
        $file $obj 2>&1 | Out-Null
    if (!(Test-Path $obj)) {
        Write-Host ("  PE BLOB EMBED FAILED ({0})" -f $sym) -ForegroundColor Red
        exit 1
    }
}

# ============================================================
# 增量编译
# ------------------------------------------------------------
# 只有"源文件比 .o 新"或"公共头文件比 .o 新"才重新编译。
# 公共头文件的修改会让所有内核对象失效；build.ps1 自身改动也
# 视为依赖变化（编译参数可能变了）。
# 调试/发布模式共用 build 目录，模式切换时强制全量，避免把
# -DSAYLTER_DEBUG 的对象混进发布镜像。
# ============================================================
$buildMode = if ($Crazy) { 'crazy' } elseif ($Debug) { 'debug' } else { 'release' }
$modeFile = "$bld\.buildmode"
$forceAll = $true
if (Test-Path $modeFile) {
    $oldMode = (Get-Content -LiteralPath $modeFile -Raw -ErrorAction SilentlyContinue)
    if ($oldMode -and $oldMode.Trim() -eq $buildMode) { $forceAll = $false }
}
Set-Content -LiteralPath $modeFile -Value $buildMode -NoNewline

# 交叉工具链标识：从 ucrt64(PE) 切到 x86_64-elf 后旧对象全部不可复用。
# 这里只清掉带独立增量逻辑的目录；内核对象由 $forceAll 强制重编。
$toolchainStamp = 'x86_64-elf-gcc15.2-msabi + i686-elf-gcc15.2'
$tcFile = "$bld\.toolchain"
$tcOld = ''
if (Test-Path $tcFile) {
    $tcOld = (Get-Content -LiteralPath $tcFile -Raw -ErrorAction SilentlyContinue)
    if ($tcOld) { $tcOld = $tcOld.Trim() }
}
if ($tcOld -ne $toolchainStamp) {
    $forceAll = $true
    Remove-Item "$bld\acpica" -Recurse -Force -ErrorAction SilentlyContinue
    Remove-Item "$bld\driver" -Recurse -Force -ErrorAction SilentlyContinue
    Remove-Item "$bld\vizcormin" -Recurse -Force -ErrorAction SilentlyContinue
    Set-Content -LiteralPath $tcFile -Value $toolchainStamp -NoNewline
}

$depStamp = (Get-Item 'build.ps1').LastWriteTime
foreach ($h in @(Get-ChildItem 'src\include' -File -Filter *.h) +
               @(Get-ChildItem 'src\kernel' -File -Filter *.h) +
               @(Get-ChildItem 'src\fs' -File -Filter *.h)) {
    if ($h.LastWriteTime -gt $depStamp) { $depStamp = $h.LastWriteTime }
}

function Need-Compile([string]$obj, [string]$src) {
    if ($script:forceAll) { return $true }
    if (!(Test-Path $obj)) { return $true }
    $o = (Get-Item $obj).LastWriteTime
    if ($o -lt $script:depStamp) { return $true }
    if ((Get-Item $src).LastWriteTime -gt $o) { return $true }
    return $false
}

function Build-CFile([string]$obj, [string]$src, [string[]]$flags, [string]$label) {
    if (!(Need-Compile $obj $src)) { return }
    $out = & $x64gcc @flags -c -o $obj $src 2>&1
    if ($LASTEXITCODE -ne 0) {
        Write-Host ("  COMPILE FAILED: {0}" -f $label) -ForegroundColor Red
        $out | Select-Object -Last 20 | ForEach-Object { Write-Host "    $_" }
        exit 1
    }
}

# 构建产物（exe / .slyz / .slys）是否需要重做：产物比全部输入新才跳过。
function Need-BuildFile([string]$out, [string[]]$srcs) {
    if ($script:forceAll) { return $true }
    if (!(Test-Path -LiteralPath $out)) { return $true }
    $o = (Get-Item -LiteralPath $out).LastWriteTime
    if ($o -lt $script:depStamp) { return $true }
    foreach ($s in $srcs) {
        if (!(Test-Path -LiteralPath $s)) { return $true }
        if ((Get-Item -LiteralPath $s).LastWriteTime -gt $o) { return $true }
    }
    return $false
}

foreach ($f in @('keyboard','mouse','font16x32','reboot','acpi','sha256','auth','slyzvm','mem','task','bsod','system_cfg','lang','apic','smp','vm','cpu','process','unicode','ime','ime_pinyin','ime_words','font_cjk','slys','nvme','pe','sysreg','img_src','slyzfs_ro')) {
    Build-CFile "$bld\$f.o" "src\kernel\$f.c" $cfArgs $f
}
foreach ($f in @('tty','ui','html','image','inflate','png_dec','jpeg_dec','audio','crypto','x509','tls','net','slyzvm3','slyz3_tty','slyzui','gpu','usb_msc','ehci_msc','ahci','blk','slyertype','sfont','debug')) {
    Build-CFile "$bld\$f.o" "src\kernel\$f.c" $cfFastArgs $f
}
# 含浮点的文件：SSE2 允许 XMM 传参/返回值（见 $cfFastFp 注释）
foreach ($f in @('svg_dec','mp3','js_value','js_lex','js_parse','js_exec','js_builtin','js_builtin2','js_regex','js_dom')) {
    Build-CFile "$bld\$f.o" "src\kernel\$f.c" $cfFastFpArgs $f
}
Build-CFile "$bld\faultlab.o" "src\kernel\faultlab.c" $cfFpArgs 'faultlab'
foreach ($f in @('kernel','shell')) {
    Build-CFile "$bld\$f.o" "src\kernel\$f.c" $cfVbeArgs $f
}
foreach ($f in @('editor','netcmds','sfc','install_core','install_text','install_region','install_marker')) {
    Build-CFile "$bld\$f.o" "src\kernel\$f.c" ($cfArgs + '-Os') $f
}
Build-CFile "$bld\vbe.o" "src\kernel\vbe.c" $cfVbeFastSseArgs 'vbe'
# gui.c 是整套图形会话（启动页/登录/桌面/文件管理器/编辑器），
# 绘制循环在 -O2 下才不至于让打字与窗口拖动明显掉帧。
foreach ($f in @('gui_core','gui_dwm','gui_taskbar','gui_dialog','gui','gui_install')) {
    Build-CFile "$bld\$f.o" "src\kernel\$f.c" $cfVbeFastArgs $f
}

# SLYZ 应用宿主：每帧执行虚拟机指令并绘制窗口内容区，
# 同样放在绘制热路径，使用 -O2 编译。
Build-CFile "$bld\gui_slyz.o" "src\kernel\gui_slyz.c" $cfVbeFastArgs 'gui_slyz'
Build-CFile "$bld\slyzfs2_bridge.o" "src\fs\slyzfs2_bridge.c" $cfArgs 'slyzfs2_bridge'
Build-CFile "$bld\vdisk.o" "src\kernel\vdisk.c" ($cfArgs + '-Os') 'vdisk'



# ============================================================
# ACPICA（AML 解释器）
# ------------------------------------------------------------
# -D__SAYLTEROS__ 让 platform/acenv.h 选中 acsaylter.h（项目自有平台头）
# 编译用 -O2：解释器是热路径，且 -O2 往往比 -O0 的产物更小
# ============================================================
$acpicaInc = 'third_party\acpica\source\include'
$acpicaSrcDir = 'third_party\acpica\source\components'
$acpicaCf = $cf + ' -D__SAYLTEROS__ -I' + $acpicaInc + ' -O2'
$acpicaArgs = $acpicaCf.Split(' ')

if (!(Test-Path "$bld\acpica")) { New-Item -ItemType Directory -Path "$bld\acpica" | Out-Null }

& $x64gcc $acpicaArgs -c -o "$bld\acpica_osl.o" "src\kernel\acpica_osl.c" 2>&1
Build-CFile "$bld\acpica_glue.o" "src\kernel\acpica_glue.c" $acpicaArgs 'acpica_glue'
# I2C HID 触控板驱动需要 ACPICA 头（_CRS/_DSM 解析）
Build-CFile "$bld\i2c_tp.o" "src\kernel\i2c_tp.c" $acpicaArgs 'i2c_tp'
if (!(Test-Path "$bld\acpica_osl.o") -or !(Test-Path "$bld\acpica_glue.o") -or
    !(Test-Path "$bld\i2c_tp.o")) {
    Write-Host '  ACPICA GLUE COMPILE FAILED' -ForegroundColor Red
    exit 1
}

$acpicaBase = (Resolve-Path $acpicaSrcDir).Path
$acpicaObjs = @()
$acpicaFailed = 0
# rsdump.c 引用 rsdumpinfo.c 里的调试用描述表，而后者整体包在
# ACPI_DEBUG_OUTPUT/DISASSEMBLER/DEBUGGER 条件里；未开调试时无法编译。
# 它只服务 debugger 的资源转储，解释器不需要。
$acpicaSkip = @('rsdump.c')
foreach ($src in (Get-ChildItem $acpicaSrcDir -Recurse -Filter *.c)) {
    if ($acpicaSkip -contains $src.Name) { continue }
    $rel = $src.FullName.Substring($acpicaBase.Length + 1)
    $objName = ($rel -replace '[\\/]', '_' -replace '\.c$', '.o')
    $obj = "$bld\acpica\$objName"
    # 增量编译：.o 比源文件新就跳过（改 ACPICA 头文件时请删掉 build\acpica）
    if ((Test-Path $obj) -and ((Get-Item $obj).LastWriteTime -gt $src.LastWriteTime)) {
        $acpicaObjs += $obj
        continue
    }
    $out = & $x64gcc $acpicaArgs -c -o $obj $src.FullName 2>&1
    if (!(Test-Path $obj)) {
        Write-Host "  ACPICA COMPILE FAILED: $rel" -ForegroundColor Red
        $out | Select-Object -Last 15 | ForEach-Object { Write-Host "    $_" }
        $acpicaFailed = 1
        break
    }
    $acpicaObjs += $obj
}
if ($acpicaFailed) {
    exit 1
}
Write-Host ("  ACPICA objects: {0}" -f $acpicaObjs.Count)

foreach ($o in @('entry64','tty','keyboard','mouse','vbe','shell','font16x32','kernel','reboot','editor','ui','html','image','audio','crypto','x509','tls','slys','acpi','sha256','auth','slyzvm','slyzvm3','slyzui','mem','task','bsod','net','netcmds','system_cfg','lang','apic','smp','vm','cpu','process','usermode','gui','gui_slyz','unicode','ime','ime_pinyin','ime_words','font_cjk','faultlab','slyzfs2_bridge','gpu','usb_msc','ehci_msc','ahci','nvme','blk','slyertype','debug','install_marker','install_core','install_text','install_region','gui_install')) {
    if (!(Test-Path "$bld\$o.o")) {
        Write-Host "  COMPILE FAILED: build\$o.o was not produced" -ForegroundColor Red
        exit 1
    }
}

Write-Host '===== link ====='
# 真正的 x86_64-elf 链接：ELF 符号值就是 linker.ld 的 VMA
# （_start = 0x100000），不再需要 PE 的 --image-base=0 补丁。
$elfLinkArgs = @('-m64', '-mabi=ms', '-nostdlib', '-nostartfiles', '-static', '-no-pie',
                 '-Wl,--build-id=none', '-Wl,-z,max-page-size=0x1000')
& $x64gcc @elfLinkArgs -o "$bld\kernel.elf" `
    "$bld\entry64.o" "$bld\tty.o" "$bld\keyboard.o" "$bld\mouse.o" `
    "$bld\vbe.o" "$bld\shell.o" "$bld\font16x32.o" "$bld\kernel.o" "$bld\reboot.o" "$bld\editor.o" "$bld\ui.o" "$bld\html.o" "$bld\image.o" "$bld\inflate.o" "$bld\png_dec.o" "$bld\jpeg_dec.o" "$bld\svg_dec.o" "$bld\audio.o" "$bld\crypto.o" "$bld\x509.o" "$bld\tls.o" "$bld\slys.o" "$bld\slyz3_tty.o" "$bld\gui_core.o" "$bld\gui_dwm.o" "$bld\gui_taskbar.o" "$bld\gui_dialog.o" "$bld\gui.o" "$bld\gui_slyz.o" "$bld\acpi.o" `
    "$bld\apic.o" "$bld\smp.o" "$bld\ap_tramp.o" `
    "$bld\sha256.o" "$bld\auth.o" "$bld\slyzvm.o" "$bld\slyzvm3.o" "$bld\slyzui.o" "$bld\mem.o" "$bld\task.o" "$bld\bsod.o" "$bld\vm.o" "$bld\cpu.o" "$bld\process.o" "$bld\sysreg.o" "$bld\usermode.o" "$bld\userdemo_blob.o" "$bld\schedspin_blob.o" "$bld\schedtalk_blob.o" "$bld\slyzd_blob.o" "$bld\rcd_blob.o" "$bld\sited_blob.o" "$bld\pe.o" "$bld\peruntime_pe_blob.o" "$bld\pehello_blob.o" "$bld\faultlab.o" `
    "$bld\unicode.o" "$bld\ime.o" "$bld\ime_pinyin.o" "$bld\ime_words.o" "$bld\font_cjk.o" "$bld\slyertype.o" "$bld\sfont.o" "$bld\debug.o" `    "$bld\net.o" "$bld\netcmds.o" "$bld\system_cfg.o" "$bld\lang.o" `
    "$bld\slyzfs2_bridge.o" "$bld\vdisk.o" `
    "$bld\js_value.o" "$bld\js_lex.o" "$bld\js_parse.o" "$bld\js_exec.o" "$bld\js_builtin.o" "$bld\js_builtin2.o" "$bld\js_regex.o" "$bld\js_dom.o" `
    "$bld\acpica_osl.o" "$bld\acpica_glue.o" "$bld\i2c_tp.o" $acpicaObjs "$bld\gpu.o" "$bld\usb_msc.o" "$bld\ehci_msc.o" "$bld\ahci.o" "$bld\nvme.o" "$bld\blk.o" "$bld\install_marker.o" "$bld\install_core.o" "$bld\install_text.o" "$bld\install_region.o" "$bld\gui_install.o" "$bld\img_src.o" "$bld\slyzfs_ro.o" "$bld\sfc.o" $fontEmbedObj `
    -T linker.ld 2>&1 | ForEach-Object { Write-Host $_ }
if (!(Test-Path "$bld\kernel.elf")) {
    Write-Host '  LINK FAILED: build\kernel.elf was not produced' -ForegroundColor Red
    exit 1
}

# ---- 入口地址自检：内核必须落在 0x10000 ----
$nmOut = & $x64nm "$bld\kernel.elf"
$entryLine = @($nmOut | Where-Object { $_ -match '^[0-9A-Fa-f]+\s+T\s+_start\s*$' })
if ($entryLine.Count -eq 0) {
    Write-Host '  ENTRY CHECK FAILED: symbol _start not found' -ForegroundColor Red
    exit 1
}
$entryAddr = [Convert]::ToUInt64((($entryLine[0] -split '\s+') | Where-Object { $_ -ne '' })[0], 16)
if ($entryAddr -ne $KERNEL_BASE) {
    Write-Host ("  ENTRY CHECK FAILED: _start=0x{0:X} != 0x{1:X}" -f $entryAddr, $KERNEL_BASE) -ForegroundColor Red
    exit 1
}

& $x64objcopy -O binary "$bld\kernel.elf" "$bld\kernel.bin" 2>&1
if (!(Test-Path "$bld\kernel.bin")) {
    Write-Host '  OBJCOPY FAILED: build\kernel.bin was not produced' -ForegroundColor Red
    exit 1
}
$kernelBytes = (Get-Item "$bld\kernel.bin").Length
Write-Host "  kernel.bin = $kernelBytes B"

# ---- 计算引导需要加载的扇区数（kernel.bin 覆盖 .text/.rodata/.data/.reloc） ----
$kernelSectors = [int][math]::Ceiling($kernelBytes / 512)
$loadEnd = $KERNEL_BASE + $kernelSectors * 512
if ($loadEnd -ge $LOAD_END_MAX) {
    Write-Host ("  LOAD RANGE OVERFLOW: end=0x{0:X} >= 0x{1:X}" -f $loadEnd, $LOAD_END_MAX) -ForegroundColor Red
    exit 1
}

# ---- 文件系统起点必须在内核装载上界之后 ----
# mkfs 会在镜像的 SlyzFS 起始 LBA 写入超级块；如果内核载荷延伸到
# 该 LBA，超级块会覆盖内核尾部的 .rodata/.data（历史上表现为启动
# #GP，logo 指针变成像素字节）。这里同时校验 slyzfs.h 与安装器
# 的 FS_HEAD_LBA 是否一致，三者任一漂移都会让构建直接失败。
$fsConstLine = Select-String -Path 'src\fs\slyzfs.h' -Pattern 'SLYZ_FS_OFFSET\s*=\s*(\d+)'
$instFsLine = Select-String -Path 'src\boot\installer.asm' -Pattern 'FS_HEAD_LBA\s+equ\s+(\d+)'
if (!$fsConstLine -or !$instFsLine) {
    Write-Host '  FS OFFSET CHECK FAILED: cannot read SLYZ_FS_OFFSET / FS_HEAD_LBA' -ForegroundColor Red
    exit 1
}
$fsLba = [int]$fsConstLine.Matches[0].Groups[1].Value
$instFsLba = [int]$instFsLine.Matches[0].Groups[1].Value
if ($fsLba -ne $instFsLba) {
    Write-Host ("  FS OFFSET CHECK FAILED: slyzfs.h={0} installer.asm={1}" -f $fsLba, $instFsLba) -ForegroundColor Red
    exit 1
}
if ($loadEnd -gt ($fsLba * 512)) {
    Write-Host ("  FS OVERLAP: kernel loadEnd=0x{0:X} > FS start LBA{1} (0x{2:X})" -f $loadEnd, $fsLba, ($fsLba * 512)) -ForegroundColor Red
    Write-Host '  Move SLYZ_FS_OFFSET (slyzfs.h + installer.asm) above the kernel payload.' -ForegroundColor Red
    exit 1
}

# ---- 调试裸日志预留区：LBA 7680..7935 ----
# pm.asm 的 VBE 阶段槽 0..127 在 LBA7680 起，C 层 dbg 裸写日志在 LBA7808 起。
# 它必须位于内核载荷/模块之后、SlyzFS 之前，否则会覆盖内核或文件系统。
# 起点 7680 把内核装载上界抬到 0x3C0000（3.75MB）：内核镜像已超过 3.5MB。
$DBG_RAW_LBA = 7680
$DBG_RAW_SECTORS = 256
if ($loadEnd -gt ($DBG_RAW_LBA * 512)) {
    Write-Host ("  RAW LOG OVERLAP: kernel loadEnd=0x{0:X} > raw log LBA{1}" -f $loadEnd, $DBG_RAW_LBA) -ForegroundColor Red
    exit 1
}
if (($DBG_RAW_LBA + $DBG_RAW_SECTORS) -gt $fsLba) {
    Write-Host ("  RAW LOG OVERLAP: raw log end LBA{0} > FS start LBA{1}" -f ($DBG_RAW_LBA + $DBG_RAW_SECTORS), $fsLba) -ForegroundColor Red
    exit 1
}
$SECTOR_FS = $fsLba

# ---- 校验 BSS 上界 ----
$bssLine = @($nmOut | Where-Object { $_ -match '\s_bss_end\s*$' })
if ($bssLine.Count -eq 0) {
    Write-Host '  BSS CHECK FAILED: _bss_end not found' -ForegroundColor Red
    exit 1
}
$bssEnd = [Convert]::ToUInt64((($bssLine[0] -split '\s+') | Where-Object { $_ -ne '' })[0], 16)
if ($bssEnd -ge $BSS_END_MAX) {
    Write-Host ("  BSS OVERFLOW: _bss_end=0x{0:X} >= 0x{1:X}" -f $bssEnd, $BSS_END_MAX) -ForegroundColor Red
    exit 1
}

$sizeLine = (& $x64size "$bld\kernel.elf" | Select-Object -Last 1)
Write-Host ("  size: {0}" -f $sizeLine.Trim())
Write-Host ("  kernel sectors={0}  loadEnd=0x{1:X}  bssEnd=0x{2:X}" -f $kernelSectors, $loadEnd, $bssEnd)

# ---- 用实际扇区数汇编 pm.bin（32 位 ATA PIO 搬运内核到 0x100000） ----
$pmAsmArgs = @("-DKERNEL_SECTORS=$kernelSectors")
if ($Debug) {
    $pmAsmArgs += '-DSAYLTER_DEBUG_BOOT=1'
}
& $nasm -f bin @pmAsmArgs -o "$bld\pm.bin" "src\boot\pm.asm" 2>&1
if (!(Test-Path "$bld\pm.bin")) {
    Write-Host '  PM BUILD FAILED' -ForegroundColor Red
    exit 1
}
$pmSize = (Get-Item "$bld\pm.bin").Length
if ($pmSize -gt $PM_MAX_BYTES) {
    Write-Host ("  PM TOO LARGE: {0}B > {1}B (would overwrite VBE buffers at 0x9C00)" -f $pmSize, $PM_MAX_BYTES) -ForegroundColor Red
    exit 1
}
# 调试构建必须真的把 SAYLTER_DEBUG_BOOT 传进 pm.asm：漏传时 pm 只有
# 3342B，落盘/蜂鸣代码整段消失，真机黑屏就完全没有线索。
if ($Debug -and $pmSize -lt 4000) {
    Write-Host ("  DEBUG PM MISSING LOG/BEEP: {0}B (SAYLTER_DEBUG_BOOT not applied)" -f $pmSize) -ForegroundColor Red
    exit 1
}
Write-Host ("  pm.bin = {0}B" -f $pmSize)

# ---- 生成 boot sector（只加载 LBA1..18：stage2 + pm） ----
& $nasm -f bin -o "$bld\boot.bin" "src\boot\boot.asm" 2>&1
if (!(Test-Path "$bld\boot.bin")) {
    Write-Host '  BOOT BUILD FAILED' -ForegroundColor Red
    exit 1
}
$bootSize = (Get-Item "$bld\boot.bin").Length
if ($bootSize -ne 512) {
    Write-Host ("  BOOT SECTOR SIZE: {0}B (expected 512B)" -f $bootSize) -ForegroundColor Red
    exit 1
}

Write-Host '===== slyz ====='

# ---------- SLYZ v2 工具链 ----------
# 编译器、宿主运行时与内核解释器共用 src/kernel/slyzvm.c 的指令实现，
# 因此这里编译出的 slyzc.exe 与裸机执行结果一致。
$slyzSources = @(
    'tools\slyzc\slyzc_main.c',
    'tools\slyzc\slyzc_lex.c',
    'tools\slyzc\slyzc_parse.c',
    'tools\slyzc\slyzc_gen.c',
    'tools\slyzc\slyzc_util.c',
    'tools\slyzc\slyzc_serve.c',
    'tools\slyzc\slyzrt_host.c',
    'src\kernel\slyzvm.c'
)
if (Need-BuildFile "$bld\slyzc.exe" $slyzSources) {
    & $gcc -std=c11 -O2 -Wall -Wextra -DSLYZ_HOST '-Isrc\include' '-Isrc\kernel' `
        -o "$bld\slyzc.exe" @slyzSources
    if ($LASTEXITCODE -ne 0) {
        Write-Host '  SLYZC BUILD FAILED' -ForegroundColor Red
        exit 1
    }
    Write-Host ("  OK slyzc.exe ({0} bytes)" -f (Get-Item "$bld\slyzc.exe").Length) -ForegroundColor Green
}

# ---------- SLYZ v3 编译器（寄存器字节码 + screen/CSS） ----------
if (Need-BuildFile "$bld\slyz3c.exe" @('tools\slyz3c\slyz3c.c')) {
    & $gcc -std=c11 -O2 -Wall -Wextra -DSLYZ_HOST '-Isrc\include' '-Isrc\kernel' `
        -o "$bld\slyz3c.exe" 'tools\slyz3c\slyz3c.c'
    if ($LASTEXITCODE -ne 0) {
        Write-Host '  SLYZ3C BUILD FAILED' -ForegroundColor Red
        exit 1
    }
    Write-Host ("  OK slyz3c.exe ({0} bytes)" -f (Get-Item "$bld\slyz3c.exe").Length) -ForegroundColor Green
}

# ---------- 编译示例程序 ----------
# 源码 .slyzcode -> 产物 .slyz（SLYZBIN v2 字节码），产物放入系统盘
# 的 system\apps，启动后可以直接 run。
#
# 注意：预装应用已全部迁移到 v3，并且 v3 与 v2 共用同一个输出文件名。
# 如果这里继续编译 settings/calc/files/...，v2 产物会先写入、时间戳变新，
# 紧接着 v3 的增量判定会误以为"产物已是最新"而跳过，最终镜像里装回
# 旧版 v2 应用。因此 v2 只保留没有 v3 版本的 sylfault_tty。
New-Item -ItemType Directory -Force -Path "$bld\apps" | Out-Null
foreach ($app in @('sylfault_tty')) {
    $srcApp = "samples\$app.slyzcode"
    $dstApp = "$bld\apps\$app.slyz"
    if (!(Need-BuildFile $dstApp @($srcApp, "$bld\slyzc.exe"))) { continue }
    & "$bld\slyzc.exe" compile $srcApp -o $dstApp
    if ($LASTEXITCODE -ne 0) {
        Write-Host ("  SLYZC FAILED: {0}" -f $app) -ForegroundColor Red
        exit 1
    }
}

# 预装应用全部迁移到 Slyz v3：输出仍用原来的 .slyz 名字，
# 桌面按同一路径启动，不区分 v2/v3。
$v3apps = @(
    @('hello3','hello'),
    @('textstats3','textstats'),
    @('guiwin3','gui-window'),
    @('calc3','calc'),
    @('settings3','settings'),
    @('taskmgr3','taskmgr'),
    @('files3','files'),
    @('media3','media')
)
foreach ($pair in $v3apps) {
    $srcApp = "samples\$($pair[0]).slyz3"
    $dstApp = "$bld\apps\$($pair[1]).slyz"
    if (!(Need-BuildFile $dstApp @($srcApp, "$bld\slyz3c.exe"))) { continue }
    & "$bld\slyz3c.exe" compile $srcApp -o $dstApp
    if ($LASTEXITCODE -ne 0) {
        Write-Host ("  SLYZ3C FAILED: {0}" -f $pair[0]) -ForegroundColor Red
        exit 1
    }
}

# SylFault 图形版使用 v3：寄存器字节码 + screen/CSS 声明式界面。
if (Need-BuildFile "$bld\apps\sylfault.slyz" @('samples\sylfault3.slyz3', "$bld\slyz3c.exe")) {
    & "$bld\slyz3c.exe" compile "samples\sylfault3.slyz3" -o "$bld\apps\sylfault.slyz"
    if ($LASTEXITCODE -ne 0) {
        Write-Host '  SLYZ3C FAILED: sylfault3' -ForegroundColor Red
        exit 1
    }
}
if (Need-BuildFile "$bld\apps\slyzfs.slyz" @('samples\slyzfs3.slyz3', "$bld\slyz3c.exe")) {
    & "$bld\slyz3c.exe" compile "samples\slyzfs3.slyz3" -o "$bld\apps\slyzfs.slyz"
    if ($LASTEXITCODE -ne 0) {
        Write-Host '  SLYZ3C FAILED: slyzfs3' -ForegroundColor Red
        exit 1
    }
}

# ---------- Ring3 WebDAV 服务程序 ----------
# .slyz3 由 Ring3 宿主 slyzd 通过 FS syscall 读取；内核镜像只内嵌
# 宿主，协议程序留在 SlyzFS 里，换版本不需要重刷内核。
if (Need-BuildFile "$bld\apps\webdav.slyz" @('samples\webdav3.slyz3', "$bld\slyz3c.exe")) {
    & "$bld\slyz3c.exe" compile "samples\webdav3.slyz3" -o "$bld\apps\webdav.slyz"
    if ($LASTEXITCODE -ne 0) {
        Write-Host '  SLYZ3C FAILED: webdav3' -ForegroundColor Red
        exit 1
    }
}

# ---------- 预置资源（壁纸 / 头像） ----------
# 系统盘里的图片必须真实存在，设置应用才能列出并切换。
# mkasset 在构建期生成 24 位 BMP，和代码一起版本化，避免仓库里
# 提交大体积二进制素材。
# mkasset 在构建期生成 24 位 BMP，和代码一起版本化，避免仓库里
# 提交大体积二进制素材。输出根目录必须先存在：mkasset 只创建
# wallpapers/avatars 子目录，不会创建 build\assets 本身。
if (!(Test-Path "$bld\assets")) { New-Item -ItemType Directory -Path "$bld\assets" | Out-Null }
if (Need-BuildFile "$bld\mkasset.exe" @('tools\mkasset\mkasset.cpp')) {
    & $gpp -std=c++17 -O2 -o "$bld\mkasset.exe" 'tools\mkasset\mkasset.cpp'
    if ($LASTEXITCODE -ne 0) {
        Write-Host '  MKASSET BUILD FAILED' -ForegroundColor Red
        exit 1
    }
}
# 素材是确定性生成：工具没变且文件齐全时不必重复写 8 张 BMP。
$assetList = @(
    "$bld\assets\wallpapers\aurora.bmp", "$bld\assets\wallpapers\dusk.bmp",
    "$bld\assets\wallpapers\forest.bmp", "$bld\assets\wallpapers\midnight.bmp",
    "$bld\assets\avatars\aurora.bmp", "$bld\assets\avatars\ember.bmp",
    "$bld\assets\avatars\leaf.bmp", "$bld\assets\avatars\slate.bmp"
)
$needAssets = $forceAll
foreach ($a in $assetList) {
    if (!(Test-Path -LiteralPath $a)) { $needAssets = $true; break }
    if ((Get-Item -LiteralPath $a).LastWriteTime -lt (Get-Item "$bld\mkasset.exe").LastWriteTime) {
        $needAssets = $true
        break
    }
}
if ($needAssets) {
    & "$bld\mkasset.exe" "$bld\assets"
    if ($LASTEXITCODE -ne 0) {
        Write-Host '  MKASSET RUN FAILED' -ForegroundColor Red
        exit 1
    }
}

# ---------- 默认壁纸 / 默认头像 ----------
# 仓库里的原始素材（JPEG 壁纸、SVG 头像）由内核解码器直接读取，
# 不再转 BMP：PNG/JPEG/SVG 支持是本次新增的能力，设置页也能从
# 文件系统里选择任意同名格式。
#
# 壁纸进镜像前转成 1600×900 的 24 位 BMP：
#   原始素材是 8256×5504 的 JPEG，内核软件解码在 QEMU 下要 8 秒
#   以上，输入 gui 后看起来像死机。BMP 无压缩，解码只做一次顺序
#   读取，启动与登录页不再有明显停顿。assets 目录保留原图。
$srcWall = 'assets\wallpapers\default.jpg'
$dstWall = "$bld\assets\wallpapers\default.bmp"
if (Test-Path -LiteralPath $srcWall) {
    $wallDir = Split-Path -Parent $dstWall
    if (!(Test-Path $wallDir)) { New-Item -ItemType Directory -Path $wallDir | Out-Null }
    $needWall = $true
    if (Test-Path -LiteralPath $dstWall) {
        Add-Type -AssemblyName System.Drawing
        $dstImg = [System.Drawing.Image]::FromFile((Resolve-Path -LiteralPath $dstWall).Path)
        $needWall = ($dstImg.Width -ne 1600 -or $dstImg.Height -ne 900)
        $dstImg.Dispose()
    }
    if ($needWall) {
        Add-Type -AssemblyName System.Drawing
        $img = [System.Drawing.Image]::FromFile((Resolve-Path -LiteralPath $srcWall).Path)
        $bmp = New-Object System.Drawing.Bitmap(1600, 900,
            [System.Drawing.Imaging.PixelFormat]::Format24bppRgb)
        $gfx = [System.Drawing.Graphics]::FromImage($bmp)
        $gfx.InterpolationMode = [System.Drawing.Drawing2D.InterpolationMode]::HighQualityBicubic
        $gfx.DrawImage($img, 0, 0, 1600, 900)
        $gfx.Dispose()
        $bmp.Save($dstWall, [System.Drawing.Imaging.ImageFormat]::Bmp)
        $bmp.Dispose()
        $img.Dispose()
        Write-Host '  wallpaper preloaded as 1600x900 BMP' -ForegroundColor DarkGray
    }
}
$srcAvatar = 'assets\avatars\default.svg'
$dstAvatar = "$bld\assets\avatars\default.svg"
if (Test-Path -LiteralPath $srcAvatar) {
    $avDir = Split-Path -Parent $dstAvatar
    if (!(Test-Path $avDir)) { New-Item -ItemType Directory -Path $avDir | Out-Null }
    if (!(Test-Path -LiteralPath $dstAvatar) -or
        (Get-Item -LiteralPath $srcAvatar).LastWriteTime -gt (Get-Item -LiteralPath $dstAvatar).LastWriteTime -or
        (Get-Item -LiteralPath $srcAvatar).Length -ne (Get-Item -LiteralPath $dstAvatar).Length) {
        Copy-Item -LiteralPath $srcAvatar -Destination $dstAvatar -Force
    }
}

# ---------- 启动 Logo ----------
# boot.mode=gui 的开机画面直接解码这张 PNG（不做 BMP 转换）：
# 内核的 img_png_decode 支持 8/16 位 RGBA，透明像素会按 alpha 合成。
$srcLogo = 'assets\logo.png'
$dstLogo = "$bld\assets\logo.png"
if (Test-Path -LiteralPath $srcLogo) {
    $logoDir = Split-Path -Parent $dstLogo
    if (!(Test-Path $logoDir)) { New-Item -ItemType Directory -Path $logoDir | Out-Null }
    if (!(Test-Path -LiteralPath $dstLogo) -or
        (Get-Item -LiteralPath $srcLogo).LastWriteTime -gt (Get-Item -LiteralPath $dstLogo).LastWriteTime -or
        (Get-Item -LiteralPath $srcLogo).Length -ne (Get-Item -LiteralPath $dstLogo).Length) {
        Copy-Item -LiteralPath $srcLogo -Destination $dstLogo -Force
    }
}

# ---------- 预置工具 ----------
# mkfs2 在镜像生成之后构建（它依赖 slyzfs2.bin）。

Write-Host '===== driver (.slys) ====='

# 音频驱动独立链接到固定地址 0x02000000，内核只保留影子层。
# 驱动不链接内核符号，所有服务通过 SlysKernelApi 获取。
$drvBld = "$bld\driver"
if (!(Test-Path $drvBld)) { New-Item -ItemType Directory -Path $drvBld | Out-Null }

if (Need-BuildFile "$bld\mkslys.exe" @('tools\mkslys\mkslys.cpp')) {
    & $gpp -std=c++17 -O2 -o "$bld\mkslys.exe" 'tools\mkslys\mkslys.cpp'
    if ($LASTEXITCODE -ne 0) {
        Write-Host '  MKSLYS BUILD FAILED' -ForegroundColor Red
        exit 1
    }
}

$drvCf = $cf + ' -msse2 -mfpmath=sse -fno-tree-vectorize -O2 -Isrc\kernel -fno-tree-loop-distribute-patterns'
$drvArgs = $drvCf.Split(' ')
function Get-DriverSym($lines, $name) {
    $m = @($lines | Where-Object { $_ -match ("\s" + $name + "\s*$") })
    if ($m.Count -eq 0) { return [uint64]0 }
    return [Convert]::ToUInt64((($m[0] -split '\s+') | Where-Object { $_ -ne '' })[0], 16)
}
$driverInputs = @('src\driver\audio_drv.c', 'src\kernel\mp3.c', 'linker_drv.ld', "$bld\mkslys.exe")
if (Need-BuildFile "$bld\audio.slys" $driverInputs) {
    foreach ($src in @(@('audio_drv','src\driver\audio_drv.c'),
                       @('mp3','src\kernel\mp3.c'))) {
        $out = & $x64gcc $drvArgs -c -o "$drvBld\$($src[0]).o" $src[1] 2>&1
        if ($LASTEXITCODE -ne 0) {
            Write-Host "  DRIVER COMPILE FAILED: $($src[0])" -ForegroundColor Red
            $out | Select-Object -Last 20 | ForEach-Object { Write-Host "    $_" }
            exit 1
        }
    }

    $out = & $x64gcc @elfLinkArgs -o "$drvBld\audio.elf" `
        "$drvBld\audio_drv.o" "$drvBld\mp3.o" `
        -T linker_drv.ld 2>&1 | ForEach-Object { Write-Host $_ }
    if (!(Test-Path "$drvBld\audio.elf")) {
        Write-Host '  DRIVER LINK FAILED' -ForegroundColor Red
        exit 1
    }

    & $x64objcopy -O binary "$drvBld\audio.elf" "$drvBld\audio.bin" 2>&1
    if (!(Test-Path "$drvBld\audio.bin")) {
        Write-Host '  DRIVER OBJCOPY FAILED' -ForegroundColor Red
        exit 1
    }

    $nmDrv = & $x64nm "$drvBld\audio.elf"
    $drvEntry = Get-DriverSym $nmDrv 'slys_driver_entry'
    $drvBssStart = Get-DriverSym $nmDrv '__bss_start'
    $drvBssEnd = Get-DriverSym $nmDrv '__bss_end'
    if ($drvEntry -eq 0 -or $drvBssEnd -lt $drvBssStart) {
        Write-Host '  DRIVER SYMBOL CHECK FAILED' -ForegroundColor Red
        exit 1
    }
    $drvEntryOff = [uint32]($drvEntry - 0x02000000)
    $drvBssSize = [uint32]($drvBssEnd - $drvBssStart)

    & "$bld\mkslys.exe" "$drvBld\audio.bin" "$bld\audio.slys" "audio" "0x02000000" `
        ("0x{0:X}" -f $drvEntryOff) ("0x{0:X}" -f $drvBssSize)
    if ($LASTEXITCODE -ne 0 -or !(Test-Path "$bld\audio.slys")) {
        Write-Host '  MKSLYS FAILED' -ForegroundColor Red
        exit 1
    }
}

# ---------- SlyzFS v2 模块（Slyz v3 -> NASM -> .slys） ----------
# 文件系统在"还没有文件系统"时就要运行，因此模块按原始 LBA 加载：
# 头部 64B + 镜像，随后由加载器清零 48MB BSS。
Write-Host '===== slyzfs v2 module ====='
if (Need-BuildFile "$bld\slyzfs2.slys" @('src\fs\slyzfs2.slyz3', "$bld\slyz3c.exe", "$bld\mkslys.exe")) {
    $fsAsm = "$bld\slyzfs2.asm"
    $out = & "$bld\slyz3c.exe" compile 'src\fs\slyzfs2.slyz3' -o $fsAsm `
        --baremetal --entry slyzfs_call --org 0x04000000 --heap 50331648 2>&1
    if ($LASTEXITCODE -ne 0) {
        Write-Host '  SLYZFS MODULE COMPILE FAILED' -ForegroundColor Red
        $out | Select-Object -Last 20 | ForEach-Object { Write-Host "    $_" }
        exit 1
    }
    $out = & $nasm -f bin -o "$bld\slyzfs2.bin" $fsAsm 2>&1
    if ($LASTEXITCODE -ne 0) {
        Write-Host '  SLYZFS MODULE ASSEMBLE FAILED' -ForegroundColor Red
        $out | Select-Object -Last 20 | ForEach-Object { Write-Host "    $_" }
        exit 1
    }
    & "$bld\mkslys.exe" "$bld\slyzfs2.bin" "$bld\slyzfs2.slys" "slyzfs" `
        "0x04000000" "0x0" "50331648"
    if ($LASTEXITCODE -ne 0 -or !(Test-Path "$bld\slyzfs2.slys")) {
        Write-Host '  SLYZFS MODULE PACK FAILED' -ForegroundColor Red
        exit 1
    }
    $fsMod = Get-Item "$bld\slyzfs2.bin"
    Write-Host ("  OK slyzfs2.slys ({0}B image + 64B header, bss 48MB)" -f $fsMod.Length) -ForegroundColor Green
}
# SlydxFS：与 SlyzFS 同源的第二实例，独立基址/堆，仅 Pro 虚拟盘使用。
if (Need-BuildFile "$bld\slydxfs.slys" @('src\fs\slyzfs2.slyz3', "$bld\slyz3c.exe", "$bld\mkslys.exe")) {
    $dxAsm = "$bld\slydxfs.asm"
    $out = & "$bld\slyz3c.exe" compile 'src\fs\slyzfs2.slyz3' -o $dxAsm `
        --baremetal --entry slyzfs_call --org 0x07000000 --heap 8388608 2>&1
    if ($LASTEXITCODE -ne 0) {
        Write-Host '  SLYDXFS MODULE COMPILE FAILED' -ForegroundColor Red
        $out | Select-Object -Last 20 | ForEach-Object { Write-Host "    $_" }
        exit 1
    }
    $out = & $nasm -f bin -o "$bld\slydxfs.bin" $dxAsm 2>&1
    if ($LASTEXITCODE -ne 0) {
        Write-Host '  SLYDXFS MODULE ASSEMBLE FAILED' -ForegroundColor Red
        exit 1
    }
    & "$bld\mkslys.exe" "$bld\slydxfs.bin" "$bld\slydxfs.slys" "slydxfs" `
        "0x07000000" "0x0" "8388608"
    if ($LASTEXITCODE -ne 0 -or !(Test-Path "$bld\slydxfs.slys")) {
        Write-Host '  SLYDXFS MODULE PACK FAILED' -ForegroundColor Red
        exit 1
    }
    Write-Host ("  OK slydxfs.slys ({0}B, org 0x07000000)" -f (Get-Item "$bld\slydxfs.bin").Length) -ForegroundColor Green
}
$moduleSectors = [int][math]::Ceiling((Get-Item "$bld\slyzfs2.slys").Length / 512)
if (($SECTOR_KERNEL * 512 + $kernelBytes) -gt ($SECTOR_MODULE * 512)) {
    Write-Host '  MODULE OVERLAPS KERNEL: move SECTOR_MODULE higher' -ForegroundColor Red
    exit 1
}
if (($SECTOR_MODULE + $moduleSectors) -gt $DBG_RAW_LBA) {
    Write-Host ("  MODULE OVERLAPS RAW LOG: module end LBA{0} > {1}" -f ($SECTOR_MODULE + $moduleSectors), $DBG_RAW_LBA) -ForegroundColor Red
    exit 1
}

# ---------- VizCormin：独立预装代码编辑器 ----------
# 编辑器不是内核组件：它被编译成固定基址 0x08000000 的 .slys，
# 只通过 SlysKernelApi 使用分配器、SlyzFS 与 VBE。内核镜像里
# 不含任何编辑器代码，卸载/替换模块不需要重新链接内核。
Write-Host '===== vizcormin (.slys app) ====='
$vcBld = "$bld\vizcormin"
if (!(Test-Path $vcBld)) { New-Item -ItemType Directory -Path $vcBld | Out-Null }

$vcCf = $cf + ' -O2 -DVC_MODULE' +
        ' -Isrc\apps\vizcormin\core -Isrc\apps\vizcormin\app -Isrc\apps\vizcormin\module' +
        ' -fno-tree-loop-distribute-patterns'
$vcCfArgs = $vcCf.Split(' ')
function Get-VcSym($lines, $name) {
    $m = @($lines | Where-Object { $_ -match ("\s" + $name + "\s*$") })
    if ($m.Count -eq 0) { return [uint64]0 }
    return [Convert]::ToUInt64((($m[0] -split '\s+') | Where-Object { $_ -ne '' })[0], 16)
}
$vcSources = @(
    'src\apps\vizcormin\core\vc_alloc.c',
    'src\apps\vizcormin\core\vc_text.c',
    'src\apps\vizcormin\core\vc_view.c',
    'src\apps\vizcormin\core\vc_atlas.c',
    'src\apps\vizcormin\core\vc_render.c',
    'src\apps\vizcormin\core\vc_session.c',
    'src\apps\vizcormin\core\vc_find.c',
    'src\apps\vizcormin\core\vc_command.c',
    'src\apps\vizcormin\core\vc_runtime.c',
    'src\apps\vizcormin\app\vc_app.c',
    'src\apps\vizcormin\module\vc_fs_api.c',
    'src\apps\vizcormin\module\vc_surface_api.c',
    'src\apps\vizcormin\module\vizcormin_entry.c'
)
$vcInputs = $vcSources + @('linker_vizcormin.ld', "$bld\mkslys.exe")
if (Need-BuildFile "$bld\vizcormin.slys" $vcInputs) {
    $vcObjs = @()
    foreach ($src in $vcSources) {
        $obj = "$vcBld\" + ((Split-Path $src -Leaf) -replace '\.c$', '.o')
        $out = & $x64gcc $vcCfArgs -c -o $obj $src 2>&1
        if ($LASTEXITCODE -ne 0) {
            Write-Host "  VIZCORMIN COMPILE FAILED: $src" -ForegroundColor Red
            $out | Select-Object -Last 20 | ForEach-Object { Write-Host "    $_" }
            exit 1
        }
        $vcObjs += $obj
    }

    $out = & $x64gcc @elfLinkArgs -o "$vcBld\vizcormin.elf" @vcObjs `
        -T linker_vizcormin.ld 2>&1 | ForEach-Object { Write-Host $_ }
    if (!(Test-Path "$vcBld\vizcormin.elf")) {
        Write-Host '  VIZCORMIN LINK FAILED' -ForegroundColor Red
        exit 1
    }

    & $x64objcopy -O binary "$vcBld\vizcormin.elf" "$vcBld\vizcormin.bin" 2>&1
    if (!(Test-Path "$vcBld\vizcormin.bin")) {
        Write-Host '  VIZCORMIN OBJCOPY FAILED' -ForegroundColor Red
        exit 1
    }

    $nmVc = & $x64nm "$vcBld\vizcormin.elf"
    $vcBase = [uint64]0x08000000
    $vcEntry = Get-VcSym $nmVc 'vizcormin_entry'
    $vcBssStart = Get-VcSym $nmVc '__bss_start'
    $vcBssEnd = Get-VcSym $nmVc '__bss_end'
    if ($vcEntry -eq 0 -or $vcBssEnd -lt $vcBssStart -or $vcEntry -lt $vcBase) {
        Write-Host '  VIZCORMIN SYMBOL CHECK FAILED' -ForegroundColor Red
        exit 1
    }
    $vcEntryOff = [uint32]($vcEntry - $vcBase)
    $vcBssSize = [uint32]($vcBssEnd - $vcBssStart)

    & "$bld\mkslys.exe" "$vcBld\vizcormin.bin" "$bld\vizcormin.slys" "vizcormin" "0x08000000" `
        ("0x{0:X}" -f $vcEntryOff) ("0x{0:X}" -f $vcBssSize)
    if ($LASTEXITCODE -ne 0 -or !(Test-Path "$bld\vizcormin.slys")) {
        Write-Host '  VIZCORMIN PACK FAILED' -ForegroundColor Red
        exit 1
    }
    $vcImg = Get-Item "$vcBld\vizcormin.bin"
    Write-Host ("  OK vizcormin.slys ({0}B image, entry+0x{1:X}, bss {2}B)" -f
                $vcImg.Length, $vcEntryOff, $vcBssSize) -ForegroundColor Green
}

# ---------- 动态链接测试模块 ----------
# libmath 导出 slyz_add，demo 导入并调用，验证 .slyzd 的
# 依赖解析、导入槽回填与固定基址加载。
Write-Host '===== dynamic link demo ====='
if (Need-BuildFile "$bld\mkslyzd.exe" @('tools\mkslyzd\mkslyzd.cpp')) {
    & $gpp -std=c++17 -O2 '-Isrc\include' -o "$bld\mkslyzd.exe" 'tools\mkslyzd\mkslyzd.cpp'
    if ($LASTEXITCODE -ne 0) {
        Write-Host '  MKSLYZD BUILD FAILED' -ForegroundColor Red
        exit 1
    }
}
foreach ($m in @(@('libmath','tools\linkdemo\libmath.asm'),
                 @('demo','tools\linkdemo\demo.asm'))) {
    $asm = $m[1]
    $manifest = "tools\linkdemo\$($m[0]).manifest"
    $dst = "$bld\$($m[0]).slyzd"
    if (!(Need-BuildFile $dst @($asm, $manifest, "$bld\mkslyzd.exe"))) { continue }
    $out = & $nasm -f bin -o "$bld\$($m[0]).bin" $asm 2>&1
    if ($LASTEXITCODE -ne 0) {
        Write-Host "  LINK DEMO ASSEMBLE FAILED: $($m[0])" -ForegroundColor Red
        $out | Select-Object -Last 10 | ForEach-Object { Write-Host "    $_" }
        exit 1
    }
    & "$bld\mkslyzd.exe" "$bld\$($m[0]).bin" $manifest $dst
    if ($LASTEXITCODE -ne 0 -or !(Test-Path $dst)) {
        Write-Host "  MKSLYZD FAILED: $($m[0])" -ForegroundColor Red
        exit 1
    }
    Write-Host ("  OK {0}.slyzd" -f $m[0]) -ForegroundColor Green
}

# ---------- musl 静态应用 ----------
# hello.slys 是 musl 静态链接的验收样例：printf / malloc / exit 全链路。
# musl 源码与适配层都在本仓库（third_party\musl、src\slyzlibc）。
# 交叉工具链缺失时只跳过这一步，内核本身仍然可以构建。
Write-Host '===== musl app ====='
$x64gcc = 'E:\dev\x86_64-elf-tools-windows\bin\x86_64-elf-gcc.exe'
$muslBuild = Join-Path $PSScriptRoot 'tools\build-musl.ps1'
$muslAppOk = $false
if ((Test-Path $x64gcc) -and (Test-Path $muslBuild)) {
    & $muslBuild -App hello -OutDir "$bld"
    if (Test-Path "$bld\hello.slys") {
        $muslAppOk = $true
        Write-Host ("  OK hello.slys ({0}B)" -f
                    (Get-Item "$bld\hello.slys").Length) -ForegroundColor Green
    } else {
        Write-Host '  MUSL HELLO BUILD FAILED' -ForegroundColor Red
        exit 1
    }
} else {
    Write-Host '  SKIP: x86_64-elf 工具链或 Slyztrix 不存在' -ForegroundColor Yellow
}

Write-Host '===== uefi ====='

# ---------- UEFI 引导器（EFI\BOOT\BOOTX64.EFI） ----------
# 与 BIOS 引导共用同一个镜像：ESP 放在内核暂存区之后、SlyzFS 模块之前，
# bootx64 从 ESP 启动，内核由 LBA19 裸读（长度写在 MBR 偏移 440）。
$uefiDir = "$bld\uefi"
if (!(Test-Path $uefiDir)) { New-Item -ItemType Directory -Path $uefiDir | Out-Null }
$uefiEfi = "$uefiDir\BOOTX64.EFI"
$uefiInputs = @('src\boot\uefi\bootx64.c', 'src\boot\uefi\isr.asm')
if (Need-BuildFile $uefiEfi $uefiInputs) {
    & $nasm -f elf64 -o "$uefiDir\isr.o" 'src\boot\uefi\isr.asm' 2>&1
    if ($LASTEXITCODE -ne 0 -or !(Test-Path "$uefiDir\isr.o")) {
        Write-Host '  UEFI ISR ASSEMBLE FAILED' -ForegroundColor Red
        exit 1
    }
    $uefiCf = @('-m64', '-ffreestanding', '-fno-builtin', '-nostdlib',
                '-fno-stack-protector', '-mno-red-zone', '-mno-stack-arg-probe',
                '-fno-asynchronous-unwind-tables', '-fno-unwind-tables',
                '-Isrc\boot\uefi', '-c', '-o', "$uefiDir\bootx64.o",
                'src\boot\uefi\bootx64.c')
    $out = & $gcc @uefiCf 2>&1
    if ($LASTEXITCODE -ne 0 -or !(Test-Path "$uefiDir\bootx64.o")) {
        Write-Host '  UEFI COMPILE FAILED' -ForegroundColor Red
        $out | Select-Object -Last 20 | ForEach-Object { Write-Host "    $_" }
        exit 1
    }
    $uefiLf = @('-nostdlib', '-Wl,--subsystem,10', '-Wl,-e,efi_main',
                '-Wl,--image-base,0x140000000', '-Wl,--no-insert-timestamp',
                '-o', $uefiEfi, "$uefiDir\bootx64.o", "$uefiDir\isr.o")
    $out = & $gcc @uefiLf 2>&1
    if ($LASTEXITCODE -ne 0 -or !(Test-Path $uefiEfi)) {
        Write-Host '  UEFI LINK FAILED' -ForegroundColor Red
        $out | Select-Object -Last 20 | ForEach-Object { Write-Host "    $_" }
        exit 1
    }
    Write-Host ("  OK BOOTX64.EFI ({0} bytes)" -f (Get-Item $uefiEfi).Length) -ForegroundColor Green
}

$espTree = "$bld\esp"
Remove-Item -Recurse -Force $espTree -ErrorAction SilentlyContinue
New-Item -ItemType Directory -Force -Path "$espTree\EFI\BOOT" | Out-Null
Copy-Item $uefiEfi "$espTree\EFI\BOOT\BOOTX64.EFI" -Force

Write-Host '===== images ====='

# ---------- 正式系统盘（IDE） ----------
Build-IdeImg $ideImg "$bld\pm.bin" "$bld\kernel.bin"

# 版本固化块固定写在 LBA18（stage2 之后、内核之前）。
# sfc repair --full 只拉这一个扇区就能判断服务器镜像版本。
$verBlockFile = "$bld\version-block.bin"
New-VersionBlockFile $verBlockFile $OsVersion $OsArch $OsBuild ([uint32]$IDE_SECTORS) ([uint32]$kernelSectors)
Write-Sector $verBlockFile $ideImg $SECTOR_VERSION
Write-Host ("  OK version block at LBA{0}: {1} ({2})" -f $SECTOR_VERSION, $OsVersion, $OsBuild) -ForegroundColor Green

# 把编译好的程序与资源写进 v2 分区（C: / R: / D:）。
# mkfs2 加载同一个 .slys 模块来格式化与写入，保证构建期与运行期
# 使用完全相同的文件系统实现。
$preload = @(
    "$bld\apps\hello.slyz=C:\system\apps\hello.slyz",
    "$bld\apps\textstats.slyz=C:\system\apps\textstats.slyz",
    "$bld\apps\gui-window.slyz=C:\system\apps\gui-window.slyz",
    "$bld\apps\calc.slyz=C:\system\apps\calc.slyz",
    "$bld\apps\settings.slyz=C:\system\apps\settings.slyz",
    "$bld\apps\taskmgr.slyz=C:\system\apps\taskmgr.slyz",
    "$bld\apps\files.slyz=C:\system\apps\files.slyz",
    "$bld\apps\media.slyz=C:\system\apps\media.slyz",
    "$bld\apps\sylfault.slyz=C:\system\apps\sylfault.slyz",
    "$bld\apps\slyzfs.slyz=C:\system\apps\slyzfs.slyz",
    "$bld\apps\sylfault_tty.slyz=C:\system\apps\sylfault-tty.slyz",
    "$bld\apps\webdav.slyz=C:\system\apps\webdav.slyz3",
    "$bld\slydxfs.slys=C:\system\apps\slydxfs.slys",
    "$bld\pehello.exe=C:\system\apps\hello.exe",
    "$bld\peclock.exe=C:\system\apps\clock.exe",
    "$bld\pecrash.exe=C:\system\apps\crash.exe",
    "$bld\peregtest.exe=C:\system\apps\regtest.exe",
    "$bld\audio.slys=C:\system\drivers\audio.slys",
    "$bld\vizcormin.slys=C:\Programs\VizCormin\vizcormin.slys",
    "$bld\libmath.slyzd=C:\system\modules\libmath.slyzd",
    "$bld\demo.slyzd=C:\system\modules\demo.slyzd",
    "fonts\ubuntu-mono\UbuntuMono-Regular.ttf=C:\system\fonts\ubuntu-mono.ttf",
    "fonts\ubuntu-mono\UbuntuMono-Regular.ttf=R:\system\fonts\ubuntu-mono.ttf",
    "assets\fonts\UbuntuMono-Smooth.sfont=C:\system\fonts\UbuntuMono-Smooth.sfont",
    "fonts\noto-sans-sc\NotoSansSC-VF.ttf=C:\system\fonts\noto-sans-sc.ttf",
    "assets\certs\ca.pem=C:\system\certs\ca.pem",
    # 不预置任何受版权保护的商业音乐；桌面与媒体播放器仍支持用户
    # 自行放入 home\root 的 .mp3，发行镜像里不带第三方音源。
    "$bld\assets\wallpapers\default.bmp=C:\system\wallpapers\default.bmp",
    "$bld\assets\avatars\default.svg=C:\system\avatars\default.svg",
    "$bld\assets\wallpapers\aurora.bmp=C:\system\wallpapers\aurora.bmp",
    "$bld\assets\wallpapers\dusk.bmp=C:\system\wallpapers\dusk.bmp",
    "$bld\assets\wallpapers\forest.bmp=C:\system\wallpapers\forest.bmp",
    "$bld\assets\wallpapers\midnight.bmp=C:\system\wallpapers\midnight.bmp",
    "$bld\assets\avatars\aurora.bmp=C:\system\avatars\aurora.bmp",
    "$bld\assets\avatars\ember.bmp=C:\system\avatars\ember.bmp",
    "$bld\assets\avatars\leaf.bmp=C:\system\avatars\leaf.bmp",
    "$bld\assets\avatars\slate.bmp=C:\system\avatars\slate.bmp",
    "$bld\assets\logo.png=C:\system\logo.png"
)
# musl 应用依赖交叉工具链，工具链缺席时不进镜像。
if (Test-Path "$bld\hello.slys") {
    $preload += "$bld\hello.slys=C:\Programs\hello.slys"
}
# 镜像内的版本文件（离线核对 / sfc status）。
$etcVersionFile = "$bld\etc-version.txt"
Set-Content -LiteralPath $etcVersionFile -Value $OsVersion -NoNewline -Encoding Ascii
$preload += "$etcVersionFile=C:\etc\version"

# HTTPS/站点联调素材：仅在显式联调（-SiteTest）或 debug 构建注入。
if ($SiteTest -or $buildMode -eq 'debug') {
    if (Test-Path "$bld\site-test.crt") { $preload += "$bld\site-test.crt=C:\etc\site.crt" }
    if (Test-Path "$bld\site-test.key") { $preload += "$bld\site-test.key=C:\etc\site.key" }
    if (Test-Path "$bld\site-test.cfg") { $preload += "$bld\site-test.cfg=C:\etc\site.cfg" }
    if (Test-Path "$bld\site-test-index.html") { $preload += "$bld\site-test-index.html=C:\srv\www\index.html" }
    if (Test-Path "$bld\site-test.zip") { $preload += "$bld\site-test.zip=C:\srv\upload\demo.zip" }
} else {
    foreach ($f in @('site-test.crt','site-test.key','site-test.cfg','site-test.zip')) {
        if (Test-Path "$bld\$f") {
            Write-Host ("  WARN: debug asset {0} ignored in {1} build" -f $f, $buildMode) -ForegroundColor Yellow
        }
    }
}
& $gpp -std=c++17 -O2 '-Isrc\include' -o "$bld\mkfs2.exe" 'tools\mkfs2\mkfs2.cpp'
if ($LASTEXITCODE -ne 0) {
    Write-Host '  MKFS2 BUILD FAILED' -ForegroundColor Red
    exit 1
}

# ---- 文件系统镜像增量判定 ----
# mkfs2 会重新格式化卷并逐个写入预置文件（字体 17MB），是全流程里
# 最慢的一步。预置内容与模块二进制都没变时直接复用现有镜像。
# 用 SHA1 而不是时间戳：mkasset 每次构建都会重写同样的 BMP，
# 时间戳会变但内容不变。
$fsInputs = @()
foreach ($entry in $preload) {
    $fsInputs += (($entry -split '=', 2)[0])
}
$fsInputs += "$bld\slyzfs2.slys"
$fsInputs += 'build.ps1'
$fsParts = @()
foreach ($p in ($fsInputs | Sort-Object -Unique)) {
    if (Test-Path -LiteralPath $p) {
        $fsParts += ($p + ':' + (Get-FileHash -LiteralPath $p -Algorithm SHA1).Hash)
    } else {
        $fsParts += ($p + ':missing')
    }
}
$fsParts += ("image=" + (Resolve-Path -LiteralPath $ideImg -ErrorAction SilentlyContinue) + " sectors=" + $IDE_SECTORS)
$fsText = ($fsParts -join "`n")
$sha1 = [Security.Cryptography.SHA1]::Create()
$fsHash = ([BitConverter]::ToString($sha1.ComputeHash([Text.Encoding]::UTF8.GetBytes($fsText)))).Replace('-', '')
$sha1.Dispose()

$fsStamp = "$bld\.fsstamp"
$fsUpToDate = $false
if (!$forceAll -and (Test-Path -LiteralPath $ideImg) -and (Test-Path -LiteralPath $fsStamp)) {
    $imgLen = (Get-Item -LiteralPath $ideImg).Length
    $oldHash = (Get-Content -LiteralPath $fsStamp -Raw -ErrorAction SilentlyContinue) -replace '\s', ''
    $fsUpToDate = ($imgLen -eq ([int64]$IDE_SECTORS * 512)) -and ($oldHash -eq $fsHash)
}

if ($fsUpToDate) {
    Write-Host '  SlyzFS image up-to-date (format/preload skipped)' -ForegroundColor DarkGray
} else {
    $mkfsLog = & "$bld\mkfs2.exe" $ideImg "$bld\slyzfs2.bin" @preload 2>&1
    if ($LASTEXITCODE -ne 0) {
        # 全量输出：失败条目可能位于列表中段，截断末尾会丢掉真正的错误。
        foreach ($line in $mkfsLog) { Write-Host ("  {0}" -f $line) }
        Write-Host '  SLYZFS V2 PRELOAD FAILED' -ForegroundColor Red
        exit 1
    }
    Set-Content -LiteralPath $fsStamp -Value $fsHash -NoNewline
}
Write-Host '  OK SlyzFS v2 preload (C:/R:)' -ForegroundColor Green

# ---------- UEFI ESP + MBR 分区表 ----------
# ESP 紧接内核暂存区之后，结束于 SlyzFS 模块区（LBA 6144）之前。
# mkfat16.py 同时写 MBR 分区表：分区 1 = ESP(0xEF)，分区 2 = SlyzFS。
$espStart = [int]([math]::Ceiling(([double](19 + $kernelSectors)) / 64.0) * 64)
if ($espStart -lt 4416) { $espStart = 4416 }
$espSectors = 6144 - $espStart
if ($espSectors -lt 128) {
    Write-Host ("  ESP TOO SMALL: start={0} sectors={1}" -f $espStart, $espSectors) -ForegroundColor Red
    exit 1
}
$python = Get-Command 'python3' -ErrorAction SilentlyContinue
if (!$python) { $python = Get-Command 'python' -ErrorAction SilentlyContinue }
if (!$python) {
    Write-Host '  PYTHON NOT FOUND: tools\mkfat16.py needs Python 3' -ForegroundColor Red
    exit 1
}
$out = & $python.Source 'tools\mkfat16.py' --image $ideImg --start $espStart `
        --sectors $espSectors --esp-dir $espTree --total-sectors $IDE_SECTORS 2>&1
if ($LASTEXITCODE -ne 0) {
    $out | ForEach-Object { Write-Host ("  {0}" -f $_) }
    Write-Host '  UEFI ESP BUILD FAILED' -ForegroundColor Red
    exit 1
}
Write-Host ("  OK UEFI ESP LBA{0}..{1} ({2} sectors)" -f
            $espStart, ($espStart + $espSectors - 1), $espSectors) -ForegroundColor Green

# 内核长度签名：bootx64 从 MBR 偏移 440 读取，UEFI 裸读内核时不会截断 .data。
# boot.asm 用 0 填充到 510，440..445 是空闲区；mkfat16 只写 446 之后。
$imgFs = [IO.File]::Open($ideImg, [IO.FileMode]::Open, [IO.FileAccess]::ReadWrite)
try {
    $sig = New-Object byte[] 6
    $sig[0] = [byte][char]'S'; $sig[1] = [byte][char]'L'
    $sig[2] = [byte][char]'Y'; $sig[3] = [byte][char]'K'
    $sig[4] = [byte]($kernelSectors -band 0xFF)
    $sig[5] = [byte](($kernelSectors -shr 8) -band 0xFF)
    $imgFs.Seek(440, [IO.SeekOrigin]::Begin) | Out-Null
    $imgFs.Write($sig, 0, $sig.Length)
} finally {
    $imgFs.Close()
}

$f = Get-Item $ideImg
Write-Host ("  OK {0} (logical {1}B / sparse, {2} sectors, FS LBA{3})" -f
            $f.Name, $f.Length, $IDE_SECTORS, $SECTOR_FS) -ForegroundColor Green

# ---------- 安装介质 ----------
# 默认安装镜像就是完整系统镜像的副本：引导、内核、SlyzFS 与全部
# 预装应用/壁纸/字体都和 saylter-ide.img 完全一致，安装时整盘复制。
# 旧文本安装镜像（16MB）只带最小 payload，仅作 -LegacyInstaller 回退。
$moduleBytes = if (Test-Path "$bld\slyzfs2.slys") { (Get-Item "$bld\slyzfs2.slys").Length } else { 0 }
$moduleSectors = [int][math]::Ceiling($moduleBytes / 512)
$PAYLOAD_MIN = 19 + $kernelSectors
if ($moduleSectors -gt 0) {
    $PAYLOAD_MIN = [math]::Max($PAYLOAD_MIN, $SECTOR_MODULE + $moduleSectors)
}
$PAYLOAD_SECTORS = $PAYLOAD_MIN
if ($PAYLOAD_SECTORS -ge 8190) {
    Write-Host ("  INSTALLER PAYLOAD OVERFLOW: {0} sectors reaches marker LBA8190" -f $PAYLOAD_SECTORS) -ForegroundColor Red
    exit 1
}

# ---------- 旧文本安装器（16MB，-LegacyInstaller 回退） ----------
$INSTALLER_MAIN_SECTORS = 16
$INSTALLER_MAIN_BYTES   = $INSTALLER_MAIN_SECTORS * 512
$PAYLOAD_LBA            = 1 + $INSTALLER_MAIN_SECTORS
$INSTALLER_SECTORS      = 32768     # 16MB

if (($PAYLOAD_LBA + $PAYLOAD_SECTORS) -gt $INSTALLER_SECTORS) {
    Write-Host ("  INSTALLER OVERFLOW: needs {0} sectors > {1}" -f ($PAYLOAD_LBA + $PAYLOAD_SECTORS), $INSTALLER_SECTORS) -ForegroundColor Red
    exit 1
}
$installerFree = $INSTALLER_SECTORS - ($PAYLOAD_LBA + $PAYLOAD_SECTORS)
Write-Host ("  installer payload: {0} sectors, free: {1} sectors ({2} KB)" -f ($PAYLOAD_LBA + $PAYLOAD_SECTORS), $installerFree, [int]($installerFree / 2))

& $nasm -f bin "-DINSTALLER_MAIN_SECTORS=$INSTALLER_MAIN_SECTORS" -o "$bld\installer_boot.bin" "src\boot\installer_boot.asm" 2>&1
& $nasm -f bin "-DPAYLOAD_LBA=$PAYLOAD_LBA" "-DPAYLOAD_SECTORS=$PAYLOAD_SECTORS" -o "$bld\installer_main.bin" "src\boot\installer.asm" 2>&1
if (!(Test-Path "$bld\installer_boot.bin") -or !(Test-Path "$bld\installer_main.bin")) {
    Write-Host '  INSTALLER BUILD FAILED' -ForegroundColor Red
    exit 1
}
if ((Get-Item "$bld\installer_boot.bin").Length -ne 512) {
    Write-Host ("  INSTALLER BOOT SIZE: {0}B (expected 512B)" -f (Get-Item "$bld\installer_boot.bin").Length) -ForegroundColor Red
    exit 1
}
if ((Get-Item "$bld\installer_main.bin").Length -ne $INSTALLER_MAIN_BYTES) {
    Write-Host ("  INSTALLER MAIN SIZE: {0}B (expected {1}B)" -f (Get-Item "$bld\installer_main.bin").Length, $INSTALLER_MAIN_BYTES) -ForegroundColor Red
    exit 1
}

$legacyInstallerImg = "$bld\saylter-installer-legacy.img"
$instInputs = @("$bld\installer_boot.bin", "$bld\installer_main.bin",
                "$bld\boot.bin", "$bld\stage2.bin", "$bld\pm.bin",
                "$bld\kernel.bin", "$bld\slyzfs2.slys", "$bld\version-block.bin")
$instNeed = $forceAll -or !(Test-Path -LiteralPath $legacyInstallerImg)
if (!$instNeed) {
    if ((Get-Item -LiteralPath $legacyInstallerImg).Length -ne ([int64]$INSTALLER_SECTORS * 512)) {
        $instNeed = $true
    } else {
        $instTime = (Get-Item -LiteralPath $legacyInstallerImg).LastWriteTime
        foreach ($p in $instInputs) {
            if ((Get-Item -LiteralPath $p).LastWriteTime -gt $instTime) { $instNeed = $true; break }
        }
    }
}
if ($instNeed) {
    Remove-Item $legacyInstallerImg -ErrorAction SilentlyContinue
    & fsutil file createnew $legacyInstallerImg ($INSTALLER_SECTORS * 512) 2>$null | Out-Null
    Write-Sector "$bld\installer_boot.bin" $legacyInstallerImg 0
    Write-Sector "$bld\installer_main.bin" $legacyInstallerImg 1
    Write-Sector "$bld\boot.bin"           $legacyInstallerImg ($PAYLOAD_LBA + $SECTOR_BOOT)
    Write-Sector "$bld\stage2.bin"         $legacyInstallerImg ($PAYLOAD_LBA + $SECTOR_STAGE2)
    Write-Sector "$bld\pm.bin"             $legacyInstallerImg ($PAYLOAD_LBA + $SECTOR_PM)
    Write-Sector "$bld\version-block.bin"  $legacyInstallerImg ($PAYLOAD_LBA + $SECTOR_VERSION)
    Write-Sector "$bld\kernel.bin"         $legacyInstallerImg ($PAYLOAD_LBA + $SECTOR_KERNEL)
    if ($moduleSectors -gt 0) {
        Write-Sector "$bld\slyzfs2.slys"   $legacyInstallerImg ($PAYLOAD_LBA + $SECTOR_MODULE)
    }
}
$lf = Get-Item $legacyInstallerImg
Write-Host ("  OK saylter-installer-legacy.img ({0}B / 16MB HD image, payload LBA{1}, {2} sectors)" -f $lf.Length, $PAYLOAD_LBA, $PAYLOAD_SECTORS) -ForegroundColor Green

# ---------- 完整系统安装器（默认，与 IDE 镜像同尺寸） ----------
# 安装镜像直接复制 saylter-ide.img，只在 LBA8190 写 SLYINST2 标记。
# 因此安装向导挂载到的是完整 SlyzFS（全部应用/壁纸/字体），安装时
# 整盘复制到目标盘，装完即为完整系统，而不是精简版。
if (!$LegacyInstaller) {
    $guiInstallerImg = "$bld\saylter-installer.img"
    $INSTALLER_MARK_LBA = 8190
    $INSTALLER_BOOTMODE_LBA = 8191

    & $gpp -std=c++17 -O2 '-Isrc\include' -o "$bld\mkinstmark.exe" 'tools\mkinstmark\mkinstmark.cpp' 2>&1
    if (!(Test-Path "$bld\mkinstmark.exe")) {
        Write-Host '  MKINSTMARK BUILD FAILED' -ForegroundColor Red
        exit 1
    }

    # 内容指纹：只有影响安装镜像内容的产物变化时才整盘复制 128MB。
    $instParts = @()
    foreach ($p in @("$bld\boot.bin", "$bld\stage2.bin", "$bld\pm.bin",
                     "$bld\kernel.bin", "$bld\slyzfs2.slys", $uefiEfi)) {
        if (Test-Path -LiteralPath $p) {
            $instParts += ($p + ':' + (Get-FileHash -LiteralPath $p -Algorithm SHA1).Hash)
        } else {
            $instParts += ($p + ':missing')
        }
    }
    $instParts += ('fs=' + $fsHash)
    $instParts += ('ide=' + (Resolve-Path -LiteralPath $ideImg) + ' sectors=' + $IDE_SECTORS)
    $instText = ($instParts -join "`n")
    $sha1m = [Security.Cryptography.SHA1]::Create()
    $instHash = ([BitConverter]::ToString($sha1m.ComputeHash([Text.Encoding]::UTF8.GetBytes($instText)))).Replace('-', '')
    $sha1m.Dispose()

    $instStamp = "$bld\.inststamp"
    $instNeed = $forceAll -or !(Test-Path -LiteralPath $guiInstallerImg) -or
                !(Test-Path -LiteralPath $instStamp)
    if (!$instNeed) {
        if ((Get-Item -LiteralPath $guiInstallerImg).Length -ne ([int64]$IDE_SECTORS * 512)) {
            $instNeed = $true
        } else {
            $oldInst = (Get-Content -LiteralPath $instStamp -Raw -ErrorAction SilentlyContinue) -replace '\s', ''
            if ($oldInst -ne $instHash) { $instNeed = $true }
        }
    }

    if ($instNeed) {
        Remove-Item -LiteralPath $guiInstallerImg -ErrorAction SilentlyContinue
        Copy-Item -LiteralPath $ideImg -Destination $guiInstallerImg -Force
        & fsutil sparse setflag $guiInstallerImg 2>$null | Out-Null
    }

    & "$bld\mkinstmark.exe" "$bld\inst-media-marker.bin" $IDE_SECTORS $IDE_SECTORS 2>&1 | Out-Null
    Write-Sector "$bld\inst-media-marker.bin" $guiInstallerImg $INSTALLER_MARK_LBA
    $zeroSector = "$bld\zero512.bin"
    [IO.File]::WriteAllBytes($zeroSector, (New-Object byte[] 512))
    Write-Sector $zeroSector $guiInstallerImg $INSTALLER_BOOTMODE_LBA
    Set-Content -LiteralPath $instStamp -Value $instHash -NoNewline

    $gf = Get-Item $guiInstallerImg
    Write-Host ("  OK saylter-installer.img ({0}B / full system, payload {1} sectors)" -f $gf.Length, $IDE_SECTORS) -ForegroundColor Green

    # ---------- 可启动安装 ISO（BIOS El Torito + UEFI） ----------
    # 固定布局由 tools\mkiso\mkiso.cpp 决定：payload 在光盘 LBA2048，
    # BIOS 安装器按 2048B 光盘扇区读取，UEFI 安装器用 Block I/O 读取。
    $isoBoot = "$bld\installer_boot_iso.bin"
    $isoMain = "$bld\installer_iso_main.bin"
    $isoEfi  = "$bld\efi-installer.img"
    $isoOut  = "$bld\saylter-installer.iso"

    & $nasm -f bin -DISO_BOOT -o $isoBoot 'src\boot\installer_boot.asm' 2>&1
    & $nasm -f bin "-DCD_PAYLOAD_LBA=2048" "-DPAYLOAD_SECTORS=$IDE_SECTORS" `
        -o $isoMain 'src\boot\installer_iso.asm' 2>&1
    if (!(Test-Path $isoBoot) -or (Get-Item $isoBoot).Length -ne 512) {
        Write-Host '  ISO BOOT BUILD FAILED (expected 512B)' -ForegroundColor Red
        exit 1
    }
    if (!(Test-Path $isoMain) -or (Get-Item $isoMain).Length -ne 16384) {
        Write-Host '  ISO MAIN BUILD FAILED (expected 16384B)' -ForegroundColor Red
        exit 1
    }

    # UEFI 安装器：与 bootx64 同一套 EFI 构建参数，入口 efi_main
    $uiDir = "$bld\uefi-installer"
    if (!(Test-Path $uiDir)) { New-Item -ItemType Directory -Path $uiDir | Out-Null }
    $uiEfi = "$uiDir\BOOTX64.EFI"
    & $nasm -f elf64 -o "$uiDir\isr.o" 'src\boot\uefi\isr.asm' 2>&1
    $uiCf = @('-m64', '-ffreestanding', '-fno-builtin', '-nostdlib',
              '-fno-stack-protector', '-mno-red-zone', '-mno-stack-arg-probe',
              '-fno-asynchronous-unwind-tables', '-fno-unwind-tables',
              '-c', '-o', "$uiDir\installer.o", 'src\boot\uefi\installer.c')
    $out = & $gcc @uiCf 2>&1
    if ($LASTEXITCODE -ne 0 -or !(Test-Path "$uiDir\installer.o")) {
        Write-Host '  UEFI INSTALLER COMPILE FAILED' -ForegroundColor Red
        $out | Select-Object -Last 20 | ForEach-Object { Write-Host "    $_" }
        exit 1
    }
    & $gcc -nostdlib '-Wl,--subsystem,10' '-Wl,-e,efi_main' `
        '-Wl,--image-base,0x140000000' '-Wl,--no-insert-timestamp' `
        -o $uiEfi "$uiDir\installer.o" "$uiDir\isr.o" 2>&1
    if ($LASTEXITCODE -ne 0 -or !(Test-Path $uiEfi)) {
        Write-Host '  UEFI INSTALLER LINK FAILED' -ForegroundColor Red
        exit 1
    }
    Write-Host ("  OK UEFI installer ({0} bytes)" -f (Get-Item $uiEfi).Length) -ForegroundColor Green

    $espInst = "$bld\esp-installer"
    Remove-Item -Recurse -Force $espInst -ErrorAction SilentlyContinue
    New-Item -ItemType Directory -Force -Path "$espInst\EFI\BOOT" | Out-Null
    Copy-Item $uiEfi "$espInst\EFI\BOOT\BOOTX64.EFI" -Force

    $py = Get-Command 'python3' -ErrorAction SilentlyContinue
    if (-not $py) { $py = Get-Command 'python' -ErrorAction SilentlyContinue }
    if (-not $py) {
        Write-Host '  PYTHON NOT FOUND: mkefiimg.py needs Python 3' -ForegroundColor Red
        exit 1
    }
    & $py.Source 'tools\mkefiimg.py' --out $isoEfi --sectors 4096 --src $espInst 2>&1
    if (!(Test-Path $isoEfi)) {
        Write-Host '  EFI IMAGE BUILD FAILED' -ForegroundColor Red
        exit 1
    }

    if (Need-BuildFile "$bld\mkiso.exe" @('tools\mkiso\mkiso.cpp')) {
        & $gpp -std=c++17 -O2 -o "$bld\mkiso.exe" 'tools\mkiso\mkiso.cpp' 2>&1
        if ($LASTEXITCODE -ne 0 -or !(Test-Path "$bld\mkiso.exe")) {
            Write-Host '  MKISO BUILD FAILED' -ForegroundColor Red
            exit 1
        }
    }

    & "$bld\mkiso.exe" --out $isoOut --payload $guiInstallerImg `
        --bios-boot $isoBoot --bios-main $isoMain --efi $isoEfi 2>&1
    if (!(Test-Path $isoOut)) {
        Write-Host '  ISO BUILD FAILED' -ForegroundColor Red
        exit 1
    }
    $ifo = Get-Item $isoOut
    Write-Host ("  OK saylter-installer.iso ({0:N0} bytes / BIOS+UEFI bootable)" -f $ifo.Length) -ForegroundColor Green
}
