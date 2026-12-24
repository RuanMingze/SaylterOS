/* ============================================================
 * saylter_syscall.h - 内核与 ring3 用户程序共享的系统调用 ABI
 * ------------------------------------------------------------
 * 这个文件必须保持"纯 C + 固定布局"：内核和用户程序各自编译，
 * 不能依赖任何一方独有的类型或宏。
 *
 * int 0x80 调用约定：
 *   rax = 调用号
 *   rdi, rsi, rdx, r10, r8, r9 = 参数
 *   rax = 返回值（负值表示错误）
 * ============================================================ */

#ifndef SAYLTER_SYSCALL_H
#define SAYLTER_SYSCALL_H

#include <stdint.h>

enum {
    SYS_EXIT       = 0,
    SYS_WRITE      = 1,
    SYS_GETPID     = 2,
    SYS_YIELD      = 3,
    SYS_PUTCHAR    = 4,
    SYS_FB_MAP     = 5,   /* rdi = struct SaylterFbInfo *，返回 0 = 成功 */
    SYS_INPUT_POLL = 6,   /* 返回下一个按键字符，0 = 当前无输入 */
    SYS_CPU_FEATURES = 7, /* 返回 CPU_FEAT_* 位掩码 */
    SYS_SBRK       = 8,   /* rdi = 需要增加的字节数，返回旧 brk，-1 = 失败 */
    SYS_UPTIME_MS  = 9,   /* 返回系统启动以来的毫秒数（单调递增） */
    SYS_CFG_SET    = 10,  /* rdi = key, rsi = value；0 = 成功，-1 = 不支持 */
    SYS_CFG_GET    = 11,  /* rdi = key, rsi = out, rdx = cap；返回长度或 -1 */
    SYS_PROG_NAME  = 12,  /* rdi = out, rsi = cap；写入当前程序名，返回长度 */

    /* ---- 文件访问（Track 01：句柄按进程隔离） ----
     * 句柄号是进程私有命名空间：同样返回 0，两个进程各自指向
     * 自己的打开实例，读写偏移互不影响。句柄在进程退出时自动关闭。 */
    SYS_OPEN       = 13,  /* rdi = path, rsi = mode(0 只读 / 1 写入)，返回 fd 或负错误码 */
    SYS_READ       = 14,  /* rdi = fd, rsi = buf, rdx = len；返回读取字节数或负错误码 */
    SYS_WRITEFILE  = 15,  /* rdi = fd, rsi = buf, rdx = len；返回写入字节数或负错误码 */
    SYS_CLOSE      = 16,  /* rdi = fd；返回 0 或负错误码 */
    SYS_FSTAT      = 17,  /* rdi = fd, rsi = struct SaylterFileStat *；返回 0 或负错误码 */
    SYS_READDIR    = 18,  /* rdi = path, rsi = 数组, rdx = 容量；返回条数或负错误码 */
    SYS_SEEK       = 19,  /* rdi = fd, rsi = offset；返回新位置或负错误码 */

    /* ---- 进程间通信（Track 01：Ring3 服务化的地基） ----
     * 每个进程有一个固定深度的小邮箱，消息定长、拷贝传递，
     * 不共享指针。服务化之后，文件系统/网络服务就是靠它收请求。 */
    SYS_PORT_OPEN  = 20,  /* 启用当前进程的邮箱；返回端口号（等于 pid）或负错误码 */
    SYS_PORT_SEND  = 21,  /* rdi = 目标 pid, rsi = buf, rdx = len；0 = 成功 */
    SYS_PORT_RECV  = 22,  /* rdi = struct SaylterMsg *, rsi = 结构容量；1 = 收到，0 = 空 */
    SYS_CAP_GET    = 23,  /* 返回当前进程的能力位图 */

    /* ---- 块设备直通（Track 01：文件系统服务化） ----
     * 只有持有 CAP_BLK 的服务进程能直接读写原始扇区，普通程序仍然
     * 走 SYS_OPEN / SYS_READ 经 VFS。单次调用最多
     * SAYLTER_BLK_MAX_SECTORS 个扇区：文件系统服务自己分块，
     * 内核不会因为一次系统调用长时间占住 CPU。 */
    SYS_BLK_READ   = 24,  /* rdi = lba, rsi = buf, rdx = 扇区数；返回扇区数或负错误码 */
    SYS_BLK_WRITE  = 25,  /* rdi = lba, rsi = buf, rdx = 扇区数；返回扇区数或负错误码 */
    SYS_BLK_INFO   = 26,  /* rdi = struct SaylterBlkInfo *；0 = 成功 */

    /* ---- 块设备缓存落盘（Track 01：文件系统服务的提交点） ----
     * 文件系统服务在写完 FAT / 超级块 / 目录项之后调用，把设备
     * 写缓存刷到介质。与 SYS_BLK_WRITE 一样只对 CAP_BLK 开放。 */
    SYS_BLK_FLUSH  = 27,

