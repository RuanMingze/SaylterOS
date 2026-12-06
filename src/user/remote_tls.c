/* ============================================================
 * remote_tls.c - TLS 1.3 PSK 服务端（SaylterOS 远程控制）
 * ------------------------------------------------------------
 * 只使用内核 crypto.c 提供的原语：
 *   SHA-256 / HMAC-SHA256 / HKDF / AES-128-GCM / P-256 ECDH
 *
 * 握手消息顺序（RFC 8446，PSK-only）：
 *   ClientHello                         (plaintext)
 *   ServerHello                         (plaintext)
 *   EncryptedExtensions                 (server handshake key)
 *   Finished                            (server handshake key)
 *   Finished                            (client handshake key)
 *   ApplicationData                     (application key)
 *
 * 不支持：Certificate、CertificateVerify、0-RTT、HelloRetryRequest、
 * 会话恢复票据。客户端只允许本项目的 Windows 客户端。
 * ============================================================ */

#include "remote_tls.h"
#include "ring3_lib.h"

#define TLS_MAX_HANDSHAKE_MS 12000u

/* ============================================================
 * 基础工具
 * ============================================================ */

static void tls_zero(void *p, uint32_t n) {
    m_zero(p, n);
}

static int tls_write_all(struct Tls13Conn *c, const uint8_t *data, uint32_t len) {
    uint32_t done = 0;
    while (done < len) {
        int n = net_send_fd(c->fd, data + done, len - done);
        if (n <= 0) {
            c->error = RRP_ERR_INTERNAL;
            return -1;
        }
        done += (uint32_t)n;
    }
    return 0;
}

/* 非阻塞地把内核已缓冲的数据搬到 rbuf。
 * 返回 1 = 已有一条完整记录；0 = 还要等；-1 = 连接关闭/协议错误。 */
static int tls_pump(struct Tls13Conn *c) {
    for (;;) {
        if (c->rneed == 0) {
            if (c->rlen < TLS13_RECORD_HDR) {
                int n = net_recv_fd(c->fd, c->rbuf + c->rlen,
                                    TLS13_RECORD_HDR - c->rlen);
                if (n < 0) { c->error = RRP_ERR_INTERNAL; return -1; }
                if (n == 0) return 0;
                c->rlen += (uint32_t)n;
                continue;
            }
            uint32_t len = ((uint32_t)c->rbuf[3] << 8) | (uint32_t)c->rbuf[4];
            if (len == 0 || len > TLS13_MAX_CIPHER) {
                c->error = RRP_ERR_BAD_FRAME;
                return -1;
            }
            c->rneed = TLS13_RECORD_HDR + len;
        }

        if (c->rlen >= c->rneed) return 1;

        uint32_t want = c->rneed - c->rlen;
        if (want > 8192u) want = 8192u;
        int n = net_recv_fd(c->fd, c->rbuf + c->rlen, want);
        if (n < 0) { c->error = RRP_ERR_INTERNAL; return -1; }
        if (n == 0) return 0;
        c->rlen += (uint32_t)n;
    }
}

static void tls_record_consume(struct Tls13Conn *c) {
    c->rlen = 0;
    c->rneed = 0;
}

/* 由 IV 与 64 位序号构造 nonce：序号按大端异或到 IV 的后 8 字节。 */
static void tls_make_nonce(const uint8_t iv[12], uint64_t seq, uint8_t out[12]) {
    m_copy(out, iv, 12);
    for (int i = 0; i < 8; i++) {
        out[11 - i] ^= (uint8_t)((seq >> (i * 8)) & 0xFFu);
    }
}

static void tls_derive_key_iv(const uint8_t secret[32], uint8_t key[16], uint8_t iv[12]) {
    tls13_expand_label(secret, "key", 0, 0, key, 16);
    tls13_expand_label(secret, "iv", 0, 0, iv, 12);
}

/* ============================================================
 * 记录层
 * ============================================================ */

