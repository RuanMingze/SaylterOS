# ============================================================
# build-mini.ps1 - SaylterOS-Mini（嵌入式版本）构建入口
# ------------------------------------------------------------
# 与主系统共用内核、SlyzFS 与 Slyz 运行时，差异在构建宏与镜像：
#   - 定义 SAYLTER_MINI=1：免登录、无任务栏/壁纸、窗口强制全屏；
#   - 版本号来自 src\include\saylter_version.h（mini 分支为 0.3-RC-mini）；
#   - 输出 build\saylter-mini.img，不覆盖主线 saylter-ide.img。
#
# 用法：
#   powershell -ExecutionPolicy Bypass -File build-mini.ps1
#   powershell -ExecutionPolicy Bypass -File build-mini.ps1 -Debug
# ============================================================

param(
    [switch]$Debug,
    [switch]$Crazy
)

$ErrorActionPreference = 'Stop'

$argsList = @('-Mini')
if ($Debug) { $argsList += '-Debug' }
if ($Crazy) { $argsList += '-Crazy' }

$buildScript = Join-Path $PSScriptRoot 'build.ps1'
if (!(Test-Path -LiteralPath $buildScript)) {
    Write-Host 'build.ps1 not found next to build-mini.ps1' -ForegroundColor Red
    exit 1
}

& powershell -NoProfile -ExecutionPolicy Bypass -File $buildScript @argsList
exit $LASTEXITCODE