    /* ---- 网络数据面（Track 01：网络栈下沉） ----
     * 网卡驱动留在内核（它要碰 MMIO 与 DMA 描述符环），协议栈搬到
     * ring3 服务。内核按协议号分发帧：ARP / ICMP / UDP 进服务队列，
     * TCP 仍由内核处理（HTTP 客户端依赖它），所以浏览器不受影响。
     *
     * 这组调用全部要求 SAYLTER_CAP_NET：
     *   SYS_NET_INFO  取 MAC / IP / 掩码 / 网关 / DNS
     *   SYS_NET_RECV  取一帧已经分发到服务的以太帧（0 = 暂无）
     *   SYS_NET_SEND  发送一整帧以太帧（服务自己完成 ARP + IP 封装）
     *   SYS_NET_MAC   只取 MAC（服务构造以太头用）
     */
    SYS_NET_INFO   = 28,
    SYS_NET_RECV   = 29,
    SYS_NET_SEND   = 30,
    SYS_NET_MAC    = 31,

    /* ---- 帧呈现（Track 01：图形合成服务化） ----
     * gui 把本帧的脏矩形列表交给 ring3 合成服务，服务用这条调用把
     * 后缓冲的对应区域提交到显存。rdi = int32[4] 数组（x,y,w,h），
     * rsi = 矩形数（<= SAYLTER_FB_RECT_MAX），rdx = 旧光标 x 与 y
     * 打包（-1 = 无旧光标）。要求 SAYLTER_CAP_GPU。 */
    SYS_FB_PRESENT = 32,

    /* ---- PE 图形应用窗口（Track 03：user32 子集的地基） ----
     * 一个 Windows PE 程序不直接碰帧缓冲：它向桌面申请一个窗口，
     * 桌面负责标题栏、层级、拖动与裁剪，程序只画内容区。
     *
     *   SYS_GUI_WIN_OPEN   rdi = struct SaylterWinOpen *，返回 1 = 成功
     *   SYS_GUI_DRAW       rdi = struct SaylterDraw *，返回 0 = 成功
     *   SYS_GUI_EVENT      rdi = struct SaylterGuiEvent *，1 = 取到，0 = 空
     *   SYS_GUI_STATE      rdi = struct SaylterWinState *，0 = 成功
     *   SYS_GUI_WIN_CLOSE  关闭自己的窗口，应用随后应退出消息循环
     *
     * 只有被桌面托管的进程才能调用这几条（窗口归属由内核登记，
     * 普通进程调用直接 EINVAL），所以不需要额外能力位。 */
    SYS_GUI_WIN_OPEN  = 33,
    SYS_GUI_DRAW      = 34,
    SYS_GUI_EVENT     = 35,
    SYS_GUI_STATE     = 36,
    SYS_GUI_WIN_CLOSE = 37,

    /* 光标形状：rdi = SAYLTER_CURSOR_*。应用只能选形状，
     * 像素与热区由桌面统一负责（越界值退回箭头）。 */
    SYS_GUI_CURSOR    = 38,

    /* ---- 离屏表面（Track 03：DX 式渲染） ----
     * 窗口内容区由内核分配一块物理内存表面，映射进应用地址空间；
     * 应用直接写像素，再用 SYS_WIN_COMMIT 提交脏区。桌面只把表面
     * 合成到 backbuffer，不再逐指令重放。
     *
     *   SYS_WIN_SURFACE  rdi = struct SaylterSurface *，返回 0 = 成功
     *   SYS_WIN_COMMIT   rdi = x, rsi = y, rdx = w, r10 = h，返回 0 = 成功
     *
     * 表面尺寸跟随窗口内容区：窗口被缩放或最大化后，应用需要重新
     * 调用 SYS_WIN_SURFACE 取得新尺寸的表面（旧表面由内核回收）。
     * 调用过 SYS_WIN_SURFACE 的进程不再收到 SAYLTER_GUI_EV_PAINT
     * 指令流，两种渲染模式互斥，避免同一块区域被画两遍。 */
    SYS_WIN_SURFACE   = 39,
    SYS_WIN_COMMIT    = 40,

    /* ---- 系统文本渲染（Track 03：应用不自带字模） ----
     * 应用的文字由内核用桌面同一套矢量字体渲染，避免"应用点阵
     * 字体 vs 桌面矢量字体"两套观感。语义对应 Windows 的
     * GDI TextOut：应用只给字符串、位置、字号与对齐方式。
     *
     *   SYS_TEXT_DRAW  rdi = struct SaylterTextDraw *，返回 0 = 成功
     *
     * 有离屏表面（DX 式）时直接渲染进表面；仍走指令流时渲染到
     * 桌面 backbuffer 的窗口内容区，两种模式都能用。 */
    SYS_TEXT_DRAW     = 41,

