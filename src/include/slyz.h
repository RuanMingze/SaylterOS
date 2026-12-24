/* ============================================================
 * slyz.h - SLYZ 语言 v2 二进制格式与虚拟机指令集
 * ------------------------------------------------------------
 * 本头文件是编译器（tools/slyzc）、宿主运行时与内核虚拟机
 * （src/kernel/slyzvm.c）之间唯一的格式约定。任何一侧修改
 * 操作码或头部布局，都必须同步另一边，否则镜像会被拒绝执行。
 *
 * 设计原则：
 *   1. 位置无关：只有绝对偏移，读进内存即可执行，无重定位表。
 *   2. 定长操作数：所有多字节操作数固定宽度，便于逐条校验，
 *      宿主反汇编与内核解释器共用同一套解码逻辑。
 *   3. 显式校验：头部给出常量池与代码长度，FNV-1a 覆盖两者，
 *      任何截断或篡改都会在执行前被拒绝。
 *
 * 文件布局（全部小端）：
 *   offset 0   u8  magic[8]      "SLYZBIN\0"
 *   offset 8   u16 version       2
 *   offset 10  u16 flags         bit0 = 使用 GUI/窗口调用
 *   offset 12  u32 const_size    常量池字节数
 *   offset 16  u32 code_size     字节码字节数
 *   offset 20  u32 entry         入口在代码段内的偏移
 *   offset 24  u32 checksum      FNV-1a(const_pool || code)
 *   offset 28  u32 globals       全局变量槽数量
 *   offset 32  u32 stack_hint    建议值栈深度（编译期最大深度）
 *   offset 36  u32 source_size   源码字节数（仅用于诊断，可为 0）
 *   offset 40  u32 reserved0     必须为 0
 *   offset 44  u32 reserved1     必须为 0
 *   offset 48  const_pool        以 '\0' 结尾的字符串依次排列
 *   之后       code              字节码
 *
 * 值模型：
 *   运行时每个值占 8 字节载荷 + 1 字节类型标记（实现内部按
 *   结构体对齐）。整数为有符号 64 位；字符串与数组是引用计数
 *   堆对象；nil 表示"没有值"。
 * ============================================================ */

#ifndef SLYZ_FORMAT_H
#define SLYZ_FORMAT_H

#include <stdint.h>

/* ---------- 魔数与版本 ---------- */

#define SLYZ_MAGIC0 'S'
#define SLYZ_MAGIC1 'L'
#define SLYZ_MAGIC2 'Y'
#define SLYZ_MAGIC3 'Z'
#define SLYZ_MAGIC4 'B'
#define SLYZ_MAGIC5 'I'
#define SLYZ_MAGIC6 'N'
#define SLYZ_MAGIC7 0x00

#define SLYZ_VERSION       2
#define SLYZ_HEADER_SIZE   48

/* ---------- 头部字段偏移 ---------- */

#define SLYZ_HDR_VERSION   8
#define SLYZ_HDR_FLAGS     10
#define SLYZ_HDR_CONSTSIZE 12
#define SLYZ_HDR_CODESIZE  16
#define SLYZ_HDR_ENTRY     20
#define SLYZ_HDR_CHECKSUM  24
#define SLYZ_HDR_GLOBALS   28
#define SLYZ_HDR_STACKHINT 32
#define SLYZ_HDR_SRCSIZE   36
#define SLYZ_HDR_RESERVED0 40
#define SLYZ_HDR_RESERVED1 44

/* flags 位定义 */
#define SLYZ_FLAG_GUI      0x0001u

/* ---------- 值类型标记 ---------- */

#define SLYZ_T_NIL  0
#define SLYZ_T_INT  1
#define SLYZ_T_STR  2
#define SLYZ_T_ARR  3

/* ---------- 虚拟机限制 ----------
 * 常量池 64KB、代码 256KB 足够写出完整 GUI 应用，同时保证
 * 载入镜像时能用一次连续分配完成，不会在裸机上产生碎片。
 * 栈深 2048 个值 = 16KB 工作区，配合默认 64KB 任务配额。 */

#define SLYZ_MAX_CONST      (64 * 1024)
#define SLYZ_MAX_CODE       (256 * 1024)
#define SLYZ_MAX_FILE       (SLYZ_HEADER_SIZE + SLYZ_MAX_CONST + SLYZ_MAX_CODE)
#define SLYZ_MAX_GLOBALS    256
#define SLYZ_MAX_FRAMES     64
#define SLYZ_MAX_STACK      2048
#define SLYZ_MAX_STEPS      200000000u
#define SLYZ_HEAP_MIN       (16 * 1024)

/* ---------- 操作码 ----------
 * 无操作数的算术与栈操作占 0x00..0x1F；
 * 带 u32 操作数的跳转/变量/调用占 0x20..0x2F；
 * 系统调用占 0x30。
 *
 * 栈效果写作 (输入 -> 输出)。 */

#define SLE_OP_HALT       0x00u   /* () -> 结束执行 */
#define SLE_OP_NOP        0x01u
#define SLE_OP_POP        0x02u   /* (a) -> () */
#define SLE_OP_DUP        0x03u   /* (a) -> (a a) */
#define SLE_OP_SWAP       0x04u   /* (a b) -> (b a) */
#define SLE_OP_ADD        0x05u   /* (a b) -> (a+b) */
#define SLE_OP_SUB        0x06u
#define SLE_OP_MUL        0x07u
#define SLE_OP_DIV        0x08u
#define SLE_OP_MOD        0x09u
#define SLE_OP_NEG        0x0Au   /* (a) -> (-a) */
#define SLE_OP_EQ         0x0Bu
#define SLE_OP_NE         0x0Cu
#define SLE_OP_LT         0x0Du
#define SLE_OP_LE         0x0Eu
#define SLE_OP_GT         0x0Fu
#define SLE_OP_GE         0x10u
#define SLE_OP_AND        0x11u
#define SLE_OP_OR         0x12u
#define SLE_OP_NOT        0x13u
#define SLE_OP_RET        0x14u   /* (ret) -> 返回到调用者 */
#define SLE_OP_PUSH_NIL   0x15u
#define SLE_OP_PUSH_TRUE  0x16u
#define SLE_OP_PUSH_FALSE 0x17u
#define SLE_OP_IDX_GET    0x18u   /* (obj idx) -> value */
#define SLE_OP_IDX_SET    0x19u   /* (obj idx value) -> () */
#define SLE_OP_TYPEOF     0x1Au   /* (a) -> int */
#define SLE_OP_DUP2       0x1Bu   /* (a b) -> (a b a b) */

