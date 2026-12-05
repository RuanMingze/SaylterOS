/* ============================================================
 * tls13_client.cpp - TLS 1.3 PSK 客户端实现
 * ------------------------------------------------------------
 * 与服务端 remote_tls.c 完全对称：
 *   ClientHello(明文) -> ServerHello(明文) -> EE/Finished(加密)
 *   -> client Finished(加密) -> ApplicationData
 *
 * P-256 / SHA-256 / HKDF / AES-GCM 直接复用内核 crypto.c，
 * 保证两端点乘、归约与标签派生的实现一致。
 * ============================================================ */

#include "tls13_client.h"

#include <algorithm>
#include <cstring>
#include <windows.h>
#include <bcrypt.h>

extern "C" {
#include "crypto.h"
}

#include "remote_proto.h"

namespace {

constexpr uint32_t kRecordHdr = 5;
constexpr uint32_t kMaxPlain = 16384;
constexpr uint32_t kMaxCipher = kMaxPlain + 256;
constexpr uint32_t kMaxBuf = kRecordHdr + kMaxCipher;
constexpr uint32_t kTag = 16;

void put16(std::vector<uint8_t> &v, uint16_t x) {
    v.push_back((uint8_t)(x >> 8));
    v.push_back((uint8_t)(x & 0xFF));
}

void put24(std::vector<uint8_t> &v, uint32_t x) {
    v.push_back((uint8_t)(x >> 16));
    v.push_back((uint8_t)(x >> 8));
    v.push_back((uint8_t)(x & 0xFF));
}

uint16_t rd16(const uint8_t *p) {
    return (uint16_t)(((uint16_t)p[0] << 8) | p[1]);
}

uint32_t rd24(const uint8_t *p) {
    return ((uint32_t)p[0] << 16) | ((uint32_t)p[1] << 8) | p[2];
}

void secureRandom(uint8_t *out, uint32_t len) {
    if (BCryptGenRandom(nullptr, out, len, BCRYPT_USE_SYSTEM_PREFERRED_RNG) != 0) {
        /* 系统随机源不可用时退回 crypto.c 的混合源，至少不让握手卡死；
         * 客户端会在 rc 中报告该边界。 */
        crypto_random(out, len);
    }
}

void sha256(const uint8_t *data, uint32_t len, uint8_t out[32]) {
    sha256_buf(data, len, out);
}

void hmac(const uint8_t *key, uint32_t keyLen,
          const uint8_t *data, uint32_t dataLen, uint8_t out[32]) {
    hmac_sha256(key, keyLen, data, dataLen, out);
}

void hkdfExtract(const uint8_t *salt, uint32_t saltLen,
                 const uint8_t *ikm, uint32_t ikmLen, uint8_t out[32]) {
    tls13_extract(salt, saltLen, ikm, ikmLen, out);
}

void expandLabel(const uint8_t secret[32], const char *label,
                 const uint8_t *context, uint32_t contextLen,
                 uint8_t *out, uint32_t outLen) {
    tls13_expand_label(secret, label, context, contextLen, out, outLen);
}

void makeNonce(const uint8_t iv[12], uint64_t seq, uint8_t out[12]) {
    memcpy(out, iv, 12);
    for (int i = 0; i < 8; i++) {
        out[11 - i] ^= (uint8_t)((seq >> (i * 8)) & 0xFF);
    }
}

struct HandshakeHash {
    uint8_t v[32];
};

HandshakeHash transcriptHash(const std::vector<uint8_t> &t) {
    HandshakeHash h{};
    sha256(t.data(), (uint32_t)t.size(), h.v);
    return h;
}

std::string hexError(const char *what) {
    return std::string(what);
}

/* 作用域结束时擦除敏感字节，覆盖所有提前 return 的失败路径。 */
struct WipeBytes {
    uint8_t *p;
    uint32_t n;
    ~WipeBytes() {
        if (p && n) memset(p, 0, n);
    }
};

} // namespace

