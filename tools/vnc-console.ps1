# ============================================================
# vnc-console.ps1 - 极简 RFB (VNC) 控制台
# ------------------------------------------------------------
# 为什么需要它：
#   VMware 窗口拿不到 Windows 前台输入（computer-use 会报
#   input_borrow_unavailable），QEMU 的 monitor sendkey 又只有 TCG
#   可用。VMware 自带 VNC 服务端：在 vmx 里打开 RemoteDisplay.vnc
#   之后，nogui 模式也能拿到画面并注入键盘/鼠标 —— 这条通道不依赖
#   宿主前台焦点，适合脚本化验证。
#
# 实现上有两个必须踩对的点（都是实测踩出来的）：
#   1. 认证挑战不能用阻塞 Read 等：VMware 收到类型选择后会先生成
#      挑战再 flush，阻塞读会撞上 TCP 读超时，表现成"服务端不发挑战"。
#      这里用 DataAvailable 轮询 + 硬超时。
#   2. PowerShell 函数返回 byte[] 会被展开成 object[]，必须用
#      `return ,$buf` 保住数组形态，否则按下标取字节会拿到单个 byte。
#
# 支持的能力（够用即止，不实现压缩与增量编码）：
#   -Shot <path>        抓一帧全屏并保存 PNG
#   -Text "abc"         发送一段文本（ASCII 可见字符）
#   -Special "enter"    发送具名键，逗号分隔
#   -Click "x,y[,button]"  在 framebuffer 像素坐标处点击
#   -Move "x,y"         只移动鼠标（hover 需要）
#   -WaitMs 600         每个动作后的等待
# ============================================================

param(
    [string]$VncHost = '127.0.0.1',
    [int]$Port = 5901,
    [string]$Password = '',
    [string]$Shot = '',
    [string]$Text = '',
    [string]$Special = '',
    [string]$Click = '',
    [string]$Move = '',
    [int]$WaitMs = 600,
    [int]$TimeoutMs = 8000
)

$ErrorActionPreference = 'Stop'

$keysym = @{
    'enter' = 0xFF0D; 'return' = 0xFF0D; 'tab' = 0xFF09
    'esc' = 0xFF1B; 'escape' = 0xFF1B; 'backspace' = 0xFF08
    'delete' = 0xFFFF; 'up' = 0xFF52; 'down' = 0xFF54
    'left' = 0xFF51; 'right' = 0xFF53; 'home' = 0xFF50; 'end' = 0xFF57
    'space' = 0x0020; 'win' = 0xFFEB; 'super' = 0xFFEB
    'f1' = 0xFFBE; 'f2' = 0xFFBF; 'f3' = 0xFFC0; 'f4' = 0xFFC1
    'f5' = 0xFFC2; 'f6' = 0xFFC3; 'f7' = 0xFFC4; 'f8' = 0xFFC5
}

# ---- 连接（同步连接：与实测通过的探测脚本保持一致） ----
$client = New-Object System.Net.Sockets.TcpClient($VncHost, $Port)
$stream = $client.GetStream()
$stream.ReadTimeout = $TimeoutMs
$stream.WriteTimeout = $TimeoutMs

function ReadN([int]$n) {
    $buf = New-Object byte[] $n
    $off = 0
    while ($off -lt $n) {
        $r = $stream.Read($buf, $off, $n - $off)
        if ($r -le 0) { throw ("VNC 连接在读取 " + $n + " 字节时被关闭（已读 " + $off + "）") }
        $off += $r
    }
    return ,$buf
}

function WriteN([byte[]]$bytes) {
    $stream.Write($bytes, 0, $bytes.Length)
    $stream.Flush()
}

# ---- 协议握手 ----
$ver = ReadN 12
Write-Host ("server version: " + [System.Text.Encoding]::ASCII.GetString($ver).Trim())
WriteN ([System.Text.Encoding]::ASCII.GetBytes("RFB 003.008`n"))

