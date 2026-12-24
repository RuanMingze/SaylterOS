/* ============================================================
 * sns_client.c - SNS 推送客户端实现
 * ------------------------------------------------------------
 * 服务端接口（services/sns/README.md）：
 *   POST /v1/devices                      Bearer provision key
 *        { appId, deviceId, platform } -> { deviceToken, reused }
 *   GET  /v1/devices/<token>/messages     Bearer <token>
 *   POST /v1/devices/<token>/ack          Bearer <token>
 *        { ids: ["…"] }
 *
 * 设计取舍：
 *   1. 全部走异步 HTTP 任务（net_async_submit_post）。同步 HTTP 会让
 *      桌面主循环在 DNS/TLS 上冻住数秒，每 60 秒卡一次是不可接受的。
 *   2. 失败只记状态、不重试风暴：下一次周期到了自然会再试。
 *      断网期间本地通知不受任何影响——这是"两条链路独立"的硬要求。
 *   3. JSON 用极小解析器：只取自己需要的字段，不引入通用解析器。
 *      服务端返回体是固定形状，键名与顺序都由我们自己控制。
 *   4. 拉到的消息一律进 notification_send，应用名用 payload.appId
 *      （缺省用配置里的 app_id），所以同一个来源的通知会折叠成一组。
 * ============================================================ */

#include <stdint.h>

#include "sns_client.h"
#include "notification.h"
#include "net.h"
#include "vfs.h"
#include "clock.h"

/* ============================================================
 * 状态
 * ============================================================ */

#define SNS_CFG_MAX      2048
#define SNS_TOKEN_MAX    96
#define SNS_KEY_MAX      128
#define SNS_APPID_MAX    48
#define SNS_ENDPOINT_MAX 128

#define SNS_RETRY_MS     60000u
#define SNS_STARTUP_MS   5000u
#define SNS_JSON_MAX     16384

enum {
    SNS_OFF = 0,
    SNS_REGISTER_WAIT,
    SNS_REGISTER_RUN,
    SNS_PULL_WAIT,
    SNS_PULL_RUN,
    SNS_ACK_WAIT,
    SNS_ACK_RUN
};

static int      g_state = SNS_OFF;
static char     g_endpoint[SNS_ENDPOINT_MAX];
static char     g_app_id[SNS_APPID_MAX];
static char     g_provision[SNS_KEY_MAX];
static char     g_token[SNS_TOKEN_MAX];
static char     g_status[160];
static uint32_t g_next_ms = 0;
static int      g_ticket = -1;
/* ack 用的服务端消息 id（不是本地通知 id）：服务端按自己的 id 删库，
 * 拿本地 id 去 ack 等于确认了一个不存在的消息，下次还会拉回来。 */
static char     g_pending_ids[20][48];
static int      g_pending_n = 0;

/* 异步 HTTP 的输出缓冲。必须静态：异步任务运行期间调用方的栈已经
 * 返回，把指针指到局部数组就是野指针。 */
static char g_http_buf[SNS_JSON_MAX];

/* ============================================================
 * 小工具
 * ============================================================ */

static int s_strlen(const char *s) {
    int n = 0;
    while (s && s[n]) n++;
    return n;
}

static void s_copy(char *dst, const char *src, int cap) {
    int i = 0;
    if (cap <= 0) return;
    while (src && src[i] && i < cap - 1) {
        dst[i] = src[i];
        i++;
    }
    dst[i] = '\0';
}

static int s_streq(const char *a, const char *b) {
    int i = 0;
    if (!a || !b) return a == b;
    while (a[i] && b[i]) {
        if (a[i] != b[i]) return 0;
        i++;
    }
    return a[i] == b[i];
}

static void s_trim(char *s) {
    if (!s) return;
    int n = s_strlen(s);
    int st = 0;
    while (s[st] == ' ' || s[st] == '\t' || s[st] == '\r') st++;
    int en = n;
    while (en > st && (s[en - 1] == ' ' || s[en - 1] == '\t' ||
                       s[en - 1] == '\r' || s[en - 1] == '\n')) {
        en--;
    }
    int w = 0;
    for (int i = st; i < en; i++) s[w++] = s[i];
    s[w] = '\0';
}

