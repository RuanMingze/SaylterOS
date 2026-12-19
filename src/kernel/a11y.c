/* ============================================================
 * a11y.c - 无障碍输入层实现
 * ------------------------------------------------------------
 * 设计原则：
 *   1. 只观察扫描码，不抢键盘映射：所有原有关键行为保持不变；
 *   2. 状态机无阻塞：确认框由 GUI 主循环取事件后弹出，
 *      长按检测、筛选键到期、鼠标键步进都在 tick 里推进；
 *   3. 开关持久化到 etc\a11y.cfg，与 system.cfg 分开，
 *      避免为了三个开关去改动系统配置的托管行过滤逻辑。
 *
 * 触发细节（与 Windows 的差异都在这里写死）：
 *   - Shift 连击：单次按下必须短于 900ms；间隔超过 2 秒重新计数；
 *     中间按过任何其它键都会清零（避免正常打字误触发）；
 *   - Shift 长按：按住 7 秒后触发一次，松开前不会重复触发；
 *   - 鼠标键：NumLock 关闭时小键盘接管，5 = 单击，0 = 按住，
 *     "." = 释放；按住方向键超过 1 秒开始加速。
 * ============================================================ */

#include "a11y.h"
#include "net.h"

#include <stdint.h>

/* SlyzFS 原始接口：etc 目录需要 root 身份才能写。 */
extern void *slyzfs_open(const char *path, const char *mode);
extern int   slyzfs_read(void *fh, uint8_t *buf, int n);
extern int   slyzfs_write(void *fh, const uint8_t *buf, int n);
extern void  slyzfs_close(void *fh);
extern int   slyzfs_get_uid(void);
extern void  slyzfs_set_uid(int uid);

#define A11Y_CFG_PATH   "etc\\a11y.cfg"
#define A11Y_CFG_MAX    128
#define A11Y_PEND_MAX   4
#define A11Y_TAP_SHORT  900u     /* 短按阈值：超过就是长按，不计入连击 */

/* 扫描码 */
#define SC_LSHIFT   0x2A
#define SC_RSHIFT   0x36
#define SC_CTRL     0x1D
#define SC_ALT      0x38

/* 小键盘（NumLock 关闭时这些键是方向键/Home 等） */
#define KP_7  0x47
#define KP_8  0x48
#define KP_9  0x49
#define KP_4  0x4B
#define KP_5  0x4C
#define KP_6  0x4D
#define KP_1  0x4F
#define KP_2  0x50
#define KP_3  0x51
#define KP_0  0x52
#define KP_DOT 0x53

struct A11yPending {
    char     ch;
    uint32_t due;
    int      valid;
};

static struct {
    int      loaded;

    int      sticky;
    int      filter;
    int      mousekeys;

    /* Shift 连击 */
    int      shift_taps;
    uint32_t last_tap_ms;

    /* Shift 长按 */
    int      shift_held;
    uint32_t shift_down_ms;
    int      hold_fired;

    /* Alt 按住状态：Alt+Shift+NumLock 用来切换鼠标键 */
    int      alt_held;

    /* 粘滞锁存 */
    int      l_shift;
    int      l_ctrl;
    int      l_alt;

    /* 筛选键挂起队列 */
    struct A11yPending pend[A11Y_PEND_MAX];
    int      pend_head;
    int      pend_count;
    char     last_ch;
    uint32_t last_ch_ms;

    /* 鼠标键 */
    int      mk_up;
    int      mk_down;
    int      mk_left;
    int      mk_right;
    int      mk_btn_down;
    int      mk_click_pending;
    int      mk_click_release;
    int      mk_btn_edges;
    uint32_t mk_t0;
    uint32_t mk_next_ms;

    int      event;
} g;

/* ============================================================
 * 配置读写
 * ============================================================ */

static int a11y_strlen(const char *s) {
    int n = 0;
    while (s && s[n]) n++;
    return n;
}

static int a11y_starts_with(const char *line, int len, const char *key) {
    int k = a11y_strlen(key);
    if (len < k) return 0;
    for (int i = 0; i < k; i++) {
        if (line[i] != key[i]) return 0;
    }
    return 1;
}

static void a11y_parse(const char *buf, int len) {
    int i = 0;
    while (i < len) {
        int start = i;
        while (i < len && buf[i] != '\n') i++;
        int end = i;
        if (i < len) i++;

        int l = end - start;
        if (l <= 0) continue;

        const char *line = buf + start;
        if (a11y_starts_with(line, l, "sticky=") && l > 7) {
            g.sticky = (line[7] == '1') ? 1 : 0;
        } else if (a11y_starts_with(line, l, "filter=") && l > 7) {
            g.filter = (line[7] == '1') ? 1 : 0;
        } else if (a11y_starts_with(line, l, "mousekeys=") && l > 10) {
            g.mousekeys = (line[10] == '1') ? 1 : 0;
        }
    }
}

