/* ============================================================
 * sited.c - SaylterOS 静态网站服务（Pro 独占，Ring3 原生服务）
 * ------------------------------------------------------------
 * 配置 etc\site.cfg：
 *   enabled=1        开机是否自动启动
 *   port=80          监听端口（支持 80）
 *   root=srv\www     站点根目录（必须在 srv 子树内）
 *   index=index.html 目录默认页
 *   listing=1        无默认页时是否输出目录列表
 *
 * 只实现静态资源的 GET/HEAD/OPTIONS；不支持上传与脚本执行。
 * ============================================================ */

#include <stdint.h>
#include "saylter_syscall.h"
#include "ring3_lib.h"
#include "remote_tls.h"
#include "site_pem.h"

#define SITE_CFG_PATH       "etc\\site.cfg"
#define SITE_ROOT_DEF       "srv\\www"
#define SITE_INDEX_DEF      "index.html"
#define SITE_PORT_DEF       80u
#define SITE_REQ_MAX        4096
#define SITE_PATH_MAX       512
#define SITE_CHUNK          8192
#define SITE_HEADER_TIMEOUT 10000u
#define SITE_LIST_MAX       96

struct SiteConfig {
    uint32_t enabled;
    uint32_t port;
    uint32_t listing;
    uint32_t http;
    uint32_t https;
    uint32_t https_port;
    char     root[64];
    char     index[64];
};

static struct SiteConfig    g_cfg;
static uint8_t             *g_io;
static struct SaylterStat  *g_list;
static int                  g_listen_port;
static struct SitePem       g_pem;
static struct Tls13Conn    *g_tls;
static int                  g_https_active;
static int                  g_secure;
static uint32_t             g_https_port;

/* ============================================================
 * 小工具
 * ============================================================ */

static void append_u32(char *buf, int cap, uint32_t v) {
    char tmp[12];
    int n = 0;
    if (v == 0) tmp[n++] = '0';
    while (v > 0 && n < 10) {
        tmp[n++] = (char)('0' + (v % 10u));
        v /= 10u;
    }
    int len = s_len(buf);
    while (n > 0 && len < cap - 1) buf[len++] = tmp[--n];
    buf[len] = '\0';
}

static int conn_recv(int fd, void *buf, int len) {
    if (g_secure) return tls13_recv_app(g_tls, (uint8_t *)buf, (uint32_t)len);
    return net_recv_fd(fd, buf, (uint32_t)len);
}

static void close_conn(int fd) {
    if (g_secure) {
        tls13_close_notify(g_tls);
        tls13_conn_close(g_tls);
        g_secure = 0;
    } else {
        net_close_fd(fd);
    }
}

static int send_all(int fd, const void *data, int len) {
    const uint8_t *p = (const uint8_t *)data;
    int done = 0;
    while (done < len) {
        if (g_secure) {
            uint32_t chunk = (uint32_t)(len - done);
            if (chunk > 16384u) chunk = 16384u;
            if (tls13_send_app(g_tls, p + done, chunk) != 0) return -1;
            done += (int)chunk;
        } else {
            int n = net_send_fd(fd, p + done, (uint32_t)(len - done));
            if (n <= 0) return -1;
            done += n;
        }
    }
    return 0;
}

static int send_str(int fd, const char *s) { return send_all(fd, s, s_len(s)); }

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

static void html_escape(char *dst, int cap, const char *src) {
    int o = 0;
    for (const char *p = src; p && *p && o < cap - 8; p++) {
        switch (*p) {
        case '&':  s_copy(dst + o, cap - o, "&amp;");  o += 5; break;
        case '<':  s_copy(dst + o, cap - o, "&lt;");   o += 4; break;
        case '>':  s_copy(dst + o, cap - o, "&gt;");   o += 4; break;
        case '"':  s_copy(dst + o, cap - o, "&quot;"); o += 6; break;
        case '\'': s_copy(dst + o, cap - o, "&#39;");  o += 5; break;
        default:   dst[o++] = *p; break;
        }
    }
    dst[o] = '\0';
}

