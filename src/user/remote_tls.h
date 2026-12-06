/* ============================================================
 * remote_tls.h - SaylterOS 远程控制：TLS 1.3 PSK 服务端
 * ------------------------------------------------------------
 * 只实现 RFC 8446 中本系统需要的子集：
 *   - 密码套件 TLS_AES_128_GCM_SHA256 (0x1301)
 *   - PSK-only（psk_dhe_ke），不发送 Certificate / CertificateVerify
 *   - 密钥交换 secp256r1（P-256），与内核 crypto.c 的 P-256 实现一致
 *   - 单条 TCP 连接、单会话、无 0-RTT、无 HelloRetryRequest
 *
 * 安全边界：
 *   - PSK 是唯一身份凭证；没有 PSK 无法完成 binder，连接在
 *     ClientHello 阶段就被拒绝；
 *   - 握手与记录层全部使用 AEAD，网络上看不到画面或输入明文；
 *   - 证书链不可用：内核 crypto 只有签名“验证”，没有私钥签名，
 *     因此不能做标准 X.509 服务端。PSK 是 TLS 1.3 的官方模式。
 * ============================================================ */

#ifndef SAYLTER_REMOTE_TLS_H
#define SAYLTER_REMOTE_TLS_H

#include <stdint.h>
#include "crypto.h"
#include "remote_proto.h"

#define TLS13_RECORD_HDR        5u
#define TLS13_MAX_PLAIN         16384u
#define TLS13_MAX_CIPHER        (TLS13_MAX_PLAIN + 256u)
#define TLS13_MAX_BUF           (TLS13_RECORD_HDR + TLS13_MAX_CIPHER)
#define TLS13_TAG               16u
#define TLS13_KEY               16u
#define TLS13_IV                12u

#define TLS13_CT_CCS            20u
#define TLS13_CT_ALERT          21u
#define TLS13_CT_HANDSHAKE      22u
#define TLS13_CT_APPDATA        23u
#define TLS13_HS_CLIENT_HELLO   1u
#define TLS13_HS_SERVER_HELLO   2u
#define TLS13_HS_ENCRYPTED_EXT  8u
#define TLS13_HS_CERTIFICATE    11u
#define TLS13_HS_CERT_VERIFY    15u
#define TLS13_HS_FINISHED       20u

/* HTTPS 证书凭据：最多 4 张证书链 + RSA 私钥 (n, d)。 */
struct Tls13Cred {
    const uint8_t *cert[4];
    uint32_t       cert_len[4];
    uint32_t       cert_count;
    const uint8_t *rsa_n;
    uint32_t       rsa_n_len;
    const uint8_t *rsa_d;
    uint32_t       rsa_d_len;
};

struct Tls13Conn {
    int      fd;
    int      handshaked;
    int      failed;
    uint32_t error;

    /* 记录层方向密钥 */
    uint8_t  key_in[TLS13_KEY];
    uint8_t  iv_in[TLS13_IV];
    uint8_t  key_out[TLS13_KEY];
    uint8_t  iv_out[TLS13_IV];
    uint64_t seq_in;
    uint64_t seq_out;
    int      in_encrypted;
    int      out_encrypted;

    /* 接收缓冲：一条完整 TLS 记录（头 + 密文） */
    uint8_t  rbuf[TLS13_MAX_BUF];
    uint32_t rlen;          /* 已收到的字节数 */
    uint32_t rneed;         /* 当前记录总长（0 = 还没读到完整头） */

    /* 握手 transcript（SHA-256 增量） */
    struct Sha256Ctx transcript;

    /* 发送缓冲：一条完整记录的密文部分 */
    uint8_t  wbuf[TLS13_MAX_BUF];
};

/* 完成服务端握手。成功返回 0；失败返回 -1，error 写入 RRP_ERR_*。
 * timeout_ms 是单次等待对端数据的上限，整个握手另受内部总预算限制。 */
int tls13_server_handshake(struct Tls13Conn *c, int fd,
                           const uint8_t psk[RRP_PSK_BYTES],
                           uint32_t timeout_ms);

/* 证书模式（TLS 1.3 + rsa_pss_rsae_sha256，X25519 或 P-256）。 */
int tls13_server_handshake_cert(struct Tls13Conn *c, int fd,
                                const struct Tls13Cred *cred,
                                uint32_t timeout_ms);

/* 非阻塞读取一条应用数据记录。
 * 返回 >0 = 明文字节数；0 = 数据还没到齐；-1 = 连接关闭或协议错误。 */
int tls13_recv_app(struct Tls13Conn *c, uint8_t *out, uint32_t cap);

/* 发送一条或多条应用数据记录。len <= TLS13_MAX_PLAIN 时一条记录。
 * 成功返回 0。 */
int tls13_send_app(struct Tls13Conn *c, const uint8_t *data, uint32_t len);

/* 发送 close_notify 后再由调用方关闭 TCP。 */
void tls13_close_notify(struct Tls13Conn *c);

/* 关闭并擦除密钥材料。 */
void tls13_conn_close(struct Tls13Conn *c);

#endif /* SAYLTER_REMOTE_TLS_H */