/* 键值配置：一行 key=value，# 开头是注释。 */
static int s_cfg_get(const char *buf, const char *key, char *out, int cap) {
    int klen = s_strlen(key);
    const char *p = buf;
    while (p && *p) {
        const char *line = p;
        while (*p && *p != '\n') p++;
        int len = (int)(p - line);
        if (p && *p) p++;

        int i = 0;
        while (i < len && (line[i] == ' ' || line[i] == '\t')) i++;
        if (i >= len || line[i] == '#') continue;

        int k = 0;
        while (i + k < len && line[i + k] == key[k] && key[k]) k++;
        if (k != klen) continue;
        int j = i + klen;
        if (j >= len || line[j] != '=') continue;
        j++;
        while (j < len && (line[j] == ' ' || line[j] == '\t')) j++;

        int o = 0;
        while (j < len && o < cap - 1) {
            char ch = line[j++];
            if (ch == '\r') break;
            out[o++] = ch;
        }
        out[o] = '\0';
        s_trim(out);
        return 1;
    }
    return 0;
}

static uint32_t s_hash(const char *s) {
    uint32_t h = 2166136261u;
    while (s && *s) {
        h ^= (uint32_t)(uint8_t)(*s++);
        h *= 16777619u;
    }
    return h;
}

static void s_hex(char *out, uint32_t v, int digits) {
    static const char d[16] = { '0','1','2','3','4','5','6','7',
                                '8','9','a','b','c','d','e','f' };
    for (int i = digits - 1; i >= 0; i--) {
        out[i] = d[v & 0xFu];
        v >>= 4;
    }
    out[digits] = '\0';
}

static void s_set_status(const char *s) {
    s_copy(g_status, s ? s : "", (int)sizeof(g_status));
}

/* ============================================================
 * 设备标识
 * ------------------------------------------------------------
 * 与 T3 信任链的 device_id 是同一个值：换一套就等于同机被当成
 * 两台设备，SNS 会重复注册、通知重复拉取。
 * ============================================================ */

static int s_device_id(char *out, int cap) {
    char buf[64];
    void *fh = vfs_open(SNS_DEVICE_ID, "r");
    if (fh) {
        int n = vfs_read(fh, buf, (int)sizeof(buf) - 1);
        vfs_close(fh);
        if (n > 0) {
            buf[n] = '\0';
            s_trim(buf);
            if (buf[0]) {
                s_copy(out, buf, cap);
                return 1;
            }
        }
    }

    /* 没有就生成一个。种子用 TSC 与 RTC 秒：不追求密码学强度，
     * 只要"同一台机器每次生成同一个 id"由落盘保证即可。 */
    uint64_t seed = clock_tsc();
    uint32_t h1 = s_hash("saylter-device");
    uint32_t h2 = (uint32_t)(seed ^ (seed >> 32));
    char a[9], b[9];
    s_hex(a, h1 ^ h2, 8);
    s_hex(b, h2 * 2654435761u, 8);

    char id[24];
    int p = 0;
    for (int i = 0; a[i] && p < (int)sizeof(id) - 10; i++) id[p++] = a[i];
    id[p++] = '-';
    for (int i = 0; b[i] && p < (int)sizeof(id) - 1; i++) id[p++] = b[i];
    id[p] = '\0';

    fh = vfs_open(SNS_DEVICE_ID, "w");
    if (fh) {
        vfs_write(fh, id, s_strlen(id));
        vfs_close(fh);
    }
    s_copy(out, id, cap);
    return 1;
}

/* ============================================================
 * 配置
 * ============================================================ */

