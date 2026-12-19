param(
    [string]$Path = 'build\serial-run.log',
    [int]$Tail = 80
)
# QEMU 以独占方式打开串口日志，普通读取会被拒绝；
# 这里用 FileShare.ReadWrite 打开，允许在 QEMU 运行中读取最新内容。
$ErrorActionPreference = 'Stop'
$full = (Resolve-Path $Path).Path
$fs = [System.IO.File]::Open($full, 'Open', 'Read', 'ReadWrite')
$len = $fs.Length
$take = [Math]::Min(131072, $len)
$fs.Seek($len - $take, 'Begin') | Out-Null
$buf = New-Object byte[] $take
$got = $fs.Read($buf, 0, $take)
$fs.Close()

$text = [System.Text.Encoding]::UTF8.GetString($buf, 0, $got)
$lines = $text -split "`r?`n"
$start = [Math]::Max(0, $lines.Count - $Tail)
for ($i = $start; $i -lt $lines.Count; $i++) { Write-Output $lines[$i] }
