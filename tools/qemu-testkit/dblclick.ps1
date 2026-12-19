param(
    [int]$Mask = 1,
    [int]$HoldMs = 55,
    [int]$GapMs = 110,
    [int]$Port = 4470
)
# 真正的双击：两次按下/抬起在同一个连接里连续发出。
# 分两次调用外部脚本会因为 PowerShell 启动开销超过 420ms 的双击窗口，
# 被 GUI 判定成两次独立单击。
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

for ($k = 0; $k -lt 2; $k++) {
    $writer.WriteLine("mouse_button $Mask")
    Start-Sleep -Milliseconds $HoldMs
    $writer.WriteLine("mouse_button 0")
    Start-Sleep -Milliseconds $GapMs
}

try { while ($stream.DataAvailable) { [void]$stream.Read($buf, 0, $buf.Length) } } catch { }
$writer.Close()
$stream.Close()
$client.Close()
Write-Output "double click"
