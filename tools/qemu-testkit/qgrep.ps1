param(
    [string]$Path = 'build\serial-run.log',
    [Parameter(Mandatory=$true)][string]$Pattern,
    [int]$Tail = 40
)
# 在 QEMU 独占写入的串口日志里按关键字检索（共享读打开）。
$ErrorActionPreference = 'Stop'
$full = (Resolve-Path $Path).Path
$fs = [System.IO.File]::Open($full, 'Open', 'Read', 'ReadWrite')
$reader = New-Object System.IO.StreamReader($fs, [System.Text.Encoding]::UTF8)
$hits = New-Object System.Collections.Generic.List[string]
$count = 0
while ($null -ne ($line = $reader.ReadLine())) {
    if ($line -match $Pattern) {
        $count++
        $hits.Add($line) | Out-Null
        if ($hits.Count -gt 400) { $hits.RemoveAt(0) }
    }
}
$reader.Close()
$fs.Close()
Write-Output ("total matches: {0}" -f $count)
$start = [Math]::Max(0, $hits.Count - $Tail)
for ($i = $start; $i -lt $hits.Count; $i++) { Write-Output $hits[$i] }
