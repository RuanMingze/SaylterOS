/* ============================================================
 * rcd.c - SaylterOS 远程控制被控端（Ring3 原生服务）
 * ------------------------------------------------------------
 * 架构：
 *   - 内核授予 PROC_CAP_NET | PROC_CAP_REMOTE；
 *   - 只读映射 backbuffer，按 32x32 tile 做差分与 RLE；
 *   - TLS 1.3 PSK 服务端（remote_tls.c），网络上看不到明文；
 *   - 默认关闭：etc\remote.cfg 不存在或 enabled=0 时不监听；
 *   - 单会话串行：同一时刻只服务一个控制端；
 *   - SYS_REMOTE_STAT 的 kick_seq 变化时立即断开全部会话。
 *
 * 配置 etc\remote.cfg：
 *   enabled=0|1
 *   port=8443
 *   allow_input=1
 *   max_fps=30
 *
 * 密钥 etc\remote.key：64 个十六进制字符（32 字节 PSK），
 * 由 shell 的 `remote enable`/`remote rotate-key` 生成。
 * ============================================================ */

#include <stdint.h>
#include "saylter_syscall.h"
#include "remote_proto.h"
#include "remote_tls.h"
#include "rcd_screen.h"
#include "ring3_lib.h"

#define RCD_CFG_MAX       4096
#define RCD_KEY_MAX       256
#define RCD_MSG_MAX       ((uint32_t)sizeof(struct RrpHeader) + RRP_TILE_MAX_BYTES)
#define RCD_INPUT_BUDGET  8
#define RCD_STATUS_EVERY  500u

struct RcdConfig {
    uint32_t enabled;
    uint32_t port;
    uint32_t allow_input;
    uint32_t max_fps;
};

static struct RcdConfig g_cfg;
static struct RcdScreen  g_screen;
static struct Tls13Conn *g_tls;
static uint8_t  g_psk[RRP_PSK_BYTES];
static uint8_t *g_msg;               /* 16 字节头 + 单条消息载荷 */
static uint32_t g_frame_id;
static uint32_t g_session_id;
static uint32_t g_sessions;
static uint32_t g_last_error;
static uint32_t g_last_kick;
static uint32_t g_last_status_ms;
static int      g_connected;

/* ============================================================
 * 配置与密钥
 * ============================================================ */

static void config_defaults(void) {
    g_cfg.enabled = 0;
    g_cfg.port = RRP_DEFAULT_PORT;
    g_cfg.allow_input = 1;
    g_cfg.max_fps = 30;
}

static int parse_u32(const char *s, uint32_t *out) {
    uint32_t v = 0;
    if (!s || !*s) return 0;
    for (const char *p = s; *p; p++) {
        if (*p < '0' || *p > '9') return 0;
        v = v * 10u + (uint32_t)(*p - '0');
        if (v > 1000000u) return 0;
    }
    *out = v;
    return 1;
}

static void config_parse(const char *text) {
    char line[192];
    int li = 0;
    for (int i = 0; ; i++) {
        char c = text[i];
        if (c == '\r') continue;
        if (c != '\n' && c != '\0') {
            if (li < (int)sizeof(line) - 1) line[li++] = c;
            continue;
        }
        line[li] = '\0';
        li = 0;

        int s = 0;
        while (line[s] == ' ' || line[s] == '\t') s++;
        if (line[s] == '\0' || line[s] == '#') {
            if (c == '\0') break;
            continue;
        }

        char *eq = line + s;
        while (*eq && *eq != '=') eq++;
        if (*eq == '=') {
            *eq = '\0';
            char *key = line + s;
            char *val = eq + 1;
            while (*val == ' ' || *val == '\t') val++;
            int vl = s_len(val);
            while (vl > 0 && (val[vl - 1] == ' ' || val[vl - 1] == '\t')) val[--vl] = '\0';

            if (s_icmp(key, "enabled") == 0) {
                g_cfg.enabled = (s_icmp(val, "1") == 0 || s_icmp(val, "true") == 0 ||
                                 s_icmp(val, "on") == 0) ? 1u : 0u;
            } else if (s_icmp(key, "port") == 0) {
                uint32_t v = 0;
                if (parse_u32(val, &v) && v >= RRP_MIN_PORT && v <= RRP_MAX_PORT) {
                    g_cfg.port = v;
                }
            } else if (s_icmp(key, "allow_input") == 0) {
                g_cfg.allow_input = (s_icmp(val, "1") == 0 || s_icmp(val, "true") == 0 ||
                                     s_icmp(val, "on") == 0) ? 1u : 0u;
            } else if (s_icmp(key, "max_fps") == 0) {
                uint32_t v = 0;
                if (parse_u32(val, &v) && v >= 1u && v <= 60u) g_cfg.max_fps = v;
            }
        }
        if (c == '\0') break;
    }
}