    /* ------------------------------------------------------------
     * SGDS：Saylter Graphics Display Subsystem
     * ------------------------------------------------------------
     * 规格与结构体见 src/include/sgds.h 与 docs/sgds.md。
     * 号段 48-63 归 SGDS 所有，42-47 预留给其它子系统，不得挪用。
     *
     *   SYS_SGDS_QUERY          rdi = struct sgds_query *     返回 0
     *   SYS_SGDS_DEVICE_OPEN    rdi = struct sgds_device_open *
     *   SYS_SGDS_DEVICE_CLOSE   rdi = device 句柄
     *   SYS_SGDS_CONTEXT_CREATE rdi = struct sgds_context_desc *
     *   SYS_SGDS_CONTEXT_DESTROY rdi = context 句柄
     *   SYS_SGDS_ALLOC          rdi = struct sgds_alloc_desc *
     *   SYS_SGDS_FREE           rdi = allocation 句柄
     *   SYS_SGDS_QUEUE_CREATE   rdi = struct sgds_queue_desc *
     *   SYS_SGDS_QUEUE_DESTROY  rdi = queue 句柄
     *   SYS_SGDS_SUBMIT         rdi = struct sgds_submit *     返回围栏值
     *   SYS_SGDS_FENCE_WAIT     rdi = struct sgds_fence_wait *
     *   SYS_SGDS_SCANOUT_BIND   rdi = struct sgds_scanout_bind *
     *   SYS_SGDS_FLIP           rdi = struct sgds_flip *
     *   SYS_SGDS_STATUS         rdi = struct sgds_status *     返回 0
     *   SYS_SGDS_RESET          rdi = 引擎掩码, rsi = 标志
     *
     * 能力要求：提交与资源类要 CAP_GPU；SCANOUT_BIND 与 RESET
     * 额外要 CAP_ADMIN（改扫描输出等于抢屏幕，属于权限问题）。
     *
     * 当前实现状态：48..62 全部可用。提交路径的语义校验在内核
     * sgds_core.c 里，内核内置客户端（桌面合成器）走同一套函数，
     * 不再另写一份。 */
    SYS_SGDS_QUERY           = 48,
    SYS_SGDS_DEVICE_OPEN     = 49,
    SYS_SGDS_DEVICE_CLOSE    = 50,
    SYS_SGDS_CONTEXT_CREATE  = 51,
    SYS_SGDS_CONTEXT_DESTROY = 52,
    SYS_SGDS_ALLOC           = 53,
    SYS_SGDS_FREE            = 54,
    SYS_SGDS_QUEUE_CREATE    = 55,
    SYS_SGDS_QUEUE_DESTROY   = 56,
    SYS_SGDS_SUBMIT          = 57,
    SYS_SGDS_FENCE_WAIT      = 58,
    SYS_SGDS_SCANOUT_BIND    = 59,
    SYS_SGDS_FLIP            = 60,
    SYS_SGDS_STATUS          = 61,
    SYS_SGDS_RESET           = 62,
    SYS_SGDS_RESERVED        = 63,

    /* ------------------------------------------------------------
     * Slyz3 ring3 运行时（64 起）
     * ------------------------------------------------------------
     * SLYZ v3 解释器不再跑在内核里：每个 .slyz 应用是一个独立 ring3
     * 进程（slyzrun），解释器随进程一起加载，宿主能力全部经这批调用
     * 进内核。这样应用的死循环由定时器时间片抢占，崩溃只杀自己，
     * 内核不再为任何一个脚本帧负责。
     *
     * 约定与 SYS_GUI_* 一致：结构体定长、参数只走标量或用户态指针，
     * 内核按 sizeof 校验后整块拷入内核栈，绝不直接解引用用户指针。
     *
     * 号段划分：
     *   64-73   文本输出与窗口/表面/文字/事件（显示主干）
     *   74-77   图片（BMP/PNG 解码仍在内核，进程只拿句柄）
     *   78-83   配置与时间
     *   84-88   音频
     *   89-93   声明式界面（markup/style/present）
     *   94      系统信息快照
     *   95-98   通知系统（T2）
     *   99      故障注入（需 CAP_ADMIN）
     *   100-103 进程与桌面集成（exec / open / beep / proc）
     * ------------------------------------------------------------ */

    SYS_SLYZ_TEXT_OUT   = 64,  /* rdi=va, rsi=len, rdx=mode(0 标准/1 错误) */
    SYS_SLYZ_WIN_OPEN   = 65,  /* rdi=struct SaylterWinOpen *，返回 1 = 成功 */
    SYS_SLYZ_WIN_STATE  = 66,  /* rdi=struct SaylterWinState * */
    SYS_SLYZ_WIN_TITLE  = 67,  /* rdi=va, rsi=len */
    SYS_SLYZ_WIN_CLOSE  = 68,  /* 应用请求关闭自己的窗口 */
    SYS_SLYZ_SURFACE    = 69,  /* rdi=struct SaylterSurface * */
    SYS_SLYZ_COMMIT     = 70,  /* rdi=x, rsi=y, rdx=w, r10=h */
    SYS_SLYZ_TEXT_DRAW  = 71,  /* rdi=struct SaylterTextDraw * */
    SYS_SLYZ_EVENT      = 72,  /* rdi=struct SaylterGuiEvent *，1 取到 / 0 空 */
    SYS_SLYZ_FLUSH      = 73,  /* 本帧绘制结束：主动让出剩余时间片 */

