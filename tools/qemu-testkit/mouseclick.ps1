param(
    [int]$Mask = 1,
    [int]$HoldMs = 80,
    [int]$Port = 4470
)
# mouse_button 用状态位掩码：1 = 左键，2 = 中键，4 = 右键。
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

$writer.WriteLine("mouse_button $Mask")
Start-Sleep -Milliseconds $HoldMs
$writer.WriteLine("mouse_button 0")
Start-Sleep -Milliseconds 100
$sb = New-Object System.Text.StringBuilder
try {
    while ($stream.DataAvailable) {
        $n = $stream.Read($buf, 0, $buf.Length)
        if ($n -le 0) { break }
        [void]$sb.Append([System.Text.Encoding]::ASCII.GetString($buf, 0, $n))
    }
} catch { }

$writer.Close()
$stream.Close()
$client.Close()
Write-Output $sb.ToString()
