<#
.SYNOPSIS
    读取 SaylterOS 启动盘的裸启动日志。

.DESCRIPTION
    SaylterOS 在实机上不依赖串口也能留下启动证据，全部写在引导盘的
    固定裸扇区里，不经过任何文件系统：

        LBA 7280  引导器原始快照（pm.asm，每次启动写一次）
                  +0x00  0x7D90..0x7DEF：阶段码 / 恢复槽 / 缺页现场
                  +0x60  0x7DF0..0x7E0F：VBE 结果 + EDID 结论
        LBA 7296  内核可读日志（debug.c，最多少 128 个扇区 = 64KB）
                  纯 ASCII 文本，按行刷盘

    本脚本把这两块读出来并按人话解释。适用场景：机器黑屏、没有串口、
    系统起不来——拔下 U 盘插到 Windows 上，用管理员权限跑这个脚本。

.PARAMETER Image
    镜像文件路径（build\saylter-ide.img 之类）。与 -Disk 二选一。

.PARAMETER Disk
    物理盘编号（0=PhysicalDrive0）。与 -Image 二选一。
    读物理盘需要管理员权限。

.PARAMETER OutFile
    可选的输出文件路径，同时把结果写成文本。

.EXAMPLE
    .\read-bootlog.ps1 -Disk 1
    读取 \\.\PhysicalDrive1（通常是 U 盘）上的日志。

.EXAMPLE
    .\read-bootlog.ps1 -Image ..\build\saylter-ide.img
    读取 QEMU 镜像里的日志。
#>
[CmdletBinding()]
param(
    [string]$Image = '',
    [int]$Disk = -1,
    [string]$OutFile = ''
)

$ErrorActionPreference = 'Stop'

$RAW_SNAPSHOT_LBA = 7280
$RAW_LOG_LBA      = 7296
$RAW_LOG_SECTORS  = 128
$SECTOR           = 512

$script:lines = New-Object System.Collections.Generic.List[string]

function Write-Line {
    param([string]$Text = '')
    $script:lines.Add($Text)
    Write-Host $Text
}

function Format-Hex2 {
    param([int]$Value)
    return ('0x{0:X2}' -f $Value)
}

function Format-Hex4 {
    param([int]$Value)
    return ('0x{0:X4}' -f $Value)
}

function Format-Hex8 {
    param([long]$Value)
    return ('0x{0:X8}' -f $Value)
}

function Read-Sectors {
    param(
        [System.IO.Stream]$Stream,
        [long]$Lba,
        [int]$Count
    )
    $buffer = New-Object byte[] ($Count * $SECTOR)
    $Stream.Seek($Lba * $SECTOR, [System.IO.SeekOrigin]::Begin) | Out-Null
    $read = 0
    while ($read -lt $buffer.Length) {
        $n = $Stream.Read($buffer, $read, $buffer.Length - $read)
        if ($n -le 0) {
            throw ("读取失败：LBA {0} 只读到 {1}/{2} 字节" -f $Lba, $read, $buffer.Length)
        }
        $read += $n
    }
    return $buffer
}

function Get-U16 {
    param([byte[]]$Buf, [int]$Offset)
    return [int]$Buf[$Offset] -bor ([int]$Buf[$Offset + 1] -shl 8)
}

function Get-U32 {
    param([byte[]]$Buf, [int]$Offset)
    $v = [long]$Buf[$Offset]
    $v = $v -bor ([long]$Buf[$Offset + 1] -shl 8)
    $v = $v -bor ([long]$Buf[$Offset + 2] -shl 16)
    $v = $v -bor ([long]$Buf[$Offset + 3] -shl 24)
    return $v
}

function Get-U64 {
    param([byte[]]$Buf, [int]$Offset)
    $lo = Get-U32 $Buf $Offset
    $hi = Get-U32 $Buf ($Offset + 4)
    return ($lo -bor ($hi -shl 32))
}

