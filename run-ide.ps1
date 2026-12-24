# ============================================================
# SaylterOS 启动脚本（IDE 镜像）
# ------------------------------------------------------------
# 默认行为：
#   - 从 build\saylter-ide.img 启动（-snapshot，改动不落盘）
#   - 允许 guest 执行 reboot（切换 GUI/TTY 启动模式后必须能重启）
#   - 显式挂 e1000 + user 网络
#   - 串口日志只在 -Headless 时写入 build\serial-run.log
#   - GTK 窗口按屏幕自动缩放
#
# GUI 测试流程：
#   1. .\run-ide.ps1
#   2. 登录 root
#   3. bootmode gui        （或 nano etc\system.cfg 把 boot.mode 改成 gui）
#   4. reboot
#   5. 重启后显示 GUI 启动画面 -> 图形登录 -> 桌面
#   6. 鼠标点击画面可捕获，Ctrl+Alt+G 释放
#
# 持久化测试：
#   .\run-ide.ps1 -Persist
#     使用 build\saylter-test.img，改动保存到该镜像；
#     build.ps1 重新生成 saylter-ide.img 后会自动复制一份新的测试盘。
#
# 其他参数：
#   -MemoryMB 128     调整内存
#   -Accel auto       加速器选择：auto（默认，按 hax→kvm→tcg 择优并说明）/
#                     hax / kvm / tcg。指定 hax 或 kvm 时探测不到直接失败，
#                     不做静默降级；默认 auto 才能在这类只有 tcg 的机器上直接跑起来
#   -NoTablet         不挂 usb-tablet，退回 PS/2 相对鼠标（纯基线回归用）
#   -KeyLayout en-us  QEMU 键盘布局（RDP/远程桌面串键时用它对齐）
#   -NoReboot         禁止 guest 重启（QEMU 在 reboot 时退出）
#   -Headless         无窗口 + monitor tcp:4470（自动化用）
#   -NoVirtGpu        不挂 virtio-vga，改用 QEMU 默认 bochs VGA
#                     （`1234:1111`），用于纯 CPU 渲染基线回归
#   （带窗口模式默认不写串口、不查端口，可与其它实例并存）
#   -UsbDisk          IDE 引导，内核优先从 U 盘读 SlyzFS
#   -UsbOnly          只挂 U 盘：BIOS 与内核都必须走 USB
#   -Usb2             用 EHCI(USB 2.0) 而不是 xHCI(USB 3.0)
#   -Sata             额外挂一块 SATA(AHCI) 磁盘，验证内核 SATA 后端
#   -Hell             地狱模式：q35 + AHCI 512GB 动态稀疏盘 + 4 CPU
#                     + HDA 声卡 + virtio-rng，尽量贴近实体机；
#                     直接写盘（不走 snapshot），用于掉电/日志重放测试
#   -HellDiskGB 512   地狱盘容量（默认 512GB，逻辑大小，实际按写入增长）
#   -Image <path>     直接指定镜像
# ============================================================

