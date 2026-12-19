/* ============================================================
 * tls.c - TLS 客户端（1.3 / 1.2 / 1.1）
 * ------------------------------------------------------------
 * 同一个连接状态机里放三套版本相关的逻辑：
 *   - TLS 1.3：HKDF 密钥调度，记录层用 AEAD 内层类型；
 *   - TLS 1.2：PRF(SHA-256)，ECDHE/RSA 密钥交换，AES-GCM 或
 *     AES-CBC + HMAC，显式 nonce / 显式 IV；
 *   - TLS 1.1：TLS 1.0 PRF(MD5+SHA1)，只有 AES-CBC + HMAC-SHA1。
 *
 * 记录层的版本号、密钥长度、MAC 长度都由协商结果驱动，
 * 不用编译期分支；证书与主机名验证交给 x509.c。
 * ============================================================ */

#include "tls.h"
#include "crypto.h"
#include "x509.h"
#include "net.h"
#include "tty.h"

#define TLS_RECORD_MAX      18432u
#define TLS_HANDSHAKE_MAX   65536u
/* ClientHello 发送缓冲：SNI + 套件 + 扩展实测不到 512 字节，
 * 留 4KB 给未来新增扩展，同时不再占用任务栈。 */
#define TLS_CH_MAX          4096u
#define TLS_TRANSCRIPT_MAX  131072u
#define TLS_CERT_BODY_MAX   32768u
#define TLS_KEYBLOCK_MAX    256u

#define TLS_CT_HANDSHAKE    22
#define TLS_CT_ALERT        21
#define TLS_CT_CHANGE_CIPHER 20
#define TLS_CT_APPLICATION  23

#define TLS_HS_CLIENT_HELLO  1
#define TLS_HS_SERVER_HELLO  2
#define TLS_HS_NEW_TICKET    4
#define TLS_HS_ENCRYPTED_EXT 8
#define TLS_HS_CERTIFICATE   11
#define TLS_HS_SERVER_KEY_EX 12
#define TLS_HS_CERT_REQUEST  13
#define TLS_HS_SERVER_DONE   14
#define TLS_HS_CERT_VERIFY   15
#define TLS_HS_CLIENT_KEY_EX 16
#define TLS_HS_FINISHED      20

/* ============================================================
 * 密码套件表
 * ============================================================ */

enum {
    KX_ECDHE_RSA = 0,
    KX_ECDHE_ECDSA,
    KX_RSA
};

enum {
    AUTH_RSA = 0,
    AUTH_ECDSA
};

struct CipherSpec {
    uint16_t id;
    const char *name;
    int kx;
    int auth;
    int aead;       /* 1 = AES-GCM，0 = AES-CBC */
    int key_len;
    int mac_len;    /* AEAD 为 0 */
    int min_version;
};

static const struct CipherSpec CIPHERS[] = {
    { 0x1301, "TLS_AES_128_GCM_SHA256",            KX_ECDHE_RSA,   AUTH_RSA,
      1, 16, 0,  TLS_VERSION_13 },
    { 0xC02F, "ECDHE-RSA-AES128-GCM-SHA256",       KX_ECDHE_RSA,   AUTH_RSA,
      1, 16, 0,  TLS_VERSION_12 },
    { 0xC02B, "ECDHE-ECDSA-AES128-GCM-SHA256",     KX_ECDHE_ECDSA, AUTH_ECDSA,
      1, 16, 0,  TLS_VERSION_12 },
    { 0xC027, "ECDHE-RSA-AES128-SHA256",           KX_ECDHE_RSA,   AUTH_RSA,
      0, 16, 32, TLS_VERSION_12 },
    { 0xC023, "ECDHE-ECDSA-AES128-SHA256",         KX_ECDHE_ECDSA, AUTH_ECDSA,
      0, 16, 32, TLS_VERSION_12 },
    { 0xC013, "ECDHE-RSA-AES128-SHA",              KX_ECDHE_RSA,   AUTH_RSA,
      0, 16, 20, TLS_VERSION_11 },
    { 0xC009, "ECDHE-ECDSA-AES128-SHA",            KX_ECDHE_ECDSA, AUTH_ECDSA,
      0, 16, 20, TLS_VERSION_11 },
    { 0x009C, "AES128-GCM-SHA256",                 KX_RSA,         AUTH_RSA,
      1, 16, 0,  TLS_VERSION_12 },
    { 0x003C, "AES128-SHA256",                     KX_RSA,         AUTH_RSA,
      0, 16, 32, TLS_VERSION_12 },
    { 0x002F, "AES128-SHA",                        KX_RSA,         AUTH_RSA,
      0, 16, 20, TLS_VERSION_11 }
};

#define CIPHER_COUNT ((int)(sizeof(CIPHERS) / sizeof(CIPHERS[0])))

static const struct CipherSpec *cipher_find(uint16_t id) {
    for (int i = 0; i < CIPHER_COUNT; i++) {
        if (CIPHERS[i].id == id) return &CIPHERS[i];
    }
    return 0;
}

/* ============================================================
 * 状态
 * ============================================================ */

static int g_open = 0;
static int g_verify = 1;
static int g_debug = 0;

static int g_version = 0;          /* TLS_VERSION_*，握手开始前为 0 */
static uint16_t g_record_version = 0x0303;
static const struct CipherSpec *g_cs = 0;

static int g_aead = 0;
static int g_key_len = 16;
static int g_mac_len = 0;

static uint8_t g_client_write_key[32];
static uint8_t g_server_write_key[32];
static uint8_t g_client_write_iv[16];
static uint8_t g_server_write_iv[16];
static uint8_t g_client_mac_key[32];
static uint8_t g_server_mac_key[32];

static uint8_t g_client_random[32];
static uint8_t g_server_random[32];
static uint8_t g_master[48];

static int g_ems = 0;              /* 协商了 extended_master_secret */
static int g_read_encrypted = 0;
static int g_write_encrypted = 0;

static uint64_t g_client_seq = 0;
static uint64_t g_server_seq = 0;

/* TLS 1.3 专用 */
static int g_in_app_keys = 0;
static int g_out_app_keys = 0;
static int g_server_hs_ready = 0;
static uint8_t g_client_hs_key[16];
static uint8_t g_client_hs_iv[12];
static uint8_t g_server_hs_key[16];
static uint8_t g_server_hs_iv[12];
static uint8_t g_client_app_key[16];
static uint8_t g_client_app_iv[12];
static uint8_t g_server_app_key[16];
static uint8_t g_server_app_iv[12];
static uint8_t g_client_hs_secret[32];
static uint8_t g_server_hs_secret[32];

static uint8_t g_tr[TLS_TRANSCRIPT_MAX];
static uint32_t g_tr_len = 0;

static uint8_t g_hs[TLS_HANDSHAKE_MAX];
static uint32_t g_hs_len = 0;

static uint8_t g_record[TLS_RECORD_MAX];
static uint8_t g_plain[TLS_RECORD_MAX];
static uint8_t g_outbuf[TLS_RECORD_MAX];

static uint8_t g_cert_body[TLS_CERT_BODY_MAX];

static uint8_t g_app_pending[TLS_RECORD_MAX];
static uint32_t g_app_pending_len = 0;
static uint32_t g_app_pending_off = 0;

static char g_error[96];
static struct TlsInfo g_info;

static void tls_set_error(const char *text) {
    int i = 0;
    while (text && text[i] && i < (int)sizeof(g_error) - 1) {
        g_error[i] = text[i];
        i++;
    }
    g_error[i] = '\0';
}

static void tls_dump(const char *label, const uint8_t *p, uint32_t n) {
    printk("* %s=", label);
    for (uint32_t i = 0; i < n; i++) printk("%x ", (unsigned int)p[i]);
    printk("\n");
}

static void tls_memzero(void *dst, uint32_t n) {
    uint8_t *d = (uint8_t *)dst;
    while (n-- != 0) *d++ = 0;
}

static void tls_memcpy(void *dst, const void *src, uint32_t n) {
    uint8_t *d = (uint8_t *)dst;
    const uint8_t *s = (const uint8_t *)src;
    while (n-- != 0) *d++ = *s++;
}

static uint32_t rd16(const uint8_t *p) {
    return ((uint32_t)p[0] << 8) | p[1];
}

static uint32_t rd24(const uint8_t *p) {
    return ((uint32_t)p[0] << 16) | ((uint32_t)p[1] << 8) | p[2];
}

static void wr16(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v >> 8);
    p[1] = (uint8_t)v;
}

static void wr24(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v >> 16);
    p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)v;
}

static void wr32be(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v >> 24);
    p[1] = (uint8_t)(v >> 16);
    p[2] = (uint8_t)(v >> 8);
    p[3] = (uint8_t)v;
}

static void wr64be(uint8_t *p, uint64_t v) {
    for (int i = 0; i < 8; i++) {
        p[7 - i] = (uint8_t)(v >> (i * 8));
    }
}

/* ============================================================
 * TCP 读写
 * ============================================================ */

static int tcp_send_all(const uint8_t *data, uint32_t len) {
    uint32_t off = 0;
    while (off < len) {
        uint32_t chunk = len - off;
        if (chunk > 4096u) chunk = 4096u;
        if (net_tcp_send(data + off, chunk, 10000u) < 0) return 0;
        off += chunk;
    }
    return 1;
}

static int tcp_recv_exact(uint8_t *buf, uint32_t len, uint32_t timeout_ms) {
    uint32_t got = 0;
    while (got < len) {
        int n = net_tcp_recv(buf + got, len - got, timeout_ms);
        if (n <= 0) return 0;
        got += (uint32_t)n;
    }
    return 1;
}