static int url_safe(unsigned char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
           (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.' || c == '~';
}

/* 保留 '/' 作为路径分隔符，其余不安全字节做 %XX。 */
static void url_encode_path(char *dst, int cap, const char *src) {
    static const char hex[] = "0123456789ABCDEF";
    int o = 0;
    for (const char *p = src; p && *p && o < cap - 4; p++) {
        unsigned char c = (unsigned char)*p;
        if (url_safe(c) || c == '/') {
            dst[o++] = (char)c;
        } else {
            dst[o++] = '%';
            dst[o++] = hex[(c >> 4) & 0xF];
            dst[o++] = hex[c & 0xF];
        }
    }
    dst[o] = '\0';
}

/* ============================================================
 * 配置
 * ============================================================ */

static void config_defaults(void) {
    g_cfg.enabled = 0;
    g_cfg.port = SITE_PORT_DEF;
    g_cfg.listing = 1;
    g_cfg.http = 1;
    g_cfg.https = 1;
    g_cfg.https_port = 443;
    s_copy(g_cfg.root, (int)sizeof(g_cfg.root), SITE_ROOT_DEF);
    s_copy(g_cfg.index, (int)sizeof(g_cfg.index), SITE_INDEX_DEF);
}

static int root_allowed(const char *root) {
    if (!root) return 0;
    if (s_ncmp(root, "srv", 3) != 0) return 0;
    if (root[3] != '\0' && root[3] != '\\') return 0;
    if (root[3] == '\0') return 0;
    for (const char *p = root; *p; p++) {
        if (*p == ':' || (unsigned char)*p < 0x20) return 0;
        if (p[0] == '.' && p[1] == '.' &&
            (p[2] == '\\' || p[2] == '\0' || p[2] == '/')) return 0;
    }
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
                if (parse_u32(val, &v) && v > 0 && v <= 65535u) g_cfg.port = v;
            } else if (s_icmp(key, "listing") == 0) {
                g_cfg.listing = (s_icmp(val, "0") == 0 || s_icmp(val, "false") == 0 ||
                                 s_icmp(val, "off") == 0) ? 0u : 1u;
            } else if (s_icmp(key, "http") == 0) {
                g_cfg.http = (s_icmp(val, "0") == 0 || s_icmp(val, "false") == 0 ||
                              s_icmp(val, "off") == 0) ? 0u : 1u;
            } else if (s_icmp(key, "https") == 0) {
                g_cfg.https = (s_icmp(val, "0") == 0 || s_icmp(val, "false") == 0 ||
                               s_icmp(val, "off") == 0) ? 0u : 1u;
            } else if (s_icmp(key, "https_port") == 0) {
                uint32_t v = 0;
                if (parse_u32(val, &v) && v > 0 && v <= 65535u) g_cfg.https_port = v;
            } else if (s_icmp(key, "root") == 0) {
                if (root_allowed(val)) s_copy(g_cfg.root, (int)sizeof(g_cfg.root), val);
            } else if (s_icmp(key, "index") == 0) {
                if (val[0] && val[0] != '.' && s_len(val) < (int)sizeof(g_cfg.index)) {
                    int bad = 0;
                    for (const char *p = val; *p; p++) {
                        if (*p == '\\' || *p == '/' || *p == ':' ||
                            (unsigned char)*p < 0x20) bad = 1;
                    }
                    if (!bad) s_copy(g_cfg.index, (int)sizeof(g_cfg.index), val);
                }
            }
        }
        if (c == '\0') break;
    }
}

static void load_config(void) {
    config_defaults();
    int len = 0;
    uint8_t *buf = fs_read_all(SITE_CFG_PATH, &len, 4096);
    if (!buf) return;
    config_parse((const char *)buf);
    heap_release(buf);
}

static int fs_mkdir_path(const char *path) {
    return (int)sys_call3(SYS_FS_MKDIR, (long)(uintptr_t)path, 0, 0);
}

