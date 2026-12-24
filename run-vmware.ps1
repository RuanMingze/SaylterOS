# ============================================================
# run-vmware.ps1 - 用 VMware Workstation 运行 SaylterOS（用户入口）
# ------------------------------------------------------------
# 默认行为是"给用户开机"：
#   - 有更新过的镜像就转成 vmdk；
#   - 弹出 VMware 窗口，用户可以直接在系统里操作；
#   - 脚本启动完就返回，虚拟机继续运行，不会被脚本关掉。
#
# 调试取证才用参数切换：
#   -Headless          不弹窗口后台跑（脚本仍立即返回）
#   -Capture           后台跑 + 等若干秒 + 把串口日志完整打印出来
#                      （默认打印完就关机；加 -Keep 保留运行）
#
# 为什么默认用 VMware 而不是 QEMU：
#   QEMU 在这台机器上只有 tcg / whpx 两个加速器。tcg 是纯软件模拟，
#   启动到桌面要几分钟；whpx 必须先启用 Hyper-V，而启用后 VMware
#   会转入 WHPX 兼容模式并变慢。VMware 直接用 VT-x，不开 Hyper-V
#   就能满速，所以用户日常运行与验证都走它。
#
# 用法：
#   .\run-vmware.ps1                 # 打开窗口，把系统跑起来
#   .\run-vmware.ps1 -Restart        # 已经在运行时强制重启（先转镜像）
#   .\run-vmware.ps1 -NoConvert      # 镜像没变时跳过 raw->vmdk 转换
#   .\run-vmware.ps1 -Capture -WaitSec 90   # 调试：后台跑、等 90 秒、打印串口
#   .\run-vmware.ps1 -Headless       # 后台跑，不弹窗口
# ============================================================

param(
    [switch]$Restart,
    [switch]$NoConvert,
    [switch]$Headless,
    [switch]$Capture,
    [switch]$Keep,
    [int]$WaitSec = 45,
    [string]$Image = 'build\saylter-ide.img'
)

$ErrorActionPreference = 'Stop'

$vmDir = 'build\vmware\saylter'
$vmx = Join-Path $vmDir 'saylter.vmx'
$vmdk = Join-Path $vmDir 'saylter-ide.vmdk'
$serial = Join-Path $vmDir 'serial.log'

# ---- 定位 vmrun ----
# 这台机器的 E 盘留着多次重装系统后的残留目录（Program Files (x6) /
# (x86) / (x32) 里都有 "VMware\VMware Workstation"），其中只有一个是
# 真正装好的。判定顺序必须是：
#   1) 注册表 InstallPath —— 只有当前生效的安装会写这里；
#   2) 常见路径兜底；
#   3) PATH。
# 不要按目录名猜：空壳目录照样存在，猜错只会得到一个报错的 vmrun。
$vmCandidates = New-Object System.Collections.Generic.List[string]

foreach ($k in @(
    'HKLM:\SOFTWARE\WOW6432Node\VMware, Inc.\VMware Workstation',
    'HKLM:\SOFTWARE\VMware, Inc.\VMware Workstation')) {
    $installPath = $null
    if (Test-Path $k) {
        $installPath = (Get-ItemProperty $k -ErrorAction SilentlyContinue).InstallPath
    }
    if ($installPath) {
        $vmCandidates.Add((Join-Path $installPath 'vmrun.exe'))
    }
}

foreach ($p in @(
    'E:\Program Files (x6)\VMware\VMware Workstation\vmrun.exe',
    'E:\Program Files (x86)\VMware\VMware Workstation\vmrun.exe',
    'C:\Program Files (x86)\VMware\VMware Workstation\vmrun.exe',
    'C:\Program Files\VMware\VMware Workstation\vmrun.exe')) {
    $vmCandidates.Add($p)
}

$vmrun = $null
foreach ($p in $vmCandidates) {
    if ($p -and (Test-Path $p)) { $vmrun = $p; break }
}
if (-not $vmrun) {
    $cmd = Get-Command 'vmrun' -ErrorAction SilentlyContinue
    if ($cmd) { $vmrun = $cmd.Source }
}
if (-not $vmrun) {
    Write-Host 'ERROR: vmrun.exe not found（VMware Workstation 未安装或注册表无 InstallPath）。' -ForegroundColor Red
    exit 1
}

# 打印实际使用的版本：盘上有多个残留安装时，这一行是唯一能确认
# "到底跑的是哪一套"的证据。
$vmrunVer = (Get-Item $vmrun).VersionInfo.FileVersion
Write-Host ("vmrun: {0} ({1})" -f $vmrun, $vmrunVer)

# ---- 定位 qemu-img（只用于 raw -> vmdk 转换，不跑虚拟机） ----
$qemuImg = $null
$cmd = Get-Command 'qemu-img' -ErrorAction SilentlyContinue
if ($cmd) { $qemuImg = $cmd.Source }
if (-not $qemuImg) {
    foreach ($p in @(
        'D:\msys2-64\mingw64\bin\qemu-img.exe',
        'D:\msys2-64\ucrt64\bin\qemu-img.exe')) {
        if (Test-Path $p) { $qemuImg = $p; break }
    }
}
if (-not $qemuImg -and -not $NoConvert) {
    Write-Host 'ERROR: qemu-img.exe not found（需要它把 raw 镜像转成 vmdk）。' -ForegroundColor Red
    exit 1
}

