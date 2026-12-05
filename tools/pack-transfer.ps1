# ============================================================
# pack-transfer.ps1 - Package source tree for LocalSend transfer
# ------------------------------------------------------------
# No absolute paths: the repo root is located from this script's
# own location (tools\..), so it works on any machine/drive.
#
# Usage (PowerShell 5.1+):
#   powershell -NoProfile -ExecutionPolicy Bypass -File tools\pack-transfer.ps1
#   powershell ... -File tools\pack-transfer.ps1 -NoZip        # folder only
#   powershell ... -File tools\pack-transfer.ps1 -OutDir D:\x  # custom output
#
# Output:
#   <repo parent>\_xfer\SaylterOS-src-<timestamp>.zip
#   <repo parent>\_xfer\SaylterOS-src-<timestamp>\        (staging copy)
#
# Excluded: build, node_modules, .workbuddy, .trae, .vs, .idea,
#           out, *.log, build_mask.ppm
# ============================================================

param(
    [string]$OutDir = '',
    [switch]$NoZip
)

$ErrorActionPreference = 'Stop'

function Find-RepoRoot {
    $p = $PSScriptRoot
    while ($p) {
        if (Test-Path -LiteralPath (Join-Path $p 'build.ps1')) { return $p }
        $parent = Split-Path -Parent $p
        if ($parent -eq $p) { break }
        $p = $parent
    }
    return $null
}

$repo = Find-RepoRoot
if (!$repo) { throw 'Cannot locate project root (build.ps1 not found above this script).' }

$stamp = Get-Date -Format 'yyyyMMdd-HHmmss'
if (!$OutDir) { $OutDir = Join-Path (Split-Path -Parent $repo) '_xfer' }
New-Item -ItemType Directory -Force -Path $OutDir | Out-Null
$OutDir = (Resolve-Path -LiteralPath $OutDir).Path

$name = "SaylterOS-src-$stamp"
$stage = Join-Path $OutDir $name

# Guard: never place the staging dir inside the source tree.
$repoFull = (Resolve-Path -LiteralPath $repo).Path
if ($stage.StartsWith($repoFull, [StringComparison]::OrdinalIgnoreCase)) {
    # Output accidentally inside repo: exclude the output leaf name.
    $guardLeaf = Split-Path -Leaf $OutDir
} else {
    $guardLeaf = ''
}

Write-Host "  repo   : $repoFull"
Write-Host "  output : $OutDir"

if (Test-Path -LiteralPath $stage) { Remove-Item -LiteralPath $stage -Recurse -Force }
New-Item -ItemType Directory -Force -Path $stage | Out-Null

$excludeDirs = @('build', 'node_modules', '.workbuddy', '.trae', '.vs', '.idea', 'out')
if ($guardLeaf) { $excludeDirs += $guardLeaf }
$excludeFiles = @('*.log', 'build_mask.ppm')

robocopy $repoFull $stage /E /XD @excludeDirs /XF @excludeFiles /R:1 /W:1 /MT:16 /NFL /NDL /NJH /NJS | Out-Null
$rc = $LASTEXITCODE
if ($rc -ge 8) { throw "robocopy failed (exit $rc)" }

$s = Get-ChildItem -LiteralPath $stage -Recurse -File -Force -ErrorAction SilentlyContinue |
     Measure-Object Length -Sum
Write-Host ("  staged : {0:N1} MB / {1} files" -f ($s.Sum / 1MB), $s.Count) -ForegroundColor Green

$handoff = @(Get-ChildItem -LiteralPath $stage -Filter 'HANDOFF*.md' -File -ErrorAction SilentlyContinue)
if ($handoff.Count -eq 0) {
    Write-Host '  WARN: no HANDOFF*.md in package' -ForegroundColor Yellow
} else {
    Write-Host ('  handoff: ' + ($handoff.Name -join ', ')) -ForegroundColor Green
}

if ($NoZip) {
    Write-Host "  folder : $stage" -ForegroundColor Cyan
    return
}

$zip = Join-Path $OutDir "$name.zip"
if (Test-Path -LiteralPath $zip) { Remove-Item -LiteralPath $zip -Force }

Push-Location $OutDir
try {
    if (Get-Command tar.exe -ErrorAction SilentlyContinue) {
        tar.exe -a -c -f $zip $name
        if ($LASTEXITCODE -ne 0) { throw "tar failed (exit $LASTEXITCODE)" }
    } else {
        Write-Host '  tar.exe not found, falling back to Compress-Archive (slower)' -ForegroundColor Yellow
        Compress-Archive -LiteralPath $stage -DestinationPath $zip -CompressionLevel Optimal
    }
} finally {
    Pop-Location
}

Write-Host ("  zip    : {0} ({1:N1} MB)" -f $zip, ((Get-Item -LiteralPath $zip).Length / 1MB)) -ForegroundColor Green
Write-Host "  ready  : $zip" -ForegroundColor Cyan