#define SLE_OP_PUSH_I     0x20u   /* u64 */
#define SLE_OP_PUSH_S     0x21u   /* u32 常量池偏移 */
#define SLE_OP_LOAD_L     0x22u   /* u32 帧内槽号 */
#define SLE_OP_STORE_L    0x23u   /* u32 帧内槽号 */
#define SLE_OP_LOAD_G     0x24u   /* u32 全局槽号 */
#define SLE_OP_STORE_G    0x25u   /* u32 全局槽号 */
#define SLE_OP_JMP        0x26u   /* u32 绝对代码偏移 */
#define SLE_OP_JZ         0x27u   /* u32 目标，弹出栈顶 */
#define SLE_OP_JNZ        0x28u   /* u32 目标，弹出栈顶 */
#define SLE_OP_CALL       0x29u   /* u32 入口 + u32 参数个数 */
#define SLE_OP_MAKE_ARR   0x2Au   /* u32 元素个数，依次弹出构造数组 */
#define SLE_OP_SYS        0x30u   /* u16 调用号 + u16 参数个数 */

/* ---------- 宿主系统调用号（< 100） ----------
 * 这些调用必须由宿主注入的实现完成，虚拟机只负责搬运参数。
 * 参数按源码书写顺序压栈，最后一个参数在栈顶。 */

#define SLE_SYS_PRINT       0u   /* (v)            打印值，不换行 */
#define SLE_SYS_PRINTLN     1u   /* (v)            打印值并换行 */
#define SLE_SYS_EPRINT      2u   /* (v)            打印到错误输出 */

#define SLE_SYS_FS_READ     20u  /* (path)         读文本，失败返回 nil */
#define SLE_SYS_FS_WRITE    21u  /* (path, text)   写入，返回字节数或 -1 */
#define SLE_SYS_FS_EXISTS   22u  /* (path)         0/1 */
#define SLE_SYS_FS_LIST     23u  /* (path)         目录项名字数组 */
#define SLE_SYS_FS_REMOVE   24u  /* (path)         0 成功，-1 失败 */
#define SLE_SYS_FS_MKDIR    25u  /* (path)         0 成功，-1 失败 */
#define SLE_SYS_FS_ENTRIES  26u  /* (path)         [[name, type, size], ...] */
#define SLE_SYS_FS_RMDIR    27u  /* (path)         0 成功，-1 失败（仅空目录） */
#define SLE_SYS_FS_COPY     28u  /* (src, dst)     -> 字节数 / -1 */
#define SLE_SYS_FS_MOVE     29u  /* (src, dst)     同卷 O(1) 改名，0 / -1 */
#define SLE_SYS_FS_MOVE     29u  /* (src, dst)     同卷 O(1) 改名，0 / -1 */

#define SLE_SYS_CFG_GET     30u  /* (key)          etc\system.cfg 的值 */
#define SLE_SYS_CFG_SET     31u  /* (key, value)   写回配置，0 成功 */
#define SLE_SYS_CFG_KEYS    32u  /* ()             全部键名数组 */

/* 分区与盘符管理（SlyzFS 管理工具使用）。drive: 0=C 1=R 2=D。
 * list 返回 [[drive, start_lba, sectors, mounted, label], ...]。 */
#define SLE_SYS_PART_LIST    33u /* ()             -> 分区数组 */
#define SLE_SYS_PART_ADD     34u /* (drive, sectors, label) 建卷+格式化+挂载 */
#define SLE_SYS_PART_DELETE  35u /* (drive)        删除分区表条目 */
#define SLE_SYS_PART_FORMAT  36u /* (drive, label) 重新格式化 */
#define SLE_SYS_PART_MOUNT   37u /* (drive)        挂载 */
#define SLE_SYS_PART_UNMOUNT 38u /* (drive)        卸载 */

#define SLE_SYS_TIME_NOW    40u  /* ()             Unix 秒 */
#define SLE_SYS_TIME_MS     41u  /* ()             开机毫秒 */
#define SLE_SYS_SLEEP       42u  /* (ms) */
#define SLE_SYS_BEEP        43u  /* (freq, ms) */
#define SLE_SYS_TIME_TEXT   44u  /* ()             "HH:MM:SS" */
#define SLE_SYS_DATE_TEXT   45u  /* ()             "YYYY-MM-DD" */

/* 故障注入与终端输入（SylFault 使用；宿主实现见 faultlab.c）。
 * fault.trigger 成功注入后系统会停机，因此正常路径不会返回。 */
#define SLE_SYS_FAULT_TRIGGER  46u /* (kind)       触发蓝屏，未知类型返回 -1 */
#define SLE_SYS_FAULT_DUMP     47u /* ()           立即写崩溃转储，0 成功 */
#define SLE_SYS_FAULT_LEAK     48u /* (kb)         再泄漏约 kb 千字节，返回累计 KB */
#define SLE_SYS_FAULT_LEAK_FREE 49u /* ()          释放泄漏块，返回释放的 KB */
#define SLE_SYS_FAULT_SET      52u /* (key, value) 写故障实验室配置，0 成功 */
#define SLE_SYS_FAULT_GET      53u /* (key)        dump / serial_to_disk / leak_kb */
#define SLE_SYS_INPUT          54u /* (prompt)     终端读一行，GUI 返回 "" */

