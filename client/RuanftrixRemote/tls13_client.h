/* ============================================================
 * tls13_client.h - Ruanftrix Remote 的 TLS 1.3 PSK 客户端
 * ------------------------------------------------------------
 * 与服务端 src/user/remote_tls.c 使用完全相同的原语与密钥调度：
 *   - crypto.c（SHA-256 / HMAC / HKDF / AES-128-GCM / P-256）
 *   - psk_dhe_ke + secp256r1
 *   - TLS_AES_128_GCM_SHA256
 *
 * 只支持本项目的被控端，不实现证书、0-RTT、HelloRetryRequest。
 * ============================================================ */

#ifndef RUANFTRIX_TLS13_CLIENT_H
#define RUANFTRIX_TLS13_CLIENT_H

#include <cstdint>
#include <string>
#include <vector>
#include <winsock2.h>

class Tls13Client {
public:
    Tls13Client();
    ~Tls13Client();

    Tls13Client(const Tls13Client &) = delete;
    Tls13Client &operator=(const Tls13Client &) = delete;

    /* 在已连接 socket 上完成握手。psk 为 32 字节。 */
    bool handshake(SOCKET sock, const uint8_t psk[32], uint32_t timeout_ms,
                   std::string &error);

    void close();
    bool established() const { return handshaked_; }

    /* 非阻塞读取一条应用数据记录。
     * 返回 >0 字节数；0 暂无完整记录；-1 连接已关闭/协议错误。 */
    int recvApp(uint8_t *out, uint32_t cap);

    /* 发送一条应用数据记录（len <= 16384）。 */
    bool sendApp(const uint8_t *data, uint32_t len);

    /* 最近一次错误。 */
    const std::string &lastError() const { return error_; }

private:
    bool sendRecord(uint8_t innerType, const uint8_t *data, uint32_t len);
    int  recvRecord(uint8_t *out, uint32_t cap, uint8_t *innerType,
                    bool blocking, uint32_t timeoutMs);
    int  pump();
    void consumeRecord();

    bool sendAll(const uint8_t *data, uint32_t len);

    void deriveKeyIv(const uint8_t secret[32], uint8_t key[16], uint8_t iv[12]);

    SOCKET sock_ = INVALID_SOCKET;
    bool handshaked_ = false;
    bool inEncrypted_ = false;
    bool outEncrypted_ = false;
    std::string error_;

    uint8_t keyIn_[16]{};
    uint8_t ivIn_[12]{};
    uint8_t keyOut_[16]{};
    uint8_t ivOut_[12]{};
    uint64_t seqIn_ = 0;
    uint64_t seqOut_ = 0;

    std::vector<uint8_t> rbuf_;
    uint32_t rlen_ = 0;
    uint32_t rneed_ = 0;

    /* 完整握手消息（CH/SH/EE/SF/CF），用于增量计算 transcript。 */
    std::vector<uint8_t> transcript_;

    std::vector<uint8_t> wbuf_;
};

#endif /* RUANFTRIX_TLS13_CLIENT_H */
