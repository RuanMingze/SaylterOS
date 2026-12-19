param(
    [Parameter(Mandatory=$true)][string]$Cmd,
    [int]$Port = 4470,
    [int]$ReadMs = 400
)
# 向本地 QEMU monitor (tcp:127.0.0.1:<Port>) 发送一条命令并读回输出。
$ErrorActionPreference = 'Stop'
$client = New-Object System.Net.Sockets.TcpClient
$client.Connect('127.0.0.1', $Port)
$stream = $client.GetStream()
$stream.ReadTimeout = 2000
$writer = New-Object System.IO.StreamWriter($stream)
$writer.NewLine = "`n"
$writer.AutoFlush = $true

$buf = New-Object byte[] 65536
Start-Sleep -Milliseconds 120
try {
    while ($stream.DataAvailable) { [void]$stream.Read($buf, 0, $buf.Length) }
} catch { }

$writer.WriteLine($Cmd)
Start-Sleep -Milliseconds $ReadMs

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