/* SLYZ v3 声明式界面（screen/style 由编译器内嵌，运行时解析）。
 * present 每帧布局、绘制并返回事件数组；没有事件时返回 nil。 */
#define SLE_SYS_UI_MARKUP      55u /* (text)       设置 screen 标记文本 */
#define SLE_SYS_UI_STYLE       56u /* (css)        设置样式表 */
#define SLE_SYS_UI_PRESENT     57u /* ()           布局 + 绘制 + 取事件 */
#define SLE_SYS_UI_SET         58u /* (id, text)   更新控件文本，0 成功 */
#define SLE_SYS_UI_GET         59u /* (id)         读取控件文本 */
/* 侧边导航/分页所需：show 控制控件显隐（会触发重排），value 设置
 * 选中态（button 的 value > 0 渲染为选中样式）。 */
#define SLE_SYS_UI_SHOW        66u /* (id, on)     显示/隐藏控件，0 成功 */
#define SLE_SYS_UI_VALUE       67u /* (id, v)      设置控件值，0 成功 */
/* 当前登录用户：配置管理器等 root 专属功能用它判断权限。 */
#define SLE_SYS_UID            68u /* ()           当前 uid，0 = root */

#define SLE_SYS_EXEC        50u  /* (cmdline)      shell 执行，返回退出码 */
#define SLE_SYS_EXIT        51u  /* (code)         立即结束程序 */

#define SLE_SYS_WIN_OPEN    60u  /* (title, w, h)  创建窗口，返回句柄 */
#define SLE_SYS_WIN_CLOSE   61u  /* (handle) */
#define SLE_SYS_WIN_SIZE    62u  /* (handle)       宽，高度另取 */
#define SLE_SYS_WIN_HEIGHT  63u  /* (handle) */
#define SLE_SYS_WIN_TITLE   64u  /* (handle, title) */

/* 主题调色板：ui.theme(slot) 返回 0xRRGGBB。
 * 应用应从这里取色，而不是写死颜色，才能跟随 设置 → 主题 切换。
 * 注意：宿主调用号必须小于 100，100 起是虚拟机内置函数（SLE_BIF_*），
 * 两者编号空间重叠会让调用被当成 len/str 之类的内置函数。 */
#define SLE_SYS_THEME_GET   65u
#define SLE_THEME_BG        0
#define SLE_THEME_BG2       1
#define SLE_THEME_PANEL     2
#define SLE_THEME_PANEL2    3
#define SLE_THEME_PANEL3    4
#define SLE_THEME_BORDER    5
#define SLE_THEME_TEXT      6
#define SLE_THEME_DIM       7
#define SLE_THEME_ACCENT    8
#define SLE_THEME_ACCENT2   9
#define SLE_THEME_ACCENT3   10
#define SLE_THEME_OK        11
#define SLE_THEME_ERR       12
#define SLE_THEME_WARN      13
#define SLE_THEME_HOVER     14
#define SLE_THEME_SEL       15
#define SLE_THEME_WIN_BG    16
#define SLE_THEME_TITLE     17
#define SLE_THEME_MENU_BG   18

#define SLE_SYS_GFX_CLEAR   70u  /* (color) */
#define SLE_SYS_GFX_RECT    71u  /* (x, y, w, h, color) */
#define SLE_SYS_GFX_FRAME   72u  /* (x, y, w, h, color, thickness) */
#define SLE_SYS_GFX_TEXT    73u  /* (x, y, text, color) */
#define SLE_SYS_GFX_TWIDTH  74u  /* (text)         像素宽度 */
#define SLE_SYS_GFX_LINE    75u  /* (x1, y1, x2, y2, color) */
#define SLE_SYS_GFX_CIRCLE  76u  /* (cx, cy, r, color) */
#define SLE_SYS_GFX_FLUSH   77u  /* ()             提交本帧绘制 */

#define SLE_SYS_EVT_POLL    80u  /* ()              事件数组或 nil */
#define SLE_SYS_EVT_WAIT    81u  /* (timeout_ms)    同上，阻塞等待 */

/* 桌面集成与音频播放 */
#define SLE_SYS_OPEN_UI     78u  /* (path)          按扩展名打开（媒体/编辑器/应用） */
#define SLE_SYS_MEDIA_REQ   79u  /* ()              取走双击 MP3 时设置的待播放路径 */
#define SLE_SYS_AUDIO_PLAY  82u  /* (path)          开始播放 MP3，0 成功 */
#define SLE_SYS_AUDIO_STOP  83u  /* ()              停止播放 */
#define SLE_SYS_AUDIO_PAUSE 84u  /* (paused)        暂停/继续 */
#define SLE_SYS_AUDIO_STATE 85u  /* ()              0 停止 1 播放 2 暂停 */
#define SLE_SYS_AUDIO_POS   86u  /* ()              当前毫秒 */
#define SLE_SYS_AUDIO_DUR   87u  /* ()              总毫秒 */
#define SLE_SYS_AUDIO_VOL   88u  /* (volume)        设置音量 0..100 */
#define SLE_SYS_AUDIO_GETVOL 89u /* ()              读取音量 0..100 */

/* 系统信息查询（任务管理器使用）。key 见下方 SLE_INFO_*。 */
#define SLE_SYS_INFO        90u  /* (key)           -> int */
#define SLE_SYS_PROC        91u  /* (index, field)  -> int，非法返回 -1 */
#define SLE_SYS_PROC_NAME   92u  /* (index)         -> str，非法返回 "" */

