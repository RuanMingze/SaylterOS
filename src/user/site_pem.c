/* site_pem.c - PEM/DER 证书链与 RSA 私钥解析（sited HTTPS） */

#include "site_pem.h"
#include "ring3_lib.h"
#include "crypto.h"

static int find_sub(const uint8_t *buf, uint32_t len, uint32_t from, const char *pat) {
    int pl = s_len(pat);
    if (pl <= 0 || from >= len) return -1;
    for (uint32_t i = from; i + (uint32_t)pl <= len; i++) {
        if (s_ncmp((const char *)(buf + i), pat, pl) == 0) return (int)i;
    }
    return -1;
}

/* 解析 DER TLV；成功返回 1。 */
static int der_tlv(const uint8_t *p, uint32_t len, uint32_t *pos,
                   uint8_t *tag, const uint8_t **val, uint32_t *vlen) {
    if (*pos >= len) return 0;
    *tag = p[(*pos)++];
    if (*pos >= len) return 0;
    uint32_t l = p[(*pos)++];
    if (l & 0x80u) {
        uint32_t n = l & 0x7Fu;
        if (n == 0 || n > 3 || *pos + n > len) return 0;
        l = 0;
        for (uint32_t i = 0; i < n; i++) l = (l << 8) | p[(*pos)++];
    }
    if (*pos + l > len) return 0;
    *val = p + *pos;
    *vlen = l;
    *pos += l;
    return 1;
}

static void strip_zeros(const uint8_t **v, uint32_t *n) {
    while (*n > 0 && **v == 0) { (*v)++; (*n)--; }
}

/* PKCS#1 RSAPrivateKey -> n/d */
static int parse_pkcs1(const uint8_t *der, uint32_t len,
                       const uint8_t **n, uint32_t *n_len,
                       const uint8_t **d, uint32_t *d_len) {
    uint32_t pos = 0;
    uint8_t tag;
    const uint8_t *val;
    uint32_t vlen;

    if (!der_tlv(der, len, &pos, &tag, &val, &vlen) || tag != 0x30) return 0;
    uint32_t end = pos;
    uint32_t q = pos - vlen;

    if (!der_tlv(der, end, &q, &tag, &val, &vlen) || tag != 0x02) return 0;
    if (!der_tlv(der, end, &q, &tag, &val, &vlen) || tag != 0x02) return 0;
    strip_zeros(&val, &vlen);
    if (vlen < 256 || vlen > 512) return 0;   /* 至少 RSA-2048 */
    *n = val;
    *n_len = vlen;

    if (!der_tlv(der, end, &q, &tag, &val, &vlen) || tag != 0x02) return 0;
    if (!der_tlv(der, end, &q, &tag, &val, &vlen) || tag != 0x02) return 0;
    strip_zeros(&val, &vlen);
    if (vlen == 0 || vlen > 512) return 0;
    *d = val;
    *d_len = vlen;
    return 1;
}

static int parse_private_key(const uint8_t *der, uint32_t len,
                             const uint8_t **n, uint32_t *n_len,
                             const uint8_t **d, uint32_t *d_len) {
    if (parse_pkcs1(der, len, n, n_len, d, d_len)) return 1;

    /* PKCS#8: SEQUENCE { INTEGER, AlgorithmIdentifier, OCTET STRING } */
    uint32_t pos = 0;
    uint8_t tag;
    const uint8_t *val;
    uint32_t vlen;
    if (!der_tlv(der, len, &pos, &tag, &val, &vlen) || tag != 0x30) return 0;
    uint32_t end = pos;
    uint32_t q = pos - vlen;

    if (!der_tlv(der, end, &q, &tag, &val, &vlen) || tag != 0x02) return 0;
    if (!der_tlv(der, end, &q, &tag, &val, &vlen) || tag != 0x30) return 0;
    if (!der_tlv(der, end, &q, &tag, &val, &vlen) || tag != 0x04) return 0;
    return parse_pkcs1(val, vlen, n, n_len, d, d_len);
}

