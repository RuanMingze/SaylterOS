#Requires -Version 7.0
<#
.SYNOPSIS
    SLYZ v3 语言服务器的协议冒烟测试。

.DESCRIPTION
    不依赖任何编辑器，直接按 LSP 的 Content-Length 帧与 slyz3c lsp 对话：
    initialize -> didOpen（故意写错的源码）-> 读 publishDiagnostics -> shutdown -> exit。

    这一步的价值在于验证"帧格式、JSON 编解码、位置换算"三件事同时正确；
    任何一件出错，编辑器里都会表现为"没有任何反应"，很难定位。

.EXAMPLE
    pwsh -File tools/slyz3c/lsp-smoke.ps1
#>
[CmdletBinding()]
param(
    [string]$Exe = 'build\slyz3c.exe'
)

$ErrorActionPreference = 'Stop'
Set-StrictMode -Version Latest

if (-not (Test-Path -LiteralPath $Exe)) {
    throw "找不到 $Exe，请先构建 slyz3c。"
}

$psi = [System.Diagnostics.ProcessStartInfo]::new()
$psi.FileName = (Resolve-Path -LiteralPath $Exe).Path
$psi.ArgumentList.Add('lsp')
$psi.RedirectStandardInput = $true
$psi.RedirectStandardOutput = $true
$psi.RedirectStandardError = $true
$psi.UseShellExecute = $false
$psi.CreateNoWindow = $true

$proc = [System.Diagnostics.Process]::Start($psi)
$stdin = $proc.StandardInput.BaseStream
$stdout = $proc.StandardOutput.BaseStream

function Send-Lsp([hashtable]$Message) {
    $json = $Message | ConvertTo-Json -Depth 20 -Compress
    $body = [System.Text.Encoding]::UTF8.GetBytes($json)
    $head = [System.Text.Encoding]::ASCII.GetBytes("Content-Length: $($body.Length)`r`n`r`n")
    $stdin.Write($head, 0, $head.Length)
    $stdin.Write($body, 0, $body.Length)
    $stdin.Flush()
}

function Read-Byte {
    $one = [byte[]]::new(1)
    $n = $stdout.Read($one, 0, 1)
    if ($n -le 0) { return -1 }
    return $one[0]
}

function Read-Lsp {
    $headerText = [System.Text.StringBuilder]::new()
    while ($true) {
        $b = Read-Byte
        if ($b -lt 0) { return $null }
        [void]$headerText.Append([char]$b)
        $s = $headerText.ToString()
        if ($s.EndsWith("`r`n`r`n")) { break }
        if ($s.Length -gt 8192) { throw '头部过长，帧格式可能已损坏' }
    }

    $contentLength = -1
    foreach ($line in ($headerText.ToString() -split "`r`n")) {
        if ($line -like 'Content-Length:*') {
            $contentLength = [int]($line.Substring(15).Trim())
        }
    }
    if ($contentLength -lt 0) { throw '响应缺少 Content-Length' }

    $body = [byte[]]::new($contentLength)
    $read = 0
    while ($read -lt $contentLength) {
        $n = $stdout.Read($body, $read, $contentLength - $read)
        if ($n -le 0) { throw "响应体被截断：$read/$contentLength" }
        $read += $n
    }
    return [System.Text.Encoding]::UTF8.GetString($body) | ConvertFrom-Json
}

try {
    $uri = 'file:///d%3A/tmp/slyz3-lsp-smoke.slyz3'
    $broken = @'
state counter = 0;

fn bump(step) {
    let next = ;
    counter = counter + step;
    return next;
}
'@

    Send-Lsp @{
        jsonrpc = '2.0'
        id      = 1
        method  = 'initialize'
        params  = @{ processId = $null; rootUri = $null; capabilities = @{} }
    }
    $init = Read-Lsp
    if ($null -eq $init) { throw 'initialize 没有响应' }
    if (-not $init.result.capabilities.textDocumentSync) { throw 'initialize 未声明 textDocumentSync' }
    Write-Host "[1/4] initialize 通过，serverInfo=$($init.result.serverInfo.name)" -ForegroundColor Green

    Send-Lsp @{
        jsonrpc = '2.0'
        method  = 'textDocument/didOpen'
        params  = @{
            textDocument = @{
                uri        = $uri
                languageId = 'slyz'
                version    = 1
                text       = $broken
            }
        }
    }
    $diag = Read-Lsp
    if ($null -eq $diag) { throw 'didOpen 之后没有收到 publishDiagnostics' }
    if ($diag.method -ne 'textDocument/publishDiagnostics') {
        throw "期望 publishDiagnostics，实际收到 $($diag.method)"
    }
    $items = @($diag.params.diagnostics)
    if ($items.Count -lt 1) { throw '错误源码没有产生任何诊断' }
    $first = $items[0]
    if ($first.range.start.line -ne 3) {
        throw "诊断行号不对：期望 0-based 第 3 行（源码第 4 行 let next = ;），实际 $($first.range.start.line)"
    }
    Write-Host ("[2/4] publishDiagnostics 通过，共 {0} 条，首条：{1}:{2} {3}" -f `
        $items.Count, ($first.range.start.line + 1), ($first.range.start.character + 1), $first.message) `
        -ForegroundColor Green

    Send-Lsp @{
        jsonrpc = '2.0'
        method  = 'textDocument/didChange'
        params  = @{
            textDocument   = @{ uri = $uri; version = 2 }
            contentChanges = @(@{ text = "state counter = 0;`n" })
        }
    }
    $after = Read-Lsp
    if ($null -eq $after) { throw 'didChange 之后没有收到 publishDiagnostics' }
    if (@($after.params.diagnostics).Count -ne 0) { throw '修好之后诊断没有清空' }
    Write-Host '[3/4] didChange 后诊断已清空' -ForegroundColor Green

    Send-Lsp @{ jsonrpc = '2.0'; id = 2; method = 'shutdown'; params = $null }
    $shutdown = Read-Lsp
    if ($null -eq $shutdown -or $null -eq $shutdown.id) { throw 'shutdown 没有响应' }
    Send-Lsp @{ jsonrpc = '2.0'; method = 'exit' }
    Write-Host '[4/4] shutdown/exit 通过' -ForegroundColor Green

    if (-not $proc.WaitForExit(5000)) {
        throw 'exit 之后进程没有在 5 秒内退出'
    }
    Write-Host "LSP 冒烟测试全部通过（exit code $($proc.ExitCode)）" -ForegroundColor Green
} finally {
    if (-not $proc.HasExited) {
        $proc.Kill()
    }
    $proc.Dispose()
}
