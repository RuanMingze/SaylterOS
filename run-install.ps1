# ============================================================
# SaylterOS 安装器启动脚本
# ------------------------------------------------------------
# 默认使用完整系统安装镜像（build\saylter-installer.img，与
# saylter-ide.img 同尺寸），安装后系统包含全部应用、壁纸与字体。
# -LegacyInstaller 时改用旧文本安装镜像（saylter-installer-legacy.img）。
#
# 用法：
#   .\run-install.ps1                                  # 默认目标盘
#   .\run-install.ps1 -Target D:\vms\saylter.img       # 指定其他虚拟磁盘
#   .\run-install.ps1 -LegacyInstaller                 # 旧文本安装器
# ============================================================

param(
    [string]$Target = 'build\saylter-target.img',
    [int]$SizeMB = 160,
    [int]$MemoryMB = 256,
    [switch]$LegacyInstaller
)

# 安装结束会直接从目标盘引导新系统；SlyzFS 模块需要 64MB 起始 + 48MB BSS，
# 内存太小会让文件系统加载失败（字体缺失、文字乱码）。这里兜底提高。
if ($MemoryMB -lt 192) {
    Write-Host ("Memory {0} MB is below the 192 MB SlyzFS requirement; using 256 MB." -f $MemoryMB) -ForegroundColor Yellow
    $MemoryMB = 256
}

$installer = if ($LegacyInstaller) { 'build\saylter-installer-legacy.img' } else { 'build\saylter-installer.img' }
$minSectors = 65536     # SlyzFS format_disk 下限（32MB）
if (!$LegacyInstaller -and (Test-Path -LiteralPath $installer)) {
    try {
        $fs = [IO.File]::OpenRead((Resolve-Path -LiteralPath $installer))
        $fs.Seek(8190 * 512, [IO.SeekOrigin]::Begin) | Out-Null
        $marker = New-Object byte[] 512
        $fs.Read($marker, 0, 512) | Out-Null
        $fs.Close()
        if ([Text.Encoding]::ASCII.GetString($marker, 0, 8) -eq 'SLYINST2') {
            $payload = [BitConverter]::ToUInt32($marker, 12)
            if ($payload -gt $minSectors) { $minSectors = [int]$payload }
        }
    } catch {
        Write-Host '  WARN: cannot read installer marker, using default minimum size.' -ForegroundColor Yellow
    }
}
$minBytes = [int64]$minSectors * 512

# qemu 解析：优先 PATH，其次 msys2 固定安装位置
$qemu = $null
$cmd = Get-Command 'qemu-system-x86_64' -ErrorAction SilentlyContinue
if ($cmd) { $qemu = $cmd.Source }
if (-not $qemu) {
    $fallback = 'D:\msys2-64\ucrt64\bin\qemu-system-x86_64.exe'
    if (Test-Path $fallback) { $qemu = $fallback }
}
if (-not $qemu) {
    Write-Host 'qemu-system-x86_64 not found (PATH or D:\msys2-64\ucrt64\bin).' -ForegroundColor Red
    exit 1
}

if (-not (Test-Path -LiteralPath $installer)) {
    Write-Host ("Installer image missing: {0}. Run .\build.ps1 first." -f $installer) -ForegroundColor Red
    exit 1
}

$targetDir = Split-Path -Parent $Target
if ($targetDir -and -not (Test-Path $targetDir)) {
    New-Item -ItemType Directory -Path $targetDir -Force | Out-Null
}

if (-not (Test-Path $Target)) {
    if ($SizeMB -lt 32) {
        Write-Host 'SizeMB must be at least 32 (SlyzFS minimum).' -ForegroundColor Red
        exit 1
    }
    $sizeBytes = [int64]$SizeMB * 1MB
    # 完整系统安装镜像需要整盘复制，目标盘必须不小于 payload。
    if ($sizeBytes -lt $minBytes) {
        $needMB = [int][math]::Ceiling($minBytes / 1MB)
        Write-Host ("Target size {0} MB is smaller than installer payload ({1} MB)." -f $SizeMB, $needMB) -ForegroundColor Red
        Write-Host ("Use -SizeMB {0} or larger." -f $needMB) -ForegroundColor Yellow
        exit 1
    }
    Write-Host ("Creating target disk: {0} ({1} MB)" -f $Target, $SizeMB)
    & fsutil file createnew $Target $sizeBytes 2>$null | Out-Null
    & fsutil sparse setflag $Target 2>$null | Out-Null
} else {
    $len = (Get-Item $Target).Length
    if ($len -lt $minBytes) {
        Write-Host ("Target disk too small: {0} ({1} bytes, need >= {2})." -f $Target, $len, $minBytes) -ForegroundColor Red
        exit 1
    }
    Write-Host ("Target disk exists: {0} ({1} bytes). It will be overwritten." -f $Target, $len)
}

Write-Host ("Installer : {0}" -f $installer)
Write-Host ("Target    : {0}" -f $Target)
Write-Host ("QEMU      : {0}  (-m {1} MB)" -f $qemu, $MemoryMB)
Write-Host 'Serial log: build\serial-install.log'

# 注意：这里不能加 -snapshot，否则安装结果不会写回目标镜像。
# 安装介质是硬盘镜像，用 xHCI + usb-storage 挂载，bootindex=0 保证
# BIOS 先启动安装器；目标盘仍是 IDE 主盘（0x1F0），与安装器内部的
# ATA 写入端口一致。
& $qemu -machine pc -cpu qemu64 -m $MemoryMB -display gtk `
  -device qemu-xhci,id=xhci `
  -drive "if=none,id=inst,format=raw,file=$installer" `
  -device "usb-storage,drive=inst,bus=xhci.0,bootindex=0" `
  -drive "if=ide,index=0,format=raw,file=$Target" `
  -serial "file:build/serial-install.log" `
  -boot c -no-reboot