static uint8_t *decode_pem_block(const uint8_t *buf, uint32_t len,
                                 const char *begin, const char *end,
                                 uint32_t *out_len) {
    int b = find_sub(buf, len, 0, begin);
    if (b < 0) return 0;
    uint32_t cs = (uint32_t)b + (uint32_t)s_len(begin);
    int e = find_sub(buf, len, cs, end);
    if (e < 0) return 0;

    uint32_t cap = (uint32_t)(e - (int)cs) / 4u * 3u + 8u;
    uint8_t *out = (uint8_t *)heap_alloc(cap);
    if (!out) return 0;
    int n = crypto_base64_decode((const char *)(buf + cs), (uint32_t)(e - (int)cs),
                                 out, cap);
    if (n <= 0) {
        heap_release(out);
        return 0;
    }
    *out_len = (uint32_t)n;
    return out;
}

int site_pem_load(struct SitePem *out,
                  const uint8_t *crt, uint32_t crt_len,
                  const uint8_t *key, uint32_t key_len) {
    if (!out) return -1;
    m_zero(out, (uint32_t)sizeof(*out));
    if (!crt || !key || crt_len == 0 || key_len == 0) return -1;
    if (crt_len > SITE_PEM_MAX_FILE || key_len > SITE_PEM_MAX_FILE) return -1;

    static const char *begins[SITE_PEM_MAX_CERTS] = {
        "-----BEGIN CERTIFICATE-----",
        "-----BEGIN CERTIFICATE-----",
        "-----BEGIN CERTIFICATE-----",
        "-----BEGIN CERTIFICATE-----"
    };
    const char *end_mark = "-----END CERTIFICATE-----";

    uint32_t from = 0;
    uint32_t count = 0;
    while (count < SITE_PEM_MAX_CERTS) {
        int b = find_sub(crt, crt_len, from, begins[count]);
        if (b < 0) break;
        int e = find_sub(crt, crt_len, (uint32_t)b, end_mark);
        if (e < 0) break;

        uint32_t blen = 0;
        uint8_t *der = decode_pem_block(crt + (uint32_t)b, crt_len - (uint32_t)b,
                                        begins[count], end_mark, &blen);
        if (!der || blen < 64) {
            if (der) heap_release(der);
            break;
        }
        out->cert_alloc[count] = der;
        out->cred.cert[count] = der;
        out->cred.cert_len[count] = blen;
        count++;
        from = (uint32_t)e + (uint32_t)s_len(end_mark);
    }
    if (count == 0) return -1;
    out->cred.cert_count = count;

    uint32_t klen = 0;
    uint8_t *kder = decode_pem_block(key, key_len, "-----BEGIN PRIVATE KEY-----",
                                     "-----END PRIVATE KEY-----", &klen);
    if (!kder) {
        kder = decode_pem_block(key, key_len, "-----BEGIN RSA PRIVATE KEY-----",
                                "-----END RSA PRIVATE KEY-----", &klen);
    }
    if (!kder) {
        site_pem_free(out);
        return -1;
    }

    const uint8_t *n = 0, *d = 0;
    uint32_t n_len = 0, d_len = 0;
    if (!parse_private_key(kder, klen, &n, &n_len, &d, &d_len)) {
        heap_release(kder);
        site_pem_free(out);
        return -1;
    }

    out->key_alloc = kder;
    out->key_alloc_len = klen;
    out->cred.rsa_n = n;
    out->cred.rsa_n_len = n_len;
    out->cred.rsa_d = d;
    out->cred.rsa_d_len = d_len;
    return 0;
}

void site_pem_free(struct SitePem *p) {
    if (!p) return;
    for (uint32_t i = 0; i < SITE_PEM_MAX_CERTS; i++) {
        if (p->cert_alloc[i]) {
            heap_release(p->cert_alloc[i]);
            p->cert_alloc[i] = 0;
        }
    }
    if (p->key_alloc) {
        m_zero(p->key_alloc, p->key_alloc_len);
        heap_release(p->key_alloc);
        p->key_alloc = 0;
        p->key_alloc_len = 0;
    }
    m_zero(&p->cred, (uint32_t)sizeof(p->cred));
}