void sns_client_init(void) {
    g_state = SNS_OFF;
    g_token[0] = '\0';
    g_endpoint[0] = '\0';
    g_app_id[0] = '\0';
    g_provision[0] = '\0';
    g_status[0] = '\0';
    g_ticket = -1;
    g_pending_n = 0;

    if (!vfs_ready()) {
        s_set_status("sns: filesystem not ready");
        return;
    }

    char buf[SNS_CFG_MAX];
    void *fh = vfs_open(SNS_CFG_PATH, "r");
    if (!fh) {
        /* 没有配置 = 用户没打算用 SNS。这是合法状态，
         * 不是错误，不该在界面上标红。 */
        s_set_status("sns: not configured");
        return;
    }
    int n = vfs_read(fh, buf, (int)sizeof(buf) - 1);
    vfs_close(fh);
    if (n <= 0) {
        s_set_status("sns: empty config");
        return;
    }
    buf[n] = '\0';

    char enabled[8];
    if (s_cfg_get(buf, "enabled", enabled, (int)sizeof(enabled)) &&
        s_streq(enabled, "0")) {
        s_set_status("sns: disabled by config");
        return;
    }

    if (!s_cfg_get(buf, "endpoint", g_endpoint, (int)sizeof(g_endpoint)) ||
        !g_endpoint[0]) {
        s_set_status("sns: endpoint missing");
        return;
    }
    if (!s_cfg_get(buf, "app_id", g_app_id, (int)sizeof(g_app_id)) ||
        !g_app_id[0]) {
        s_copy(g_app_id, "saylter", (int)sizeof(g_app_id));
    }
    (void)s_cfg_get(buf, "provision_key", g_provision, (int)sizeof(g_provision));
    (void)s_cfg_get(buf, "token", g_token, (int)sizeof(g_token));

    g_next_ms = net_now_ms() + SNS_STARTUP_MS;

    if (g_token[0]) {
        g_state = SNS_PULL_WAIT;
        s_set_status("sns: ready");
    } else if (g_provision[0]) {
        g_state = SNS_REGISTER_WAIT;
        s_set_status("sns: registering");
    } else {
        g_state = SNS_OFF;
        s_set_status("sns: no token and no provision key");
    }
}

int sns_client_ready(void) {
    return g_state != SNS_OFF && g_token[0] != '\0';
}

const char *sns_client_status(void) {
    return g_status[0] ? g_status : "sns: idle";
}

void sns_client_pull_now(void) {
    if (!sns_client_ready()) return;
    g_state = SNS_PULL_WAIT;
    g_next_ms = net_now_ms();
}

/* ============================================================
 * JSON 提取
 * ------------------------------------------------------------
 * 只处理服务端返回体里出现的形状：
 *   { "deviceToken": "…", "reused": false }
 *   { "messages": [ { "id": "…", "payload": { "title": "…",
 *                      "body": "…", "delivery": "queue" } } ] }
 * 字符串转义只处理 \" 与 \\：通知正文里的换行由服务端 JSON 编码，
 * 我们保留原始字节，渲染层按普通字符处理。
 * ============================================================ */

/* 在 [from, end) 里找 "key"，返回值起始（引号后）或 0。 */
static const char *s_json_str(const char *from, const char *end,
                              const char *key, int *out_len) {
    int klen = s_strlen(key);
    if (out_len) *out_len = 0;
    if (!from || !end) return 0;

    for (const char *p = from; p + klen + 2 < end; p++) {
        if (*p != '"') continue;
        int k = 0;
        while (k < klen && p[1 + k] == key[k]) k++;
        if (k != klen || p[1 + k] != '"') continue;

        const char *q = p + 2 + klen;
        while (q < end && (*q == ' ' || *q == '\t')) q++;
        if (q >= end || *q != ':') continue;
        q++;
        while (q < end && (*q == ' ' || *q == '\t')) q++;
        if (q >= end || *q != '"') continue;
        q++;

        const char *s = q;
        while (q < end && *q != '"') {
            if (*q == '\\' && q + 1 < end) q++;
            q++;
        }
        if (out_len) *out_len = (int)(q - s);
        return s;
    }
    return 0;
}

static void s_json_copy(char *dst, int cap, const char *s, int len) {
    int o = 0;
    for (int i = 0; i < len && o < cap - 1; i++) {
        if (s[i] == '\\' && i + 1 < len) {
            i++;
            char c = s[i];
            if (c == 'n') c = '\n';
            else if (c == 't') c = '\t';
            dst[o++] = c;
            continue;
        }
        dst[o++] = s[i];
    }
    dst[o] = '\0';
}

/* ============================================================
 * 请求构造
 * ============================================================ */