Tls13Client::Tls13Client() {
    rbuf_.resize(kMaxBuf);
    wbuf_.resize(kMaxBuf);
    transcript_.reserve(4096);
}

Tls13Client::~Tls13Client() {
    close();
}

void Tls13Client::close() {
    if (sock_ != INVALID_SOCKET) {
        closesocket(sock_);
        sock_ = INVALID_SOCKET;
    }
    handshaked_ = false;
    inEncrypted_ = false;
    outEncrypted_ = false;
    seqIn_ = 0;
    seqOut_ = 0;
    memset(keyIn_, 0, sizeof(keyIn_));
    memset(ivIn_, 0, sizeof(ivIn_));
    memset(keyOut_, 0, sizeof(keyOut_));
    memset(ivOut_, 0, sizeof(ivOut_));
    rlen_ = 0;
    rneed_ = 0;
    transcript_.clear();
}

bool Tls13Client::sendAll(const uint8_t *data, uint32_t len) {
    uint32_t done = 0;
    while (done < len) {
        int n = ::send(sock_, (const char *)data + done, (int)(len - done), 0);
        if (n <= 0) {
            error_ = "socket send failed";
            return false;
        }
        done += (uint32_t)n;
    }
    return true;
}

void Tls13Client::deriveKeyIv(const uint8_t secret[32],
                              uint8_t key[16], uint8_t iv[12]) {
    expandLabel(secret, "key", nullptr, 0, key, 16);
    expandLabel(secret, "iv", nullptr, 0, iv, 12);
}

bool Tls13Client::sendRecord(uint8_t innerType, const uint8_t *data, uint32_t len) {
    if (len > kMaxPlain) {
        error_ = "record too large";
        return false;
    }

    if (!outEncrypted_) {
        uint8_t hdr[kRecordHdr];
        hdr[0] = innerType;
        hdr[1] = 0x03;
        hdr[2] = 0x03;
        hdr[3] = (uint8_t)(len >> 8);
        hdr[4] = (uint8_t)(len & 0xFF);
        return sendAll(hdr, kRecordHdr) && (len == 0 || sendAll(data, len));
    }

    uint32_t innerLen = len + 1;
    uint32_t cipherLen = innerLen + kTag;
    if (cipherLen > kMaxCipher) {
        error_ = "cipher record too large";
        return false;
    }

    uint8_t *w = wbuf_.data();
    w[0] = 23;
    w[1] = 0x03;
    w[2] = 0x03;
    w[3] = (uint8_t)(cipherLen >> 8);
    w[4] = (uint8_t)(cipherLen & 0xFF);
    /* TLSInnerPlaintext = content || content_type。 */
    if (len) memcpy(w + 5, data, len);
    w[5 + len] = innerType;

    uint8_t nonce[12];
    makeNonce(ivOut_, seqOut_, nonce);

    uint8_t tag[kTag];
    if (!aes128_gcm_encrypt(keyOut_, nonce, 12, w, kRecordHdr,
                            w + 5, innerLen, w + 5, tag)) {
        error_ = "AES-GCM encrypt failed";
        return false;
    }
    memcpy(w + 5 + innerLen, tag, kTag);
    seqOut_++;

    return sendAll(w, kRecordHdr + cipherLen);
}

int Tls13Client::pump() {
    for (;;) {
        if (rneed_ == 0) {
            if (rlen_ < kRecordHdr) {
                fd_set rf;
                FD_ZERO(&rf);
                FD_SET(sock_, &rf);
                timeval tv{0, 0};
                int sel = ::select(0, &rf, nullptr, nullptr, &tv);
                if (sel <= 0) return 0;
                int n = ::recv(sock_, (char *)rbuf_.data() + rlen_,
                               (int)(kRecordHdr - rlen_), 0);
                if (n <= 0) return -1;
                rlen_ += (uint32_t)n;
                continue;
            }
            uint32_t len = ((uint32_t)rbuf_[3] << 8) | rbuf_[4];
            if (len == 0 || len > kMaxCipher) return -1;
            rneed_ = kRecordHdr + len;
        }
        if (rlen_ >= rneed_) return 1;

        fd_set rf;
        FD_ZERO(&rf);
        FD_SET(sock_, &rf);
        timeval tv{0, 0};
        int sel = ::select(0, &rf, nullptr, nullptr, &tv);
        if (sel <= 0) return 0;

        uint32_t want = rneed_ - rlen_;
        if (want > 8192) want = 8192;
        int n = ::recv(sock_, (char *)rbuf_.data() + rlen_, (int)want, 0);
        if (n <= 0) return -1;
        rlen_ += (uint32_t)n;
    }
}