static int read_raw_record(uint8_t *type, uint8_t *payload, uint32_t *len) {
    uint8_t hdr[5];
    if (!tcp_recv_exact(hdr, 5, 20000u)) {
        tls_set_error("connection closed");
        return 0;
    }

    uint32_t l = rd16(hdr + 3);
    if (l > TLS_RECORD_MAX) {
        tls_set_error("TLS record too large");
        return -1;
    }
    if (l != 0 && !tcp_recv_exact(payload, l, 20000u)) {
        tls_set_error("connection closed");
        return 0;
    }

    *type = hdr[0];
    *len = l;
    return 1;
}

/* ============================================================
 * 告警文本
 * ============================================================ */

static const char *alert_name(uint32_t d) {
    switch (d) {
    case 0:   return "close_notify";
    case 10:  return "unexpected_message";
    case 20:  return "bad_record_mac";
    case 21:  return "decryption_failed";
    case 22:  return "record_overflow";
    case 30:  return "decompression_failure";
    case 40:  return "handshake_failure";
    case 42:  return "bad_certificate";
    case 43:  return "unsupported_certificate";
    case 44:  return "certificate_revoked";
    case 45:  return "certificate_expired";
    case 46:  return "certificate_unknown";
    case 47:  return "illegal_parameter";
    case 48:  return "unknown_ca";
    case 49:  return "access_denied";
    case 50:  return "decode_error";
    case 51:  return "decrypt_error";
    case 70:  return "protocol_version";
    case 71:  return "insufficient_security";
    case 80:  return "internal_error";
    case 86:  return "inappropriate_fallback";
    case 90:  return "user_canceled";
    case 100: return "no_renegotiation";
    case 110: return "unsupported_extension";
    default:  return "TLS alert";
    }
}

static int handle_alert(const uint8_t *payload, uint32_t len) {
    if (len >= 2) {
        tls_set_error(alert_name(payload[1]));
    } else {
        tls_set_error("TLS alert");
    }
    return -1;
}

/* ============================================================
 * TLS 1.3 记录层
 * ============================================================ */

static void make_nonce13(const uint8_t iv[12], uint64_t seq, uint8_t nonce[12]) {
    for (int i = 0; i < 12; i++) nonce[i] = iv[i];
    for (int i = 0; i < 8; i++) {
        nonce[11 - i] ^= (uint8_t)(seq >> (i * 8));
    }
}

static int send_record13(uint8_t inner_type, const uint8_t *data, uint32_t len,
                         int encrypted, const uint8_t *key, const uint8_t *iv,
                         uint64_t *seq) {
    if (!encrypted) {
        if (len + 5 > TLS_RECORD_MAX) return 0;
        g_outbuf[0] = inner_type;
        g_outbuf[1] = 0x03;
        g_outbuf[2] = 0x03;
        wr16(g_outbuf + 3, len);
        if (len) tls_memcpy(g_outbuf + 5, data, len);
        return tcp_send_all(g_outbuf, len + 5);
    }

    uint32_t pt_len = len + 1;
    if (pt_len + 5 + 16 > TLS_RECORD_MAX) return 0;

    static uint8_t pt[TLS_RECORD_MAX];
    if (len) tls_memcpy(pt, data, len);
    pt[len] = inner_type;

    g_outbuf[0] = TLS_CT_APPLICATION;
    g_outbuf[1] = 0x03;
    g_outbuf[2] = 0x03;
    wr16(g_outbuf + 3, pt_len + 16);

    uint8_t nonce[12];
    make_nonce13(iv, *seq, nonce);

    uint8_t tag[16];
    if (!aes128_gcm_encrypt(key, nonce, 12, g_outbuf, 5,
                            pt, pt_len, g_outbuf + 5, tag)) {
        return 0;
    }
    tls_memcpy(g_outbuf + 5 + pt_len, tag, 16);

    (*seq)++;
    return tcp_send_all(g_outbuf, 5 + pt_len + 16);
}

static int read_record13(uint8_t *type, uint8_t *payload, uint32_t *len) {
    for (;;) {
        uint8_t outer = 0;
        uint32_t l = 0;
        int rc = read_raw_record(&outer, g_record, &l);
        if (rc <= 0) return rc;

        if (outer == TLS_CT_CHANGE_CIPHER) continue;

        if (outer == TLS_CT_ALERT && !g_in_app_keys && !g_server_hs_ready) {
            return handle_alert(g_record, l);
        }

        if (outer == TLS_CT_APPLICATION && (g_in_app_keys || g_server_hs_ready)) {
            if (l < 17) {
                tls_set_error("short encrypted record");
                return -1;
            }

            uint8_t nonce[12];
            const uint8_t *key = g_in_app_keys ? g_server_app_key : g_server_hs_key;
            const uint8_t *iv = g_in_app_keys ? g_server_app_iv : g_server_hs_iv;
            make_nonce13(iv, g_server_seq, nonce);

            uint8_t hdr[5];
            hdr[0] = outer;
            hdr[1] = 0x03;
            hdr[2] = 0x03;
            wr16(hdr + 3, l);

            if (!aes128_gcm_decrypt(key, nonce, 12, hdr, 5,
                                    g_record, l - 16, g_record + l - 16,
                                    g_plain)) {
                tls_set_error("TLS record authentication failed");
                return -1;
            }
            g_server_seq++;

            uint32_t pt_len = l - 16;
            if (pt_len == 0) {
                tls_set_error("empty TLS record");
                return -1;
            }
            uint8_t inner = g_plain[pt_len - 1];
            *type = inner;
            *len = pt_len - 1;
            if (pt_len > 1) tls_memcpy(payload, g_plain, pt_len - 1);
            if (inner == TLS_CT_ALERT) return handle_alert(payload, *len);
            return 1;
        }

        if (outer == TLS_CT_ALERT) {
            return handle_alert(g_record, l);
        }

        *type = outer;
        *len = l;
        if (l) tls_memcpy(payload, g_record, l);
        return 1;
    }
}

/* ============================================================
 * TLS 1.2 / 1.1 记录层
 * ============================================================ */

static void tls12_mac(const uint8_t *mac_key, uint64_t seq, uint8_t type,
                      const uint8_t *fragment, uint32_t len,
                      uint8_t *out) {
    uint8_t head[13];
    wr64be(head, seq);
    head[8] = type;
    head[9] = (uint8_t)(g_record_version >> 8);
    head[10] = (uint8_t)g_record_version;
    head[11] = (uint8_t)(len >> 8);
    head[12] = (uint8_t)len;

    if (g_mac_len == 20) {
        struct Sha1Ctx ctx;
        uint8_t k[64];
        uint8_t ipad[64];
        uint8_t opad[64];
        tls_memzero(k, sizeof(k));
        tls_memcpy(k, mac_key, 20);
        for (int i = 0; i < 64; i++) {
            ipad[i] = (uint8_t)(k[i] ^ 0x36);
            opad[i] = (uint8_t)(k[i] ^ 0x5c);
        }

        uint8_t inner[20];
        sha1_init(&ctx);
        sha1_update(&ctx, ipad, 64);
        sha1_update(&ctx, head, 13);
        sha1_update(&ctx, fragment, len);
        sha1_final(&ctx, inner);

        sha1_init(&ctx);
        sha1_update(&ctx, opad, 64);
        sha1_update(&ctx, inner, 20);
        sha1_final(&ctx, out);
    } else {
        /* HMAC-SHA256 */
        uint8_t k[64];
        uint8_t ipad[64];
        uint8_t opad[64];
        tls_memzero(k, sizeof(k));
        tls_memcpy(k, mac_key, 32);
        for (int i = 0; i < 64; i++) {
            ipad[i] = (uint8_t)(k[i] ^ 0x36);
            opad[i] = (uint8_t)(k[i] ^ 0x5c);
        }

        struct Sha256Ctx ctx;
        uint8_t inner[32];
        sha256_init(&ctx);
        sha256_update(&ctx, ipad, 64);
        sha256_update(&ctx, head, 13);
        sha256_update(&ctx, fragment, len);
        sha256_final(&ctx, inner);

        sha256_init(&ctx);
        sha256_update(&ctx, opad, 64);
        sha256_update(&ctx, inner, 32);
        sha256_final(&ctx, out);
    }
}