    SYS_SLYZ_IMG_LOAD   = 74,  /* rdi=path, rsi=len -> 句柄 / 负错误码 */
    SYS_SLYZ_IMG_INFO   = 75,  /* rdi=handle, rsi=&w, rdx=&h -> 0 / 负 */
    SYS_SLYZ_IMG_DRAW   = 76,  /* rdi=handle, rsi=x, rdx=y, r10=w, r8=h */
    SYS_SLYZ_IMG_FREE   = 77,  /* rdi=handle */

    SYS_SLYZ_CFG_GET    = 78,  /* rdi=key, rsi=out, rdx=cap -> 长度 / 负 */
    SYS_SLYZ_CFG_SET    = 79,  /* rdi=key, rsi=value -> 0 / 负 */
    SYS_SLYZ_CFG_KEYS   = 80,  /* rdi=out, rsi=cap -> 数量；键名以 '\n' 分隔 */
    SYS_SLYZ_TIME_NOW   = 81,  /* -> Unix 秒 */
    SYS_SLYZ_TIME_LOCAL = 82,  /* rdi=int[7]：年月日时分秒星期 -> 0 / 负 */
    SYS_SLYZ_TIME_TEXT  = 83,  /* rdi=kind(0 时间/1 日期), rsi=out, rdx=cap */

    SYS_SLYZ_AUDIO_PLAY   = 84, /* rdi=path, rsi=len -> 0 / 负 */
    SYS_SLYZ_AUDIO_STOP   = 85,
    SYS_SLYZ_AUDIO_PAUSE  = 86, /* rdi=1 暂停 / 0 继续 */
    SYS_SLYZ_AUDIO_QUERY  = 87, /* rdi=0 状态 / 1 位置 / 2 时长 -> int */
    SYS_SLYZ_AUDIO_VOLUME = 88, /* rdi=音量 0..100；-1 = 只查询 */

    SYS_SLYZ_UI_MARKUP  = 89,  /* rdi=va, rsi=len -> 0 / 负 */
    SYS_SLYZ_UI_STYLE   = 90,  /* rdi=va, rsi=len -> 0 / 负 */
    SYS_SLYZ_UI_PRESENT = 91,  /* -> 本轮投递的事件条数；绘制在时间片内完成 */
    SYS_SLYZ_UI_SET     = 92,  /* rdi=控件 id, rsi=text, rdx=len -> 0 / 负 */
    SYS_SLYZ_UI_GET     = 93,  /* rdi=控件 id, rsi=out, rdx=cap -> 长度 / 负 */

    SYS_SLYZ_INFO       = 94,  /* rdi=key -> int，键值见 SLE_INFO_* */

    /* ---- 通知系统（T2） ----
     * 三个动作号对齐 Slyz API：send / cancel / list / action。
     * send 的请求体是定长结构：标题、正文、图标、图片、最多 3 个按钮、
     * 交付方式。超过 3 个按钮由内核直接拒绝（SAYLTER_EINVAL），
     * 不做静默截断；delivery=launch 时还要求应用在 applist.cfg 里
     * 有一条有效注册（.slyz 主程序 + .slyzu 卸载程序都存在）。 */
    SYS_SLYZ_NOTIFY_SEND    = 95,  /* rdi=struct SaylterNotifySend * -> id / 负 */
    SYS_SLYZ_NOTIFY_CANCEL  = 96,  /* rdi=id -> 1 已撤销 / 0 不存在 */
    SYS_SLYZ_NOTIFY_LIST    = 97,  /* rdi=out, rsi=cap, rdx=&count -> 条数 / 负 */
    SYS_SLYZ_NOTIFY_ACTION  = 98,  /* rdi=struct SaylterNotifyAction * -> 1 取到 / 0 空 */

    /* 故障注入：只有 CAP_ADMIN 能做。普通应用触发 STOP 码等于把整机
     * 打下去，这条调用绝不能对任意脚本开放。 */
    SYS_SLYZ_FAULT          = 99,  /* rdi=kind -> 不返回（成功注入后停机） */

    SYS_SLYZ_EXEC           = 100, /* rdi=cmdline, rsi=len -> 退出码 */
    SYS_SLYZ_OPEN           = 101, /* rdi=path, rsi=len -> 0 已转交桌面打开 */
    SYS_SLYZ_BEEP           = 102, /* rdi=频率, rsi=毫秒 */
    SYS_SLYZ_PROC           = 103, /* rdi=下标, rsi=字段 -> int，见 SLE_PROC_* */

    /* ------------------------------------------------------------
     * 文件系统（104 起）
     * ------------------------------------------------------------
     * 为什么不复用 SYS_OPEN/SYS_READ：脚本的 fs.* 是"整文件读写"，
     * 每次都要在用户态拼一遍 open/read/close 循环，而且删除、建目录、
     * 复制、移动在通用 syscall 里根本没有对应入口。这里按脚本语义
     * 开号，宿主实现直接调用内核 SlyzFS 桥接层 —— 与旧的内核态
     * 宿主走同一条路径，权限检查、目录项结构都只有一份。
     *
     * 路径一律是 (va, len) 形式，内核侧校验 NUL 结尾与长度上限。
     * ------------------------------------------------------------ */

