# Pro 版说明

> **一句话：Pro 是给"内网服务器 + 高级运维"准备的 SaylterOS。**
>
> 它保留 Home 的完整桌面，同时提供两项 Home 没有的能力：**WebDAV 文件共享** 与 **远程控制**。版本号是 `0.3-RC-pro`，与 Home（`0.3-RC-home`）、Mini（`0.3-RC-mini`）彼此独立。

当前版本为 v0.3 RC。Pro 的镜像、安装器与 Home 使用同一套构建流程，登录后通过 `webdav`、`remote` 两个命令启用对应服务。两项服务都只建议在**可信内网**或 **VPN** 中使用。

---

## 一、Pro 和 Home、Mini 有什么区别

| 对比项 | Home 完整版 | Pro 版 | Mini 版 |
|---|---|---|---|
| 版本号 | `0.3-RC-home` | `0.3-RC-pro` | `0.3-RC-mini` |
| 桌面 | 完整桌面 | 完整桌面 | 无任务栏/开始菜单，窗口全屏 |
| WebDAV 文件共享 | 无 | **有**，默认端口 8080 | 无 |
| 远程控制（画面/鼠标/键盘） | 无 | **有**，默认端口 8443，默认关闭 | 无 |
| 适合人群 | 日常体验、办公、上网 | 内网服务器、Nas 式文件共享、远程运维 | 嵌入式设备、触控一体机 |
| 下载文件 | `saylter-ide.img` / `saylter-installer.iso` | 同名文件（Pro 构建） | `saylter-mini.img` |

Pro 不是"另一个内核"。它和 Home 共用引导链、内核、SlyzFS、图形桌面与网络栈，区别在用户态服务与默认配置。

---

## 二、下载与启动 Pro

### 准备

1. 一台 64 位 Windows 电脑；
2. 已开启虚拟化（参考 [开启虚拟化](Enable-Virtualization)）；
3. 已安装 QEMU（参考 [安装 QEMU（Windows）](Install-QEMU-On-Windows)）；
4. 从发布页下载 Pro 构建的 `saylter-ide.img`（直接启动）或 `saylter-installer.iso`（安装到虚拟硬盘）。

把镜像放进一个**纯英文、无空格**的目录，例如 `D:\SaylterOS\`。

### 用 QEMU 启动

在镜像所在目录打开 PowerShell：

```powershell
qemu-system-x86_64.exe -machine pc -cpu qemu64 -smp 3 -m 512 -boot c `
  -drive format=raw,file=saylter-ide.img,if=ide `
  -device e1000,netdev=n0 -netdev user,id=n0 `
  -display gtk,zoom-to-fit=on
```

如果要用 Windows 客户端或浏览器从宿主机访问 Pro 的服务，需要把端口转发出来。例如：

```powershell
qemu-system-x86_64.exe -machine pc -cpu qemu64 -smp 3 -m 512 -boot c `
  -drive format=raw,file=saylter-ide.img,if=ide `
  -device e1000,netdev=n0 `
  -netdev user,id=n0,hostfwd=tcp::18080-:8080,hostfwd=tcp::18443-:8443 `
  -display gtk,zoom-to-fit=on
```

上面的命令把虚拟机的 8080 映射到宿主机的 18080，把 8443 映射到 18443。宿主机访问时用 `127.0.0.1:18080` / `127.0.0.1:18443`；同一局域网的其他电脑访问时，用宿主机的 IP 加上这两个端口。

### 第一次登录

1. 开机后是文字界面，提示 `SaylterOS login:`；
2. 输入 `root`，密码为空，直接回车；
3. 输入 `bootmode gui`，回车；
4. 输入 `reboot`，回车；
5. 重启后进入图形登录页，再次用 `root` 登录即可看到桌面。

> Pro 的两项服务都要求 root 权限，请在 TTY 或桌面终端中使用 root 账户。

---

## 三、功能一：WebDAV 文件共享

WebDAV 让你把 Pro 的目录像网络磁盘一样挂到 Windows 资源管理器里。

### 3.1 先设置 root 密码

WebDAV 使用 Basic Auth，**拒绝空密码账户**。所以在启用之前，先在终端执行：

```text
passwd root
```