static int send_record12(uint8_t type, const uint8_t *data, uint32_t len,
                         int encrypted) {
    if (!encrypted) {
        if (len + 5 > TLS_RECORD_MAX) return 0;
        g_outbuf[0] = type;
        g_outbuf[1] = (uint8_t)(g_record_version >> 8);
        g_outbuf[2] = (uint8_t)g_record_version;
        wr16(g_outbuf + 3, len);
        if (len) tls_memcpy(g_outbuf + 5, data, len);
        return tcp_send_all(g_outbuf, len + 5);
    }

    if (g_aead) {
        if (5u + 8u + len + 16u > TLS_RECORD_MAX) return 0;

        uint8_t explicit_nonce[8];
        wr64be(explicit_nonce, g_client_seq);

        uint8_t nonce[12];
        tls_memcpy(nonce, g_client_write_iv, 4);
        tls_memcpy(nonce + 4, explicit_nonce, 8);

        uint8_t aad[13];
        wr64be(aad, g_client_seq);
        aad[8] = type;
        aad[9] = (uint8_t)(g_record_version >> 8);
        aad[10] = (uint8_t)g_record_version;
        wr16(aad + 11, len);

        g_outbuf[0] = type;
        g_outbuf[1] = (uint8_t)(g_record_version >> 8);
        g_outbuf[2] = (uint8_t)g_record_version;
        wr16(g_outbuf + 3, 8 + len + 16);
        tls_memcpy(g_outbuf + 5, explicit_nonce, 8);

        uint8_t tag[16];
        if (!aes128_gcm_encrypt(g_client_write_key, nonce, 12, aad, 13,
                                data, len, g_outbuf + 13, tag)) {
            return 0;
        }
        tls_memcpy(g_outbuf + 13 + len, tag, 16);

        g_client_seq++;
        return tcp_send_all(g_outbuf, 5 + 8 + len + 16);
    }

    /* CBC：MAC + 填充 + 显式 IV */
    uint8_t mac[32];
    tls12_mac(g_client_mac_key, g_client_seq, type, data, len, mac);

    uint32_t body = len + (uint32_t)g_mac_len;
    uint32_t pad_total = 16u - (body & 15u);
    if (pad_total == 0) pad_total = 16;
    uint32_t plain_len = body + pad_total;
    if (5u + 16u + plain_len > TLS_RECORD_MAX) return 0;

    uint8_t iv[16];
    crypto_random(iv, 16);

    tls_memcpy(g_plain, data, len);
    tls_memcpy(g_plain + len, mac, (uint32_t)g_mac_len);
    for (uint32_t i = 0; i < pad_total; i++) {
        g_plain[body + i] = (uint8_t)(pad_total - 1u);
    }

    g_outbuf[0] = type;
    g_outbuf[1] = (uint8_t)(g_record_version >> 8);
    g_outbuf[2] = (uint8_t)g_record_version;
    wr16(g_outbuf + 3, 16 + plain_len);
    tls_memcpy(g_outbuf + 5, iv, 16);

    if (!aes128_cbc_encrypt(g_client_write_key, iv, g_plain, plain_len,
                            g_outbuf + 21)) {
        return 0;
    }

    g_client_seq++;
    return tcp_send_all(g_outbuf, 5 + 16 + plain_len);
}

static int read_record12(uint8_t *type, uint8_t *payload, uint32_t *len) {
    for (;;) {
        uint8_t outer = 0;
        uint32_t l = 0;
        int rc = read_raw_record(&outer, g_record, &l);
        if (rc <= 0) return rc;

        if (outer == TLS_CT_CHANGE_CIPHER) {
            g_read_encrypted = 1;
            g_server_seq = 0;
            continue;
        }

        if (!g_read_encrypted) {
            if (outer == TLS_CT_ALERT) return handle_alert(g_record, l);
            *type = outer;
            *len = l;
            if (l) tls_memcpy(payload, g_record, l);
            return 1;
        }

        if (g_aead) {
            if (l < 24) {
                tls_set_error("short encrypted record");
                return -1;
            }

            uint32_t ct_len = l - 8u - 16u;
            uint8_t nonce[12];
            tls_memcpy(nonce, g_server_write_iv, 4);
            tls_memcpy(nonce + 4, g_record, 8);

            uint8_t aad[13];
            wr64be(aad, g_server_seq);
            aad[8] = outer;
            aad[9] = (uint8_t)(g_record_version >> 8);
            aad[10] = (uint8_t)g_record_version;
            wr16(aad + 11, ct_len);

            if (!aes128_gcm_decrypt(g_server_write_key, nonce, 12, aad, 13,
                                    g_record + 8, ct_len,
                                    g_record + 8 + ct_len, g_plain)) {
                tls_set_error("TLS record authentication failed");
                return -1;
            }
            g_server_seq++;

            *type = outer;
            *len = ct_len;
            if (ct_len) tls_memcpy(payload, g_plain, ct_len);
            if (outer == TLS_CT_ALERT) return handle_alert(payload, ct_len);
            return 1;
        }

        /* CBC */
        if (l < 32 || ((l - 16u) & 15u) != 0) {
            tls_set_error("bad CBC record length");
            return -1;
        }

        uint32_t ct_len = l - 16u;
        if (!aes128_cbc_decrypt(g_server_write_key, g_record, g_record + 16,
                                ct_len, g_plain)) {
            tls_set_error("CBC decrypt failed");
            return -1;
        }

        uint32_t pad = g_plain[ct_len - 1];
        uint32_t total_pad = pad + 1u;
        if (total_pad > ct_len || ct_len < total_pad + (uint32_t)g_mac_len) {
            tls_set_error("bad CBC padding");
            return -1;
        }
        for (uint32_t i = 0; i < total_pad; i++) {
            if (g_plain[ct_len - 1u - i] != (uint8_t)pad) {
                tls_set_error("bad CBC padding");
                return -1;
            }
        }

        uint32_t data_len = ct_len - total_pad - (uint32_t)g_mac_len;
        uint8_t mac[32];
        tls12_mac(g_server_mac_key, g_server_seq, outer, g_plain, data_len, mac);

        if (!crypto_equal(mac, g_plain + data_len, (uint32_t)g_mac_len)) {
            tls_set_error("TLS record MAC mismatch");
            return -1;
        }
        g_server_seq++;

        *type = outer;
        *len = data_len;
        if (data_len) tls_memcpy(payload, g_plain, data_len);
        if (outer == TLS_CT_ALERT) return handle_alert(payload, data_len);
        return 1;
    }
}

static int send_record(uint8_t type, const uint8_t *data, uint32_t len,
                       int encrypted) {
    if (g_version == TLS_VERSION_13) {
        if (encrypted) {
            return send_record13(type, data, len, 1,
                                 g_out_app_keys ? g_client_app_key
                                                : g_client_hs_key,
                                 g_out_app_keys ? g_client_app_iv
                                                : g_client_hs_iv,
                                 &g_client_seq);
        }
        return send_record13(type, data, len, 0, 0, 0, 0);
    }
    return send_record12(type, data, len, encrypted);
}

static int read_record(uint8_t *type, uint8_t *payload, uint32_t *len) {
    if (g_version == TLS_VERSION_13) {
        return read_record13(type, payload, len);
    }
    return read_record12(type, payload, len);
}

/* ============================================================
 * 握手消息组装与转录
 * ============================================================ */

static void transcript_add(const uint8_t *msg, uint32_t len) {
    if (g_tr_len + len > TLS_TRANSCRIPT_MAX) return;
    tls_memcpy(g_tr + g_tr_len, msg, len);
    g_tr_len += len;
}

static void transcript_hash_13(uint8_t out[32]) {
    sha256_buf(g_tr, g_tr_len, out);
}

/* TLS 1.2 用 SHA-256，TLS 1.0/1.1 用 MD5||SHA1。 */
static void transcript_hash12(uint8_t *out, uint32_t *out_len) {
    if (g_version == TLS_VERSION_12) {
        sha256_buf(g_tr, g_tr_len, out);
        *out_len = 32;
    } else {
        md5_buf(g_tr, g_tr_len, out);
        sha1_buf(g_tr, g_tr_len, out + 16);
        *out_len = 36;
    }
}

static int hs_fill(void) {
    uint8_t type = 0;
    uint32_t len = 0;
    if (g_hs_len >= TLS_HANDSHAKE_MAX) return -1;

    int rc = read_record(&type, g_hs + g_hs_len, &len);
    if (rc <= 0) return rc;
    if (type != TLS_CT_HANDSHAKE) {
        tls_set_error("expected handshake record");
        return -1;
    }
    if (g_hs_len + len > TLS_HANDSHAKE_MAX) {
        tls_set_error("handshake message too large");
        return -1;
    }
    g_hs_len += len;
    return 1;
}

static int hs_next(uint8_t *msg_type, uint8_t **msg, uint32_t *msg_len) {
    for (;;) {
        while (g_hs_len < 4) {
            int rc = hs_fill();
            if (rc <= 0) return rc;
        }

        uint32_t body_len = rd24(g_hs + 1);
        if (body_len + 4u > TLS_HANDSHAKE_MAX) {
            tls_set_error("handshake message too large");
            return -1;
        }

        while (g_hs_len < body_len + 4u) {
            int rc = hs_fill();
            if (rc <= 0) return rc;
        }

        *msg_type = g_hs[0];
        *msg = g_hs;
        *msg_len = body_len + 4u;
        return 1;
    }
}

static void hs_consume(uint32_t len) {
    if (len >= g_hs_len) {
        g_hs_len = 0;
        return;
    }
    uint32_t remain = g_hs_len - len;
    for (uint32_t i = 0; i < remain; i++) g_hs[i] = g_hs[len + i];
    g_hs_len = remain;
}

/* ============================================================
 * ClientHello
 * ============================================================ */

static uint8_t g_client_priv[32];
static uint8_t g_client_pub[32];
static uint8_t g_p256_priv[32];
static uint8_t g_p256_pubx[32];
static uint8_t g_p256_puby[32];
static int g_p256_ready = 0;

static int p256_ready(void);

