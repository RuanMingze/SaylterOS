# ============================================================
# write-usb.ps1 - 把 SaylterOS 镜像写入物理 U 盘（需要管理员）
# ------------------------------------------------------------
# 只允许写入 BusType=USB、非系统/引导盘。写入前会再次核对磁盘，
# 默认要求交互输入 WRITE 确认（自动化时传 -Yes）。
#
# 用法（管理员 PowerShell）：
#   .\tools\write-usb.ps1 -DiskNumber 1
#   .\tools\write-usb.ps1 -DiskNumber 1 -Image build\saylter-ide.img -Yes
# ============================================================

param(
    [int]$DiskNumber = 1,
    [string]$Image = 'build\saylter-ide.img',
    [switch]$Yes
)

$ErrorActionPreference = 'Stop'
$log = 'build\usb-write.log'
if (!(Test-Path 'build')) { New-Item -ItemType Directory -Path 'build' | Out-Null }
Set-Content -LiteralPath $log -Value '' -NoNewline

function Log([string]$m) {
    Write-Host $m
    Add-Content -LiteralPath $log -Value $m
}

# ---- 管理员检查 ----
$id = [Security.Principal.WindowsIdentity]::GetCurrent()
$pr = New-Object Security.Principal.WindowsPrincipal($id)
if (-not $pr.IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)) {
    Log 'ERROR: run this script as Administrator.'
    exit 1
}

# ---- 目标盘核对 ----
$disk = Get-Disk -Number $DiskNumber -ErrorAction Stop
Log ("Disk {0}: {1}" -f $disk.Number, $disk.FriendlyName)
Log ("  BusType={0}  Size={1} bytes ({2:N2} GB)  Style={3}" -f
     $disk.BusType, $disk.Size, ($disk.Size / 1GB), $disk.PartitionStyle)
Log ("  IsBoot={0}  IsSystem={1}" -f $disk.IsBoot, $disk.IsSystem)

if ($disk.IsBoot -or $disk.IsSystem) {
    Log 'ERROR: refusing to write the boot/system disk.'
    exit 1
}
if ($disk.BusType -ne 'USB') {
    Log ("ERROR: disk {0} is {1}, not USB." -f $DiskNumber, $disk.BusType)
    exit 1
}
if ($disk.Size -lt 3GB) {
    Log 'ERROR: target disk is smaller than 3 GB.'
    exit 1
}

$imgPath = (Resolve-Path -LiteralPath $Image).Path
$len = (Get-Item -LiteralPath $imgPath).Length
Log ("Image: {0} ({1} bytes)" -f $imgPath, $len)
if ($len -gt $disk.Size) {
    Log 'ERROR: image is larger than the target disk.'
    exit 1
}

if (-not $Yes) {
    $ans = Read-Host ("Type WRITE to erase disk {0} ({1})" -f $DiskNumber, $disk.FriendlyName)
    if ($ans -ne 'WRITE') { Log 'Aborted.'; exit 1 }
}

# ---- 卸下卷，避免卷缓存与裸写冲突 ----
# 可移动介质不支持 offline（会报 "Removable media cannot be set to
# offline"），而 Windows 拒绝对"已挂载卷覆盖的扇区"做裸写（表现为
# 写到 2% 左右突然 Access Denied）。盘符可以删，但卷 GUID 路径删不掉，
# 且本机 Storage 模块没有 Dismount-Volume 这个 cmdlet，所以直接用
# FSCTL_LOCK_VOLUME + FSCTL_DISMOUNT_VOLUME 把卷强制下线。
try { Set-Disk -Number $DiskNumber -IsOffline $true -ErrorAction Stop } catch {
    Log ("WARN: could not take disk offline: {0}" -f $_.Exception.Message)
}