按提示输入两次新密码。这个密码就是之后 Windows 连接时使用的密码。

### 3.2 启动服务

默认配置位于 `etc\webdav.cfg`：

```ini
enabled=1
port=8080
share=srv\webdav
```

常用命令：

```text
webdav status     # 查看运行状态、pid、端口、共享目录
webdav start      # 启动
webdav stop       # 停止
webdav restart    # 重启
```

`enabled=1` 时开机会自动启动；改成 `0` 后重启就不再自动启动。

### 3.3 放文件

共享目录是 `srv\webdav`。把要共享的文件放进这个目录，例如：

```text
srv\webdav\notes.txt
srv\webdav\photos\
```

WebDAV 只能访问这个子树，不能读取 `etc\shadow`、系统目录或用户主目录。

### 3.4 在 Windows 上连接

**方法一：映射网络驱动器（推荐）**

1. 打开"此电脑"；
2. 右键"此电脑"或空白处，选择"映射网络驱动器"；
3. 驱动器选一个未使用的字母，例如 `Z:`；
4. 文件夹填入：

```text
http://127.0.0.1:18080/
```

如果是局域网内另一台电脑，把 `127.0.0.1` 换成运行 QEMU 的宿主机 IP，端口仍然是映射出来的 `18080`。

5. 勾选"使用其他凭据连接"，点击"完成"；
6. 用户名输入 `root`，密码输入第 3.1 步设置的口令。

**方法二：浏览器直接打开**

在浏览器地址栏输入：

```text
http://127.0.0.1:18080/
```

浏览器会弹出用户名/密码框，输入 `root` 与刚才设置的口令即可浏览目录。

### 3.5 支持的操

- 浏览目录（PROPFIND）
- 下载文件（GET）
- 上传/覆盖文件（PUT）
- 新建目录（MKCOL）
- 删除文件/目录（DELETE）
- 重命名/移动（MOVE）
- 复制（COPY）
- 文件锁（LOCK / UNLOCK）

### 3.6 安全提醒

- WebDAV 当前是 **HTTP + Basic Auth**，密码在局域网内是明文传输的；
- 只建议在**可信内网**或 **VPN** 中使用；
- 不要把 8080 直接暴露到公网；
- 如果必须跨公网，请在前面加一层 HTTPS 反向代理。

---

## 四、功能二：远程控制

远程控制让你在 Windows 上看到 Pro 的画面，并用鼠标键盘操作它。传输使用 **TLS 1.3 PSK**，网络上看不到明文画面或输入。

### 4.1 默认关闭

出于安全考虑，远程控制默认关闭。开机日志会显示：

```text
[Remote] disabled by default (etc\remote.cfg)
```

只有手动启用后才会监听 8443。

### 4.2 启用并获取配对码

在 Pro 的终端（TTY 或桌面终端）执行：

```text
remote enable
```

命令会做四件事：

1. 生成 32 字节配对密钥（如果 `etc\remote.key` 不存在）；
2. 把 `etc\remote.cfg` 写成 `enabled=1`；
3. 启动 Ring3 被控端 `rcd`；
4. 在屏幕上打印配对码。

配对码是 64 个十六进制字符，例如：

```text
remote: pairing key (paste into the Windows client):
  00112233445566778899aabbccddeeff00112233445566778899aabbccddeeff
```

> 上面的示例只是格式演示。请使用 `remote enable` 现场生成的值。

### 4.3 在 Windows 上连接

1. 找到 Pro 构建附带的 `RuanftrixRemote.exe`；
2. 双击运行，出现深色自绘窗口；
3. "被控端地址"填入：

```text
127.0.0.1:18443
```

如果 Pro 直接运行在局域网内的实体机上，则填该机器的 IP 与端口 8443。

4. "配对密钥"粘贴上一步的 64 位配对码；
5. 点击"连接"；
6. 状态变为"已连接"后，右侧出现 Pro 的画面；
7. 在画面区域点击一下，让键盘焦点进入画面，然后就可以用鼠标和键盘操作。

### 4.4 画面与操作说明

- 画面固定为 1280×720，按比例居中显示；
- 鼠标：左键/右键/中键/滚轮；
- 键盘：字母、数字、方向键、功能键、Ctrl/Alt/Shift 组合键；
- 底部状态栏显示延迟、帧率与流量；
- 顶部标题栏可拖动窗口，右上角按钮可最小化/关闭；
- 所有提示都显示在窗口内，不使用系统弹窗。