param(
    [switch]$Persist,
    [switch]$NoReboot,
    [switch]$Headless,
    [switch]$UsbDisk,
    [switch]$UsbOnly,
    [switch]$Usb2,
    [switch]$Sata,
    [switch]$Hell,
    [switch]$NoVirtGpu,
    [int]$HellDiskGB = 512,
    [int]$MemoryMB = 256,
    [int]$Smp = 3,
    # Headless 的 monitor 端口。默认 4470；人工试水实例已经在用 4470 时，
    # 自动化流程用 -MonitorPort 4471 起自己的实例，两边互不干扰。
    [int]$MonitorPort = 4470,
    [string]$Image = '',
    # 硬件加速：Windows 用 Intel HAXM（-accel hax），Linux 用 KVM。
    # 本项目明确不使用 WHPX：它的行为与 HAXM 在不同 Windows 版本上
    # 差异很大，且与 Hyper-V 的启用状态互相影响，容易把"加速器状态"
    # 混进被测系统的问题里。
    #
    # 默认 auto：按 hax -> kvm -> tcg 的顺序挑第一个真正可用的，并且
    # 把选了什么、为什么写清楚。以前默认值是 hax 且探测不到就直接
    # 退出，在这台只有 tcg/whpx 的机器上等于"脚本永远起不来"，人只能
    # 手敲 QEMU 命令绕过去。要回归"必须有硬件加速"的严谨场景时，
    # 显式写 -Accel hax（或 kvm），那时仍然失败退出、绝不静默降级。
    [ValidateSet('auto','hax','kvm','tcg')]
    [string]$Accel = 'auto',

    # 绝对坐标指针设备。RDP / 平板触控板场景下，PS/2 相对鼠标会被
    # 宿主的指针加速压得只剩"能上下动"；usb-tablet 让 QEMU 前端把
    # 宿主绝对坐标直接映射进 guest，不再经过相对增量换算。
    # 默认开启，需要纯 PS/2 基线回归时加 -NoTablet。
    [switch]$NoTablet,

    # QEMU 键盘布局。RDP 会话里客户端键位通常是美式，宿主若是中文
    # 布局就会串键；默认按 en-us 对齐，需要别的布局时显式指定，
    # 传空字符串表示让 QEMU 用宿主默认布局。
    [string]$KeyLayout = 'en-us'
)

$ErrorActionPreference = 'Stop'
$bld = 'build'