static uint32_t build_client_hello(uint8_t *out, const char *host) {
    uint32_t host_len = 0;
    while (host[host_len]) host_len++;

    static const uint16_t suites[] = {
        0x1301, 0xC02F, 0xC02B, 0xC027, 0xC023,
        0xC013, 0xC009, 0x009C, 0x003C, 0x002F
    };
    static const uint16_t sig_algs[] = {
        0x0403, 0x0503, 0x0804, 0x0401,
        0x0501, 0x0601, 0x0201, 0x0203
    };

    uint32_t p = 0;
    out[p++] = TLS_HS_CLIENT_HELLO;
    out[p++] = 0; out[p++] = 0; out[p++] = 0;   /* 长度稍后回填 */

    out[p++] = 0x03; out[p++] = 0x03;           /* legacy_version */

    crypto_random(g_client_random, 32);
    tls_memcpy(out + p, g_client_random, 32);
    p += 32;

    out[p++] = 32;                              /* legacy_session_id */
    crypto_random(out + p, 32);
    p += 32;

    uint32_t suite_count = (uint32_t)(sizeof(suites) / sizeof(suites[0]));
    wr16(out + p, suite_count * 2); p += 2;
    for (uint32_t i = 0; i < suite_count; i++) {
        wr16(out + p, suites[i]);
        p += 2;
    }

    out[p++] = 1;                               /* compression_methods */
    out[p++] = 0;

    uint32_t ext_len_pos = p;
    wr16(out + p, 0); p += 2;
    uint32_t ext_start = p;

    /* server_name */
    wr16(out + p, 0x0000); p += 2;
    wr16(out + p, (uint32_t)(host_len + 5)); p += 2;
    wr16(out + p, (uint32_t)(host_len + 3)); p += 2;
    out[p++] = 0;
    wr16(out + p, host_len); p += 2;
    for (uint32_t i = 0; i < host_len; i++) out[p++] = (uint8_t)host[i];

    /* supported_groups: x25519, secp256r1 */
    wr16(out + p, 0x000A); p += 2;
    wr16(out + p, 6); p += 2;
    wr16(out + p, 4); p += 2;
    wr16(out + p, 0x001D); p += 2;
    wr16(out + p, 0x0017); p += 2;

    /* ec_point_formats: uncompressed */
    wr16(out + p, 0x000B); p += 2;
    wr16(out + p, 2); p += 2;
    out[p++] = 1;
    out[p++] = 0;

    /* signature_algorithms */
    uint32_t sig_count = (uint32_t)(sizeof(sig_algs) / sizeof(sig_algs[0]));
    wr16(out + p, 0x000D); p += 2;
    wr16(out + p, 2 + sig_count * 2); p += 2;
    wr16(out + p, sig_count * 2); p += 2;
    for (uint32_t i = 0; i < sig_count; i++) {
        wr16(out + p, sig_algs[i]);
        p += 2;
    }

    /* supported_versions: 1.3, 1.2, 1.1 */
    wr16(out + p, 0x002B); p += 2;
    wr16(out + p, 7); p += 2;
    out[p++] = 6;
    wr16(out + p, 0x0304); p += 2;
    wr16(out + p, 0x0303); p += 2;
    wr16(out + p, 0x0302); p += 2;

    /* key_share: x25519 */
    wr16(out + p, 0x0033); p += 2;
    wr16(out + p, 38); p += 2;
    wr16(out + p, 36); p += 2;
    wr16(out + p, 0x001D); p += 2;
    wr16(out + p, 32); p += 2;
    tls_memcpy(out + p, g_client_pub, 32);
    p += 32;

    /* extended_master_secret */
    wr16(out + p, 0x0017); p += 2;
    wr16(out + p, 0); p += 2;

    /* renegotiation_info（空） */
    wr16(out + p, 0xFF01); p += 2;
    wr16(out + p, 1); p += 2;
    out[p++] = 0;

    wr16(out + ext_len_pos, p - ext_start);

    uint32_t body_len = p - 4;
    out[1] = (uint8_t)(body_len >> 16);
    out[2] = (uint8_t)(body_len >> 8);
    out[3] = (uint8_t)body_len;

    return p;
}

/* ============================================================
 * 版本识别与 ServerHello 解析
 * ============================================================ */

static int server_hello_negotiated_version(const uint8_t *msg, uint32_t msg_len) {
    if (msg_len < 4 + 2 + 32 + 1) return 0;

    const uint8_t *p = msg + 4;
    uint32_t left = msg_len - 4;

    uint32_t legacy = rd16(p);
    p += 2;
    left -= 2;

    p += 32;                     /* random */
    left -= 32;

    uint32_t sid_len = *p++;
    left--;
    if (sid_len > left) return 0;
    p += sid_len;
    left -= sid_len;

    if (left < 3) return 0;
    p += 2;                      /* cipher */
    left -= 2;
    p++;                         /* compression */
    left--;

    if (left < 2) return legacy;
    uint32_t ext_total = rd16(p);
    p += 2;
    left -= 2;
    if (ext_total > left) return legacy;

    uint32_t off = 0;
    while (off + 4 <= ext_total) {
        uint32_t type = rd16(p + off);
        uint32_t len = rd16(p + off + 2);
        off += 4;
        if (off + len > ext_total) break;
        if (type == 0x002B && len == 2) {
            return (int)rd16(p + off);
        }
        off += len;
    }

    return legacy;
}

static int is_hello_retry(const uint8_t *random) {
    static const uint8_t hrr[32] = {
        0xCF,0x21,0xAD,0x74,0xE5,0x9A,0x61,0x11,
        0xBE,0x1D,0x8C,0x02,0x1E,0x65,0xB8,0x91,
        0xC2,0xA2,0x11,0x16,0x7A,0xBB,0x8C,0x5E,
        0x07,0x9E,0x09,0xE2,0xC8,0xA8,0x33,0x9C
    };
    return crypto_equal(random, hrr, 32);
}

/* TLS 1.3 ServerHello：版本、套件、x25519 key share。 */
static int parse_server_hello13(const uint8_t *msg, uint32_t msg_len,
                                uint8_t *shared, int *have_shared) {
    if (msg_len < 4 + 2 + 32 + 1) return 0;

    const uint8_t *p = msg + 4;
    uint32_t left = msg_len - 4;

    p += 2;
    left -= 2;

    const uint8_t *random = p;
    p += 32;
    left -= 32;

    if (is_hello_retry(random)) {
        tls_set_error("server requested hello retry (unsupported group)");
        return 0;
    }

    uint32_t sid_len = *p++;
    left--;
    if (sid_len > left) return 0;
    p += sid_len;
    left -= sid_len;

    if (left < 3) return 0;
    uint32_t cipher = rd16(p);
    p += 2;
    left -= 2;
    p++;
    left--;

    if (cipher != 0x1301) {
        tls_set_error("server selected an unsupported cipher suite");
        return 0;
    }

    if (left < 2) return 0;
    uint32_t ext_total = rd16(p);
    p += 2;
    left -= 2;
    if (ext_total > left) return 0;

    uint32_t off = 0;
    int version_ok = 0;

    while (off + 4 <= ext_total) {
        uint32_t type = rd16(p + off);
        uint32_t len = rd16(p + off + 2);
        off += 4;
        if (off + len > ext_total) return 0;

        const uint8_t *v = p + off;

        if (type == 0x002B) {
            if (len == 2 && rd16(v) == 0x0304) version_ok = 1;
        } else if (type == 0x0033) {
            if (len < 4) return 0;
            uint32_t group = rd16(v);
            uint32_t key_len = rd16(v + 2);
            if (group != 0x001D || key_len != 32 || len != 4 + 32) {
                tls_set_error("server selected an unsupported key share group");
                return 0;
            }
            if (!x25519_shared(shared, g_client_priv, v + 4)) {
                tls_set_error("invalid x25519 key share");
                return 0;
            }
            *have_shared = 1;
        }

        off += len;
    }

    if (!version_ok) {
        tls_set_error("server did not negotiate TLS 1.3");
        return 0;
    }
    if (!*have_shared) {
        tls_set_error("server did not send an x25519 key share");
        return 0;
    }

    return 1;
}

/* TLS 1.2 / 1.1 ServerHello。 */
static int parse_server_hello12(const uint8_t *msg, uint32_t msg_len) {
    if (msg_len < 4 + 2 + 32 + 1) return 0;

    const uint8_t *p = msg + 4;
    uint32_t left = msg_len - 4;

    uint32_t version = rd16(p);
    p += 2;
    left -= 2;

    if (version != TLS_VERSION_12 && version != TLS_VERSION_11) {
        tls_set_error("server selected an unsupported TLS version");
        return 0;
    }

    tls_memcpy(g_server_random, p, 32);
    p += 32;
    left -= 32;

    uint32_t sid_len = *p++;
    left--;
    if (sid_len > left) return 0;
    p += sid_len;
    left -= sid_len;

    if (left < 3) return 0;
    uint32_t cipher = rd16(p);
    p += 2;
    left -= 2;
    uint32_t compression = *p++;
    left--;

    if (compression != 0) {
        tls_set_error("server selected compression");
        return 0;
    }

    const struct CipherSpec *cs = cipher_find((uint16_t)cipher);
    if (!cs || cs->min_version > version) {
        tls_set_error("server selected an unsupported cipher suite");
        return 0;
    }

    g_version = (int)version;
    g_record_version = (uint16_t)version;
    g_cs = cs;
    g_info.version = (int)version;
    g_info.cipher = (uint16_t)cipher;
    g_info.version_name = (version == TLS_VERSION_12) ? "TLS 1.2" : "TLS 1.1";
    g_info.cipher_name = cs->name;

    g_aead = cs->aead;
    g_key_len = cs->key_len;
    g_mac_len = cs->mac_len;

    /* 扩展 */
    if (left >= 2) {
        uint32_t ext_total = rd16(p);
        p += 2;
        left -= 2;
        if (ext_total <= left) {
            uint32_t off = 0;
            while (off + 4 <= ext_total) {
                uint32_t type = rd16(p + off);
                uint32_t len = rd16(p + off + 2);
                off += 4;
                if (off + len > ext_total) break;
                if (type == 0x0017) g_ems = 1;
                off += len;
            }
        }
    }

    return 1;
}

