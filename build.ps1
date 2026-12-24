param(
    [switch]$Debug,
    [switch]$Crazy,
    [int]$ImageSizeGB = 0,
    [string]$ImagePath = '',
    [switch]$LegacyInstaller,
    [switch]$GuiBoot,
    [string[]]$Only = @()
)

$bld = 'build'
if (!(Test-Path $bld)) { New-Item -ItemType Directory -Path $bld | Out-Null }

# ============================================================
# 构建进度条
# ------------------------------------------------------------
# 三条原则，缺一条都会变成"看起来很忙但其实在骗人"：
#
#   1. 数字必须真实
#      全局分母 100 是下面每个阶段的权重之和（权重按实测耗时分配）；
#      阶段内进度来自"已处理文件数 / 本阶段真实文件总数"，每调用一次
#      Build-CFile 才 +1。没有任何定时器在假装推进。
#
#   2. 单行原地刷新
#      用 \r 回到行首重绘，而不是每个文件打一行。构建几十个文件时
#      屏幕只占一行，出错信息仍然完整可见（因为失败路径会先换行）。
#
#   3. 输出被重定向时自动关闭
#      日志文件 / CI 里塞满回车符只会让人更难读。检测到重定向就退回
#      干净的分行输出。
# ============================================================
# 输出被重定向（日志文件 / CI）时默认关闭进度条。
#   SAYLTER_BUILD_PROGRESS=1  强制开启（想观察进度条本身时用）
#   SAYLTER_BUILD_PROGRESS=0  强制关闭（想老老实实看逐行日志时用）
$global:SaylterPbEnabled = $false
if ($env:SAYLTER_BUILD_PROGRESS -eq '1') {
    $global:SaylterPbEnabled = $true
} elseif ($env:SAYLTER_BUILD_PROGRESS -ne '0' -and -not [Console]::IsOutputRedirected) {
    $global:SaylterPbEnabled = $true
}
$global:SaylterPbWidth      = 26
$global:SaylterPbTotalW     = 100.0
$global:SaylterPbDoneW      = 0.0
$global:SaylterPbPhase      = '准备'
$global:SaylterPbPhaseW     = 0.0
$global:SaylterPbPhaseBase  = 0.0
$global:SaylterPbPhaseDone  = 0
$global:SaylterPbPhaseTotal = 0

function Write-BuildBar {
    if (!$global:SaylterPbEnabled) { return }

    $frac = 0.0
    if ($global:SaylterPbTotalW -gt 0) { $frac = $global:SaylterPbDoneW / $global:SaylterPbTotalW }
    if ($frac -lt 0) { $frac = 0 }
    if ($frac -gt 1) { $frac = 1 }

    $filled = [int][Math]::Round($frac * $global:SaylterPbWidth)
    if ($filled -gt $global:SaylterPbWidth) { $filled = $global:SaylterPbWidth }
    if ($filled -lt 0) { $filled = 0 }

    $pct = [int][Math]::Round($frac * 100)
    $detail = ' ' + $global:SaylterPbPhase
    if ($global:SaylterPbPhaseTotal -gt 0) {
        $detail += (' {0}/{1}' -f $global:SaylterPbPhaseDone, $global:SaylterPbPhaseTotal)
    }

    # 这里必须用模块限定名：脚本后面的 Write-Host 已被包装函数接管，
    # 直接用裸名会变成"包装函数 -> Write-BuildBar -> 包装函数"的递归。
    Microsoft.PowerShell.Utility\Write-Host "`r  " -NoNewline
    Microsoft.PowerShell.Utility\Write-Host '[' -NoNewline -ForegroundColor DarkGray
    if ($filled -gt 0) {
        Microsoft.PowerShell.Utility\Write-Host ('=' * $filled) -NoNewline -ForegroundColor Green
    }
    if ($filled -lt $global:SaylterPbWidth) {
        Microsoft.PowerShell.Utility\Write-Host ('.' * ($global:SaylterPbWidth - $filled)) -NoNewline -ForegroundColor DarkGray
    }
    Microsoft.PowerShell.Utility\Write-Host ']' -NoNewline -ForegroundColor DarkGray
    Microsoft.PowerShell.Utility\Write-Host (' {0,3}%' -f $pct) -NoNewline -ForegroundColor Cyan
    Microsoft.PowerShell.Utility\Write-Host $detail -NoNewline -ForegroundColor Yellow
    # 尾部空格用来擦掉上一帧更长的文字，否则残字会一直挂在行尾。
    Microsoft.PowerShell.Utility\Write-Host (' ' * 16) -NoNewline
}

function Start-Phase([string]$name, [double]$weight) {
    # 上一阶段没走满也要先把权重补上：阶段边界是真实的，不该让
    # "少算了几个文件"永久拖欠进度。
    if ($global:SaylterPbPhaseW -gt 0) {
        $global:SaylterPbDoneW = $global:SaylterPbPhaseBase + $global:SaylterPbPhaseW
    }
    $global:SaylterPbPhase      = $name
    $global:SaylterPbPhaseW     = $weight
    $global:SaylterPbPhaseBase  = $global:SaylterPbDoneW
    $global:SaylterPbPhaseDone  = 0
    $global:SaylterPbPhaseTotal = 0
    Write-BuildBar
}

function Add-PhaseWork([int]$n) {
    if ($n -gt 0) { $global:SaylterPbPhaseTotal += $n }
    Write-BuildBar
}

function Step-Phase([int]$n = 1) {
    $global:SaylterPbPhaseDone += $n
    if ($global:SaylterPbPhaseTotal -gt 0) {
        $f = $global:SaylterPbPhaseDone / $global:SaylterPbPhaseTotal
        if ($f -gt 1) { $f = 1 }
        $global:SaylterPbDoneW = $global:SaylterPbPhaseBase + $global:SaylterPbPhaseW * $f
    }
    Write-BuildBar
}

function Complete-Phase {
    $global:SaylterPbDoneW = $global:SaylterPbPhaseBase + $global:SaylterPbPhaseW
    if ($global:SaylterPbPhaseTotal -gt 0) { $global:SaylterPbPhaseDone = $global:SaylterPbPhaseTotal }
    Write-BuildBar
}

function Close-BuildBar {
    if (!$global:SaylterPbEnabled) { return }
    $global:SaylterPbDoneW      = $global:SaylterPbTotalW
    $global:SaylterPbPhase      = '完成'
    $global:SaylterPbPhaseTotal = 0
    Write-BuildBar
    Microsoft.PowerShell.Utility\Write-Host ''
    # 收尾后关掉进度条模式：后面的"构建完成"之类收尾信息要正常可见。
    $global:SaylterPbEnabled = $false
}

# ============================================================
# Write-Host 包装
# ------------------------------------------------------------
# 进度条模式下**完全不显示普通日志**：每一条日志只换一次进度条重绘，
# 屏幕上永远只有一行进度。参数签名与内置 Write-Host 一致（-Object /
# -NoNewline / -ForegroundColor / -BackgroundColor / -Separator），
# 所以脚本里几百个调用点不需要改动。
#
# 唯一的例外是错误：红色输出或带 FAIL/ERROR/MISSING 之类字样的行必须
# 照常打印，否则构建失败时会只剩一个停在 90% 的进度条。错误行输出前
# 先抹掉进度条，保证它独占一行、可被复制。
#
# 进度条关闭时（输出被重定向 / SAYLTER_BUILD_PROGRESS 未设置）直接透传
# 给内置命令，行为和以前完全一样。
# ============================================================
function Write-Host {
    [CmdletBinding()]
    param(
        [Parameter(Position = 0, ValueFromPipeline = $true)]
        [object[]]$Object,
        [switch]$NoNewline,
        [ConsoleColor]$ForegroundColor,
        [ConsoleColor]$BackgroundColor,
        [object]$Separator
    )

    process {
        if (!$global:SaylterPbEnabled) {
            $pass = @{}
            if ($null -ne $Object) { $pass['Object'] = $Object }
            if ($NoNewline) { $pass['NoNewline'] = $true }
            if ($PSBoundParameters.ContainsKey('ForegroundColor')) { $pass['ForegroundColor'] = $ForegroundColor }
            if ($PSBoundParameters.ContainsKey('BackgroundColor')) { $pass['BackgroundColor'] = $BackgroundColor }
            if ($PSBoundParameters.ContainsKey('Separator')) { $pass['Separator'] = $Separator }
            Microsoft.PowerShell.Utility\Write-Host @pass
            return
        }

        $isError = $false
        if ($PSBoundParameters.ContainsKey('ForegroundColor')) {
            if ($ForegroundColor -eq [ConsoleColor]::Red) { $isError = $true }
        }
        if (!$isError -and ($null -ne $Object)) {
            # Write-Host 允许一次传多个对象（Write-Host $a $b），这里先
            # 拼成一行再判断是不是错误信息。声明成 [object] 会让这种
            # 多参数调用直接报"找不到位置参数 1"，整份脚本到处刷红字。
            $flat = ($Object | ForEach-Object { [string]$_ }) -join ' '
            if ($flat -match 'FAIL|ERROR|error|MISSING|OVERFLOW|NOT FOUND|OVERLAPS') {
                $isError = $true
            }
        }

        if (!$isError) {
            # 普通日志：一律吞掉，只保持进度条在刷新。
            if (!$NoNewline) { Write-BuildBar }
            return
        }

        # 错误：独占一行。
        Microsoft.PowerShell.Utility\Write-Host ("`r" + (' ' * 120)) -NoNewline
        $pass = @{}
        if ($null -ne $Object) { $pass['Object'] = $Object }
        if ($NoNewline) { $pass['NoNewline'] = $true }
        if ($PSBoundParameters.ContainsKey('ForegroundColor')) { $pass['ForegroundColor'] = $ForegroundColor }
        if ($PSBoundParameters.ContainsKey('BackgroundColor')) { $pass['BackgroundColor'] = $BackgroundColor }
        Microsoft.PowerShell.Utility\Write-Host @pass
        if (!$NoNewline) { Write-BuildBar }
    }
}

# ============================================================
# 增量判断（必须定义在脚本前部）
# ------------------------------------------------------------
# PowerShell 是按顺序执行的：函数只有先定义才能被调用。这几个判断
# 早期只出现在编译循环附近，于是脚本前半段（汇编、字体嵌入）一旦
# 提前调用就会得到"术语不会被识别"的报错，而报错又被 2>&1 吞进
# 日志——表面上构建成功，实际每个判断都失效，产物每轮全量重做。
#
# $script:forceAll / $script:depStamp 在下面才被赋值；函数体是在调用
# 时读取它们的，所以放在这里仍然能拿到正确值。未赋值时按"没有额外
# 失效条件"处理。
# ============================================================
function Test-Stale([string]$out, [string[]]$srcs) {
    if (!(Test-Path -LiteralPath $out)) { return $true }
    $o = (Get-Item -LiteralPath $out).LastWriteTime
    foreach ($s in $srcs) {
        if (!(Test-Path -LiteralPath $s)) { return $true }
        if ((Get-Item -LiteralPath $s).LastWriteTime -gt $o) { return $true }
    }
    return $false
}

function Need-Compile([string]$obj, [string]$src) {
    if ($script:forceAll) { return $true }
    if (!(Test-Path -LiteralPath $obj)) { return $true }
    $o = (Get-Item -LiteralPath $obj).LastWriteTime
    if ($null -ne $script:depStamp -and $script:depStamp -ne [datetime]::MinValue) {
        if ($o -lt $script:depStamp) { return $true }
    }
    if ((Get-Item -LiteralPath $src).LastWriteTime -gt $o) { return $true }
    return $false
}

function Need-BuildFile([string]$out, [string[]]$srcs) {
    if ($script:forceAll) { return $true }
    if (!(Test-Path -LiteralPath $out)) { return $true }
    $o = (Get-Item -LiteralPath $out).LastWriteTime
    if ($null -ne $script:depStamp -and $script:depStamp -ne [datetime]::MinValue) {
        if ($o -lt $script:depStamp) { return $true }
    }
    foreach ($s in $srcs) {
        if (!(Test-Path -LiteralPath $s)) { return $true }
        if ((Get-Item -LiteralPath $s).LastWriteTime -gt $o) { return $true }
    }
    return $false
}

# 只比较源文件时间，不理会 depStamp（内核公共头的变化）。
# 用在"与内核头文件无关"的宿主侧产物上：示例 PE、运行时 shim、
# 字体嵌入、blob 封装。它们仅仅因为改了内核头或构建脚本就整批重做
# 属于纯浪费，而且会把内核链接判断永久污染成"总是需要重链"。
function Need-BuildFileNoStamp([string]$out, [string[]]$srcs) {
    if ($script:forceAll) { return $true }
    return (Test-Stale $out $srcs)
}

# ============================================================
# 定点构建（-Only）
# ------------------------------------------------------------
# 头文件依赖没有被跟踪：改 gui_internal.h 时增量构建不会重编相关 .c，
# 于是出现"改了头文件但产物没变"的漏构建。这里提供显式指定：
#   .\build.ps1 -Only gui            GUI 组（八个文件）强制重编
#   .\build.ps1 -Only gui,gui_core   只重编点名文件
#   .\build.ps1 -Only fs             图片/图标/快捷方式组
# 点名文件强制重编（忽略时间戳），其余内核文件直接复用旧 .o；
# 旧 .o 不存在时仍会编译，避免链接阶段缺目标。不写 -Only 行为不变。
# ============================================================
$OnlyGroups = @{
    'gui' = @('gui','gui_core','gui_dwm','gui_taskbar','gui_dialog','gui_icon','gui_slyz','gui_pe','gui_notify')
    'fs'  = @('image','png_dec','jpeg_dec','svg_dec','inflate','slyo','ico','icon','shortcut')
}

# -Only 的分隔符归一化
# ------------------------------------------------------------
# 用 `powershell -File build.ps1 -Only net,js_dom` 调用时，-File 模式
# 不会在逗号处拆参数：[string[]]$Only 收到的是**一个**元素
# "net,js_dom"。旧的比较逻辑拿整串去核对文件名，自然匹配不到任何目标，
# 于是所有 .o 都被当作"未点名"直接复用，表现为"改了代码但镜像没变"。
# 这里统一按逗号拆一次，让引号/不引号、数组/单串两种写法都等价。
$script:OnlyExpanded = @()
foreach ($item in $Only) {
    foreach ($piece in ($item -split ',')) {
        $t = $piece.Trim()
        if ($t -ne '') { $script:OnlyExpanded += $t }
    }
}

$script:onlySet = @{}
foreach ($item in $script:OnlyExpanded) {
    $key = $item.ToLower()
    if ($OnlyGroups.ContainsKey($key)) {
        foreach ($name in $OnlyGroups[$key]) { $script:onlySet[$name] = $true }
    } else {
        $script:onlySet[$key] = $true
    }
}
$script:onlyMode = ($script:OnlyExpanded.Count -gt 0)
if ($script:onlyMode) {
    Write-Host '===== ONLY MODE =====' -ForegroundColor Cyan
    Write-Host ("  targets: {0}" -f (($script:onlySet.Keys | Sort-Object) -join ', ')) -ForegroundColor Cyan

    # 拆分后仍然匹配不到任何源文件的名字：直接报错退出，不再静默复用。
    # 这类拼写错误（例如 -Only gui_taskbars）以前会让整个构建"成功但
    # 什么都没编"，代价是排障半小时。
    $known = @{}
    foreach ($f in @(Get-ChildItem 'src\kernel' -File -Filter *.c)) {
        $known[$f.BaseName.ToLower()] = $true
    }
    foreach ($f in @(Get-ChildItem 'src\fs' -File -Filter *.c)) {
        $known[$f.BaseName.ToLower()] = $true
    }
    foreach ($k in $script:onlySet.Keys) {
        if ($OnlyGroups.ContainsKey($k)) { continue }
        if (!$known.ContainsKey($k)) {
            Write-Host ("  ERROR: -Only 目标 '{0}' 找不到同名源文件（src\kernel 与 src\fs）。" -f $k) -ForegroundColor Red
            Write-Host '         可用组: gui / fs，或直接写文件名，如 -Only net,js_dom,gui' -ForegroundColor Red
            exit 1
        }
    }
}

# ============================================================
# 编译参数（x86_64 / 长模式 / 无运行时）
# ------------------------------------------------------------
# -mno-red-zone      : 中断与任务切换会覆盖红区，必须禁用
# -fno-pic / -fno-pie: ELF 目标固定链接地址，不能生成 GOT/PLT
# -fcf-protection=none: 裸机内核不使用 CET 属性段
# -fno-stack-protector  : 避免引入 __stack_chk_fail
# -mcmodel=small     : 所有地址 < 2GB，使用 32 位绝对寻址
#
# -mno-sse*：QEMU TCG 逐条翻译 SIMD 指令，SSE2 编译的热路径在
# 虚拟机上实测反而更慢（显示与解码都是如此）。真机上 SSE2 有收益，
# 但在得到可对比的帧时间数据之前不再全局启用。pm.asm 仍然设置
# CR0.MP 与 CR4.OSFXSR/OSXMMEXCPT，为将来按 CPU 能力分组编译留好
# 硬件前提；当前没有代码生成 SSE 指令。
# ============================================================
$dbgDefine = ''
# 疯狂模式（-Crazy）：用于真机 VBE 初始化后黑屏的定位。
# 它强制打开调试控制台（SAYLTER_DEBUG=1），并额外定义 SAYLTER_CRAZY=1，
# 让内核把当前 VBE 画面与 backbuffer 的缩略帧实时裸写进启动盘。
if ($Crazy) {
    $Debug = $true
    Write-Host '===== CRAZY MODE =====' -ForegroundColor Magenta
    Write-Host '  VBE frame raw dump + forced debug console' -ForegroundColor Magenta
}
if ($Debug) {
    $dbgDefine = ' -DSAYLTER_DEBUG=1'
    Write-Host '===== DEBUG MODE =====' -ForegroundColor Yellow
    Write-Host '  early console + serial dump + HUD + safe format' -ForegroundColor Yellow
}
if ($Crazy) {
    $dbgDefine += ' -DSAYLTER_CRAZY=1'
}

$cf = '-ffreestanding -m64 -nostdlib -nostartfiles -fno-builtin -O0 ' +
      '-Isrc\include -Isrc\include\freestanding ' +
      '-fno-exceptions -fno-asynchronous-unwind-tables -fno-unwind-tables ' +
      '-fno-stack-protector -mno-red-zone ' +
      '-mno-sse -mno-sse2 -mno-mmx -mno-3dnow -mcmodel=small ' +
      '-fno-pic -fno-pie -fcf-protection=none' + $dbgDefine
$cfVbe = $cf + ' -DSAYLTER_VBE=1'
$cfArgs = $cf.Split(' ')
$cfVbeArgs = $cfVbe.Split(' ')

# 绘制热路径用 -O2：tty/vbe/editor 的像素循环在 -O0 下慢一个数量级。
# -fno-tree-loop-distribute-patterns 防止循环被改写成 memcpy/memset 调用。
$cfFast = $cf + ' -O2 -fno-tree-loop-distribute-patterns'
$cfVbeFast = $cfVbe + ' -O2 -fno-tree-loop-distribute-patterns'
$cfFastArgs = $cfFast.Split(' ')
$cfVbeFastArgs = $cfVbeFast.Split(' ')

# x86_64-elf-gcc 默认使用 System V AMD64 ABI：整型/指针参数走
# rdi/rsi/rdx/rcx/r8/r9，浮点参数走 XMM0-7，非易失寄存器为
# rbx/rbp/r12-r15。内核主体、NASM 胶水（usermode.asm）与 .slys
# 模块全部按这一套约定编写；只有 Windows PE（peruntime.dll /
# slyzc 生成的 exe）之所以单独保持 Microsoft x64 ABI，是因为
# 那是 Windows 二进制的既有格式，用 EFIAPI(ms_abi) 显式标注。
# 含 float/double 的文件单独启用 SSE2，其余保持 -mno-sse。
$cfFp = $cf + ' -msse2 -mfpmath=sse -fno-tree-vectorize'
$cfFpArgs = $cfFp.Split(' ')

# vbe.c 的像素热路径用 128 位 SSE 写（每行 2 次 16B 写代替 16 次 4B 写）。
# CPU 至少 SSE3，SSE2 指令永远可用；只影响这一个文件。
$cfVbeFastSse = $cfVbe + ' -O2 -msse2 -mfpmath=sse -fno-tree-loop-distribute-patterns'
$cfVbeFastSseArgs = $cfVbeFastSse.Split(' ')