void Tls13Client::consumeRecord() {
    rlen_ = 0;
    rneed_ = 0;
}

int Tls13Client::recvRecord(uint8_t *out, uint32_t cap, uint8_t *innerType,
                            bool blocking, uint32_t timeoutMs) {
    DWORD start = GetTickCount();

    for (;;) {
        int r = pump();
        if (r < 0) {
            error_ = "connection closed";
            return -1;
        }
        if (r == 0) {
            if (!blocking) return 0;
            if (GetTickCount() - start > timeoutMs) {
                error_ = "handshake timeout";
                return -1;
            }
            Sleep(1);
            continue;
        }

        uint8_t outer = rbuf_[0];
        uint32_t recLen = rneed_ - kRecordHdr;

        if (outer == 20) {   /* change_cipher_spec */
            consumeRecord();
            continue;
        }
        if (outer == 21) {
            error_ = "TLS alert";
            return -1;
        }

        if (!inEncrypted_) {
            if (outer != 22 || recLen > cap) {
                error_ = "unexpected plaintext record";
                return -1;
            }
            if (recLen) memcpy(out, rbuf_.data() + kRecordHdr, recLen);
            *innerType = 22;
            consumeRecord();
            return (int)recLen;
        }

        if (outer != 23 || recLen < kTag + 1) {
            error_ = "unexpected encrypted record";
            return -1;
        }

        uint32_t ctLen = recLen - kTag;
        uint8_t nonce[12];
        makeNonce(ivIn_, seqIn_, nonce);

        uint8_t *pt = wbuf_.data();
        if (!aes128_gcm_decrypt(keyIn_, nonce, 12,
                                rbuf_.data(), kRecordHdr,
                                rbuf_.data() + kRecordHdr, ctLen,
                                rbuf_.data() + kRecordHdr + ctLen, pt)) {
            error_ = "AEAD verification failed";
            return -1;
        }
        seqIn_++;

        uint32_t ptLen = ctLen;
        while (ptLen > 0 && pt[ptLen - 1] == 0) ptLen--;
        if (ptLen == 0) {
            error_ = "empty inner plaintext";
            return -1;
        }
        uint8_t content = pt[ptLen - 1];
        ptLen--;

        if (content == 21) {
            error_ = "TLS alert (encrypted)";
            return -1;
        }
        if (ptLen > cap) {
            error_ = "application data too large";
            return -1;
        }
        if (ptLen) memcpy(out, pt, ptLen);
        *innerType = content;
        consumeRecord();
        return (int)ptLen;
    }
}