# ------------------------------------------------------------
# 阶段码解释表：必须与 src\boot\pm.asm 的 STAGE_* 常量一一对应。
# ------------------------------------------------------------
$stageNames = @{
    0 = '没有写入（pm.asm 未开始或已被清空）'
    1 = '已进入 pm.bin（实模式）'
    2 = 'VBE 4F00 完成（BIOS 报告了模式列表）'
    3 = 'VBE 模式设置完成（已切到图形模式）'
    4 = '开始用 BIOS INT 13h 读内核'
    5 = '内核读取完成'
    6 = '即将进入 32 位保护模式'
    7 = '已进入 64 位长模式（此时 BIOS 不可用）'
}

function Open-BootSource {
    if ($Image -ne '') {
        if (!(Test-Path $Image)) {
            throw "镜像文件不存在：$Image"
        }
        return [System.IO.File]::Open(
            (Resolve-Path $Image).Path,
            [System.IO.FileMode]::Open,
            [System.IO.FileAccess]::Read,
            [System.IO.FileShare]::ReadWrite)
    }
    if ($Disk -ge 0) {
        $path = "\\.\PhysicalDrive$Disk"
        return New-Object System.IO.FileStream(
            $path,
            [System.IO.FileMode]::Open,
            [System.IO.FileAccess]::Read,
            [System.IO.FileShare]::ReadWrite,
            $SECTOR,
            [System.IO.FileOptions]::None)
    }
    throw '必须指定 -Image 或 -Disk。'
}