if (-not ('SaylterVol' -as [type])) {
    Add-Type -TypeDefinition @'
using System;
using System.Runtime.InteropServices;
public static class SaylterVol {
    [DllImport("kernel32.dll", SetLastError = true, CharSet = CharSet.Unicode)]
    public static extern IntPtr CreateFileW(string name, uint access, uint share,
        IntPtr sec, uint disp, uint flags, IntPtr tmpl);
    [DllImport("kernel32.dll", SetLastError = true)]
    public static extern bool DeviceIoControl(IntPtr h, uint code,
        IntPtr inBuf, uint inSize, IntPtr outBuf, uint outSize,
        out uint ret, IntPtr ov);
    [DllImport("kernel32.dll", SetLastError = true)]
    public static extern bool CloseHandle(IntPtr h);
}
'@
}

$FSCTL_LOCK_VOLUME     = 0x00090018
$FSCTL_DISMOUNT_VOLUME = 0x00090020
$VOL_ACCESS            = [Convert]::ToUInt32('C0000000', 16)  # GENERIC_READ | GENERIC_WRITE

function Dismount-RawVolume([string]$path) {
    $h = [SaylterVol]::CreateFileW($path, $VOL_ACCESS, 3,
                                   [IntPtr]::Zero, 3, 0, [IntPtr]::Zero)
    if ($h.ToInt64() -eq -1) {
        $err = [Runtime.InteropServices.Marshal]::GetLastWin32Error()
        Log ("  WARN: open {0} failed ({1})" -f $path, $err)
        return $false
    }
    [uint32]$br = 0
    $locked = $false
    $dismounted = $false
    for ($try = 0; $try -lt 8; $try++) {
        $locked = [SaylterVol]::DeviceIoControl($h, $FSCTL_LOCK_VOLUME,
                    [IntPtr]::Zero, 0, [IntPtr]::Zero, 0, [ref]$br, [IntPtr]::Zero)
        if ($locked) { break }
        Start-Sleep -Milliseconds 250
    }
    if ($locked) {
        $dismounted = [SaylterVol]::DeviceIoControl($h, $FSCTL_DISMOUNT_VOLUME,
                        [IntPtr]::Zero, 0, [IntPtr]::Zero, 0, [ref]$br, [IntPtr]::Zero)
    }
    [void][SaylterVol]::CloseHandle($h)
    Log ("  {0}: lock={1} dismount={2}" -f $path, $locked, $dismounted)
    return $dismounted
}

