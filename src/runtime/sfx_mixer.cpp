// SPDX-License-Identifier: MIT
#include "openfalcon/sfx_mixer.h"
#include "openfalcon/host_audio_mixer.h"
#include "openfalcon/platform_config.h"

#define MA_NO_DEVICE_IO
#define MA_NO_THREADING
#define MA_NO_ENGINE
#define MA_NO_NODE_GRAPH
#define MA_NO_RESOURCE_MANAGER
#define MA_NO_GENERATION
#include "miniaudio.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <list>
#include <map>
#include <memory>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <vector>

namespace openfalcon {

namespace {

constexpr uint32_t kSfxSampleRate = 48000u;
constexpr uint32_t kSfxChannels = 2u;
constexpr size_t kMaxVoices = 16u;
constexpr size_t kChunkFrames = 480u; // 10ms @ 48kHz

struct SfxBuffer {
    int id = 0;
    std::string appId;
    std::string path;
    std::vector<int16_t> pcm; // interleaved stereo @ 48kHz
    size_t frameCount = 0;
    size_t byteSize = 0;
    uint64_t lastUseSeq = 0;
};

struct SfxVoice {
    bool active = false;
    int voiceId = 0;
    std::string appId;
    std::shared_ptr<SfxBuffer> buffer;
    double posFrames = 0.0;
    double rate = 1.0;
    float gainL = 1.0f;
    float gainR = 1.0f;
    bool loop = false;

    // Procedural tone mode when buffer == nullptr
    bool isTone = false;
    uint8_t waveKind = 0; // 0=square, 1=triangle, 2=saw, 3=sine, 4=noise
    double freqStart = 440.0;
    double freqEnd = 440.0;
    size_t toneTotalFrames = 0;
    size_t toneElapsedFrames = 0;
    double tonePhase = 0.0;
    uint32_t lfsr = 0xACE1u;
};

struct MixerState {
    std::mutex mtx;
    std::condition_variable cv;
    bool running = false;
    bool stopRequested = false;
    std::thread worker;

    int nextSfxId = 1;
    int nextVoiceId = 1;
    uint64_t useSeq = 1;

    std::unordered_map<int, std::shared_ptr<SfxBuffer>> buffers;
    std::unordered_map<std::string, std::shared_ptr<HostAudioMixer::InternalStream>> appStreams;
    SfxVoice voices[kMaxVoices]{};

    size_t appCacheBytes(const std::string &appId) const {
        size_t total = 0;
        for (const auto &kv : buffers) {
            if (kv.second && kv.second->appId == appId) {
                total += kv.second->byteSize;
            }
        }
        return total;
    }

    size_t appBudgetBytes() const {
        return (runtimeDeviceTier(activeDeviceProfile()) == "lite")
                   ? (1536u * 1024u)
                   : (8u * 1024u * 1024u);
    }

    void evictAppIfNeeded(const std::string &appId, size_t incomingBytes) {
        const size_t budget = appBudgetBytes();
        while (appCacheBytes(appId) + incomingBytes > budget) {
            int victimId = -1;
            uint64_t oldestSeq = UINT64_MAX;
            for (const auto &kv : buffers) {
                if (kv.second && kv.second->appId == appId && kv.second->lastUseSeq < oldestSeq) {
                    oldestSeq = kv.second->lastUseSeq;
                    victimId = kv.first;
                }
            }
            if (victimId < 0) break;
            for (auto &v : voices) {
                if (v.active && v.buffer && v.buffer->id == victimId) {
                    v = SfxVoice{};
                }
            }
            buffers.erase(victimId);
        }
    }

    bool hasActiveVoicesLocked() const {
        for (const auto &v : voices) {
            if (v.active) return true;
        }
        return false;
    }