# 地狱模式：q35 + AHCI 大容量稀疏盘，尽量贴近实体机。
# 盘是动态扩张的：逻辑 512GB，实际只占用已写入的几十 MB。
if ($Hell) {
    if ($Image -eq '') { $Image = "$bld\saylter-hell.img" }
    if ($MemoryMB -lt 2048) { $MemoryMB = 2048 }
    if ($Smp -lt 4) { $Smp = 4 }

    $needBuild = $true
    if (Test-Path $Image) {
        $needBuild = $false
        if (Test-Path "$bld\kernel.bin") {
            $needBuild = (Get-Item $Image).LastWriteTime -lt (Get-Item "$bld\kernel.bin").LastWriteTime
        }
    }
    if ($needBuild) {
        Write-Host ("Building {0}GB hell image: {1}" -f $HellDiskGB, $Image)
        powershell -ExecutionPolicy Bypass -File .\build.ps1 `
            -ImageSizeGB $HellDiskGB -ImagePath $Image
        if ($LASTEXITCODE -ne 0 -or !(Test-Path $Image)) {
            Write-Host 'Hell image build failed.' -ForegroundColor Red
            exit 1
        }
    }
} elseif (-not (Test-Path "$bld\saylter-ide.img")) {
    Write-Host 'IDE image not found, rebuilding...'
    powershell -NoProfile -ExecutionPolicy Bypass -File .\build.ps1
    if (-not (Test-Path "$bld\saylter-ide.img")) {
        Write-Host 'Build failed: build\saylter-ide.img was not produced.' -ForegroundColor Red
        exit 1
    }
}

if ($Image -eq '') {
    if ($Persist) {
        $Image = "$bld\saylter-test.img"
        $src = "$bld\saylter-ide.img"
        $needCopy = $true
        if (Test-Path $Image) {
            $needCopy = (Get-Item $src).LastWriteTime -gt (Get-Item $Image).LastWriteTime
        }
        if ($needCopy) {
            Copy-Item $src $Image -Force
            Write-Host "Created fresh test image: $Image"
        }
    } else {
        $Image = "$bld\saylter-ide.img"
    }
}

if (-not (Test-Path $Image)) {
    Write-Host "Image not found: $Image" -ForegroundColor Red
    exit 1
}

$qemu = $null
$cmd = Get-Command 'qemu-system-x86_64' -ErrorAction SilentlyContinue
if ($cmd) { $qemu = $cmd.Source }
if (-not $qemu) {
    $fallback = 'D:\msys2-64\ucrt64\bin\qemu-system-x86_64.exe'
    if (Test-Path $fallback) { $qemu = $fallback }
}
if (-not $qemu) {
    Write-Host 'qemu-system-x86_64 not found (PATH or D:\msys2-64\ucrt64\bin).' -ForegroundColor Red
    exit 1
}

# 串口日志文件会被 QEMU 独占打开；上一轮实例没退出时，Windows 文件锁
# 会让这里的 Remove-Item 静默失败，随后 QEMU 在 -serial 上直接报错退出。
# 所以先探测可写性：可用就用 serial-run.log，被占用就警告并退到
# serial-run-2.log、serial-run-3.log……，全部占用时退化为无串口日志启动。
function Test-SerialLogFree([string]$path) {
    try {
        if (Test-Path $path) {
            $fs = [System.IO.File]::Open($path, 'Open', 'Write', 'None')
            $fs.Close()
        } else {
            $parent = Split-Path -Parent $path
            if ($parent -and !(Test-Path $parent)) {
                New-Item -ItemType Directory -Force -Path $parent | Out-Null
            }
            $fs = [System.IO.File]::Create($path)
            $fs.Close()
        }
        return $true
    } catch {
        return $false
    }
}

# ============================================================
# Headless 专用检查（默认带窗口模式完全不做检查、不结束任何进程）
# ------------------------------------------------------------
# 只有 -Headless 才开 monitor 4470 与串口日志，所以只有它需要查端口。
# 手动试水时允许多个 QEMU 并存：工具脚本没有资格替使用者判断该杀
# 哪个实例，此前"检测残留 + 自动结束"的机制会直接打断人工调试。
# ============================================================
if ($Headless -and (Get-Command Get-NetTCPConnection -ErrorAction SilentlyContinue)) {
    $busy = @(Get-NetTCPConnection -LocalPort $MonitorPort -State Listen -ErrorAction SilentlyContinue)
    foreach ($b in $busy) {
        $owner = Get-Process -Id $b.OwningProcess -ErrorAction SilentlyContinue
        $ownerName = if ($owner) { $owner.ProcessName } else { 'unknown' }
        Write-Host ("[ERROR] tcp:{0} 已被 pid {1} ({2}) 监听，-Headless 无法建立 monitor" -f $MonitorPort, $b.OwningProcess, $ownerName) -ForegroundColor Red
    }
    if ($busy.Count -gt 0) {
        Write-Host ("        结束占用该端口的进程后重试，或换一个 -MonitorPort，或改用带窗口模式。") -ForegroundColor Red
        exit 1
    }
}

# 串口日志只在 -Headless 时开启。带窗口手动试水不需要它，而且它会让
# QEMU 独占 build\serial-run.log：多开一个实例就会在 -serial 上直接报错。
$serialLog = $null
if ($Headless) {
    $serialLog = "$bld\serial-run.log"
    if (Test-SerialLogFree $serialLog) {
        Remove-Item $serialLog -ErrorAction SilentlyContinue
    } else {
        $picked = $null
        for ($i = 2; $i -le 16; $i++) {
            $cand = "$bld\serial-run-$i.log"
            if (Test-SerialLogFree $cand) {
                $picked = $cand
                break
            }
        }
        if ($picked) {
            Write-Host ("WARN: {0} 被其他 QEMU 实例占用，串口日志改用 {1}" -f $serialLog, $picked) -ForegroundColor Yellow
            $serialLog = $picked
            Remove-Item $serialLog -ErrorAction SilentlyContinue
        } else {
            Write-Host 'WARN: serial-run*.log 全部被占用，本次不写串口日志' -ForegroundColor Yellow
            $serialLog = $null
        }
    }
}

if ($Hell) {
    $qargs = @(
        '-machine','q35',
        '-cpu','max',
        '-smp',"$Smp",
        '-m',"$MemoryMB",
        '-boot','order=c',
        '-rtc','base=localtime,driftfix=slew',
        '-global','ICH9-LPC.disable_s3=0'
    )
} else {
    $qargs = @(
        '-machine','pc',
        '-cpu','qemu64',
        '-smp',"$Smp",
        '-m',"$MemoryMB",
        '-boot','c'
    )
}

# ============================================================
# 加速器：默认 HAXM（Windows）/ KVM（Linux），拒绝 WHPX，不给 TCG 留后路
# ------------------------------------------------------------
# 判定必须问 QEMU 自己：-accel help 会打印本机构建包含的加速器。
# 不假设"装了 QEMU 就有硬件加速"——发行版构建可以裁掉加速器，
# 而更常见、也更糟的是 QEMU 悄悄用 TCG 顶上：启动几十秒、端口 I/O
# 与 rep 指令慢一个数量级，最后被误判成"系统性能差"。
#
# 为什么不接受 WHPX：本项目在 HAXM 上做过完整回归，WHPX 的
# 时钟、端口 I/O 与中断延迟在不同 Windows 版本上差异很大，
# 把这类差异混进 SYSTEM 的问题里会让每次排查都多一层不确定。
# 因此即使本机只有 WHPX，也按"没有硬件加速"处理并失败。
# ============================================================
function Get-QemuAccelList([string]$exe) {
    $list = @()
    $out = & $exe -accel help 2>&1
    foreach ($line in $out) {
        $t = ([string]$line).Trim()
        if ($t -ne '') { $list += $t }
    }
    return $list
}

if ($Accel -eq 'auto') {
    # 探测顺序：hax（Windows/HAXM）-> kvm（Linux）-> tcg（软件模拟）。
    # 选到哪个就静默用哪个：这是脚本自己的决策，不是用户需要读的报告。
    # 只有"用户显式点名 hax/kvm 但拿不到"才算错误，那时才输出。
    $avail = Get-QemuAccelList $qemu
    if ($avail -contains 'hax') {
        $Accel = 'hax'
    } elseif ($avail -contains 'kvm' -and (Test-Path '/dev/kvm')) {
        $Accel = 'kvm'
    } else {
        $Accel = 'tcg'
    }
}

if ($Accel -eq 'tcg') {
    # 多线程 TCG：软件模拟也要把其余核心用上。
    $qargs += @('-accel','tcg,thread=multi')
} else {
    $avail = Get-QemuAccelList $qemu
    if ($avail -notcontains $Accel) {
        Write-Host ''
        Write-Host ("ERROR: 这个 QEMU 构建里没有 '{0}' 加速器，拒绝退回 TCG。" -f $Accel) -ForegroundColor Red
        Write-Host ("  本机支持: {0}" -f ($avail -join ', ')) -ForegroundColor Yellow
        if ($Accel -eq 'hax') {
            Write-Host '  Windows 上启用 HAXM：' -ForegroundColor Yellow
            Write-Host '    1) 安装 Intel HAXM 驱动（QEMU 的 hax 加速器依赖它）' -ForegroundColor Yellow
            Write-Host '    2) 关闭 Hyper-V / WHPX：bcdedit /set hypervisorlaunchtype off，重启' -ForegroundColor Yellow
            Write-Host '       （HAXM 与 Hyper-V 互斥，开着 Hyper-V 时 hax 一定不可用）' -ForegroundColor Yellow
            Write-Host '    3) 确认 BIOS 已开启 VT-x' -ForegroundColor Yellow
        } else {
            Write-Host '  Linux 上启用 KVM：' -ForegroundColor Yellow
            Write-Host '    1) sudo modprobe kvm_intel    # AMD 用 kvm_amd' -ForegroundColor Yellow
            Write-Host '    2) ls -l /dev/kvm             # 必须存在且当前用户可读写' -ForegroundColor Yellow
            Write-Host '    3) sudo usermod -aG kvm $USER # 重新登录后生效' -ForegroundColor Yellow
        }
        Write-Host '  本项目不使用 WHPX。确需软件模拟请显式加 -Accel tcg。' -ForegroundColor Yellow
        exit 1
    }
    if ($Accel -eq 'kvm' -and -not (Test-Path '/dev/kvm')) {
        Write-Host ''
        Write-Host 'ERROR: /dev/kvm 不存在，KVM 不可用，拒绝退回 TCG。' -ForegroundColor Red
        Write-Host '  Linux: sudo modprobe kvm_intel（或 kvm_amd），并确认 BIOS 已开启 VT-x/AMD-V。' -ForegroundColor Yellow
        Write-Host '  确需软件模拟请显式加 -Accel tcg。' -ForegroundColor Yellow
        exit 1
    }
    $qargs += @('-accel',$Accel)
}

# 虚拟显卡：默认挂 virtio-vga。它是 transitional 设备，保留 VGA/VBE
# 兼容层，SeaBIOS 与内核的 VBE 初始化都能工作；同时 virtio-gpu 2D 驱动
# （src/kernel/virtio_gpu.c）能被探测到——SGDS 的 GPU 路径只有在这条
# 参数下才会从 absent 变成 ready，漏加就等于对着 CPU 光栅化测 GPU。
# 要回归纯 CPU 基线（QEMU 默认 bochs VGA 1234:1111）时加 -NoVirtGpu。
if (-not $NoVirtGpu) {
    $qargs += @('-vga','none','-device','virtio-vga')
}

# 地狱模式：SATA(AHCI) 512GB 动态盘，写缓存开启；出错要报告而不是吞掉。
if ($Hell) {
    $qargs += @('-device','ich9-ahci,id=ahci')
    $qargs += @('-drive',"if=none,id=hell0,format=raw,file=$Image,cache=writeback,aio=threads,werror=report,rerror=report")
    $qargs += @('-device','ide-hd,drive=hell0,bus=ahci.0')
} elseif (-not $UsbOnly) {
    # IDE 引导盘：-UsbOnly 时不挂载，完全从 USB 启动
    $qargs += @('-drive',"format=raw,file=$Image,if=ide")
}

# USB 存储：qemu-xhci + usb-storage
#   -UsbDisk : IDE 引导，内核优先从 U 盘读 SlyzFS
#   -UsbOnly : 只有 U 盘，BIOS 与内核都必须走 USB
if ($UsbDisk -or $UsbOnly) {
    $usbImg = "$bld\saylter-usb.img"
    $needCopy = $true
    if (Test-Path $usbImg) {
        $needCopy = (Get-Item $Image).LastWriteTime -gt (Get-Item $usbImg).LastWriteTime
    }
    if ($needCopy) {
        Copy-Item $Image $usbImg -Force
        Write-Host "Created fresh USB image: $usbImg"
    }
    if ($Usb2) {
        $qargs += @('-device','usb-ehci,id=ehci')
        $qargs += @('-drive',"if=none,id=usb0,format=raw,file=$usbImg")
        $qargs += @('-device','usb-storage,drive=usb0,bus=ehci.0')
    } else {
        $qargs += @('-device','qemu-xhci,id=xhci')
        $qargs += @('-drive',"if=none,id=usb0,format=raw,file=$usbImg")
        $qargs += @('-device','usb-storage,drive=usb0,bus=xhci.0')
    }
}

# SATA 测试盘：ICH9 AHCI 控制器 + 一块与系统盘内容相同的 SATA 磁盘。
# 内核仍在 IDE 上引导，但 blk.c 会优先选中 AHCI，SlyzFS 实际从
# SATA 盘读写，用来验证 ahci.c 的 DMA 路径。
if ($Sata) {
    $sataImg = "$bld\saylter-sata.img"
    $needCopy = $true
    if (Test-Path $sataImg) {
        $needCopy = (Get-Item $Image).LastWriteTime -gt (Get-Item $sataImg).LastWriteTime
    }
    if ($needCopy) {
        Copy-Item $Image $sataImg -Force
        Write-Host "Created fresh SATA image: $sataImg"
    }
    $qargs += @('-device','ich9-ahci,id=ahci')
    $qargs += @('-drive',"if=none,id=sata0,format=raw,file=$sataImg")
    $qargs += @('-device','ide-hd,drive=sata0,bus=ahci.0')
}

$qargs += @(
    '-device','e1000,netdev=n0',
    '-netdev','user,id=n0'
)

# 键盘布局：显式告诉 QEMU 宿主的物理键位，避免 RDP 会话里
# 客户端键位（美式）与宿主（中文）不一致时串键。
if ($KeyLayout -ne '') {
    $qargs += @('-k', $KeyLayout)
}

# 绝对坐标指针设备（usb-tablet）：
#   PS/2 鼠标报的是相对位移，RDP 客户端会把触控板的绝对手势折算成
#   相对增量并叠加指针加速，结果就是"只能上下动、还乱飘"。
#   usb-tablet 让 QEMU 前端把宿主指针的绝对位置直接换算进 guest 坐标，
#   链路里不再有相对增量累积，触控板可以正常拖拽。
#   它挂在独立 xHCI 控制器上，不影响 -UsbDisk / -UsbOnly 的存储控制器。
if (-not $NoTablet) {
    $qargs += @('-device','qemu-xhci,id=xhci-tab')
    $qargs += @('-device','usb-tablet,bus=xhci-tab.0')
}
if ($serialLog) {
    $qargs += @('-serial',"file:$($serialLog -replace '\\','/')")
}
# AC'97 声卡：
#   交互模式用 SDL 的 winmm 后端（Windows waveOut，兼容性比
#   DirectSound 更好）；自动化模式用 SDL dummy，保证 DMA 按真实
#   时间推进但不占用宿主音频设备。
if ($Headless) {
    $env:SDL_AUDIODRIVER = 'dummy'
} else {
    $env:SDL_AUDIODRIVER = 'winmm'
}
$qargs += @('-audiodev','sdl,id=snd0')
if ($Hell) {
    # 实体机常见 HDA；同时保留 e1000 网卡与 HPET/ACPI。
    $qargs += @('-device','intel-hda','-device','hda-duplex,audiodev=snd0')
    $qargs += @('-device','virtio-rng-pci')
} else {
    $qargs += @('-device','AC97,audiodev=snd0')
}

if ($Headless) {
    $qargs += @('-display','none','-monitor',("tcp:127.0.0.1:{0},server,nowait" -f $MonitorPort))
} else {
    $qargs += @('-display','gtk,zoom-to-fit=on')
}

# 地狱模式直接写盘（不走 snapshot），用来验证掉电/重启后的日志重放。
if (-not $Persist -and -not $Hell) {
    $qargs += '-snapshot'
}
if ($NoReboot) {
    $qargs += '-no-reboot'
}

$modeText = 'snapshot (changes discarded)'
if ($Persist) { $modeText = 'persistent' }
if ($Hell) {
    $modeText = "hell / persistent {0}GB sparse disk" -f $HellDiskGB
}

Write-Host ("Accel  : {0}" -f $Accel)
Write-Host ("Image  : {0}" -f $Image)
Write-Host ("Memory : {0} MB" -f $MemoryMB)
Write-Host ("Serial : {0}" -f ($(if ($serialLog) { $serialLog } else { '(none)' })))
Write-Host ("Mode   : {0}" -f $modeText)
Write-Host ("Input  : {0}" -f ($(if ($NoTablet) { 'PS/2 相对鼠标（需点窗口抓取，Ctrl+Alt+G 释放）' } else { 'usb-tablet 绝对坐标（RDP/触控板友好，无需抓取）' })))
Write-Host 'GUI: after login run  bootmode gui  then  reboot.'

& $qemu @qargs