if (-not (Test-Path $Image)) {
    Write-Host ("ERROR: 镜像不存在: {0}，先跑 .\build.ps1" -f $Image) -ForegroundColor Red
    exit 1
}

# ---- 虚拟机描述文件（不存在就生成一份等价配置） ----
if (-not (Test-Path $vmDir)) {
    New-Item -ItemType Directory -Force -Path $vmDir | Out-Null
}
if (-not (Test-Path $vmx)) {
    Write-Host "Creating VM definition: $vmx"
    $vmxText = @'
.encoding = "windows-1252"
config.version = "8"
virtualHW.version = "21"
displayName = "SaylterOS"
guestOS = "ubuntu-64"
firmware = "bios"

memsize = "512"
numvcpus = "1"

ide0:0.present = "TRUE"
ide0:0.fileName = "saylter-ide.vmdk"
ide0:0.deviceType = "disk"

serial0.present = "TRUE"
serial0.fileType = "file"
serial0.fileName = "serial.log"
serial0.tryNoRxLoss = "FALSE"

floppy0.present = "FALSE"
usb.present = "FALSE"
sound.present = "FALSE"

ethernet0.present = "TRUE"
ethernet0.connectionType = "nat"
ethernet0.virtualDev = "e1000"
ethernet0.addressType = "generated"

svga.autodetect = "FALSE"
svga.maxWidth = "1600"
svga.maxHeight = "900"
svga.vramSize = "16777216"
mks.enable3d = "FALSE"

vmmouse.present = "TRUE"
tools.syncTime = "FALSE"
isolation.tools.copy.disable = "FALSE"
isolation.tools.paste.disable = "FALSE"
isolation.tools.dnd.disable = "FALSE"
isolation.tools.hgfs.disable = "FALSE"

powerType.powerOff = "soft"
powerType.reset = "soft"
'@
    Set-Content -Path $vmx -Value $vmxText -Encoding ASCII
}

$vmxAbs = (Resolve-Path $vmx).Path

# ---- 是否已经在运行 ----
$runningList = & $vmrun -T ws list 2>&1
$isRunning = $false
foreach ($line in $runningList) {
    if (([string]$line).Trim() -eq $vmxAbs) { $isRunning = $true }
}

if ($isRunning -and -not $Restart) {
    # 用户模式：已经在跑就不打扰，直接告诉他在哪。
    Write-Host 'SaylterOS 虚拟机已经在运行。' -ForegroundColor Yellow
    Write-Host ("  vmx: {0}" -f $vmxAbs)
    Write-Host '  想用新镜像重启：.\run-vmware.ps1 -Restart'
    exit 0
}

if ($isRunning) {
    Write-Host 'Stopping running VM (hard)...'
    & $vmrun -T ws stop $vmx hard 2>&1 | ForEach-Object { Write-Host $_ }
    Start-Sleep -Seconds 3
}

# 串口日志被 VMware 独占；而且文件存在时 VMware 会在启动前弹一个
# "替换还是附加"的模态框，用户模式下没人愿意点它。
# 所以每次启动前都清掉：串口日志是给调试看的，不需要跨轮累积。
Remove-Item $serial -ErrorAction SilentlyContinue

# ---- raw -> vmdk ----
if (-not $NoConvert) {
    Write-Host ("===== convert {0} -> {1} =====" -f $Image, $vmdk)
    & $qemuImg convert -f raw -O vmdk $Image $vmdk
    if ($LASTEXITCODE -ne 0) {
        Write-Host 'ERROR: qemu-img convert failed' -ForegroundColor Red
        exit 1
    }
}

# ---- 启动 ----
# 默认 gui：用户直接看到窗口并操作。
# -Headless / -Capture：nogui，脚本不占窗口。
$mode = 'gui'
if ($Headless -or $Capture) { $mode = 'nogui' }

Write-Host ("===== start VM ({0}) =====" -f $mode)
& $vmrun -T ws start $vmx $mode 2>&1 | ForEach-Object { Write-Host $_ }
if ($LASTEXITCODE -ne 0) {
    Write-Host 'ERROR: vmrun start failed' -ForegroundColor Red
    exit 1
}

if ($mode -eq 'gui') {
    Write-Host 'SaylterOS 已启动。关掉 VMware 窗口即可关机（或在系统里执行 poweroff）。'
    exit 0
}

if (-not $Capture) {
    Write-Host 'SaylterOS 已在后台启动（无窗口）。'
    exit 0
}

# ---- 调试取证：等待 + 完整回显串口日志 ----
Write-Host ("===== waiting {0}s for boot =====" -f $WaitSec)
Start-Sleep -Seconds $WaitSec

if (Test-Path $serial) {
    Write-Host '===== serial.log (full) ====='
    Get-Content -Path $serial
    Write-Host '===== end of serial.log ====='
} else {
    Write-Host 'WARN: serial.log 还没生成（虚拟机可能还没进内核）。' -ForegroundColor Yellow
}

if (-not $Keep) {
    Write-Host 'Stopping VM...'
    & $vmrun -T ws stop $vmx hard 2>&1 | ForEach-Object { Write-Host $_ }
} else {
    Write-Host 'VM 保持运行（-Keep）。'
}