void a11y_init(void) {
    if (g.loaded) return;
    g.loaded = 1;

    g.sticky = 0;
    g.filter = 0;
    g.mousekeys = 0;
    g.pend_head = 0;
    g.pend_count = 0;
    g.event = A11Y_EV_NONE;

    void *fh = slyzfs_open(A11Y_CFG_PATH, "r");
    if (!fh) return;

    char buf[A11Y_CFG_MAX];
    int n = slyzfs_read(fh, (uint8_t *)buf, A11Y_CFG_MAX - 1);
    slyzfs_close(fh);
    if (n <= 0) return;

    buf[n] = '\0';
    a11y_parse(buf, n);
}

static void a11y_append_uint(char *out, int cap, int *pos, const char *key, int v) {
    int k = 0;
    while (key[k] && *pos < cap - 1) out[(*pos)++] = key[k++];
    if (*pos < cap - 1) out[(*pos)++] = (v ? '1' : '0');
    if (*pos < cap - 1) out[(*pos)++] = '\n';
}

static void a11y_save(void) {
    char out[A11Y_CFG_MAX];
    int o = 0;

    a11y_append_uint(out, (int)sizeof(out), &o, "sticky=", g.sticky);
    a11y_append_uint(out, (int)sizeof(out), &o, "filter=", g.filter);
    a11y_append_uint(out, (int)sizeof(out), &o, "mousekeys=", g.mousekeys);
    out[o] = '\0';

    int saved = slyzfs_get_uid();
    slyzfs_set_uid(0);
    void *fh = slyzfs_open(A11Y_CFG_PATH, "w");
    if (fh) {
        slyzfs_write(fh, (const uint8_t *)out, o);
        slyzfs_close(fh);
    }
    slyzfs_set_uid(saved);
}

/* ============================================================
 * 开关
 * ============================================================ */

int a11y_sticky(void) {
    if (!g.loaded) a11y_init();
    return g.sticky;
}

int a11y_filter(void) {
    if (!g.loaded) a11y_init();
    return g.filter;
}

int a11y_mousekeys(void) {
    if (!g.loaded) a11y_init();
    return g.mousekeys;
}

void a11y_set_sticky(int on) {
    if (!g.loaded) a11y_init();
    g.sticky = on ? 1 : 0;
    if (!g.sticky) {
        g.l_shift = 0;
        g.l_ctrl = 0;
        g.l_alt = 0;
    }
    g.shift_taps = 0;
    a11y_save();
}

void a11y_set_filter(int on) {
    if (!g.loaded) a11y_init();
    g.filter = on ? 1 : 0;
    if (!g.filter) {
        g.pend_head = 0;
        g.pend_count = 0;
    }
    a11y_save();
}

void a11y_set_mousekeys(int on) {
    if (!g.loaded) a11y_init();
    g.mousekeys = on ? 1 : 0;
    if (!g.mousekeys) {
        g.mk_up = g.mk_down = g.mk_left = g.mk_right = 0;
        g.mk_btn_down = 0;
        g.mk_click_pending = 0;
        g.mk_click_release = 0;
        g.mk_btn_edges = 0;
        g.mk_t0 = 0;
        g.mk_next_ms = 0;
    }
    a11y_save();
}

/* ============================================================
 * 键盘事件
 * ============================================================ */