/* 图片（BMP）：句柄是宿主侧的缓存下标，非法/加载失败返回 -1。 */
#define SLE_SYS_IMG_LOAD         93u  /* (path)                -> handle */
#define SLE_SYS_IMG_WIDTH        94u  /* (handle)              -> int */
#define SLE_SYS_IMG_HEIGHT       95u  /* (handle)              -> int */
#define SLE_SYS_IMG_DRAW         96u  /* (handle, x, y)        */
#define SLE_SYS_IMG_DRAW_SCALED  97u  /* (handle, x, y, w, h)  */
#define SLE_SYS_IMG_DRAW_CIRCLE  98u  /* (handle, cx, cy, r)   */
#define SLE_SYS_IMG_FREE         99u  /* (handle)              */

/* ---------- 版本信息（128 起：100-127 已被内置函数占用） ----------
 * winver / slyzver 需要展示系统版本、内部构建号与版权文案。
 * 这些值必须只有一个来源（saylter_version.h），应用通过本调用读取，
 * 禁止在脚本里写死，否则换工作树变种时会漏改。 */
#define SLE_SYS_VER_INFO         128u  /* (key) -> 字符串；未知 key 返回 "" */

/* 固定尺寸窗口：win.fixed(on)。禁止边缘缩放与最大化，
 * 用于 winver 这类按内容排版的对话框。 */
#define SLE_SYS_WIN_FIXED        129u  /* (on) -> 0 */

/* ---------- 网络授时（设置 -> 日期与时间） ----------
 * 校时在独立内核任务里执行，脚本只提交与轮询，界面不会被
 * DNS/UDP 的等待冻住。
 *   sync_start(server)  0 已启动 / -1 正在运行 / -2 网络未就绪 / -3 无任务槽
 *   sync_poll()         0 进行中 / 1 成功 / 负值错误码
 *   time_local()        [年, 月, 日, 时, 分, 秒, 星期(0=周日)]，失败返回 nil
 */
#define SLE_SYS_TIME_SYNC_START  130u  /* (server) -> int */
#define SLE_SYS_TIME_SYNC_POLL   131u  /* ()       -> int */
#define SLE_SYS_TIME_LOCAL       132u  /* ()       -> 数组或 nil */

/* ---------- 终端宿主调用（TTY 版 Slyz3 应用专用，133 起） ----------
 * TTY 最终要从内核命令表里搬成独立的 ring3 Slyz3 应用，应用需要
 * 一套"屏幕 + 键盘 + 诊断"的宿主能力，而不是只靠 printk：
 *
 *   - 屏幕控制必须能自己擦屏、定位光标、换色、划分滚动区，
 *     否则全屏程序（编辑器、任务管理器）只能靠打印换行滚动；
 *   - 键盘必须能把方向键、Ctrl+C、修饰键作为结构化事件读到，
 *     只给字符流的话，历史翻阅与中断无法实现；
 *   - 诊断命令（mem / ps / sched 等）在内核里已有实现，应用不应
 *     重新实现一遍，通过 TTY_EXEC 透传给 shell 即可。
 *
 * 颜色沿用 VGA 文本属性字节：低 4 位前景、高 4 位背景。
 * -1 表示该参数保持不变，方便只改前景或只改背景。 */
#define SLE_SYS_TTY_CLEAR    133u  /* ()            清屏并把光标归位，-> 0 */
#define SLE_SYS_TTY_CURSOR   134u  /* (x, y)        设置光标，-1 表示不变 */
#define SLE_SYS_TTY_COLOR    135u  /* (fg, bg)      设置颜色，-1 表示不变 */
#define SLE_SYS_TTY_SCROLL   136u  /* (limit)       设置可写末行，0 表示全屏 */
#define SLE_SYS_TTY_INFO     137u  /* (key)         -> int，见 SLE_TTY_* */
#define SLE_SYS_TTY_KEY      138u  /* ()            -> nil 或 [1, ch, scan, mods] */
#define SLE_SYS_TTY_KEY_WAIT 139u  /* (timeout_ms)  -> 同上；超时返回 nil */
#define SLE_SYS_TTY_EXEC     140u  /* (cmdline)     -> 退出码，透传给内核 shell */

/* SLE_SYS_TTY_INFO 的 key */
#define SLE_TTY_COLS          1
#define SLE_TTY_ROWS          2
#define SLE_TTY_CURSOR_X      3
#define SLE_TTY_CURSOR_Y      4
#define SLE_TTY_SCROLL_TOP    5
#define SLE_TTY_SCROLL_BOTTOM 6

/* SLE_SYS_TTY_KEY 事件的修饰键位（数组第 4 个元素） */
#define SLE_KEY_MOD_SHIFT     0x01
#define SLE_KEY_MOD_CTRL      0x02
#define SLE_KEY_MOD_ALT       0x04
#define SLE_KEY_MOD_CAPS      0x08
#define SLE_KEY_MOD_NUM       0x10
#define SLE_KEY_MOD_SCROLL    0x20
#define SLE_KEY_MOD_EXT       0x40   /* 扫描码带 0xE0 前缀（方向键/小键盘） */
#define SLE_KEY_MOD_RELEASE   0x80   /* 抬起事件（扫描码最高位为 1） */

/* ---------- TTY Shell 宿主调用（141 起） ----------
 * 133–140 只解决了"屏幕 + 按键 + 命令透传"，够写一个演示程序，
 * 不够写一个真正的 Shell：Shell 需要自己读一整行、需要把诊断命令
 * （ps / svc / mem / net / df）的数据取回来排版、需要对电源与配置
 * 发起受控请求。这一段的划分原则是：
 *
 *   - console.*  终端读写原语，只做"搬运"，不做命令语义；
 *   - diag.*     只读快照，字段号固定，Shell 决定怎么排版；
 *   - sys.*      必须在内核态完成的动作（复位/关机/裸扇区/自检）；
 *   - net.*      网络请求-回调，避免把 socket 细节暴露给脚本。
 *
 * 约定：diag.* 的 key 小于 SLE_DIAG_TEXT 时返回整数，大于等于
 * SLE_DIAG_TEXT 时返回文本。同一个调用号因此既能取计数也能取名字，
 * 不必为每个字符串再开一个号段。
 *
 * 编号从 141 起：100–127 是虚拟机内置函数（SLE_BIF_*），
 * 128–140 已被版本/时间/终端占用。 */