$volPaths = @()
try {
    foreach ($p in @(Get-Partition -DiskNumber $DiskNumber -ErrorAction Stop)) {
        foreach ($ap in @($p.AccessPaths)) {
            if ($ap) { $volPaths += $ap.TrimEnd('\') }
        }
        try {
            $vol = $p | Get-Volume -ErrorAction Stop
            if ($vol -and $vol.DriveLetter) {
                $volPaths += ('\\.\' + $vol.DriveLetter + ':')
            }
        } catch {}
    }
} catch {
    Log ("WARN: enumerate partitions failed: {0}" -f $_.Exception.Message)
}
$volPaths = @($volPaths | Select-Object -Unique)
$dismountedAny = $false
if ($volPaths.Count -eq 0) {
    Log '  no mounted volume path found on this disk'
} else {
    foreach ($vp in $volPaths) {
        if (Dismount-RawVolume $vp) { $dismountedAny = $true }
    }
}
if (!$dismountedAny) {
    Log 'WARN: no volume could be locked/dismounted.'
    Log 'Hint: run "select disk 1`r`nclean" through diskpart, then run this script again.'
}
Start-Sleep -Milliseconds 900

# ---- 裸写 ----
$dev = "\\.\PhysicalDrive$DiskNumber"
Log ("Writing to {0} ..." -f $dev)
$src = [IO.File]::OpenRead($imgPath)
$dst = [IO.File]::Open($dev, [IO.FileMode]::Open, [IO.FileAccess]::ReadWrite, [IO.FileShare]::ReadWrite)
try {
    # 先探一下 ESP 起始扇区是否可写：卷没卸干净时这里就会 Access Denied，
    # 避免写到一半才失败（那时 U 盘已经是半覆盖状态）。
    $hdr = New-Object byte[] 512
    [void]$src.Read($hdr, 0, 512)
    $src.Position = 0
    $espLba = [BitConverter]::ToUInt32($hdr, 446 + 8)
    if ($espLba -gt 0) {
        try {
            $dst.Seek([int64]$espLba * 512, [IO.SeekOrigin]::Begin) | Out-Null
            $dst.Write((New-Object byte[] 512), 0, 512)
            $dst.Seek(0, [IO.SeekOrigin]::Begin) | Out-Null
            Log ("  write probe OK at ESP LBA {0}" -f $espLba)
        } catch {
            Log ("ERROR: disk is still write-protected at LBA {0}: {1}" -f $espLba, $_.Exception.Message)
            Log 'Hint: another handle still holds the volume. Replug the USB drive and run again.'
            exit 1
        }
    }

    $buf = New-Object byte[] (1MB)
    [int64]$done = 0
    $lastPct = -1
    while ($done -lt $len) {
        $n = $src.Read($buf, 0, $buf.Length)
        if ($n -le 0) { break }
        $dst.Write($buf, 0, $n)
        $done += $n
        $pct = [int](($done * 100) / $len)
        if ($pct -ne $lastPct) {
            $lastPct = $pct
            Write-Host ("  {0}%" -f $pct)
        }
    }
    $dst.Flush($true)
} finally {
    try { $dst.Close() } catch {
        Log ("WARN: close device handle: {0}" -f $_.Exception.Message)
    }
    $src.Close()
}
if ($done -ne $len) {
    Log ("ERROR: short write ({0} of {1} bytes)." -f $done, $len)
    exit 1
}
Log 'Write complete.'

# ---- 回读校验 MBR / ESP / 内核长度签名 ----
$dst = [IO.File]::Open($dev, [IO.FileMode]::Open, [IO.FileAccess]::ReadWrite, [IO.FileShare]::ReadWrite)
try {
    $mbr = New-Object byte[] 512
    $dst.Seek(0, [IO.SeekOrigin]::Begin) | Out-Null
    [void]$dst.Read($mbr, 0, 512)
    $sigOk = ($mbr[510] -eq 0x55 -and $mbr[511] -eq 0xAA)
    $kOk = ($mbr[440] -eq [byte][char]'S' -and $mbr[441] -eq [byte][char]'L' -and
            $mbr[442] -eq [byte][char]'Y' -and $mbr[443] -eq [byte][char]'K')
    $espLba = [BitConverter]::ToUInt32($mbr, 446 + 8)
    $espType = $mbr[446 + 4]
    $ksectors = [int]$mbr[444] -bor ([int]$mbr[445] -shl 8)
    Log ("MBR: 55AA={0} SLYK={1} espType=0x{2:X2} espLba={3} kernelSectors={4}" -f
         $sigOk, $kOk, $espType, $espLba, $ksectors)

    $esp = New-Object byte[] 512
    $dst.Seek([int64]$espLba * 512, [IO.SeekOrigin]::Begin) | Out-Null
    [void]$dst.Read($esp, 0, 512)
    $fat = ([Text.Encoding]::ASCII.GetString($esp, 54, 5) -eq 'FAT16') -or
           ([Text.Encoding]::ASCII.GetString($esp, 54, 5) -eq 'FAT12')
    Log ("ESP: FAT={0} oem={1}" -f $fat, [Text.Encoding]::ASCII.GetString($esp, 3, 8))
} finally {
    $dst.Close()
}

# ---- 恢复在线 ----
try { Set-Disk -Number $DiskNumber -IsOnline $true -ErrorAction SilentlyContinue } catch {}
Log 'Done. Remove the USB drive, then boot the target machine via UEFI (disable Secure Boot if needed).'