    SYS_SLYZ_FS_READ    = 104, /* rdi=path, rsi=len, rdx=out, r10=cap -> 字节数 */
    SYS_SLYZ_FS_WRITE   = 105, /* rdi=path, rsi=len, rdx=text, r10=len -> 字节数 */
    SYS_SLYZ_FS_EXISTS  = 106, /* rdi=path, rsi=len -> 1 存在 / 0 不存在 */
    SYS_SLYZ_FS_LIST    = 107, /* rdi=path, rsi=len, rdx=out, r10=cap -> 字节数（'\n' 分隔） */
    SYS_SLYZ_FS_ENTRIES = 108, /* 同上，每行 "name\ttype\tsize" */
    SYS_SLYZ_FS_REMOVE  = 109, /* rdi=path, rsi=len -> 0 / 负 */
    SYS_SLYZ_FS_MKDIR   = 110, /* rdi=path, rsi=len -> 0 / 负 */
    SYS_SLYZ_FS_RMDIR   = 111, /* rdi=path, rsi=len -> 0 / 负 */
    SYS_SLYZ_FS_COPY    = 112, /* rdi=src, rsi=slen, rdx=dst, r10=dlen -> 字节数 */
    SYS_SLYZ_FS_MOVE    = 113, /* rdi=src, rsi=slen, rdx=dst, r10=dlen -> 0 / 负 */
    SYS_SLYZ_FS_STAT    = 114, /* rdi=path, rsi=len, rdx=int32[5] -> 0 / 负 */
    SYS_SLYZ_IMG_DRAW_CIRCLE = 115, /* rdi=handle, rsi=cx, rdx=cy, r10=radius */
    SYS_SLYZ_UI_SHOW    = 116, /* rdi=id, rsi=id_len, rdx=on -> 0 / 负 */
    SYS_SLYZ_UI_VALUE   = 117, /* rdi=id, rsi=id_len, rdx=value -> 0 / 负 */
    /* rdi=槽位（SLE_THEME_*）-> 0xRRGGBB；未知槽位返回 -1。
     * ring3 应用拿不到内核的调色板，"没有这条调用"的表现就是
     * ui.theme() 全部落空、主题色变 0，整窗渲染成黑色。 */
    SYS_SLYZ_THEME_GET  = 118,

    /* ---- 通知系统的补充动作（119..121） ----
     * 95..98 已经固定给 send / cancel / list / action 四个动作，
     * 而语言层的 count / read / remove 是三条不同语义的独立动作：
     *   count  只读一条计数，不该为了它去循环调 list；
     *   read   改已读位，与"删除"完全是两件事；
     *   remove 才是删除。
     * 把 read 硬塞进 cancel 会让"标记已读"把通知删掉——这种语义
     * 混淆比多占三个号段贵得多。 */
    SYS_SLYZ_NOTIFY_COUNT  = 119, /* -> 通知总数 */
    SYS_SLYZ_NOTIFY_READ   = 120, /* rdi=id -> 1 已标记 / 0 不存在 */
    SYS_SLYZ_NOTIFY_REMOVE = 121  /* rdi=id -> 1 已删除 / 0 不存在 */
};


#define SAYLTER_FB_RECT_MAX 64

/* 能力位：服务启动时声明，越权调用直接 EPERM。
 * 内核不信任进程自报的身份，能力只由创建者授予。 */
#define SAYLTER_CAP_FS     (1u << 0)   /* 文件读写 */
#define SAYLTER_CAP_NET    (1u << 1)   /* 网络 */
#define SAYLTER_CAP_GPU    (1u << 2)   /* 图形/帧缓冲 */
#define SAYLTER_CAP_ADMIN  (1u << 3)   /* 用户/权限/卷管理 */
#define SAYLTER_CAP_BLK    (1u << 4)   /* 原始块设备读写（仅文件系统服务） */
#define SAYLTER_CAP_ALL    0xFFFFFFFFu

/* 单条消息负载字节数。512 是文件系统协议（struct SvcMsg）与
 * 一次 512 字节文件数据块的上限：邮箱不做流式传输，服务化之后
 * 每次往返搬运的数据量必须与页缓存块大小同量级，否则读一个
 * 1KB 块要拆成十几次系统调用，GUI 加载字体会明显卡顿。 */
#define SAYLTER_MSG_BYTES  512

/* ============================================================
 * 错误码
 * ------------------------------------------------------------
 * 所有返回 uint64_t 的调用用"负值"表示失败。最后一个参数是
 * 错误码的减号形式，用户程序按 -ret 取码即可。
 * ============================================================ */

#define SAYLTER_EINVAL   (-1)   /* 参数非法 / 路径不合法 */
#define SAYLTER_ENOENT   (-2)   /* 文件或目录不存在 */
#define SAYLTER_EBADF    (-3)   /* 句柄无效 / 已关闭 */
#define SAYLTER_EACCES   (-4)   /* 打开模式不允许该操作 */
#define SAYLTER_ENOSPC   (-5)   /* 句柄表、磁盘或配额耗尽 */
#define SAYLTER_EIO      (-6)   /* 底层 I/O 失败 */
#define SAYLTER_ENOTDIR  (-7)   /* 目标不是目录 */
#define SAYLTER_EPERM    (-8)   /* 进程缺少对应能力 */
#define SAYLTER_ETIMEDOUT (-9)  /* 服务未在约定时间内回复（超时 / 已崩溃） */
#define SAYLTER_EBUSY    (-10)  /* 资源忙：提交环满 / 对象仍被引用 */