#define SLE_SYS_CONSOLE_WRITE   141u /* (text[, mode])  -> 写入字节数；mode=1 只写屏幕（重绘用） */
#define SLE_SYS_CONSOLE_READ    142u /* (maxlen)       -> 一行文本；Ctrl+C 返回 nil */
#define SLE_SYS_CONSOLE_SIZE    143u /* ()             -> [列, 行] */
#define SLE_SYS_CONSOLE_HISTORY 144u /* (index)        -> 历史命令文本，越界返回 nil */

#define SLE_SYS_DIAG_PROC       145u /* (index, field) -> int，非法返回 -1 */
#define SLE_SYS_DIAG_MEM        146u /* (key)          -> int，见 SLE_DIAG_MEM_* */
#define SLE_SYS_DIAG_SVC        147u /* (index, field) -> int 或文本，见 SLE_DIAG_SVC_* */
#define SLE_SYS_DIAG_SMP        148u /* (key)          -> int，见 SLE_DIAG_SMP_* */
#define SLE_SYS_DIAG_GPU        149u /* (key)          -> int 或文本，见 SLE_DIAG_GPU_* */
#define SLE_SYS_DIAG_NET        150u /* (key)          -> int 或文本，见 SLE_DIAG_NET_* */
#define SLE_SYS_DIAG_DISK       151u /* (key)          -> int 或文本，见 SLE_DIAG_DISK_* */

#define SLE_SYS_SYS_POWER       152u /* (action)       -> 不返回（halt 除外） */
#define SLE_SYS_SYS_REGISTRY    153u /* (key[, value]) -> 读取返回文本，写入返回 0/-1 */
#define SLE_SYS_SYS_SECTOR      154u /* (op, lba, count, text) -> 扇区数或 -1 */
#define SLE_SYS_SYS_SELFTEST    155u /* (case)         -> 1 通过 / 0 失败 */
#define SLE_SYS_SYS_SHELL       156u /* (slug)         -> 当前 Shell 名，非法返回 -1 */

#define SLE_SYS_NET_IFCONFIG    157u /* () 返回 [ip, mask, gw, dns]；(ip, mask, gw, dns) 设置 */
#define SLE_SYS_NET_HTTP        158u /* (url, outpath) -> 1 已启动 / -1 失败（T5 接入） */
#define SLE_SYS_NET_RESOLVE     159u /* (host)         -> IP 文本，失败返回 nil */
#define SLE_SYS_NET_PING        160u /* (host, count)  -> [发出, 收到, 最小, 平均, 最大] */

/* 单路径元数据。fs.entries 只能列目录，判断"这个路径是文件还是目录"
 * 必须单独有一条：cd 要拒绝进入文件、rm 要区分是否递归、chmod 要读
 * 现有权限位。返回 [type, size, mode, uid, gid]，路径不存在返回 nil。 */
#define SLE_SYS_FS_STAT         161u /* (path) -> [type, size, mode, uid, gid] 或 nil */

#define SLE_FS_TYPE_NONE        0
#define SLE_FS_TYPE_FILE        1
#define SLE_FS_TYPE_DIR         2

/* ---------- Shell 全集迁移所需的动作类调用（162 起） ----------
 * 这些调用对应"命令的行为必须由内核完成、但触发与呈现由 Shell 决定"
 * 的场景：权限位、账户、后台任务、编辑器、确认框、以及把内核既有
 * 诊断实现以"请求执行 + 回调文本"的方式取回。
 *
 *   sys.call         请求 Ring0 执行一行内核命令，把输出捕获成文本回调
 *   sys.spawn        后台启动一个 .slyz（bg）
 *   sys.kill         结束任务（kill）
 *   sys.ask          终端 Y/N 确认（ask）
 *   sys.editor       进入全屏编辑器（nano / edit）
 *   auth.*           账户与身份
 *   fs.chmod/chown/protect/usage  权限与卷用量
 *   console.read_password         不回显读取口令
 *
 * sys.call 的存在理由：诊断命令（vm / proc / acpi / sgds / sfc / serial）
 * 的数据采集与格式化在内核里已经完备，把它们逐字段重新设计成 diag.*
 * 属于"同一份逻辑写两遍"。这里允许 Shell 请求内核执行并拿回文本，
 * 由 Shell 决定分页、过滤、写入文件；字段化的 diag.* 仍然保留，
 * 供需要结构化数据的命令使用。 */

#define SLE_SYS_SYS_CALL        162u /* (cmdline[, capture]) -> 输出文本 / nil */
#define SLE_SYS_FS_CHMOD        163u /* (path, mode)     -> 1 成功 / -1 */
#define SLE_SYS_FS_CHOWN        164u /* (path, uid)      -> 1 成功 / -1 */
#define SLE_SYS_FS_PROTECT      165u /* (path[, on, force]) -> 查询 0/1，设置 1/-1 */
#define SLE_SYS_FS_USAGE        166u /* () -> [总簇, 已用簇, 簇字节] 或 nil */
#define SLE_SYS_AUTH_INFO       167u /* (key) -> 文本或整数，见 SLE_AUTH_* */
#define SLE_SYS_AUTH_USERADD    168u /* (name) -> 1 成功 / -1 */
#define SLE_SYS_AUTH_PASSWD     169u /* (name) -> 1 成功 / -1 */
#define SLE_SYS_AUTH_SU         170u /* (name) -> 1 成功 / -1 */
#define SLE_SYS_AUTH_LOGOUT     171u /* ()     -> 1（随后重新登录） */
#define SLE_SYS_CONSOLE_PASSWD  172u /* (prompt) -> 口令文本；Ctrl+C 返回 nil */
#define SLE_SYS_SYS_SPAWN       173u /* (name) -> 1 已启动 / 0 未找到 / -1 失败 */
#define SLE_SYS_SYS_KILL        174u /* (pid)  -> 1 成功 / -1 */
#define SLE_SYS_SYS_ASK         175u /* (prompt) -> 1 是 / 0 否 / -1 取消 */
#define SLE_SYS_SYS_EDITOR      176u /* (path) -> 0 正常退出 / -1 失败 */