static int s_append(char *buf, int cap, int *pos, const char *s) {
    while (s && *s && *pos < cap - 1) buf[(*pos)++] = *s++;
    buf[*pos] = '\0';
    return *pos;
}

static void s_start_register(void) {
    char dev[64];
    s_device_id(dev, (int)sizeof(dev));

    char body[320];
    int p = 0;
    s_append(body, (int)sizeof(body), &p, "{\"appId\":\"");
    s_append(body, (int)sizeof(body), &p, g_app_id);
    s_append(body, (int)sizeof(body), &p, "\",\"deviceId\":\"");
    s_append(body, (int)sizeof(body), &p, dev);
    s_append(body, (int)sizeof(body), &p, "\",\"platform\":\"saylter\"}");

    char url[SNS_ENDPOINT_MAX + 32];
    int u = 0;
    s_append(url, (int)sizeof(url), &u, g_endpoint);
    s_append(url, (int)sizeof(url), &u, "/v1/devices");

    int t = net_async_submit_post(url, body, p, g_provision,
                                  g_http_buf, (int)sizeof(g_http_buf), 0);
    if (t < 0) {
        s_set_status("sns: register submit failed");
        g_state = SNS_REGISTER_WAIT;
        g_next_ms = net_now_ms() + SNS_RETRY_MS;
        return;
    }
    g_ticket = t;
    g_state = SNS_REGISTER_RUN;
    s_set_status("sns: registering");
}

static void s_start_pull(void) {
    char url[SNS_ENDPOINT_MAX + 128];
    int u = 0;
    s_append(url, (int)sizeof(url), &u, g_endpoint);
    s_append(url, (int)sizeof(url), &u, "/v1/devices/");
    s_append(url, (int)sizeof(url), &u, g_token);
    s_append(url, (int)sizeof(url), &u, "/messages?limit=20");

    /* 拉取走带 Bearer 的 GET：服务端只认 GET /messages。 */
    int t = net_async_submit_get_auth(url, g_token,
                                      g_http_buf, (int)sizeof(g_http_buf), 0);
    if (t < 0) {
        s_set_status("sns: pull submit failed");
        g_state = SNS_PULL_WAIT;
        g_next_ms = net_now_ms() + SNS_RETRY_MS;
        return;
    }
    g_ticket = t;
    g_state = SNS_PULL_RUN;
    s_set_status("sns: pulling");
}
static void s_start_ack(void) {
    if (g_pending_n <= 0) {
        g_state = SNS_PULL_WAIT;
        g_next_ms = net_now_ms() + SNS_RETRY_MS;
        return;
    }

    char body[640];
    int p = 0;
    s_append(body, (int)sizeof(body), &p, "{\"ids\":[");
    for (int i = 0; i < g_pending_n; i++) {
        if (i) s_append(body, (int)sizeof(body), &p, ",");
        s_append(body, (int)sizeof(body), &p, "\"");
        s_append(body, (int)sizeof(body), &p, g_pending_ids[i]);
        s_append(body, (int)sizeof(body), &p, "\"");
    }
    s_append(body, (int)sizeof(body), &p, "]}");

    char url[SNS_ENDPOINT_MAX + 128];
    int u = 0;
    s_append(url, (int)sizeof(url), &u, g_endpoint);
    s_append(url, (int)sizeof(url), &u, "/v1/devices/");
    s_append(url, (int)sizeof(url), &u, g_token);
    s_append(url, (int)sizeof(url), &u, "/ack");

    int t = net_async_submit_post(url, body, p, g_token,
                                  g_http_buf, (int)sizeof(g_http_buf), 0);
    if (t < 0) {
        s_set_status("sns: ack submit failed");
        g_state = SNS_PULL_WAIT;
        g_next_ms = net_now_ms() + SNS_RETRY_MS;
        g_pending_n = 0;
        return;
    }
    g_ticket = t;
    g_state = SNS_ACK_RUN;
    s_set_status("sns: acking");
}

/* ============================================================
 * 结果处理
 * ============================================================ */

