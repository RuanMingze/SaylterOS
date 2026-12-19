param(
    [Parameter(Mandatory=$true)][string]$In,
    [Parameter(Mandatory=$true)][string]$Out
)
# PPM (P6, maxval 255) -> PNG，纯托管实现，不依赖 ImageMagick。
$ErrorActionPreference = 'Stop'

$bytes = [System.IO.File]::ReadAllBytes($In)
if ($bytes.Length -lt 3) { throw "not a PPM: $In" }

# 解析头部：P6 whitespace w whitespace h whitespace maxval single-whitespace data
$pos = 0
function NextToken {
    while ($pos -lt $bytes.Length -and
           ($bytes[$pos] -eq 32 -or $bytes[$pos] -eq 9 -or
            $bytes[$pos] -eq 10 -or $bytes[$pos] -eq 13)) { $script:pos++ }
    $start = $script:pos
    while ($pos -lt $bytes.Length -and
           $bytes[$pos] -ne 32 -and $bytes[$pos] -ne 9 -and
           $bytes[$pos] -ne 10 -and $bytes[$pos] -ne 13) { $script:pos++ }
    return [System.Text.Encoding]::ASCII.GetString($bytes, $start, $pos - $start)
}

$magic = NextToken
if ($magic -ne 'P6') { throw "unsupported PPM magic $magic" }
$w = [int](NextToken)
$h = [int](NextToken)
$maxv = [int](NextToken)
$pos++   # 单个空白分隔符
if ($maxv -ne 255) { throw "unsupported maxval $maxv" }

$need = $w * $h * 3
if ($bytes.Length - $pos -lt $need) { throw "truncated PPM data" }

Add-Type -AssemblyName System.Drawing
$bmp = New-Object System.Drawing.Bitmap($w, $h, [System.Drawing.Imaging.PixelFormat]::Format24bppRgb)
$rect = New-Object System.Drawing.Rectangle(0, 0, $w, $h)
$data = $bmp.LockBits($rect, [System.Drawing.Imaging.ImageLockMode]::WriteOnly,
                      [System.Drawing.Imaging.PixelFormat]::Format24bppRgb)
$stride = $data.Stride
$dst = New-Object byte[] ($stride * $h)

for ($y = 0; $y -lt $h; $y++) {
    $src = $pos + $y * $w * 3
    $row = $y * $stride
    for ($x = 0; $x -lt $w; $x++) {
        $dst[$row + $x * 3 + 0] = $bytes[$src + $x * 3 + 2]
        $dst[$row + $x * 3 + 1] = $bytes[$src + $x * 3 + 1]
        $dst[$row + $x * 3 + 2] = $bytes[$src + $x * 3 + 0]
    }
}

[System.Runtime.InteropServices.Marshal]::Copy($dst, 0, $data.Scan0, $dst.Length)
$bmp.UnlockBits($data)
$bmp.Save($Out, [System.Drawing.Imaging.ImageFormat]::Png)
$bmp.Dispose()
Write-Output "OK $Out ${w}x${h}"