/* ============================================================
 * 证书链解析
 * ============================================================ */

static int parse_certificate13(uint8_t *body, uint32_t body_len,
                               struct X509Cert *chain, int *chain_count) {
    if (body_len < 4) return 0;

    uint32_t ctx_len = body[0];
    if (1 + ctx_len + 3 > body_len) return 0;
    uint32_t p = 1 + ctx_len;

    uint32_t list_len = rd24(body + p);
    p += 3;
    if (p + list_len > body_len) return 0;

    int count = 0;
    uint32_t off = 0;

    while (off + 3 <= list_len && count < X509_MAX_CHAIN) {
        uint32_t clen = rd24(body + p + off);
        off += 3;
        if (off + clen > list_len) return 0;

        if (!x509_parse(&chain[count], body + p + off, clen)) {
            tls_set_error("malformed certificate");
            return 0;
        }
        count++;
        off += clen;

        if (off + 2 > list_len) break;
        uint32_t ext_len = rd16(body + p + off);
        off += 2;
        if (off + ext_len > list_len) {
            tls_set_error("malformed certificate entry");
            return 0;
        }
        off += ext_len;
    }

    if (count == 0) {
        tls_set_error("server sent an empty certificate chain");
        return 0;
    }

    *chain_count = count;
    return 1;
}

/* TLS 1.2 Certificate：3 字节总长 + 若干 (3 字节长度 + DER)。 */
static int parse_certificate12(uint8_t *body, uint32_t body_len,
                               struct X509Cert *chain, int *chain_count) {
    if (body_len < 3) return 0;

    uint32_t list_len = rd24(body);
    uint32_t p = 3;
    if (p + list_len > body_len) return 0;

    int count = 0;
    uint32_t off = 0;

    while (off + 3 <= list_len && count < X509_MAX_CHAIN) {
        uint32_t clen = rd24(body + p + off);
        off += 3;
        if (off + clen > list_len) return 0;

        if (!x509_parse(&chain[count], body + p + off, clen)) {
            tls_set_error("malformed certificate");
            return 0;
        }
        count++;
        off += clen;
    }

    if (count == 0) {
        tls_set_error("server sent an empty certificate chain");
        return 0;
    }

    *chain_count = count;
    return 1;
}

static void remember_cert_info(const struct X509Cert *cert) {
    g_info.has_cert = 1;
    x509_cert_info(cert, &g_info.cert);
}

/* ============================================================
 * TLS 1.3 密钥调度
 * ============================================================ */

static void derive_secret13(const uint8_t secret[32], const char *label,
                            const uint8_t th[32], uint8_t out[32]) {
    tls13_expand_label(secret, label, th, 32, out, 32);
}

static void traffic_keys13(const uint8_t secret[32],
                           uint8_t key[16], uint8_t iv[12]) {
    tls13_expand_label(secret, "key", 0, 0, key, 16);
    tls13_expand_label(secret, "iv", 0, 0, iv, 12);
}

/* ============================================================
 * TLS 1.2 密钥调度
 * ============================================================ */

static int prf12(const uint8_t *secret, uint32_t secret_len, const char *label,
                 const uint8_t *seed, uint32_t seed_len,
                 uint8_t *out, uint32_t out_len) {
    if (g_version == TLS_VERSION_12) {
        return tls12_prf(secret, secret_len, label, seed, seed_len, out, out_len);
    }
    return tls10_prf(secret, secret_len, label, seed, seed_len, out, out_len);
}

static void derive_master12(const uint8_t *pre_master, uint32_t pms_len) {
    if (g_ems) {
        uint8_t sh[64];
        uint32_t sh_len = 0;
        transcript_hash12(sh, &sh_len);
        prf12(pre_master, pms_len, "extended master secret",
              sh, sh_len, g_master, 48);
    } else {
        uint8_t seed[64];
        tls_memcpy(seed, g_client_random, 32);
        tls_memcpy(seed + 32, g_server_random, 32);
        prf12(pre_master, pms_len, "master secret", seed, 64, g_master, 48);
    }
}

static int derive_keys12(void) {
    uint32_t need;
    if (g_aead) {
        need = 16 + 16 + 4 + 4;
    } else {
        need = (uint32_t)g_mac_len * 2u + 16 + 16 + 16 + 16;
    }
    if (need > TLS_KEYBLOCK_MAX) return 0;

    uint8_t seed[64];
    tls_memcpy(seed, g_server_random, 32);
    tls_memcpy(seed + 32, g_client_random, 32);

    uint8_t kb[TLS_KEYBLOCK_MAX];
    if (!prf12(g_master, 48, "key expansion", seed, 64, kb, need)) return 0;

    uint32_t p = 0;

    if (g_aead) {
        tls_memcpy(g_client_write_key, kb + p, 16); p += 16;
        tls_memcpy(g_server_write_key, kb + p, 16); p += 16;
        tls_memcpy(g_client_write_iv, kb + p, 4); p += 4;
        tls_memcpy(g_server_write_iv, kb + p, 4); p += 4;
    } else {
        tls_memcpy(g_client_mac_key, kb + p, (uint32_t)g_mac_len);
        p += (uint32_t)g_mac_len;
        tls_memcpy(g_server_mac_key, kb + p, (uint32_t)g_mac_len);
        p += (uint32_t)g_mac_len;
        tls_memcpy(g_client_write_key, kb + p, 16); p += 16;
        tls_memcpy(g_server_write_key, kb + p, 16); p += 16;
        tls_memcpy(g_client_write_iv, kb + p, 16); p += 16;
        tls_memcpy(g_server_write_iv, kb + p, 16); p += 16;
    }

    tls_memzero(kb, sizeof(kb));
    return 1;
}

static void finished12(uint8_t out[12], int client) {
    uint8_t hh[64];
    uint32_t hl = 0;
    transcript_hash12(hh, &hl);
    prf12(g_master, 48, client ? "client finished" : "server finished",
          hh, hl, out, 12);
}

/* ============================================================
 * TLS 1.2 / 1.1 握手
 * ============================================================ */

static int parse_server_key_exchange(const uint8_t *msg, uint32_t msg_len,
                                     const struct X509Cert *cert,
                                     uint8_t *shared, uint32_t *shared_len,
                                     int *shared_is_p256) {
    uint32_t body_len = msg_len - 4;
    const uint8_t *p = msg + 4;

    uint32_t params_len = 0;
    uint32_t curve = 0;

    if (g_cs->kx == KX_ECDHE_RSA || g_cs->kx == KX_ECDHE_ECDSA) {
        if (body_len < 4) return 0;

        uint32_t curve_type = p[0];
        if (curve_type != 3) {
            tls_set_error("unsupported ECDHE curve type");
            return 0;
        }
        curve = rd16(p + 1);
        uint32_t pub_len = p[3];
        if (4u + pub_len + 4u > body_len) {
            tls_set_error("malformed ServerKeyExchange");
            return 0;
        }

        const uint8_t *pub = p + 4;
        params_len = 4u + pub_len;

        if (curve == 0x001D) {
            if (pub_len != 32) return 0;
            if (!x25519_shared(shared, g_client_priv, pub)) {
                tls_set_error("invalid x25519 share");
                return 0;
            }
            *shared_len = 32;
            *shared_is_p256 = 0;
        } else if (curve == 0x0017) {
            if (pub_len != 65 || pub[0] != 0x04) {
                tls_set_error("invalid P-256 share");
                return 0;
            }
            if (!p256_ready()) {
                tls_set_error("P-256 ephemeral key unavailable");
                return 0;
            }
            if (!p256_shared_secret(g_p256_priv, pub + 1, pub + 33, shared)) {
                tls_set_error("invalid P-256 share");
                return 0;
            }
            *shared_len = 32;
            *shared_is_p256 = 1;
        } else {
            tls_set_error("server selected an unsupported curve");
            return 0;
        }
    } else {
        /* RSA 密钥交换没有 ServerKeyExchange */
        return 0;
    }

    if (params_len + 4u > body_len) return 0;
    uint32_t sig_alg = rd16(p + params_len);
    uint32_t sig_len = rd16(p + params_len + 2);
    if (params_len + 4u + sig_len > body_len) {
        tls_set_error("malformed ServerKeyExchange signature");
        return 0;
    }
    const uint8_t *sig = p + params_len + 4;

    uint8_t content[32 + 32 + 256];
    tls_memcpy(content, g_client_random, 32);
    tls_memcpy(content + 32, g_server_random, 32);
    if (params_len > 256) return 0;
    tls_memcpy(content + 64, p, params_len);

    if (!x509_verify_message(cert, sig, sig_len, content,
                             64 + params_len, (int)sig_alg)) {
        tls_set_error("ServerKeyExchange signature invalid");
        return 0;
    }

    (void)curve;
    return 1;
}