/* 整行重绘：一次调用完成"擦除 + 写文本 + 定位光标"，宿主内部用
 * tty_begin_batch/tty_end_batch 把整次重绘合成一次帧缓冲回写。
 *
 * 为什么必须合并：逐字符 console.write 每个字符都会回写一次帧缓冲，
 * 命令行越长单次重绘越慢；40 字符以上的行在 1600x900 终端上会慢到
 * 键盘环形缓冲溢出，表现就是"打字丢字、回车丢失"。内核 Shell 的
 * readline 一直用 batch，这里把同一策略暴露给 Ring3 Shell。
 *
 * 参数：text, pos, plen, row, prev_len
 *   pos      光标在 text 内的字节位置
 *   plen     提示符显示宽度（重绘起点）
 *   row      输入行所在行，-1 表示取当前光标行
 *   prev_len 上一帧文本长度，用于擦除残留
 * 返回 0。 */
#define SLE_SYS_CONSOLE_REDRAW  177u

/* ---------- 通知系统（178 起，T2） ----------
 *
 * 语言层是"分步构建式"：先开一个草稿，逐字段填，最后一次提交。
 * 为什么不是 notify.send(一长串位置参数)：通知有 8 个可选字段，
 * 位置参数会让"只想改标题"变成"必须从图标一路补到 TTL"，少写一个
 * 逗号就会把图片路径填进按钮文本里。草稿对象把字段名显式化。
 *
 *   n = notify.begin()              开草稿，返回草稿号（-1 = 太多草稿）
 *   notify.title(n, "标题")          0 / -1
 *   notify.body(n, "正文")
 *   notify.icon(n, "asset:calc")
 *   notify.image(n, "https://...")
 *   notify.button(n, "打开")         返回按钮索引 0..2；第 4 个返回 -1
 *   notify.delivery(n, mode)         SLE_NOTIFY_DROP/QUEUE/LAUNCH
 *   notify.ttl(n, ms)               0 = 系统默认 24 小时
 *   notify.hook(handler)            绑定本进程的通知回调函数（函数引用）
 *   notify.send(n)                  提交，返回通知 id / 负错误码
 *
 * 提交后草稿自动作废，不需要显式释放；再次 send 同一个草稿返回 -1。
 *
 * 查询与撤销：
 *   notify.cancel(id)               1 已撤销 / 0 不存在
 *   notify.list(index)              [id, app, title, body, buttons,
 *                                    read, delivery] 或 nil
 *   notify.count()                  通知总数
 *   notify.read(id)                 标记已读，1 / 0
 *   notify.remove(id)               删除一条，1 / 0
 *   notify.pending()                取走一条待点击动作 [id, button, at]
 *                                   队列空返回 nil
 *   notify.launch()                 本次启动的通知参数
 *                                   "notify:<id>:<button>" 或 ""
 *
 * 按钮点击的完整 Hook：应用调过一次 notify.hook(handler) 之后，
 * 内核在用户点按钮时把 SAYLTER_GUI_EV_NOTIFY 推进本进程的事件队列，
 * 解释器的主循环直接调 handler(id, button)。应用不需要轮询。
 */
#define SLE_SYS_NOTIFY_BEGIN    178u /* ()             -> 草稿号 / -1 */
#define SLE_SYS_NOTIFY_TITLE    179u /* (draft, text)  -> 0 / -1 */
#define SLE_SYS_NOTIFY_BODY     180u /* (draft, text)  -> 0 / -1 */
#define SLE_SYS_NOTIFY_ICON     181u /* (draft, ref)   -> 0 / -1 */
#define SLE_SYS_NOTIFY_IMAGE    182u /* (draft, ref)   -> 0 / -1 */
#define SLE_SYS_NOTIFY_BUTTON   183u /* (draft, text)  -> 索引 / -1（超过 3 个） */
#define SLE_SYS_NOTIFY_DELIVERY 184u /* (draft, mode)  -> 0 / -1 */
#define SLE_SYS_NOTIFY_TTL      185u /* (draft, ms)    -> 0 / -1 */
#define SLE_SYS_NOTIFY_SEND     186u /* (draft)        -> 通知 id / 负错误码 */
#define SLE_SYS_NOTIFY_HOOK     187u /* (fn)           -> 0 / -1 */
#define SLE_SYS_NOTIFY_CANCEL   188u /* (id)           -> 1 / 0 */
#define SLE_SYS_NOTIFY_LIST     189u /* (index)        -> 数组 / nil */
#define SLE_SYS_NOTIFY_COUNT    190u /* ()             -> 条数 */
#define SLE_SYS_NOTIFY_READ     191u /* (id)           -> 1 / 0 */
#define SLE_SYS_NOTIFY_REMOVE   192u /* (id)           -> 1 / 0 */
#define SLE_SYS_NOTIFY_PENDING  193u /* ()             -> [id, button, at] / nil */
#define SLE_SYS_NOTIFY_LAUNCH   194u /* ()             -> 启动参数字符串 */

/* notify.delivery 的三档。值与 saylter_syscall.h 的
 * SAYLTER_NOTIFY_* 一一对应，两边不许各自解释。 */
#define SLE_NOTIFY_DROP   0
#define SLE_NOTIFY_QUEUE  1
#define SLE_NOTIFY_LAUNCH 2

