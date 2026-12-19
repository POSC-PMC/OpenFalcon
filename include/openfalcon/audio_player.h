// SPDX-License-Identifier: MIT
#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace openfalcon {

struct AudioPlaybackStatus {
    bool active = false;
    bool playing = false;
    bool paused = false;
    bool loop = false;
    std::string uuid;
    std::string appId;
    std::string source;
    int64_t positionMs = 0;
    int64_t durationMs = 0;
    double rate = 1.0;
    double volume = 1.0;
};

using AudioEventCallback = std::function<void(const std::string &event,
                                              const std::string &uuid,
                                              const std::string &appId,
                                              int64_t positionMs,
                                              const std::string &errorMsg)>;

class AudioPlayerEngine {
public:
    static AudioPlayerEngine &instance();

    bool play(const std::string &appId,
              const std::string &source,
              int64_t startMs,
              double rate,
              double volume,
              bool loop,
              std::string &outUuid,
              std::string &outError,
              AudioEventCallback onEvent = nullptr,
              const std::vector<std::pair<std::string, std::string>> &headers = {});

    bool pause(const std::string &uuid = "");
    bool resume(const std::string &uuid = "");
    bool stop(const std::string &uuid = "");
    void stopForApp(const std::string &appId);

    bool seek(int64_t positionMs, const std::string &uuid = "");
    bool setRate(double rate, const std::string &uuid = "");
    bool setLoop(bool loop, const std::string &uuid = "");

    void setVolume(double vol);
    double volume() const;

    AudioPlaybackStatus status() const;
    bool isActiveForApp(const std::string &appId) const;
    bool isPlayingForApp(const std::string &appId) const;

    void shutdown();

private:
    AudioPlayerEngine() = default;
    ~AudioPlayerEngine();
    AudioPlayerEngine(const AudioPlayerEngine &) = delete;
    AudioPlayerEngine &operator=(const AudioPlayerEngine &) = delete;

    struct ActiveStream;
    void stopLocked(std::unique_lock<std::mutex> &lk);

    mutable std::mutex mMutex;
    std::shared_ptr<ActiveStream> mCurrent;
    uint64_t mNextSeq = 1;
    double mMasterGain = 1.0;
};

} // namespace openfalcon