# gpu.c 的基准测试需要和 vbe.c 走同一条 SSE2 全屏拷贝，才能公平
# 比较 GPU / CPU 两条路径；其余 GPU 逻辑不含浮点，-msse2 只影响
# 这一个文件。
$cfFastSse = $cf + ' -O2 -msse2 -mfpmath=sse -fno-tree-loop-distribute-patterns'
$cfFastSseArgs = $cfFastSse.Split(' ')
$cfFastFp = $cfFast + ' -msse2 -mfpmath=sse -fno-tree-vectorize'
$cfFastFpArgs = $cfFastFp.Split(' ')

$gcc = 'D:\msys2-64\ucrt64\bin\gcc.exe'
$gpp = 'D:\msys2-64\ucrt64\bin\g++.exe'
$nasm = 'D:\msys2-64\mingw64\bin\nasm.exe'
$objcopy = 'D:\msys2-64\ucrt64\bin\objcopy.exe'
$nm = 'D:\msys2-64\ucrt64\bin\nm.exe'
$size = 'D:\msys2-64\ucrt64\bin\size.exe'
$dd = 'D:\msys2-64\usr\bin\dd.exe'

# ============================================================
# 目标代码（内核 / 驱动 / 模块 / 用户态 ELF）使用真正的 ELF 交叉工具链，
# 不再用 Windows 版 ucrt64 gcc + --image-base=0 伪装 ELF。
# 交叉工具链放在 E:\dev（E: 是数据盘 WD10EZEX 的 NTFS 分区，不是虚拟盘）：
#   E:\dev\x86_64-elf-tools-windows   -> x86_64-elf-gcc
#   E:\dev\i686-elf-tools-windows     -> i686-elf-gcc（32 位目标）
# 主机侧工具（mkfs2 / mkslys / slyzc / mktools）仍然用 ucrt64 gcc，
# 因为它们需要在 Windows 上直接运行。
# ============================================================
$elfRoot = 'E:\dev\x86_64-elf-tools-windows'
$elf32Root = 'E:\dev\i686-elf-tools-windows'
$x64gcc = "$elfRoot\bin\x86_64-elf-gcc.exe"
$x64gpp = "$elfRoot\bin\x86_64-elf-g++.exe"
$x64objcopy = "$elfRoot\bin\x86_64-elf-objcopy.exe"
$x64nm = "$elfRoot\bin\x86_64-elf-nm.exe"
$x64size = "$elfRoot\bin\x86_64-elf-size.exe"
$i686gcc = "$elf32Root\bin\i686-elf-gcc.exe"
if (!(Test-Path $x64gcc) -or !(Test-Path $x64objcopy)) {
    Write-Host '  ELF TOOLCHAIN MISSING: E:\dev\x86_64-elf-tools-windows not found' -ForegroundColor Red
    exit 1
}
if (!(Test-Path $i686gcc)) {
    Write-Host '  ELF32 TOOLCHAIN MISSING: E:\dev\i686-elf-tools-windows not found' -ForegroundColor Red
    exit 1
}

# g++/gcc 生成的构建期工具（slyzc / mkasset / mkfs2 / mkslys）动态链接
# ucrt64 运行库。若 PATH 里先命中 mingw64 或 mingw32 的同名 DLL，进程会
# 以 0xC0000139（ENTRYPOINT_NOT_FOUND）退出，表现为"工具明明编译成功却
# 跑不起来"。这里把 ucrt64\bin 固定放到 PATH 最前面。
$ucrtBin = 'D:\msys2-64\ucrt64\bin'
if ((Test-Path $ucrtBin) -and (($env:PATH -split ';') -notcontains $ucrtBin)) {
    $env:PATH = "$ucrtBin;$env:PATH"
}

# ============================================================
# 系统版本（唯一权威来源：src\include\saylter_version.h）
# ------------------------------------------------------------
# 同一个版本字符串会写入两处：
#   1. 镜像 LBA18 的 512B 版本固化块（sfc repair --full 读取）；
#   2. 镜像内 C:\etc\version（离线核对与 sfc status）。
# 修改版本只需要改头文件，构建脚本负责解析和落盘。
# ============================================================
$verHeaderPath = 'src\include\saylter_version.h'
if (!(Test-Path -LiteralPath $verHeaderPath)) {
    Write-Host '  VERSION HEADER MISSING: src\include\saylter_version.h' -ForegroundColor Red
    exit 1
}
$verHeader = Get-Content -LiteralPath $verHeaderPath -Raw
$mVer = [regex]::Match($verHeader, '(?m)^#define\s+SAYLTER_VERSION\s+"([^"]+)"')
$mArch = [regex]::Match($verHeader, '(?m)^#define\s+SAYLTER_VERSION_ARCH\s+"([^"]+)"')
if (-not $mVer.Success) {
    Write-Host '  VERSION PARSE FAILED: SAYLTER_VERSION not found' -ForegroundColor Red
    exit 1
}
$OsVersion = $mVer.Groups[1].Value
$OsArch = if ($mArch.Success) { $mArch.Groups[1].Value } else { 'x86_64' }
$OsBuild = (Get-Date).ToString('yyyyMMdd')
Write-Host ("  version: {0} ({1}) build {2}" -f $OsVersion, $OsArch, $OsBuild)

$SECTOR_BOOT   = 0
$SECTOR_STAGE2 = 1
$SECTOR_PM     = 5
$SECTOR_VERSION = 18       # 版本固化块（stage2 占 LBA1..4，pm 占 LBA5..11）
$SECTOR_KERNEL = 19
$SECTOR_MODULE = 6144      # SlyzFS v2 .slys 原始模块（内核载荷之后）
$SECTOR_FS     = 8192
# 默认 512MB；-ImageSizeGB 可生成稀疏大镜像（1GB = 2097152 个 512B 扇区）。
# 原默认 128MB 在预装字库与应用后会到 93% 占用，导致新建文件写不进去，
# fd 写入自测因此长期失败。512MB 让"空间不足"不再是任何写入问题的嫌疑。
$IDE_SECTORS   = 1048576
if ($ImageSizeGB -gt 0) {
    $IDE_SECTORS = [int64]$ImageSizeGB * 2097152
}
$ideImg = if ($ImagePath -ne '') { $ImagePath } else { "$bld\saylter-ide.img" }

$KERNEL_BASE   = 0x100000     # linker.ld 的加载地址（1MB，64KB 对齐）
$LOAD_END_MAX  = 0x3F0000     # 0x3FF000 是内核初始栈顶，镜像不能顶到栈
$BSS_END_MAX   = 0x02000000   # BSS 从 22MB 起（扫描缓冲扩到 12MB 后），32MB 是模块竞技场起点
$PM_MAX_BYTES  = 0x1600       # 0x9C00 - 0x8600，VBE 实模式缓冲区起点

# ============================================================
# 镜像 I/O：进程内 C# 实现
# ------------------------------------------------------------
# 以前每个扇区写入都调用一次 MSYS2 的 dd.exe：创建进程、解析参数、
# 打开/关闭文件。镜像阶段要写上百次，进程启动开销占了大头。
# 这里用 Add-Type 编译一个极小的静态类，在同一次 PowerShell 进程内
# 直接用 FileStream 做 seek + copy/zero，语义与
# `dd bs=512 seek=N conv=notrunc` 一致，但没有进程开销。
# ============================================================
if (-not ('SaylterImgIo' -as [type])) {
    Add-Type -TypeDefinition @'
using System;
using System.IO;

public static class SaylterImgIo {
    private const int BUF = 1 << 20;

    // 把整个 src 写到 dst 的 lba*512 偏移处，不截断目标文件。
    public static void WriteFileAt(string src, string dst, long lba) {
        using (var output = new FileStream(dst, FileMode.Open, FileAccess.Write, FileShare.Read, BUF, FileOptions.None)) {
            output.Seek(lba * 512L, SeekOrigin.Begin);
            using (var input = new FileStream(src, FileMode.Open, FileAccess.Read, FileShare.Read, BUF, FileOptions.None)) {
                input.CopyTo(output, BUF);
            }
        }
    }

    // 从 lba 起写 sectors 个 512 字节的零。
    public static void ZeroAt(string dst, long lba, long sectors) {
        if (sectors <= 0) return;
        byte[] zeros = new byte[BUF];
        long left = sectors * 512L;
        using (var output = new FileStream(dst, FileMode.Open, FileAccess.Write, FileShare.Read, BUF, FileOptions.None)) {
            output.Seek(lba * 512L, SeekOrigin.Begin);
            while (left > 0) {
                int n = (left > BUF) ? BUF : (int)left;
                output.Write(zeros, 0, n);
                left -= n;
            }
        }
    }

    // 整文件复制：走系统 CopyFileEx，比 Copy-Item 的大文件路径快得多。
    public static void CopyWhole(string src, string dst, bool overwrite) {
        File.Copy(src, dst, overwrite);
    }
}
'@
}

function Write-Sector($src, $dstImg, $lba) {
    [SaylterImgIo]::WriteFileAt($src, $dstImg, [long]$lba)
}

# 区间清零。
# New-SparseImage 在镜像大小不变时会复用旧文件，而 Write-Sector 若带
# conv=sparse 就会跳过全零块、不覆盖目标位置，于是"新内容为零、旧内容
# 非零"的区域会保留上一代镜像的字节。字体点阵表里有大片零，曾因此把
# 空格字模读成上一版留下的字形，表现为界面空格随机变成 ^ 或 /。
# 因此内核区在写入前必须显式清零。
function Clear-Sectors($dstImg, $lba, $count) {
    if ($count -le 0) { return }
    [SaylterImgIo]::ZeroAt($dstImg, [long]$lba, [long]$count)
}

# ============================================================
# 版本固化块（与 src\include\version_block.h 逐字节一致）
# ------------------------------------------------------------
# 布局：magic[8] + version[24] + arch[12] + build[24] +
#       block_version/image_sectors/kernel_sectors/flags 各 4B +
#       reserved[424] + crc32（前 508 字节）。
# ============================================================
function Get-Crc32([byte[]]$data, [int]$offset, [int]$len) {
    # 全部使用十进制常量：PowerShell 会把大于 0x7FFFFFFF 的十六进制
    # 字面量解析成负的 Int32，直接用会得到错误的 CRC。
    [int64]$c = 4294967295
    for ($i = 0; $i -lt $len; $i++) {
        $c = [int64]([int64]$c -bxor [int64]$data[$offset + $i])
        for ($k = 0; $k -lt 8; $k++) {
            if (($c -band [int64]1) -ne 0) {
                $c = [int64](([int64]$c -shr 1) -bxor [int64]3988292384)
            } else {
                $c = [int64](([int64]$c -shr 1))
            }
        }
    }
    return [uint32]([int64](([int64]$c) -bxor [int64]4294967295))
}

function Set-AsciiField([byte[]]$buf, [int]$off, [int]$len, [string]$text) {
    # 先清零再按字段容量写满：magic 是 8 字节定长且不带结尾 NUL，
    # 版本/架构/日期等字符串由剩余零字节自然终止。
    for ($i = 0; $i -lt $len; $i++) { $buf[$off + $i] = 0 }
    $n = [Math]::Min($text.Length, $len)
    for ($i = 0; $i -lt $n; $i++) {
        $buf[$off + $i] = [byte][char]$text[$i]
    }
}

function Set-U32Field([byte[]]$buf, [int]$off, [uint32]$v) {
    $buf[$off]     = [byte]($v -band 0xFF)
    $buf[$off + 1] = [byte](($v -shr 8) -band 0xFF)
    $buf[$off + 2] = [byte](($v -shr 16) -band 0xFF)
    $buf[$off + 3] = [byte](($v -shr 24) -band 0xFF)
}

function New-VersionBlockFile([string]$path, [string]$version, [string]$arch,
                              [string]$build, [uint32]$imageSectors,
                              [uint32]$kernelSectors) {
    $buf = New-Object byte[] 512
    Set-AsciiField $buf 0 8 'SLYVER01'
    Set-AsciiField $buf 8 24 $version
    Set-AsciiField $buf 32 12 $arch
    Set-AsciiField $buf 44 24 $build
    Set-U32Field $buf 68 ([uint32]1)
    Set-U32Field $buf 72 $imageSectors
    Set-U32Field $buf 76 $kernelSectors
    Set-U32Field $buf 80 ([uint32]0)
    Set-U32Field $buf 508 (Get-Crc32 $buf 0 508)
    [IO.File]::WriteAllBytes($path, $buf)
}

# 创建稀疏镜像：先标记 sparse，再 SetLength。
# 这样 512GB 的"地狱盘"在磁盘上只占用实际写入的几十 MB。
function New-SparseImage($path, [int64]$bytes) {
    if ((Test-Path -LiteralPath $path) -and ((Get-Item -LiteralPath $path).Length -eq $bytes)) {
        return
    }
    Remove-Item $path -ErrorAction SilentlyContinue
    # 镜像被重建时文件系统区域为空：清掉增量标记，强制 mkfs2 重新格式化。
    $fsStampNow = "$bld\.fsstamp"
    if (Test-Path -LiteralPath $fsStampNow) { Remove-Item -LiteralPath $fsStampNow -Force }
    $fs = [IO.File]::Create($path)
    $fs.Close()
    & fsutil sparse setflag $path 2>$null | Out-Null
    $fs = [IO.File]::Open($path, [IO.FileMode]::Open, [IO.FileAccess]::ReadWrite)
    $fs.SetLength($bytes)
    $fs.Close()
}

