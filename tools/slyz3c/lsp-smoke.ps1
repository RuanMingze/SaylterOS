#Requires -Version 7.0
<#
.SYNOPSIS
    SLYZ v3 语言服务器的协议冒烟测试。

.DESCRIPTION
    不依赖任何编辑器，直接按 LSP 的 Content-Length 帧与 slyz3c lsp 对话，
    覆盖 initialize、文档同步、诊断、文档符号、补全、悬停、跳转定义与退出。

    这一步的价值在于验证"帧格式、JSON 编解码、位置换算、符号索引"同时正确；
    任何一件出错，编辑器里都表现为"没有反应"，很难定位。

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

function Request-Lsp([int]$Id, [string]$Method, [hashtable]$Params) {
    Send-Lsp @{
        jsonrpc = '2.0'
        id      = $Id
        method  = $Method
        params  = $Params
    }
    return Read-Lsp
}

try {
    $uri = 'file:///d%3A/tmp/slyz3-lsp-smoke.slyz3'
    $source = @'
state counter = 0;

fn bump(step) {
    let next = ;
    counter = counter + step;
    return next;
}
'@

    # 1) initialize
    $init = Request-Lsp 1 'initialize' @{
        processId    = $null
        rootUri      = $null
        capabilities = @{}
    }
    if ($null -eq $init) { throw 'initialize 没有响应' }
    $caps = $init.result.capabilities
    if (-not $caps.textDocumentSync) { throw 'initialize 未声明 textDocumentSync' }
    if (-not $caps.documentSymbolProvider) { throw 'initialize 未声明 documentSymbolProvider' }
    if (-not $caps.completionProvider) { throw 'initialize 未声明 completionProvider' }
    if (-not $caps.hoverProvider) { throw 'initialize 未声明 hoverProvider' }
    if (-not $caps.definitionProvider) { throw 'initialize 未声明 definitionProvider' }
    Write-Host '[1/16] initialize 通过（sync + 4 项特性已声明）' -ForegroundColor Green

    # 2) didOpen -> publishDiagnostics
    Send-Lsp @{
        jsonrpc = '2.0'
        method  = 'textDocument/didOpen'
        params  = @{
            textDocument = @{
                uri        = $uri
                languageId = 'slyz'
                version    = 1
                text       = $source
            }
        }
    }
    $diag = Read-Lsp
    if ($null -eq $diag -or $diag.method -ne 'textDocument/publishDiagnostics') {
        throw 'didOpen 之后没有收到 publishDiagnostics'
    }
    $items = @($diag.params.diagnostics)
    if ($items.Count -lt 1) { throw '错误源码没有产生任何诊断' }
    $first = $items[0]
    if ($first.range.start.line -ne 3) {
        throw "诊断行号不对：期望 0-based 第 3 行（源码第 4 行 let next = ;），实际 $($first.range.start.line)"
    }
    Write-Host ("[2/16] publishDiagnostics 通过，共 {0} 条，首条：{1}:{2} {3}" -f `
        $items.Count, ($first.range.start.line + 1), ($first.range.start.character + 1), $first.message) `
        -ForegroundColor Green

    # 3) documentSymbol
    $symbols = Request-Lsp 2 'textDocument/documentSymbol' @{ textDocument = @{ uri = $uri } }
    if ($null -eq $symbols) { throw 'documentSymbol 没有响应' }
    $names = @($symbols.result | ForEach-Object { $_.name })
    foreach ($expected in @('counter', 'bump', 'step')) {
        if ($names -notcontains $expected) {
            throw "documentSymbol 缺少符号 $expected，实际：$($names -join ', ')"
        }
    }
    if ($names -contains '__main') {
        throw 'documentSymbol 不应包含编译器合成的 __main'
    }
    Write-Host ("[3/16] documentSymbol 通过，符号：{0}" -f ($names -join ', ')) -ForegroundColor Green

    # 4) completion
    $completion = Request-Lsp 3 'textDocument/completion' @{
        textDocument = @{ uri = $uri }
        position     = @{ line = 4; character = 12 }
    }
    if ($null -eq $completion) { throw 'completion 没有响应' }
    $labels = @($completion.result | ForEach-Object { $_.label })
    foreach ($expected in @('state', 'fn', 'counter', 'fs.write')) {
        if ($labels -notcontains $expected) {
            throw "completion 缺少候选 $expected"
        }
    }
    Write-Host ("[4/16] completion 通过，共 {0} 项（含关键字/符号/内建）" -f $labels.Count) -ForegroundColor Green

    # 5) hover：光标放在第 5 行第 5 列的 counter 上
    $hover = Request-Lsp 4 'textDocument/hover' @{
        textDocument = @{ uri = $uri }
        position     = @{ line = 4; character = 5 }
    }
    if ($null -eq $hover) { throw 'hover 没有响应' }
    $hoverText = $hover.result.contents.value
    if ($hoverText -notlike '*state counter*') {
        throw "hover 内容不对：$hoverText"
    }
    Write-Host ("[5/16] hover 通过：{0}" -f ($hoverText -replace "`n", ' ')) -ForegroundColor Green

    # 6) definition
    $def = Request-Lsp 5 'textDocument/definition' @{
        textDocument = @{ uri = $uri }
        position     = @{ line = 4; character = 5 }
    }
    if ($null -eq $def) { throw 'definition 没有响应' }
    $loc = @($def.result)[0]
    if ($null -eq $loc -or $loc.range.start.line -ne 0) {
        throw "definition 位置不对：期望第 1 行（0-based 0），实际 $($loc.range.start.line)"
    }
    Write-Host '[6/16] definition 通过：跳回 state counter 声明处' -ForegroundColor Green

    # 7) foldingRange：函数体应折叠成 2..6
    $folds = Request-Lsp 6 'textDocument/foldingRange' @{ textDocument = @{ uri = $uri } }
    $fold = @($folds.result)[0]
    if ($null -eq $fold -or $fold.startLine -ne 2 -or $fold.endLine -ne 6) {
        throw "foldingRange 不对：期望 2..6，实际 $($fold.startLine)..$($fold.endLine)"
    }
    Write-Host ("[7/16] foldingRange 通过：{0}..{1}" -f $fold.startLine, $fold.endLine) -ForegroundColor Green

    # 8) documentHighlight：counter 在文档里出现 3 次
    $hl = Request-Lsp 7 'textDocument/documentHighlight' @{
        textDocument = @{ uri = $uri }
        position     = @{ line = 4; character = 5 }
    }
    $hlCount = @($hl.result).Count
    if ($hlCount -lt 3) { throw "documentHighlight 期望至少 3 处 counter，实际 $hlCount" }
    Write-Host ("[8/16] documentHighlight 通过：{0} 处" -f $hlCount) -ForegroundColor Green

    # 9) selectionRange
    $sel = Request-Lsp 8 'textDocument/selectionRange' @{
        textDocument = @{ uri = $uri }
        positions    = @(@{ line = 4; character = 5 })
    }
    $firstSel = @($sel.result)[0]
    if ($null -eq $firstSel -or $null -eq $firstSel.parent) {
        throw 'selectionRange 没有返回嵌套范围'
    }
    Write-Host '[9/16] selectionRange 通过' -ForegroundColor Green

    # 10) semanticTokens/full
    $st = Request-Lsp 9 'textDocument/semanticTokens/full' @{ textDocument = @{ uri = $uri } }
    $data = @($st.result.data)
    if ($data.Count -lt 5 -or ($data.Count % 5) -ne 0) {
        throw "semanticTokens data 长度异常：$($data.Count)，应为 5 的倍数"
    }
    Write-Host ("[10/16] semanticTokens 通过：{0} 个 token" -f ($data.Count / 5)) -ForegroundColor Green

    # 11) references
    $refs = Request-Lsp 10 'textDocument/references' @{
        textDocument = @{ uri = $uri }
        position     = @{ line = 4; character = 5 }
        context      = @{ includeDeclaration = $true }
    }
    $refCount = @($refs.result).Count
    if ($refCount -lt 3) { throw "references 期望至少 3 处，实际 $refCount" }
    Write-Host ("[11/16] references 通过：{0} 处" -f $refCount) -ForegroundColor Green

    # 12) prepareRename
    $prep = Request-Lsp 11 'textDocument/prepareRename' @{
        textDocument = @{ uri = $uri }
        position     = @{ line = 4; character = 5 }
    }
    if ($null -eq $prep -or $prep.result.placeholder -ne 'counter') {
        throw "prepareRename 返回不对：$($prep.result.placeholder)"
    }
    Write-Host '[12/16] prepareRename 通过' -ForegroundColor Green

    # 13) rename
    $ren = Request-Lsp 12 'textDocument/rename' @{
        textDocument = @{ uri = $uri }
        position     = @{ line = 4; character = 5 }
        newName      = 'total'
    }
    $changes = $ren.result.changes
    $edits = @($changes.PSObject.Properties[$uri].Value).Count
    if ($edits -lt 3) { throw "rename 编辑数不足：$edits" }
    Write-Host ("[13/16] rename 通过：{0} 处替换" -f $edits) -ForegroundColor Green

    # 14) workspace/symbol
    $ws = Request-Lsp 13 'workspace/symbol' @{ query = 'bump' }
    $wsNames = @($ws.result | ForEach-Object { $_.name })
    if ($wsNames -notcontains 'bump') { throw 'workspace/symbol 没找到 bump' }
    Write-Host ("[14/16] workspace/symbol 通过：{0}" -f ($wsNames -join ', ')) -ForegroundColor Green

    # 7) didChange 修复后诊断清空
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
    Write-Host '[15/16] didChange 后诊断已清空' -ForegroundColor Green

    # 8) shutdown / exit
    $shutdown = Request-Lsp 9 'shutdown' @{}
    if ($null -eq $shutdown) { throw 'shutdown 没有响应' }
    Send-Lsp @{ jsonrpc = '2.0'; method = 'exit' }
    if (-not $proc.WaitForExit(5000)) {
        throw 'exit 之后进程没有在 5 秒内退出'
    }
    Write-Host "[16/16] shutdown/exit 通过（exit code $($proc.ExitCode)）" -ForegroundColor Green

    Write-Host 'LSP 冒烟测试全部通过' -ForegroundColor Green
} finally {
    if (-not $proc.HasExited) {
        $proc.Kill()
    }
    $proc.Dispose()
}