/* 打开模式 */
#define SAYLTER_O_RDONLY 0u
#define SAYLTER_O_WRONLY 1u

/* 目录项类型 */
#define SAYLTER_TYPE_FILE 1u
#define SAYLTER_TYPE_DIR  2u

/* SYS_FSTAT 返回结构：只暴露用户程序真正需要的字段。 */
struct SaylterFileStat {
    uint32_t size;      /* 文件字节数 */
    uint32_t mode;      /* 权限位（0o755 这种） */
    uint32_t type;      /* SAYLTER_TYPE_* */
    uint32_t mtime;     /* 修改时间戳（秒） */
    char     name[64];  /* 文件名（不含路径） */
};

/* SYS_READDIR 的数组元素。name 超长时截断并以 NUL 结尾。 */
struct SaylterDirEntry {
    uint32_t type;
    uint32_t size;
    uint32_t mtime;
    uint32_t mode;
    uint32_t uid;
    uint32_t gid;
    char     name[96];
};

/* SYS_PORT_RECV 的收件结构：发送者 pid + 实际长度 + 定长负载。 */
struct SaylterMsg {
    uint32_t from;
    uint32_t len;
    uint8_t  data[SAYLTER_MSG_BYTES];
};

/* 块设备参数。扇区大小固定 512：ATA PIO / AHCI / NVMe 三套后端
 * 都按 512 字节逻辑扇区暴露给上层，文件系统服务据此分块。 */
#define SAYLTER_BLK_SECTOR      512u
#define SAYLTER_BLK_MAX_SECTORS 64u

struct SaylterBlkInfo {
    uint64_t sectors;       /* 设备总扇区数 */
    uint32_t sector_size;   /* 固定 512 */
    uint32_t read_only;     /* 1 = 介质只读 */
    uint32_t max_sectors;   /* 单次系统调用可传的上限 */
    uint32_t present;       /* 1 = 块设备可用 */
};

/* 网络配置快照（SYS_NET_INFO）。IPv4 地址统一为主机字节序，
 * 与内核 net.h 的约定一致，服务不需要自己做字节序转换。 */
struct SaylterNetInfo {
    uint32_t ip;
    uint32_t netmask;
    uint32_t gateway;
    uint32_t dns;
    uint32_t mtu;
    uint8_t  mac[6];
    uint8_t  present;
    uint8_t  link_up;
};

#define SAYLTER_NET_FRAME_MAX 1536u

/* SYS_CPU_FEATURES 返回位。用户程序据此选择 SSE4.2 / SSE3 / 标量实现。 */
#define CPU_FEAT_SSE    (1u << 0)
#define CPU_FEAT_SSE2   (1u << 1)
#define CPU_FEAT_SSE3   (1u << 2)
#define CPU_FEAT_SSSE3  (1u << 3)
#define CPU_FEAT_SSE41  (1u << 4)
#define CPU_FEAT_SSE42  (1u << 5)
#define CPU_FEAT_AVX    (1u << 6)

/* 最高可用代数：6=SSE4.2 ... 1=SSE，0=标量 */
static inline int saylter_sse_level(uint32_t f) {
    if (f & CPU_FEAT_SSE42) return 6;
    if (f & CPU_FEAT_SSE41) return 5;
    if (f & CPU_FEAT_SSSE3) return 4;
    if (f & CPU_FEAT_SSE3)  return 3;
    if (f & CPU_FEAT_SSE2)  return 2;
    if (f & CPU_FEAT_SSE)   return 1;
    return 0;
}

/* ============================================================
 * Windows PE 运行时契约（内核 PE 加载器 ↔ peruntime.dll）
 * ------------------------------------------------------------
 * 这几条不是系统调用，而是两边必须一致的布局约定。放进共享头文件
 * 是为了避免"加载器按 32 项分配、shim 按 64 项索引"这种只会在
 * 运行时才暴露的错位。
 *
 *   TEB + 0x58   ThreadLocalStoragePointer → SAYLTER_PE_TLS_SLOTS 项的
 *                uint64 数组，每线程一份；peruntime 的 TlsAlloc /
 *                TlsGetValue / TlsSetValue / TlsFree 直接读写它。
 *   TEB + 0x68   LastErrorValue，GetLastError / SetLastError 的后端。
 *
 * 与真实 Win64 TEB 的字段偏移完全一致，所以将来把 .NET 或 COM 的
 * 运行库塞进来时，它们按 Windows 布局读 TEB 也能读对。
 * ============================================================ */

/* 每线程可用的 TLS 索引数。Windows 保证 TLS_MINIMUM_AVAILABLE = 64，
 * ucrt 自己只用其中 1~2 项，其余留给程序。 */