### 4.5 断开与踢出

- 客户端点击"断开连接"即可主动断开；
- 被控端执行 `remote kickall` 会立即断开当前所有远程会话；
- 被控端执行 `remote disable` 会停止服务并写回 `enabled=0`，下次开机不再自动启动；
- 更换配对码使用 `remote rotate-key`，旧客户端会立即失效。

### 4.6 其他命令

```text
remote status        # 查看运行状态、pid、端口、enabled
remote start         # 启动（要求已有配对密钥）
remote stop          # 停止
remote restart       # 重启
remote key           # 重新显示当前配对码
remote rotate-key    # 轮换配对密钥并重启
```

### 4.7 安全提醒

- 配对码等同于被控端控制权，不要发到公开群聊或截图外传；
- 默认只允许**一个**控制端，已有会话时新连接不会被接受；
- 服务只支持本项目的 Windows 客户端，不支持浏览器或其他远程桌面软件；
- 当前使用 TCP，不实现 UDP；弱网下会以重传保证画面完整，延迟可能上升；
- 建议只在**内网**或 **VPN** 中启用，用完执行 `remote disable`；
- 如果只是要观看、不需要操作，可把 `etc\remote.cfg` 里的 `allow_input` 改成 `0`。

---

## 五、Pro 的配置与文件位置

| 路径 | 作用 |
|---|---|
| `etc\webdav.cfg` | WebDAV 开关、端口、共享目录 |
| `etc\remote.cfg` | 远程控制开关、端口、是否允许输入、帧率上限 |
| `etc\remote.key` | 远程控制配对密钥（64 位十六进制，root 可读） |
| `srv\webdav\` | WebDAV 共享目录 |
| `system\apps\webdav.slyz3` | WebDAV 的 SlyzVM3 程序 |

修改配置后，用对应的 `restart` 命令让服务重新读取：

```text
webdav restart
remote restart
```

---

## 六、常见问题

### Q1：Windows 映射网络驱动器时提示"找不到网络路径"

先确认三件事：

1. Pro 里 `webdav status` 是否显示 running；
2. QEMU 是否带了 `hostfwd=tcp::18080-:8080`；
3. Windows 防火墙是否允许 QEMU 进程监听该端口。

### Q2：浏览器打开 WebDAV 一直要求输入密码

- 确认已经执行 `passwd root` 并设置了非空密码；
- 用户名区分大小写，必须是 `root`；
- 如果连续输错多次，等几秒再试。

### Q3：远程控制客户端提示"handshake failed"

按顺序检查：

1. Pro 里 `remote status` 是否 running；
2. 端口是否正确（QEMU 转发时客户端用 18443，直连时用 8443）；
3. 配对码是否完整 64 位，有没有多复制空格或换行；
4. 是否执行过 `remote rotate-key` 导致旧配对码失效。

### Q4：连接后画面不动

- 确认 Pro 已经进入图形桌面（TTY 文字界面也可以看，但画面变化很少）；
- 检查底部状态栏的帧率与延迟；
- 首次连接需要等待首帧，通常一到两秒。

### Q5：执行 `remote kickall` 后客户端没有断开

- 确认命令是在 Pro 的 root 终端里执行的；
- 查看 `remote status` 的输出；
- 客户端应显示"disconnected by remote kickall"。

### Q6：Pro 和 Home 可以互相替代吗

不完全。Pro 增加了服务端能力，但也意味着更多需要维护的配置。如果只是日常体验、办公、上网，用 Home 更简单；如果要在内网共享文件或远程运维，再用 Pro。

---

## 七、接下来可以看什么

- 想先熟悉桌面与登录：[桌面与常用应用](Desktop-Basics)、[第一次开机与登录](First-Boot-And-Login)
- 想了解网络：[网络与浏览器](Network-Basics)
- 想安装到虚拟硬盘：[安装到虚拟硬盘](Install-SaylterOS-To-Disk)
- 遇到启动问题：[故障排查](Troubleshooting)
- 想了解 Mini：[Mini 版说明](Mini-Edition)
