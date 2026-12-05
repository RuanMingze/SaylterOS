/* ============================================================
 * tls.h - TLS 客户端（1.3 / 1.2 / 1.1）
 * ------------------------------------------------------------
 * 用法：
 *   int rc = tls_connect(host, 443, 1);
 *   tls_write(req, len);
 *   while ((n = tls_read(buf, sizeof(buf))) > 0) ...
 *   tls_close();
 *
 * 支持：
 *   - TLS 1.3：TLS_AES_128_GCM_SHA256 + X25519；
 *   - TLS 1.2：ECDHE-RSA/ECDSA 与 RSA 密钥交换，AES-128-GCM 或
 *     AES-128-CBC + HMAC-SHA1/SHA256；
 *   - TLS 1.1：RSA / ECDHE 密钥交换 + AES-128-CBC + HMAC-SHA1，
 *     使用 TLS 1.0 PRF 与显式 IV。
 *
 * 证书链验证交给 x509.c；即使验证失败，tls_info() 仍保留
 * 服务器证书与失败原因，供浏览器展示与“继续访问”使用。
 * ============================================================ */

#ifndef TLS_H
#define TLS_H

#include <stdint.h>
#include "x509.h"

#define TLS_OK              0
#define TLS_ERR_IO         (-1)
#define TLS_ERR_PROTOCOL   (-2)
#define TLS_ERR_VERIFY     (-3)
#define TLS_ERR_UNSUPPORTED (-4)
#define TLS_ERR_ALERT      (-5)

#define TLS_VERSION_13 0x0304
#define TLS_VERSION_12 0x0303
#define TLS_VERSION_11 0x0302

struct TlsInfo {
    int      version;          /* TLS_VERSION_* */
    uint16_t cipher;           /* 协商出的密码套件 */
    const char *version_name;  /* "TLS 1.3" 等 */
    const char *cipher_name;
    int      verified;         /* 证书链验证通过 */
    char     verify_error[96]; /* 验证失败原因 */
    int      has_cert;
    struct X509Info cert;      /* 叶子证书 */
};

int  tls_connect(const char *host, uint16_t port, int verify);
int  tls_connect_addr(const char *host, uint32_t ip, uint16_t port, int verify);
int  tls_write(const void *data, uint32_t len);
int  tls_read(void *buf, uint32_t len);
void tls_close(void);

int  tls_is_open(void);
const char *tls_error_text(void);

/* 最近一次连接的信息（握手失败后仍然有效）。 */
const struct TlsInfo *tls_info(void);

/* 打开握手字节级诊断（curl -v 使用）。 */
void tls_set_debug(int enabled);

#endif /* TLS_H */