static void s_handle_register(int code, int len) {
    if (code < 200 || code >= 300 || len <= 0) {
        s_set_status("sns: register failed");
        g_state = SNS_REGISTER_WAIT;
        g_next_ms = net_now_ms() + SNS_RETRY_MS;
        return;
    }

    const char *end = g_http_buf + len;
    int tlen = 0;
    const char *t = s_json_str(g_http_buf, end, "deviceToken", &tlen);
    if (!t || tlen <= 0 || tlen >= (int)sizeof(g_token)) {
        s_set_status("sns: register reply has no token");
        g_state = SNS_REGISTER_WAIT;
        g_next_ms = net_now_ms() + SNS_RETRY_MS;
        return;
    }
    s_json_copy(g_token, (int)sizeof(g_token), t, tlen);

    /* 把 token 写回配置：下次启动直接拉取，不必再注册。
     * 这里是一次小文件改写，只发生在注册成功时，不涉及热路径。 */
    char cfg[SNS_CFG_MAX];
    int cp = 0;
    s_append(cfg, (int)sizeof(cfg), &cp, "enabled=1\n");
    s_append(cfg, (int)sizeof(cfg), &cp, "endpoint=");
    s_append(cfg, (int)sizeof(cfg), &cp, g_endpoint);
    s_append(cfg, (int)sizeof(cfg), &cp, "\napp_id=");
    s_append(cfg, (int)sizeof(cfg), &cp, g_app_id);
    s_append(cfg, (int)sizeof(cfg), &cp, "\nprovision_key=");
    s_append(cfg, (int)sizeof(cfg), &cp, g_provision);
    s_append(cfg, (int)sizeof(cfg), &cp, "\ntoken=");
    s_append(cfg, (int)sizeof(cfg), &cp, g_token);
    s_append(cfg, (int)sizeof(cfg), &cp, "\n");

    void *fh = vfs_open(SNS_CFG_PATH, "w");
    if (fh) {
        vfs_write(fh, cfg, cp);
        vfs_close(fh);
    }

    s_set_status("sns: registered");
    g_state = SNS_PULL_WAIT;
    g_next_ms = net_now_ms() + 1000u;
}

static void s_handle_pull(int code, int len) {
    if (code < 200 || code >= 300 || len <= 0) {
        s_set_status("sns: pull failed (offline?)");
        g_state = SNS_PULL_WAIT;
        g_next_ms = net_now_ms() + SNS_RETRY_MS;
        return;
    }

    const char *end = g_http_buf + len;
    const char *msg = g_http_buf;
    int parsed = 0;

    g_pending_n = 0;

    /* 每条消息对象：找下一个 "payload"，再取 title/body/delivery。
     * 消息 id 在 payload 之前，所以先取 id 再往前走。 */
    for (int guard = 0; guard < 32; guard++) {
        const char *obj = msg;
        const char *pay = 0;
        for (const char *p = obj; p + 9 < end; p++) {
            if (p[0] == '"' && p[1] == 'p' && p[2] == 'a' && p[3] == 'y' &&
                p[4] == 'l' && p[5] == 'o' && p[6] == 'a' && p[7] == 'd' &&
                p[8] == '"') {
                pay = p;
                break;
            }
        }
        if (!pay) break;

        int tlen = 0, blen = 0, dlen = 0;
        const char *t = s_json_str(pay, end, "title", &tlen);
        const char *b = s_json_str(pay, end, "body", &blen);
        const char *d = s_json_str(pay, end, "delivery", &dlen);

        /* 服务端消息 id 在 payload 之前：只在 [msg, pay) 里找，
         * 否则会抓到下一条的 id。 */
        int sid_len = 0;
        const char *sid = s_json_str(msg, pay, "id", &sid_len);

        char title[SAYLTER_NOTIFY_TITLE_MAX];
        char body[SAYLTER_NOTIFY_BODY_MAX];
        title[0] = '\0';
        body[0] = '\0';
        if (t && tlen > 0) s_json_copy(title, (int)sizeof(title), t, tlen);
        if (b && blen > 0) s_json_copy(body, (int)sizeof(body), b, blen);

        if (title[0] || body[0]) {
            struct SaylterNotifySend req;
            uint8_t *raw = (uint8_t *)&req;
            for (uint32_t i = 0; i < (uint32_t)sizeof(req); i++) raw[i] = 0;

            s_copy(req.title, title, SAYLTER_NOTIFY_TITLE_MAX);
            s_copy(req.body, body, SAYLTER_NOTIFY_BODY_MAX);
            req.buttons = 0;
            req.hook_func = SAYLTER_NOTIFY_NO_HOOK;

            if (d && dlen >= 5 && d[0] == 'l') {
                req.delivery = SAYLTER_NOTIFY_LAUNCH;
            } else if (d && dlen >= 5 && d[0] == 'd') {
                req.delivery = SAYLTER_NOTIFY_DROP;
            } else {
                req.delivery = SAYLTER_NOTIFY_QUEUE;
            }

            int nid = notification_send(g_app_id, 0, &req, SAYLTER_NOTIFY_NO_HOOK);
            if (nid > 0 && sid && sid_len > 0 &&
                sid_len < (int)sizeof(g_pending_ids[0]) &&
                g_pending_n < (int)(sizeof(g_pending_ids) /
                                    sizeof(g_pending_ids[0]))) {
                s_json_copy(g_pending_ids[g_pending_n++],
                            (int)sizeof(g_pending_ids[0]), sid, sid_len);
            }
            parsed++;
        }

        /* 前进到这条消息的 payload 之后，避免同一条被解析两次。 */
        msg = pay + 9;
    }

    if (parsed > 0) {
        char txt[64];
        int p = 0;
        const char *head = "sns: pulled ";
        while (*head && p < (int)sizeof(txt) - 1) txt[p++] = *head++;
        if (parsed >= 100 && p < (int)sizeof(txt) - 1) txt[p++] = (char)('0' + (parsed / 100) % 10);
        if (parsed >= 10 && p < (int)sizeof(txt) - 1) txt[p++] = (char)('0' + (parsed / 10) % 10);
        if (p < (int)sizeof(txt) - 1) txt[p++] = (char)('0' + parsed % 10);
        txt[p] = '\0';
        s_set_status(txt);
        g_state = SNS_ACK_WAIT;
        g_next_ms = net_now_ms() + 200u;
        return;
    }

    s_set_status("sns: idle");
    g_state = SNS_PULL_WAIT;
    g_next_ms = net_now_ms() + SNS_RETRY_MS;
}

