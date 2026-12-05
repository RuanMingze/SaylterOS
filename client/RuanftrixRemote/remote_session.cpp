/* ============================================================
 * remote_session.cpp - 网络线程、TLS、帧拼装与输入队列
 * ============================================================ */

#include "remote_session.h"
#include "tls13_client.h"

#include <algorithm>
#include <cstring>
#include <ws2tcpip.h>
#include <windows.h>

namespace {

constexpr uint32_t kHeaderLen = sizeof(RrpHeader);
constexpr uint32_t kFrameBytes = RRP_FRAME_WIDTH * RRP_FRAME_HEIGHT * 4u;

int hexVal(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

bool decodeHexKey(const std::string &hex, std::vector<uint8_t> &out) {
    if (hex.size() != RRP_PSK_HEX_CHARS) return false;
    out.resize(RRP_PSK_BYTES);
    for (uint32_t i = 0; i < RRP_PSK_BYTES; i++) {
        int hi = hexVal(hex[i * 2]);
        int lo = hexVal(hex[i * 2 + 1]);
        if (hi < 0 || lo < 0) return false;
        out[i] = (uint8_t)((hi << 4) | lo);
    }
    return true;
}

bool sendMsg(Tls13Client &tls, uint8_t type, uint32_t seq, uint32_t aux,
             const void *payload, uint32_t len) {
    std::vector<uint8_t> buf(kHeaderLen + len);
    RrpHeader h;
    h.magic = RRP_MAGIC;
    h.type = type;
    h.flags = 0;
    h.length = (uint16_t)len;
    h.seq = seq;
    h.aux = aux;
    memcpy(buf.data(), &h, kHeaderLen);
    if (len) memcpy(buf.data() + kHeaderLen, payload, len);
    return tls.sendApp(buf.data(), (uint32_t)buf.size());
}

bool connectTcp(const std::string &host, uint16_t port, SOCKET &outSock,
                std::string &error) {
    addrinfo hints{};
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_protocol = IPPROTO_TCP;

    addrinfo *res = nullptr;
    char portText[16];
    wsprintfA(portText, "%u", (unsigned)port);
    if (getaddrinfo(host.c_str(), portText, &hints, &res) != 0 || !res) {
        error = "cannot resolve address";
        return false;
    }

    SOCKET s = INVALID_SOCKET;
    for (addrinfo *p = res; p; p = p->ai_next) {
        s = socket(p->ai_family, p->ai_socktype, p->ai_protocol);
        if (s == INVALID_SOCKET) continue;
        if (connect(s, p->ai_addr, (int)p->ai_addrlen) == 0) break;
        closesocket(s);
        s = INVALID_SOCKET;
    }
    freeaddrinfo(res);

    if (s == INVALID_SOCKET) {
        error = "connection refused";
        return false;
    }
    outSock = s;
    return true;
}

} // namespace

RemoteSession::RemoteSession() {
    pixels_.assign(kFrameBytes, 0);
    stats_.frameW = RRP_FRAME_WIDTH;
    stats_.frameH = RRP_FRAME_HEIGHT;
}

RemoteSession::~RemoteSession() {
    stop();
}

void RemoteSession::setError(const std::string &text) {
    {
        std::lock_guard<std::mutex> lk(errMutex_);
        errorText_ = text;
    }
    state_.store((int)SessionState::Error);
}

void RemoteSession::setState(SessionState st) {
    state_.store((int)st);
}

SessionState RemoteSession::state() const {
    return (SessionState)state_.load();
}

std::string RemoteSession::statusText() const {
    std::lock_guard<std::mutex> lk(errMutex_);
    return errorText_;
}

RemoteStats RemoteSession::stats() const {
    std::lock_guard<std::mutex> lk(statsMutex_);
    return stats_;
}

bool RemoteSession::begin(const std::string &host, uint16_t port,
                          const std::string &hexKey, std::string &error) {
    if (thread_.joinable()) {
        error = "session already running";
        return false;
    }
    std::vector<uint8_t> psk;
    if (!decodeHexKey(hexKey, psk)) {
        error = "pairing key must be 64 hex characters";
        return false;
    }
    if (port < RRP_MIN_PORT) {
        error = "port must be >= 1024";
        return false;
    }

    stop_.store(false);
    {
        std::lock_guard<std::mutex> lk(errMutex_);
        errorText_.clear();
    }
    {
        std::lock_guard<std::mutex> lk(statsMutex_);
        stats_.fps = 0.0;
        stats_.kbps = 0.0;
        stats_.rttMs = 0;
        stats_.bytesIn = 0;
        stats_.bytesOut = 0;
        stats_.screenW = 0;
        stats_.screenH = 0;
    }
    {
        std::lock_guard<std::mutex> lk(pixelsMutex_);
        std::fill(pixels_.begin(), pixels_.end(), 0);
        haveFrame_ = false;
        frameSeq_ = 0;
    }
    {
        std::lock_guard<std::mutex> lk(queueMutex_);
        inputQueue_.clear();
    }

    sockHandle_.store(0);
    setState(SessionState::Connecting);
    thread_ = std::thread(&RemoteSession::threadMain, this, host, port, psk);
    return true;
}

void RemoteSession::stop() {
    stop_.store(true);
    uintptr_t h = sockHandle_.load();
    if (h) {
        shutdown((SOCKET)h, SD_BOTH);
        closesocket((SOCKET)h);
        sockHandle_.store(0);
    }
    if (thread_.joinable()) {
        thread_.join();
    }
    setState(SessionState::Idle);
}

void RemoteSession::postMouse(int x, int y, uint8_t buttons, int wheel) {
    if (state_.load() != (int)SessionState::Connected) return;
    RrpMouseInput in{};
    in.x = (int16_t)std::clamp(x, 0, 65535);
    in.y = (int16_t)std::clamp(y, 0, 65535);
    in.buttons = buttons;
    in.wheel = (int8_t)std::clamp(wheel, -127, 127);

    std::vector<uint8_t> buf(kHeaderLen + sizeof(in));
    RrpHeader h;
    h.magic = RRP_MAGIC;
    h.type = RRP_MSG_INPUT_MOUSE;
    h.flags = 0;
    h.length = (uint16_t)sizeof(in);
    h.seq = 0;
    h.aux = 0;
    memcpy(buf.data(), &h, kHeaderLen);
    memcpy(buf.data() + kHeaderLen, &in, sizeof(in));

    std::lock_guard<std::mutex> lk(queueMutex_);
    if (inputQueue_.size() > 512) inputQueue_.pop_front();
    inputQueue_.push_back(std::move(buf));
}

void RemoteSession::postKey(uint8_t scancode, bool down, bool extended) {
    if (state_.load() != (int)SessionState::Connected) return;
    RrpKeyInput in{};
    in.scancode = scancode;
    in.down = down ? 1 : 0;
    in.extended = extended ? 1 : 0;

    std::vector<uint8_t> buf(kHeaderLen + sizeof(in));
    RrpHeader h;
    h.magic = RRP_MAGIC;
    h.type = RRP_MSG_INPUT_KEY;
    h.flags = 0;
    h.length = (uint16_t)sizeof(in);
    h.seq = 0;
    h.aux = 0;
    memcpy(buf.data(), &h, kHeaderLen);
    memcpy(buf.data() + kHeaderLen, &in, sizeof(in));

    std::lock_guard<std::mutex> lk(queueMutex_);
    if (inputQueue_.size() > 512) inputQueue_.pop_front();
    inputQueue_.push_back(std::move(buf));
}

bool RemoteSession::snapshot(std::vector<uint8_t> &out, uint32_t &seq) {
    std::lock_guard<std::mutex> lk(pixelsMutex_);
    if (!haveFrame_) return false;
    out = pixels_;
    seq = frameSeq_;
    return true;
}

void RemoteSession::threadMain(const std::string &host, uint16_t port,
                               const std::vector<uint8_t> &psk) {
    SOCKET sock = INVALID_SOCKET;
    std::string err;
    if (!connectTcp(host, port, sock, err)) {
        setError(err);
        return;
    }
    sockHandle_.store((uintptr_t)sock);

    Tls13Client tls;
    if (!tls.handshake(sock, psk.data(), RRP_HANDSHAKE_TIMEOUT_MS, err)) {
        setError(err.empty() ? "TLS handshake failed" : err);
        sockHandle_.store(0);
        closesocket(sock);
        return;
    }

    /* 发送 HELLO，等待 HELLO_ACK。 */
    RrpHello hello{};
    hello.version = RRP_VERSION;
    hello.capabilities = RRP_CAP_MOUSE | RRP_CAP_KEYBOARD | RRP_CAP_WHEEL;
    hello.client_w = RRP_FRAME_WIDTH;
    hello.client_h = RRP_FRAME_HEIGHT;
    if (!sendMsg(tls, RRP_MSG_HELLO, 0, 0, &hello, sizeof(hello))) {
        setError("cannot send HELLO");
        tls.close();
        sockHandle_.store(0);
        return;
    }
    {
        std::lock_guard<std::mutex> lk(statsMutex_);
        stats_.bytesOut += kHeaderLen + sizeof(hello);
    }

    std::vector<uint8_t> buf(16384);
    std::vector<uint8_t> inputBatch;
    uint32_t lastPing = GetTickCount();
    uint32_t lastStats = GetTickCount();
    uint32_t framesInWindow = 0;
    uint64_t bytesWindow = 0;
    uint64_t bytesTotal = 0;

    while (!stop_.load()) {
        /* 1) 发送输入队列（最多 32 条/轮，避免画面被输入淹没）。 */
        int sent = 0;
        while (sent < 32) {
            std::vector<uint8_t> item;
            {
                std::lock_guard<std::mutex> lk(queueMutex_);
                if (inputQueue_.empty()) break;
                item = std::move(inputQueue_.front());
                inputQueue_.pop_front();
            }
            if (!tls.sendApp(item.data(), (uint32_t)item.size())) {
                setError("send failed");
                break;
            }
            bytesTotal += item.size();
            sent++;
        }
        if (state_.load() == (int)SessionState::Error) break;

        /* 2) 接收：一次处理多条记录。 */
        bool gotAny = false;
        for (int i = 0; i < 64; i++) {
            int n = tls.recvApp(buf.data(), (uint32_t)buf.size());
            if (n < 0) {
                if (!stop_.load()) setError(tls.lastError().empty()
                                                ? "connection closed"
                                                : tls.lastError());
                stop_.store(true);
                break;
            }
            if (n == 0) break;
            gotAny = true;
            bytesTotal += (uint64_t)n;
            handleMessage(buf.data(), (uint32_t)n);
            if (state_.load() == (int)SessionState::Error) break;
        }
        if (stop_.load()) break;

        /* 3) 心跳：PING 的 seq 携带发送时刻，PONG 回显。 */
        uint32_t now = GetTickCount();
        if (now - lastPing >= RRP_PING_INTERVAL_MS) {
            lastPing = now;
            sendMsg(tls, RRP_MSG_PING, now, 0, nullptr, 0);
            bytesTotal += kHeaderLen;
        }

        /* 4) 统计。 */
        if (now - lastStats >= 500) {
            std::lock_guard<std::mutex> lk(statsMutex_);
            stats_.fps = (double)framesInWindow * 1000.0 / (double)(now - lastStats);
            stats_.kbps = (double)(bytesTotal - bytesWindow) * 8.0 /
                          (double)(now - lastStats);
            stats_.bytesIn = bytesTotal;
            stats_.bytesOut = 0;
            framesInWindow = 0;            bytesWindow = bytesTotal;
            lastStats = now;
        }

        if (!gotAny) Sleep(2);
    }

    tls.close();
    sockHandle_.store(0);
}

void RemoteSession::handleMessage(const uint8_t *msg, uint32_t len) {
    if (len < kHeaderLen) return;
    RrpHeader h;
    memcpy(&h, msg, kHeaderLen);
    if (h.magic != RRP_MAGIC) {
        setError("protocol magic mismatch");
        return;
    }
    if (h.length > len - kHeaderLen) {
        setError("truncated message");
        return;
    }
    const uint8_t *payload = msg + kHeaderLen;

    switch (h.type) {
    case RRP_MSG_HELLO_ACK: {
        if (h.length < sizeof(RrpHelloAck)) {
            setError("bad HELLO_ACK");
            return;
        }
        RrpHelloAck ack;
        memcpy(&ack, payload, sizeof(ack));
        if (ack.version != RRP_VERSION) {
            setError("protocol version mismatch");
            return;
        }
        {
            std::lock_guard<std::mutex> lk(statsMutex_);
            stats_.screenW = ack.screen_w;
            stats_.screenH = ack.screen_h;
            stats_.frameW = ack.frame_w;
            stats_.frameH = ack.frame_h;
        }
        {
            std::lock_guard<std::mutex> lk(pixelsMutex_);
            std::fill(pixels_.begin(), pixels_.end(), 0);
            haveFrame_ = false;
        }
        setState(SessionState::Connected);
        break;
    }
    case RRP_MSG_FRAME_BEGIN:
        frameActive_ = true;
        frameId_ = h.aux;
        frameTiles_ = 0;
        break;

    case RRP_MSG_FRAME_TILE: {
        if (!frameActive_ || h.aux >= RRP_TILE_COUNT) break;
        uint32_t idx = h.aux;
        uint32_t ox = 0, oy = 0;
        rrp_tile_origin(idx, &ox, &oy);

        std::lock_guard<std::mutex> lk(pixelsMutex_);
        if (h.length < 1) break;
        uint8_t mode = payload[0];

        if (mode == RRP_TILE_RAW) {
            if (h.length != 1u + RRP_TILE_RAW_BYTES) break;
            const uint8_t *src = payload + 1;
            for (uint32_t row = 0; row < RRP_TILE_SIZE; row++) {
                uint32_t dy = oy + row;
                if (dy >= RRP_FRAME_HEIGHT) break;
                memcpy(pixels_.data() + ((size_t)dy * RRP_FRAME_WIDTH + ox) * 4u,
                       src + row * RRP_TILE_SIZE * 4u, RRP_TILE_SIZE * 4u);
            }
        } else if (mode == RRP_TILE_RLE) {
            uint32_t pos = 1;
            uint32_t pixel = 0;
            while (pos + RRP_RLE_RUN_BYTES <= h.length && pixel < 1024) {
                uint32_t run = rrp_rd16(payload + pos);
                uint32_t color;
                memcpy(&color, payload + pos + 2, 4);
                pos += RRP_RLE_RUN_BYTES;
                if (run == 0 || run > 1024 - pixel) break;

                for (uint32_t k = 0; k < run; k++, pixel++) {
                    uint32_t row = pixel / RRP_TILE_SIZE;
                    uint32_t col = pixel % RRP_TILE_SIZE;
                    uint32_t dy = oy + row;
                    if (dy >= RRP_FRAME_HEIGHT) continue;
                    memcpy(pixels_.data() + ((size_t)dy * RRP_FRAME_WIDTH + ox + col) * 4u,
                           &color, 4);
                }
            }
        }
        frameTiles_++;
        break;
    }
    case RRP_MSG_FRAME_END: {
        if (!frameActive_) break;
        frameActive_ = false;
        std::lock_guard<std::mutex> lk(pixelsMutex_);
        frameSeq_ = h.aux ? h.aux : frameId_;
        haveFrame_ = true;
        break;
    }
    case RRP_MSG_PONG: {
        uint32_t now = GetTickCount();
        uint32_t sentAt = h.seq;
        uint32_t rtt = now - sentAt;
        std::lock_guard<std::mutex> lk(statsMutex_);
        stats_.rttMs = rtt;
        break;
    }
    case RRP_MSG_DISCONNECT:
        setError(h.aux == RRP_CLOSE_KICKED ? "disconnected by remote kickall"
                                           : "disconnected by host");
        stop_.store(true);
        break;
    case RRP_MSG_ERROR:
        setError("remote error " + std::to_string(h.aux));
        stop_.store(true);
        break;
    default:
        break;
    }
}