function Build-IdeImg($outPath, $pmBin, $kernelBin) {
    $expected = [int64]$IDE_SECTORS * 512
    $inputs = @("$bld\boot.bin", "$bld\stage2.bin", $pmBin, $kernelBin, "$bld\slyzfs2.slys")

    # 增量判断：镜像本身比所有输入都新就整段跳过。
    # 这不只是省几次写入——镜像的时间戳会参与安装盘与 ISO 的内容指纹，
    # 每轮都摸一遍等于逼着后面两个 500MB 级的产物一起重做。
    #
    # 每个导致重建的原因都必须显式打印出来。以前这里静默返回 true，
    # 于是"镜像为什么又重建"只能靠猜——而猜错一次就要多花几十秒。
    $need = $true
    $imgTime = [datetime]::MinValue
    if (!(Test-Path -LiteralPath $outPath)) {
        Write-Host '  [ide] rebuild: image file missing'
    } else {
        $imgItem = Get-Item -LiteralPath $outPath
        $imgTime = $imgItem.LastWriteTime
        if ($imgItem.Length -ne $expected) {
            Write-Host ("  [ide] rebuild: size {0} != expected {1}" -f $imgItem.Length, $expected)
        } else {
            $need = $false
            foreach ($p in $inputs) {
                if (!(Test-Path -LiteralPath $p)) {
                    Write-Host ("  [ide] rebuild: input missing -> {0}" -f $p)
                    $need = $true
                    break
                }
                $t = (Get-Item -LiteralPath $p).LastWriteTime
                if ($t -gt $imgTime) {
                    Write-Host ("  [ide] rebuild: newer input -> {0} ({1} > image {2})" -f `
                        (Split-Path -Leaf $p), $t.ToString('HH:mm:ss.fff'), $imgTime.ToString('HH:mm:ss.fff'))
                    $need = $true
                    break
                }
            }
        }
    }
    if (!$need) {
        Write-Host ("  .. saylter-ide.img up to date ({0})" -f $imgTime.ToString('HH:mm:ss.fff'))
        return
    }

    New-SparseImage $outPath $expected
    Write-Sector "$bld\boot.bin"   $outPath $SECTOR_BOOT
    Write-Sector "$bld\stage2.bin" $outPath $SECTOR_STAGE2
    Write-Sector $pmBin             $outPath $SECTOR_PM
    Clear-Sectors $outPath $SECTOR_KERNEL ($SECTOR_MODULE - $SECTOR_KERNEL)
    Write-Sector $kernelBin         $outPath $SECTOR_KERNEL
    if (Test-Path "$bld\slyzfs2.slys") {
        Write-Sector "$bld\slyzfs2.slys" $outPath $SECTOR_MODULE
    }
}

Write-Host '===== compile ====='

# 进度条阶段 1：汇编 + 用户态组件（fsd / 网络服务 / 合成服务 / calc /
# slyzrun / PE 运行时与示例）。这一段的步数是固定的 6 个产物组，
# 每完成一组推进一次，不做"按时间流"的假动画。
Start-Phase '汇编与用户态组件' 15
Add-PhaseWork 6

# NASM 汇编本身只要几十毫秒，但每次重跑都会刷新 .o 的时间戳，
# 让"是否需要重新链接内核"的判断永远成立。这里全部改成条件汇编。
if (Need-Compile "$bld\stage2.bin" "src\boot\stage2.asm") {
    & $nasm -f bin -o "$bld\stage2.bin" "src\boot\stage2.asm" 2>&1 | Out-Null
}
if (Need-Compile "$bld\entry64.o" "src\boot\entry64.asm") {
    & $nasm -f elf64 -o "$bld\entry64.o" "src\boot\entry64.asm" 2>&1
}
if (!(Test-Path "$bld\entry64.o")) {
    Write-Host '  NASM FAILED (entry64)' -ForegroundColor Red
    exit 1
}

# AP 启动引导：16 位实模式 -> 32 位 -> 64 位，作为内核 .text 的一部分，
# 运行时由 smp.c 复制到 0x7000 再发 SIPI。
if (Need-Compile "$bld\ap_tramp.o" "src\boot\ap_tramp.asm") {
    & $nasm -f elf64 -o "$bld\ap_tramp.o" "src\boot\ap_tramp.asm" 2>&1
}
if (!(Test-Path "$bld\ap_tramp.o")) {
    Write-Host '  NASM FAILED (ap_tramp)' -ForegroundColor Red
    exit 1
}

# ring3 入口 / 系统调用 / 异常桩（进程地址空间，Phase 0/1）
if (Need-Compile "$bld\usermode.o" "src\kernel\usermode.asm") {
    & $nasm -f elf64 -o "$bld\usermode.o" "src\kernel\usermode.asm" 2>&1
}
if (!(Test-Path "$bld\usermode.o")) {
    Write-Host '  NASM FAILED (usermode)' -ForegroundColor Red
    exit 1
}
# pm.asm 需要内核扇区数，等 kernel.bin 生成后再汇编（见下方）

$stage2Size = (Get-Item "$bld\stage2.bin").Length
if ($stage2Size -ne 2048) {
    Write-Host ("  STAGE2 SIZE: {0}B (expected 2048B)" -f $stage2Size) -ForegroundColor Red
    exit 1
}

# ---- 内嵌 Ubuntu Mono（所有构建） ----
# 全新安装的系统文件系统是空的，没有 system\fonts 下的 TTF；如果只有
# 调试版内嵌字体会导致安装后 SlyerType 关闭、文字回退点阵（"狗啃字"）。
# 因此发布版同样把字体作为只读资源链接进内核（205KB）。
$fontEmbedObj = @()
$fontSrc = 'fonts\ubuntu-mono\UbuntuMono-Regular.ttf'
$fontObj = "$bld\font_embed.o"
if ((Need-BuildFileNoStamp $fontObj @($fontSrc)) -or !(Test-Path "$bld\stfont.bin")) {
    Copy-Item $fontSrc "$bld\stfont.bin" -Force
    & $x64objcopy -I binary -O elf64-x86-64 -B i386:x86-64 `
        --rename-section '.data=.rodata,alloc,load,readonly,data,contents' `
        --redefine-sym '_binary_build_stfont_bin_start=slyertype_embedded_ttf' `
        --redefine-sym '_binary_build_stfont_bin_end=slyertype_embedded_ttf_end' `
        "$bld\stfont.bin" $fontObj 2>&1 | Out-Null
    if (!(Test-Path $fontObj)) {
        Write-Host '  FONT EMBED FAILED' -ForegroundColor Red
        exit 1
    }
    Write-Host '  embedded Ubuntu Mono (rebuilt)'
} else {
    # 字体 205KB，objcopy 本身不慢，但它的时间戳会变成"最新"，
    # 从而让内核链接判断永远为真——每次构建都白白重链一次。
    Write-Host '  .. font_embed.o up to date'
}
$fontEmbedObj = @($fontObj)

# ---- 内嵌 ring3 演示镜像 ----
# 用户程序是扁平二进制，加载到 USER_BASE（0x400000000000）。
# 用 objcopy 变成 .rodata 目标文件，C 侧直接引用符号，
# 避免在源码里维护一大段机器码数组。
$userBlobNames = @('userdemo', 'schedspin', 'schedtalk', 'fdtest')
foreach ($blobName in $userBlobNames) {
    $bin = "$bld\$blobName.bin"
    $obj = "$bld\${blobName}_blob.o"
    # 这几个 asm 是演示用的小镜像，nasm 很快，但 objcopy 出来的 .o
    # 时间戳会变成"最新"，让内核链接判断每次都成立。源没变就跳过。
    if (Need-BuildFileNoStamp $obj @("src\user\$blobName.asm")) {
        & $nasm -f bin -o $bin "src\user\$blobName.asm" 2>&1
        if (!(Test-Path $bin)) {
            Write-Host ("  NASM FAILED ({0})" -f $blobName) -ForegroundColor Red
            exit 1
        }
        & $x64objcopy -I binary -O elf64-x86-64 -B i386:x86-64 `
            --rename-section '.data=.rodata,alloc,load,readonly,data,contents' `
            --redefine-sym "_binary_build_${blobName}_bin_start=${blobName}_blob" `
            --redefine-sym "_binary_build_${blobName}_bin_end=${blobName}_blob_end" `
            $bin $obj 2>&1 | Out-Null
        if (!(Test-Path $obj)) {
            Write-Host ("  USER BLOB EMBED FAILED ({0})" -f $blobName) -ForegroundColor Red
            exit 1
        }
        Write-Host ("  embedded {0}.bin ({1} bytes)" -f $blobName, (Get-Item $bin).Length)
    }
}

# ---- ring3 文件系统服务（fsd，Track 01） ----
# fsd 是第一个纯 C 的 ring3 系统服务：不链接任何内核符号，只通过
# int 0x80 访问块设备与进程邮箱。代码模型必须是 large：镜像链接
# 在 USER_BASE（0x400000000000），small 模型的 32 位重定位装不下
# 这个地址。链接脚本把 .bss 夹在两个 PROGBITS 段之间，objcopy 输出
# 扁平镜像时才会用 0 把静态数组补齐。
$fsdBin = "$bld\fsd.bin"
$fsdObj = "$bld\fsd_blob.o"
$fsdCf = @('-m64','-ffreestanding','-nostdlib','-nostartfiles',
           '-fno-builtin','-O2','-fno-tree-loop-distribute-patterns',
           '-Isrc\include','-Isrc\include\freestanding',
           '-fno-exceptions','-fno-asynchronous-unwind-tables','-fno-unwind-tables',
           '-fno-stack-protector','-mno-red-zone','-mno-sse','-mno-sse2',
           '-mno-mmx','-mno-3dnow','-mcmodel=large','-fno-pic','-fno-pie',
           '-fcf-protection=none','-Wall','-Wextra')
$fsdLf = @('-m64','-nostdlib','-nostartfiles','-static','-no-pie',
           '-Wl,--build-id=none','-Wl,-z,max-page-size=0x1000',
           '-T','src\services\fsd.ld','-o',"$bld\fsd.elf","$bld\fsd.o")
$fsdNeed = (Need-BuildFile $fsdBin @('src\services\fsd.c','src\services\fsd.ld','src\include\saylter_syscall.h')) `
           -or !(Test-Path "$bld\fsd.o") -or !(Test-Path $fsdObj)
if ($fsdNeed) {
    & $x64gcc @fsdCf -c -o "$bld\fsd.o" 'src\services\fsd.c' 2>&1
    if ($LASTEXITCODE -ne 0) {
        Write-Host '  FSD COMPILE FAILED' -ForegroundColor Red
        exit 1
    }
    & $x64gcc @fsdLf 2>&1
    if ($LASTEXITCODE -ne 0 -or !(Test-Path "$bld\fsd.elf")) {
        Write-Host '  FSD LINK FAILED' -ForegroundColor Red
        exit 1
    }
    & $x64objcopy -O binary "$bld\fsd.elf" $fsdBin 2>&1
    if (!(Test-Path $fsdBin)) {
        Write-Host '  FSD OBJCOPY FAILED' -ForegroundColor Red
        exit 1
    }
    & $x64objcopy -I binary -O elf64-x86-64 -B i386:x86-64 `
        --rename-section '.data=.rodata,alloc,load,readonly,data,contents' `
        --redefine-sym '_binary_build_fsd_bin_start=fsd_blob' `
        --redefine-sym '_binary_build_fsd_bin_end=fsd_blob_end' `
        $fsdBin $fsdObj 2>&1 | Out-Null
    if (!(Test-Path $fsdObj)) {
        Write-Host '  FSD BLOB EMBED FAILED' -ForegroundColor Red
        exit 1
    }
    Write-Host ("  embedded fsd.bin ({0} bytes)" -f (Get-Item $fsdBin).Length)
} else {
    Write-Host ("  .. fsd.bin up to date ({0} bytes)" -f (Get-Item $fsdBin).Length)
}
Step-Phase

# ---- ring3 原生 GUI 应用：计算器（Track 03） ----
# 这是第一个跑在独立进程里的图形应用：镜像链接到 USER_BASE，
# 只通过 int 0x80 申请窗口、取离屏表面、提交脏区。
# 产物直接放进镜像 C:\system\apps\calc.exe，由 runexe 托管启动。
Write-Host '===== native GUI calc (ring3) ====='
$calcBin = "$bld\calc.exe"
$calcElf = "$bld\calc.elf"
$calcObj = "$bld\calc_native.o"
$calcCf = @('-m64','-ffreestanding','-nostdlib','-nostartfiles',
            '-fno-builtin','-O2','-fno-tree-loop-distribute-patterns',
            '-Isrc\include','-Isrc\include\freestanding',
            '-fno-exceptions','-fno-asynchronous-unwind-tables','-fno-unwind-tables',
            '-fno-stack-protector','-mno-red-zone','-mno-sse','-mno-sse2',
            '-mno-mmx','-mno-3dnow','-mcmodel=large','-fno-pic','-fno-pie',
            '-fcf-protection=none','-Wall','-Wextra')
$calcLf = @('-m64','-nostdlib','-nostartfiles','-static','-no-pie',
            '-Wl,--build-id=none','-Wl,-z,max-page-size=0x1000',
            '-T','src\services\fsd.ld','-o',$calcElf,$calcObj)
$calcNeed = (Need-BuildFile $calcBin @('samples\native\calc.c','src\services\fsd.ld')) -or !(Test-Path $calcObj)
if ($calcNeed) {
    & $x64gcc @calcCf -c -o $calcObj 'samples\native\calc.c' 2>&1
    if ($LASTEXITCODE -ne 0) {
        Write-Host '  CALC COMPILE FAILED' -ForegroundColor Red
        exit 1
    }
    & $x64gcc @calcLf 2>&1
    if ($LASTEXITCODE -ne 0 -or !(Test-Path $calcElf)) {
        Write-Host '  CALC LINK FAILED' -ForegroundColor Red
        exit 1
    }
    & $x64objcopy -O binary $calcElf $calcBin 2>&1
    if (!(Test-Path $calcBin)) {
        Write-Host '  CALC OBJCOPY FAILED' -ForegroundColor Red
        exit 1
    }
    Write-Host ("  OK calc.exe ({0} bytes, ring3 GUI)" -f (Get-Item $calcBin).Length) -ForegroundColor Green
} else {
    Write-Host ("  .. calc.exe up to date ({0} bytes)" -f (Get-Item $calcBin).Length)
}
Step-Phase

# ---- ring3 SLYZ v3 解释器（slyzrun） ----
# SLYZ 应用不再由内核解释执行：每个应用启动一个 slyzrun 进程，
# 解释器（slyzvm3.c）随进程加载，宿主调用经 int 0x80 回内核。
# 链接模型与 fsd / calc 完全一致：镜像链接到 USER_BASE、代码模型
# large、只通过系统调用访问外界。
$slyzrunBin = "$bld\slyzrun.bin"
$slyzrunElf = "$bld\slyzrun.elf"
$slyzrunMain = "$bld\slyzrun_main.o"
$slyzrunVm = "$bld\slyzrun_vm.o"
$slyzrunLf = @('-m64','-nostdlib','-nostartfiles','-static','-no-pie',
               '-Wl,--build-id=none','-Wl,-z,max-page-size=0x1000',
               '-T','src\services\fsd.ld','-o',$slyzrunElf,
               $slyzrunMain,$slyzrunVm)
$slyzrunNeed = (Need-BuildFile $slyzrunBin @('src\user\slyzrun.c','src\kernel\slyzvm3.c','src\services\fsd.ld')) `
              -or !(Test-Path $slyzrunMain) -or !(Test-Path $slyzrunVm) -or !(Test-Path "$bld\slyzrun_blob.o")
if ($slyzrunNeed) {
    & $x64gcc @fsdCf -c -o $slyzrunMain 'src\user\slyzrun.c' 2>&1
    if ($LASTEXITCODE -ne 0) {
        Write-Host '  SLYZRUN COMPILE FAILED (main)' -ForegroundColor Red
        exit 1
    }
    & $x64gcc @fsdCf -c -o $slyzrunVm 'src\kernel\slyzvm3.c' 2>&1
    if ($LASTEXITCODE -ne 0) {
        Write-Host '  SLYZRUN COMPILE FAILED (vm)' -ForegroundColor Red
        exit 1
    }
    & $x64gcc @slyzrunLf 2>&1
    if ($LASTEXITCODE -ne 0 -or !(Test-Path $slyzrunElf)) {
        Write-Host '  SLYZRUN LINK FAILED' -ForegroundColor Red
        exit 1
    }
    & $x64objcopy -O binary $slyzrunElf $slyzrunBin 2>&1
    if (!(Test-Path $slyzrunBin)) {
        Write-Host '  SLYZRUN OBJCOPY FAILED' -ForegroundColor Red
        exit 1
    }
    & $x64objcopy -I binary -O elf64-x86-64 -B i386:x86-64 `
        --rename-section '.data=.rodata,alloc,load,readonly,data,contents' `
        --redefine-sym '_binary_build_slyzrun_bin_start=slyzrun_blob' `
        --redefine-sym '_binary_build_slyzrun_bin_end=slyzrun_blob_end' `
        $slyzrunBin "$bld\slyzrun_blob.o" 2>&1 | Out-Null
    if (!(Test-Path "$bld\slyzrun_blob.o")) {
        Write-Host '  SLYZRUN BLOB EMBED FAILED' -ForegroundColor Red
        exit 1
    }
    Write-Host ("  OK slyzrun.bin ({0} bytes, ring3 interpreter)" -f (Get-Item $slyzrunBin).Length) -ForegroundColor Green
} else {
    Write-Host ("  .. slyzrun.bin up to date ({0} bytes)" -f (Get-Item $slyzrunBin).Length)
}
Step-Phase

# ---- ring3 网络服务（netd，Track 01） ----
# 与 fsd 共用编译参数与链接模型：镜像链接到 USER_BASE，代码模型
# large，只通过 int 0x80 访问网卡帧队列与进程邮箱。
$netdBin = "$bld\netd.bin"
$netdObj = "$bld\netd_blob.o"
$netdLf = @('-m64','-nostdlib','-nostartfiles','-static','-no-pie',
            '-Wl,--build-id=none','-Wl,-z,max-page-size=0x1000',
            '-T','src\services\fsd.ld','-o',"$bld\netd.elf","$bld\netd.o")
$netdNeed = (Need-BuildFile $netdBin @('src\services\netd.c','src\services\fsd.ld')) `
            -or !(Test-Path "$bld\netd.o") -or !(Test-Path $netdObj)
if ($netdNeed) {
    & $x64gcc @fsdCf -c -o "$bld\netd.o" 'src\services\netd.c' 2>&1
    if ($LASTEXITCODE -ne 0) {
        Write-Host '  NETD COMPILE FAILED' -ForegroundColor Red
        exit 1
    }
    & $x64gcc @netdLf 2>&1
    if ($LASTEXITCODE -ne 0 -or !(Test-Path "$bld\netd.elf")) {
        Write-Host '  NETD LINK FAILED' -ForegroundColor Red
        exit 1
    }
    & $x64objcopy -O binary "$bld\netd.elf" $netdBin 2>&1
    if (!(Test-Path $netdBin)) {
        Write-Host '  NETD OBJCOPY FAILED' -ForegroundColor Red
        exit 1
    }
    & $x64objcopy -I binary -O elf64-x86-64 -B i386:x86-64 `
        --rename-section '.data=.rodata,alloc,load,readonly,data,contents' `
        --redefine-sym '_binary_build_netd_bin_start=netd_blob' `
        --redefine-sym '_binary_build_netd_bin_end=netd_blob_end' `
        $netdBin $netdObj 2>&1 | Out-Null
    if (!(Test-Path $netdObj)) {
        Write-Host '  NETD BLOB EMBED FAILED' -ForegroundColor Red
        exit 1
    }
    Write-Host ("  embedded netd.bin ({0} bytes)" -f (Get-Item $netdBin).Length)
} else {
    Write-Host ("  .. netd.bin up to date ({0} bytes)" -f (Get-Item $netdBin).Length)
}
Step-Phase

# ---- ring3 合成服务（cmpd，Track 01） ----
$cmpdBin = "$bld\cmpd.bin"
$cmpdObj = "$bld\cmpd_blob.o"
$cmpdLf = @('-m64','-nostdlib','-nostartfiles','-static','-no-pie',
            '-Wl,--build-id=none','-Wl,-z,max-page-size=0x1000',
            '-T','src\services\fsd.ld','-o',"$bld\cmpd.elf","$bld\cmpd.o")
$cmpdNeed = (Need-BuildFile $cmpdBin @('src\services\cmpd.c','src\services\fsd.ld')) `
            -or !(Test-Path "$bld\cmpd.o") -or !(Test-Path $cmpdObj)
if ($cmpdNeed) {
    & $x64gcc @fsdCf -c -o "$bld\cmpd.o" 'src\services\cmpd.c' 2>&1
    if ($LASTEXITCODE -ne 0) {
        Write-Host '  CMPD COMPILE FAILED' -ForegroundColor Red
        exit 1
    }
    & $x64gcc @cmpdLf 2>&1
    if ($LASTEXITCODE -ne 0 -or !(Test-Path "$bld\cmpd.elf")) {
        Write-Host '  CMPD LINK FAILED' -ForegroundColor Red
        exit 1
    }
    & $x64objcopy -O binary "$bld\cmpd.elf" $cmpdBin 2>&1
    if (!(Test-Path $cmpdBin)) {
        Write-Host '  CMPD OBJCOPY FAILED' -ForegroundColor Red
        exit 1
    }
    & $x64objcopy -I binary -O elf64-x86-64 -B i386:x86-64 `
        --rename-section '.data=.rodata,alloc,load,readonly,data,contents' `
        --redefine-sym '_binary_build_cmpd_bin_start=cmpd_blob' `
        --redefine-sym '_binary_build_cmpd_bin_end=cmpd_blob_end' `
        $cmpdBin $cmpdObj 2>&1 | Out-Null
    if (!(Test-Path $cmpdObj)) {
        Write-Host '  CMPD BLOB EMBED FAILED' -ForegroundColor Red
        exit 1
    }
    Write-Host ("  embedded cmpd.bin ({0} bytes)" -f (Get-Item $cmpdBin).Length)
} else {
    Write-Host ("  .. cmpd.bin up to date ({0} bytes)" -f (Get-Item $cmpdBin).Length)
}
Step-Phase

# ---- Windows PE64 运行时 shim + 示例 exe（EXE 兼容 Phase 1） ----
# peruntime.dll 是用户态 libc/kernel32 的替身，固定加载到 0x400001000000；
# 内核通过导出表把 exe 的导入符号绑定到它。示例 exe 用同一套 ucrt64
# gcc 正常编译（带 CRT），用来验证"Windows 编译的简易程序直接可跑"。
$peShim = "$bld\peruntime.dll"
if (Need-BuildFile $peShim @('src\user\peruntime.c')) {
    $peShimLog = & $gcc '-O2' '-shared' '-nostdlib' '-mno-red-zone' `
        '-fno-builtin' '-fno-stack-protector' '-fno-asynchronous-unwind-tables' '-fno-ident' `
        '-Isrc\include' '-Wl,--image-base,0x400001000000' `
        '-Wl,--export-all-symbols' '-Wl,--entry,pe_shim_start' `
        '-o' $peShim 'src\user\peruntime.c' 2>&1
    if ($LASTEXITCODE -ne 0 -or !(Test-Path $peShim)) {
        Write-Host '  PE RUNTIME BUILD FAILED' -ForegroundColor Red
        $peShimLog | Select-Object -Last 20 | ForEach-Object { Write-Host "    $_" }
        exit 1
    }
    Write-Host ("  OK peruntime.dll ({0} bytes)" -f (Get-Item $peShim).Length)
} else {
    Write-Host ("  .. peruntime.dll up to date ({0} bytes)" -f (Get-Item $peShim).Length)
}
Step-Phase

$peHello = "$bld\pehello.exe"
if (Need-BuildFileNoStamp $peHello @('samples\pe\hello.c')) {
    $peHelloLog = & $gcc '-O2' '-o' $peHello 'samples\pe\hello.c' 2>&1
    if (!(Test-Path $peHello)) {
        Write-Host '  PE SAMPLE BUILD FAILED' -ForegroundColor Red
        $peHelloLog | Select-Object -Last 20 | ForEach-Object { Write-Host "    $_" }
        exit 1
    }
    Write-Host ("  OK pehello.exe ({0} bytes)" -f (Get-Item $peHello).Length)
} else {
    Write-Host ("  .. pehello.exe up to date ({0} bytes)" -f (Get-Item $peHello).Length)
}

$peClock = "$bld\peclock.exe"
if (Need-BuildFileNoStamp $peClock @('samples\pe\clock.c')) {
    $peClockLog = & $gcc '-O2' '-o' $peClock 'samples\pe\clock.c' 2>&1
    if (!(Test-Path $peClock)) {
        Write-Host '  PE CLOCK BUILD FAILED' -ForegroundColor Red
        $peClockLog | Select-Object -Last 20 | ForEach-Object { Write-Host "    $_" }
        exit 1
    }
    Write-Host ("  OK peclock.exe ({0} bytes)" -f (Get-Item $peClock).Length)
} else {
    Write-Host ("  .. peclock.exe up to date ({0} bytes)" -f (Get-Item $peClock).Length)
}

$peCrash = "$bld\pecrash.exe"
if (Need-BuildFileNoStamp $peCrash @('samples\pe\crash.c')) {
    $peCrashLog = & $gcc '-O2' '-o' $peCrash 'samples\pe\crash.c' 2>&1
    if (!(Test-Path $peCrash)) {
        Write-Host '  PE CRASH SAMPLE BUILD FAILED' -ForegroundColor Red
        $peCrashLog | Select-Object -Last 20 | ForEach-Object { Write-Host "    $_" }
        exit 1
    }
    Write-Host ("  OK pecrash.exe ({0} bytes)" -f (Get-Item $peCrash).Length)
} else {
    Write-Host ("  .. pecrash.exe up to date ({0} bytes)" -f (Get-Item $peCrash).Length)
}

$peReg = "$bld\peregtest.exe"
if (Need-BuildFileNoStamp $peReg @('samples\pe\regtest.c')) {
    $peRegLog = & $gcc '-O2' '-o' $peReg 'samples\pe\regtest.c' 2>&1
    if (!(Test-Path $peReg)) {
        Write-Host '  PE REGISTRY SAMPLE BUILD FAILED' -ForegroundColor Red
        $peRegLog | Select-Object -Last 20 | ForEach-Object { Write-Host "    $_" }
        exit 1
    }
    Write-Host ("  OK peregtest.exe ({0} bytes)" -f (Get-Item $peReg).Length)
} else {
    Write-Host ("  .. peregtest.exe up to date ({0} bytes)" -f (Get-Item $peReg).Length)
}

# 图形应用样本：导入 USER32.dll，由桌面窗口宿主托管运行。
# GDI 原语来自 gdi32，注册窗口/消息循环来自 user32，两者都要显式链接。
$peWin = "$bld\pewindow.exe"
if (Need-BuildFileNoStamp $peWin @('samples\pe\window.c')) {
    $peWinLog = & $gcc '-O2' '-o' $peWin 'samples\pe\window.c' '-lgdi32' '-luser32' '-lcomdlg32' 2>&1
    if (!(Test-Path $peWin)) {
        Write-Host '  PE WINDOW SAMPLE BUILD FAILED' -ForegroundColor Red
        $peWinLog | Select-Object -Last 20 | ForEach-Object { Write-Host "    $_" }
        exit 1
    }
    Write-Host ("  OK pewindow.exe ({0} bytes)" -f (Get-Item $peWin).Length)
} else {
    Write-Host ("  .. pewindow.exe up to date ({0} bytes)" -f (Get-Item $peWin).Length)
}

foreach ($pair in @(@('peruntime_pe', 'peruntime.dll'), @('pehello', 'pehello.exe'))) {
    $sym = $pair[0]
    $file = "$bld\$($pair[1])"
    $obj = "$bld\${sym}_blob.o"
    # blob 只依赖它自己的二进制：这里必须用 NoStamp，否则内核公共头
    # 一改，所有 blob 的 .o 都会被重建，进而让内核链接判断永远成立。
    if (!(Need-BuildFileNoStamp $obj @($file))) { continue }
    $symBase = ("build\$($pair[1])" -replace '[^A-Za-z0-9]', '_')
    & $x64objcopy -I binary -O elf64-x86-64 -B i386:x86-64 `
        --rename-section '.data=.rodata,alloc,load,readonly,data,contents' `
        --redefine-sym "_binary_${symBase}_start=${sym}_blob" `
        --redefine-sym "_binary_${symBase}_end=${sym}_blob_end" `
        $file $obj 2>&1 | Out-Null
    if (!(Test-Path $obj)) {
        Write-Host ("  PE BLOB EMBED FAILED ({0})" -f $sym) -ForegroundColor Red
        exit 1
    }
}

# ============================================================
# 增量编译
# ------------------------------------------------------------
# 只有"源文件比 .o 新"或"公共头文件比 .o 新"才重新编译。
# 公共头文件的修改会让所有内核对象失效；build.ps1 自身改动也
# 视为依赖变化（编译参数可能变了）。
# 调试/发布模式共用 build 目录，模式切换时强制全量，避免把
# -DSAYLTER_DEBUG 的对象混进发布镜像。
# ============================================================
$buildMode = if ($Crazy) { 'crazy' } elseif ($Debug) { 'debug' } else { 'release' }
$modeFile = "$bld\.buildmode"
$forceAll = $true
if (Test-Path $modeFile) {
    $oldMode = (Get-Content -LiteralPath $modeFile -Raw -ErrorAction SilentlyContinue)
    if ($oldMode -and $oldMode.Trim() -eq $buildMode) { $forceAll = $false }
}
Set-Content -LiteralPath $modeFile -Value $buildMode -NoNewline

# 交叉工具链标识：从 ucrt64(PE) 切到 x86_64-elf 后旧对象全部不可复用。
# 这里只清掉带独立增量逻辑的目录；内核对象由 $forceAll 强制重编。
$toolchainStamp = 'x86_64-elf-gcc15.2-sysv + i686-elf-gcc15.2'
$tcFile = "$bld\.toolchain"
$tcOld = ''
if (Test-Path $tcFile) {
    $tcOld = (Get-Content -LiteralPath $tcFile -Raw -ErrorAction SilentlyContinue)
    if ($tcOld) { $tcOld = $tcOld.Trim() }
}
if ($tcOld -ne $toolchainStamp) {
    $forceAll = $true
    Remove-Item "$bld\acpica" -Recurse -Force -ErrorAction SilentlyContinue
    Remove-Item "$bld\driver" -Recurse -Force -ErrorAction SilentlyContinue
    Remove-Item "$bld\vizcormin" -Recurse -Force -ErrorAction SilentlyContinue
    Set-Content -LiteralPath $tcFile -Value $toolchainStamp -NoNewline
}

# ---- 两个独立的失效条件 ----
# 1) 公共头指纹：任何 src\include / src\kernel / src\fs 下的头更新，
#    依赖它的对象全部重编。头文件依赖没有被逐文件跟踪，保守全量是
#    唯一正确的做法。
# 2) 编译参数指纹：只有 -O / -mno-sse / -D 这些真的变了才全量。
#
# 以前把 build.ps1 自身的修改时间也算进 $depStamp，于是"改一句注释、
# 加一个 Write-Host、调一下日志文案"都会让几十个 .c 全部重编。这不只是
# 慢：它还会把真正的增量失效淹掉，让人没法从构建输出里看出"到底哪个
# 文件真的需要重编"。
$depStamp = [datetime]::MinValue
foreach ($h in @(Get-ChildItem 'src\include' -File -Filter *.h) +
               @(Get-ChildItem 'src\kernel' -File -Filter *.h) +
               @(Get-ChildItem 'src\fs' -File -Filter *.h)) {
    if ($h.LastWriteTime -gt $depStamp) { $depStamp = $h.LastWriteTime }
}

$flagsFingerprint = ($cf + '|' + $cfVbe + '|' + $cfFast + '|' + $cfVbeFast + '|' +
                     $cfFp + '|' + $cfVbeFastSse + '|' + $cfFastSse + '|' + $cfFastFp)
$flagsFile = "$bld\.cflags"
$flagsOld = ''
if (Test-Path $flagsFile) {
    $flagsOld = (Get-Content -LiteralPath $flagsFile -Raw -ErrorAction SilentlyContinue)
}
if ($null -eq $flagsOld) { $flagsOld = '' }
if ($flagsOld.Trim() -ne $flagsFingerprint.Trim()) {
    if ($flagsOld.Trim() -ne '') {
        # 参数确实变了：旧对象是用别的参数编出来的，不能复用。
        $forceAll = $true
    }
    # 首次没有指纹文件时不强制：build 目录里的对象就是按当前参数编的，
    # 强行全量只会白白多花几分钟。
    Set-Content -LiteralPath $flagsFile -Value $flagsFingerprint -NoNewline
}

function Build-CFile([string]$obj, [string]$src, [string[]]$flags, [string]$label) {
    $force = $false

    if ($script:onlyMode) {
        $key = $label.ToLower()
        if ($script:onlySet.ContainsKey($key)) {
            # 点名文件：强制重编，忽略时间戳。
            $force = $true
        } elseif (Test-Path -LiteralPath $obj) {
            # 未点名：直接复用旧目标文件。
            Step-Phase
            return
        }
        # 未点名但 .o 不存在：继续走编译，否则链接一定失败。
    }

    if (!$force -and !(Need-Compile $obj $src)) {
        Step-Phase
        return
    }

    $out = & $x64gcc @flags -c -o $obj $src 2>&1
    if ($LASTEXITCODE -ne 0) {
        # 进度条占着当前行，报错必须先换行，否则错误信息会被下一帧覆盖。
        if ($global:SaylterPbEnabled) { Write-Host '' }
        Write-Host ("  COMPILE FAILED: {0}" -f $label) -ForegroundColor Red
        $out | Select-Object -Last 20 | ForEach-Object { Write-Host "    $_" }
        exit 1
    }
    Step-Phase
}

# 构建产物（exe / .slyz / .slys）的增量判断与 Need-Compile 一起定义在
# 脚本前部：它们会被前半段的汇编 / 字体嵌入提前调用，定义晚了就会得到
# "术语未被识别"的静默失败。

# ---- 进度条：编译阶段 ----
# 先把所有编译组的清单集中定义，进度条的分母在阶段开始前就是精确值。
# 如果边编边把分母往上加，进度条会反复回退——那不是"真实"，是难看。
$grpBasic = @('keyboard','mouse','font16x32','reboot','acpi','sha256','auth','slyzvm','mem','clock','task','sched','bsod','system_cfg','lang','apic','smp','vm','cpu','process','unicode','ime','ime_pinyin','ime_words','font_cjk','slys','nvme','pe','sysreg','img_src','slyzfs_ro','sfc','boot_state')
$grpFast  = @('tty','editor','ui','html','html_layout','image','inflate','png_dec','jpeg_dec','audio','crypto','x509','tls','net','netcmds','slyzvm3','slyz3_tty','tty_host','slyzui','virtio_gpu','usb_msc','ehci_msc','ahci','blk','slyertype','vfs','debug','install_marker','install_core','install_text','install_region','slyo','ico','icon','shortcut','fwcfg','sgds_core','vmguest','vmrpci','vmdnd','clipboard','vmci')
$grpFp    = @('svg_dec','mp3','js_value','js_lex','js_parse','js_exec','js_builtin','js_builtin2','js_regex','js_dom')
$grpVbe   = @('kernel','shell')
$grpGui   = @('gui_core','gui_dwm','gui_taskbar','gui_dialog','gui_icon','gui','gui_install','srv_present','mica','gui_notify')
$grpNotif = @('notification','applist','sns_client')
# 单独调用 Build-CFile 的条目：faultlab / a11y / vbe / gpu / gui_slyz /
# slyz_ring3 / gui_pe / slyzfs2_bridge / acpica_glue / i2c_tp
$grpExtraCount = 10

Start-Phase '编译内核' 40
Add-PhaseWork ($grpBasic.Count + $grpFast.Count + $grpFp.Count +
               $grpVbe.Count + $grpGui.Count + $grpNotif.Count + $grpExtraCount)

foreach ($f in $grpBasic) {
    Build-CFile "$bld\$f.o" "src\kernel\$f.c" $cfArgs $f
}
foreach ($f in $grpFast) {
    Build-CFile "$bld\$f.o" "src\kernel\$f.c" $cfFastArgs $f
}
# 含浮点的文件：SSE2 允许 XMM 传参/返回值（见 $cfFastFp 注释）
foreach ($f in $grpFp) {
    Build-CFile "$bld\$f.o" "src\kernel\$f.c" $cfFastFpArgs $f
}
Build-CFile "$bld\faultlab.o" "src\kernel\faultlab.c" $cfFpArgs 'faultlab'
Build-CFile "$bld\a11y.o" "src\kernel\a11y.c" $cfFpArgs 'a11y'
foreach ($f in $grpVbe) {
    Build-CFile "$bld\$f.o" "src\kernel\$f.c" $cfVbeArgs $f
}
Build-CFile "$bld\vbe.o" "src\kernel\vbe.c" $cfVbeFastSseArgs 'vbe'
# gpu.c 的基准测试要和 vbe.c 用同一条 SSE2 全屏拷贝，单独启用 SSE2
Build-CFile "$bld\gpu.o" "src\kernel\gpu.c" $cfFastSseArgs 'gpu'
# gui.c 是整套图形会话（启动页/登录/桌面/文件管理器/编辑器），
# 绘制循环在 -O2 下才不至于让打字与窗口拖动明显掉帧。
foreach ($f in $grpGui) {
    Build-CFile "$bld\$f.o" "src\kernel\$f.c" $cfVbeFastArgs $f
}

# 通知子系统与应用注册表：通知落盘是几十 KB 的顺序写，且发送/查询在
# 应用系统调用路径上，与 GUI 一样用 -O2 编译。
foreach ($f in $grpNotif) {
    Build-CFile "$bld\$f.o" "src\kernel\$f.c" $cfVbeFastArgs $f
}

# SLYZ 应用宿主：每帧执行虚拟机指令并绘制窗口内容区，
# 同样放在绘制热路径，使用 -O2 编译。
Build-CFile "$bld\gui_slyz.o" "src\kernel\gui_slyz.c" $cfVbeFastArgs 'gui_slyz'
# SLYZ v3 的 ring3 宿主：应用的窗口绑定、离屏表面、事件队列、
# 时间片推进与系统调用实现。与 gui_slyz 同一热路径。
Build-CFile "$bld\slyz_ring3.o" "src\kernel\slyz_ring3.c" $cfVbeFastArgs 'slyz_ring3'
# PE 图形应用宿主：每帧推进 ring3 进程并把 GDI 指令落到窗口内容区，
# 与 gui_slyz 同一条绘制热路径，使用 -O2 编译。
Build-CFile "$bld\gui_pe.o" "src\kernel\gui_pe.c" $cfVbeFastArgs 'gui_pe'
Build-CFile "$bld\slyzfs2_bridge.o" "src\fs\slyzfs2_bridge.c" $cfArgs 'slyzfs2_bridge'



# ============================================================
# ACPICA（AML 解释器）
# ------------------------------------------------------------
# -D__SAYLTEROS__ 让 platform/acenv.h 选中 acsaylter.h（项目自有平台头）
# 编译用 -O2：解释器是热路径，且 -O2 往往比 -O0 的产物更小
# ============================================================
$acpicaInc = 'third_party\acpica\source\include'
$acpicaSrcDir = 'third_party\acpica\source\components'
$acpicaCf = $cf + ' -D__SAYLTEROS__ -I' + $acpicaInc + ' -O2'
$acpicaArgs = $acpicaCf.Split(' ')

if (!(Test-Path "$bld\acpica")) { New-Item -ItemType Directory -Path "$bld\acpica" | Out-Null }

if (Need-Compile "$bld\acpica_osl.o" "src\kernel\acpica_osl.c") {
    & $x64gcc $acpicaArgs -c -o "$bld\acpica_osl.o" "src\kernel\acpica_osl.c" 2>&1
}
Build-CFile "$bld\acpica_glue.o" "src\kernel\acpica_glue.c" $acpicaArgs 'acpica_glue'
# I2C HID 触控板驱动需要 ACPICA 头（_CRS/_DSM 解析）
Build-CFile "$bld\i2c_tp.o" "src\kernel\i2c_tp.c" $acpicaArgs 'i2c_tp'
if (!(Test-Path "$bld\acpica_osl.o") -or !(Test-Path "$bld\acpica_glue.o") -or
    !(Test-Path "$bld\i2c_tp.o")) {
    Write-Host '  ACPICA GLUE COMPILE FAILED' -ForegroundColor Red
    exit 1
}

$acpicaBase = (Resolve-Path $acpicaSrcDir).Path
$acpicaObjs = @()
$acpicaFailed = 0
$acpicaRebuilt = 0
# rsdump.c 引用 rsdumpinfo.c 里的调试用描述表，而后者整体包在
# ACPI_DEBUG_OUTPUT/DISASSEMBLER/DEBUGGER 条件里；未开调试时无法编译。
# 它只服务 debugger 的资源转储，解释器不需要。
$acpicaSkip = @('rsdump.c')
foreach ($src in (Get-ChildItem $acpicaSrcDir -Recurse -Filter *.c)) {
    if ($acpicaSkip -contains $src.Name) { continue }
    $rel = $src.FullName.Substring($acpicaBase.Length + 1)
    $objName = ($rel -replace '[\\/]', '_' -replace '\.c$', '.o')
    $obj = "$bld\acpica\$objName"
    # 增量编译：.o 比源文件新就跳过（改 ACPICA 头文件时请删掉 build\acpica）
    if ((Test-Path $obj) -and ((Get-Item $obj).LastWriteTime -gt $src.LastWriteTime)) {
        $acpicaObjs += $obj
        continue
    }
    $out = & $x64gcc $acpicaArgs -c -o $obj $src.FullName 2>&1
    if (!(Test-Path $obj)) {
        Write-Host "  ACPICA COMPILE FAILED: $rel" -ForegroundColor Red
        $out | Select-Object -Last 15 | ForEach-Object { Write-Host "    $_" }
        $acpicaFailed = 1
        break
    }
    $acpicaObjs += $obj
    $acpicaRebuilt++
}
if ($acpicaFailed) {
    exit 1
}
# 明确区分"对象总数"与"本次真正重编了几个"：只看到 163 会让人以为
# ACPICA 每轮都在全量编译，实际上增量判断命中时一个都不会编。
Write-Host ("  ACPICA: {0} objects, {1} rebuilt" -f $acpicaObjs.Count, $acpicaRebuilt)

foreach ($o in @('entry64','tty','keyboard','mouse','vbe','shell','font16x32','kernel','reboot','editor','ui','html','image','audio','crypto','x509','tls','slys','acpi','sha256','auth','slyzvm','slyzvm3','slyzui','mem','clock','task','sched','bsod','net','netcmds','system_cfg','lang','apic','smp','vm','cpu','process','usermode','gui','gui_slyz','unicode','ime','ime_pinyin','ime_words','font_cjk','faultlab','slyzfs2_bridge','gpu','virtio_gpu','usb_msc','ehci_msc','ahci','nvme','blk','slyertype','debug','install_marker','install_core','install_text','install_region','gui_install','srv_present','sgds_core','boot_state','notification','applist','gui_notify','sns_client')) {
    if (!(Test-Path "$bld\$o.o")) {
        Write-Host "  COMPILE FAILED: build\$o.o was not produced" -ForegroundColor Red
        exit 1
    }
}

Write-Host '===== link ====='
Start-Phase '链接内核' 15
# 真正的 x86_64-elf 链接：ELF 符号值就是 linker.ld 的 VMA
# （_start = 0x100000），不再需要 PE 的 --image-base=0 补丁。
$elfLinkArgs = @('-m64', '-nostdlib', '-nostartfiles', '-static', '-no-pie',
                 '-Wl,--build-id=none', '-Wl,-z,max-page-size=0x1000')

# ---- 是否需要重新链接 ----
# 输入 = build 下所有 .o（内核对象、ACPICA、字体嵌入、blob）+ linker.ld。
# 只要没有任何一个比 kernel.elf 新，就复用现有 ELF：链接一个 2.4MB 的
# 内核要好几秒，而后面真正耗时的镜像生成本来就会按 kernel.bin 的时间戳
# 决定要不要重做。nm 自检、objcopy、扇区计算仍然照常执行——它们只读文件。
$kernelElf = "$bld\kernel.elf"
$linkNeed = $true
if (Test-Path -LiteralPath $kernelElf) {
    $elfTime = (Get-Item -LiteralPath $kernelElf).LastWriteTime
    $linkNeed = $false
    if ((Get-Item 'linker.ld').LastWriteTime -gt $elfTime) {
        $linkNeed = $true
    }
    if (!$linkNeed) {
        # 只比较真正参与内核链接的对象：build 顶层的 .o 与 ACPICA 目录。
        # 不能递归整个 build：musl / 驱动 / vizcormin 的对象每次都会单独
        # 重编，把它们算进来会让"内核没变"也每次都重新链接。
        $linkCandidates = @(Get-ChildItem -LiteralPath $bld -File -Filter *.o)
        $acpicaObjDir = Join-Path $bld 'acpica'
        if (Test-Path -LiteralPath $acpicaObjDir) {
            $linkCandidates += @(Get-ChildItem -LiteralPath $acpicaObjDir -File -Filter *.o)
        }
        $newerObj = @($linkCandidates |
                      Where-Object { $_.LastWriteTime -gt $elfTime } |
                      Select-Object -First 1)
        if ($newerObj.Count -gt 0) { $linkNeed = $true }
    }
}

if ($linkNeed) {
& $x64gcc @elfLinkArgs -o "$bld\kernel.elf" `
    "$bld\entry64.o" "$bld\tty.o" "$bld\keyboard.o" "$bld\mouse.o" `
    "$bld\vbe.o" "$bld\shell.o" "$bld\font16x32.o" "$bld\kernel.o" "$bld\reboot.o" "$bld\editor.o" "$bld\ui.o" "$bld\mica.o" "$bld\html.o" "$bld\html_layout.o" "$bld\image.o" "$bld\inflate.o" "$bld\png_dec.o" "$bld\jpeg_dec.o" "$bld\svg_dec.o" "$bld\audio.o" "$bld\crypto.o" "$bld\x509.o" "$bld\tls.o" "$bld\slys.o" "$bld\slyz3_tty.o" "$bld\tty_host.o" "$bld\gui_core.o" "$bld\gui_dwm.o" "$bld\gui_taskbar.o" "$bld\gui_dialog.o" "$bld\gui_icon.o" "$bld\gui.o" "$bld\gui_slyz.o" "$bld\gui_notify.o" "$bld\notification.o" "$bld\applist.o" "$bld\sns_client.o" "$bld\slyo.o" "$bld\ico.o" "$bld\icon.o" "$bld\shortcut.o" "$bld\fwcfg.o" "$bld\acpi.o" `
    "$bld\apic.o" "$bld\smp.o" "$bld\ap_tramp.o" `
    "$bld\sha256.o" "$bld\auth.o" "$bld\slyzvm.o" "$bld\slyzvm3.o" "$bld\slyzui.o" "$bld\mem.o" "$bld\clock.o" "$bld\task.o" "$bld\sched.o" "$bld\bsod.o" "$bld\vm.o" "$bld\cpu.o" "$bld\process.o" "$bld\sysreg.o" "$bld\usermode.o" "$bld\userdemo_blob.o" "$bld\schedspin_blob.o" "$bld\schedtalk_blob.o" "$bld\fdtest_blob.o" "$bld\fsd_blob.o" "$bld\netd_blob.o" "$bld\cmpd_blob.o" "$bld\srv_present.o" "$bld\pe.o" "$bld\gui_pe.o" "$bld\peruntime_pe_blob.o" "$bld\pehello_blob.o" "$bld\faultlab.o" "$bld\a11y.o" "$bld\slyz_ring3.o" "$bld\slyzrun_blob.o" `
    "$bld\unicode.o" "$bld\ime.o" "$bld\ime_pinyin.o" "$bld\ime_words.o" "$bld\font_cjk.o" "$bld\slyertype.o" "$bld\vfs.o" "$bld\debug.o" `    "$bld\net.o" "$bld\netcmds.o" "$bld\system_cfg.o" "$bld\lang.o" `
    "$bld\slyzfs2_bridge.o" `
    "$bld\js_value.o" "$bld\js_lex.o" "$bld\js_parse.o" "$bld\js_exec.o" "$bld\js_builtin.o" "$bld\js_builtin2.o" "$bld\js_regex.o" "$bld\js_dom.o" `
    "$bld\acpica_osl.o" "$bld\acpica_glue.o" "$bld\i2c_tp.o" $acpicaObjs "$bld\gpu.o" "$bld\virtio_gpu.o" "$bld\sgds_core.o" "$bld\vmguest.o" "$bld\vmrpci.o" "$bld\vmdnd.o" "$bld\clipboard.o" "$bld\vmci.o" "$bld\usb_msc.o" "$bld\ehci_msc.o" "$bld\ahci.o" "$bld\nvme.o" "$bld\blk.o" "$bld\install_marker.o" "$bld\install_core.o" "$bld\install_text.o" "$bld\install_region.o" "$bld\gui_install.o" "$bld\img_src.o" "$bld\slyzfs_ro.o" "$bld\sfc.o" "$bld\boot_state.o" $fontEmbedObj `
    -T linker.ld 2>&1 | ForEach-Object { Write-Host $_ }
} else {
    Write-Host '  .. kernel.elf up to date (no object newer than it)'
}
if (!(Test-Path "$bld\kernel.elf")) {
    Write-Host '  LINK FAILED: build\kernel.elf was not produced' -ForegroundColor Red
    exit 1
}

# ---- 入口地址自检：内核必须落在 0x10000 ----
$nmOut = & $x64nm "$bld\kernel.elf"
$entryLine = @($nmOut | Where-Object { $_ -match '^[0-9A-Fa-f]+\s+T\s+_start\s*$' })
if ($entryLine.Count -eq 0) {
    Write-Host '  ENTRY CHECK FAILED: symbol _start not found' -ForegroundColor Red
    exit 1
}
$entryAddr = [Convert]::ToUInt64((($entryLine[0] -split '\s+') | Where-Object { $_ -ne '' })[0], 16)
if ($entryAddr -ne $KERNEL_BASE) {
    Write-Host ("  ENTRY CHECK FAILED: _start=0x{0:X} != 0x{1:X}" -f $entryAddr, $KERNEL_BASE) -ForegroundColor Red
    exit 1
}

# objcopy 也做增量：它每次重写都会刷新 kernel.bin 的时间戳，而镜像、
# 安装盘、ISO 三个 500MB 级产物全部靠这个时间戳判断要不要重做。
if ((Need-BuildFileNoStamp "$bld\kernel.bin" @("$bld\kernel.elf"))) {
    & $x64objcopy -O binary "$bld\kernel.elf" "$bld\kernel.bin" 2>&1
}
if (!(Test-Path "$bld\kernel.bin")) {
    Write-Host '  OBJCOPY FAILED: build\kernel.bin was not produced' -ForegroundColor Red
    exit 1
}
$kernelBytes = (Get-Item "$bld\kernel.bin").Length
Write-Host "  kernel.bin = $kernelBytes B"

# ---- 计算引导需要加载的扇区数（kernel.bin 覆盖 .text/.rodata/.data/.reloc） ----
$kernelSectors = [int][math]::Ceiling($kernelBytes / 512)
$loadEnd = $KERNEL_BASE + $kernelSectors * 512
if ($loadEnd -ge $LOAD_END_MAX) {
    Write-Host ("  LOAD RANGE OVERFLOW: end=0x{0:X} >= 0x{1:X}" -f $loadEnd, $LOAD_END_MAX) -ForegroundColor Red
    exit 1
}

# ---- 文件系统起点必须在内核装载上界之后 ----
# mkfs 会在镜像的 SlyzFS 起始 LBA 写入超级块；如果内核载荷延伸到
# 该 LBA，超级块会覆盖内核尾部的 .rodata/.data（历史上表现为启动
# #GP，logo 指针变成像素字节）。这里同时校验 slysfs.h 的
# SLYSPT_LBA_PRIMARY 与安装器的 FS_HEAD_LBA 是否一致，三者任一
# 漂移都会让构建直接失败。
#
# 为什么读 slysfs.h 而不是别的头：SLYSPT_LBA_PRIMARY 就是分区表
# 主副本、也就是文件系统区域的起始 LBA，内核与模块（slyzfs2_bridge.c、
# sfc.c）运行时用的都是它。校验必须盯住运行时真正使用的那个常量，
# 否则"校验通过、运行错位"依然会发生。
$fsConstLine = Select-String -Path 'src\include\slysfs.h' -Pattern 'SLYSPT_LBA_PRIMARY\s+(\d+)u?'
$instFsLine = Select-String -Path 'src\boot\installer.asm' -Pattern 'FS_HEAD_LBA\s+equ\s+(\d+)'
if (!$fsConstLine -or !$instFsLine) {
    Write-Host '  FS OFFSET CHECK FAILED: cannot read SLYSPT_LBA_PRIMARY / FS_HEAD_LBA' -ForegroundColor Red
    exit 1
}
$fsLba = [int]$fsConstLine.Matches[0].Groups[1].Value
$instFsLba = [int]$instFsLine.Matches[0].Groups[1].Value
if ($fsLba -ne $instFsLba) {
    Write-Host ("  FS OFFSET CHECK FAILED: slyzfs.h={0} installer.asm={1}" -f $fsLba, $instFsLba) -ForegroundColor Red
    exit 1
}
if ($loadEnd -gt ($fsLba * 512)) {
    Write-Host ("  FS OVERLAP: kernel loadEnd=0x{0:X} > FS start LBA{1} (0x{2:X})" -f $loadEnd, $fsLba, ($fsLba * 512)) -ForegroundColor Red
    Write-Host '  Move SLYSPT_LBA_PRIMARY (slysfs.h + installer.asm) above the kernel payload.' -ForegroundColor Red
    exit 1
}

# ---- 调试裸日志预留区：LBA 7280..7423 ----
# pm.asm 的 VBE 阶段槽 0..15 在 LBA7280 起，C 层 dbg 裸写日志在 LBA7296 起，
# crazy 采样区在 LBA7424 起、到 8160 结束。三处必须同步，否则会互相覆盖。
# 起点从 7248 后移到 7280：快捷方式模块曾把内核顶到 2,665,408B。
# 外置 CJK 点阵字库后内核回落到 2,146,912B（loadEnd 0x30C400 = LBA4003），
# 余量已重新变宽裕；再往后若继续增长，仍按这里的三处同步规则处理。
$DBG_RAW_LBA = 7280
$DBG_RAW_SECTORS = 144
$DBG_RAW_SECTORS = 256
if ($loadEnd -gt ($DBG_RAW_LBA * 512)) {
    Write-Host ("  RAW LOG OVERLAP: kernel loadEnd=0x{0:X} > raw log LBA{1}" -f $loadEnd, $DBG_RAW_LBA) -ForegroundColor Red
    exit 1
}
if (($DBG_RAW_LBA + $DBG_RAW_SECTORS) -gt $fsLba) {
    Write-Host ("  RAW LOG OVERLAP: raw log end LBA{0} > FS start LBA{1}" -f ($DBG_RAW_LBA + $DBG_RAW_SECTORS), $fsLba) -ForegroundColor Red
    exit 1
}
$SECTOR_FS = $fsLba

# ---- 校验 BSS 上界 ----
$bssLine = @($nmOut | Where-Object { $_ -match '\s_bss_end\s*$' })
if ($bssLine.Count -eq 0) {
    Write-Host '  BSS CHECK FAILED: _bss_end not found' -ForegroundColor Red
    exit 1
}
$bssEnd = [Convert]::ToUInt64((($bssLine[0] -split '\s+') | Where-Object { $_ -ne '' })[0], 16)
if ($bssEnd -ge $BSS_END_MAX) {
    Write-Host ("  BSS OVERFLOW: _bss_end=0x{0:X} >= 0x{1:X}" -f $bssEnd, $BSS_END_MAX) -ForegroundColor Red
    exit 1
}

$sizeLine = (& $x64size "$bld\kernel.elf" | Select-Object -Last 1)
Write-Host ("  size: {0}" -f $sizeLine.Trim())
Write-Host ("  kernel sectors={0}  loadEnd=0x{1:X}  bssEnd=0x{2:X}" -f $kernelSectors, $loadEnd, $bssEnd)

# ---- 用实际扇区数汇编 pm.bin（32 位阶段按 INT 13h 搬运内核到 0x100000） ----
# pm.bin 的输入是"源码 + KERNEL_SECTORS + 调试开关"。参数没变、源码没变
# 就不必重汇编：它每轮更新会让系统盘、安装盘、ISO 这一串 500MB 级产物
# 全部判定为过期，代价远大于 nasm 本身。
$pmParamText = "sectors=$kernelSectors debug=$($Debug -as [int])"
$pmParamFile = "$bld\.pmparam"
$pmParamSame = $false
if (Test-Path -LiteralPath $pmParamFile) {
    $pmParamOld = Get-Content -LiteralPath $pmParamFile -Raw
    if ($null -ne $pmParamOld) { $pmParamSame = ($pmParamOld.Trim() -eq $pmParamText) }
}
$pmAsmArgs = @("-DKERNEL_SECTORS=$kernelSectors")
if ($Debug) {
    $pmAsmArgs += '-DSAYLTER_DEBUG_BOOT=1'
}
if (!$pmParamSame -or (Need-BuildFileNoStamp "$bld\pm.bin" @('src\boot\pm.asm'))) {
    & $nasm -f bin @pmAsmArgs -o "$bld\pm.bin" "src\boot\pm.asm" 2>&1
}
Set-Content -LiteralPath $pmParamFile -Value $pmParamText -NoNewline
if (!(Test-Path "$bld\pm.bin")) {
    Write-Host '  PM BUILD FAILED' -ForegroundColor Red
    exit 1
}
$pmSize = (Get-Item "$bld\pm.bin").Length
# pm.bin 在盘上占 LBA5..16（12 扇区 = 6144 字节），LBA17 是启动失败计数块（T1）。
# 超过 6144 字节就会覆盖状态块本身——引导器每次启动都会往自己的代码上
# 写失败计数，症状是"第二次启动直接崩"，极难定位。
# 内存侧还有更紧的一条 $PM_MAX_BYTES（0x1600 = 5632B）挡着 VBE 查询缓冲区，
# 两条断言都必须过：磁盘约束管"别踩状态块"，内存约束管"别踩 VBE 缓冲"。
$PM_DISK_MAX = 12 * 512
if ($pmSize -gt $PM_DISK_MAX) {
    Write-Host ("  PM OVERLAPS BOOT STATE BLOCK: {0}B > {1}B (LBA17 holds the boot counter)" -f $pmSize, $PM_DISK_MAX) -ForegroundColor Red
    Write-Host '  Shrink src\boot\pm.asm or move the state block deliberately; do not raise this limit silently.' -ForegroundColor Red
    exit 1
}
if ($pmSize -gt $PM_MAX_BYTES) {
    Write-Host ("  PM TOO LARGE: {0}B > {1}B (would overwrite VBE buffers at 0x9C00)" -f $pmSize, $PM_MAX_BYTES) -ForegroundColor Red
    exit 1
}
# 注意：自 2026-12 起 pm.asm 的阶段证据改为"无条件写原始快照"，
# 不再有 SAYLTER_DEBUG_BOOT 分支，普通构建与调试构建的 pm.bin 大小一致。
# 因此这里不再校验"调试构建是否够大"，那种区别已经不存在了。
Write-Host ("  pm.bin = {0}B" -f $pmSize)

# ---- 生成 boot sector（只加载 LBA1..18：stage2 + pm） ----
# boot.bin 是系统盘的第一个输入。它每轮重汇编会让镜像、安装盘、ISO
# 依次判定过期——512 字节的产物拖着 1.5GB 的连锁重写，纯亏。
if (Need-BuildFileNoStamp "$bld\boot.bin" @('src\boot\boot.asm')) {
    & $nasm -f bin -o "$bld\boot.bin" "src\boot\boot.asm" 2>&1
}
if (!(Test-Path "$bld\boot.bin")) {
    Write-Host '  BOOT BUILD FAILED' -ForegroundColor Red
    exit 1
}
$bootSize = (Get-Item "$bld\boot.bin").Length
if ($bootSize -ne 512) {
    Write-Host ("  BOOT SECTOR SIZE: {0}B (expected 512B)" -f $bootSize) -ForegroundColor Red
    exit 1
}

Write-Host '===== slyz ====='
Start-Phase '工具链' 10

# ---------- SLYZ v2 工具链 ----------
# 编译器、宿主运行时与内核解释器共用 src/kernel/slyzvm.c 的指令实现，
# 因此这里编译出的 slyzc.exe 与裸机执行结果一致。
$slyzSources = @(
    'tools\slyzc\slyzc_main.c',
    'tools\slyzc\slyzc_lex.c',
    'tools\slyzc\slyzc_parse.c',
    'tools\slyzc\slyzc_gen.c',
    'tools\slyzc\slyzc_util.c',
    'tools\slyzc\slyzc_serve.c',
    'tools\slyzc\slyzrt_host.c',
    'src\kernel\slyzvm.c'
)
if (Need-BuildFile "$bld\slyzc.exe" $slyzSources) {
    & $gcc -std=c11 -O2 -Wall -Wextra -DSLYZ_HOST '-Isrc\include' '-Isrc\kernel' `
        -o "$bld\slyzc.exe" @slyzSources
    if ($LASTEXITCODE -ne 0) {
        Write-Host '  SLYZC BUILD FAILED' -ForegroundColor Red
        exit 1
    }
    Write-Host ("  OK slyzc.exe ({0} bytes)" -f (Get-Item "$bld\slyzc.exe").Length) -ForegroundColor Green
}

# ---------- SLYZ v3 编译器（寄存器字节码 + screen/CSS） ----------
if (Need-BuildFile "$bld\slyz3c.exe" @('tools\slyz3c\slyz3c.c', 'tools\slyz3c\slyz3_lsp.c', 'tools\slyz3c\slyz3_lsp.h')) {
    & $gcc -std=c11 -O2 -Wall -Wextra -DSLYZ_HOST '-Isrc\include' '-Isrc\kernel' `
        -o "$bld\slyz3c.exe" 'tools\slyz3c\slyz3c.c' 'tools\slyz3c\slyz3_lsp.c'
    if ($LASTEXITCODE -ne 0) {
        Write-Host '  SLYZ3C BUILD FAILED' -ForegroundColor Red
        exit 1
    }
    Write-Host ("  OK slyz3c.exe ({0} bytes)" -f (Get-Item "$bld\slyz3c.exe").Length) -ForegroundColor Green
}

# ---------- 宿主工具 slyzhost.exe（VS Code 扩展 SlyzCormin 的后端） ----------
# 这个程序只做两件事：
#   1. fs  子命令：把 slyzfs2.slys 加载进自己的地址空间，用 SlysFsApi 驱动它
#      读写 SlyzFS v2 卷。文件系统逻辑一行都不在这里，模块与裸机内核同源。
#   2. run 子命令：用 src/kernel/slyzvm3.c 解释执行 .slyz 镜像，输出走终端。
#
# 之所以分 C / C++ 两趟编译：slyzvm3.c、slyzvm.c 与 run_cmd.c 是 C，
# 宿主外壳是 C++。g++ 会把 .c 当 C++ 处理，所以 C 侧必须先单独编成 .o 再链接。
$hostSources = @(
    'tools\slyzhost\slyzhost.h',
    'tools\slyzhost\slys_module.h',
    'tools\slyzhost\main.cpp',
    'tools\slyzhost\json_util.cpp',
    'tools\slyzhost\disk_backend.cpp',
    'tools\slyzhost\file_util.cpp',
    'tools\slyzhost\fs_cmd.cpp',
    'tools\slyzhost\slys_module.cpp',
    'tools\slyzhost\run_cmd.c',
    'src\kernel\slyzvm3.c',
    'src\kernel\slyzvm.c',
    'src\kernel\slyzvm.h',
    'src\include\slyz3.h',
    'src\include\slyz.h',
    'src\include\slysfs.h',
    'src\include\saylter_version.h'
)
if (Need-BuildFile "$bld\slyzhost.exe" $hostSources) {
    $hostObjDir = "$bld\hostobj"
    New-Item -ItemType Directory -Force -Path $hostObjDir | Out-Null
    $hostInc = @('-Isrc\include', '-Isrc\kernel', '-Isrc\fs')

    $hostCUnits = @(
        @{ Out = 'slyzvm3.o'; Src = 'src\kernel\slyzvm3.c' },
        @{ Out = 'slyzvm.o';  Src = 'src\kernel\slyzvm.c' },
        @{ Out = 'run_cmd.o'; Src = 'tools\slyzhost\run_cmd.c' }
    )
    foreach ($unit in $hostCUnits) {
        $carry = @('-std=c11', '-O2', '-Wall', '-Wextra', '-DSLYZ_HOST')
        $carry += $hostInc
        & $gcc @carry -c -o "$hostObjDir\$($unit.Out)" $unit.Src
        if ($LASTEXITCODE -ne 0) {
            Write-Host ("  SLYZHOST C BUILD FAILED: {0}" -f $unit.Src) -ForegroundColor Red
            exit 1
        }
    }

    $hostCppUnits = @('main', 'json_util', 'disk_backend', 'file_util', 'fs_cmd', 'slys_module')
    foreach ($unit in $hostCppUnits) {
        $carry = @('-std=c++17', '-O2', '-Wall', '-Wextra')
        $carry += $hostInc
        & $gpp @carry -c -o "$hostObjDir\$unit.o" "tools\slyzhost\$unit.cpp"
        if ($LASTEXITCODE -ne 0) {
            Write-Host ("  SLYZHOST C++ BUILD FAILED: {0}.cpp" -f $unit) -ForegroundColor Red
            exit 1
        }
    }

    & $gpp -O2 -o "$bld\slyzhost.exe" `
        "$hostObjDir\main.o" "$hostObjDir\json_util.o" "$hostObjDir\disk_backend.o" `
        "$hostObjDir\file_util.o" "$hostObjDir\fs_cmd.o" "$hostObjDir\slys_module.o" `
        "$hostObjDir\slyzvm3.o" "$hostObjDir\slyzvm.o" "$hostObjDir\run_cmd.o"
    if ($LASTEXITCODE -ne 0) {
        Write-Host '  SLYZHOST LINK FAILED' -ForegroundColor Red
        exit 1
    }
    Write-Host ("  OK slyzhost.exe ({0} bytes)" -f (Get-Item "$bld\slyzhost.exe").Length) -ForegroundColor Green
}

# ---------- 应用图标（SLYO 容器） ----------
# 内置应用的图标不再由 GUI 代码临时画：源是 assets\icons\*.svg，构建期
# 打包成 .slyo 并写进系统盘 system\icons。GUI 侧查找顺序是
# 「内嵌 ICON 段 → 同名 .slyo/.png → system\icons → 内置矢量回退」。
#
# 打包优先用仓库内的 slyo2svg（node）；没有 node 的构建机回退到仓库里
# 已生成的 .slyo，保证镜像仍能产出。两条路都不通才报错。
$iconsSrcDir = 'assets\icons'
$iconsOutDir = "$bld\icons"
New-Item -ItemType Directory -Force -Path $iconsOutDir | Out-Null
$iconSvgs = @(Get-ChildItem $iconsSrcDir -Filter *.svg -ErrorAction SilentlyContinue)
if ($iconSvgs.Count -eq 0) {
    Write-Host '  ICON SOURCE MISSING: assets\icons\*.svg' -ForegroundColor Red
    exit 1
}
$slyo2svgCli = 'tools\slyo2svg\dist\cjs\src\cli.js'
$nodeCmd = Get-Command node -ErrorAction SilentlyContinue
foreach ($iconSvg in $iconSvgs) {
    $iconSlug = [IO.Path]::GetFileNameWithoutExtension($iconSvg.Name)
    $slyoPath = Join-Path $iconsSrcDir "$iconSlug.slyo"
    $needsPack = $true
    if (Test-Path $slyoPath) {
        $needsPack = (Get-Item $iconSvg.FullName).LastWriteTime -gt (Get-Item $slyoPath).LastWriteTime
    }
    if ($needsPack) {
        if ($nodeCmd -and (Test-Path $slyo2svgCli)) {
            & node $slyo2svgCli pack $iconSvg.FullName --sizes '16,20,24,32,48,64,128,256' --name $iconSlug --primary 32 -o $slyoPath | Out-Null
            if ($LASTEXITCODE -ne 0) {
                Write-Host ("  ICON PACK FAILED: {0}" -f $iconSlug) -ForegroundColor Red
                exit 1
            }
        } elseif (!(Test-Path $slyoPath)) {
            Write-Host ("  ICON MISSING (no node): {0}.slyo" -f $iconSlug) -ForegroundColor Red
            exit 1
        }
    }
    Copy-Item -Force $slyoPath (Join-Path $iconsOutDir "$iconSlug.slyo")
}
Write-Host ("  OK icons ({0})" -f $iconSvgs.Count) -ForegroundColor Green

# ---------- 编译示例程序 ----------
# 源码 .slyzcode -> 产物 .slyz（SLYZBIN v2 字节码），产物放入系统盘
# 的 system\apps，启动后可以直接 run。
#
# 注意：预装应用已全部迁移到 v3，并且 v3 与 v2 共用同一个输出文件名。
# 如果这里继续编译 settings/calc/files/...，v2 产物会先写入、时间戳变新，
# 紧接着 v3 的增量判定会误以为"产物已是最新"而跳过，最终镜像里装回
# 旧版 v2 应用。因此 v2 只保留没有 v3 版本的 sylfault_tty。
New-Item -ItemType Directory -Force -Path "$bld\apps" | Out-Null
foreach ($app in @('sylfault_tty')) {
    $srcApp = "samples\$app.slyzcode"
    $dstApp = "$bld\apps\$app.slyz"
    if (!(Need-BuildFile $dstApp @($srcApp, "$bld\slyzc.exe"))) { continue }
    & "$bld\slyzc.exe" compile $srcApp -o $dstApp
    if ($LASTEXITCODE -ne 0) {
        Write-Host ("  SLYZC FAILED: {0}" -f $app) -ForegroundColor Red
        exit 1
    }
}

# 预装应用全部迁移到 Slyz v3：输出仍用原来的 .slyz 名字，
# 桌面按同一路径启动，不区分 v2/v3。
$v3apps = @(
    @('hello3','hello'),
    @('textstats3','textstats'),
    @('guiwin3','gui-window'),
    @('calc3','calc'),
    @('settings3','settings'),
    @('taskmgr3','taskmgr'),
    @('files3','files'),
    @('media3','media'),
    @('slyzver3','slyzver'),
    @('ttytest3','ttytest'),
    @('slyztty3','slyztty'),
    @('notify3','notifytest'),
    @('notifytty3','notifytty')
)
foreach ($pair in $v3apps) {
    $srcApp = "samples\$($pair[0]).slyz3"
    $dstApp = "$bld\apps\$($pair[1]).slyz"
    if (!(Need-BuildFile $dstApp @($srcApp, "$bld\slyz3c.exe"))) { continue }
    & "$bld\slyz3c.exe" compile $srcApp -o $dstApp
    if ($LASTEXITCODE -ne 0) {
        Write-Host ("  SLYZ3C FAILED: {0}" -f $pair[0]) -ForegroundColor Red
        exit 1
    }
}

# SylFault 图形版使用 v3：寄存器字节码 + screen/CSS 声明式界面。
# 同时把图标编译进 ICON 段，验证"内嵌图标优先于 system\icons"这条链路。
if (Need-BuildFile "$bld\apps\sylfault.slyz" @('samples\sylfault3.slyz3', "$bld\slyz3c.exe", 'assets\icons\sylfault.slyo')) {
    & "$bld\slyz3c.exe" compile "samples\sylfault3.slyz3" -o "$bld\apps\sylfault.slyz" --icon 'assets\icons\sylfault.slyo'
    if ($LASTEXITCODE -ne 0) {
        Write-Host '  SLYZ3C FAILED: sylfault3' -ForegroundColor Red
        exit 1
    }
}
if (Need-BuildFile "$bld\apps\slyzfs.slyz" @('samples\slyzfs3.slyz3', "$bld\slyz3c.exe")) {
    & "$bld\slyz3c.exe" compile "samples\slyzfs3.slyz3" -o "$bld\apps\slyzfs.slyz"
    if ($LASTEXITCODE -ne 0) {
        Write-Host '  SLYZ3C FAILED: slyzfs3' -ForegroundColor Red
        exit 1
    }
}

# ---------- 预置资源（壁纸 / 头像） ----------
# 系统盘里的图片必须真实存在，设置应用才能列出并切换。
# mkasset 在构建期生成 24 位 BMP，和代码一起版本化，避免仓库里
# 提交大体积二进制素材。
# mkasset 在构建期生成 24 位 BMP，和代码一起版本化，避免仓库里
# 提交大体积二进制素材。输出根目录必须先存在：mkasset 只创建
# wallpapers/avatars 子目录，不会创建 build\assets 本身。
if (!(Test-Path "$bld\assets")) { New-Item -ItemType Directory -Path "$bld\assets" | Out-Null }
if (Need-BuildFile "$bld\mkasset.exe" @('tools\mkasset\mkasset.cpp')) {
    & $gpp -std=c++17 -O2 -o "$bld\mkasset.exe" 'tools\mkasset\mkasset.cpp'
    if ($LASTEXITCODE -ne 0) {
        Write-Host '  MKASSET BUILD FAILED' -ForegroundColor Red
        exit 1
    }
}
# 素材是确定性生成：工具没变且文件齐全时不必重复写 8 张 BMP。
$assetList = @(
    "$bld\assets\wallpapers\aurora.bmp", "$bld\assets\wallpapers\dusk.bmp",
    "$bld\assets\wallpapers\forest.bmp", "$bld\assets\wallpapers\midnight.bmp",
    "$bld\assets\avatars\aurora.bmp", "$bld\assets\avatars\ember.bmp",
    "$bld\assets\avatars\leaf.bmp", "$bld\assets\avatars\slate.bmp"
)
$needAssets = $forceAll
foreach ($a in $assetList) {
    if (!(Test-Path -LiteralPath $a)) { $needAssets = $true; break }
    if ((Get-Item -LiteralPath $a).LastWriteTime -lt (Get-Item "$bld\mkasset.exe").LastWriteTime) {
        $needAssets = $true
        break
    }
}
if ($needAssets) {
    & "$bld\mkasset.exe" "$bld\assets"
    if ($LASTEXITCODE -ne 0) {
        Write-Host '  MKASSET RUN FAILED' -ForegroundColor Red
        exit 1
    }
}

# ---------- 默认壁纸 / 默认头像 ----------
# 仓库里的原始素材（JPEG 壁纸、SVG 头像）由内核解码器直接读取，
# 不再转 BMP：PNG/JPEG/SVG 支持是本次新增的能力，设置页也能从
# 文件系统里选择任意同名格式。
#
# 壁纸进镜像前转成 1600×900 的 24 位 BMP：
#   原始素材是 8256×5504 的 JPEG，内核软件解码在 QEMU 下要 8 秒
#   以上，输入 gui 后看起来像死机。BMP 无压缩，解码只做一次顺序
#   读取，启动与登录页不再有明显停顿。assets 目录保留原图。
$srcWall = 'assets\wallpapers\default.jpg'
$dstWall = "$bld\assets\wallpapers\default.bmp"
if (Test-Path -LiteralPath $srcWall) {
    $wallDir = Split-Path -Parent $dstWall
    if (!(Test-Path $wallDir)) { New-Item -ItemType Directory -Path $wallDir | Out-Null }
    $needWall = $true
    if (Test-Path -LiteralPath $dstWall) {
        Add-Type -AssemblyName System.Drawing
        $dstImg = [System.Drawing.Image]::FromFile((Resolve-Path -LiteralPath $dstWall).Path)
        $needWall = ($dstImg.Width -ne 1600 -or $dstImg.Height -ne 900)
        $dstImg.Dispose()
    }
    if ($needWall) {
        Add-Type -AssemblyName System.Drawing
        $img = [System.Drawing.Image]::FromFile((Resolve-Path -LiteralPath $srcWall).Path)
        $bmp = New-Object System.Drawing.Bitmap(1600, 900,
            [System.Drawing.Imaging.PixelFormat]::Format24bppRgb)
        $gfx = [System.Drawing.Graphics]::FromImage($bmp)
        $gfx.InterpolationMode = [System.Drawing.Drawing2D.InterpolationMode]::HighQualityBicubic
        $gfx.DrawImage($img, 0, 0, 1600, 900)
        $gfx.Dispose()
        $bmp.Save($dstWall, [System.Drawing.Imaging.ImageFormat]::Bmp)
        $bmp.Dispose()
        $img.Dispose()
        Write-Host '  wallpaper preloaded as 1600x900 BMP' -ForegroundColor DarkGray
    }
}
$srcAvatar = 'assets\avatars\default.svg'
$dstAvatar = "$bld\assets\avatars\default.svg"
if (Test-Path -LiteralPath $srcAvatar) {
    $avDir = Split-Path -Parent $dstAvatar
    if (!(Test-Path $avDir)) { New-Item -ItemType Directory -Path $avDir | Out-Null }
    if (!(Test-Path -LiteralPath $dstAvatar) -or
        (Get-Item -LiteralPath $srcAvatar).LastWriteTime -gt (Get-Item -LiteralPath $dstAvatar).LastWriteTime -or
        (Get-Item -LiteralPath $srcAvatar).Length -ne (Get-Item -LiteralPath $dstAvatar).Length) {
        Copy-Item -LiteralPath $srcAvatar -Destination $dstAvatar -Force
    }
}

# ---------- 启动 Logo ----------
# boot.mode=gui 的开机画面直接解码这张 PNG（不做 BMP 转换）：
# 内核的 img_png_decode 支持 8/16 位 RGBA，透明像素会按 alpha 合成。
$srcLogo = 'assets\logo.png'
$dstLogo = "$bld\assets\logo.png"
if (Test-Path -LiteralPath $srcLogo) {
    $logoDir = Split-Path -Parent $dstLogo
    if (!(Test-Path $logoDir)) { New-Item -ItemType Directory -Path $logoDir | Out-Null }
    if (!(Test-Path -LiteralPath $dstLogo) -or
        (Get-Item -LiteralPath $srcLogo).LastWriteTime -gt (Get-Item -LiteralPath $dstLogo).LastWriteTime -or
        (Get-Item -LiteralPath $srcLogo).Length -ne (Get-Item -LiteralPath $dstLogo).Length) {
        Copy-Item -LiteralPath $srcLogo -Destination $dstLogo -Force
    }
}

# ---------- 预置工具 ----------
# mkfs2 在镜像生成之后构建（它依赖 slyzfs2.bin）。

Write-Host '===== driver (.slys) ====='
Start-Phase '驱动与文件系统' 8

# 音频驱动独立链接到固定地址 0x02000000，内核只保留影子层。
# 驱动不链接内核符号，所有服务通过 SlysKernelApi 获取。
$drvBld = "$bld\driver"
if (!(Test-Path $drvBld)) { New-Item -ItemType Directory -Path $drvBld | Out-Null }

if (Need-BuildFile "$bld\mkslys.exe" @('tools\mkslys\mkslys.cpp')) {
    & $gpp -std=c++17 -O2 -o "$bld\mkslys.exe" 'tools\mkslys\mkslys.cpp'
    if ($LASTEXITCODE -ne 0) {
        Write-Host '  MKSLYS BUILD FAILED' -ForegroundColor Red
        exit 1
    }
}

$drvCf = $cf + ' -msse2 -mfpmath=sse -fno-tree-vectorize -O2 -Isrc\kernel -fno-tree-loop-distribute-patterns'
$drvArgs = $drvCf.Split(' ')
function Get-DriverSym($lines, $name) {
    $m = @($lines | Where-Object { $_ -match ("\s" + $name + "\s*$") })
    if ($m.Count -eq 0) { return [uint64]0 }
    return [Convert]::ToUInt64((($m[0] -split '\s+') | Where-Object { $_ -ne '' })[0], 16)
}
$driverInputs = @('src\driver\audio_drv.c', 'src\kernel\mp3.c', 'linker_drv.ld', "$bld\mkslys.exe")
if (Need-BuildFile "$bld\audio.slys" $driverInputs) {
    foreach ($src in @(@('audio_drv','src\driver\audio_drv.c'),
                       @('mp3','src\kernel\mp3.c'))) {
        $out = & $x64gcc $drvArgs -c -o "$drvBld\$($src[0]).o" $src[1] 2>&1
        if ($LASTEXITCODE -ne 0) {
            Write-Host "  DRIVER COMPILE FAILED: $($src[0])" -ForegroundColor Red
            $out | Select-Object -Last 20 | ForEach-Object { Write-Host "    $_" }
            exit 1
        }
    }

    $out = & $x64gcc @elfLinkArgs -o "$drvBld\audio.elf" `
        "$drvBld\audio_drv.o" "$drvBld\mp3.o" `
        -T linker_drv.ld 2>&1 | ForEach-Object { Write-Host $_ }
    if (!(Test-Path "$drvBld\audio.elf")) {
        Write-Host '  DRIVER LINK FAILED' -ForegroundColor Red
        exit 1
    }

    & $x64objcopy -O binary "$drvBld\audio.elf" "$drvBld\audio.bin" 2>&1
    if (!(Test-Path "$drvBld\audio.bin")) {
        Write-Host '  DRIVER OBJCOPY FAILED' -ForegroundColor Red
        exit 1
    }

    $nmDrv = & $x64nm "$drvBld\audio.elf"
    $drvEntry = Get-DriverSym $nmDrv 'slys_driver_entry'
    $drvBssStart = Get-DriverSym $nmDrv '__bss_start'
    $drvBssEnd = Get-DriverSym $nmDrv '__bss_end'
    if ($drvEntry -eq 0 -or $drvBssEnd -lt $drvBssStart) {
        Write-Host '  DRIVER SYMBOL CHECK FAILED' -ForegroundColor Red
        exit 1
    }
    $drvEntryOff = [uint32]($drvEntry - 0x02000000)
    $drvBssSize = [uint32]($drvBssEnd - $drvBssStart)

    & "$bld\mkslys.exe" "$drvBld\audio.bin" "$bld\audio.slys" "audio" "0x02000000" `
        ("0x{0:X}" -f $drvEntryOff) ("0x{0:X}" -f $drvBssSize)
    if ($LASTEXITCODE -ne 0 -or !(Test-Path "$bld\audio.slys")) {
        Write-Host '  MKSLYS FAILED' -ForegroundColor Red
        exit 1
    }
}

# ---------- SlyzFS v2 模块（Slyz v3 -> NASM -> .slys） ----------
# 文件系统在"还没有文件系统"时就要运行，因此模块按原始 LBA 加载：
# 头部 64B + 镜像，随后由加载器清零 48MB BSS。
Write-Host '===== slyzfs v2 module ====='
if (Need-BuildFile "$bld\slyzfs2.slys" @('src\fs\slyzfs2.slyz3', "$bld\slyz3c.exe", "$bld\mkslys.exe")) {
    $fsAsm = "$bld\slyzfs2.asm"
    $out = & "$bld\slyz3c.exe" compile 'src\fs\slyzfs2.slyz3' -o $fsAsm `
        --baremetal --entry slyzfs_call --org 0x04000000 --heap 50331648 2>&1
    if ($LASTEXITCODE -ne 0) {
        Write-Host '  SLYZFS MODULE COMPILE FAILED' -ForegroundColor Red
        $out | Select-Object -Last 20 | ForEach-Object { Write-Host "    $_" }
        exit 1
    }
    $out = & $nasm -f bin -o "$bld\slyzfs2.bin" $fsAsm 2>&1
    if ($LASTEXITCODE -ne 0) {
        Write-Host '  SLYZFS MODULE ASSEMBLE FAILED' -ForegroundColor Red
        $out | Select-Object -Last 20 | ForEach-Object { Write-Host "    $_" }
        exit 1
    }
    & "$bld\mkslys.exe" "$bld\slyzfs2.bin" "$bld\slyzfs2.slys" "slyzfs" `
        "0x04000000" "0x0" "50331648"
    if ($LASTEXITCODE -ne 0 -or !(Test-Path "$bld\slyzfs2.slys")) {
        Write-Host '  SLYZFS MODULE PACK FAILED' -ForegroundColor Red
        exit 1
    }
    $fsMod = Get-Item "$bld\slyzfs2.bin"
    Write-Host ("  OK slyzfs2.slys ({0}B image + 64B header, bss 48MB)" -f $fsMod.Length) -ForegroundColor Green
}
$moduleSectors = [int][math]::Ceiling((Get-Item "$bld\slyzfs2.slys").Length / 512)
if (($SECTOR_KERNEL * 512 + $kernelBytes) -gt ($SECTOR_MODULE * 512)) {
    Write-Host '  MODULE OVERLAPS KERNEL: move SECTOR_MODULE higher' -ForegroundColor Red
    exit 1
}
if (($SECTOR_MODULE + $moduleSectors) -gt $DBG_RAW_LBA) {
    Write-Host ("  MODULE OVERLAPS RAW LOG: module end LBA{0} > {1}" -f ($SECTOR_MODULE + $moduleSectors), $DBG_RAW_LBA) -ForegroundColor Red
    exit 1
}

# ---------- VizCormin：独立预装代码编辑器 ----------
# 编辑器不是内核组件：它被编译成固定基址 0x08000000 的 .slys，
# 只通过 SlysKernelApi 使用分配器、SlyzFS 与 VBE。内核镜像里
# 不含任何编辑器代码，卸载/替换模块不需要重新链接内核。
Write-Host '===== vizcormin (.slys app) ====='
Start-Phase '应用程序' 5
$vcBld = "$bld\vizcormin"
if (!(Test-Path $vcBld)) { New-Item -ItemType Directory -Path $vcBld | Out-Null }

$vcCf = $cf + ' -O2 -DVC_MODULE' +
        ' -Isrc\apps\vizcormin\core -Isrc\apps\vizcormin\app -Isrc\apps\vizcormin\module' +
        ' -fno-tree-loop-distribute-patterns'
$vcCfArgs = $vcCf.Split(' ')
function Get-VcSym($lines, $name) {
    $m = @($lines | Where-Object { $_ -match ("\s" + $name + "\s*$") })
    if ($m.Count -eq 0) { return [uint64]0 }
    return [Convert]::ToUInt64((($m[0] -split '\s+') | Where-Object { $_ -ne '' })[0], 16)
}
$vcSources = @(
    'src\apps\vizcormin\core\vc_alloc.c',
    'src\apps\vizcormin\core\vc_text.c',
    'src\apps\vizcormin\core\vc_view.c',
    'src\apps\vizcormin\core\vc_atlas.c',
    'src\apps\vizcormin\core\vc_render.c',
    'src\apps\vizcormin\core\vc_session.c',
    'src\apps\vizcormin\core\vc_find.c',
    'src\apps\vizcormin\core\vc_command.c',
    'src\apps\vizcormin\core\vc_runtime.c',
    'src\apps\vizcormin\app\vc_app.c',
    'src\apps\vizcormin\module\vc_fs_api.c',
    'src\apps\vizcormin\module\vc_surface_api.c',
    'src\apps\vizcormin\module\vizcormin_entry.c'
)
$vcInputs = $vcSources + @('linker_vizcormin.ld', "$bld\mkslys.exe")
if (Need-BuildFile "$bld\vizcormin.slys" $vcInputs) {
    $vcObjs = @()
    foreach ($src in $vcSources) {
        $obj = "$vcBld\" + ((Split-Path $src -Leaf) -replace '\.c$', '.o')
        $out = & $x64gcc $vcCfArgs -c -o $obj $src 2>&1
        if ($LASTEXITCODE -ne 0) {
            Write-Host "  VIZCORMIN COMPILE FAILED: $src" -ForegroundColor Red
            $out | Select-Object -Last 20 | ForEach-Object { Write-Host "    $_" }
            exit 1
        }
        $vcObjs += $obj
    }

    $out = & $x64gcc @elfLinkArgs -o "$vcBld\vizcormin.elf" @vcObjs `
        -T linker_vizcormin.ld 2>&1 | ForEach-Object { Write-Host $_ }
    if (!(Test-Path "$vcBld\vizcormin.elf")) {
        Write-Host '  VIZCORMIN LINK FAILED' -ForegroundColor Red
        exit 1
    }

    & $x64objcopy -O binary "$vcBld\vizcormin.elf" "$vcBld\vizcormin.bin" 2>&1
    if (!(Test-Path "$vcBld\vizcormin.bin")) {
        Write-Host '  VIZCORMIN OBJCOPY FAILED' -ForegroundColor Red
        exit 1
    }

    $nmVc = & $x64nm "$vcBld\vizcormin.elf"
    $vcBase = [uint64]0x08000000
    $vcEntry = Get-VcSym $nmVc 'vizcormin_entry'
    $vcBssStart = Get-VcSym $nmVc '__bss_start'
    $vcBssEnd = Get-VcSym $nmVc '__bss_end'
    if ($vcEntry -eq 0 -or $vcBssEnd -lt $vcBssStart -or $vcEntry -lt $vcBase) {
        Write-Host '  VIZCORMIN SYMBOL CHECK FAILED' -ForegroundColor Red
        exit 1
    }
    $vcEntryOff = [uint32]($vcEntry - $vcBase)
    $vcBssSize = [uint32]($vcBssEnd - $vcBssStart)

    & "$bld\mkslys.exe" "$vcBld\vizcormin.bin" "$bld\vizcormin.slys" "vizcormin" "0x08000000" `
        ("0x{0:X}" -f $vcEntryOff) ("0x{0:X}" -f $vcBssSize)
    if ($LASTEXITCODE -ne 0 -or !(Test-Path "$bld\vizcormin.slys")) {
        Write-Host '  VIZCORMIN PACK FAILED' -ForegroundColor Red
        exit 1
    }
    $vcImg = Get-Item "$vcBld\vizcormin.bin"
    Write-Host ("  OK vizcormin.slys ({0}B image, entry+0x{1:X}, bss {2}B)" -f
                $vcImg.Length, $vcEntryOff, $vcBssSize) -ForegroundColor Green
}

# ---------- 动态链接测试模块 ----------
# libmath 导出 slyz_add，demo 导入并调用，验证 .slyzd 的
# 依赖解析、导入槽回填与固定基址加载。
Write-Host '===== dynamic link demo ====='
if (Need-BuildFile "$bld\mkslyzd.exe" @('tools\mkslyzd\mkslyzd.cpp')) {
    & $gpp -std=c++17 -O2 '-Isrc\include' -o "$bld\mkslyzd.exe" 'tools\mkslyzd\mkslyzd.cpp'
    if ($LASTEXITCODE -ne 0) {
        Write-Host '  MKSLYZD BUILD FAILED' -ForegroundColor Red
        exit 1
    }
}
foreach ($m in @(@('libmath','tools\linkdemo\libmath.asm'),
                 @('demo','tools\linkdemo\demo.asm'))) {
    $asm = $m[1]
    $manifest = "tools\linkdemo\$($m[0]).manifest"
    $dst = "$bld\$($m[0]).slyzd"
    if (!(Need-BuildFile $dst @($asm, $manifest, "$bld\mkslyzd.exe"))) { continue }
    $out = & $nasm -f bin -o "$bld\$($m[0]).bin" $asm 2>&1
    if ($LASTEXITCODE -ne 0) {
        Write-Host "  LINK DEMO ASSEMBLE FAILED: $($m[0])" -ForegroundColor Red
        $out | Select-Object -Last 10 | ForEach-Object { Write-Host "    $_" }
        exit 1
    }
    & "$bld\mkslyzd.exe" "$bld\$($m[0]).bin" $manifest $dst
    if ($LASTEXITCODE -ne 0 -or !(Test-Path $dst)) {
        Write-Host "  MKSLYZD FAILED: $($m[0])" -ForegroundColor Red
        exit 1
    }
    Write-Host ("  OK {0}.slyzd" -f $m[0]) -ForegroundColor Green
}

# ---------- musl 静态应用 ----------
# hello.slys 是 musl 静态链接的验收样例：printf / malloc / exit 全链路。
# musl 源码与适配层都在本仓库（third_party\musl、src\slyzlibc）。
# 交叉工具链缺失时只跳过这一步，内核本身仍然可以构建。
Write-Host '===== musl app ====='
$x64gcc = 'E:\dev\x86_64-elf-tools-windows\bin\x86_64-elf-gcc.exe'
$muslBuild = Join-Path $PSScriptRoot 'tools\build-musl.ps1'
$muslAppOk = $false
if ((Test-Path $x64gcc) -and (Test-Path $muslBuild)) {
    & $muslBuild -App hello -OutDir "$bld"
    if (Test-Path "$bld\hello.slys") {
        $muslAppOk = $true
        Write-Host ("  OK hello.slys ({0}B)" -f
                    (Get-Item "$bld\hello.slys").Length) -ForegroundColor Green
    } else {
        Write-Host '  MUSL HELLO BUILD FAILED' -ForegroundColor Red
        exit 1
    }
} else {
    Write-Host '  SKIP: x86_64-elf 工具链或 Slyztrix 不存在' -ForegroundColor Yellow
}

Write-Host '===== uefi ====='
Start-Phase 'UEFI 引导器' 3

# ---------- UEFI 引导器（EFI\BOOT\BOOTX64.EFI） ----------
# 与 BIOS 引导共用同一个镜像：ESP 放在内核暂存区之后、SlyzFS 模块之前，
# bootx64 从 ESP 启动，内核由 LBA19 裸读（长度写在 MBR 偏移 440）。
$uefiDir = "$bld\uefi"
if (!(Test-Path $uefiDir)) { New-Item -ItemType Directory -Path $uefiDir | Out-Null }
$uefiEfi = "$uefiDir\BOOTX64.EFI"
$uefiInputs = @('src\boot\uefi\bootx64.c', 'src\boot\uefi\isr.asm')
if (Need-BuildFile $uefiEfi $uefiInputs) {
    & $nasm -f elf64 -o "$uefiDir\isr.o" 'src\boot\uefi\isr.asm' 2>&1
    if ($LASTEXITCODE -ne 0 -or !(Test-Path "$uefiDir\isr.o")) {
        Write-Host '  UEFI ISR ASSEMBLE FAILED' -ForegroundColor Red
        exit 1
    }
    $uefiCf = @('-m64', '-ffreestanding', '-fno-builtin', '-nostdlib',
                '-fno-stack-protector', '-mno-red-zone', '-mno-stack-arg-probe',
                '-fno-asynchronous-unwind-tables', '-fno-unwind-tables',
                '-Isrc\boot\uefi', '-c', '-o', "$uefiDir\bootx64.o",
                'src\boot\uefi\bootx64.c')
    $out = & $gcc @uefiCf 2>&1
    if ($LASTEXITCODE -ne 0 -or !(Test-Path "$uefiDir\bootx64.o")) {
        Write-Host '  UEFI COMPILE FAILED' -ForegroundColor Red
        $out | Select-Object -Last 20 | ForEach-Object { Write-Host "    $_" }
        exit 1
    }
    $uefiLf = @('-nostdlib', '-Wl,--subsystem,10', '-Wl,-e,efi_main',
                '-Wl,--image-base,0x140000000', '-Wl,--no-insert-timestamp',
                '-o', $uefiEfi, "$uefiDir\bootx64.o", "$uefiDir\isr.o")
    $out = & $gcc @uefiLf 2>&1
    if ($LASTEXITCODE -ne 0 -or !(Test-Path $uefiEfi)) {
        Write-Host '  UEFI LINK FAILED' -ForegroundColor Red
        $out | Select-Object -Last 20 | ForEach-Object { Write-Host "    $_" }
        exit 1
    }
    Write-Host ("  OK BOOTX64.EFI ({0} bytes)" -f (Get-Item $uefiEfi).Length) -ForegroundColor Green
}

$espTree = "$bld\esp"
Remove-Item -Recurse -Force $espTree -ErrorAction SilentlyContinue
New-Item -ItemType Directory -Force -Path "$espTree\EFI\BOOT" | Out-Null
Copy-Item $uefiEfi "$espTree\EFI\BOOT\BOOTX64.EFI" -Force

Write-Host '===== images ====='
Start-Phase '生成镜像' 4

# ---------- 正式系统盘（IDE） ----------
Build-IdeImg $ideImg "$bld\pm.bin" "$bld\kernel.bin"

# 版本固化块固定写在 LBA18（stage2 之后、内核之前）。
# sfc repair --full 只拉这一个扇区就能判断服务器镜像版本。
$verBlockFile = "$bld\version-block.bin"
New-VersionBlockFile $verBlockFile $OsVersion $OsArch $OsBuild ([uint32]$IDE_SECTORS) ([uint32]$kernelSectors)
Write-Sector $verBlockFile $ideImg $SECTOR_VERSION
Write-Host ("  OK version block at LBA{0}: {1} ({2})" -f $SECTOR_VERSION, $OsVersion, $OsBuild) -ForegroundColor Green

# 把编译好的程序与资源写进 v2 分区（C: / R: / D:）。
# mkfs2 加载同一个 .slys 模块来格式化与写入，保证构建期与运行期
# 使用完全相同的文件系统实现。

# 外置 CJK 点阵字库：界面中文、繁体、日文全部依赖它。
# 缺失时镜像里没有任何 CJK 字形，登录页就会满屏方框，因此直接
# 让构建失败，而不是产出一个"看起来成功"的残废镜像。
# 生成命令：python tools\gen_han_font.py
if (!(Test-Path -LiteralPath 'assets\fonts\saylter-han.sfont')) {
    Write-Host '  MISSING FONT: assets\fonts\saylter-han.sfont' -ForegroundColor Red
    Write-Host '  Run: python tools\gen_han_font.py' -ForegroundColor Red
    exit 1
}

$preload = @(
    "$bld\apps\hello.slyz=C:\system\apps\hello.slyz",
    "$bld\apps\textstats.slyz=C:\system\apps\textstats.slyz",
    "$bld\apps\gui-window.slyz=C:\system\apps\gui-window.slyz",
    "$bld\apps\calc.slyz=C:\system\apps\calc.slyz",
    "$bld\apps\settings.slyz=C:\system\apps\settings.slyz",
    "$bld\apps\taskmgr.slyz=C:\system\apps\taskmgr.slyz",
    "$bld\apps\files.slyz=C:\system\apps\files.slyz",
    "$bld\apps\media.slyz=C:\system\apps\media.slyz",
    "$bld\apps\sylfault.slyz=C:\system\apps\sylfault.slyz",
    "$bld\apps\slyzfs.slyz=C:\system\apps\slyzfs.slyz",
    "$bld\apps\slyzver.slyz=C:\system\apps\slyzver.slyz",
    "$bld\apps\ttytest.slyz=C:\system\apps\ttytest.slyz",
    "$bld\apps\slyztty.slyz=C:\system\apps\slyztty.slyz",
    "$bld\apps\sylfault_tty.slyz=C:\system\apps\sylfault-tty.slyz",
    # 通知系统验收样本：发通知、折叠、按钮上限、hook 回调。
    "$bld\apps\notifytest.slyz=C:\system\apps\notifytest.slyz",
    "$bld\apps\notifytty.slyz=C:\system\apps\notifytty.slyz",
    "$bld\pehello.exe=C:\system\apps\hello.exe",
    "$bld\peclock.exe=C:\system\apps\clock.exe",
    "$bld\pecrash.exe=C:\system\apps\crash.exe",
    "$bld\peregtest.exe=C:\system\apps\regtest.exe",
    "$bld\pewindow.exe=C:\system\apps\window.exe",
    "$bld\calc.exe=C:\system\apps\calc.exe",
    "$bld\audio.slys=C:\system\drivers\audio.slys",
    "$bld\vizcormin.slys=C:\Programs\VizCormin\vizcormin.slys",
    "$bld\libmath.slyzd=C:\system\modules\libmath.slyzd",
    "$bld\demo.slyzd=C:\system\modules\demo.slyzd",
    "fonts\ubuntu-mono\UbuntuMono-Regular.ttf=C:\system\fonts\ubuntu-mono.ttf",
    "fonts\ubuntu-mono\UbuntuMono-Regular.ttf=R:\system\fonts\ubuntu-mono.ttf",
    "fonts\noto-sans-sc\NotoSansSC-VF.ttf=C:\system\fonts\noto-sans-sc.ttf",
    "assets\fonts\saylter-han.sfont=C:\system\fonts\saylter-han.sfont",
    "assets\certs\ca.pem=C:\system\certs\ca.pem",
    # 不预置任何受版权保护的商业音乐；桌面与媒体播放器仍支持用户
    # 自行放入 home\root 的 .mp3，发行镜像里不带第三方音源。
    "$bld\assets\wallpapers\default.bmp=C:\system\wallpapers\default.bmp",
    "$bld\assets\avatars\default.svg=C:\system\avatars\default.svg",
    "$bld\assets\wallpapers\aurora.bmp=C:\system\wallpapers\aurora.bmp",
    "$bld\assets\wallpapers\dusk.bmp=C:\system\wallpapers\dusk.bmp",
    "$bld\assets\wallpapers\forest.bmp=C:\system\wallpapers\forest.bmp",
    "$bld\assets\wallpapers\midnight.bmp=C:\system\wallpapers\midnight.bmp",
    "$bld\assets\avatars\aurora.bmp=C:\system\avatars\aurora.bmp",
    "$bld\assets\avatars\ember.bmp=C:\system\avatars\ember.bmp",
    "$bld\assets\avatars\leaf.bmp=C:\system\avatars\leaf.bmp",
    "$bld\assets\avatars\slate.bmp=C:\system\avatars\slate.bmp",
    "$bld\assets\logo.png=C:\system\logo.png"
)
# 应用图标：构建期生成的 SLYO 写进系统图标库。
foreach ($iconSvg in $iconSvgs) {
    $iconSlug = [IO.Path]::GetFileNameWithoutExtension($iconSvg.Name)
    $preload += "$bld\icons\$iconSlug.slyo=C:\system\icons\$iconSlug.slyo"
}
# musl 应用依赖交叉工具链，工具链缺席时不进镜像。
if (Test-Path "$bld\hello.slys") {
    $preload += "$bld\hello.slys=C:\Programs\hello.slys"
}
# 镜像内的版本文件（离线核对 / sfc status）。
$etcVersionFile = "$bld\etc-version.txt"
Set-Content -LiteralPath $etcVersionFile -Value $OsVersion -NoNewline -Encoding Ascii
$preload += "$etcVersionFile=C:\etc\version"
# -GuiBoot：只用于自动化验证的镜像变体。预置 etc\system.cfg 让系统
# 开机直接进入图形登录与桌面，省掉 TTY 登录、bootmode gui、reboot
# 三步人工操作。默认不生成，正式镜像仍然从 TTY 起。
if ($GuiBoot) {
    $etcSystemCfg = "$bld\etc-system-gui.cfg"
    Set-Content -LiteralPath $etcSystemCfg -Encoding Ascii -Value @(
        '# SaylterOS system configuration',
        'boot.mode=gui',
        'timezone=8'
    )
    $preload += "$etcSystemCfg=C:\etc\system.cfg"

    # 任务栏位置验证：把桌面配置固定成右侧，开机即可确认右侧布局。
    $etcDesktopCfg = "$bld\etc-desktop-gui.cfg"
    Set-Content -LiteralPath $etcDesktopCfg -Encoding Ascii -Value @(
        'taskbar=right',
        'pin=Files,Terminal,Settings,Browser'
    )
    $preload += "$etcDesktopCfg=C:\etc\desktop.cfg"
}
# 许可证全文（GPL-3.0-Only）：镜像内纯只读 0444。
# winver / slyzver 的"软件许可条款"链接指向它，用户只能查看不能改写；
# mkfs2 的目标路径支持 "<dst>|<八进制 mode>" 后缀来固化权限。
$preload += "LICENSE=C:\system\docs\license.txt|0444"
if (Need-BuildFile "$bld\mkfs2.exe" @('tools\mkfs2\mkfs2.cpp', 'src\include\slysfs.h')) {
    & $gpp -std=c++17 -O2 '-Isrc\include' -o "$bld\mkfs2.exe" 'tools\mkfs2\mkfs2.cpp'
    if (!(Test-Path "$bld\mkfs2.exe")) {
        Write-Host '  MKFS2 BUILD FAILED' -ForegroundColor Red
        exit 1
    }
}
if ($LASTEXITCODE -ne 0) {
    Write-Host '  MKFS2 BUILD FAILED' -ForegroundColor Red
    exit 1
}

# ---- 文件系统镜像增量判定 ----
# mkfs2 会重新格式化卷并逐个写入预置文件（字体 17MB），是全流程里
# 最慢的一步。预置内容与模块二进制都没变时直接复用现有镜像。
# 用 SHA1 而不是时间戳：mkasset 每次构建都会重写同样的 BMP，
# 时间戳会变但内容不变。
$fsInputs = @()
foreach ($entry in $preload) {
    $fsInputs += (($entry -split '=', 2)[0])
}
$fsInputs += "$bld\slyzfs2.slys"
$fsInputs += 'build.ps1'
$fsParts = @()
foreach ($p in ($fsInputs | Sort-Object -Unique)) {
    if (Test-Path -LiteralPath $p) {
        $fsParts += ($p + ':' + (Get-FileHash -LiteralPath $p -Algorithm SHA1).Hash)
    } else {
        $fsParts += ($p + ':missing')
    }
}
$fsParts += ("image=" + (Resolve-Path -LiteralPath $ideImg -ErrorAction SilentlyContinue) + " sectors=" + $IDE_SECTORS)
$fsText = ($fsParts -join "`n")
$sha1 = [Security.Cryptography.SHA1]::Create()
$fsHash = ([BitConverter]::ToString($sha1.ComputeHash([Text.Encoding]::UTF8.GetBytes($fsText)))).Replace('-', '')
$sha1.Dispose()

$fsStamp = "$bld\.fsstamp"
$fsUpToDate = $false
if (!$forceAll -and (Test-Path -LiteralPath $ideImg) -and (Test-Path -LiteralPath $fsStamp)) {
    $imgLen = (Get-Item -LiteralPath $ideImg).Length
    $oldHash = (Get-Content -LiteralPath $fsStamp -Raw -ErrorAction SilentlyContinue) -replace '\s', ''
    $fsUpToDate = ($imgLen -eq ([int64]$IDE_SECTORS * 512)) -and ($oldHash -eq $fsHash)
}

if ($fsUpToDate) {
    Write-Host '  SlyzFS image up-to-date (format/preload skipped)' -ForegroundColor DarkGray
} else {
    $mkfsLog = & "$bld\mkfs2.exe" $ideImg "$bld\slyzfs2.bin" @preload 2>&1
    if ($LASTEXITCODE -ne 0) {
        # 全量输出：失败条目可能位于列表中段，截断末尾会丢掉真正的错误。
        foreach ($line in $mkfsLog) { Write-Host ("  {0}" -f $line) }
        Write-Host '  SLYZFS V2 PRELOAD FAILED' -ForegroundColor Red
        exit 1
    }
    Set-Content -LiteralPath $fsStamp -Value $fsHash -NoNewline
}
Write-Host '  OK SlyzFS v2 preload (C:/R:)' -ForegroundColor Green

# ---------- UEFI ESP + MBR 分区表 ----------
# ESP 紧接内核暂存区之后，结束于 SlyzFS 模块区（LBA 6144）之前。
# mkfat16.py 同时写 MBR 分区表：分区 1 = ESP(0xEF)，分区 2 = SlyzFS。
$espStart = [int]([math]::Ceiling(([double](19 + $kernelSectors)) / 64.0) * 64)
if ($espStart -lt 4416) { $espStart = 4416 }
$espSectors = 6144 - $espStart
if ($espSectors -lt 128) {
    Write-Host ("  ESP TOO SMALL: start={0} sectors={1}" -f $espStart, $espSectors) -ForegroundColor Red
    exit 1
}
$python = Get-Command 'python3' -ErrorAction SilentlyContinue
if (!$python) { $python = Get-Command 'python' -ErrorAction SilentlyContinue }
if (!$python) {
    Write-Host '  PYTHON NOT FOUND: tools\mkfat16.py needs Python 3' -ForegroundColor Red
    exit 1
}
$out = & $python.Source 'tools\mkfat16.py' --image $ideImg --start $espStart `
        --sectors $espSectors --esp-dir $espTree --total-sectors $IDE_SECTORS 2>&1
if ($LASTEXITCODE -ne 0) {
    $out | ForEach-Object { Write-Host ("  {0}" -f $_) }
    Write-Host '  UEFI ESP BUILD FAILED' -ForegroundColor Red
    exit 1
}
Write-Host ("  OK UEFI ESP LBA{0}..{1} ({2} sectors)" -f
            $espStart, ($espStart + $espSectors - 1), $espSectors) -ForegroundColor Green

# 内核长度签名：bootx64 从 MBR 偏移 440 读取，UEFI 裸读内核时不会截断 .data。
# boot.asm 用 0 填充到 510，440..445 是空闲区；mkfat16 只写 446 之后。
$imgFs = [IO.File]::Open($ideImg, [IO.FileMode]::Open, [IO.FileAccess]::ReadWrite)
try {
    $sig = New-Object byte[] 6
    $sig[0] = [byte][char]'S'; $sig[1] = [byte][char]'L'
    $sig[2] = [byte][char]'Y'; $sig[3] = [byte][char]'K'
    $sig[4] = [byte]($kernelSectors -band 0xFF)
    $sig[5] = [byte](($kernelSectors -shr 8) -band 0xFF)
    $imgFs.Seek(440, [IO.SeekOrigin]::Begin) | Out-Null
    $imgFs.Write($sig, 0, $sig.Length)
} finally {
    $imgFs.Close()
}

$f = Get-Item $ideImg
Write-Host ("  OK {0} (logical {1}B / sparse, {2} sectors, FS LBA{3})" -f
            $f.Name, $f.Length, $IDE_SECTORS, $SECTOR_FS) -ForegroundColor Green

# ---------- 安装介质 ----------
# 默认安装镜像就是完整系统镜像的副本：引导、内核、SlyzFS 与全部
# 预装应用/壁纸/字体都和 saylter-ide.img 完全一致，安装时整盘复制。
# 旧文本安装镜像（16MB）只带最小 payload，仅作 -LegacyInstaller 回退。
$moduleBytes = if (Test-Path "$bld\slyzfs2.slys") { (Get-Item "$bld\slyzfs2.slys").Length } else { 0 }
$moduleSectors = [int][math]::Ceiling($moduleBytes / 512)
$PAYLOAD_MIN = 19 + $kernelSectors
if ($moduleSectors -gt 0) {
    $PAYLOAD_MIN = [math]::Max($PAYLOAD_MIN, $SECTOR_MODULE + $moduleSectors)
}
$PAYLOAD_SECTORS = $PAYLOAD_MIN
if ($PAYLOAD_SECTORS -ge 8190) {
    Write-Host ("  INSTALLER PAYLOAD OVERFLOW: {0} sectors reaches marker LBA8190" -f $PAYLOAD_SECTORS) -ForegroundColor Red
    exit 1
}

# ---------- 旧文本安装器（16MB，-LegacyInstaller 回退） ----------
$INSTALLER_MAIN_SECTORS = 16
$INSTALLER_MAIN_BYTES   = $INSTALLER_MAIN_SECTORS * 512
$PAYLOAD_LBA            = 1 + $INSTALLER_MAIN_SECTORS
$INSTALLER_SECTORS      = 32768     # 16MB

if (($PAYLOAD_LBA + $PAYLOAD_SECTORS) -gt $INSTALLER_SECTORS) {
    Write-Host ("  INSTALLER OVERFLOW: needs {0} sectors > {1}" -f ($PAYLOAD_LBA + $PAYLOAD_SECTORS), $INSTALLER_SECTORS) -ForegroundColor Red
    exit 1
}
$installerFree = $INSTALLER_SECTORS - ($PAYLOAD_LBA + $PAYLOAD_SECTORS)
Write-Host ("  installer payload: {0} sectors, free: {1} sectors ({2} KB)" -f ($PAYLOAD_LBA + $PAYLOAD_SECTORS), $installerFree, [int]($installerFree / 2))

& $nasm -f bin "-DINSTALLER_MAIN_SECTORS=$INSTALLER_MAIN_SECTORS" -o "$bld\installer_boot.bin" "src\boot\installer_boot.asm" 2>&1
& $nasm -f bin "-DPAYLOAD_LBA=$PAYLOAD_LBA" "-DPAYLOAD_SECTORS=$PAYLOAD_SECTORS" -o "$bld\installer_main.bin" "src\boot\installer.asm" 2>&1
if (!(Test-Path "$bld\installer_boot.bin") -or !(Test-Path "$bld\installer_main.bin")) {
    Write-Host '  INSTALLER BUILD FAILED' -ForegroundColor Red
    exit 1
}
if ((Get-Item "$bld\installer_boot.bin").Length -ne 512) {
    Write-Host ("  INSTALLER BOOT SIZE: {0}B (expected 512B)" -f (Get-Item "$bld\installer_boot.bin").Length) -ForegroundColor Red
    exit 1
}
if ((Get-Item "$bld\installer_main.bin").Length -ne $INSTALLER_MAIN_BYTES) {
    Write-Host ("  INSTALLER MAIN SIZE: {0}B (expected {1}B)" -f (Get-Item "$bld\installer_main.bin").Length, $INSTALLER_MAIN_BYTES) -ForegroundColor Red
    exit 1
}

$legacyInstallerImg = "$bld\saylter-installer-legacy.img"
$instInputs = @("$bld\installer_boot.bin", "$bld\installer_main.bin",
                "$bld\boot.bin", "$bld\stage2.bin", "$bld\pm.bin",
                "$bld\kernel.bin", "$bld\slyzfs2.slys", "$bld\version-block.bin")
$instNeed = $forceAll -or !(Test-Path -LiteralPath $legacyInstallerImg)
if (!$instNeed) {
    if ((Get-Item -LiteralPath $legacyInstallerImg).Length -ne ([int64]$INSTALLER_SECTORS * 512)) {
        $instNeed = $true
    } else {
        $instTime = (Get-Item -LiteralPath $legacyInstallerImg).LastWriteTime
        foreach ($p in $instInputs) {
            if ((Get-Item -LiteralPath $p).LastWriteTime -gt $instTime) { $instNeed = $true; break }
        }
    }
}
if ($instNeed) {
    Remove-Item $legacyInstallerImg -ErrorAction SilentlyContinue
    & fsutil file createnew $legacyInstallerImg ($INSTALLER_SECTORS * 512) 2>$null | Out-Null
    Write-Sector "$bld\installer_boot.bin" $legacyInstallerImg 0
    Write-Sector "$bld\installer_main.bin" $legacyInstallerImg 1
    Write-Sector "$bld\boot.bin"           $legacyInstallerImg ($PAYLOAD_LBA + $SECTOR_BOOT)
    Write-Sector "$bld\stage2.bin"         $legacyInstallerImg ($PAYLOAD_LBA + $SECTOR_STAGE2)
    Write-Sector "$bld\pm.bin"             $legacyInstallerImg ($PAYLOAD_LBA + $SECTOR_PM)
    Write-Sector "$bld\version-block.bin"  $legacyInstallerImg ($PAYLOAD_LBA + $SECTOR_VERSION)
    Write-Sector "$bld\kernel.bin"         $legacyInstallerImg ($PAYLOAD_LBA + $SECTOR_KERNEL)
    if ($moduleSectors -gt 0) {
        Write-Sector "$bld\slyzfs2.slys"   $legacyInstallerImg ($PAYLOAD_LBA + $SECTOR_MODULE)
    }
}
$lf = Get-Item $legacyInstallerImg
Write-Host ("  OK saylter-installer-legacy.img ({0}B / 16MB HD image, payload LBA{1}, {2} sectors)" -f $lf.Length, $PAYLOAD_LBA, $PAYLOAD_SECTORS) -ForegroundColor Green

# ---------- 完整系统安装器（默认，与 IDE 镜像同尺寸） ----------
# 安装镜像直接复制 saylter-ide.img，只在 LBA8190 写 SLYINST2 标记。
# 因此安装向导挂载到的是完整 SlyzFS（全部应用/壁纸/字体），安装时
# 整盘复制到目标盘，装完即为完整系统，而不是精简版。
if (!$LegacyInstaller) {
    $guiInstallerImg = "$bld\saylter-installer.img"
    $INSTALLER_MARK_LBA = 8190
    $INSTALLER_BOOTMODE_LBA = 8191

    if (Need-BuildFile "$bld\mkinstmark.exe" @('tools\mkinstmark\mkinstmark.cpp')) {
        & $gpp -std=c++17 -O2 '-Isrc\include' -o "$bld\mkinstmark.exe" 'tools\mkinstmark\mkinstmark.cpp' 2>&1
        if (!(Test-Path "$bld\mkinstmark.exe")) {
            Write-Host '  MKINSTMARK BUILD FAILED' -ForegroundColor Red
            exit 1
        }
    }

    # 内容指纹：只有影响安装镜像内容的产物变化时才整盘复制 128MB。
    $instParts = @()
    foreach ($p in @("$bld\boot.bin", "$bld\stage2.bin", "$bld\pm.bin",
                     "$bld\kernel.bin", "$bld\slyzfs2.slys", $uefiEfi)) {
        if (Test-Path -LiteralPath $p) {
            $instParts += ($p + ':' + (Get-FileHash -LiteralPath $p -Algorithm SHA1).Hash)
        } else {
            $instParts += ($p + ':missing')
        }
    }
    $instParts += ('fs=' + $fsHash)
    $instParts += ('ide=' + (Resolve-Path -LiteralPath $ideImg) + ' sectors=' + $IDE_SECTORS)
    $instText = ($instParts -join "`n")
    $sha1m = [Security.Cryptography.SHA1]::Create()
    $instHash = ([BitConverter]::ToString($sha1m.ComputeHash([Text.Encoding]::UTF8.GetBytes($instText)))).Replace('-', '')
    $sha1m.Dispose()

    $instStamp = "$bld\.inststamp"
    $instNeed = $forceAll -or !(Test-Path -LiteralPath $guiInstallerImg) -or
                !(Test-Path -LiteralPath $instStamp)
    if (!$instNeed) {
        if ((Get-Item -LiteralPath $guiInstallerImg).Length -ne ([int64]$IDE_SECTORS * 512)) {
            $instNeed = $true
        } else {
            $oldInst = (Get-Content -LiteralPath $instStamp -Raw -ErrorAction SilentlyContinue) -replace '\s', ''
            if ($oldInst -ne $instHash) { $instNeed = $true }
        }
    }

    if ($instNeed) {
        # 整盘复制走 File.Copy（系统 CopyFileEx），不要用 Copy-Item：
        # PowerShell 的复制路径对 512MB 级文件明显更慢。
        [SaylterImgIo]::CopyWhole($ideImg, $guiInstallerImg, $true)
        & fsutil sparse setflag $guiInstallerImg 2>$null | Out-Null

        # 两个标记扇区必须一起放进"需要重建"的分支：以前它们在 if 外面，
        # 每轮都把 guiInstallerImg 的时间戳顶新，于是 ISO 永远判定过期。
        & "$bld\mkinstmark.exe" "$bld\inst-media-marker.bin" $IDE_SECTORS $IDE_SECTORS 2>&1 | Out-Null
        Write-Sector "$bld\inst-media-marker.bin" $guiInstallerImg $INSTALLER_MARK_LBA
        $zeroSector = "$bld\zero512.bin"
        [IO.File]::WriteAllBytes($zeroSector, (New-Object byte[] 512))
        Write-Sector $zeroSector $guiInstallerImg $INSTALLER_BOOTMODE_LBA
        Set-Content -LiteralPath $instStamp -Value $instHash -NoNewline
    } else {
        Write-Host '  .. saylter-installer.img up to date'
    }

    $gf = Get-Item $guiInstallerImg
    Write-Host ("  OK saylter-installer.img ({0}B / full system, payload {1} sectors)" -f $gf.Length, $IDE_SECTORS) -ForegroundColor Green

    # ---------- 可启动安装 ISO（BIOS El Torito + UEFI） ----------
    # 固定布局由 tools\mkiso\mkiso.cpp 决定：payload 在光盘 LBA2048，
    # BIOS 安装器按 2048B 光盘扇区读取，UEFI 安装器用 Block I/O 读取。
    $isoBoot = "$bld\installer_boot_iso.bin"
    $isoMain = "$bld\installer_iso_main.bin"
    $isoEfi  = "$bld\efi-installer.img"
    $isoOut  = "$bld\saylter-installer.iso"

    # 这两个扇区镜像只依赖各自源码与 payload 参数；参数没变、源码没变
    # 就不重汇编。它们的输出会参与 ISO 的时间戳判断，无谓重写会把
    # 整个 541MB 的 ISO 拖下水。
    $isoParamStamp = "$bld\.isoparam"
    $isoParamText  = "payload_lba=2048 sectors=$IDE_SECTORS"
    $isoParamSame  = $false
    if (Test-Path -LiteralPath $isoParamStamp) {
        $isoParamOld = (Get-Content -LiteralPath $isoParamStamp -Raw)
        if ($null -ne $isoParamOld) {
            $isoParamSame = ($isoParamOld.Trim() -eq $isoParamText)
        }
    }
    if (!$isoParamSame -or (Need-BuildFileNoStamp $isoBoot @('src\boot\installer_boot.asm'))) {
        & $nasm -f bin -DISO_BOOT -o $isoBoot 'src\boot\installer_boot.asm' 2>&1
    }
    if (!$isoParamSame -or (Need-BuildFileNoStamp $isoMain @('src\boot\installer_iso.asm'))) {
        & $nasm -f bin "-DCD_PAYLOAD_LBA=2048" "-DPAYLOAD_SECTORS=$IDE_SECTORS" `
            -o $isoMain 'src\boot\installer_iso.asm' 2>&1
    }
    Set-Content -LiteralPath $isoParamStamp -Value $isoParamText -NoNewline
    if (!(Test-Path $isoBoot) -or (Get-Item $isoBoot).Length -ne 512) {
        Write-Host '  ISO BOOT BUILD FAILED (expected 512B)' -ForegroundColor Red
        exit 1
    }
    if (!(Test-Path $isoMain) -or (Get-Item $isoMain).Length -ne 16384) {
        Write-Host '  ISO MAIN BUILD FAILED (expected 16384B)' -ForegroundColor Red
        exit 1
    }

    # UEFI 安装器：与 bootx64 同一套 EFI 构建参数，入口 efi_main
    $uiDir = "$bld\uefi-installer"
    if (!(Test-Path $uiDir)) { New-Item -ItemType Directory -Path $uiDir | Out-Null }
    $uiEfi = "$uiDir\BOOTX64.EFI"
    $uiInputs = @('src\boot\uefi\installer.c', 'src\boot\uefi\isr.asm')
    if (Need-BuildFileNoStamp $uiEfi $uiInputs) {
        & $nasm -f elf64 -o "$uiDir\isr.o" 'src\boot\uefi\isr.asm' 2>&1
        $uiCf = @('-m64', '-ffreestanding', '-fno-builtin', '-nostdlib',
                  '-fno-stack-protector', '-mno-red-zone', '-mno-stack-arg-probe',
                  '-fno-asynchronous-unwind-tables', '-fno-unwind-tables',
                  '-c', '-o', "$uiDir\installer.o", 'src\boot\uefi\installer.c')
        $out = & $gcc @uiCf 2>&1
        if ($LASTEXITCODE -ne 0 -or !(Test-Path "$uiDir\installer.o")) {
            Write-Host '  UEFI INSTALLER COMPILE FAILED' -ForegroundColor Red
            $out | Select-Object -Last 20 | ForEach-Object { Write-Host "    $_" }
            exit 1
        }
        & $gcc -nostdlib '-Wl,--subsystem,10' '-Wl,-e,efi_main' `
            '-Wl,--image-base,0x140000000' '-Wl,--no-insert-timestamp' `
            -o $uiEfi "$uiDir\installer.o" "$uiDir\isr.o" 2>&1
        if ($LASTEXITCODE -ne 0 -or !(Test-Path $uiEfi)) {
            Write-Host '  UEFI INSTALLER LINK FAILED' -ForegroundColor Red
            exit 1
        }
        Write-Host ("  OK UEFI installer ({0} bytes)" -f (Get-Item $uiEfi).Length) -ForegroundColor Green
    }

    # EFI 目录树与 FAT12 镜像都按"EFI 程序有没有变"来判断。
    # 它们以前每轮重建，efi-installer.img 的时间戳因此永远最新，
    # 541MB 的 ISO 也就永远判定需要重做。
    $espInst = "$bld\esp-installer"
    $espInstEfi = "$espInst\EFI\BOOT\BOOTX64.EFI"
    $needEsp = $true
    if ((Test-Path -LiteralPath $espInstEfi) -and (Test-Path -LiteralPath $uiEfi)) {
        if ((Get-Item -LiteralPath $espInstEfi).LastWriteTime -ge (Get-Item -LiteralPath $uiEfi).LastWriteTime) {
            $needEsp = $false
        }
    }
    if ($needEsp) {
        Remove-Item -Recurse -Force $espInst -ErrorAction SilentlyContinue
        New-Item -ItemType Directory -Force -Path "$espInst\EFI\BOOT" | Out-Null
        Copy-Item $uiEfi $espInstEfi -Force
    }

    if (Need-BuildFileNoStamp $isoEfi @($espInstEfi)) {
        $py = Get-Command 'python3' -ErrorAction SilentlyContinue
        if (-not $py) { $py = Get-Command 'python' -ErrorAction SilentlyContinue }
        if (-not $py) {
            Write-Host '  PYTHON NOT FOUND: mkefiimg.py needs Python 3' -ForegroundColor Red
            exit 1
        }
        & $py.Source 'tools\mkefiimg.py' --out $isoEfi --sectors 4096 --src $espInst 2>&1
        if (!(Test-Path $isoEfi)) {
            Write-Host '  EFI IMAGE BUILD FAILED' -ForegroundColor Red
            exit 1
        }
    }

    if (Need-BuildFile "$bld\mkiso.exe" @('tools\mkiso\mkiso.cpp')) {
        & $gpp -std=c++17 -O2 -o "$bld\mkiso.exe" 'tools\mkiso\mkiso.cpp' 2>&1
        if ($LASTEXITCODE -ne 0 -or !(Test-Path "$bld\mkiso.exe")) {
            Write-Host '  MKISO BUILD FAILED' -ForegroundColor Red
            exit 1
        }
    }

    # ISO 是 541MB，生成一次要好几秒。只有 payload（完整系统盘）或
    # 三个引导组件比 ISO 新时才重做——否则"什么都没改"的构建也要
    # 老老实实写 541MB。
    $isoNeed = $true
    if (Test-Path -LiteralPath $isoOut) {
        $isoTime = (Get-Item -LiteralPath $isoOut).LastWriteTime
        $isoNeed = $false
        foreach ($p in @($guiInstallerImg, $isoBoot, $isoMain, $isoEfi, "$bld\mkiso.exe")) {
            if (!(Test-Path -LiteralPath $p)) { $isoNeed = $true; break }
            if ((Get-Item -LiteralPath $p).LastWriteTime -gt $isoTime) { $isoNeed = $true; break }
        }
    }

    if ($isoNeed) {
        & "$bld\mkiso.exe" --out $isoOut --payload $guiInstallerImg `
            --bios-boot $isoBoot --bios-main $isoMain --efi $isoEfi 2>&1
        if (!(Test-Path $isoOut)) {
            Write-Host '  ISO BUILD FAILED' -ForegroundColor Red
            exit 1
        }
        $ifo = Get-Item $isoOut
        Write-Host ("  OK saylter-installer.iso ({0:N0} bytes / BIOS+UEFI bootable)" -f $ifo.Length) -ForegroundColor Green
    } else {
        Write-Host '  .. saylter-installer.iso up to date'
    }
}

# 收尾：把进度条推到 100% 并换行，避免最后一行被下一段输出顶掉。
Close-BuildBar
Write-Host '  构建完成' -ForegroundColor Green