int a11y_key_down(uint8_t code, uint32_t now_ms) {
    if (!g.loaded) a11y_init();

    if (code == SC_LSHIFT || code == SC_RSHIFT) {
        if (g.shift_held == 0) {
            g.shift_down_ms = now_ms;
            g.hold_fired = 0;
        }
        if (g.shift_held < 2) g.shift_held++;

        /* 粘滞键：按一次锁存，再按一次释放 */
        if (g.sticky) g.l_shift = !g.l_shift;
        return 0;
    }

    if (code == SC_CTRL) {
        if (g.sticky) g.l_ctrl = !g.l_ctrl;
        return 0;
    }

    if (code == SC_ALT) {
        g.alt_held = 1;
        if (g.sticky) g.l_alt = !g.l_alt;
        return 0;
    }

    /* NumLock 本身不产生字符，但 Alt+Shift+NumLock 是鼠标键的总开关。
     * 命中组合键时返回 1（消费），避免 keyboard.c 再翻转 NumLock
     * 状态——鼠标键要求 NumLock 关闭，自己把它打开就永远不生效。 */
    if (code == 0x45) {
        if (g.shift_held > 0 && g.alt_held) {
            a11y_set_mousekeys(!g.mousekeys);
            return 1;
        }
        return 0;
    }

    /* 普通键：清空连击计数，并消费掉锁存的修饰键
     * （粘滞键的语义是"一次只按一个键"，修饰键只作用于紧接着的一个键）。 */
    g.shift_taps = 0;
    if (g.sticky) {
        g.l_shift = 0;
        g.l_ctrl = 0;
        g.l_alt = 0;
    }

    if (!g.mousekeys) return 0;

    switch (code) {
    case KP_8: g.mk_up = 1; break;
    case KP_2: g.mk_down = 1; break;
    case KP_4: g.mk_left = 1; break;
    case KP_6: g.mk_right = 1; break;
    case KP_7: g.mk_up = 1; g.mk_left = 1; break;
    case KP_9: g.mk_up = 1; g.mk_right = 1; break;
    case KP_1: g.mk_down = 1; g.mk_left = 1; break;
    case KP_3: g.mk_down = 1; g.mk_right = 1; break;
    case KP_5: g.mk_click_pending = 1; break;
    case KP_0:
        if (!g.mk_btn_down) {
            g.mk_btn_down = 1;
            g.mk_btn_edges |= 1;   /* 按下沿 */
        }
        break;
    case KP_DOT:
        if (g.mk_btn_down) {
            g.mk_btn_down = 0;
            g.mk_btn_edges |= 2;   /* 抬起沿 */
        }
        break;
    default:
        break;
    }
    return 0;
}

void a11y_key_up(uint8_t code, uint32_t now_ms) {
    if (!g.loaded) a11y_init();

    if (code == SC_LSHIFT || code == SC_RSHIFT) {
        uint32_t dur = now_ms - g.shift_down_ms;
        if (g.shift_held > 0) g.shift_held--;

        /* 只有短按才计入连击；长按已经走筛选键路径。 */
        if (dur < A11Y_TAP_SHORT) {
            if (g.shift_taps == 0 ||
                now_ms - g.last_tap_ms > A11Y_SHIFT_TAP_GAP_MS) {
                g.shift_taps = 1;
            } else {
                g.shift_taps++;
            }
            g.last_tap_ms = now_ms;

            if (g.shift_taps >= A11Y_SHIFT_TAP_COUNT) {
                g.shift_taps = 0;
                if (!g.sticky) {
                    g.event = A11Y_EV_STICKY;
                } else {
                    /* 已开启时再连按 6 次就是关闭，不再询问 */
                    a11y_set_sticky(0);
                }
            }
        }
        return;
    }

    if (code == SC_CTRL || code == SC_ALT) {
        if (code == SC_ALT) g.alt_held = 0;
        return;
    }

    if (!g.mousekeys) return;

    switch (code) {
    case KP_8: g.mk_up = 0; break;
    case KP_2: g.mk_down = 0; break;
    case KP_4: g.mk_left = 0; break;
    case KP_6: g.mk_right = 0; break;
    case KP_7: g.mk_up = 0; g.mk_left = 0; break;
    case KP_9: g.mk_up = 0; g.mk_right = 0; break;
    case KP_1: g.mk_down = 0; g.mk_left = 0; break;
    case KP_3: g.mk_down = 0; g.mk_right = 0; break;
    default: break;
    }
}

int a11y_shift_latched(void) {
    return g.sticky && g.l_shift;
}

int a11y_ctrl_latched(void) {
    return g.sticky && g.l_ctrl;
}

int a11y_alt_latched(void) {
    return g.sticky && g.l_alt;
}

/* ============================================================
 * 筛选键
 * ============================================================ */