#define SAYLTER_PE_TLS_SLOTS 64

/* ============================================================
 * PE 图形应用（SYS_GUI_*）
 * ------------------------------------------------------------
 * 布局必须与 peruntime.dll 里的 user32 实现逐字节一致：这里全部
 * 用定长整数，不留编译器填充的余地（字符串区显式定长）。
 * ============================================================ */

#define SAYLTER_GUI_TITLE_MAX 64
#define SAYLTER_GUI_TEXT_MAX  120

/* SYS_GUI_WIN_OPEN 的入参：期望的内容区尺寸与窗口标题。 */
struct SaylterWinOpen {
    uint32_t width;
    uint32_t height;
    char     title[SAYLTER_GUI_TITLE_MAX];
};

/* SYS_GUI_STATE 的出参：内容区尺寸、是否被用户点了关闭、是否聚焦。 */
struct SaylterWinState {
    int32_t  width;
    int32_t  height;
    uint32_t closing;
    uint32_t focused;
};

/* SYS_GUI_DRAW 的绘图指令。LINE 用 (x,y) 起点与 (w,h) 终点；
 * 其余 op 用 (x,y,w,h) 描述矩形。color 为 0x00RRGGBB。 */
#define SAYLTER_DRAW_FILL   1
#define SAYLTER_DRAW_FRAME  2
#define SAYLTER_DRAW_LINE   3
#define SAYLTER_DRAW_TEXT   4

struct SaylterDraw {
    uint32_t op;
    int32_t  x;
    int32_t  y;
    int32_t  w;
    int32_t  h;
    uint32_t color;
    uint32_t text_len;
    char     text[SAYLTER_GUI_TEXT_MAX];
};

/* SYS_GUI_EVENT 的事件类型。a/b/c 的含义按类型解释。 */
#define SAYLTER_GUI_EV_PAINT   1   /* 内容区需要重画（每帧一次） */
#define SAYLTER_GUI_EV_CLOSE   2   /* 用户点了标题栏关闭按钮 */
#define SAYLTER_GUI_EV_BUTTON  3   /* a = 1 按下 / 0 抬起, b = x, c = y */
#define SAYLTER_GUI_EV_MOUSE   4   /* a = x, b = y, c = 是否按住 */
#define SAYLTER_GUI_EV_KEY     5   /* a = ASCII 字符（<0x20 为控制键） */
#define SAYLTER_GUI_EV_WHEEL   6   /* a = 滚轮增量（正 = 向上） */
#define SAYLTER_GUI_EV_RESIZE  7   /* a = 新内容区宽, b = 高 */
#define SAYLTER_GUI_EV_RBUTTON 8   /* a = 1 按下 / 0 抬起, b = x, c = y */
#define SAYLTER_GUI_EV_MOVE    9   /* a = x, b = y, c = 是否按住 */

/* 通知按钮点击：a = 通知 id, b = 按钮索引, c = 保留。
 *
 * 这条事件由内核在用户点按钮时直接推进应用的事件队列——不是应用
 * 去轮询的动作，也不是"下次启动再看"的落盘记录。应用的事件循环
 * 把它分发给 notify.hook 绑定的处理函数，语义等价于 Windows 的
 * Toast 激活回调。 */
#define SAYLTER_GUI_EV_NOTIFY 10

/* 光标形状编号（与内核 GUI_CURSOR_* 一一对应） */
#define SAYLTER_CURSOR_ARROW 0
#define SAYLTER_CURSOR_IBEAM 1
#define SAYLTER_CURSOR_HAND  2
#define SAYLTER_CURSOR_WAIT  3
#define SAYLTER_CURSOR_CROSS 4

struct SaylterGuiEvent {
    uint32_t type;
    int32_t  a;
    int32_t  b;
    int32_t  c;
};

/* ============================================================
 * 离屏表面（SYS_WIN_SURFACE）
 * ------------------------------------------------------------
 * 表面像素格式固定 0xAARRGGBB（与 backbuffer 一致），alpha 字节
 * 当前不参与合成（表面被视为不透明），保留给后续圆角/阴影窗口。
 * pitch 恒等于 width * 4，应用按行步进写即可。
 * ============================================================ */

struct SaylterSurface {
    uint64_t va;        /* 表面在当前进程中的虚拟地址（写入起点） */
    uint32_t width;     /* 像素宽 */
    uint32_t height;    /* 像素高 */
    uint32_t pitch;     /* 每行字节数 = width * 4 */
    uint32_t flags;     /* 保留，必须为 0 */
};

/* ============================================================
 * 系统文本渲染（SYS_TEXT_DRAW）
 * ------------------------------------------------------------
 * 单元格语义与桌面一致：cell_w x cell_h 是一个字符的排版格，
 * 字形在格内居中。cell_w/cell_h 为 0 时用桌面默认的 16x32。
 * align：0 左对齐 / 1 居中 / 2 右对齐；max_w <= 0 表示一直排到
 * 表面右边界。文本超宽时内核按字符截断并以 "..." 结尾，
 * 应用不需要自己算宽度。
 * ============================================================ */

