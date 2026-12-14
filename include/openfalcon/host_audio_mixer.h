// SPDX-License-Identifier: MIT
#pragma once

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace openfalcon {

constexpr uint32_t kOfAudioShmMagic = 0x4F464155u; // "OFAU"
constexpr uint32_t kOfAudioShmVersion = 1u;
constexpr uint32_t kOfAudioSampleRate = 48000u;
constexpr uint32_t kOfAudioChannels = 2u;
constexpr uint32_t kOfAudioRingFrames = 8192u; // ~170.6ms @ 48kHz

struct alignas(64) OfAudioShmRing {
    uint32_t magic;
    uint32_t version;
    uint32_t sampleRate;
    uint32_t channels;
    uint32_t capacityFrames;
    uint32_t active;
    uint32_t paused;
    uint32_t reserved0;
    alignas(64) uint64_t writeFrame;
    alignas(64) uint64_t readFrame;
    alignas(64) int16_t pcm[kOfAudioRingFrames * kOfAudioChannels];
};

static_assert(offsetof(OfAudioShmRing, pcm) % 64 == 0, "OfAudioShmRing::pcm must be 64-byte aligned");

class HostAudioMixer {
public:
    class InternalStream {
    public:
        ~InternalStream();
        void writePcm(const int16_t *interleavedS16, size_t frameCount);
        void setGain(double gain);
        void setPaused(bool paused);
        void close();

    private:
        friend class HostAudioMixer;
        struct Impl;
        explicit InternalStream(std::shared_ptr<Impl> impl);
        std::shared_ptr<Impl> mImpl;
    };

    using ActivityCallback = std::function<void(const std::string &appId, bool outputting)>;

    static HostAudioMixer &instance();

    void start();
    void shutdown();

    std::shared_ptr<InternalStream> createInternalStream(const std::string &appId);
    bool registerSubEngineRing(const std::string &appId, int shmFd);
    void unregisterSubEngineRing(const std::string &appId);
    void unregisterSubEngineRingFd(int shmFd);

    void setMasterGain(double gain);
    double masterGain() const;
    void notifyRouteChanged();

    bool isAppOutputtingAudio(const std::string &appId) const;
    std::string activeAudioAppId() const;
    void setActivityCallback(ActivityCallback cb);

private:
    HostAudioMixer() = default;
    ~HostAudioMixer();
    HostAudioMixer(const HostAudioMixer &) = delete;
    HostAudioMixer &operator=(const HostAudioMixer &) = delete;

    void mixerThreadLoop();

    struct SubRingEntry {
        std::string appId;
        int shmFd = -1;
        OfAudioShmRing *ring = nullptr;
        size_t mapSize = 0;
        int64_t lastActiveMs = 0;
        bool wasOutputting = false;
    };

    mutable std::mutex mMutex;
    std::vector<std::shared_ptr<InternalStream::Impl>> mInternalStreams;
    std::vector<SubRingEntry> mSubRings;
    std::atomic<bool> mRunning{false};
    std::atomic<bool> mStopRequested{false};
    std::atomic<uint64_t> mRouteEpoch{1};
    std::atomic<double> mMasterGain{1.0};
    ActivityCallback mActivityCb;
    std::thread mThread;
    // Condition variable implemented in .cpp via pimpl-like static or member
    void wakeMixer();
};

std::string resolveOfShmAlsaPluginSo(const std::string &modDir = {},
                                     const std::string &exeDir = {},
                                     const std::string &fallbackAlsaDir = {});
bool buildMergedAlsaPluginDir(const std::string &dstDir,
                              const std::string &baseAlsaDir,
                              const std::string &ofshmSoPath);
bool writeOfShmAlsaConf(const char *dstPath);

} // namespace openfalcon
