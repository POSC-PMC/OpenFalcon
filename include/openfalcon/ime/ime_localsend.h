// SPDX-License-Identifier: MIT
#pragma once

#include <atomic>
#include <cstdint>
#include <functional>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace openfalcon {
namespace ime {

// Normalizes remote incoming text:
// 1. Strip UTF-8 BOM if present.
// 2. Remove NUL bytes.
// 3. Strip at most one trailing line ending (\r\n, else \n, else \r).
// 4. Normalize internal \r\n and \r into \n.
std::string normalizeRemoteText(const std::string &raw);

struct RemoteTextPrompt {
    uint64_t requestId = 0;
    std::string source;      // "LocalSend" or "网页快传"
    std::string senderAlias; // e.g. "Xiaomi 14" or "192.168.9.20"
    std::string fileName;    // optional filename if sent as text file
    std::string text;        // already normalized via normalizeRemoteText()
};

struct ImeLocalSendConfig {
    std::string alias = "Youdao Pen 输入法";
    std::string deviceModel = "Youdao Dictionary Pen";
    uint16_t port = 53317; // 0 binds ephemeral TCP port and disables multicast (for unit tests)
    bool enableMulticast = true;
};

class ImeLocalSendReceiver {
public:
    using OnHintChanged = std::function<void(const std::string &addrHint)>;
    using OnPromptRequest = std::function<void(const RemoteTextPrompt &prompt)>;
    using OnPromptCancel = std::function<void(uint64_t requestId)>;

    ImeLocalSendReceiver() = default;
    ~ImeLocalSendReceiver();

    ImeLocalSendReceiver(const ImeLocalSendReceiver &) = delete;
    ImeLocalSendReceiver &operator=(const ImeLocalSendReceiver &) = delete;

    bool start(const ImeLocalSendConfig &cfg,
               OnHintChanged onHint,
               OnPromptRequest onPrompt,
               OnPromptCancel onCancel);
    void stop();
    void resolvePrompt(uint64_t requestId, bool accepted);

    bool isRunning() const { return mRunning.load(std::memory_order_acquire); }
    uint16_t boundPort() const { return mBoundPort.load(std::memory_order_acquire); }
    std::string addressHint() const;

private:
    struct PendingDecision {
        uint64_t requestId = 0;
        bool accepted = false;
    };

    void runLoop();
    void wakeWorker();

    ImeLocalSendConfig mCfg;
    OnHintChanged mOnHint;
    OnPromptRequest mOnPrompt;
    OnPromptCancel mOnCancel;

    std::atomic<bool> mRunning{false};
    std::atomic<bool> mStopRequested{false};
    std::atomic<uint16_t> mBoundPort{0};

    int mTcpListenFd = -1;
    int mUdpFd = -1;
    int mWakePipe[2] = {-1, -1};

    std::string mFingerprint;

    mutable std::mutex mMutex;
    std::string mAddrHint;
    std::vector<PendingDecision> mDecisionQueue;

    std::thread mThread;
};

} // namespace ime
} // namespace openfalcon