int a11y_filter_hold(char ch, uint32_t now_ms) {
    if (!g.loaded) a11y_init();
    if (!g.filter || ch == 0) return 0;

    /* 只过滤可打印字符。方向键（0xF0..0xFF 专用键码）与控制键
     * 保持即时响应，否则光标移动、Esc、回车都会多出 50ms 延迟。 */
    uint8_t uc = (uint8_t)ch;
    if (uc < 0x20u || uc >= 0xF0u) return 0;

    /* 防抖：同一字符在 50ms 内重复出现，视为手抖连击，直接丢弃。 */
    if (g.last_ch == ch && (now_ms - g.last_ch_ms) < A11Y_FILTER_DELAY_MS) {
        g.last_ch_ms = now_ms;
        return 1;
    }
    g.last_ch = ch;
    g.last_ch_ms = now_ms;

    if (g.pend_count >= A11Y_PEND_MAX) return 1;   /* 队列满：丢弃而不是乱序 */

    int idx = (g.pend_head + g.pend_count) % A11Y_PEND_MAX;
    g.pend[idx].ch = ch;
    g.pend[idx].due = now_ms + A11Y_FILTER_DELAY_MS;
    g.pend[idx].valid = 1;
    g.pend_count++;
    return 1;
}

int a11y_filter_poll(uint32_t now_ms, char *out) {
    if (!g.loaded) a11y_init();
    if (!g.filter || g.pend_count <= 0) return 0;

    struct A11yPending *p = &g.pend[g.pend_head];
    if (!p->valid) return 0;
    if ((int32_t)(now_ms - p->due) < 0) return 0;

    *out = p->ch;
    p->valid = 0;
    g.pend_head = (g.pend_head + 1) % A11Y_PEND_MAX;
    g.pend_count--;
    return 1;
}

/* ============================================================
 * 每帧推进
 * ============================================================ */

void a11y_tick(uint32_t now_ms) {
    if (!g.loaded) a11y_init();

    /* Shift 长按 7 秒：询问是否启用筛选键 */
    if (g.shift_held > 0 && !g.hold_fired &&
        (now_ms - g.shift_down_ms) >= A11Y_SHIFT_HOLD_MS) {
        g.hold_fired = 1;
        if (!g.filter) g.event = A11Y_EV_FILTER;
    }
}

int a11y_take_event(void) {
    int ev = g.event;
    g.event = A11Y_EV_NONE;
    return ev;
}

/* ============================================================
 * 鼠标键
 * ============================================================ */

void a11y_mousekeys_tick(uint32_t now_ms, int *dx, int *dy, int *buttons) {
    if (!g.loaded) a11y_init();

    if (dx) *dx = 0;
    if (dy) *dy = 0;
    if (buttons) *buttons = 0;

    if (!g.mousekeys) return;

    /* 5 键单击：本帧给出按下沿，下一帧补抬起沿，
     * 保证 GUI 的"点击"判定不会把按下和抬起合成同一个上升沿。 */
    if (g.mk_click_pending) {
        if (buttons) *buttons |= 1;
        g.mk_click_pending = 0;
        g.mk_click_release = 1;
        return;
    }
    if (g.mk_click_release) {
        if (buttons) *buttons |= 2;
        g.mk_click_release = 0;
    }

    /* 0 键产生的按住/释放边沿 */
    if (g.mk_btn_edges) {
        if (buttons) *buttons |= g.mk_btn_edges;
        g.mk_btn_edges = 0;
    }

    if (!g.mk_up && !g.mk_down && !g.mk_left && !g.mk_right) {
        g.mk_t0 = 0;
        g.mk_next_ms = 0;
        return;
    }

    if (g.mk_t0 == 0) g.mk_t0 = now_ms;
    if (g.mk_next_ms && (int32_t)(now_ms - g.mk_next_ms) < 0) return;

    /* 速度：起步 3px/步，每按住 1 秒 +3，上限 18px；步间隔 45ms。 */
    uint32_t held = now_ms - g.mk_t0;
    int speed = 3 + (int)(held / 1000u) * 3;
    if (speed > 18) speed = 18;

    if (dx) {
        if (g.mk_left) *dx -= speed;
        if (g.mk_right) *dx += speed;
    }
    if (dy) {
        if (g.mk_up) *dy -= speed;
        if (g.mk_down) *dy += speed;
    }
    g.mk_next_ms = now_ms + 45u;
}

int a11y_mousekeys_captured(void) {
    if (!g.loaded) a11y_init();
    return g.mousekeys;
}

void a11y_flush_keys(void) {
    if (!g.loaded) a11y_init();

    g.shift_held = 0;
    g.shift_taps = 0;
    g.hold_fired = 0;
    g.alt_held = 0;

    g.mk_up = 0;
    g.mk_down = 0;
    g.mk_left = 0;
    g.mk_right = 0;
    g.mk_btn_down = 0;
    g.mk_click_pending = 0;
    g.mk_click_release = 0;
    g.mk_btn_edges = 0;
    g.mk_t0 = 0;
    g.mk_next_ms = 0;

    g.pend_head = 0;
    g.pend_count = 0;
}