$stream = $null
try {
    $stream = Open-BootSource

    Write-Line '============================================================'
    Write-Line ' SaylterOS 启动日志'
    if ($Image -ne '') {
        Write-Line (" 来源：镜像 {0}" -f (Resolve-Path $Image).Path)
    } else {
        Write-Line (" 来源：\\.\PhysicalDrive{0}" -f $Disk)
    }
    Write-Line (" 时间：{0}" -f (Get-Date -Format 'yyyy-MM-dd HH:mm:ss'))
    Write-Line '============================================================'
    Write-Line ''

    # ---------------- 第一块：引导器原始快照 ----------------
    Write-Line ("---- LBA {0}：引导器原始快照 ----" -f $RAW_SNAPSHOT_LBA)
    $snap = Read-Sectors -Stream $stream -Lba $RAW_SNAPSHOT_LBA -Count 1

    $stage = [int]$snap[0x0C]
    $recovery = Get-U32 $snap 0x08
    $pfRip = Get-U64 $snap 0x38
    $pfCr2 = Get-U64 $snap 0x40
    $pfErr = Get-U64 $snap 0x48

    # 0x08 同时是 RECOVERY_SLOT：pm.asm 只在 bit31 置位时才算有效。
    $recoveryValid = (($recovery -band 0x80000000) -ne 0)
    $recoveryValue = ($recovery -band 0x00000001)

    $vbeMagic  = Get-U16 $snap 0x60
    $vbeFb     = Get-U32 $snap 0x62
    $vbeW      = Get-U16 $snap 0x66
    $vbeH      = Get-U16 $snap 0x68
    $vbeBpp    = [int]$snap[0x6A]
    $vbePitch  = Get-U16 $snap 0x6B
    $vbeStatus = Get-U16 $snap 0x70
    $vbeMode   = Get-U16 $snap 0x72
    $edidW     = Get-U16 $snap 0x74
    $edidH     = Get-U16 $snap 0x76
    $edidOk    = [int]$snap[0x78]

    $stageText = $stageNames[$stage]
    if ($null -eq $stageText) { $stageText = '未知阶段码' }

    Write-Line ("  阶段码          : {0}  ({1})" -f $stage, $stageText)
    if ($recoveryValid) {
        Write-Line ("  恢复环境标志    : {0}" -f $(if ($recoveryValue -ne 0) { '本次进入恢复环境' } else { '正常启动' }))
    } else {
        Write-Line  '  恢复环境标志    : 无效（引导器没有写过这一槽）'
    }

    Write-Line ''
    Write-Line ("  VBE magic       : {0}  ({1})" -f (Format-Hex4 $vbeMagic), $(if ($vbeMagic -eq 0xA1B2) { '成功' } else { '失败' }))
    Write-Line ("  VBE 返回码      : {0}" -f (Format-Hex4 $vbeStatus))
    Write-Line ("  VBE 模式号      : {0}" -f (Format-Hex4 $vbeMode))
    if ($vbeMagic -eq 0xA1B2) {
        Write-Line ("  帧缓冲          : {0}   {1}x{2}  {3}bpp  pitch={4}" -f (Format-Hex8 $vbeFb), $vbeW, $vbeH, $vbeBpp, $vbePitch)
    } else {
        Write-Line  '  帧缓冲          : 无效（BIOS 没有交出可用的 32bpp 线性帧缓冲）'
    }
    if ($edidOk -eq 1) {
        Write-Line ("  EDID 原生分辨率 : {0}x{1}" -f $edidW, $edidH)
    } else {
        Write-Line  '  EDID 原生分辨率 : 未读到（BIOS 不支持 DDC，或显示器没回 EDID）'
    }

    Write-Line ''
    if ($pfCr2 -ne 0) {
        Write-Line ("  最近缺页现场    : RIP={0} CR2={1} err={2}" -f (Format-Hex8 $pfRip), (Format-Hex8 $pfCr2), (Format-Hex8 $pfErr))
        Write-Line  '                    引导器在跳进内核之前记录，非 0 表示进内核前就发生过缺页。'
    } else {
        Write-Line  '  最近缺页现场    : 无'
    }

    Write-Line ''
    Write-Line '---- 诊断结论 ----'
    if ($vbeMagic -eq 0xA1B2) {
        Write-Line '  BIOS 图形模式设置成功：帧缓冲可用。'
        Write-Line ('  如果屏幕仍然全黑，问题出在内核侧（启动画面绘制之前），')
        Write-Line ('  请对照下面的内核日志确认最后打印到哪一行。')
    } elseif ($vbeStatus -ne 0) {
        Write-Line ("  VBE 在 4F00/4F02/4F01 阶段失败，返回码 {0}。" -f (Format-Hex4 $vbeStatus))
        Write-Line '  0x014F 以外的值都表示 BIOS 拒绝；此时内核会退到 80x25 文本模式。'
        Write-Line '  如果连文本都没有，说明 BIOS 把显示留在了图形模式（固件 Logo 之后）。'
    } else {
        Write-Line '  引导器没有留下 VBE 结果：pm.asm 可能在读盘阶段就停了。'
        Write-Line '  对照阶段码：<= 3 表示卡在引导器，>= 4 表示已经开始读内核。'
    }

    Write-Line ''
    Write-Line '============================================================'
    Write-Line ("---- LBA {0}：内核可读日志 ----" -f $RAW_LOG_LBA)

    $logBuf = Read-Sectors -Stream $stream -Lba $RAW_LOG_LBA -Count $RAW_LOG_SECTORS

    # 日志是纯 ASCII，扇区尾部的 0 填充要截掉。逐扇区取有效长度，
    # 遇到整扇区全 0 视为日志结束：这样不会把后面的空扇区也算进来。
    $text = New-Object System.Text.StringBuilder
    $ended = $false
    for ($i = 0; $i -lt $RAW_LOG_SECTORS; $i++) {
        $off = $i * $SECTOR
        $len = 0
        for ($j = 0; $j -lt $SECTOR; $j++) {
            $b = $logBuf[$off + $j]
            if ($b -eq 0) { break }
            $len++
        }
        if ($len -eq 0) {
            $ended = $true
            break
        }
        $chunk = New-Object byte[] $len
        [Array]::Copy($logBuf, $off, $chunk, 0, $len)
        [void]$text.Append([System.Text.Encoding]::ASCII.GetString($chunk))
    }

    $logText = $text.ToString()
    if ($logText.Length -eq 0) {
        Write-Line '  （空）内核还没走到开启裸日志那一步，或者启动盘签名没通过。'
    } else {
        foreach ($line in ($logText -split "`r?`n")) {
            Write-Line ("  {0}" -f $line)
        }
        if ($ended) {
            Write-Line ''
            Write-Line '  （日志到此为止：后面是未写入的空扇区）'
        }
    }
    Write-Line '============================================================'
}
finally {
    if ($null -ne $stream) {
        $stream.Dispose()
    }
}

if ($OutFile -ne '') {
    $script:lines -join [Environment]::NewLine | Out-File -FilePath $OutFile -Encoding utf8
    Write-Host ''
    Write-Host ("已写入：{0}" -f $OutFile)
}