static int fs_list_path(const char *path, struct SaylterStat *out, int max) {
    return (int)sys_call3(SYS_FS_LIST, (long)(uintptr_t)path,
                          (long)(uintptr_t)out, (long)max);
}

/* ============================================================
 * HTTP 响应
 * ============================================================ */

static const char *mime_type(const char *name) {
    const char *dot = 0;
    for (const char *p = name; *p; p++) if (*p == '.') dot = p;
    if (!dot) return "application/octet-stream";
    const char *e = dot + 1;

    if (s_icmp(e, "html") == 0 || s_icmp(e, "htm") == 0) return "text/html; charset=utf-8";
    if (s_icmp(e, "css") == 0)  return "text/css; charset=utf-8";
    if (s_icmp(e, "js") == 0 || s_icmp(e, "mjs") == 0) return "text/javascript; charset=utf-8";
    if (s_icmp(e, "json") == 0) return "application/json; charset=utf-8";
    if (s_icmp(e, "txt") == 0 || s_icmp(e, "md") == 0) return "text/plain; charset=utf-8";
    if (s_icmp(e, "xml") == 0)  return "application/xml; charset=utf-8";
    if (s_icmp(e, "svg") == 0)  return "image/svg+xml";
    if (s_icmp(e, "png") == 0)  return "image/png";
    if (s_icmp(e, "jpg") == 0 || s_icmp(e, "jpeg") == 0) return "image/jpeg";
    if (s_icmp(e, "gif") == 0)  return "image/gif";
    if (s_icmp(e, "webp") == 0) return "image/webp";
    if (s_icmp(e, "ico") == 0)  return "image/x-icon";
    if (s_icmp(e, "woff") == 0) return "font/woff";
    if (s_icmp(e, "woff2") == 0) return "font/woff2";
    if (s_icmp(e, "ttf") == 0)  return "font/ttf";
    if (s_icmp(e, "otf") == 0)  return "font/otf";
    if (s_icmp(e, "wasm") == 0) return "application/wasm";
    if (s_icmp(e, "pdf") == 0)  return "application/pdf";
    if (s_icmp(e, "mp3") == 0)  return "audio/mpeg";
    if (s_icmp(e, "ogg") == 0)  return "audio/ogg";
    if (s_icmp(e, "mp4") == 0)  return "video/mp4";
    if (s_icmp(e, "webm") == 0) return "video/webm";
    if (s_icmp(e, "zip") == 0)  return "application/zip";
    return "application/octet-stream";
}

static int send_header(int fd, int code, const char *reason, const char *ctype,
                       int content_len, const char *extra) {
    char hdr[768];
    hdr[0] = '\0';
    s_cat(hdr, (int)sizeof(hdr), "HTTP/1.1 ");
    append_u32(hdr, (int)sizeof(hdr), (uint32_t)code);
    s_cat(hdr, (int)sizeof(hdr), " ");
    s_cat(hdr, (int)sizeof(hdr), reason);
    s_cat(hdr, (int)sizeof(hdr), "\r\n");
    if (ctype) {
        s_cat(hdr, (int)sizeof(hdr), "Content-Type: ");
        s_cat(hdr, (int)sizeof(hdr), ctype);
        s_cat(hdr, (int)sizeof(hdr), "\r\n");
    }
    if (content_len >= 0) {
        s_cat(hdr, (int)sizeof(hdr), "Content-Length: ");
        append_u32(hdr, (int)sizeof(hdr), (uint32_t)content_len);
        s_cat(hdr, (int)sizeof(hdr), "\r\n");
    }
    if (extra) s_cat(hdr, (int)sizeof(hdr), extra);
    s_cat(hdr, (int)sizeof(hdr), "Cache-Control: no-cache\r\n");
    s_cat(hdr, (int)sizeof(hdr), "X-Content-Type-Options: nosniff\r\n");
    s_cat(hdr, (int)sizeof(hdr), "Connection: close\r\n\r\n");
    return send_str(fd, hdr);
}