static int load_config(void) {
    config_defaults();
    int len = 0;
    uint8_t *buf = fs_read_all(RRP_CFG_PATH, &len, RCD_CFG_MAX);
    if (!buf) return 0;
    config_parse((const char *)buf);
    heap_release(buf);
    return 1;
}

/* 读取密钥文件：允许 CR/LF 与空白，但必须是 64 个十六进制字符。 */
static int load_key(void) {
    int len = 0;
    uint8_t *buf = fs_read_all(RRP_KEY_PATH, &len, RCD_KEY_MAX);
    if (!buf) {
        svc_log("[rcd] missing etc\\remote.key\n");
        return 0;
    }

    char hex[RRP_PSK_HEX_CHARS];
    int n = 0;
    for (int i = 0; i < len && n < (int)RRP_PSK_HEX_CHARS; i++) {
        char c = (char)buf[i];
        if (c == '\r' || c == '\n' || c == ' ' || c == '\t') continue;
        hex[n++] = c;
    }
    heap_release(buf);

    if (n != (int)RRP_PSK_HEX_CHARS) {
        svc_log("[rcd] remote.key must be 64 hex characters\n");
        return 0;
    }
    if (hex_decode(hex, RRP_PSK_HEX_CHARS, g_psk, RRP_PSK_BYTES) != (int)RRP_PSK_BYTES) {
        svc_log("[rcd] remote.key contains non-hex characters\n");
        return 0;
    }
    return 1;
}

/* ============================================================
 * 状态上报与发送
 * ============================================================ */

static void report_status(void) {
    struct RrpStatus st;
    m_zero(&st, sizeof(st));
    st.connected = g_connected ? 1u : 0u;
    st.sessions = g_sessions;
    st.last_error = g_last_error;
    sys_call3(SYS_REMOTE_STAT, 1, (long)(uintptr_t)&st, 0);
}

static uint32_t read_kick_seq(void) {
    struct RrpStatus st;
    m_zero(&st, sizeof(st));
    if ((long)sys_call3(SYS_REMOTE_STAT, 0, (long)(uintptr_t)&st, 0) != 0) {
        return g_last_kick;
    }
    return st.kick_seq;
}

static int send_msg(struct Tls13Conn *c, uint8_t type, uint32_t seq,
                    uint32_t aux, const uint8_t *payload, uint32_t len) {
    /* g_msg 容量 = 头 + RRP_TILE_MAX_BYTES；载荷不能超过 tile 缓冲。 */
    if (len > RRP_TILE_MAX_BYTES) return -1;
    struct RrpHeader h;
    h.magic = RRP_MAGIC;
    h.type = type;
    h.flags = 0;
    h.length = (uint16_t)len;
    h.seq = seq;
    h.aux = aux;
    m_copy(g_msg, &h, sizeof(h));
    if (len) m_copy(g_msg + sizeof(h), payload, len);
    return tls13_send_app(c, g_msg, (uint32_t)sizeof(h) + len);
}

static void send_disconnect(struct Tls13Conn *c, uint32_t reason) {
    if (!c || !c->handshaked) return;
    (void)send_msg(c, RRP_MSG_DISCONNECT, 0, reason, 0, 0);
}

static void session_close(struct Tls13Conn *c) {
    if (!c) return;
    /* 控制端可能正按着 Shift/Ctrl/Alt。断开时注入释放码，
     * 避免本地键盘被残留修饰键影响。 */
    sys_call4(SYS_INPUT_KEY, 0x2A, 0, 0, 0);
    sys_call4(SYS_INPUT_KEY, 0x1D, 0, 0, 0);
    sys_call4(SYS_INPUT_KEY, 0x38, 0, 0, 0);
    tls13_conn_close(c);
    g_connected = 0;
    report_status();
}

/* ============================================================
 * 输入与消息
 * ============================================================ */

static void handle_mouse(const uint8_t *p, uint32_t n) {
    if (n < sizeof(struct RrpMouseInput) || !g_cfg.allow_input) return;
    struct RrpMouseInput in;
    m_copy(&in, p, sizeof(in));
    sys_call4(SYS_INPUT_MOUSE,
              (long)(int32_t)in.x,
              (long)(int32_t)in.y,
              (long)(in.buttons & 0x07u),
              (long)(int32_t)in.wheel);
}

