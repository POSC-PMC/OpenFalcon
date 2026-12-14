// SPDX-License-Identifier: MIT
#include "openfalcon/host_audio_mixer.h"
#include "alsa_dyn.h"
#include "openfalcon/device_hal.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <dirent.h>
#include <dlfcn.h>
#include <pthread.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

namespace openfalcon {

namespace {

constexpr size_t kMixChunkFrames = 960; // 20.0ms @ 48kHz
constexpr int64_t kSpeakerIdleCloseMs = 8000;
constexpr int64_t kBtIdleCloseMs = 30000;
constexpr int64_t kActivityHoldMs = 800;

int64_t mixerNowMs() {
    using namespace std::chrono;
    return duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
}

std::condition_variable g_mixerCv;
std::atomic<uint64_t> g_mixerWakeSeq{0};
std::atomic<bool> g_prewarmRequested{false};

} // namespace

struct HostAudioMixer::InternalStream::Impl {
    std::string appId;
    std::mutex mtx;
    std::condition_variable spaceCv;
    std::vector<int16_t> ring; // kOfAudioRingFrames * 2
    uint64_t writeFrame = 0;
    uint64_t readFrame = 0;
    double gain = 1.0;
    bool paused = false;
    bool closed = false;
    int64_t lastActiveMs = 0;
    bool wasOutputting = false;