static int send_error(int fd, int code, const char *reason, int head_only) {
    char body[256];
    char esc[128];
    html_escape(esc, (int)sizeof(esc), reason);
    body[0] = '\0';
    s_cat(body, (int)sizeof(body), "<!doctype html><meta charset=\"utf-8\">"
          "<title>");
    s_cat(body, (int)sizeof(body), esc);
    s_cat(body, (int)sizeof(body), "</title><h1>");
    append_u32(body, (int)sizeof(body), (uint32_t)code);
    s_cat(body, (int)sizeof(body), " ");
    s_cat(body, (int)sizeof(body), esc);
    s_cat(body, (int)sizeof(body), "</h1>");
    int len = s_len(body);
    if (send_header(fd, code, reason, "text/html; charset=utf-8", len, 0) != 0) return -1;
    if (!head_only) return send_all(fd, body, len);
    return 0;
}

static int serve_file(int fd, const char *path, int head_only) {
    struct SaylterStat st;
    if (fs_stat_path(path, &st) != 0 || st.type != 1) {
        return send_error(fd, 404, "Not Found", head_only);
    }
    if (st.size > 0x7FFFFFFFu) return send_error(fd, 403, "Forbidden", head_only);
    int f = fs_open_path(path, 0);
    if (f < 0) return send_error(fd, 403, "Forbidden", head_only);

    const char *slash = path;
    for (const char *p = path; *p; p++) if (*p == '\\' || *p == '/') slash = p + 1;

    if (send_header(fd, 200, "OK", mime_type(slash), (int)st.size, 0) != 0) {
        fs_close_fd(f);
        return -1;
    }
    if (head_only) {
        fs_close_fd(f);
        return 0;
    }

    uint32_t left = st.size;
    while (left > 0) {
        int want = left > SITE_CHUNK ? SITE_CHUNK : (int)left;
        int n = fs_read_fd(f, g_io, (uint32_t)want);
        if (n <= 0) break;
        if (send_all(fd, g_io, n) != 0) {
            fs_close_fd(f);
            return -1;
        }
        left -= (uint32_t)n;
    }
    fs_close_fd(f);
    return 0;
}

static int serve_listing(int fd, const char *rel, const char *full, int head_only) {
    char title[512];
    char base[512];
    char enc[1024];
    char row[1024];
    char name[512];

    s_copy(title, (int)sizeof(title), "/");
    s_cat(title, (int)sizeof(title), rel);

    html_escape(base, (int)sizeof(base), title);

    if (send_header(fd, 200, "OK", "text/html; charset=utf-8", -1, 0) != 0) return -1;
    if (head_only) return 0;

    if (send_str(fd, "<!doctype html><meta charset=\"utf-8\"><title>Index of ") != 0) return -1;
    if (send_str(fd, base) != 0) return -1;
    if (send_str(fd, "</title><h1>Index of ") != 0) return -1;
    if (send_str(fd, base) != 0) return -1;
    if (send_str(fd, "</h1><ul>") != 0) return -1;

    if (rel[0]) {
        if (send_str(fd, "<li><a href=\"../\">../</a></li>") != 0) return -1;
    }

    int n = fs_list_path(full, g_list, SITE_LIST_MAX);
    if (n < 0) n = 0;
    if (n > SITE_LIST_MAX) n = SITE_LIST_MAX;

    for (int i = 0; i < n; i++) {
        struct SaylterStat *e = &g_list[i];
        if (!e->name[0]) continue;

        html_escape(name, (int)sizeof(name), e->name);

        char rel_url[512];
        s_copy(rel_url, (int)sizeof(rel_url), rel);
        for (int k = 0; rel_url[k]; k++) if (rel_url[k] == '\\') rel_url[k] = '/';
        char urlbuf[768];
        s_copy(urlbuf, (int)sizeof(urlbuf), "/");
        s_cat(urlbuf, (int)sizeof(urlbuf), rel_url);
        if (rel_url[0]) s_cat(urlbuf, (int)sizeof(urlbuf), "/");
        s_cat(urlbuf, (int)sizeof(urlbuf), e->name);
        if (e->type == 2) s_cat(urlbuf, (int)sizeof(urlbuf), "/");

        url_encode_path(enc, (int)sizeof(enc), urlbuf);

        s_copy(row, (int)sizeof(row), "<li><a href=\"");
        s_cat(row, (int)sizeof(row), enc);
        s_cat(row, (int)sizeof(row), "\">");
        s_cat(row, (int)sizeof(row), name);
        if (e->type == 2) s_cat(row, (int)sizeof(row), "/");
        s_cat(row, (int)sizeof(row), "</a></li>");

        if (send_str(fd, row) != 0) return -1;
    }

    return send_str(fd, "</ul>");
}