static void handle_key(const uint8_t *p, uint32_t n) {
    if (n < sizeof(struct RrpKeyInput) || !g_cfg.allow_input) return;
    struct RrpKeyInput in;
    m_copy(&in, p, sizeof(in));
    sys_call4(SYS_INPUT_KEY, (long)in.scancode, in.down ? 1 : 0,
              in.extended ? 1 : 0, 0);
}

static int process_message(struct Tls13Conn *c, uint32_t len) {
    if (len < sizeof(struct RrpHeader)) return -1;
    struct RrpHeader h;
    m_copy(&h, g_msg, sizeof(h));
    if (h.magic != RRP_MAGIC) return -1;
    if (h.length > len - (uint32_t)sizeof(h)) return -1;

    const uint8_t *payload = g_msg + sizeof(h);
    uint32_t plen = h.length;

    switch (h.type) {
    case RRP_MSG_HELLO: {
        if (plen < sizeof(struct RrpHello)) return -1;
        struct RrpHello hello;
        m_copy(&hello, payload, sizeof(hello));
        if (hello.version != RRP_VERSION) {
            send_msg(c, RRP_MSG_ERROR, 0, RRP_ERR_VERSION, 0, 0);
            return -2;
        }
        struct RrpHelloAck ack;
        ack.version = RRP_VERSION;
        ack.screen_w = g_screen.src_w;
        ack.screen_h = g_screen.src_h;
        ack.frame_w = RRP_FRAME_WIDTH;
        ack.frame_h = RRP_FRAME_HEIGHT;
        ack.tile_size = RRP_TILE_SIZE;
        ack.tile_cols = RRP_TILE_COLS;
        ack.tile_rows = RRP_TILE_ROWS;
        ack.session_id = ++g_session_id;
        ack.flags = (g_cfg.allow_input ? RRP_SRV_FLAG_INPUT : 0u) | RRP_SRV_FLAG_FULL;
        if (send_msg(c, RRP_MSG_HELLO_ACK, h.seq, 0,
                     (const uint8_t *)&ack, sizeof(ack)) != 0) {
            return -2;
        }
        g_sessions++;
        g_connected = 1;
        screen_begin_full(&g_screen);
        g_frame_id = 0;
        report_status();
        return 0;
    }
    case RRP_MSG_INPUT_MOUSE:
        handle_mouse(payload, plen);
        return 0;
    case RRP_MSG_INPUT_KEY:
        handle_key(payload, plen);
        return 0;
    case RRP_MSG_PING:
        send_msg(c, RRP_MSG_PONG, h.seq, 0, 0, 0);
        return 0;
    case RRP_MSG_DISCONNECT:
        return -2;
    default:
        return -1;
    }
}

/* ============================================================
 * 画面帧
 * ============================================================ */

static int send_frame(struct Tls13Conn *c) {
    if (!c || !c->handshaked) return -1;

    g_frame_id++;
    if (send_msg(c, RRP_MSG_FRAME_BEGIN, 0, g_frame_id, 0, 0) != 0) return -1;

    uint32_t count = 0;
    for (uint32_t idx = 0; idx < RRP_TILE_COUNT; idx++) {
        uint32_t n = screen_tile(&g_screen, idx, g_msg + sizeof(struct RrpHeader),
                                 RRP_TILE_MAX_BYTES);
        if (n == 0) continue;

        struct RrpHeader h;
        h.magic = RRP_MAGIC;
        h.type = RRP_MSG_FRAME_TILE;
        h.flags = 0;
        h.length = (uint16_t)n;
        h.seq = g_frame_id;
        h.aux = idx;
        m_copy(g_msg, &h, sizeof(h));
        if (tls13_send_app(c, g_msg, (uint32_t)sizeof(h) + n) != 0) return -1;
        count++;

        /* 长帧发送期间让出 CPU，保证 shell/GUI 与定时器不被饿死。 */
        if ((idx & 63u) == 63u) svc_yield();
    }

    if (send_msg(c, RRP_MSG_FRAME_END, count, g_frame_id, 0, 0) != 0) return -1;
    return 0;
}

/* ============================================================
 * 会话
 * ============================================================ */