static int tls12_handshake(const char *host) {
    struct X509Cert chain[X509_MAX_CHAIN];
    int chain_count = 0;
    int cert_seen = 0;
    int cert_requested = 0;
    int server_done = 0;

    uint8_t shared[32];
    uint32_t shared_len = 0;
    int shared_is_p256 = 0;

    uint8_t msg_type = 0;
    uint8_t *msg = 0;
    uint32_t msg_len = 0;

    while (!server_done) {
        int rc = hs_next(&msg_type, &msg, &msg_len);
        if (rc <= 0) {
            net_tcp_close();
            return TLS_ERR_IO;
        }

        if (msg_type == TLS_HS_CERTIFICATE) {
            uint32_t body_len = msg_len - 4;
            if (body_len > TLS_CERT_BODY_MAX) {
                tls_set_error("certificate message too large");
                net_tcp_close();
                return TLS_ERR_PROTOCOL;
            }
            tls_memcpy(g_cert_body, msg + 4, body_len);
            if (!parse_certificate12(g_cert_body, body_len, chain, &chain_count)) {
                net_tcp_close();
                return TLS_ERR_VERIFY;
            }
            cert_seen = 1;
            transcript_add(msg, msg_len);
            hs_consume(msg_len);
            continue;
        }

        if (msg_type == TLS_HS_SERVER_KEY_EX) {
            if (!cert_seen) {
                tls_set_error("ServerKeyExchange without certificate");
                net_tcp_close();
                return TLS_ERR_PROTOCOL;
            }
            if (!parse_server_key_exchange(msg, msg_len, &chain[0],
                                           shared, &shared_len,
                                           &shared_is_p256)) {
                net_tcp_close();
                return TLS_ERR_PROTOCOL;
            }
            transcript_add(msg, msg_len);
            hs_consume(msg_len);
            continue;
        }

        if (msg_type == TLS_HS_CERT_REQUEST) {
            cert_requested = 1;
            transcript_add(msg, msg_len);
            hs_consume(msg_len);
            continue;
        }

        if (msg_type == TLS_HS_SERVER_DONE) {
            transcript_add(msg, msg_len);
            hs_consume(msg_len);
            server_done = 1;
            continue;
        }

        tls_set_error("unexpected handshake message");
        net_tcp_close();
        return TLS_ERR_PROTOCOL;
    }

    if (!cert_seen) {
        tls_set_error("server did not send a certificate");
        net_tcp_close();
        return TLS_ERR_PROTOCOL;
    }

    /* ---- 预主密钥 ---- */
    uint8_t pre_master[64];
    uint32_t pms_len = 0;

    if (g_cs->kx == KX_RSA) {
        const uint8_t *n = 0;
        const uint8_t *e = 0;
        uint32_t n_len = 0;
        uint32_t e_len = 0;
        if (!x509_rsa_public_key(&chain[0], &n, &n_len, &e, &e_len)) {
            tls_set_error("server certificate has no RSA key");
            net_tcp_close();
            return TLS_ERR_VERIFY;
        }

        uint8_t pms[48];
        pms[0] = (uint8_t)(g_version >> 8);
        pms[1] = (uint8_t)g_version;
        crypto_random(pms + 2, 46);

        uint8_t enc[CRYPTO_BN_LIMBS * 4];
        if (n_len > sizeof(enc) || !rsa_encrypt_pkcs1(n, n_len, e, e_len,
                                                      pms, 48, enc)) {
            tls_set_error("RSA key exchange failed");
            net_tcp_close();
            return TLS_ERR_PROTOCOL;
        }

        tls_memcpy(pre_master, pms, 48);
        pms_len = 48;

        /* 客户端证书（空） */
        if (cert_requested) {
            uint8_t empty_cert[3];
            empty_cert[0] = 0; empty_cert[1] = 0; empty_cert[2] = 0;
            uint8_t hdr[4];
            hdr[0] = TLS_HS_CERTIFICATE;
            wr24(hdr + 1, 3);
            if (!send_record(TLS_CT_HANDSHAKE, hdr, 4, 0)) {
                net_tcp_close();
                return TLS_ERR_IO;
            }
            if (!send_record(TLS_CT_HANDSHAKE, empty_cert, 3, 0)) {
                net_tcp_close();
                return TLS_ERR_IO;
            }
            uint8_t full[7];
            tls_memcpy(full, hdr, 4);
            tls_memcpy(full + 4, empty_cert, 3);
            transcript_add(full, 7);
        }

        /* ClientKeyExchange */
        uint8_t cke[2 + CRYPTO_BN_LIMBS * 4];
        cke[0] = (uint8_t)(n_len >> 8);
        cke[1] = (uint8_t)n_len;
        tls_memcpy(cke + 2, enc, n_len);

        uint8_t hdr[4];
        hdr[0] = TLS_HS_CLIENT_KEY_EX;
        wr24(hdr + 1, 2 + n_len);
        if (!send_record(TLS_CT_HANDSHAKE, hdr, 4, 0) ||
            !send_record(TLS_CT_HANDSHAKE, cke, 2 + n_len, 0)) {
            net_tcp_close();
            return TLS_ERR_IO;
        }

        uint8_t full[4 + 2 + CRYPTO_BN_LIMBS * 4];
        tls_memcpy(full, hdr, 4);
        tls_memcpy(full + 4, cke, 2 + n_len);
        transcript_add(full, 4 + 2 + n_len);
    } else {
        if (shared_len == 0) {
            tls_set_error("missing ECDHE shared secret");
            net_tcp_close();
            return TLS_ERR_PROTOCOL;
        }
        tls_memcpy(pre_master, shared, shared_len);
        pms_len = shared_len;

        if (cert_requested) {
            uint8_t empty_cert[3] = { 0, 0, 0 };
            uint8_t hdr[4];
            hdr[0] = TLS_HS_CERTIFICATE;
            wr24(hdr + 1, 3);
            if (!send_record(TLS_CT_HANDSHAKE, hdr, 4, 0) ||
                !send_record(TLS_CT_HANDSHAKE, empty_cert, 3, 0)) {
                net_tcp_close();
                return TLS_ERR_IO;
            }
            uint8_t full[7];
            tls_memcpy(full, hdr, 4);
            tls_memcpy(full + 4, empty_cert, 3);
            transcript_add(full, 7);
        }

        uint8_t cke[1 + 65];
        uint32_t cke_len = 0;

        if (shared_is_p256) {
            cke[0] = 65;
            cke[1] = 0x04;
            tls_memcpy(cke + 2, g_p256_pubx, 32);
            tls_memcpy(cke + 34, g_p256_puby, 32);
            cke_len = 66;
        } else {
            cke[0] = 32;
            tls_memcpy(cke + 1, g_client_pub, 32);
            cke_len = 33;
        }

        uint8_t hdr[4];
        hdr[0] = TLS_HS_CLIENT_KEY_EX;
        wr24(hdr + 1, cke_len);
        if (!send_record(TLS_CT_HANDSHAKE, hdr, 4, 0) ||
            !send_record(TLS_CT_HANDSHAKE, cke, cke_len, 0)) {
            net_tcp_close();
            return TLS_ERR_IO;
        }

        uint8_t full[4 + 66];
        tls_memcpy(full, hdr, 4);
        tls_memcpy(full + 4, cke, cke_len);
        transcript_add(full, 4 + cke_len);
    }

    /* ---- 主密钥与密钥块 ---- */
    derive_master12(pre_master, pms_len);
    if (!derive_keys12()) {
        tls_set_error("key derivation failed");
        net_tcp_close();
        return TLS_ERR_PROTOCOL;
    }

    /* ---- ChangeCipherSpec ---- */
    {
        static const uint8_t ccs[1] = { 0x01 };
        if (!send_record(TLS_CT_CHANGE_CIPHER, ccs, 1, 0)) {
            tls_set_error("failed to send ChangeCipherSpec");
            net_tcp_close();
            return TLS_ERR_IO;
        }
    }

    g_write_encrypted = 1;
    g_client_seq = 0;

    /* ---- 客户端 Finished ---- */
    {
        uint8_t verify_data[12];
        finished12(verify_data, 1);

        uint8_t fin[4 + 12];
        fin[0] = TLS_HS_FINISHED;
        wr24(fin + 1, 12);
        tls_memcpy(fin + 4, verify_data, 12);

        if (!send_record(TLS_CT_HANDSHAKE, fin, sizeof(fin), 1)) {
            tls_set_error("failed to send client Finished");
            net_tcp_close();
            return TLS_ERR_IO;
        }
        transcript_add(fin, sizeof(fin));
    }

    /* ---- 服务器 Finished ---- */
    for (;;) {
        int rc = hs_next(&msg_type, &msg, &msg_len);
        if (rc <= 0) {
            net_tcp_close();
            return TLS_ERR_IO;
        }

        if (msg_type == TLS_HS_NEW_TICKET) {
            transcript_add(msg, msg_len);
            hs_consume(msg_len);
            continue;
        }

        if (msg_type != TLS_HS_FINISHED) {
            tls_set_error("unexpected handshake message after CCS");
            net_tcp_close();
            return TLS_ERR_PROTOCOL;
        }

        if (msg_len - 4 != 12) {
            tls_set_error("malformed Finished message");
            net_tcp_close();
            return TLS_ERR_PROTOCOL;
        }

        uint8_t expect[12];
        finished12(expect, 0);
        if (!crypto_equal(expect, msg + 4, 12)) {
            tls_set_error("server Finished verification failed");
            net_tcp_close();
            return TLS_ERR_VERIFY;
        }

        transcript_add(msg, msg_len);
        hs_consume(msg_len);
        break;
    }

    remember_cert_info(&chain[0]);

    /* ---- 证书链验证 ---- */
    if (g_verify) {
        const char *reason = "";
        if (!x509_verify_chain(chain, chain_count, host, &reason)) {
            g_info.verified = 0;
            int i = 0;
            const char *r = (reason && reason[0]) ? reason
                                                  : "certificate verification failed";
            while (r[i] && i < (int)sizeof(g_info.verify_error) - 1) {
                g_info.verify_error[i] = r[i];
                i++;
            }
            g_info.verify_error[i] = '\0';
            tls_set_error(r);
            net_tcp_close();
            return TLS_ERR_VERIFY;
        }
    }

    g_info.verified = 1;
    g_info.verify_error[0] = '\0';

    g_server_seq = 0;
    g_client_seq = 0;
    g_open = 1;
    return TLS_OK;
}

