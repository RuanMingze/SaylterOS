# ============================================================
# build.ps1 - 用 MinGW-w64 直接构建 Ruanftrix Remote 客户端
# ------------------------------------------------------------
# 不依赖 CMake，便于在本仓库里一条命令产出 exe。
# 优先使用 64 位 MinGW；找不到时回退到 32 位工具链。
# ============================================================

$ErrorActionPreference = 'Stop'
$here = Split-Path -Parent $MyInvocation.MyCommand.Path
$root = Resolve-Path (Join-Path $here '..\..')
$bld  = Join-Path $here 'build'
New-Item -ItemType Directory -Force -Path $bld | Out-Null

$candidates = @(
    'D:\msys2-64\mingw64\bin\x86_64-w64-mingw32-g++.exe',
    'C:\msys64\mingw64\bin\x86_64-w64-mingw32-g++.exe'
)
$cxx = $null
foreach ($c in $candidates) {
    if (Test-Path $c) { $cxx = $c; break }
}
if (-not $cxx) {
    $cmd = Get-Command 'x86_64-w64-mingw32-g++' -ErrorAction SilentlyContinue
    if ($cmd) { $cxx = $cmd.Source }
}
if (-not $cxx) {
    $cmd = Get-Command 'g++' -ErrorAction SilentlyContinue
    if ($cmd) { $cxx = $cmd.Source }
}
if (-not $cxx) {
    Write-Host 'No MinGW g++ found.' -ForegroundColor Red
    exit 1
}
$cc = $cxx -replace 'g\+\+\.exe$', 'gcc.exe'
if (-not (Test-Path $cc)) { $cc = $cxx }

Write-Host ("Using CXX: {0}" -f $cxx)

$inc = @(
    "-I$here",
    "-I$root\src\include",
    "-I$root\src\kernel"
)

$cryptoObj = Join-Path $bld 'crypto_client.o'
& $cc -O2 -c (Join-Path $root 'src\kernel\crypto.c') -o $cryptoObj @inc
if ($LASTEXITCODE -ne 0 -or !(Test-Path $cryptoObj)) {
    Write-Host 'crypto.c compile failed.' -ForegroundColor Red
    exit 1
}

$exe = Join-Path $bld 'RuanftrixRemote.exe'
& $cxx -O2 -std=c++17 @inc `
    (Join-Path $here 'main.cpp') `
    (Join-Path $here 'remote_session.cpp') `
    (Join-Path $here 'tls13_client.cpp') `
    $cryptoObj `
    -o $exe `
    -mwindows -static-libgcc -static-libstdc++ `
    -ld2d1 -ldwrite -lws2_32 -luser32 -lgdi32 -lole32 -luuid -ldxguid -lbcrypt
if ($LASTEXITCODE -ne 0 -or !(Test-Path $exe)) {
    Write-Host 'Client link failed.' -ForegroundColor Red
    exit 1
}

Write-Host ("OK {0}" -f $exe) -ForegroundColor Green
