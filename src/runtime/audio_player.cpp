// SPDX-License-Identifier: MIT
#include "openfalcon/audio_player.h"

#if defined(OF_HAVE_ASOUND)
#include <alsa/asoundlib.h>
#endif
#include <algorithm>
#include <atomic>
#include <cmath>
#include <condition_variable>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>
#include <vector>

namespace openfalcon {

namespace {

constexpr unsigned int kSampleRate = 48000;
constexpr unsigned int kChannels = 2;
constexpr size_t kBytesPerFrame = kChannels * sizeof(int16_t);
constexpr size_t kChunkFrames = 1024; // ~21.3 ms per write chunk
constexpr size_t kChunkBytes = kChunkFrames * kBytesPerFrame;

bool isRemoteUrl(const std::string &s) {
    return s.rfind("http://", 0) == 0 ||
           s.rfind("https://", 0) == 0 ||
           s.rfind("rtsp://", 0) == 0 ||
           s.rfind("rtmp://", 0) == 0;
}

std::string buildAtempoFilter(double rate) {
    double r = std::clamp(rate, 0.25, 4.0);
    if (std::fabs(r - 1.0) < 0.01) {
        return {};
    }
    std::string chain;
    while (r > 2.001) {
        if (!chain.empty()) chain += ",";
        chain += "atempo=2.0";
        r *= 0.5;
    }
    while (r < 0.499) {
        if (!chain.empty()) chain += ",";
        chain += "atempo=0.5";
        r *= 2.0;
    }
    char buf[48];
    snprintf(buf, sizeof(buf), "atempo=%.4f", std::clamp(r, 0.5, 2.0));
    if (!chain.empty()) chain += ",";
    chain += buf;
    return chain;
}

void closeExtraFdsFrom(int minFd) {
#ifdef SYS_close_range
    if (syscall(SYS_close_range, static_cast<unsigned int>(minFd), ~0U, 0U) == 0) {
        return;
    }
#endif
    DIR *d = opendir("/proc/self/fd");
    if (d) {
        int dirFd = dirfd(d);
        std::vector<int> toClose;
        struct dirent *ent;
        while ((ent = readdir(d)) != nullptr) {
            int fd = std::atoi(ent->d_name);
            if (fd >= minFd && fd != dirFd) {
                toClose.push_back(fd);
            }
        }
        closedir(d);
        for (int fd : toClose) {
            close(fd);
        }
        return;
    }
    for (int fd = minFd; fd < 1024; ++fd) {
        close(fd);
    }
}

pid_t spawnFfmpegDecoder(const std::string &source, int64_t startMs, double rate, int &outReadFd) {
    int pipeFds[2] = {-1, -1};
    if (pipe2(pipeFds, O_CLOEXEC) != 0) {
        return -1;
    }

    std::string ssStr;
    if (startMs > 0) {
        char buf[32];
        snprintf(buf, sizeof(buf), "%.3f", static_cast<double>(startMs) / 1000.0);
        ssStr = buf;
    }
    std::string atempo = buildAtempoFilter(rate);
    bool remote = isRemoteUrl(source);

    pid_t pid = fork();
    if (pid < 0) {
        close(pipeFds[0]);
        close(pipeFds[1]);
        return -1;
    }

    if (pid == 0) {
        signal(SIGINT, SIG_DFL);
        signal(SIGTERM, SIG_DFL);
        signal(SIGPIPE, SIG_DFL);

        int devNull = open("/dev/null", O_RDWR);
        if (devNull >= 0) {
            dup2(devNull, STDIN_FILENO);
            dup2(devNull, STDERR_FILENO);
            if (devNull > 2) close(devNull);
        }
        dup2(pipeFds[1], STDOUT_FILENO);
        close(pipeFds[0]);
        close(pipeFds[1]);
        closeExtraFdsFrom(3);

        std::vector<const char *> argv;
        argv.push_back("ffmpeg");
        argv.push_back("-nostdin");
        argv.push_back("-hide_banner");
        argv.push_back("-loglevel");
        argv.push_back("error");
        if (remote) {
            argv.push_back("-reconnect");
            argv.push_back("1");
            argv.push_back("-reconnect_streamed");
            argv.push_back("1");
            argv.push_back("-reconnect_delay_max");
            argv.push_back("2");
            argv.push_back("-rw_timeout");
            argv.push_back("10000000");
            argv.push_back("-user_agent");
            argv.push_back("Mozilla/5.0 (Linux; aarch64) OpenFalcon/1.0");
        }
        if (!ssStr.empty()) {
            argv.push_back("-ss");
            argv.push_back(ssStr.c_str());
        }
        argv.push_back("-i");
        argv.push_back(source.c_str());
        argv.push_back("-vn");
        argv.push_back("-sn");
        argv.push_back("-dn");
        if (!atempo.empty()) {
            argv.push_back("-af");
            argv.push_back(atempo.c_str());
        }
        argv.push_back("-ac");
        argv.push_back("2");
        argv.push_back("-ar");
        argv.push_back("48000");
        argv.push_back("-f");
        argv.push_back("s16le");
        argv.push_back("-acodec");
        argv.push_back("pcm_s16le");
        argv.push_back("pipe:1");
        argv.push_back(nullptr);

        execvp("ffmpeg", const_cast<char *const *>(argv.data()));
        _exit(127);
    }

    close(pipeFds[1]);
    outReadFd = pipeFds[0];
    return pid;
}

void scalePcmVolume(int16_t *samples, size_t sampleCount, double gain) {
    if (std::fabs(gain - 1.0) < 0.005) return;
    if (gain <= 0.0005) {
        std::memset(samples, 0, sampleCount * sizeof(int16_t));
        return;
    }
    int32_t scaleQ15 = static_cast<int32_t>(std::round(std::clamp(gain, 0.0, 2.0) * 32768.0));
    for (size_t i = 0; i < sampleCount; ++i) {
        int32_t v = (static_cast<int32_t>(samples[i]) * scaleQ15) >> 15;
        samples[i] = static_cast<int16_t>(std::clamp(v, -32768, 32767));
    }
}

} // namespace

struct AudioPlayerEngine::ActiveStream {
    std::string uuid;
    std::string appId;
    std::string source;
    int64_t startMs = 0;
    std::atomic<int64_t> currentPosMs{0};
    double rate = 1.0;
    std::atomic<double> streamGain{1.0};
    bool loop = false;
    AudioEventCallback onEvent;