static int tls_send_record(struct Tls13Conn *c, uint8_t inner_type,
                           const uint8_t *data, uint32_t len) {
    if (len > TLS13_MAX_PLAIN) return -1;

    if (!c->out_encrypted) {
        /* 明文记录只用于 ServerHello，内层类型就是 handshake。 */
        uint8_t hdr[TLS13_RECORD_HDR];
        hdr[0] = inner_type;
        hdr[1] = 0x03;
        hdr[2] = 0x03;
        hdr[3] = (uint8_t)(len >> 8);
        hdr[4] = (uint8_t)(len & 0xFFu);
        if (tls_write_all(c, hdr, TLS13_RECORD_HDR) != 0) return -1;
        if (len && tls_write_all(c, data, len) != 0) return -1;
        return 0;
    }

    uint32_t inner_len = len + 1u;
    uint32_t cipher_len = inner_len + TLS13_TAG;
    if (cipher_len > TLS13_MAX_CIPHER) return -1;

    uint8_t *w = c->wbuf;
    w[0] = TLS13_CT_APPDATA;
    w[1] = 0x03;
    w[2] = 0x03;
    w[3] = (uint8_t)(cipher_len >> 8);
    w[4] = (uint8_t)(cipher_len & 0xFFu);

    /* TLSInnerPlaintext = content || content_type || zeros。
     * content_type 必须放在内容之后，接收端从尾部剥离零后取它。 */
    if (len) m_copy(w + 5, data, len);
    w[5 + len] = inner_type;

    uint8_t nonce[12];
    tls_make_nonce(c->iv_out, c->seq_out, nonce);

    uint8_t tag[TLS13_TAG];
    if (!aes128_gcm_encrypt(c->key_out, nonce, 12u,
                            w, TLS13_RECORD_HDR,
                            w + 5, inner_len,
                            w + 5, tag)) {
        c->error = RRP_ERR_INTERNAL;
        return -1;
    }
    m_copy(w + 5 + inner_len, tag, TLS13_TAG);
    c->seq_out++;

    if (tls_write_all(c, w, TLS13_RECORD_HDR + cipher_len) != 0) return -1;
    return 0;
}

/* 读取一条记录。blocking=1 时等到完整记录或超时。
 * 返回 >0 = 明文长度；0 = 非阻塞模式下暂时没有完整记录；-1 = 关闭/错误。
 * inner_type 输出内层内容类型（握手 22 / 应用 23）。 */
static int tls_recv_record(struct Tls13Conn *c, uint8_t *out, uint32_t cap,
                           uint8_t *inner_type, int blocking, uint32_t timeout_ms) {
    uint32_t start = svc_now_ms();

    for (;;) {
        int r = tls_pump(c);
        if (r < 0) return -1;
        if (r == 0) {
            if (!blocking) return 0;
            if ((uint32_t)(svc_now_ms() - start) > timeout_ms) {
                c->error = RRP_ERR_INTERNAL;
                return -1;
            }
            svc_wait(1);
            continue;
        }

        uint8_t outer = c->rbuf[0];
        uint32_t rec_len = c->rneed - TLS13_RECORD_HDR;

        if (outer == TLS13_CT_CCS) {
            tls_record_consume(c);
            continue;
        }
        if (outer == TLS13_CT_ALERT) {
            c->error = RRP_ERR_PROTOCOL;
            return -1;
        }

        if (!c->in_encrypted) {
            if (outer != TLS13_CT_HANDSHAKE) {
                c->error = RRP_ERR_PROTOCOL;
                return -1;
            }
            if (rec_len > cap) {
                c->error = RRP_ERR_PROTOCOL;
                return -1;
            }
            if (rec_len) m_copy(out, c->rbuf + TLS13_RECORD_HDR, rec_len);
            *inner_type = TLS13_CT_HANDSHAKE;
            tls_record_consume(c);
            return (int)rec_len;
        }

        if (outer != TLS13_CT_APPDATA) {
            c->error = RRP_ERR_PROTOCOL;
            return -1;
        }
        if (rec_len < TLS13_TAG + 1u) {
            c->error = RRP_ERR_PROTOCOL;
            return -1;
        }

        uint32_t ct_len = rec_len - TLS13_TAG;
        uint8_t nonce[12];
        tls_make_nonce(c->iv_in, c->seq_in, nonce);

        /* 解密输出放在 wbuf：单线程串行，收发不会同时进行。 */
        uint8_t *pt = c->wbuf;
        if (!aes128_gcm_decrypt(c->key_in, nonce, 12u,
                                c->rbuf, TLS13_RECORD_HDR,
                                c->rbuf + TLS13_RECORD_HDR, ct_len,
                                c->rbuf + TLS13_RECORD_HDR + ct_len,
                                pt)) {
            c->error = RRP_ERR_PROTOCOL;
            return -1;
        }
        c->seq_in++;

        uint32_t pt_len = ct_len;
        while (pt_len > 0 && pt[pt_len - 1] == 0) pt_len--;
        if (pt_len == 0) {
            c->error = RRP_ERR_PROTOCOL;
            return -1;
        }
        uint8_t content_type = pt[pt_len - 1];
        pt_len--;

        if (content_type == TLS13_CT_ALERT) {
            c->error = RRP_ERR_PROTOCOL;
            return -1;
        }
        if (pt_len > cap) {
            c->error = RRP_ERR_PROTOCOL;
            return -1;
        }
        if (pt_len) m_copy(out, pt, pt_len);
        *inner_type = content_type;
        tls_record_consume(c);
        return (int)pt_len;
    }
}