    Impl(std::string id) : appId(std::move(id)), ring(kOfAudioRingFrames * kOfAudioChannels, 0) {}
};

HostAudioMixer::InternalStream::InternalStream(std::shared_ptr<Impl> impl)
    : mImpl(std::move(impl)) {}

HostAudioMixer::InternalStream::~InternalStream() {
    close();
}

void HostAudioMixer::InternalStream::writePcm(const int16_t *interleavedS16, size_t frameCount) {
    if (!mImpl || !interleavedS16 || frameCount == 0) return;
    size_t offsetFrames = 0;
    while (offsetFrames < frameCount) {
        size_t chunk = 0;
        {
            std::unique_lock<std::mutex> lk(mImpl->mtx);
            mImpl->spaceCv.wait_for(lk, std::chrono::milliseconds(50), [&]() {
                return mImpl->closed || (mImpl->writeFrame - mImpl->readFrame) < kOfAudioRingFrames;
            });
            if (mImpl->closed) return;
            uint64_t used = mImpl->writeFrame - mImpl->readFrame;
            if (used >= kOfAudioRingFrames) continue;
            size_t avail = static_cast<size_t>(kOfAudioRingFrames - used);
            chunk = std::min(avail, frameCount - offsetFrames);
            for (size_t i = 0; i < chunk; ++i) {
                uint64_t idx = (mImpl->writeFrame + i) % kOfAudioRingFrames;
                mImpl->ring[idx * 2] = interleavedS16[(offsetFrames + i) * 2];
                mImpl->ring[idx * 2 + 1] = interleavedS16[(offsetFrames + i) * 2 + 1];
            }
            mImpl->writeFrame += chunk;
            mImpl->lastActiveMs = mixerNowMs();
        }
        offsetFrames += chunk;
        HostAudioMixer::instance().wakeMixer();
    }
}

void HostAudioMixer::InternalStream::setGain(double gain) {
    if (!mImpl) return;
    std::lock_guard<std::mutex> lk(mImpl->mtx);
    mImpl->gain = std::isfinite(gain) ? std::clamp(gain, 0.0, 2.0) : 1.0;
}

void HostAudioMixer::InternalStream::setPaused(bool paused) {
    if (!mImpl) return;
    {
        std::lock_guard<std::mutex> lk(mImpl->mtx);
        mImpl->paused = paused;
        if (paused) {
            mImpl->readFrame = mImpl->writeFrame;
        }
    }
    mImpl->spaceCv.notify_all();
    HostAudioMixer::instance().wakeMixer();
}

void HostAudioMixer::InternalStream::close() {
    if (!mImpl) return;
    {
        std::lock_guard<std::mutex> lk(mImpl->mtx);
        mImpl->closed = true;
    }
    mImpl->spaceCv.notify_all();
    HostAudioMixer::instance().wakeMixer();
}

HostAudioMixer &HostAudioMixer::instance() {
    static HostAudioMixer sInst;
    return sInst;
}

HostAudioMixer::~HostAudioMixer() {
    shutdown();
}

void HostAudioMixer::start() {
    std::lock_guard<std::mutex> lk(mMutex);
    if (mRunning.load(std::memory_order_acquire)) return;
    mStopRequested.store(false, std::memory_order_release);
    mRunning.store(true, std::memory_order_release);
    mThread = std::thread([this]() {
        pthread_setname_np(pthread_self(), "of_audio_mix");
        mixerThreadLoop();
    });
}

void HostAudioMixer::shutdown() {
    {
        std::lock_guard<std::mutex> lk(mMutex);
        if (!mRunning.load(std::memory_order_acquire)) return;
        mStopRequested.store(true, std::memory_order_release);
        for (auto &s : mInternalStreams) {
            if (s) {
                std::lock_guard<std::mutex> slk(s->mtx);
                s->closed = true;
                s->spaceCv.notify_all();
            }
        }
    }
    g_mixerWakeSeq.fetch_add(1, std::memory_order_acq_rel);
    g_mixerCv.notify_all();
    if (mThread.joinable() && mThread.get_id() != std::this_thread::get_id()) {
        mThread.join();
    }
    std::lock_guard<std::mutex> lk(mMutex);
    for (auto &sr : mSubRings) {
        if (sr.ring && sr.ring != MAP_FAILED) {
            ::munmap(sr.ring, sr.mapSize);
        }
    }
    mSubRings.clear();
    mInternalStreams.clear();
    mRunning.store(false, std::memory_order_release);
}

void HostAudioMixer::wakeMixer() {
    g_mixerWakeSeq.fetch_add(1, std::memory_order_acq_rel);
    g_mixerCv.notify_all();
}

std::shared_ptr<HostAudioMixer::InternalStream> HostAudioMixer::createInternalStream(const std::string &appId) {
    start();
    auto impl = std::make_shared<InternalStream::Impl>(appId);
    {
        std::lock_guard<std::mutex> lk(mMutex);
        mInternalStreams.push_back(impl);
    }
    g_prewarmRequested.store(true, std::memory_order_release);
    wakeMixer();
    return std::shared_ptr<InternalStream>(new InternalStream(impl));
}

bool HostAudioMixer::registerSubEngineRing(const std::string &appId, int shmFd) {
    if (shmFd < 0) return false;
    start();
    constexpr size_t mapSz = sizeof(OfAudioShmRing);
    void *mapped = ::mmap(nullptr, mapSz, PROT_READ | PROT_WRITE, MAP_SHARED, shmFd, 0);
    if (mapped == MAP_FAILED) {
        return false;
    }
    auto *ring = static_cast<OfAudioShmRing *>(mapped);
    if (ring->magic != kOfAudioShmMagic || ring->version != kOfAudioShmVersion) {
        ::munmap(mapped, mapSz);
        return false;
    }

    std::lock_guard<std::mutex> lk(mMutex);
    for (auto &sr : mSubRings) {
        if (sr.appId == appId && sr.shmFd == shmFd) {
            ::munmap(mapped, mapSz);
            return true;
        }
    }
    SubRingEntry ent;
    ent.appId = appId;
    ent.shmFd = shmFd;
    ent.ring = ring;
    ent.mapSize = mapSz;
    mSubRings.push_back(std::move(ent));
    wakeMixer();
    return true;
}

void HostAudioMixer::unregisterSubEngineRing(const std::string &appId) {
    ActivityCallback cb;
    std::vector<std::string> stoppedApps;
    {
        std::lock_guard<std::mutex> lk(mMutex);
        cb = mActivityCb;
        for (auto it = mSubRings.begin(); it != mSubRings.end(); ) {
            if (it->appId == appId) {
                if (it->wasOutputting) {
                    stoppedApps.push_back(it->appId);
                }
                if (it->ring && it->ring != MAP_FAILED) {
                    ::munmap(it->ring, it->mapSize);
                }
                it = mSubRings.erase(it);
            } else {
                ++it;
            }
        }
    }
    if (cb) {
        for (const auto &a : stoppedApps) {
            cb(a, false);
        }
    }
    wakeMixer();
}

void HostAudioMixer::unregisterSubEngineRingFd(int shmFd) {
    if (shmFd < 0) return;
    ActivityCallback cb;
    std::vector<std::string> stoppedApps;
    {
        std::lock_guard<std::mutex> lk(mMutex);
        cb = mActivityCb;
        std::vector<std::string> candidates;
        for (auto it = mSubRings.begin(); it != mSubRings.end(); ) {
            if (it->shmFd == shmFd) {
                if (it->wasOutputting && !it->appId.empty()) {
                    candidates.push_back(it->appId);
                }
                if (it->ring && it->ring != MAP_FAILED) {
                    ::munmap(it->ring, it->mapSize);
                }
                it = mSubRings.erase(it);
            } else {
                ++it;
            }
        }
        for (const auto &appId : candidates) {
            bool stillActive = false;
            for (const auto &s : mInternalStreams) {
                if (s && s->appId == appId && !s->closed && s->wasOutputting) {
                    stillActive = true;
                    break;
                }
            }
            if (!stillActive) {
                for (const auto &sr : mSubRings) {
                    if (sr.appId == appId && sr.wasOutputting) {
                        stillActive = true;
                        break;
                    }
                }
            }
            if (!stillActive) {
                stoppedApps.push_back(appId);
            }
        }
    }
    if (cb) {
        for (const auto &a : stoppedApps) {
            cb(a, false);
        }
    }
    wakeMixer();
}

void HostAudioMixer::setMasterGain(double gain) {
    mMasterGain.store(std::isfinite(gain) ? std::clamp(gain, 0.0, 2.0) : 1.0, std::memory_order_release);
}

double HostAudioMixer::masterGain() const {
    return mMasterGain.load(std::memory_order_acquire);
}

void HostAudioMixer::notifyRouteChanged() {
    mRouteEpoch.fetch_add(1, std::memory_order_acq_rel);
    wakeMixer();
}

bool HostAudioMixer::isAppOutputtingAudio(const std::string &appId) const {
    if (appId.empty()) return false;
    const int64_t now = mixerNowMs();
    std::lock_guard<std::mutex> lk(mMutex);
    for (const auto &s : mInternalStreams) {
        if (s && s->appId == appId && !s->closed && !s->paused &&
            (now - s->lastActiveMs) <= kActivityHoldMs) {
            return true;
        }
    }
    for (const auto &sr : mSubRings) {
        if (sr.appId == appId && sr.ring &&
            (__atomic_load_n(&sr.ring->active, __ATOMIC_ACQUIRE) != 0 ||
             (now - sr.lastActiveMs) <= kActivityHoldMs)) {
            return true;
        }
    }
    return false;
}

std::string HostAudioMixer::activeAudioAppId() const {
    const int64_t now = mixerNowMs();
    std::lock_guard<std::mutex> lk(mMutex);
    for (const auto &s : mInternalStreams) {
        if (s && !s->closed && !s->paused && (now - s->lastActiveMs) <= kActivityHoldMs) {
            return s->appId;
        }
    }
    for (const auto &sr : mSubRings) {
        if (sr.ring && (__atomic_load_n(&sr.ring->active, __ATOMIC_ACQUIRE) != 0 ||
                        (now - sr.lastActiveMs) <= kActivityHoldMs)) {
            return sr.appId;
        }
    }
    return {};
}

void HostAudioMixer::setActivityCallback(ActivityCallback cb) {
    std::lock_guard<std::mutex> lk(mMutex);
    mActivityCb = std::move(cb);
}

void HostAudioMixer::mixerThreadLoop() {
    auto &alsa = AlsaDyn::instance();
    snd_pcm_t *pcm = nullptr;
    uint64_t openedRouteEpoch = 0;
    std::string openedDesiredPcm;
    std::string openedActualPcm;
    bool openedIsBt = false;
    int64_t lastAudioWriteMs = 0;
    int64_t lastRealAudioMs = 0;
    int64_t btRetryAfterMs = 0;

    std::vector<int32_t> mixAccum(kMixChunkFrames * kOfAudioChannels, 0);
    std::vector<int16_t> outBuf(kMixChunkFrames * kOfAudioChannels, 0);

    auto closePcm = [&](bool drain) {
        if (pcm && alsa.available()) {
            if (drain && alsa.snd_pcm_drain) alsa.snd_pcm_drain(pcm);
            else if (alsa.snd_pcm_drop) alsa.snd_pcm_drop(pcm);
            alsa.snd_pcm_close(pcm);
            pcm = nullptr;
            openedDesiredPcm.clear();
            openedActualPcm.clear();
            openedIsBt = false;
        }
    };

    auto ensurePcmOpen = [&]() -> bool {
        const char *subShmFd = std::getenv("OPENFALCON_AUDIO_SHM_FD");
        const bool inAudioSubEngine = (subShmFd && subShmFd[0] && std::atoi(subShmFd) >= 0);
        uint64_t curEpoch = mRouteEpoch.load(std::memory_order_acquire);
        AudioRouteState route = inAudioSubEngine
                                    ? AudioRouteState{}
                                    : DeviceHalHub::instance().currentAudioRoute();
        std::string desired = inAudioSubEngine
                                  ? std::string("default")
                                  : (route.alsaPcm.empty() ? std::string("default") : route.alsaPcm);
        const int64_t now = mixerNowMs();
        if (pcm && openedRouteEpoch == curEpoch && openedDesiredPcm == desired) {
            if (openedActualPcm == desired ||
                (route.kind == AudioOutputKind::BluetoothA2dp && openedIsBt)) {
                return true;
            }
            if (route.kind == AudioOutputKind::BluetoothA2dp && !openedIsBt && now < btRetryAfterMs) {
                return true;
            }
        }
        const bool routeChanged = (openedRouteEpoch != curEpoch);
        closePcm(false);
        if (!alsa.available()) return false;
        if (routeChanged && alsa.snd_config_update_free_global) {
            alsa.snd_config_update_free_global();
        }

        std::vector<std::string> candidates;
        if (inAudioSubEngine) {
            candidates.emplace_back("default");
        } else {
            if (route.kind != AudioOutputKind::BluetoothA2dp || now >= btRetryAfterMs) {
                candidates.push_back(desired);
                if (desired.rfind("bluealsa:", 0) == 0) {
                    if (!route.btMac.empty()) {
                        std::string altBt = "bluealsa:DEV=" + route.btMac + ",PROFILE=a2dp";
                        if (altBt != desired) {
                            candidates.push_back(std::move(altBt));
                        }
                    }
                    candidates.push_back("plug:" + desired);
                }
            }
            candidates.emplace_back("speaker");
            candidates.emplace_back("default");
            candidates.emplace_back("plughw:1,0");
            candidates.emplace_back("plughw:0,0");
        }

        for (const auto &cand : candidates) {
            if (cand.empty()) continue;
            const int64_t openT0 = mixerNowMs();
            snd_pcm_t *h = nullptr;
            int rc = alsa.snd_pcm_open(&h, cand.c_str(), OF_SND_PCM_STREAM_PLAYBACK, 0);
            if (rc < 0 || !h) {
                if (cand.rfind("bluealsa", 0) == 0 || cand.rfind("plug:bluealsa", 0) == 0) {
                    std::fprintf(stderr, "[OpenFalcon/Audio] snd_pcm_open('%s') failed: %s\n",
                                 cand.c_str(), alsa.errStr(rc));
                    btRetryAfterMs = mixerNowMs() + ((rc == -EBUSY) ? 350 : 1500);
                }
                continue;
            }
            const bool isBt = (cand.find("bluealsa") != std::string::npos);
            const unsigned int latCandidatesBt[3] = {120000u, 250000u, 500000u};
            const unsigned int latCandidatesSpk[2] = {48000u, 100000u};
            const unsigned int *latList = isBt ? latCandidatesBt : latCandidatesSpk;
            const size_t latCount = isBt ? 3 : 2;
            unsigned int latencyUs = latList[0];
            rc = -1;
            for (size_t li = 0; li < latCount; ++li) {
                latencyUs = latList[li];
                rc = alsa.snd_pcm_set_params(h,
                                             OF_SND_PCM_FORMAT_S16_LE,
                                             OF_SND_PCM_ACCESS_RW_INTERLEAVED,
                                             kOfAudioChannels,
                                             kOfAudioSampleRate,
                                             1,
                                             latencyUs);
                if (rc >= 0) break;
            }
            if (rc < 0) {
                std::fprintf(stderr, "[OpenFalcon/Audio] snd_pcm_set_params('%s') failed: %s\n",
                             cand.c_str(), alsa.errStr(rc));
                if (isBt) {
                    btRetryAfterMs = mixerNowMs() + 1000;
                }
                alsa.snd_pcm_close(h);
                continue;
            }
            snd_pcm_uframes_t bufFrames = 0, perFrames = 0;
            if (alsa.snd_pcm_get_params) {
                alsa.snd_pcm_get_params(h, &bufFrames, &perFrames);
            }
            if (bufFrames == 0) {
                bufFrames = static_cast<snd_pcm_uframes_t>(
                    (static_cast<uint64_t>(latencyUs) * kOfAudioSampleRate) / 1000000ULL);
            }

            snd_pcm_uframes_t startThresh = std::max<snd_pcm_uframes_t>(
                kMixChunkFrames, perFrames > 0 ? perFrames : kMixChunkFrames);
            if (bufFrames > 0 && startThresh > bufFrames) {
                startThresh = bufFrames;
            }
            bool swParamsOk = false;
            if (alsa.snd_pcm_sw_params_sizeof && alsa.snd_pcm_sw_params_current &&
                alsa.snd_pcm_sw_params_set_start_threshold && alsa.snd_pcm_sw_params) {
                const size_t swSz = alsa.snd_pcm_sw_params_sizeof();
                if (swSz > 0 && swSz <= 4096) {
                    std::vector<uint8_t> swBuf(swSz, 0);
                    auto *sw = reinterpret_cast<snd_pcm_sw_params_t *>(swBuf.data());
                    if (alsa.snd_pcm_sw_params_current(h, sw) == 0 &&
                        alsa.snd_pcm_sw_params_set_start_threshold(h, sw, startThresh) == 0) {
                        if (alsa.snd_pcm_sw_params_set_avail_min) {
                            snd_pcm_uframes_t availMin =
                                (perFrames > 0)
                                    ? std::min<snd_pcm_uframes_t>(perFrames, kMixChunkFrames)
                                    : kMixChunkFrames;
                            alsa.snd_pcm_sw_params_set_avail_min(h, sw, availMin);
                        }
                        if (alsa.snd_pcm_sw_params(h, sw) == 0) {
                            swParamsOk = true;
                        }
                    }
                }
            }
            size_t primeFrames = 0;
            if (!swParamsOk) {
                primeFrames = (bufFrames > 0)
                                  ? std::min<size_t>(static_cast<size_t>(bufFrames), kMixChunkFrames)
                                  : kMixChunkFrames;
            }
            if (primeFrames > 0) {
                std::vector<int16_t> silence(kMixChunkFrames * kOfAudioChannels, 0);
                size_t remPrime = primeFrames;
                while (remPrime > 0 && !mStopRequested.load(std::memory_order_acquire)) {
                    size_t n = std::min(remPrime, kMixChunkFrames);
                    snd_pcm_sframes_t wr = alsa.snd_pcm_writei(h, silence.data(), n);
                    if (wr < 0) {
                        wr = alsa.snd_pcm_recover(h, static_cast<int>(wr), 1);
                        if (wr < 0) break;
                        continue;
                    }
                    remPrime -= static_cast<size_t>(wr);
                }
            }
            pcm = h;
            openedRouteEpoch = curEpoch;
            openedDesiredPcm = desired;
            openedActualPcm = cand;
            openedIsBt = isBt;
            const int64_t openElapsedMs = mixerNowMs() - openT0;
            std::fprintf(stderr,
                         "[OpenFalcon/Audio] Opened output PCM '%s' (route='%s', buf=%lu, per=%lu, start=%lu, %lldms)\n",
                         cand.c_str(), desired.c_str(),
                         static_cast<unsigned long>(bufFrames),
                         static_cast<unsigned long>(perFrames),
                         static_cast<unsigned long>(swParamsOk ? startThresh : bufFrames),
                         static_cast<long long>(openElapsedMs));
            return true;
        }
        return false;
    };

    for (;;) {
        if (mStopRequested.load(std::memory_order_acquire)) break;

        size_t maxFramesMixed = 0;
        std::fill(mixAccum.begin(), mixAccum.end(), 0);
        std::vector<std::pair<std::string, bool>> activityEvents;
        const int64_t now = mixerNowMs();
        bool feedSilenceKeepalive = false;
        bool needPrewarm = false;

        {
            std::unique_lock<std::mutex> lk(mMutex);
            const uint64_t wakeSnap = g_mixerWakeSeq.load(std::memory_order_acquire);

            // Reap closed internal streams
            for (auto it = mInternalStreams.begin(); it != mInternalStreams.end(); ) {
                auto &s = *it;
                bool closedEmpty = false;
                if (!s) {
                    closedEmpty = true;
                } else {
                    std::lock_guard<std::mutex> slk(s->mtx);
                    if (s->closed) {
                        if (s->wasOutputting) {
                            activityEvents.emplace_back(s->appId, false);
                            s->wasOutputting = false;
                        }
                        closedEmpty = true;
                    }
                }
                if (closedEmpty) it = mInternalStreams.erase(it);
                else ++it;
            }

            // Mix internal streams
            for (const auto &s : mInternalStreams) {
                std::lock_guard<std::mutex> slk(s->mtx);
                uint64_t avail = s->writeFrame - s->readFrame;
                if (avail > 0 && !s->paused) {
                    size_t take = std::min<size_t>(avail, kMixChunkFrames);
                    int32_t gQ15 = static_cast<int32_t>(std::llround(s->gain * 32768.0));
                    for (size_t i = 0; i < take; ++i) {
                        uint64_t idx = (s->readFrame + i) % kOfAudioRingFrames;
                        mixAccum[i * 2] += (static_cast<int32_t>(s->ring[idx * 2]) * gQ15) >> 15;
                        mixAccum[i * 2 + 1] += (static_cast<int32_t>(s->ring[idx * 2 + 1]) * gQ15) >> 15;
                    }
                    s->readFrame += take;
                    s->spaceCv.notify_all();
                    s->lastActiveMs = now;
                    maxFramesMixed = std::max(maxFramesMixed, take);
                    if (!s->wasOutputting) {
                        s->wasOutputting = true;
                        activityEvents.emplace_back(s->appId, true);
                    }
                } else if (!s->paused && s->wasOutputting && (now - s->lastActiveMs) > kActivityHoldMs) {
                    s->wasOutputting = false;
                    activityEvents.emplace_back(s->appId, false);
                }
            }

            // Mix SubEngine shared-memory rings (Flutter/compat32)
            for (auto &sr : mSubRings) {
                if (!sr.ring) continue;
                uint64_t w = __atomic_load_n(&sr.ring->writeFrame, __ATOMIC_ACQUIRE);
                uint64_t r = __atomic_load_n(&sr.ring->readFrame, __ATOMIC_RELAXED);
                bool paused = (__atomic_load_n(&sr.ring->paused, __ATOMIC_ACQUIRE) != 0);
                bool activeFlag = (__atomic_load_n(&sr.ring->active, __ATOMIC_ACQUIRE) != 0);
                uint64_t avail = (w > r) ? (w - r) : 0;
                if (avail > kOfAudioRingFrames) {
                    r = w - kOfAudioRingFrames;
                    avail = kOfAudioRingFrames;
                }
                if (avail > 0 && !activeFlag && !sr.wasOutputting &&
                    avail < (kMixChunkFrames * 2)) {
                    continue;
                }
                if (avail > 0) {
                    size_t take = std::min<size_t>(avail, kMixChunkFrames);
                    if (!paused) {
                        for (size_t i = 0; i < take; ++i) {
                            uint64_t idx = (r + i) % kOfAudioRingFrames;
                            mixAccum[i * 2] += static_cast<int32_t>(sr.ring->pcm[idx * 2]);
                            mixAccum[i * 2 + 1] += static_cast<int32_t>(sr.ring->pcm[idx * 2 + 1]);
                        }
                        maxFramesMixed = std::max(maxFramesMixed, take);
                        sr.lastActiveMs = now;
                        if (!sr.wasOutputting) {
                            sr.wasOutputting = true;
                            activityEvents.emplace_back(sr.appId, true);
                        }
                    }
                    __atomic_store_n(&sr.ring->readFrame, r + take, __ATOMIC_RELEASE);
                } else {
                    if (!paused && !activeFlag && sr.wasOutputting && (now - sr.lastActiveMs) > kActivityHoldMs) {
                        sr.wasOutputting = false;
                        activityEvents.emplace_back(sr.appId, false);
                    }
                }
            }

            if (maxFramesMixed > 0) {
                g_prewarmRequested.store(false, std::memory_order_release);
                lastRealAudioMs = now;
            } else {
                const int64_t idleLimit = openedIsBt ? kBtIdleCloseMs : kSpeakerIdleCloseMs;
                if (pcm != nullptr) {
                    if (lastRealAudioMs == 0 || (now - lastRealAudioMs) >= idleLimit) {
                        closePcm(false);
                    } else {
                        feedSilenceKeepalive = true;
                    }
                } else if (g_prewarmRequested.exchange(false, std::memory_order_acq_rel)) {
                    needPrewarm = true;
                    lastRealAudioMs = now;
                }
                if (!feedSilenceKeepalive && !needPrewarm) {
                    bool hasSub = !mSubRings.empty();
                    bool hasOpenInternal = !mInternalStreams.empty();
                    auto wakePred = [&]() {
                        return mStopRequested.load(std::memory_order_acquire) ||
                               g_mixerWakeSeq.load(std::memory_order_acquire) != wakeSnap;
                    };
                    if (!hasSub && !hasOpenInternal) {
                        g_mixerCv.wait(lk, wakePred);
                    } else if (hasSub) {
                        g_mixerCv.wait_for(lk, std::chrono::milliseconds(10), wakePred);
                    } else {
                        g_mixerCv.wait_for(lk, std::chrono::milliseconds(40), wakePred);
                    }
                }
            }
        }

        if (!activityEvents.empty()) {
            ActivityCallback cb;
            {
                std::lock_guard<std::mutex> lk(mMutex);
                cb = mActivityCb;
            }
            if (cb) {
                for (const auto &ev : activityEvents) {
                    cb(ev.first, ev.second);
                }
            }
        }

        if (maxFramesMixed == 0) {
            if (needPrewarm && pcm == nullptr) {
                ensurePcmOpen();
            }
            if (feedSilenceKeepalive && pcm != nullptr) {
                if (mRouteEpoch.load(std::memory_order_acquire) != openedRouteEpoch) {
                    continue;
                }
                std::fill(outBuf.begin(), outBuf.begin() + kMixChunkFrames * kOfAudioChannels, 0);
                const int16_t *ptr = outBuf.data();
                size_t rem = kMixChunkFrames;
                while (rem > 0 && !mStopRequested.load(std::memory_order_acquire)) {
                    if (mRouteEpoch.load(std::memory_order_acquire) != openedRouteEpoch) {
                        break;
                    }
                    snd_pcm_sframes_t wr = alsa.snd_pcm_writei(pcm, ptr, rem);
                    if (wr < 0) {
                        wr = alsa.snd_pcm_recover(pcm, static_cast<int>(wr), 1);
                        if (wr < 0) {
                            closePcm(false);
                            break;
                        }
                        continue;
                    }
                    ptr += static_cast<size_t>(wr) * kOfAudioChannels;
                    rem -= static_cast<size_t>(wr);
                }
                lastAudioWriteMs = mixerNowMs();
            }
            continue;
        }

        double master = mMasterGain.load(std::memory_order_acquire);
        int32_t mQ15 = static_cast<int32_t>(std::llround(master * 32768.0));
        size_t totalSamples = maxFramesMixed * kOfAudioChannels;
        for (size_t i = 0; i < totalSamples; ++i) {
            int32_t v = (mixAccum[i] * mQ15) >> 15;
            outBuf[i] = static_cast<int16_t>(std::clamp(v, -32768, 32767));
        }

        if (ensurePcmOpen()) {
            const int16_t *ptr = outBuf.data();
            size_t rem = maxFramesMixed;
            while (rem > 0 && !mStopRequested.load(std::memory_order_acquire)) {
                if (mRouteEpoch.load(std::memory_order_acquire) != openedRouteEpoch) {
                    break; // Route changed mid-chunk -> switch immediately
                }
                snd_pcm_sframes_t wr = alsa.snd_pcm_writei(pcm, ptr, rem);
                if (wr < 0) {
                    wr = alsa.snd_pcm_recover(pcm, static_cast<int>(wr), 1);
                    if (wr < 0) {
                        closePcm(false);
                        break;
                    }
                    continue;
                }
                ptr += static_cast<size_t>(wr) * kOfAudioChannels;
                rem -= static_cast<size_t>(wr);
            }
            lastAudioWriteMs = mixerNowMs();
        } else {
            // Pace at real-time 48kHz so Sidecar/AudioPlayerEngine timing stays steady even on headless hosts
            int64_t sleepUs = static_cast<int64_t>((maxFramesMixed * 1000000ULL) / kOfAudioSampleRate);
            if (sleepUs > 0) ::usleep(static_cast<useconds_t>(sleepUs));
            lastAudioWriteMs = mixerNowMs();
        }
    }

    closePcm(false);
}

std::string resolveOfShmAlsaPluginSo(const std::string &modDir,
                                     const std::string &exeDir,
                                     const std::string &fallbackAlsaDir) {
    std::vector<std::string> dirs;
    auto pushDir = [&](const std::string &d) {
        if (!d.empty()) dirs.push_back(d);
    };
    if (!modDir.empty()) {
        pushDir(modDir + "/alsa-lib");
    }
    Dl_info dli{};
    if (::dladdr(reinterpret_cast<const void *>(&resolveOfShmAlsaPluginSo), &dli) != 0 && dli.dli_fname) {
        std::string p(dli.dli_fname);
        size_t sl = p.rfind('/');
        if (sl != std::string::npos) {
            pushDir(p.substr(0, sl) + "/alsa-lib");
        }
    }
    if (!exeDir.empty()) {
        pushDir(exeDir + "/../lib/alsa-lib");
        pushDir(exeDir + "/alsa-lib");
    } else {
        char exeBuf[512] = {};
        ssize_t len = ::readlink("/proc/self/exe", exeBuf, sizeof(exeBuf) - 1);
        if (len > 0) {
            exeBuf[len] = '\0';
            std::string p(exeBuf);
            size_t sl = p.rfind('/');
            if (sl != std::string::npos) {
                std::string binDir = p.substr(0, sl);
                pushDir(binDir + "/../lib/alsa-lib");
                pushDir(binDir + "/alsa-lib");
            }
        }
    }
    pushDir("/userdisk/openfalcon/current/lib/alsa-lib");
    pushDir("/userdata/openfalcon/current/lib/alsa-lib");
    pushDir(fallbackAlsaDir);
    pushDir("/userdisk/openfalcon/addons/media-mpv-v1/lib/alsa-lib");

    for (const auto &d : dirs) {
        std::string cand = d + "/libasound_module_pcm_ofshm.so";
        if (::access(cand.c_str(), R_OK) == 0) {
            return cand;
        }
    }
    return {};
}

bool buildMergedAlsaPluginDir(const std::string &dstDir,
                              const std::string &baseAlsaDir,
                              const std::string &ofshmSoPath) {
    if (dstDir.empty() || ofshmSoPath.empty()) return false;
    (void)::mkdir(dstDir.c_str(), 0755);
    if (!baseAlsaDir.empty()) {
        if (DIR *ad = ::opendir(baseAlsaDir.c_str())) {
            struct dirent *ent = nullptr;
            while ((ent = ::readdir(ad)) != nullptr) {
                const char *nm = ent->d_name;
                if (!nm || nm[0] == '.') continue;
                size_t nlen = std::strlen(nm);
                if (nlen < 3 || std::strcmp(nm + nlen - 3, ".so") != 0) continue;
                std::string src = baseAlsaDir + "/" + nm;
                std::string dst = dstDir + "/" + nm;
                (void)::unlink(dst.c_str());
                (void)::symlink(src.c_str(), dst.c_str());
            }
            ::closedir(ad);
        }
    }
    std::string ofshmDst = dstDir + "/libasound_module_pcm_ofshm.so";
    (void)::unlink(ofshmDst.c_str());
    return ::symlink(ofshmSoPath.c_str(), ofshmDst.c_str()) == 0;
}

bool writeOfShmAlsaConf(const char *dstPath) {
    if (!dstPath || !dstPath[0]) return false;
    std::string tmpPath = std::string(dstPath) + ".tmp";
    FILE *fp = ::fopen(tmpPath.c_str(), "w");
    if (!fp) return false;
    std::fprintf(fp,
                 "defaults.namehint.showall on\n"
                 "defaults.namehint.basic on\n"
                 "defaults.pcm.minperiodtime 2500\n"
                 "defaults.pcm.rate_converter \"speexrate_medium\"\n"
                 "pcm.ofshm_raw {\n"
                 "    type ofshm\n"
                 "}\n"
                 "pcm.!default {\n"
                 "    type plug\n"
                 "    slave.pcm \"ofshm_raw\"\n"
                 "    hint {\n"
                 "        show on\n"
                 "        description \"OpenFalcon Shared Audio Output\"\n"
                 "    }\n"
                 "}\n"
                 "pcm.!sysdefault {\n"
                 "    type plug\n"
                 "    slave.pcm \"ofshm_raw\"\n"
                 "}\n"
                 "pcm.!speaker {\n"
                 "    type plug\n"
                 "    slave.pcm \"ofshm_raw\"\n"
                 "}\n"
                 "ctl.!default {\n"
                 "    type hw\n"
                 "    card 0\n"
                 "}\n");
    ::fclose(fp);
    return ::rename(tmpPath.c_str(), dstPath) == 0;
}

} // namespace openfalcon