/* ============================================================
 * 每帧推进
 * ============================================================ */

void sns_client_tick(void) {
    if (g_state == SNS_OFF) return;

    uint32_t now = net_now_ms();

    switch (g_state) {
    case SNS_REGISTER_WAIT:
        if ((int32_t)(now - g_next_ms) < 0) return;
        s_start_register();
        return;

    case SNS_REGISTER_RUN: {
        int code = 0, len = 0;
        uint32_t total = 0;
        int st = net_async_take(g_ticket, &code, &len, &total);
        (void)total;
        if (st != NET_ASYNC_DONE && st != NET_ASYNC_FAILED) return;
        g_ticket = -1;
        s_handle_register(code, len);
        return;
    }

    case SNS_PULL_WAIT:
        if ((int32_t)(now - g_next_ms) < 0) return;
        if (!g_token[0]) {
            g_state = SNS_OFF;
            return;
        }
        s_start_pull();
        return;

    case SNS_PULL_RUN: {
        int code = 0, len = 0;
        uint32_t total = 0;
        int st = net_async_take(g_ticket, &code, &len, &total);
        (void)total;
        if (st != NET_ASYNC_DONE && st != NET_ASYNC_FAILED) return;
        g_ticket = -1;
        s_handle_pull(code, len);
        return;
    }

    case SNS_ACK_WAIT:
        if ((int32_t)(now - g_next_ms) < 0) return;
        s_start_ack();
        return;

    case SNS_ACK_RUN: {
        int code = 0, len = 0;
        uint32_t total = 0;
        int st = net_async_take(g_ticket, &code, &len, &total);
        (void)total;
        (void)code;
        (void)len;
        if (st != NET_ASYNC_DONE && st != NET_ASYNC_FAILED) return;
        g_ticket = -1;
        g_pending_n = 0;
        g_state = SNS_PULL_WAIT;
        g_next_ms = net_now_ms() + SNS_RETRY_MS;
        s_set_status("sns: idle");
        return;
    }

    default:
        g_state = SNS_OFF;
        return;
    }
}