$countBuf = ReadN 1
$count = [int]$countBuf[0]
if ($count -eq 0) {
    $lenBuf = ReadN 4
    $reasonLen = [BitConverter]::ToUInt32($lenBuf, 0)
    $reason = [System.Text.Encoding]::ASCII.GetString((ReadN ([int]$reasonLen)))
    throw ("VNC 拒绝连接: " + $reason)
}
$typesBuf = ReadN $count
$typeList = @()
for ($i = 0; $i -lt $count; $i++) { $typeList += [int]$typesBuf[$i] }
Write-Host ("security types: " + ($typeList -join ','))

# ---- VNC 认证（DES）：密码最多 8 字节右补 0，且每个字节要位序反转 ----
function Reverse-Bits([byte]$b) {
    $r = 0
    for ($i = 0; $i -lt 8; $i++) {
        if ($b -band (1 -shl $i)) { $r = $r -bor (1 -shl (7 - $i)) }
    }
    return [byte]$r
}

function Get-VncResponse([string]$pwd, [byte[]]$challenge) {
    $key = New-Object byte[] 8
    for ($i = 0; $i -lt 8 -and $i -lt $pwd.Length; $i++) { $key[$i] = [byte][char]$pwd[$i] }
    for ($i = 0; $i -lt 8; $i++) { $key[$i] = Reverse-Bits $key[$i] }

    $des = [System.Security.Cryptography.DES]::Create()
    $des.Mode = [System.Security.Cryptography.CipherMode]::ECB
    $des.Padding = [System.Security.Cryptography.PaddingMode]::None
    $des.Key = $key
    $enc = $des.CreateEncryptor()
    return ,$enc.TransformFinalBlock($challenge, 0, 16)
}

if ($typeList -contains 2) {
    if (-not $Password) {
        throw 'VNC 服务端要求密码，但没有传 -Password（vmx 里的 RemoteDisplay.vnc.password）。'
    }
    WriteN ([byte[]]@(2))

    # 用一次性读 64 字节缓冲 + 轮询累计到 16 字节：
    # 与实测通过的探测脚本完全一致。之前用"循环 ReadN 16"会卡在
    # 第一次 Read 上（VMware 的挑战是分段 flush 的）。
    $cbuf = New-Object byte[] 64
    $got = 0
    for ($t = 0; $t -lt 80 -and $got -lt 16; $t++) {
        if (-not $stream.DataAvailable) {
            Start-Sleep -Milliseconds 100
            continue
        }
        $got += $stream.Read($cbuf, $got, 64 - $got)
    }
    if ($got -lt 16) {
        throw ("VNC 服务端没有发送完整的认证挑战（收到 " + $got + " 字节）")
    }
    $challenge = New-Object byte[] 16
    [Array]::Copy($cbuf, 0, $challenge, 0, 16)
    WriteN (Get-VncResponse $Password $challenge)
} elseif ($typeList -contains 1) {
    WriteN ([byte[]]@(1))
} else {
    throw ("VNC 安全类型不受支持: " + ($typeList -join ','))
}

# ---- 认证结果 + ServerInit ----
# 标准 RFB 3.8 里认证成功后服务端会先发 4 字节 SecurityResult(0)。
# 但实测这套 VMware 的 VNC 会省略这一步，直接发 ServerInit ——
# 如果死板地"读 4 字节当结果"，就会把帧宽高读成认证码，
# 之后整条消息流全部错位，表现为"认证后卡住"。
# 这里读 4 字节按内容判定：0 就是 SecurityResult，非 0 就是宽高。
function Wait-Data([int]$ms) {
    $ticks = [int]($ms / 50)
    for ($i = 0; $i -lt $ticks; $i++) {
        if ($stream.DataAvailable) { return $true }
        Start-Sleep -Milliseconds 50
    }
    return $stream.DataAvailable
}