/* ============================================================
 * TLS 1.3 握手
 * ============================================================ */

static int tls13_handshake(const char *host, const uint8_t *sh_msg,
                           uint32_t sh_msg_len) {
    uint8_t shared[32];
    int have_shared = 0;

    if (!parse_server_hello13(sh_msg, sh_msg_len, shared, &have_shared)) {
        net_tcp_close();
        return TLS_ERR_UNSUPPORTED;
    }

    /* TLS 1.3 兼容性 ChangeCipherSpec：确认版本后立即发送，
     * 让只认 1.2 记录的中间设备也能继续转发。 */
    {
        static const uint8_t ccs[1] = { 0x01 };
        if (!send_record(TLS_CT_CHANGE_CIPHER, ccs, 1, 0)) {
            tls_set_error("failed to send ChangeCipherSpec");
            net_tcp_close();
            return TLS_ERR_IO;
        }
    }

    transcript_add(sh_msg, sh_msg_len);
    hs_consume(sh_msg_len);

    uint8_t zeros[32];
    tls_memzero(zeros, 32);

    uint8_t early[32];
    hkdf_extract(0, 0, zeros, 32, early);

    uint8_t empty_hash[32];
    sha256_buf("", 0, empty_hash);

    uint8_t derived[32];
    derive_secret13(early, "derived", empty_hash, derived);

    uint8_t handshake_secret[32];
    hkdf_extract(derived, 32, shared, 32, handshake_secret);

    uint8_t th[32];
    transcript_hash_13(th);

    derive_secret13(handshake_secret, "c hs traffic", th, g_client_hs_secret);
    derive_secret13(handshake_secret, "s hs traffic", th, g_server_hs_secret);

    traffic_keys13(g_client_hs_secret, g_client_hs_key, g_client_hs_iv);
    traffic_keys13(g_server_hs_secret, g_server_hs_key, g_server_hs_iv);
    g_server_hs_ready = 1;

    g_client_seq = 0;
    g_server_seq = 0;

    struct X509Cert chain[X509_MAX_CHAIN];
    int chain_count = 0;
    int server_finished = 0;
    int cert_seen = 0;
    int cert_requested = 0;
    uint8_t cert_req_ctx[32];
    uint32_t cert_req_ctx_len = 0;

    uint8_t msg_type = 0;
    uint8_t *msg = 0;
    uint32_t msg_len = 0;

    while (!server_finished) {
        int rc = hs_next(&msg_type, &msg, &msg_len);
        if (rc <= 0) {
            net_tcp_close();
            return TLS_ERR_IO;
        }

        if (msg_type == TLS_HS_ENCRYPTED_EXT) {
            transcript_add(msg, msg_len);
            hs_consume(msg_len);
            continue;
        }

        if (msg_type == TLS_HS_CERT_REQUEST) {
            cert_requested = 1;
            cert_req_ctx_len = 0;
            if (msg_len > 5) {
                uint32_t clen = msg[4];
                if (clen > 32) clen = 32;
                if (5 + clen <= msg_len) {
                    cert_req_ctx_len = clen;
                    for (uint32_t i = 0; i < clen; i++) {
                        cert_req_ctx[i] = msg[5 + i];
                    }
                }
            }
            transcript_add(msg, msg_len);
            hs_consume(msg_len);
            continue;
        }

        if (msg_type == TLS_HS_CERTIFICATE) {
            uint32_t body_len = msg_len - 4;
            if (body_len > TLS_CERT_BODY_MAX) {
                tls_set_error("certificate message too large");
                net_tcp_close();
                return TLS_ERR_PROTOCOL;
            }
            tls_memcpy(g_cert_body, msg + 4, body_len);

            if (!parse_certificate13(g_cert_body, body_len, chain, &chain_count)) {
                net_tcp_close();
                return TLS_ERR_VERIFY;
            }
            cert_seen = 1;
            transcript_add(msg, msg_len);
            hs_consume(msg_len);
            continue;
        }

        if (msg_type == TLS_HS_CERT_VERIFY) {
            if (!cert_seen) {
                tls_set_error("CertificateVerify without certificate");
                net_tcp_close();
                return TLS_ERR_PROTOCOL;
            }

            uint32_t body_len = msg_len - 4;
            const uint8_t *p = msg + 4;
            if (body_len < 4) {
                tls_set_error("malformed CertificateVerify");
                net_tcp_close();
                return TLS_ERR_PROTOCOL;
            }

            int sig_alg = (int)rd16(p);
            uint32_t sig_len = rd16(p + 2);
            if (sig_len + 4 > body_len) {
                tls_set_error("malformed CertificateVerify signature");
                net_tcp_close();
                return TLS_ERR_PROTOCOL;
            }
            const uint8_t *sig = p + 4;

            uint8_t expect_hash[32];
            transcript_hash_13(expect_hash);

            static const char context[] = "TLS 1.3, server CertificateVerify";
            uint8_t content[64 + 33 + 1 + 32];
            for (int i = 0; i < 64; i++) content[i] = 0x20;
            for (int i = 0; i < 33; i++) content[64 + i] = (uint8_t)context[i];
            content[64 + 33] = 0x00;
            tls_memcpy(content + 64 + 34, expect_hash, 32);

            if (!x509_verify_message(&chain[0], sig, sig_len,
                                     content, (uint32_t)sizeof(content),
                                     sig_alg)) {
                tls_set_error("CertificateVerify signature invalid");
                net_tcp_close();
                return TLS_ERR_VERIFY;
            }

            transcript_add(msg, msg_len);
            hs_consume(msg_len);
            continue;
        }

        if (msg_type == TLS_HS_FINISHED) {
            uint32_t body_len = msg_len - 4;
            if (body_len != 32) {
                tls_set_error("malformed Finished message");
                net_tcp_close();
                return TLS_ERR_PROTOCOL;
            }

            uint8_t tr_hash[32];
            transcript_hash_13(tr_hash);

            uint8_t finished_key[32];
            tls13_expand_label(g_server_hs_secret, "finished", 0, 0,
                               finished_key, 32);

            uint8_t expect[32];
            hmac_sha256(finished_key, 32, tr_hash, 32, expect);

            if (!crypto_equal(expect, msg + 4, 32)) {
                tls_set_error("server Finished verification failed");
                net_tcp_close();
                return TLS_ERR_VERIFY;
            }

            transcript_add(msg, msg_len);
            hs_consume(msg_len);
            server_finished = 1;
            continue;
        }

        tls_set_error("unexpected handshake message");
        net_tcp_close();
        return TLS_ERR_PROTOCOL;
    }

    if (cert_seen) remember_cert_info(&chain[0]);

    if (g_verify) {
        const char *reason = "";
        if (!x509_verify_chain(chain, chain_count, host, &reason)) {
            g_info.verified = 0;
            int i = 0;
            const char *r = (reason && reason[0]) ? reason
                                                  : "certificate verification failed";
            while (r[i] && i < (int)sizeof(g_info.verify_error) - 1) {
                g_info.verify_error[i] = r[i];
                i++;
            }
            g_info.verify_error[i] = '\0';
            tls_set_error(r);
            net_tcp_close();
            return TLS_ERR_VERIFY;
        }
    }

    g_info.verified = 1;
    g_info.verify_error[0] = '\0';

    /* ---- 应用密钥 ---- */
    uint8_t master_derived[32];
    derive_secret13(handshake_secret, "derived", empty_hash, master_derived);

    uint8_t master[32];
    hkdf_extract(master_derived, 32, zeros, 32, master);

    uint8_t app_th[32];
    transcript_hash_13(app_th);

    uint8_t client_app_secret[32];
    uint8_t server_app_secret[32];
    derive_secret13(master, "c ap traffic", app_th, client_app_secret);
    derive_secret13(master, "s ap traffic", app_th, server_app_secret);

    traffic_keys13(client_app_secret, g_client_app_key, g_client_app_iv);
    traffic_keys13(server_app_secret, g_server_app_key, g_server_app_iv);

    if (cert_requested) {
        uint8_t cert_msg[8];
        uint32_t p = 0;
        cert_msg[p++] = TLS_HS_CERTIFICATE;
        cert_msg[p++] = 0; cert_msg[p++] = 0; cert_msg[p++] = 0;
        cert_msg[p++] = (uint8_t)cert_req_ctx_len;
        for (uint32_t i = 0; i < cert_req_ctx_len; i++) {
            cert_msg[p++] = cert_req_ctx[i];
        }
        cert_msg[p++] = 0; cert_msg[p++] = 0; cert_msg[p++] = 0;

        uint32_t body = p - 4;
        cert_msg[1] = (uint8_t)(body >> 16);
        cert_msg[2] = (uint8_t)(body >> 8);
        cert_msg[3] = (uint8_t)body;

        if (!send_record(TLS_CT_HANDSHAKE, cert_msg, p, 1)) {
            tls_set_error("failed to send client Certificate");
            net_tcp_close();
            return TLS_ERR_IO;
        }
        transcript_add(cert_msg, p);
    }

    {
        uint8_t tr_hash2[32];
        transcript_hash_13(tr_hash2);

        uint8_t finished_key[32];
        tls13_expand_label(g_client_hs_secret, "finished", 0, 0,
                           finished_key, 32);

        uint8_t verify_data[32];
        hmac_sha256(finished_key, 32, tr_hash2, 32, verify_data);

        uint8_t fin[4 + 32];
        fin[0] = TLS_HS_FINISHED;
        fin[1] = 0; fin[2] = 0; fin[3] = 32;
        tls_memcpy(fin + 4, verify_data, 32);

        if (!send_record(TLS_CT_HANDSHAKE, fin, sizeof(fin), 1)) {
            tls_set_error("failed to send client Finished");
            net_tcp_close();
            return TLS_ERR_IO;
        }
        transcript_add(fin, sizeof(fin));
    }

    g_server_seq = 0;
    g_client_seq = 0;
    g_in_app_keys = 1;
    g_out_app_keys = 1;
    g_open = 1;

    return TLS_OK;
}