    void ensureThreadLocked();
};

MixerState &mixerState() {
    static MixerState *s = new MixerState();
    return *s;
}

uint8_t parseWaveKind(const std::string &waveType) {
    if (waveType == "triangle") return 1;
    if (waveType == "sawtooth" || waveType == "saw") return 2;
    if (waveType == "sine") return 3;
    if (waveType == "noise") return 4;
    return 0; // square
}

void renderVoiceSamples(SfxVoice &v, int32_t *accumStereo, size_t frames) {
    if (!v.active) return;
    if (v.isTone) {
        if (v.toneTotalFrames == 0) {
            v.active = false;
            return;
        }
        constexpr double kTwoPi = 6.28318530717958647692;
        for (size_t i = 0; i < frames; ++i) {
            if (v.toneElapsedFrames >= v.toneTotalFrames) {
                v.active = false;
                break;
            }
            double t = static_cast<double>(v.toneElapsedFrames) / static_cast<double>(v.toneTotalFrames);
            double freq = v.freqStart + (v.freqEnd - v.freqStart) * t;
            freq = std::clamp(freq, 20.0, 20000.0);
            v.tonePhase += freq / static_cast<double>(kSfxSampleRate);
            if (v.tonePhase >= 1.0) v.tonePhase -= std::floor(v.tonePhase);

            double env = 1.0;
            size_t attackFrames = std::min<size_t>(v.toneTotalFrames / 8, 96u);
            size_t releaseFrames = std::min<size_t>(v.toneTotalFrames / 3, 480u);
            if (attackFrames > 0 && v.toneElapsedFrames < attackFrames) {
                env = static_cast<double>(v.toneElapsedFrames) / static_cast<double>(attackFrames);
            } else if (releaseFrames > 0 && v.toneElapsedFrames > v.toneTotalFrames - releaseFrames) {
                env = static_cast<double>(v.toneTotalFrames - v.toneElapsedFrames) / static_cast<double>(releaseFrames);
            }

            double sample = 0.0;
            switch (v.waveKind) {
                case 1: // triangle
                    sample = 1.0 - 4.0 * std::fabs(v.tonePhase - 0.5);
                    break;
                case 2: // sawtooth
                    sample = 2.0 * v.tonePhase - 1.0;
                    break;
                case 3: // sine
                    sample = std::sin(v.tonePhase * kTwoPi);
                    break;
                case 4: { // noise
                    uint32_t bit = ((v.lfsr >> 0) ^ (v.lfsr >> 2) ^ (v.lfsr >> 3) ^ (v.lfsr >> 5)) & 1u;
                    v.lfsr = (v.lfsr >> 1) | (bit << 15);
                    sample = ((v.lfsr & 0xFFu) / 127.5) - 1.0;
                    break;
                }
                default: // square
                    sample = (v.tonePhase < 0.5) ? 1.0 : -1.0;
                    break;
            }
            const float val = static_cast<float>(sample * env * 32767.0);
            accumStereo[i * 2]     += static_cast<int32_t>(val * v.gainL);
            accumStereo[i * 2 + 1] += static_cast<int32_t>(val * v.gainR);
            ++v.toneElapsedFrames;
        }
        return;
    }

    if (!v.buffer || v.buffer->frameCount == 0) {
        v.active = false;
        return;
    }
    const auto &pcm = v.buffer->pcm;
    const size_t nFrames = v.buffer->frameCount;
    for (size_t i = 0; i < frames; ++i) {
        if (v.posFrames >= static_cast<double>(nFrames)) {
            if (v.loop) {
                v.posFrames = std::fmod(v.posFrames, static_cast<double>(nFrames));
            } else {
                v.active = false;
                break;
            }
        }
        size_t idx0 = static_cast<size_t>(v.posFrames);
        size_t idx1 = (idx0 + 1 < nFrames) ? (idx0 + 1) : (v.loop ? 0 : idx0);
        double frac = v.posFrames - static_cast<double>(idx0);
        double l0 = static_cast<double>(pcm[idx0 * 2]);
        double r0 = static_cast<double>(pcm[idx0 * 2 + 1]);
        double l1 = static_cast<double>(pcm[idx1 * 2]);
        double r1 = static_cast<double>(pcm[idx1 * 2 + 1]);
        float sl = static_cast<float>(l0 + (l1 - l0) * frac);
        float sr = static_cast<float>(r0 + (r1 - r0) * frac);
        accumStereo[i * 2]     += static_cast<int32_t>(sl * v.gainL);
        accumStereo[i * 2 + 1] += static_cast<int32_t>(sr * v.gainR);
        v.posFrames += v.rate;
    }
}

void mixerLoop() {
    pthread_setname_np(pthread_self(), "of_sfx_mix");
    auto &st = mixerState();
    std::vector<int32_t> accum(kChunkFrames * kSfxChannels, 0);
    std::vector<int16_t> out(kChunkFrames * kSfxChannels, 0);

    for (;;) {
        std::map<std::string, std::pair<std::shared_ptr<HostAudioMixer::InternalStream>, std::vector<int16_t>>> appMix;
        {
            std::unique_lock<std::mutex> lk(st.mtx);
            st.cv.wait(lk, [&]() {
                return st.stopRequested || st.hasActiveVoicesLocked();
            });
            if (st.stopRequested) break;

            // Mix active voices grouped by appId
            std::vector<std::string> activeApps;
            for (const auto &v : st.voices) {
                if (v.active && !v.appId.empty()) {
                    if (std::find(activeApps.begin(), activeApps.end(), v.appId) == activeApps.end()) {
                        activeApps.push_back(v.appId);
                    }
                }
            }

            for (const auto &appId : activeApps) {
                std::fill(accum.begin(), accum.end(), 0);
                for (auto &v : st.voices) {
                    if (v.active && v.appId == appId) {
                        renderVoiceSamples(v, accum.data(), kChunkFrames);
                    }
                }
                for (size_t i = 0; i < out.size(); ++i) {
                    out[i] = static_cast<int16_t>(std::clamp<int32_t>(accum[i], -32768, 32767));
                }
                auto &streamPtr = st.appStreams[appId];
                if (!streamPtr) {
                    streamPtr = HostAudioMixer::instance().createInternalStream(appId);
                }
                if (streamPtr) {
                    appMix[appId] = {streamPtr, out};
                }
            }
        }

        if (appMix.empty()) {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
            continue;
        }
        for (auto &kv : appMix) {
            if (kv.second.first) {
                kv.second.first->writePcm(kv.second.second.data(), kChunkFrames);
            }
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(8));
    }
}

void MixerState::ensureThreadLocked() {
    if (running) return;
    stopRequested = false;
    running = true;
    worker = std::thread(mixerLoop);
}

int allocVoiceSlotLocked(MixerState &st, const SfxVoice &nv) {
    for (auto &v : st.voices) {
        if (!v.active) {
            v = nv;
            v.active = true;
            return v.voiceId;
        }
    }
    // Steal oldest non-looping voice, else slot 0
    size_t victim = 0;
    int lowestId = INT32_MAX;
    for (size_t i = 0; i < kMaxVoices; ++i) {
        if (!st.voices[i].loop && st.voices[i].voiceId < lowestId) {
            lowestId = st.voices[i].voiceId;
            victim = i;
        }
    }
    st.voices[victim] = nv;
    st.voices[victim].active = true;
    return st.voices[victim].voiceId;
}

} // namespace

SfxMixer &SfxMixer::instance() {
    static SfxMixer s;
    return s;
}

SfxMixer::SfxMixer() = default;
SfxMixer::~SfxMixer() { shutdown(); }

int SfxMixer::load(const std::string &appId, const std::string &filePath) {
    if (appId.empty() || filePath.empty()) return -1;

    ma_decoder dec{};
    ma_decoder_config cfg = ma_decoder_config_init(ma_format_s16, kSfxChannels, kSfxSampleRate);
    if (ma_decoder_init_file(filePath.c_str(), &cfg, &dec) != MA_SUCCESS) {
        return -1;
    }

    std::vector<int16_t> pcm;
    int16_t tmp[4096 * kSfxChannels];
    constexpr size_t kMaxSfxFrames = kSfxSampleRate * 12u; // cap single SFX sample at 12s
    size_t totalFrames = 0;
    for (;;) {
        ma_uint64 readFrames = 0;
        ma_result r = ma_decoder_read_pcm_frames(&dec, tmp, 4096, &readFrames);
        if (readFrames > 0) {
            size_t take = std::min<size_t>(static_cast<size_t>(readFrames), kMaxSfxFrames - totalFrames);
            pcm.insert(pcm.end(), tmp, tmp + take * kSfxChannels);
            totalFrames += take;
        }
        if (r != MA_SUCCESS || readFrames == 0 || totalFrames >= kMaxSfxFrames) break;
    }
    ma_decoder_uninit(&dec);
    if (totalFrames == 0) return -1;

    auto buf = std::make_shared<SfxBuffer>();
    buf->appId = appId;
    buf->path = filePath;
    buf->pcm = std::move(pcm);
    buf->frameCount = totalFrames;
    buf->byteSize = buf->pcm.size() * sizeof(int16_t);

    auto &st = mixerState();
    std::lock_guard<std::mutex> lk(st.mtx);
    // Reuse existing cached sample for identical appId + path
    for (const auto &kv : st.buffers) {
        if (kv.second && kv.second->appId == appId && kv.second->path == filePath) {
            kv.second->lastUseSeq = st.useSeq++;
            return kv.first;
        }
    }
    st.evictAppIfNeeded(appId, buf->byteSize);
    buf->id = st.nextSfxId++;
    buf->lastUseSeq = st.useSeq++;
    st.buffers[buf->id] = buf;
    return buf->id;
}

bool SfxMixer::unload(const std::string &appId, int sfxId) {
    auto &st = mixerState();
    std::lock_guard<std::mutex> lk(st.mtx);
    auto it = st.buffers.find(sfxId);
    if (it == st.buffers.end() || !it->second || it->second->appId != appId) return false;
    for (auto &v : st.voices) {
        if (v.active && v.buffer && v.buffer->id == sfxId) {
            v = SfxVoice{};
        }
    }
    st.buffers.erase(it);
    return true;
}

void SfxMixer::unloadAllForApp(const std::string &appId) {
    if (appId.empty()) return;
    auto &st = mixerState();
    std::shared_ptr<HostAudioMixer::InternalStream> oldStream;
    {
        std::lock_guard<std::mutex> lk(st.mtx);
        for (auto &v : st.voices) {
            if (v.active && v.appId == appId) {
                v = SfxVoice{};
            }
        }
        for (auto it = st.buffers.begin(); it != st.buffers.end();) {
            if (it->second && it->second->appId == appId) {
                it = st.buffers.erase(it);
            } else {
                ++it;
            }
        }
        auto sit = st.appStreams.find(appId);
        if (sit != st.appStreams.end()) {
            oldStream = std::move(sit->second);
            st.appStreams.erase(sit);
        }
    }
    if (oldStream) {
        oldStream->close();
    }
}

int SfxMixer::play(const std::string &appId, int sfxId, double volume, double rate, double pan, bool loop) {
    if (appId.empty() || sfxId <= 0) return -1;
    auto &st = mixerState();
    std::lock_guard<std::mutex> lk(st.mtx);
    auto it = st.buffers.find(sfxId);
    if (it == st.buffers.end() || !it->second || it->second->appId != appId) return -1;
    it->second->lastUseSeq = st.useSeq++;

    SfxVoice nv;
    nv.voiceId = st.nextVoiceId++;
    nv.appId = appId;
    nv.buffer = it->second;
    nv.posFrames = 0.0;
    nv.rate = std::clamp(rate, 0.25, 4.0);
    float vol = static_cast<float>(std::clamp(volume, 0.0, 2.0));
    float p = static_cast<float>(std::clamp(pan, -1.0, 1.0));
    nv.gainL = vol * std::min(1.0f, 1.0f - p);
    nv.gainR = vol * std::min(1.0f, 1.0f + p);
    nv.loop = loop;

    int vid = allocVoiceSlotLocked(st, nv);
    st.ensureThreadLocked();
    st.cv.notify_all();
    return vid;
}

bool SfxMixer::stop(const std::string &appId, int voiceId) {
    if (appId.empty()) return false;
    auto &st = mixerState();
    std::lock_guard<std::mutex> lk(st.mtx);
    bool stopped = false;
    for (auto &v : st.voices) {
        if (!v.active || v.appId != appId) continue;
        if (voiceId <= 0 || v.voiceId == voiceId) {
            v = SfxVoice{};
            stopped = true;
        }
    }
    return stopped;
}

int SfxMixer::playTone(const std::string &appId, double freqHz, int durationMs,
                       const std::string &waveType, double volume, double slideToHz) {
    if (appId.empty()) return -1;
    int dur = std::clamp(durationMs, 10, 4000);
    double f0 = std::clamp(freqHz, 30.0, 16000.0);
    double f1 = (slideToHz > 1.0) ? std::clamp(slideToHz, 30.0, 16000.0) : f0;
    float vol = static_cast<float>(std::clamp(volume, 0.0, 1.5));

    auto &st = mixerState();
    std::lock_guard<std::mutex> lk(st.mtx);
    SfxVoice nv;
    nv.voiceId = st.nextVoiceId++;
    nv.appId = appId;
    nv.isTone = true;
    nv.waveKind = parseWaveKind(waveType);
    nv.freqStart = f0;
    nv.freqEnd = f1;
    nv.toneTotalFrames = (static_cast<size_t>(dur) * kSfxSampleRate) / 1000u;
    nv.gainL = vol;
    nv.gainR = vol;

    int vid = allocVoiceSlotLocked(st, nv);
    st.ensureThreadLocked();
    st.cv.notify_all();
    return vid;
}

void SfxMixer::shutdown() {
    auto &st = mixerState();
    std::thread th;
    std::vector<std::shared_ptr<HostAudioMixer::InternalStream>> streams;
    {
        std::lock_guard<std::mutex> lk(st.mtx);
        for (auto &v : st.voices) v = SfxVoice{};
        st.buffers.clear();
        for (auto &kv : st.appStreams) {
            if (kv.second) streams.push_back(std::move(kv.second));
        }
        st.appStreams.clear();
        if (st.running) {
            st.stopRequested = true;
            st.running = false;
            th = std::move(st.worker);
        }
        st.cv.notify_all();
    }
    if (th.joinable()) th.join();
    for (auto &s : streams) s->close();
}

} // namespace openfalcon