static int accept_session(void) {
    int fd = net_accept_fd();
    if (fd < 0) return 0;

    if (!g_tls) {
        g_tls = (struct Tls13Conn *)heap_alloc((uint32_t)sizeof(struct Tls13Conn));
        if (!g_tls) {
            net_close_fd(fd);
            return 0;
        }
    }

    if (g_connected) {
        /* 单会话串行：已有控制端时不接受新会话。 */
        net_close_fd(fd);
        return 0;
    }

    svc_log("[rcd] session accepted, starting TLS 1.3 handshake\n");
    if (tls13_server_handshake(g_tls, fd, g_psk, RRP_HANDSHAKE_TIMEOUT_MS) != 0) {
        g_last_error = g_tls->error ? g_tls->error : RRP_ERR_PROTOCOL;
        svc_log_int("[rcd] handshake failed err=", (long)g_last_error);
        tls13_conn_close(g_tls);
        report_status();
        return 0;
    }

    svc_log("[rcd] TLS 1.3 established\n");
    g_connected = 1;
    g_last_error = 0;
    screen_begin_full(&g_screen);
    g_frame_id = 0;
    report_status();
    return 1;
}

static void session_pump(struct Tls13Conn *c) {
    /* 输入优先：每轮最多处理 8 条消息，避免大量输入拖住画面。 */
    for (int i = 0; i < RCD_INPUT_BUDGET; i++) {
        int n = tls13_recv_app(c, g_msg, RCD_MSG_MAX);
        if (n < 0) {
            g_last_error = c->error ? c->error : RRP_ERR_PROTOCOL;
            session_close(c);
            return;
        }
        if (n == 0) break;
        int rc = process_message(c, (uint32_t)n);
        if (rc == -2) {
            session_close(c);
            return;
        }
        if (rc < 0) {
            send_msg(c, RRP_MSG_ERROR, 0, RRP_ERR_BAD_FRAME, 0, 0);
            g_last_error = RRP_ERR_BAD_FRAME;
            session_close(c);
            return;
        }
    }

    uint32_t kick = read_kick_seq();
    if (g_last_kick != kick) {
        g_last_kick = kick;
        send_disconnect(c, RRP_CLOSE_KICKED);
        svc_log("[rcd] kickall: closing session\n");
        session_close(c);
    }
}

/* ============================================================
 * 入口
 * ============================================================ */

void __attribute__((section(".text.start"), noreturn)) _start(void) {
    svc_log("[rcd] SaylterOS remote control daemon starting\n");

    load_config();
    if (!g_cfg.enabled) {
        svc_log("[rcd] disabled by etc\\remote.cfg\n");
        for (;;) svc_wait(1000);
    }

    if (!load_key()) {
        g_last_error = RRP_ERR_INTERNAL;
        report_status();
        for (;;) svc_wait(1000);
    }

    if (!screen_init(&g_screen)) {
        g_last_error = RRP_ERR_INTERNAL;
        report_status();
        svc_log("[rcd] screen init failed\n");
        for (;;) svc_wait(1000);
    }

    g_msg = (uint8_t *)heap_alloc((uint32_t)sizeof(struct RrpHeader) + RRP_TILE_MAX_BYTES);
    if (!g_msg) {
        g_last_error = RRP_ERR_INTERNAL;
        report_status();
        for (;;) svc_wait(1000);
    }

    if (net_listen_port((int)g_cfg.port) != 0) {
        g_last_error = RRP_ERR_INTERNAL;
        report_status();
        svc_log("[rcd] listen failed\n");
        for (;;) svc_wait(1000);
    }
    svc_log_int("[rcd] listening on port ", (long)g_cfg.port);

    uint32_t interval = 1000u / (g_cfg.max_fps ? g_cfg.max_fps : 30u);
    if (interval < 16u) interval = 16u;
    uint32_t next_frame = svc_now_ms();
    g_last_kick = read_kick_seq();
    report_status();

    for (;;) {
        if (!g_connected) {
            accept_session();
            if (!g_connected) {
                /* 没有会话时低频轮询，把 CPU 让给系统。 */
                svc_wait(10);
                if ((uint32_t)(svc_now_ms() - g_last_status_ms) >= RCD_STATUS_EVERY) {
                    g_last_status_ms = svc_now_ms();
                    report_status();
                }
                continue;
            }
        }

        if (!g_tls || !g_tls->handshaked) {
            g_connected = 0;
            continue;
        }

        session_pump(g_tls);
        if (!g_connected) continue;

        uint32_t now = svc_now_ms();
        if ((int32_t)(now - next_frame) >= 0) {
            if (send_frame(g_tls) != 0) {
                g_last_error = RRP_ERR_INTERNAL;
                session_close(g_tls);
                next_frame = svc_now_ms();
                continue;
            }
            next_frame = svc_now_ms() + interval;
            if ((uint32_t)(svc_now_ms() - g_last_status_ms) >= RCD_STATUS_EVERY) {
                g_last_status_ms = svc_now_ms();
                report_status();
            }
        }

        /* 服务时间片还给内核；下一次 process_service_poll 从这里继续。 */
        svc_yield();
    }
}