    std::atomic<bool> stopRequested{false};
    std::atomic<bool> paused{false};
    std::atomic<bool> finished{false};

    std::mutex stateMutex;
    std::condition_variable stateCv;
    pid_t decoderPid = -1;
    int pipeFd = -1;
    std::thread worker;

    void requestAbort() {
        stopRequested.store(true, std::memory_order_release);
        paused.store(false, std::memory_order_release);
        {
            std::lock_guard<std::mutex> lk(stateMutex);
            if (decoderPid > 0) {
                kill(decoderPid, SIGKILL);
            }
            if (pipeFd >= 0) {
                // Shutdown/close read end on worker exit; killing child closes write end immediately,
                // which unblocks any read() in < 1 ms without fd-reuse races!
            }
        }
        stateCv.notify_all();
    }
};

AudioPlayerEngine &AudioPlayerEngine::instance() {
    static AudioPlayerEngine sEngine;
    return sEngine;
}

AudioPlayerEngine::~AudioPlayerEngine() {
    shutdown();
}

void AudioPlayerEngine::shutdown() {
    std::unique_lock<std::mutex> lk(mMutex);
    stopLocked(lk);
}

void AudioPlayerEngine::stopLocked(std::unique_lock<std::mutex> &lk) {
    if (!mCurrent) return;
    std::shared_ptr<ActiveStream> old = std::move(mCurrent);
    old->requestAbort();
    lk.unlock();
    if (old->worker.joinable() && old->worker.get_id() != std::this_thread::get_id()) {
        old->worker.join();
    }
    lk.lock();
}

bool AudioPlayerEngine::play(const std::string &appId,
                             const std::string &source,
                             int64_t startMs,
                             double rate,
                             double volume,
                             bool loop,
                             std::string &outUuid,
                             std::string &outError,
                             AudioEventCallback onEvent) {
    if (source.empty()) {
        outError = "empty audio source";
        return false;
    }

    std::string normSrc = source;
    if (normSrc.rfind("file://", 0) == 0) {
        normSrc = normSrc.substr(7);
    }

    if (!isRemoteUrl(normSrc)) {
        struct stat st{};
        if (stat(normSrc.c_str(), &st) != 0 || !S_ISREG(st.st_mode) || st.st_size <= 0) {
            outError = "audio file not found: " + normSrc;
            return false;
        }
    }

    double clampedRate = (std::isfinite(rate) && rate > 0.05) ? std::clamp(rate, 0.25, 4.0) : 1.0;
    double clampedVol = std::isfinite(volume) ? std::clamp(volume, 0.0, 1.0) : 1.0;
    int64_t clampedStartMs = std::max<int64_t>(0, startMs);

    std::unique_lock<std::mutex> lk(mMutex);
    stopLocked(lk);

    uint64_t seq = mNextSeq++;
    char uuidBuf[48];
    snprintf(uuidBuf, sizeof(uuidBuf), "of-sp-%08llx", static_cast<unsigned long long>(seq));

    auto stream = std::make_shared<ActiveStream>();
    stream->uuid = uuidBuf;
    stream->appId = appId;
    stream->source = normSrc;
    stream->startMs = clampedStartMs;
    stream->currentPosMs.store(clampedStartMs, std::memory_order_relaxed);
    stream->rate = clampedRate;
    stream->streamGain.store(clampedVol, std::memory_order_relaxed);
    stream->loop = loop;
    stream->onEvent = std::move(onEvent);

    outUuid = stream->uuid;
    mCurrent = stream;

    stream->worker = std::thread([this, stream]() {
        pthread_setname_np(pthread_self(), "of_audio_out");
        int64_t passStartMs = stream->startMs;
        bool hadError = false;
        std::string errMsg;

        for (;;) {
            if (stream->stopRequested.load(std::memory_order_acquire)) break;

            int readFd = -1;
            pid_t pid = spawnFfmpegDecoder(stream->source, passStartMs, stream->rate, readFd);
            if (pid < 0 || readFd < 0) {
                hadError = true;
                errMsg = "failed to spawn audio decoder";
                break;
            }

            {
                std::lock_guard<std::mutex> slk(stream->stateMutex);
                stream->decoderPid = pid;
                stream->pipeFd = readFd;
            }
            if (stream->stopRequested.load(std::memory_order_acquire)) {
                kill(pid, SIGKILL);
            }

#if defined(OF_HAVE_ASOUND)
            snd_pcm_t *pcm = nullptr;
            bool pcmReady = false;
#else
            pid_t sinkPid = -1;
            int sinkWriteFd = -1;
#endif
            std::vector<uint8_t> pcmBuf(kChunkBytes);
            uint64_t framesPlayedThisPass = 0;
            uint64_t totalBytesDecoded = 0;

            auto ensurePcmOpen = [&]() -> bool {
#if defined(OF_HAVE_ASOUND)
                if (pcmReady && pcm) return true;
                if (pcm) {
                    snd_pcm_close(pcm);
                    pcm = nullptr;
                }
                int rc = snd_pcm_open(&pcm, "default", SND_PCM_STREAM_PLAYBACK, 0);
                if (rc < 0) {
                    rc = snd_pcm_open(&pcm, "plughw:0,0", SND_PCM_STREAM_PLAYBACK, 0);
                }
                if (rc < 0 || !pcm) {
                    errMsg = std::string("ALSA open failed: ") + snd_strerror(rc);
                    return false;
                }
                rc = snd_pcm_set_params(pcm,
                                        SND_PCM_FORMAT_S16_LE,
                                        SND_PCM_ACCESS_RW_INTERLEAVED,
                                        kChannels,
                                        kSampleRate,
                                        1,
                                        120000);
                if (rc < 0) {
                    errMsg = std::string("ALSA set_params failed: ") + snd_strerror(rc);
                    snd_pcm_close(pcm);
                    pcm = nullptr;
                    return false;
                }
                pcmReady = true;
                return true;
#else
                if (sinkPid > 0 && sinkWriteFd >= 0) return true;
                int aFds[2] = {-1, -1};
                if (pipe2(aFds, O_CLOEXEC) != 0) {
                    errMsg = "aplay pipe failed";
                    return false;
                }
                pid_t ap = fork();
                if (ap < 0) {
                    close(aFds[0]);
                    close(aFds[1]);
                    errMsg = "aplay fork failed";
                    return false;
                }
                if (ap == 0) {
                    signal(SIGINT, SIG_DFL);
                    signal(SIGTERM, SIG_DFL);
                    signal(SIGPIPE, SIG_DFL);
                    dup2(aFds[0], STDIN_FILENO);
                    int devNull = open("/dev/null", O_RDWR);
                    if (devNull >= 0) {
                        dup2(devNull, STDOUT_FILENO);
                        dup2(devNull, STDERR_FILENO);
                        if (devNull > 2) close(devNull);
                    }
                    close(aFds[0]);
                    close(aFds[1]);
                    closeExtraFdsFrom(3);
                    const char *aArgv[] = {"aplay", "-q", "-f", "S16_LE", "-r", "48000", "-c", "2", nullptr};
                    execvp("aplay", const_cast<char *const *>(aArgv));
                    _exit(127);
                }
                close(aFds[0]);
                sinkPid = ap;
                sinkWriteFd = aFds[1];
                return true;
#endif
            };

            auto closeAudioSink = [&](bool drain) {
#if defined(OF_HAVE_ASOUND)
                if (pcm) {
                    if (drain) snd_pcm_drain(pcm);
                    else snd_pcm_drop(pcm);
                    snd_pcm_close(pcm);
                    pcm = nullptr;
                }
                pcmReady = false;
#else
                if (sinkWriteFd >= 0) {
                    close(sinkWriteFd);
                    sinkWriteFd = -1;
                }
                if (sinkPid > 0) {
                    if (!drain) kill(sinkPid, SIGKILL);
                    int st = 0;
                    while (waitpid(sinkPid, &st, 0) < 0 && errno == EINTR) {}
                    sinkPid = -1;
                }
#endif
            };

            bool aborted = false;
            while (!stream->stopRequested.load(std::memory_order_acquire)) {
                if (stream->paused.load(std::memory_order_acquire)) {
                    closeAudioSink(false);
                    std::unique_lock<std::mutex> slk(stream->stateMutex);
                    stream->stateCv.wait_for(slk, std::chrono::milliseconds(200), [&]() {
                        return stream->stopRequested.load(std::memory_order_acquire) ||
                               !stream->paused.load(std::memory_order_acquire);
                    });
                    continue;
                }

                size_t fill = 0;
                while (fill < kChunkBytes && !stream->stopRequested.load(std::memory_order_acquire)) {
                    ssize_t n = read(readFd, pcmBuf.data() + fill, kChunkBytes - fill);
                    if (n > 0) {
                        fill += static_cast<size_t>(n);
                    } else if (n == 0) {
                        break; // EOF
                    } else {
                        if (errno == EINTR) continue;
                        break;
                    }
                }

                size_t usableBytes = fill - (fill % kBytesPerFrame);
                if (usableBytes == 0) {
                    break; // EOF or aborted
                }
                totalBytesDecoded += usableBytes;

                if (!ensurePcmOpen()) {
                    hadError = true;
                    aborted = true;
                    break;
                }

                double gain = stream->streamGain.load(std::memory_order_relaxed) * this->volume();
                size_t framesToWrite = usableBytes / kBytesPerFrame;
                scalePcmVolume(reinterpret_cast<int16_t *>(pcmBuf.data()),
                               framesToWrite * kChannels,
                               gain);

                const uint8_t *ptr = pcmBuf.data();
                size_t remFrames = framesToWrite;
                while (remFrames > 0 && !stream->stopRequested.load(std::memory_order_acquire)) {
                    if (stream->paused.load(std::memory_order_acquire)) {
                        closeAudioSink(false);
                        break;
                    }
#if defined(OF_HAVE_ASOUND)
                    snd_pcm_sframes_t written = snd_pcm_writei(pcm, ptr, remFrames);
                    if (written < 0) {
                        written = snd_pcm_recover(pcm, static_cast<int>(written), 1);
                        if (written < 0) {
                            snd_pcm_prepare(pcm);
                            break;
                        }
                        continue;
                    }
#else
                    ssize_t wb = write(sinkWriteFd, ptr, remFrames * kBytesPerFrame);
                    if (wb <= 0) {
                        if (wb < 0 && errno == EINTR) continue;
                        aborted = true;
                        break;
                    }
                    ssize_t written = wb / static_cast<ssize_t>(kBytesPerFrame);
                    if (written <= 0) break;
#endif
                    ptr += static_cast<size_t>(written) * kBytesPerFrame;
                    remFrames -= static_cast<size_t>(written);
                    framesPlayedThisPass += static_cast<uint64_t>(written);

                    int64_t mediaElapsedMs = static_cast<int64_t>(
                        std::llround(static_cast<double>(framesPlayedThisPass) * 1000.0 * stream->rate /
                                     static_cast<double>(kSampleRate)));
                    stream->currentPosMs.store(passStartMs + mediaElapsedMs, std::memory_order_relaxed);
                }

                if (aborted || fill < kChunkBytes) {
                    break; // Reached EOF on partial final chunk
                }
            }

            closeAudioSink(!stream->stopRequested.load(std::memory_order_acquire) && !aborted && totalBytesDecoded > 0);

            int status = 0;
            {
                std::lock_guard<std::mutex> slk(stream->stateMutex);
                if (stream->pipeFd >= 0) {
                    close(stream->pipeFd);
                    stream->pipeFd = -1;
                }
                if (stream->decoderPid > 0) {
                    if (stream->stopRequested.load(std::memory_order_acquire) || aborted) {
                        kill(stream->decoderPid, SIGKILL);
                    }
                }
            }
            if (pid > 0) {
                while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
            }
            {
                std::lock_guard<std::mutex> slk(stream->stateMutex);
                stream->decoderPid = -1;
            }

            if (stream->stopRequested.load(std::memory_order_acquire)) {
                break;
            }
            if (totalBytesDecoded == 0 && !hadError) {
                hadError = true;
                int exitCode = WIFEXITED(status) ? WEXITSTATUS(status) : -1;
                errMsg = (exitCode == 127)
                             ? "ffmpeg not installed"
                             : ("audio decode failed (code=" + std::to_string(exitCode) + ")");
                break;
            }
            if (hadError || !stream->loop) {
                break;
            }
            passStartMs = 0;
            stream->currentPosMs.store(0, std::memory_order_relaxed);
        }

        stream->finished.store(true, std::memory_order_release);
        bool wasStopped = stream->stopRequested.load(std::memory_order_acquire);
        int64_t finalPos = stream->currentPosMs.load(std::memory_order_relaxed);

        {
            std::lock_guard<std::mutex> lk2(mMutex);
            if (mCurrent == stream) {
                if (stream->worker.joinable() &&
                    stream->worker.get_id() == std::this_thread::get_id()) {
                    stream->worker.detach();
                }
                mCurrent.reset();
            }
        }

        if (!wasStopped && stream->onEvent) {
            if (hadError) {
                stream->onEvent("error", stream->uuid, stream->appId, finalPos, errMsg);
            } else {
                stream->onEvent("finish", stream->uuid, stream->appId, finalPos, "");
            }
        }
    });

    return true;
}

bool AudioPlayerEngine::pause(const std::string &uuid) {
    std::lock_guard<std::mutex> lk(mMutex);
    if (!mCurrent || mCurrent->finished.load(std::memory_order_acquire)) return false;
    if (!uuid.empty() && mCurrent->uuid != uuid) return false;
    mCurrent->paused.store(true, std::memory_order_release);
    mCurrent->stateCv.notify_all();
    return true;
}

bool AudioPlayerEngine::resume(const std::string &uuid) {
    std::lock_guard<std::mutex> lk(mMutex);
    if (!mCurrent || mCurrent->finished.load(std::memory_order_acquire)) return false;
    if (!uuid.empty() && mCurrent->uuid != uuid) return false;
    mCurrent->paused.store(false, std::memory_order_release);
    mCurrent->stateCv.notify_all();
    return true;
}

bool AudioPlayerEngine::stop(const std::string &uuid) {
    std::unique_lock<std::mutex> lk(mMutex);
    if (!mCurrent) return false;
    if (!uuid.empty() && mCurrent->uuid != uuid) return false;
    stopLocked(lk);
    return true;
}

void AudioPlayerEngine::stopForApp(const std::string &appId) {
    if (appId.empty()) return;
    std::unique_lock<std::mutex> lk(mMutex);
    if (mCurrent && mCurrent->appId == appId) {
        stopLocked(lk);
    }
}

bool AudioPlayerEngine::seek(int64_t positionMs, const std::string &uuid) {
    std::string appId, src, dummyUuid, dummyErr;
    double rate = 1.0, gain = 1.0;
    bool loop = false;
    bool wasPaused = false;
    AudioEventCallback cb;
    {
        std::lock_guard<std::mutex> lk(mMutex);
        if (!mCurrent || mCurrent->finished.load(std::memory_order_acquire)) return false;
        if (!uuid.empty() && mCurrent->uuid != uuid) return false;
        appId = mCurrent->appId;
        src = mCurrent->source;
        rate = mCurrent->rate;
        gain = mCurrent->streamGain.load(std::memory_order_relaxed);
        loop = mCurrent->loop;
        wasPaused = mCurrent->paused.load(std::memory_order_acquire);
        cb = mCurrent->onEvent;
    }
    bool ok = play(appId, src, std::max<int64_t>(0, positionMs), rate, gain, loop, dummyUuid, dummyErr, std::move(cb));
    if (ok && wasPaused) {
        pause(dummyUuid);
    }
    return ok;
}

bool AudioPlayerEngine::setRate(double rate, const std::string &uuid) {
    std::string appId, src, dummyUuid, dummyErr;
    int64_t pos = 0;
    double gain = 1.0;
    bool loop = false;
    bool wasPaused = false;
    AudioEventCallback cb;
    {
        std::lock_guard<std::mutex> lk(mMutex);
        if (!mCurrent || mCurrent->finished.load(std::memory_order_acquire)) return false;
        if (!uuid.empty() && mCurrent->uuid != uuid) return false;
        if (std::fabs(mCurrent->rate - rate) < 0.01) return true;
        appId = mCurrent->appId;
        src = mCurrent->source;
        pos = mCurrent->currentPosMs.load(std::memory_order_relaxed);
        gain = mCurrent->streamGain.load(std::memory_order_relaxed);
        loop = mCurrent->loop;
        wasPaused = mCurrent->paused.load(std::memory_order_acquire);
        cb = mCurrent->onEvent;
    }
    bool ok = play(appId, src, pos, rate, gain, loop, dummyUuid, dummyErr, std::move(cb));
    if (ok && wasPaused) {
        pause(dummyUuid);
    }
    return ok;
}

void AudioPlayerEngine::setVolume(double vol) {
    std::lock_guard<std::mutex> lk(mMutex);
    mMasterGain = std::isfinite(vol) ? std::clamp(vol, 0.0, 2.0) : 1.0;
}

double AudioPlayerEngine::volume() const {
    std::lock_guard<std::mutex> lk(mMutex);
    return mMasterGain;
}

AudioPlaybackStatus AudioPlayerEngine::status() const {
    AudioPlaybackStatus st;
    std::lock_guard<std::mutex> lk(mMutex);
    st.volume = mMasterGain;
    if (mCurrent && !mCurrent->finished.load(std::memory_order_acquire)) {
        st.active = true;
        st.paused = mCurrent->paused.load(std::memory_order_acquire);
        st.playing = !st.paused;
        st.uuid = mCurrent->uuid;
        st.appId = mCurrent->appId;
        st.source = mCurrent->source;
        st.positionMs = mCurrent->currentPosMs.load(std::memory_order_relaxed);
        st.rate = mCurrent->rate;
    }
    return st;
}

bool AudioPlayerEngine::isActiveForApp(const std::string &appId) const {
    if (appId.empty()) return false;
    std::lock_guard<std::mutex> lk(mMutex);
    return mCurrent && !mCurrent->finished.load(std::memory_order_acquire) && mCurrent->appId == appId;
}

bool AudioPlayerEngine::isPlayingForApp(const std::string &appId) const {
    if (appId.empty()) return false;
    std::lock_guard<std::mutex> lk(mMutex);
    return mCurrent && !mCurrent->finished.load(std::memory_order_acquire) &&
           !mCurrent->paused.load(std::memory_order_acquire) && mCurrent->appId == appId;
}

} // namespace openfalcon