/* notify.list 返回数组的下标，写死避免宿主与脚本对不上。 */
#define SLE_NOTIFY_F_ID       0
#define SLE_NOTIFY_F_APP      1
#define SLE_NOTIFY_F_TITLE    2
#define SLE_NOTIFY_F_BODY     3
#define SLE_NOTIFY_F_BUTTONS  4
#define SLE_NOTIFY_F_READ     5
#define SLE_NOTIFY_F_DELIVERY 6
#define SLE_NOTIFY_FIELDS     7

/* SLE_SYS_AUTH_INFO 的 key。文本字段与整数字段分开编号，
 * 避免"同一个 key 有时返回字符串"的歧义。 */
#define SLE_AUTH_NAME           1    /* 文本：当前用户名 */
#define SLE_AUTH_HOME           2    /* 文本：家目录 */
#define SLE_AUTH_UID            3
#define SLE_AUTH_GID            4
#define SLE_AUTH_COUNT          5    /* 账户数量 */

/* diag.* 的文本分界：key >= 100 返回字符串。 */
#define SLE_DIAG_TEXT           100

/* SLE_SYS_DIAG_MEM 的 key（与 SLE_INFO_* 的字段顺序一致）。 */
#define SLE_DIAG_MEM_TOTAL      1
#define SLE_DIAG_MEM_USED       2
#define SLE_DIAG_MEM_PEAK       3
#define SLE_DIAG_MEM_FREE       4
#define SLE_DIAG_MEM_ALLOCS     5
#define SLE_DIAG_MEM_FREES      6
#define SLE_DIAG_MEM_FAILED     7
#define SLE_DIAG_MEM_HEAP_BASE  8
#define SLE_DIAG_MEM_HEAP_SIZE  9
#define SLE_DIAG_MEM_TASK_MEM   10

/* SLE_SYS_DIAG_PROC 的扩展字段（1–6 与 SLE_PROC_* 相同）。 */
#define SLE_PROC_PRIO           7
#define SLE_PROC_MEM            8
#define SLE_PROC_PEAK           9
#define SLE_PROC_ALLOCS         10
#define SLE_PROC_PREEMPT        11
#define SLE_PROC_WAIT           12
#define SLE_PROC_DISK           13
#define SLE_PROC_FAULTS         14
#define SLE_PROC_SLICE          15

/* SLE_SYS_DIAG_SVC 的 field。field=1 返回名字文本，其余返回整数。 */
#define SLE_DIAG_SVC_NAME       1
#define SLE_DIAG_SVC_STATE      2
#define SLE_DIAG_SVC_PID        3
#define SLE_DIAG_SVC_CAPS       4
#define SLE_DIAG_SVC_STARTS     5
#define SLE_DIAG_SVC_RESTARTS   6
#define SLE_DIAG_SVC_MAX_RESTART 7
#define SLE_DIAG_SVC_STATUS     8
#define SLE_DIAG_SVC_COUNT      200  /* 返回登记总数（忽略 index；避开 100 起的文本约定） */

/* SLE_SYS_DIAG_SMP 的 key。 */
#define SLE_DIAG_SMP_TOTAL      1
#define SLE_DIAG_SMP_ONLINE     2
#define SLE_DIAG_SMP_CURRENT    3
#define SLE_DIAG_SMP_IOAPICS    4
#define SLE_DIAG_SMP_LAPIC_BASE 5
#define SLE_DIAG_SMP_PARALLEL   6
#define SLE_DIAG_SMP_TIMEOUTS   7
#define SLE_DIAG_SMP_WORK       8

/* SLE_SYS_DIAG_GPU 的 key。 */
#define SLE_DIAG_GPU_READY      1
#define SLE_DIAG_GPU_STATE      2
#define SLE_DIAG_GPU_QUEUES     3
#define SLE_DIAG_GPU_CONTEXTS   4
#define SLE_DIAG_GPU_ALLOCS     5
#define SLE_DIAG_GPU_SUBMITS    6
#define SLE_DIAG_GPU_FLIPS      7
#define SLE_DIAG_GPU_SUBMIT_US  8
#define SLE_DIAG_GPU_FLIP_US    9
#define SLE_DIAG_GPU_WAITS_US   10
#define SLE_DIAG_GPU_TIMEOUTS   11
#define SLE_DIAG_GPU_RESETS     12
#define SLE_DIAG_GPU_FALLBACKS  13
#define SLE_DIAG_GPU_LAST_ERROR 14
#define SLE_DIAG_GPU_STATE_NAME 100  /* 文本：SGDS 状态机名字 */
#define SLE_DIAG_GPU_TYPE_NAME  101  /* 文本：后端类型（virtio / CPU） */

/* SLE_SYS_DIAG_NET 的 key。 */
#define SLE_DIAG_NET_INIT       1
#define SLE_DIAG_NET_PRESENT    2
#define SLE_DIAG_NET_LINK       3
#define SLE_DIAG_NET_SPEED      4
#define SLE_DIAG_NET_RX_PKT     5
#define SLE_DIAG_NET_TX_PKT     6
#define SLE_DIAG_NET_RX_BYTES   7
#define SLE_DIAG_NET_TX_BYTES   8
#define SLE_DIAG_NET_RX_ERR     9
#define SLE_DIAG_NET_TX_ERR     10
#define SLE_DIAG_NET_ARP_MISS   11
#define SLE_DIAG_NET_IP_RX      12
#define SLE_DIAG_NET_IP_TX      13
#define SLE_DIAG_NET_TCP_RX     14
#define SLE_DIAG_NET_TCP_TX     15
#define SLE_DIAG_NET_UDP_RX     16
#define SLE_DIAG_NET_UDP_TX     17
#define SLE_DIAG_NET_IP_TEXT    100  /* 文本：本机地址 */
#define SLE_DIAG_NET_MASK_TEXT  101
#define SLE_DIAG_NET_GW_TEXT    102
#define SLE_DIAG_NET_DNS_TEXT   103
#define SLE_DIAG_NET_MAC_TEXT   104