/* ============================================================
 * 请求解析
 * ============================================================ */

static int hexval(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

/* 解码 URL 并归一化为相对路径（反斜杠分隔）。
 * 拒绝 ..、反斜杠、冒号与控制字符；trailing_slash 记录目录语义。 */
static int build_rel_path(const char *target, char *out, int cap, int *trailing_slash) {
    char dec[SITE_PATH_MAX * 2];
    int dn = 0;
    for (const char *p = target; *p; p++) {
        if (*p == '?') break;
        if (*p == '#') break;
        if (dn >= (int)sizeof(dec) - 1) return -1;
        if (*p == '%') {
            int hi = hexval(p[1]);
            int lo = hi >= 0 ? hexval(p[2]) : -1;
            if (hi < 0 || lo < 0) return -1;
            unsigned char c = (unsigned char)((hi << 4) | lo);
            if (c == 0 || c == '\\' || c == ':' || c < 0x20 || c == 0x7F) return -1;
            dec[dn++] = (char)c;
            p += 2;
        } else {
            unsigned char c = (unsigned char)*p;
            if (c == '\\' || c == ':' || c < 0x20 || c == 0x7F) return -1;
            dec[dn++] = (char)c;
        }
    }
    dec[dn] = '\0';

    int ts = 0;
    if (dn > 0 && dec[dn - 1] == '/') ts = 1;

    char seg[256];
    int o = 0;
    out[0] = '\0';
    int i = 0;
    while (i < dn) {
        while (i < dn && dec[i] == '/') i++;
        int sn = 0;
        while (i < dn && dec[i] != '/') {
            if (sn >= (int)sizeof(seg) - 1) return -1;
            seg[sn++] = dec[i++];
        }
        seg[sn] = '\0';
        if (sn == 0 || (sn == 1 && seg[0] == '.')) continue;
        if (sn == 2 && seg[0] == '.' && seg[1] == '.') return -1;

        int need = sn + (o > 0 ? 1 : 0);
        if (o + need >= cap) return -1;
        if (o > 0) out[o++] = '\\';
        for (int k = 0; k < sn; k++) out[o++] = seg[k];
    }
    out[o] = '\0';
    *trailing_slash = ts;
    return 0;
}

static int read_request(int fd, char *buf, int cap) {
    int n = 0;
    uint32_t t0 = svc_now_ms();
    buf[0] = '\0';
    while (n < cap - 1) {
        int r = conn_recv(fd, buf + n, cap - 1 - n);
        if (r < 0) return -1;
        if (r == 0) {
            if ((int32_t)(svc_now_ms() - t0) > (int32_t)SITE_HEADER_TIMEOUT) return -1;
            svc_wait(2);
            continue;
        }
        n += r;
        buf[n] = '\0';
        if (n >= 4) {
            for (int i = (n - r - 3 > 0 ? n - r - 3 : 0); i + 3 < n; i++) {
                if (buf[i] == '\r' && buf[i + 1] == '\n' &&
                    buf[i + 2] == '\r' && buf[i + 3] == '\n') return n;
            }
        }
    }
    return -1;
}

static void handle_client(int fd) {
    char req[SITE_REQ_MAX];
    if (read_request(fd, req, (int)sizeof(req)) < 0) {
        close_conn(fd);
        return;
    }

    char method[16];
    char target[1024];
    int mi = 0, ti = 0;
    int i = 0;
    while (req[i] == ' ' || req[i] == '\t') i++;
    while (req[i] && req[i] != ' ' && req[i] != '\t' && mi < (int)sizeof(method) - 1) {
        method[mi++] = req[i++];
    }
    method[mi] = '\0';
    while (req[i] == ' ' || req[i] == '\t') i++;
    while (req[i] && req[i] != ' ' && req[i] != '\t' && ti < (int)sizeof(target) - 1) {
        target[ti++] = req[i++];
    }
    target[ti] = '\0';

    if (mi == 0 || ti == 0 || req[i] == '\0') {
        send_error(fd, 400, "Bad Request", 0);
        close_conn(fd);
        return;
    }

    int head_only = 0;
    if (s_icmp(method, "OPTIONS") == 0) {
        send_header(fd, 200, "OK", 0, 0, "Allow: GET, HEAD, OPTIONS\r\n");
        close_conn(fd);
        return;
    }
    if (s_icmp(method, "GET") == 0) {
        head_only = 0;
    } else if (s_icmp(method, "HEAD") == 0) {
        head_only = 1;
    } else {
        send_error(fd, 405, "Method Not Allowed", 0);
        close_conn(fd);
        return;
    }

    /* 接受 absolute-form 请求行中的路径部分。 */
    const char *path_in = target;
    if (s_ncmp(target, "http://", 7) == 0 || s_ncmp(target, "https://", 8) == 0) {
        const char *p = target;
        while (*p && *p != ':') p++;
        if (p[0] == ':' && p[1] == '/' && p[2] == '/') {
            p += 3;
            while (*p && *p != '/') p++;
            path_in = *p ? p : "/";
        }
    }

    char rel[SITE_PATH_MAX];
    int trailing = 0;
    if (build_rel_path(path_in, rel, (int)sizeof(rel), &trailing) != 0) {
        send_error(fd, 400, "Bad Request", head_only);
        close_conn(fd);
        return;
    }

    char full[SITE_PATH_MAX + 96];
    s_copy(full, (int)sizeof(full), g_cfg.root);
    if (rel[0]) {
        s_cat(full, (int)sizeof(full), "\\");
        s_cat(full, (int)sizeof(full), rel);
    }

    svc_log("[sited] ");
    svc_log(method);
    svc_log(" /");
    svc_log(rel);
    svc_log("\n");

    struct SaylterStat st;
    if (fs_stat_path(full, &st) != 0) {
        send_error(fd, 404, "Not Found", head_only);
        close_conn(fd);
        return;
    }

    if (st.type == 1) {
        serve_file(fd, full, head_only);
        close_conn(fd);
        return;
    }

    if (st.type != 2) {
        send_error(fd, 403, "Forbidden", head_only);
        close_conn(fd);
        return;
    }

    if (!trailing) {
        char loc[768];
        char urlbuf[SITE_PATH_MAX + 2];
        s_copy(urlbuf, (int)sizeof(urlbuf), "/");
        s_cat(urlbuf, (int)sizeof(urlbuf), rel);
        for (int k = 0; urlbuf[k]; k++) if (urlbuf[k] == '\\') urlbuf[k] = '/';
        s_cat(urlbuf, (int)sizeof(urlbuf), "/");
        url_encode_path(loc, (int)sizeof(loc), urlbuf);

        char extra[600];
        s_copy(extra, (int)sizeof(extra), "Location: ");
        s_cat(extra, (int)sizeof(extra), loc);
        s_cat(extra, (int)sizeof(extra), "\r\n");
        send_header(fd, 301, "Moved Permanently", "text/html; charset=utf-8", 0, extra);
        close_conn(fd);
        return;
    }

    char index_path[SITE_PATH_MAX + 160];
    s_copy(index_path, (int)sizeof(index_path), full);
    s_cat(index_path, (int)sizeof(index_path), "\\");
    s_cat(index_path, (int)sizeof(index_path), g_cfg.index);

    struct SaylterStat ist;
    if (fs_stat_path(index_path, &ist) == 0 && ist.type == 1) {
        serve_file(fd, index_path, head_only);
        close_conn(fd);
        return;
    }

    if (!g_cfg.listing) {
        send_error(fd, 403, "Forbidden", head_only);
        close_conn(fd);
        return;
    }

    serve_listing(fd, rel, full, head_only);
    close_conn(fd);
}

/* ============================================================
 * 入口
 * ============================================================ */

void __attribute__((section(".text.start"), noreturn)) _start(void) {
    svc_log("[sited] SaylterOS static site daemon starting\n");

    load_config();
    if (!g_cfg.enabled) {
        svc_log("[sited] disabled by etc\\site.cfg\n");
        for (;;) svc_wait(1000);
    }

    /* 证书必须在 SYS_SERVICE_BIND 之前读取：绑定后只能访问站点根。 */
    if (g_cfg.https) {
        int cl = 0, kl = 0;
        uint8_t *crt = fs_read_all("etc\\site.crt", &cl, (int)SITE_PEM_MAX_FILE);
        uint8_t *key = fs_read_all("etc\\site.key", &kl, (int)SITE_PEM_MAX_FILE);
        if (crt && key &&
            site_pem_load(&g_pem, crt, (uint32_t)cl, key, (uint32_t)kl) == 0) {
            g_https_active = 1;
        } else {
            svc_log("[sited] https off: bad etc\\site.crt or etc\\site.key\n");
        }
        if (crt) heap_release(crt);
        if (key) heap_release(key);
    }

    fs_mkdir_path("srv");
    fs_mkdir_path(g_cfg.root);

    if (sys_call3(SYS_SERVICE_BIND, (long)(uintptr_t)g_cfg.root, 0, 0) != 0) {
        svc_log("[sited] bind root failed\n");
        for (;;) svc_wait(1000);
    }

    g_io = (uint8_t *)heap_alloc(SITE_CHUNK);
    g_list = (struct SaylterStat *)heap_alloc((uint32_t)sizeof(struct SaylterStat) * SITE_LIST_MAX);
    if (g_https_active) g_tls = (struct Tls13Conn *)heap_alloc((uint32_t)sizeof(struct Tls13Conn));
    if (!g_io || !g_list || (g_https_active && !g_tls)) {
        svc_log("[sited] out of memory\n");
        for (;;) svc_wait(1000);
    }

    int listened = 0;
    if (g_cfg.http) {
        if (net_listen_port((int)g_cfg.port) == 0) {
            g_listen_port = (int)g_cfg.port;
            listened++;
            svc_log("[sited] http port ");
            svc_log_int("", (long)g_listen_port);
        } else {
            svc_log("[sited] http listen failed\n");
        }
    }

    if (g_https_active) {
        g_https_port = g_cfg.https_port;
        if (net_listen_port((int)g_https_port) == 0) {
            listened++;
            svc_log("[sited] https port ");
            svc_log_int("", (long)g_https_port);
        } else {
            svc_log("[sited] https listen failed\n");
            g_https_active = 0;
        }
    }

    if (!listened) {
        svc_log("[sited] no listening socket\n");
        for (;;) svc_wait(1000);
    }

    svc_log("[sited] root: ");
    svc_log(g_cfg.root);
    svc_log("\n");

    for (;;) {
        int fd = net_accept_fd();
        if (fd < 0) {
            svc_wait(5);
            continue;
        }

        struct SaylterPeer peer;
        m_zero(&peer, (uint32_t)sizeof(peer));
        int local = 0;
        if (net_peer_fd(fd, &peer) == 0) local = (int)peer.reserved;

        g_secure = 0;
        if (g_https_active && local == (int)g_https_port) {
            if (tls13_server_handshake_cert(g_tls, fd, &g_pem.cred, 12000) != 0) {
                svc_log("[sited] tls handshake failed\n");
                net_close_fd(fd);
                continue;
            }
            g_secure = 1;
        }

        handle_client(fd);
        if (g_secure) {
            tls13_conn_close(g_tls);
            g_secure = 0;
        }
        svc_yield();
    }
}