$probe = ReadN 4
$secCode = [BitConverter]::ToUInt32($probe, 0)
if ($secCode -eq 0) {
    Write-Host 'security result: OK'
    WriteN ([byte[]]@(1))              # ClientInit(shared=1)
    if (-not (Wait-Data 5000)) { throw 'VNC：ClientInit 之后 5 秒没有收到 ServerInit。' }
    $initHead = ReadN 4
    if (-not (Wait-Data 5000)) { throw 'VNC：ServerInit 头部之后没有后续数据。' }
    $initTail = ReadN 20
} else {
    Write-Host 'no SecurityResult: first 4 bytes are ServerInit width/height'
    $initHead = $probe
    WriteN ([byte[]]@(1))              # ClientInit(shared=1)
    if (-not (Wait-Data 5000)) { throw 'VNC：ServerInit 头部之后没有后续数据。' }
    $initTail = ReadN 20
}

$fbW = [BitConverter]::ToUInt16($initHead, 0)
$fbH = [BitConverter]::ToUInt16($initHead, 2)
$nameLen = [BitConverter]::ToUInt32($initTail, 16)
$fbName = ''
if ($nameLen -gt 0) {
    $fbName = [System.Text.Encoding]::ASCII.GetString((ReadN ([int]$nameLen)))
}
Write-Host ("framebuffer: " + $fbW + "x" + $fbH + "  name='" + $fbName + "'")

# SetPixelFormat: 32bpp / depth 24 / little-endian / truecolor / RGB 各 8 位
$pf = New-Object System.Collections.Generic.List[byte]
$pf.AddRange([byte[]]@(0, 0, 0, 0))
$pf.AddRange([byte[]]@(32, 24, 0, 1))
$pf.AddRange([byte[]]@(0, 255, 0, 255, 0, 255))
$pf.AddRange([byte[]]@(16, 8, 0))
$pf.AddRange([byte[]]@(0, 0, 0))
WriteN $pf.ToArray()

# SetEncodings: 只声明 Raw(0)
$enc = New-Object System.Collections.Generic.List[byte]
$enc.AddRange([byte[]]@(2, 0))
$enc.AddRange([byte[]]@(0, 1))
$enc.AddRange([byte[]]@(0, 0, 0, 0))
WriteN $enc.ToArray()

# ---- 抓帧 ----
function Save-Frame([string]$path) {
    $req = New-Object System.Collections.Generic.List[byte]
    $req.AddRange([byte[]]@(3, 0))
    $req.AddRange([BitConverter]::GetBytes([uint16]0))
    $req.AddRange([BitConverter]::GetBytes([uint16]0))
    $req.AddRange([BitConverter]::GetBytes([uint16]$fbW))
    $req.AddRange([BitConverter]::GetBytes([uint16]$fbH))
    WriteN $req.ToArray()

    while ($true) {
        $typeBuf = ReadN 1
        $msgType = [int]$typeBuf[0]
        if ($msgType -eq 0) { break }
        if ($msgType -eq 1) {
            $hdr = ReadN 5
            $n = [BitConverter]::ToUInt16($hdr, 3)
            [void](ReadN ($n * 6))
            continue
        }
        if ($msgType -eq 2) { continue }
        if ($msgType -eq 3) {
            $hdr = ReadN 7
            $len = [BitConverter]::ToUInt32($hdr, 3)
            [void](ReadN ([int]$len))
            continue
        }
        throw ("未知的 VNC 消息类型: " + $msgType)
    }

    $upd = ReadN 3
    $rects = [BitConverter]::ToUInt16($upd, 1)
    if ($rects -lt 1) { throw 'FramebufferUpdate 没有矩形' }

    $bmp = New-Object System.Drawing.Bitmap($fbW, $fbH, [System.Drawing.Imaging.PixelFormat]::Format32bppRgb)
    $locked = $bmp.LockBits(
        (New-Object System.Drawing.Rectangle(0, 0, $fbW, $fbH)),
        [System.Drawing.Imaging.ImageLockMode]::WriteOnly,
        [System.Drawing.Imaging.PixelFormat]::Format32bppRgb)

    try {
        for ($r = 0; $r -lt $rects; $r++) {
            $rh = ReadN 12
            $rx = [BitConverter]::ToUInt16($rh, 0)
            $ry = [BitConverter]::ToUInt16($rh, 2)
            $rw = [BitConverter]::ToUInt16($rh, 4)
            $rhh = [BitConverter]::ToUInt16($rh, 6)
            $renc = [BitConverter]::ToInt32($rh, 8)
            if ($renc -ne 0) { throw ("不支持的编码: " + $renc) }

            $rowBytes = $rw * 4
            $pixels = ReadN ($rowBytes * $rhh)
            for ($y = 0; $y -lt $rhh; $y++) {
                $dst = [IntPtr]::Add($locked.Scan0, (($ry + $y) * $locked.Stride) + ($rx * 4))
                [System.Runtime.InteropServices.Marshal]::Copy($pixels, $y * $rowBytes, $dst, $rowBytes)
            }
        }
    } finally {
        $bmp.UnlockBits($locked)
    }

    $dir = Split-Path -Parent $path
    if ($dir -and -not (Test-Path $dir)) { New-Item -ItemType Directory -Force -Path $dir | Out-Null }
    $bmp.Save($path, [System.Drawing.Imaging.ImageFormat]::Png)
    $bmp.Dispose()
    Write-Host ("saved frame: " + $path)
}