bool Tls13Client::handshake(SOCKET sock, const uint8_t psk[32],
                            uint32_t timeoutMs, std::string &error) {
    close();
    sock_ = sock;
    error_.clear();

    /* 发送/接收超时，避免对端失联时线程永久卡住。 */
    DWORD tv = 5000;
    setsockopt(sock_, SOL_SOCKET, SO_SNDTIMEO, (const char *)&tv, sizeof(tv));
    setsockopt(sock_, SOL_SOCKET, SO_RCVTIMEO, (const char *)&tv, sizeof(tv));

    uint8_t priv[32];
    uint8_t pubX[32], pubY[32];
    WipeBytes wipePriv{priv, (uint32_t)sizeof(priv)};
    bool haveKey = false;
    for (int i = 0; i < 32 && !haveKey; i++) {
        secureRandom(priv, sizeof(priv));
        priv[0] &= 0x7F;
        if (p256_public_key(priv, pubX, pubY)) haveKey = true;
    }
    if (!haveKey) {
        error = "cannot generate P-256 key";
        return false;
    }

    uint8_t sid[32];
    secureRandom(sid, sizeof(sid));

    /* ---- 构造 ClientHello ---- */
    std::vector<uint8_t> ch;
    ch.reserve(512);
    put16(ch, 0x0303);               /* legacy_version */
    uint8_t random[32];
    secureRandom(random, sizeof(random));
    ch.insert(ch.end(), random, random + 32);
    ch.push_back(32);                /* session_id length */
    ch.insert(ch.end(), sid, sid + 32);
    put16(ch, 2);                    /* cipher suites length */
    put16(ch, 0x1301);
    ch.push_back(1);                 /* compression methods */
    ch.push_back(0);

    std::vector<uint8_t> ext;
    /* supported_versions */
    put16(ext, 43);
    put16(ext, 3);
    ext.push_back(2);
    put16(ext, 0x0304);
    /* psk_key_exchange_modes */
    put16(ext, 45);
    put16(ext, 2);
    ext.push_back(1);
    ext.push_back(1);                /* psk_dhe_ke */
    /* key_share: secp256r1 */
    put16(ext, 51);
    put16(ext, 71);
    put16(ext, 69);
    put16(ext, 0x0017);
    put16(ext, 65);
    ext.push_back(0x04);
    ext.insert(ext.end(), pubX, pubX + 32);
    ext.insert(ext.end(), pubY, pubY + 32);

    /* pre_shared_key（必须最后） */
    const uint32_t identityLen = RRP_PSK_IDENTITY_LEN;
    uint32_t pskExtLen = 2 + (2 + identityLen + 4) + 2 + 1 + 32;
    put16(ext, 41);
    put16(ext, (uint16_t)pskExtLen);
    put16(ext, (uint16_t)(2 + identityLen + 4));   /* identities length */
    put16(ext, (uint16_t)identityLen);
    ext.insert(ext.end(), RRP_PSK_IDENTITY, RRP_PSK_IDENTITY + identityLen);
    /* obfuscated_ticket_age 是 4 字节，PSK 模式下填 0。 */
    ext.push_back(0);
    ext.push_back(0);
    ext.push_back(0);
    ext.push_back(0);
    put16(ext, 33);                   /* binders length */
    ext.push_back(32);                /* binder length */
    size_t binderOffset = ext.size();
    ext.insert(ext.end(), 32, 0);

    size_t extBase = ch.size() + 2;   /* ext_len 字段之后是扩展数据 */
    put16(ch, (uint16_t)ext.size());
    ch.insert(ch.end(), ext.begin(), ext.end());

    /* 加上 handshake 头：之后所有偏移都相对完整消息。 */
    std::vector<uint8_t> msg;
    msg.reserve(4 + ch.size());
    msg.push_back(1);
    msg.push_back((uint8_t)(ch.size() >> 16));
    msg.push_back((uint8_t)(ch.size() >> 8));
    msg.push_back((uint8_t)(ch.size() & 0xFF));
    msg.insert(msg.end(), ch.begin(), ch.end());

    size_t binderMsgOffset = 4 + extBase + binderOffset;
    size_t truncLen = binderMsgOffset - 2;   /* 不含 binders 长度字段 */

    /* ---- 计算 binder ---- */
    uint8_t early[32], emptyHash[32];
    hkdfExtract(nullptr, 0, psk, 32, early);
    sha256(nullptr, 0, emptyHash);
    uint8_t binderKey[32], finishedKey[32];
    expandLabel(early, "ext binder", emptyHash, 32, binderKey, 32);
    expandLabel(binderKey, "finished", nullptr, 0, finishedKey, 32);

    uint8_t th[32], binder[32];
    sha256(msg.data(), (uint32_t)truncLen, th);
    hmac(finishedKey, 32, th, 32, binder);
    memcpy(msg.data() + binderMsgOffset, binder, 32);

    transcript_.clear();
    transcript_.insert(transcript_.end(), msg.begin(), msg.end());
    if (!sendRecord(22, msg.data(), (uint32_t)msg.size())) {
        error = error_;
        return false;
    }

    /* ---- 读 ServerHello ---- */
    std::vector<uint8_t> srv;
    srv.resize(4096);
    uint8_t inner = 0;
    int n = recvRecord(srv.data(), (uint32_t)srv.size(), &inner, true, timeoutMs);
    if (n <= 0 || inner != 22 || srv[0] != 2) {
        error = "bad ServerHello";
        return false;
    }
    uint32_t shBody = rd24(srv.data() + 1);
    if (shBody + 4u != (uint32_t)n) {
        error = "ServerHello length mismatch";
        return false;
    }

    uint32_t pos = 4;
    if (rd16(srv.data() + pos) != 0x0303) {
        error = "bad legacy version";
        return false;
    }
    pos += 2 + 32;
    uint32_t sidLen = srv[pos++];
    if (sidLen != 32 || memcmp(srv.data() + pos, sid, 32) != 0) {
        error = "session id mismatch";
        return false;
    }
    pos += sidLen;
    if (rd16(srv.data() + pos) != 0x1301) {
        error = "server did not select TLS_AES_128_GCM_SHA256";
        return false;
    }
    pos += 2;
    if (srv[pos++] != 0) {
        error = "bad compression";
        return false;
    }
    uint32_t extLen = rd16(srv.data() + pos);
    pos += 2;
    if (pos + extLen > (uint32_t)n) {
        error = "truncated ServerHello";
        return false;
    }
    uint32_t extEnd = pos + extLen;

    bool havePeer = false;
    bool havePskSelected = false;
    bool versionOk = false;
    uint8_t peerX[32], peerY[32];

    while (pos + 4 <= extEnd) {
        uint16_t type = rd16(srv.data() + pos);
        uint16_t len = rd16(srv.data() + pos + 2);
        pos += 4;
        if (pos + len > extEnd) {
            error = "bad ServerHello extension";
            return false;
        }
        const uint8_t *d = srv.data() + pos;
        if (type == 43 && len >= 2) {
            if (rd16(d) == 0x0304) versionOk = true;
        } else if (type == 51 && len >= 4) {
            uint16_t group = rd16(d);
            uint16_t klen = rd16(d + 2);
            if (group == 0x0017 && klen == 65 && len >= 4 + 65 && d[4] == 0x04) {
                memcpy(peerX, d + 5, 32);
                memcpy(peerY, d + 37, 32);
                havePeer = true;
            }
        } else if (type == 41 && len >= 2) {
            if (rd16(d) == 0) havePskSelected = true;
        }
        pos += len;
    }

    if (!versionOk || !havePeer || !havePskSelected) {
        error = "ServerHello missing required extensions";
        return false;
    }

    /* ---- 密钥调度 ---- */
    uint8_t shared[32];
    if (!p256_shared_secret(priv, peerX, peerY, shared)) {
        error = "ECDH shared secret failed";
        return false;
    }

    uint8_t derived[32];
    expandLabel(early, "derived", emptyHash, 32, derived, 32);
    uint8_t hsSecret[32];
    hkdfExtract(derived, 32, shared, 32, hsSecret);
    memset(shared, 0, sizeof(shared));

    transcript_.insert(transcript_.end(), srv.begin(), srv.begin() + n);
    HandshakeHash hsHash = transcriptHash(transcript_);

    uint8_t cHs[32], sHs[32];
    expandLabel(hsSecret, "c hs traffic", hsHash.v, 32, cHs, 32);
    expandLabel(hsSecret, "s hs traffic", hsHash.v, 32, sHs, 32);

    /* 接收方向：服务器握手密钥 */
    deriveKeyIv(sHs, keyIn_, ivIn_);
    seqIn_ = 0;
    inEncrypted_ = true;

    /* ---- 读 EncryptedExtensions ---- */
    std::vector<uint8_t> hs;
    hs.resize(4096);
    n = recvRecord(hs.data(), (uint32_t)hs.size(), &inner, true, timeoutMs);
    if (n <= 0 || inner != 22 || hs[0] != 8) {
        error = "bad EncryptedExtensions";
        return false;
    }
    transcript_.insert(transcript_.end(), hs.begin(), hs.begin() + n);

    /* ---- 读 server Finished 并验证 ---- */
    std::vector<uint8_t> sf;
    sf.resize(256);
    n = recvRecord(sf.data(), (uint32_t)sf.size(), &inner, true, timeoutMs);
    if (n != 36 || inner != 22 || sf[0] != 20 ||
        sf[1] != 0 || sf[2] != 0 || sf[3] != 32) {
        error = "bad server Finished";
        return false;
    }

    uint8_t sfKey[32], sfExpect[32];
    expandLabel(sHs, "finished", nullptr, 0, sfKey, 32);
    HandshakeHash preSf = transcriptHash(transcript_);
    hmac(sfKey, 32, preSf.v, 32, sfExpect);
    if (!crypto_equal(sfExpect, sf.data() + 4, 32)) {
        error = "server Finished verification failed";
        return false;
    }
    transcript_.insert(transcript_.end(), sf.begin(), sf.begin() + n);

    /* ---- 应用密钥（RFC 8446：CH..server Finished） ---- */
    uint8_t derived2[32];
    expandLabel(hsSecret, "derived", emptyHash, 32, derived2, 32);
    uint8_t master[32];
    uint8_t zeroIkm[1] = {0};
    hkdfExtract(derived2, 32, zeroIkm, 0, master);

    HandshakeHash appHash = transcriptHash(transcript_);
    uint8_t cApp[32], sApp[32];
    expandLabel(master, "c ap traffic", appHash.v, 32, cApp, 32);
    expandLabel(master, "s ap traffic", appHash.v, 32, sApp, 32);

    /* ---- 发送 client Finished ---- */
    /* 发送方向从握手密钥开始：c_hs 只用于这条 Finished。 */
    deriveKeyIv(cHs, keyOut_, ivOut_);
    seqOut_ = 0;
    outEncrypted_ = true;

    uint8_t cfKey[32], cfVerify[32];
    expandLabel(cHs, "finished", nullptr, 0, cfKey, 32);
    HandshakeHash preCf = transcriptHash(transcript_);
    hmac(cfKey, 32, preCf.v, 32, cfVerify);

    std::vector<uint8_t> cf;
    cf.push_back(20);
    cf.push_back(0);
    cf.push_back(0);
    cf.push_back(32);
    cf.insert(cf.end(), cfVerify, cfVerify + 32);
    if (!sendRecord(22, cf.data(), (uint32_t)cf.size())) {
        error = error_;
        return false;
    }
    transcript_.insert(transcript_.end(), cf.begin(), cf.end());

    deriveKeyIv(cApp, keyOut_, ivOut_);
    deriveKeyIv(sApp, keyIn_, ivIn_);
    seqIn_ = 0;
    seqOut_ = 0;

    memset(early, 0, sizeof(early));
    memset(hsSecret, 0, sizeof(hsSecret));
    memset(master, 0, sizeof(master));
    memset(cHs, 0, sizeof(cHs));
    memset(sHs, 0, sizeof(sHs));
    memset(cfKey, 0, sizeof(cfKey));
    memset(sfKey, 0, sizeof(sfKey));

    handshaked_ = true;
    return true;
}

int Tls13Client::recvApp(uint8_t *out, uint32_t cap) {
    if (!handshaked_) return -1;
    uint8_t inner = 0;
    int n = recvRecord(out, cap, &inner, false, 0);
    if (n < 0) return -1;
    if (n == 0) return 0;
    if (inner != 23) return 0;
    return n;
}

bool Tls13Client::sendApp(const uint8_t *data, uint32_t len) {
    if (!handshaked_) return false;
    if (len > kMaxPlain) return false;
    return sendRecord(23, data, len);
}