/* 生成 P-256 临时密钥（只在服务器选择 secp256r1 时需要）。 */
static int p256_ready(void) {
    if (g_p256_ready) return 1;

    for (int attempt = 0; attempt < 8; attempt++) {
        crypto_random(g_p256_priv, 32);
        if (p256_public_key(g_p256_priv, g_p256_pubx, g_p256_puby)) {
            g_p256_ready = 1;
            return 1;
        }
    }
    return 0;
}

/* ============================================================
 * 连接
 * ============================================================ */

static void reset_state(void) {
    tls_memzero(g_client_hs_key, sizeof(g_client_hs_key));
    tls_memzero(g_client_hs_iv, sizeof(g_client_hs_iv));
    tls_memzero(g_server_hs_key, sizeof(g_server_hs_key));
    tls_memzero(g_server_hs_iv, sizeof(g_server_hs_iv));
    tls_memzero(g_client_app_key, sizeof(g_client_app_key));
    tls_memzero(g_client_app_iv, sizeof(g_client_app_iv));
    tls_memzero(g_server_app_key, sizeof(g_server_app_key));
    tls_memzero(g_server_app_iv, sizeof(g_server_app_iv));
    tls_memzero(g_client_hs_secret, sizeof(g_client_hs_secret));
    tls_memzero(g_server_hs_secret, sizeof(g_server_hs_secret));
    tls_memzero(g_client_write_key, sizeof(g_client_write_key));
    tls_memzero(g_server_write_key, sizeof(g_server_write_key));
    tls_memzero(g_client_write_iv, sizeof(g_client_write_iv));
    tls_memzero(g_server_write_iv, sizeof(g_server_write_iv));
    tls_memzero(g_client_mac_key, sizeof(g_client_mac_key));
    tls_memzero(g_server_mac_key, sizeof(g_server_mac_key));
    tls_memzero(g_master, sizeof(g_master));
    tls_memzero(g_client_random, sizeof(g_client_random));
    tls_memzero(g_server_random, sizeof(g_server_random));

    g_client_seq = 0;
    g_server_seq = 0;
    g_tr_len = 0;
    g_hs_len = 0;
    g_app_pending_len = 0;
    g_app_pending_off = 0;
    g_server_hs_ready = 0;
    g_in_app_keys = 0;
    g_out_app_keys = 0;
    g_read_encrypted = 0;
    g_write_encrypted = 0;
    g_ems = 0;
    g_version = 0;
    g_record_version = 0x0303;
    g_cs = 0;
    g_aead = 0;
    g_key_len = 16;
    g_mac_len = 0;
    g_p256_ready = 0;
    g_error[0] = '\0';

    tls_memzero(&g_info, (uint32_t)sizeof(g_info));
}

int tls_connect(const char *host, uint16_t port, int verify) {
    uint32_t ip = 0;
    if (!net_dns_resolve(host, &ip, 8000u)) {
        tls_close();
        reset_state();
        tls_set_error("DNS resolution failed");
        return TLS_ERR_IO;
    }
    return tls_connect_addr(host, ip, port, verify);
}

int tls_connect_addr(const char *host, uint32_t ip, uint16_t port, int verify) {
    tls_close();
    reset_state();

    g_verify = verify;

    if (net_tcp_connect(ip, port, 8000u) != 0) {
        tls_set_error("TCP connection failed");
        return TLS_ERR_IO;
    }

    crypto_random(g_client_priv, 32);
    x25519_public(g_client_pub, g_client_priv);

    /* ClientHello 实际只有几百字节（SNI + 10 个套件 + 8 个签名算法）。
     * 原来按 TLS_HANDSHAKE_MAX 在栈上开 64KB，导致 TLS 只能在主内核栈
     * 里跑；改成文件级静态缓冲后，后台任务（32KB 栈）也能完成握手。 */
    static uint8_t ch[TLS_CH_MAX];
    uint32_t ch_len = build_client_hello(ch, host);
    if (ch_len == 0 || ch_len > TLS_CH_MAX) {
        tls_set_error("ClientHello too large");
        net_tcp_close();
        return TLS_ERR_IO;
    }

    if (g_debug) {
        printk("* ClientHello len=%u\n* ", ch_len);
        for (uint32_t i = 0; i < ch_len; i++) {
            printk("%x ", (unsigned int)ch[i]);
        }
        printk("\n");
    }

    if (!send_record(TLS_CT_HANDSHAKE, ch, ch_len, 0)) {
        tls_set_error("failed to send ClientHello");
        net_tcp_close();
        return TLS_ERR_IO;
    }
    transcript_add(ch, ch_len);

    /* ---- ServerHello ---- */
    uint8_t msg_type = 0;
    uint8_t *msg = 0;
    uint32_t msg_len = 0;

    int rc = hs_next(&msg_type, &msg, &msg_len);
    if (rc <= 0) {
        net_tcp_close();
        return TLS_ERR_IO;
    }
    if (msg_type == TLS_CT_ALERT) {
        net_tcp_close();
        return TLS_ERR_ALERT;
    }
    if (msg_type != TLS_HS_SERVER_HELLO) {
        tls_set_error("expected ServerHello");
        net_tcp_close();
        return TLS_ERR_PROTOCOL;
    }

    int negotiated = server_hello_negotiated_version(msg, msg_len);
    if (negotiated == 0) {
        tls_set_error("malformed ServerHello");
        net_tcp_close();
        return TLS_ERR_PROTOCOL;
    }

    if (negotiated == TLS_VERSION_13) {
        g_version = TLS_VERSION_13;
        g_record_version = 0x0303;
        g_info.version = TLS_VERSION_13;
        g_info.cipher = 0x1301;
        g_info.version_name = "TLS 1.3";
        g_info.cipher_name = "TLS_AES_128_GCM_SHA256";
        g_aead = 1;
        g_key_len = 16;
        g_mac_len = 0;

        /* ServerHello 已经读进 g_hs，交给 1.3 路径处理。 */
        return tls13_handshake(host, msg, msg_len);
    }

    if (!parse_server_hello12(msg, msg_len)) {
        net_tcp_close();
        return TLS_ERR_UNSUPPORTED;
    }

    transcript_add(msg, msg_len);
    hs_consume(msg_len);

    return tls12_handshake(host);
}

/* ============================================================
 * 应用数据
 * ============================================================ */

int tls_write(const void *data, uint32_t len) {
    if (!g_open) {
        tls_set_error("TLS is not connected");
        return -1;
    }

    const uint8_t *p = (const uint8_t *)data;
    uint32_t off = 0;

    while (off < len) {
        uint32_t chunk = len - off;
        if (chunk > 16384u) chunk = 16384u;

        if (!send_record(TLS_CT_APPLICATION, p + off, chunk, 1)) {
            tls_set_error("failed to send application data");
            return -1;
        }
        off += chunk;
    }

    return (int)len;
}

int tls_read(void *buf, uint32_t len) {
    if (!g_open) {
        tls_set_error("TLS is not connected");
        return -1;
    }
    if (len == 0) return 0;

    uint8_t *out = (uint8_t *)buf;

    if (g_app_pending_off < g_app_pending_len) {
        uint32_t avail = g_app_pending_len - g_app_pending_off;
        uint32_t take = len < avail ? len : avail;
        tls_memcpy(out, g_app_pending + g_app_pending_off, take);
        g_app_pending_off += take;
        return (int)take;
    }

    for (;;) {
        uint8_t type = 0;
        uint32_t rlen = 0;
        int rc = read_record(&type, g_record, &rlen);
        if (rc <= 0) return rc == 0 ? 0 : -1;

        if (type == TLS_CT_APPLICATION) {
            /* 一条 TLS 记录可能大于调用者的缓冲区（HTTP 响应常见）。
             * 必须先判断长度再拷贝：原先先 memcpy 再比较，超出部分会
             * 直接写穿调用者缓冲区（HttpStream.buf 只有 1024 字节），
             * 把紧随其后的 pos/len/eof/tls 等状态全部覆盖。 */
            if (rlen > len) {
                g_app_pending_len = rlen;
                tls_memcpy(g_app_pending, g_record, rlen);
                g_app_pending_off = len;
                tls_memcpy(out, g_record, len);
                return (int)len;
            }
            tls_memcpy(out, g_record, rlen);
            return (int)rlen;
        }

        if (type == TLS_CT_HANDSHAKE) continue;
        if (type == TLS_CT_ALERT) {
            tls_set_error("server sent an alert");
            return -1;
        }
    }
}

void tls_close(void) {
    if (g_open) {
        g_open = 0;
        net_tcp_close();
    }
    g_open = 0;
}

int tls_is_open(void) {
    return g_open;
}

const char *tls_error_text(void) {
    return g_error[0] ? g_error : "TLS error";
}

const struct TlsInfo *tls_info(void) {
    return &g_info;
}

void tls_set_debug(int enabled) {
    g_debug = enabled;
}