# ---- 输入注入 ----
function Send-Key([int]$sym) {
    foreach ($down in @(1, 0)) {
        $msg = New-Object System.Collections.Generic.List[byte]
        $msg.AddRange([byte[]]@(4, [byte]$down, 0, 0))
        $msg.AddRange([BitConverter]::GetBytes([uint32]$sym))
        WriteN $msg.ToArray()
        Start-Sleep -Milliseconds 25
    }
}

function Send-Text([string]$s) {
    foreach ($ch in $s.ToCharArray()) {
        Send-Key ([int][char]$ch)
        Start-Sleep -Milliseconds 40
    }
}

function Send-Pointer([int]$x, [int]$y, [int]$mask) {
    $msg = New-Object System.Collections.Generic.List[byte]
    $msg.AddRange([byte[]]@(5, [byte]$mask))
    $msg.AddRange([BitConverter]::GetBytes([uint16]$x))
    $msg.AddRange([BitConverter]::GetBytes([uint16]$y))
    WriteN $msg.ToArray()
    Start-Sleep -Milliseconds 60
}

try {
    if ($Move) {
        $p = $Move -split ','
        Write-Host ("move: " + $p[0] + "," + $p[1])
        Send-Pointer ([int]$p[0]) ([int]$p[1]) 0
        Start-Sleep -Milliseconds $WaitMs
    }

    if ($Click) {
        $p = $Click -split ','
        $cb = if ($p.Length -ge 3) { [int]$p[2] } else { 1 }
        Write-Host ("click: " + $p[0] + "," + $p[1] + " button=" + $cb)
        Send-Pointer ([int]$p[0]) ([int]$p[1]) 0
        Send-Pointer ([int]$p[0]) ([int]$p[1]) $cb
        Send-Pointer ([int]$p[0]) ([int]$p[1]) 0
        Start-Sleep -Milliseconds $WaitMs
    }

    if ($Text) {
        Write-Host ("send text: " + $Text)
        Send-Text $Text
        Start-Sleep -Milliseconds $WaitMs
    }

    if ($Special) {
        foreach ($name in ($Special -split ',')) {
            $k = $name.Trim().ToLower()
            if (-not $keysym.ContainsKey($k)) { throw ("未知具名键: " + $k) }
            Write-Host ("send key: " + $k)
            Send-Key $keysym[$k]
            Start-Sleep -Milliseconds $WaitMs
        }
    }

    if ($Shot) { Save-Frame $Shot }
} finally {
    $stream.Close()
    $client.Close()
}