/* SLE_SYS_DIAG_DISK 的 key。 */
#define SLE_DIAG_DISK_PRESENT   1
#define SLE_DIAG_DISK_SECTORS   2
#define SLE_DIAG_DISK_READS     3
#define SLE_DIAG_DISK_WRITES    4
#define SLE_DIAG_DISK_VOLUMES   5
#define SLE_DIAG_DISK_CLUSTERS  6
#define SLE_DIAG_DISK_USED      7
#define SLE_DIAG_DISK_CLUSTER_B 8
#define SLE_DIAG_DISK_TOTAL_KB  9
#define SLE_DIAG_DISK_USED_KB   10
#define SLE_DIAG_DISK_BACKEND   100  /* 文本：块设备后端名字 */

/* SLE_SYS_SYS_POWER 的 action。 */
#define SLE_POWER_REBOOT        1
#define SLE_POWER_OFF           2
#define SLE_POWER_HALT          3
#define SLE_POWER_SLEEP_1       11   /* 11..15 = S1..S5 */

/* SLE_SYS_SYS_SELFTEST 的 case。 */
#define SLE_SELFTEST_PROC       1
#define SLE_SELFTEST_FD         2
#define SLE_SELFTEST_RING3      3
#define SLE_SELFTEST_SERVICE    4
#define SLE_SELFTEST_SMP        5
#define SLE_SELFTEST_USER       6
#define SLE_SELFTEST_VFS        7

/* SLE_SYS_VER_INFO 的 key */
#define SLE_VER_PRODUCT          1   /* 产品名，如 "SaylterOS" */
#define SLE_VER_VERSION          2   /* 对外版本，SAYLTER_VERSION */
#define SLE_VER_BUILD_NUMBER     3   /* 内部构建号，SAYLTER_BUILD_NUMBER */
#define SLE_VER_ARCH             4   /* 架构，如 "x86_64" */
#define SLE_VER_EDITION          5   /* 版本分支，如 "家庭版" */
#define SLE_VER_COPYRIGHT        6   /* 版权行 */
#define SLE_VER_LICENSE_NOTE     7   /* 许可声明段落 */

/* SLE_SYS_INFO 的 key */
#define SLE_INFO_MEM_TOTAL     1
#define SLE_INFO_MEM_USED      2
#define SLE_INFO_MEM_PEAK      3
#define SLE_INFO_MEM_FREE      4
#define SLE_INFO_TASKS_ALIVE   5
#define SLE_INFO_TASK_MEM      6
#define SLE_INFO_DISK_WRITTEN  7
#define SLE_INFO_UPTIME_MS     8
#define SLE_INFO_CPU_PERMILLE  9
#define SLE_INFO_TASK_SLOTS   10

/* SLE_SYS_PROC 的 field */
#define SLE_PROC_ID        1
#define SLE_PROC_STATE     2
#define SLE_PROC_STEPS     3
#define SLE_PROC_QUOTA     4
#define SLE_PROC_USED      5
#define SLE_PROC_EXIT      6

#define TASK_STATE_FREE    0
#define TASK_STATE_READY   1
#define TASK_STATE_RUNNING 2
#define TASK_STATE_DEAD    3

/* 事件类型（事件数组第 0 个元素） */
#define SLE_EVT_NONE      0
#define SLE_EVT_KEY       1   /* [1, 字符码, 扫描码, 0] */
#define SLE_EVT_MOUSE     2   /* [2, x, y, buttons] */
#define SLE_EVT_CLICK     3   /* [3, x, y, button] */
#define SLE_EVT_WHEEL     4   /* [4, delta, 0, 0] */
#define SLE_EVT_CLOSE     5   /* [5, 0, 0, 0] */
#define SLE_EVT_TICK      6   /* [6, ms, 0, 0] */
#define SLE_EVT_RESIZE    7   /* [7, w, h, 0] */

/* ---------- 内置函数调用号（>= 100，虚拟机内部实现） ---------- */

#define SLE_BIF_LEN        100u
#define SLE_BIF_STR        101u
#define SLE_BIF_INT        102u
#define SLE_BIF_SUBSTR     103u
#define SLE_BIF_INDEXOF    104u
#define SLE_BIF_UPPER      105u
#define SLE_BIF_LOWER      106u
#define SLE_BIF_ABS        107u
#define SLE_BIF_MIN        108u
#define SLE_BIF_MAX        109u
#define SLE_BIF_ARRAY      110u
#define SLE_BIF_PUSH       111u
#define SLE_BIF_POP        112u
#define SLE_BIF_RANGE      113u
#define SLE_BIF_RANDOM     114u
#define SLE_BIF_TYPEOF     115u
#define SLE_BIF_TRIM       116u
#define SLE_BIF_REPLACE    117u
#define SLE_BIF_SPLIT      118u
#define SLE_BIF_JOIN       119u
#define SLE_BIF_STR_AT     120u
#define SLE_BIF_ORD        121u
#define SLE_BIF_CHR        122u
#define SLE_BIF_CLAMP      123u
#define SLE_BIF_SIGN       124u
#define SLE_BIF_HEX        125u
#define SLE_BIF_BIN        126u
#define SLE_BIF_COUNT      127u

/* ---------- 执行结果 ---------- */

#define SLYZ_OK            0
#define SLYZ_ERR_FORMAT   -1
#define SLYZ_ERR_TRUNC    -2
#define SLYZ_ERR_CHECKSUM -3
#define SLYZ_ERR_VERSION  -4
#define SLYZ_ERR_ENTRY    -5
#define SLYZ_ERR_STACK    -6
#define SLYZ_ERR_TYPE     -7
#define SLYZ_ERR_OOM      -8
#define SLYZ_ERR_SYS      -9
#define SLYZ_ERR_STEPS    -10
#define SLYZ_ERR_CALL     -11

#endif /* SLYZ_FORMAT_H */
