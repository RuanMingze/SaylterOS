param(
    [Parameter(Mandatory=$true)][int]$Dx,
    [Parameter(Mandatory=$true)][int]$Dy,
    [int]$Port = 4470,
    [int]$Step = 100,
    [int]$Delay = 45
)
# 通过 QEMU monitor 的相对鼠标事件移动指针（PS/2 单包 -256..255，分片发送）。
$ErrorActionPreference = 'Stop'
$client = New-Object System.Net.Sockets.TcpClient
$client.Connect('127.0.0.1', $Port)
$stream = $client.GetStream()
$stream.ReadTimeout = 1500
$writer = New-Object System.IO.StreamWriter($stream)
$writer.NewLine = "`n"
$writer.AutoFlush = $true
$buf = New-Object byte[] 65536
Start-Sleep -Milliseconds 100
try { while ($stream.DataAvailable) { [void]$stream.Read($buf, 0, $buf.Length) } } catch { }

function Send([string]$c) {
    $writer.WriteLine($c)
    Start-Sleep -Milliseconds $Delay
    try { while ($stream.DataAvailable) { [void]$stream.Read($buf, 0, $buf.Length) } } catch { }
}

$rx = $Dx
$ry = $Dy
while ($rx -ne 0 -or $ry -ne 0) {
    $sx = [Math]::Max(-$Step, [Math]::Min($Step, $rx))
    $sy = [Math]::Max(-$Step, [Math]::Min($Step, $ry))
    Send ("mouse_move {0} {1}" -f $sx, $sy)
    $rx -= $sx
    $ry -= $sy
}

$writer.Close()
$stream.Close()
$client.Close()
Write-Output ("moved {0} {1}" -f $Dx, $Dy)
