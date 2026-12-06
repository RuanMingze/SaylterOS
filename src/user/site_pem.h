/* site_pem.h - 从 SlyzFS 的 PEM 文件加载 HTTPS 证书与 RSA 私钥 */
#ifndef SAYLTER_SITE_PEM_H
#define SAYLTER_SITE_PEM_H

#include <stdint.h>
#include "remote_tls.h"

#define SITE_PEM_MAX_CERTS 4
#define SITE_PEM_MAX_FILE  16384u

struct SitePem {
    struct Tls13Cred cred;
    uint8_t *cert_alloc[SITE_PEM_MAX_CERTS];
    uint8_t *key_alloc;
    uint32_t key_alloc_len;
};

/* 成功返回 0；证书或私钥格式错误返回 -1。 */
int  site_pem_load(struct SitePem *out,
                   const uint8_t *crt, uint32_t crt_len,
                   const uint8_t *key, uint32_t key_len);
void site_pem_free(struct SitePem *p);

#endif
