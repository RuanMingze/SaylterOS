/* ============================================================
 * remote_session.h - 远程控制客户端会话（网络线程 + 帧拼装）
 * ============================================================ */

#ifndef RUANFTRIX_REMOTE_SESSION_H
#define RUANFTRIX_REMOTE_SESSION_H

#include <atomic>
#include <cstdint>
#include <deque>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "remote_proto.h"

enum class SessionState {
    Idle = 0,
    Connecting = 1,
    Connected = 2,
    Error = 3
};

struct RemoteStats {
    double   fps = 0.0;
    double   kbps = 0.0;
    uint32_t rttMs = 0;
    uint32_t screenW = 0;
    uint32_t screenH = 0;
    uint32_t frameW = RRP_FRAME_WIDTH;
    uint32_t frameH = RRP_FRAME_HEIGHT;
    uint64_t bytesIn = 0;
    uint64_t bytesOut = 0;
};

class RemoteSession {
public:
    RemoteSession();
    ~RemoteSession();

    RemoteSession(const RemoteSession &) = delete;
    RemoteSession &operator=(const RemoteSession &) = delete;

    /* 启动连接线程。hexKey 必须是 64 个十六进制字符。 */
    bool begin(const std::string &host, uint16_t port, const std::string &hexKey,
               std::string &error);

    void stop();

    SessionState state() const;
    std::string statusText() const;

    void postMouse(int x, int y, uint8_t buttons, int wheel);
    void postKey(uint8_t scancode, bool down, bool extended);

    /* 拷贝最近一帧到 out（RRP_FRAME_WIDTH * RRP_FRAME_HEIGHT * 4 字节）。
     * 返回 false 表示还没有任何帧。 */
    bool snapshot(std::vector<uint8_t> &out, uint32_t &seq);

    RemoteStats stats() const;

private:
    void threadMain(const std::string &host, uint16_t port,
                    const std::vector<uint8_t> &psk);
    void handleMessage(const uint8_t *msg, uint32_t len);
    void setError(const std::string &text);
    void setState(SessionState st);

    std::thread thread_;
    std::atomic<bool> stop_{false};
    std::atomic<int> state_{0};

    mutable std::mutex errMutex_;
    std::string errorText_;

    mutable std::mutex statsMutex_;
    RemoteStats stats_;

    std::mutex queueMutex_;
    std::deque<std::vector<uint8_t>> inputQueue_;

    std::mutex pixelsMutex_;
    std::vector<uint8_t> pixels_;
    uint32_t frameSeq_ = 0;
    bool haveFrame_ = false;

    /* 帧拼装（网络线程独占） */
    bool frameActive_ = false;
    uint32_t frameId_ = 0;
    uint32_t frameTiles_ = 0;

    /* 用于关闭 socket 唤醒线程 */
    std::atomic<uintptr_t> sockHandle_{0};
};

#endif /* RUANFTRIX_REMOTE_SESSION_H */