/* ============================================================
 * ClientHello 解析
 * ============================================================ */

struct ChInfo {
    uint8_t  sid_len;
    uint8_t  sid[32];
    uint8_t  peer_pub[65];
    uint8_t  peer_x25519[32];
    int      has_p256;
    int      has_x25519;
    int      sig_ok;
    uint32_t trunc_len;        /* binder 覆盖的 ClientHello 前缀长度 */
    uint8_t  binder[32];
    int      has_psk;
    uint32_t error;
};

static uint16_t rd16(const uint8_t *p) {
    return (uint16_t)(((uint16_t)p[0] << 8) | p[1]);
}
static uint32_t rd24(const uint8_t *p) {
    return ((uint32_t)p[0] << 16) | ((uint32_t)p[1] << 8) | p[2];
}

static int ch_parse(const uint8_t *msg, uint32_t len, struct ChInfo *info,
                    int cert_mode) {
    tls_zero(info, (uint32_t)sizeof(*info));
    if (len < 4 + 2 + 32 + 1) { info->error = RRP_ERR_PROTOCOL; return -1; }
    if (msg[0] != TLS13_HS_CLIENT_HELLO) { info->error = RRP_ERR_PROTOCOL; return -1; }
    uint32_t body_len = rd24(msg + 1);
    if (body_len + 4u != len) { info->error = RRP_ERR_PROTOCOL; return -1; }

    uint32_t pos = 4;
    uint32_t end = len;

    /* legacy_version + random */
    pos += 2 + 32;
    if (pos >= end) { info->error = RRP_ERR_PROTOCOL; return -1; }

    uint32_t sid_len = msg[pos++];
    if (sid_len > 32 || pos + sid_len > end) { info->error = RRP_ERR_PROTOCOL; return -1; }
    info->sid_len = (uint8_t)sid_len;
    if (sid_len) m_copy(info->sid, msg + pos, sid_len);
    pos += sid_len;

    if (pos + 2 > end) { info->error = RRP_ERR_PROTOCOL; return -1; }
    uint32_t cs_len = rd16(msg + pos);
    pos += 2;
    if ((cs_len & 1u) != 0 || pos + cs_len > end) { info->error = RRP_ERR_PROTOCOL; return -1; }
    int cipher_ok = 0;
    for (uint32_t i = 0; i + 1 < cs_len; i += 2) {
        if (rd16(msg + pos + i) == 0x1301u) cipher_ok = 1;
    }
    pos += cs_len;
    if (!cipher_ok) { info->error = RRP_ERR_PROTOCOL; return -1; }

    if (pos + 1 > end) { info->error = RRP_ERR_PROTOCOL; return -1; }
    uint32_t comp_len = msg[pos++];
    if (pos + comp_len > end) { info->error = RRP_ERR_PROTOCOL; return -1; }
    int comp_ok = 0;
    for (uint32_t i = 0; i < comp_len; i++) {
        if (msg[pos + i] == 0) comp_ok = 1;
    }
    pos += comp_len;
    if (!comp_ok) { info->error = RRP_ERR_PROTOCOL; return -1; }

    if (pos + 2 > end) { info->error = RRP_ERR_PROTOCOL; return -1; }
    uint32_t ext_len = rd16(msg + pos);
    pos += 2;
    if (pos + ext_len > end) { info->error = RRP_ERR_PROTOCOL; return -1; }
    uint32_t ext_end = pos + ext_len;

    int versions_ok = 0;
    int modes_ok = 0;

    while (pos + 4 <= ext_end) {
        uint16_t etype = rd16(msg + pos);
        uint16_t elen = rd16(msg + pos + 2);
        pos += 4;
        if (pos + elen > ext_end) { info->error = RRP_ERR_PROTOCOL; return -1; }
        const uint8_t *ed = msg + pos;

        if (etype == 43 && elen >= 1) {
            uint32_t n = ed[0];
            if (1u + n <= elen) {
                for (uint32_t i = 0; i + 1 < n; i += 2) {
                    if (rd16(ed + 1 + i) == 0x0304u) versions_ok = 1;
                }
            }
        } else if (etype == 13) {
            if (elen >= 2) {
                uint32_t n = rd16(ed);
                if (2u + n <= elen) {
                    for (uint32_t i = 0; i + 1 < n; i += 2) {
                        if (rd16(ed + 2 + i) == 0x0804u) info->sig_ok = 1;
                    }
                }
            }
        } else if (etype == 45) {
            if (elen >= 1) {
                uint32_t n = ed[0];
                if (1u + n <= elen) {
                    for (uint32_t i = 0; i < n; i++) {
                        if (ed[1 + i] == 1u) modes_ok = 1;   /* psk_dhe_ke */
                    }
                }
            }
        } else if (etype == 51) {
            if (elen >= 2) {
                uint32_t shares_len = rd16(ed);
                uint32_t q = 2;
                while (q + 4 <= 2u + shares_len && q + 4 <= elen) {
                    uint16_t group = rd16(ed + q);
                    uint16_t klen = rd16(ed + q + 2);
                    q += 4;
                    if (q + klen > elen) break;
                    if (group == 0x0017u && klen == 65u && ed[q] == 0x04u) {
                        m_copy(info->peer_pub, ed + q, 65);
                        info->has_p256 = 1;
                    } else if (group == 0x001Du && klen == 32u) {
                        m_copy(info->peer_x25519, ed + q, 32);
                        info->has_x25519 = 1;
                    }
                    q += klen;
                }
            }
        } else if (etype == 41) {
            /* pre_shared_key 必须是最后一个扩展。 */
            if (pos + elen != ext_end) { info->error = RRP_ERR_PROTOCOL; return -1; }
            if (elen < 2) { info->error = RRP_ERR_PROTOCOL; return -1; }
            uint32_t id_len = rd16(ed);
            if (2u + id_len + 2u > elen) { info->error = RRP_ERR_PROTOCOL; return -1; }
            uint32_t p = 2;
            int id_ok = 0;
            while (p + 2 <= 2u + id_len) {
                uint32_t ilen = rd16(ed + p);
                p += 2;
                if (p + ilen + 4u > 2u + id_len) { info->error = RRP_ERR_PROTOCOL; return -1; }
                if (ilen == RRP_PSK_IDENTITY_LEN &&
                    s_ncmp((const char *)(ed + p), RRP_PSK_IDENTITY, (int)ilen) == 0) {
                    id_ok = 1;
                }
                p += ilen + 4u;   /* identity + obfuscated_ticket_age */
            }
            if (!id_ok) { info->error = RRP_ERR_NONE; return -1; }

            p = 2u + id_len;
            if (p + 2 > elen) { info->error = RRP_ERR_PROTOCOL; return -1; }
            uint32_t binders_len = rd16(ed + p);
            p += 2;
            if (p + binders_len > elen || binders_len < 33u) {
                info->error = RRP_ERR_PROTOCOL;
                return -1;
            }
            if (ed[p] != 32u) { info->error = RRP_ERR_PROTOCOL; return -1; }

            /* binder 字节在整条消息中的偏移；截断到 binders_len 之前。 */
            uint32_t binder_msg_off = pos + 2u + id_len + 2u + 1u;
            if (binder_msg_off + 32u > len) { info->error = RRP_ERR_PROTOCOL; return -1; }
            info->trunc_len = binder_msg_off - 2u;
            m_copy(info->binder, msg + binder_msg_off, 32);
            info->has_psk = 1;
        }

        pos += elen;
    }

    if (!versions_ok) { info->error = RRP_ERR_PROTOCOL; return -1; }
    if (cert_mode) {
#ifdef SITE_TLS_X25519_ONLY
        if (!info->sig_ok || !info->has_x25519) {
#else
        if (!info->sig_ok || (!info->has_p256 && !info->has_x25519)) {
#endif
            info->error = RRP_ERR_PROTOCOL;
            return -1;
        }
    } else if (!modes_ok || !info->has_p256 || !info->has_psk) {
        info->error = RRP_ERR_PROTOCOL;
        return -1;
    }
    return 0;
}

/* ============================================================
 * 握手
 * ============================================================ */

static int tls_handshake(struct Tls13Conn *c, int fd, const uint8_t *psk,
                         const struct Tls13Cred *cred, uint32_t timeout_ms) {
    int cert_mode = cred != 0;
    if (!c || fd < 0 || (!psk && !cert_mode)) return -1;
    tls_zero(c, (uint32_t)sizeof(*c));
    c->fd = fd;
    if (timeout_ms == 0) timeout_ms = TLS_MAX_HANDSHAKE_MS;
    uint8_t th[32], expect[32];

    uint8_t *ch = c->wbuf;   /* ClientHello 绝对长度 < 16KB */
    uint8_t inner = 0;
    int n = tls_recv_record(c, ch, TLS13_MAX_PLAIN, &inner, 1, timeout_ms);
    if (n <= 0 || inner != TLS13_CT_HANDSHAKE) {
        c->error = RRP_ERR_PROTOCOL;
        return -1;
    }

    /* 一条记录可能包含多个握手消息；本协议的客户端只发 ClientHello。 */
    struct ChInfo ci;
    if (ch_parse(ch, (uint32_t)n, &ci, cert_mode) != 0) {
        c->error = ci.error ? ci.error : RRP_ERR_PROTOCOL;
        return -1;
    }

    uint8_t empty_hash[32];
    sha256_buf("", 0, empty_hash);
    uint8_t early_secret[32];

    if (psk) {
        /* 外部预共享密钥，按 RFC 8446 使用 ext binder。 */
        tls13_extract(0, 0, psk, RRP_PSK_BYTES, early_secret);
        uint8_t binder_key[32], finished_key[32];
        tls13_expand_label(early_secret, "ext binder", empty_hash, 32, binder_key, 32);
        tls13_expand_label(binder_key, "finished", 0, 0, finished_key, 32);

        sha256_buf(ch, ci.trunc_len, th);
        hmac_sha256(finished_key, 32, th, 32, expect);
        if (!crypto_equal(expect, ci.binder, 32)) {
            c->error = RRP_ERR_PROTOCOL;
            tls_zero(early_secret, sizeof(early_secret));
            return -1;
        }
    } else {
        /* 无 PSK：RFC 8446 规定 IKM 为 Hash.length 个零字节。 */
        uint8_t zero_psk[32];
        tls_zero(zero_psk, sizeof(zero_psk));
        tls13_extract(0, 0, zero_psk, sizeof(zero_psk), early_secret);
    }

    /* 生成服务端临时密钥：优先 X25519，其次 P-256。 */
    uint8_t priv[32];
    uint8_t pub_x[32], pub_y[32], pub_x25519[32];
    uint8_t shared[32];
    int group = 0;

    if (ci.has_x25519) {
        crypto_random(priv, sizeof(priv));
        x25519_public(pub_x25519, priv);
        if (!x25519_shared(shared, priv, ci.peer_x25519)) {
            c->error = RRP_ERR_PROTOCOL;
            return -1;
        }
        group = 0x001D;
    }
#ifndef SITE_TLS_X25519_ONLY
    else {
        int have_key = 0;
        for (int tries = 0; tries < 32 && !have_key; tries++) {
            crypto_random(priv, sizeof(priv));
            priv[0] &= 0x7Fu;
            if (p256_public_key(priv, pub_x, pub_y)) have_key = 1;
        }
        if (!have_key) {
            c->error = RRP_ERR_INTERNAL;
            return -1;
        }
        if (!p256_shared_secret(priv, ci.peer_pub + 1, ci.peer_pub + 33, shared)) {
            c->error = RRP_ERR_PROTOCOL;
            return -1;
        }
        group = 0x0017;
    }
#endif
    if (!group) {
        c->error = RRP_ERR_PROTOCOL;
        return -1;
    }
    tls_zero(priv, sizeof(priv));

    /* transcript: ClientHello */
    sha256_init(&c->transcript);
    sha256_update(&c->transcript, ch, (uint32_t)n);

    /* 构造 ServerHello。
     * 最大长度 = 2+32+1+32+2+1+2 + (6+73+6) = 157；
     * 预留 256，避免 session_id=32 时越界。 */
    uint8_t sh[256];
    uint32_t p = 0;
    sh[p++] = 0x03; sh[p++] = 0x03;
    crypto_random(sh + p, 32); p += 32;
    sh[p++] = ci.sid_len;
    if (ci.sid_len) { m_copy(sh + p, ci.sid, ci.sid_len); p += ci.sid_len; }
    sh[p++] = 0x13; sh[p++] = 0x01;
    sh[p++] = 0x00;

    uint32_t ext_len_pos = p;
    p += 2;
    uint32_t ext_start = p;

    /* supported_versions */
    sh[p++] = 0x00; sh[p++] = 43;
    sh[p++] = 0x00; sh[p++] = 2;
    sh[p++] = 0x03; sh[p++] = 0x04;

    /* key_share */
    sh[p++] = 0x00; sh[p++] = 51;
    if (group == 0x001D) {
        sh[p++] = 0x00; sh[p++] = 36;
        sh[p++] = 0x00; sh[p++] = 0x1D;
        sh[p++] = 0x00; sh[p++] = 32;
        m_copy(sh + p, pub_x25519, 32); p += 32;
    } else {
        sh[p++] = 0x00; sh[p++] = 69;
        sh[p++] = 0x00; sh[p++] = 0x17;
        sh[p++] = 0x00; sh[p++] = 65;
        sh[p++] = 0x04;
        m_copy(sh + p, pub_x, 32); p += 32;
        m_copy(sh + p, pub_y, 32); p += 32;
    }

    if (psk) {
        /* pre_shared_key: selected_identity = 0 */
        sh[p++] = 0x00; sh[p++] = 41;
        sh[p++] = 0x00; sh[p++] = 2;
        sh[p++] = 0x00; sh[p++] = 0x00;
    }

    uint32_t ext_len = p - ext_start;
    sh[ext_len_pos] = (uint8_t)(ext_len >> 8);
    sh[ext_len_pos + 1] = (uint8_t)(ext_len & 0xFFu);

    /* 握手头 + 记录 */
    uint8_t sh_msg[260];
    uint32_t sh_total = 4u + p;
    sh_msg[0] = TLS13_HS_SERVER_HELLO;
    sh_msg[1] = (uint8_t)(p >> 16);
    sh_msg[2] = (uint8_t)(p >> 8);
    sh_msg[3] = (uint8_t)(p & 0xFFu);
    m_copy(sh_msg + 4, sh, p);
    if (tls_send_record(c, TLS13_CT_HANDSHAKE, sh_msg, sh_total) != 0) return -1;
    sha256_update(&c->transcript, sh_msg, sh_total);

    /* 密钥调度：early -> handshake */
    uint8_t derived[32];
    tls13_expand_label(early_secret, "derived", empty_hash, 32, derived, 32);
    uint8_t hs_secret[32];
    tls13_extract(derived, 32, shared, 32, hs_secret);
    tls_zero(early_secret, sizeof(early_secret));
    tls_zero(shared, sizeof(shared));

    uint8_t c_hs[32], s_hs[32];
    struct Sha256Ctx th_ctx = c->transcript;
    sha256_final(&th_ctx, th);
    tls13_expand_label(hs_secret, "c hs traffic", th, 32, c_hs, 32);
    tls13_expand_label(hs_secret, "s hs traffic", th, 32, s_hs, 32);

    /* 服务端握手方向 */
    tls_derive_key_iv(s_hs, c->key_out, c->iv_out);
    c->seq_out = 0;
    c->out_encrypted = 1;

    /* EncryptedExtensions（空扩展） */
    uint8_t ee[6];
    ee[0] = TLS13_HS_ENCRYPTED_EXT;
    ee[1] = 0; ee[2] = 0; ee[3] = 2;
    ee[4] = 0; ee[5] = 0;
    if (tls_send_record(c, TLS13_CT_HANDSHAKE, ee, 6) != 0) return -1;
    sha256_update(&c->transcript, ee, 6);

    if (cert_mode) {
        /* Certificate：context 为空，随后是证书链列表。 */
        uint32_t need = 4u + 1u + 3u;
        for (uint32_t i = 0; i < cred->cert_count; i++) {
            need += 3u + cred->cert_len[i] + 2u;
        }
        uint8_t *cm = (uint8_t *)heap_alloc(need);
        if (!cm) {
            c->error = RRP_ERR_INTERNAL;
            return -1;
        }
        uint32_t q = 0;
        uint32_t body = need - 4u;
        uint32_t list_len = body - 4u;
        cm[q++] = TLS13_HS_CERTIFICATE;
        cm[q++] = (uint8_t)(body >> 16);
        cm[q++] = (uint8_t)(body >> 8);
        cm[q++] = (uint8_t)body;
        cm[q++] = 0;
        cm[q++] = (uint8_t)(list_len >> 16);
        cm[q++] = (uint8_t)(list_len >> 8);
        cm[q++] = (uint8_t)list_len;
        for (uint32_t i = 0; i < cred->cert_count; i++) {
            uint32_t cl = cred->cert_len[i];
            cm[q++] = (uint8_t)(cl >> 16);
            cm[q++] = (uint8_t)(cl >> 8);
            cm[q++] = (uint8_t)cl;
            m_copy(cm + q, cred->cert[i], cl);
            q += cl;
            cm[q++] = 0;
            cm[q++] = 0;
        }
        if (tls_send_record(c, TLS13_CT_HANDSHAKE, cm, need) != 0) {
            heap_release(cm);
            return -1;
        }
        sha256_update(&c->transcript, cm, need);
        heap_release(cm);

        /* CertificateVerify：64 空格 + 固定标签 + 0x00 + transcript hash。 */
        struct Sha256Ctx cv_ctx = c->transcript;
        uint8_t cvh[32];
        sha256_final(&cv_ctx, cvh);

        uint8_t tosign[130];
        for (int i = 0; i < 64; i++) tosign[i] = 0x20;
        static const char label[] = "TLS 1.3, server CertificateVerify";
        m_copy(tosign + 64, label, 33);
        tosign[97] = 0x00;
        m_copy(tosign + 98, cvh, 32);

        uint8_t digest[32];
        sha256_buf(tosign, (uint32_t)sizeof(tosign), digest);

        uint8_t sig[512];
        if (cred->rsa_n_len > sizeof(sig) ||
            !rsa_sign_pss_sha256(cred->rsa_n, cred->rsa_n_len,
                                 cred->rsa_d, cred->rsa_d_len, digest, sig)) {
            c->error = RRP_ERR_INTERNAL;
            return -1;
        }

        uint32_t sig_len = cred->rsa_n_len;
        uint8_t cvm[4 + 2 + 2 + 512];
        uint32_t cl = 4u + sig_len;
        cvm[0] = TLS13_HS_CERT_VERIFY;
        cvm[1] = 0;
        cvm[2] = (uint8_t)(cl >> 8);
        cvm[3] = (uint8_t)cl;
        cvm[4] = 0x08;
        cvm[5] = 0x04;
        cvm[6] = (uint8_t)(sig_len >> 8);
        cvm[7] = (uint8_t)sig_len;
        m_copy(cvm + 8, sig, sig_len);
        if (tls_send_record(c, TLS13_CT_HANDSHAKE, cvm, 8u + sig_len) != 0) return -1;
        sha256_update(&c->transcript, cvm, 8u + sig_len);
    }

    /* server Finished */
    uint8_t sf_key[32], sf_verify[32];
    tls13_expand_label(s_hs, "finished", 0, 0, sf_key, 32);
    struct Sha256Ctx sf_ctx = c->transcript;
    sha256_final(&sf_ctx, th);
    hmac_sha256(sf_key, 32, th, 32, sf_verify);
    uint8_t sf_msg[36];
    sf_msg[0] = TLS13_HS_FINISHED;
    sf_msg[1] = 0; sf_msg[2] = 0; sf_msg[3] = 32;
    m_copy(sf_msg + 4, sf_verify, 32);
    if (tls_send_record(c, TLS13_CT_HANDSHAKE, sf_msg, 36) != 0) return -1;
    sha256_update(&c->transcript, sf_msg, 36);

    /* 应用密钥：RFC 8446 §7.1 使用 CH..server Finished 的 transcript。
     * 先派生、暂不切换，等 client Finished 校验通过后再换收发密钥。 */
    uint8_t master[32];
    uint8_t zero_ikm[32];
    tls_zero(zero_ikm, sizeof(zero_ikm));
    tls13_expand_label(hs_secret, "derived", empty_hash, 32, derived, 32);
    if (cert_mode) {
        tls13_extract(derived, 32, zero_ikm, sizeof(zero_ikm), master);
    } else {
        /* 兼容既有远程控制客户端的历史实现。 */
        tls13_extract(derived, 32, zero_ikm, 0, master);
    }

    struct Sha256Ctx app_ctx = c->transcript;
    sha256_final(&app_ctx, th);
    uint8_t c_app[32], s_app[32];
    tls13_expand_label(master, "c ap traffic", th, 32, c_app, 32);
    tls13_expand_label(master, "s ap traffic", th, 32, s_app, 32);

    /* 切到客户端握手方向，读 client Finished */
    tls_derive_key_iv(c_hs, c->key_in, c->iv_in);
    c->seq_in = 0;
    c->in_encrypted = 1;

    uint8_t cf[128];
    n = tls_recv_record(c, cf, (uint32_t)sizeof(cf), &inner, 1, timeout_ms);
    if (n != 36 || inner != TLS13_CT_HANDSHAKE ||
        cf[0] != TLS13_HS_FINISHED || cf[1] != 0 || cf[2] != 0 || cf[3] != 32) {
        c->error = RRP_ERR_PROTOCOL;
        return -1;
    }

    uint8_t cf_key[32], cf_expect[32];
    tls13_expand_label(c_hs, "finished", 0, 0, cf_key, 32);
    struct Sha256Ctx cf_ctx = c->transcript;
    sha256_final(&cf_ctx, th);
    hmac_sha256(cf_key, 32, th, 32, cf_expect);
    if (!crypto_equal(cf_expect, cf + 4, 32)) {
        c->error = RRP_ERR_PROTOCOL;
        return -1;
    }
    sha256_update(&c->transcript, cf, 36);

    tls_derive_key_iv(c_app, c->key_in, c->iv_in);
    tls_derive_key_iv(s_app, c->key_out, c->iv_out);
    c->seq_in = 0;
    c->seq_out = 0;
    c->handshaked = 1;

    /* 擦除中间密钥。 */
    tls_zero(hs_secret, sizeof(hs_secret));
    tls_zero(c_hs, sizeof(c_hs));
    tls_zero(s_hs, sizeof(s_hs));
    tls_zero(master, sizeof(master));
    tls_zero(c_app, sizeof(c_app));
    tls_zero(s_app, sizeof(s_app));
    tls_zero(sf_key, sizeof(sf_key));
    tls_zero(cf_key, sizeof(cf_key));
    tls_zero(derived, sizeof(derived));
    tls_zero(empty_hash, sizeof(empty_hash));
    tls_zero(th, sizeof(th));
    tls_zero(expect, sizeof(expect));
    return 0;
}

int tls13_server_handshake(struct Tls13Conn *c, int fd,
                           const uint8_t psk[RRP_PSK_BYTES],
                           uint32_t timeout_ms) {
    if (!psk) return -1;
    return tls_handshake(c, fd, psk, 0, timeout_ms);
}

int tls13_server_handshake_cert(struct Tls13Conn *c, int fd,
                                const struct Tls13Cred *cred,
                                uint32_t timeout_ms) {
    if (!cred || cred->cert_count == 0 || !cred->rsa_n || !cred->rsa_d) return -1;
    return tls_handshake(c, fd, 0, cred, timeout_ms);
}

/* ============================================================
 * 应用数据
 * ============================================================ */

int tls13_recv_app(struct Tls13Conn *c, uint8_t *out, uint32_t cap) {
    if (!c || !c->handshaked || c->failed) return -1;
    uint8_t inner = 0;
    int n = tls_recv_record(c, out, cap, &inner, 0, 0);
    if (n < 0) {
        c->failed = 1;
        return -1;
    }
    if (n == 0) return 0;
    if (inner != TLS13_CT_APPDATA) {
        /* 握手完成后不应再出现握手消息；忽略并让调用方下次重试。 */
        return 0;
    }
    return n;
}

int tls13_send_app(struct Tls13Conn *c, const uint8_t *data, uint32_t len) {
    if (!c || !c->handshaked) return -1;
    if (len > TLS13_MAX_PLAIN) return -1;
    return tls_send_record(c, TLS13_CT_APPDATA, data, len);
}

void tls13_close_notify(struct Tls13Conn *c) {
    if (!c || !c->handshaked) return;
    uint8_t alert[2];
    alert[0] = 1;   /* warning */
    alert[1] = 0;   /* close_notify */
    tls_send_record(c, TLS13_CT_ALERT, alert, 2);
}

void tls13_conn_close(struct Tls13Conn *c) {
    if (!c) return;
    if (c->fd >= 0) net_close_fd(c->fd);
    tls_zero(c, (uint32_t)sizeof(*c));
    c->fd = -1;
}