struct SaylterTextDraw {
    int32_t  x;          /* 相对内容区左上角 */
    int32_t  y;
    uint32_t color;      /* 0x00RRGGBB */
    uint32_t cell_w;     /* 字符格宽，0 = 16 */
    uint32_t cell_h;     /* 字符格高，0 = 32 */
    int32_t  align;      /* 0 左 / 1 中 / 2 右 */
    int32_t  max_w;      /* 排版宽度，<= 0 = 到表面右边界 */
    uint32_t text_len;   /* 有效字节数（不含结尾 NUL） */
    char     text[SAYLTER_GUI_TEXT_MAX];
};

/* SYS_FB_MAP 的返回结构。内核写入用户地址空间，用户程序只读。 */
struct SaylterFbInfo {
    uint64_t va;        /* 帧缓冲在当前进程中的用户虚拟地址 */
    uint64_t size;      /* 映射大小（字节，页对齐） */
    uint32_t width;
    uint32_t height;
    uint32_t pitch;     /* 每行字节数 */
    uint32_t bpp;
};

/* ============================================================
 * Slyz3 ring3 运行时（SYS_SLYZ_*）
 * ------------------------------------------------------------
 * 解释器搬进用户态之后，宿主能力必须有一条明确的边界。这里的
 * 结构体就是那条边界上的一切：全部定长、全部显式宽度，内核侧
 * 用 sizeof 与保留字段校验后才整块拷进内核栈。
 *
 * 窗口、表面、文字、事件四个结构体直接复用 SYS_GUI_* 的那一套
 * （SaylterWinOpen / SaylterSurface / SaylterTextDraw /
 * SaylterGuiEvent）：同一个桌面、同一套合成路径，Slyz 应用与
 * ring3 PE 应用看到的行为必须一致，不允许两套语义。
 * ============================================================ */

/* 通知系统的结构体与字段上限单独放在 slyz_notify_abi.h：
 * Windows 的 <sys/stat.h> 会把 SYS_OPEN / SYS_READ 定义成宏，
 * 和本文件的 enum 撞名。命令行宿主只需要通知 ABI，不需要调用号表，
 * 拆开之后它们可以安全地同时包含平台头。 */
#include "slyz_notify_abi.h"

/* SYS_SLYZ_UI_PRESENT 的事件出参。声明式界面的输入（点击/按键/值变更）
 * 不带鼠标坐标，只需要"哪个控件、什么动作"，所以 id 用定长字符数组。
 * 一次 present 最多带出一个事件，应用下一帧继续取（与旧 ui.present
 * 的返回语义一致）。 */
#define SAYLTER_UI_EV_ID_MAX 32

struct SaylterUiEvent {
    uint32_t type;                        /* SLYZUI_EV_* */
    int32_t  code;                        /* 按键码或值 */
    char     id[SAYLTER_UI_EV_ID_MAX];
};

/* ============================================================
 * Slyz3 解释器进程的启动参数块
 * ------------------------------------------------------------
 * 内核在创建 slyzrun 进程之后、进入用户态之前，把这块结构写在
 * 固定的一页用户地址上（USER_BASE + 16MB），解释器启动时直接读它。
 *
 * 为什么用固定地址而不是栈传参：栈顶在 USER_BASE + 8MB，镜像与
 * 堆的布局都不适合在启动瞬间再算一次偏移；固定地址只依赖常量，
 * 内核与用户态两侧不可能对不上。
 *
 * 16MB 这个位置不与任何一块区域重叠：
 *   0..8MB    解释器镜像
 *   8MB-64KB  用户栈
 *   16MB      本参数块
 *   32MB+     用户堆（SYS_SBRK）
 * ============================================================ */

#define SAYLTER_SLYZ_ARGS_VA    0x0000400010000000ull
#define SAYLTER_SLYZ_ARGS_MAGIC 0x534C5A33u   /* "SLZ3" */
#define SAYLTER_SLYZ_ARGS_VERSION 2u
#define SAYLTER_SLYZ_PATH_MAX   128
#define SAYLTER_SLYZ_ARG_MAX    64

struct SaylterSlyzRunArgs {
    uint32_t magic;
    uint32_t version;
    uint32_t win;          /* 绑定的桌面窗口号；headless 应用为 0xFFFFFFFF */
    uint32_t pid;          /* 内核登记的进程号（诊断用） */
    uint32_t gui;          /* 1 = 图形会话 */
    uint32_t reserved;
    char     path[SAYLTER_SLYZ_PATH_MAX];
    /* 启动参数。通知的 launch 档靠它把 "notify:<id>:<button>" 交给
     * 应用，让"读到参数"与"启动后查 pendingActions 队列"两条路都
     * 成立——任意一条失效都不会丢事件。
     *
     * 版本 1 的镜像没有这个字段，解释器按 version 判断是否存在；
     * 新增字段放在末尾，旧解释器读 version=1 的参数块时不越界。 */
    char     arg[SAYLTER_SLYZ_ARG_MAX];
};

#endif /* SAYLTER_SYSCALL_H */
