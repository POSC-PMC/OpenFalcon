// SPDX-License-Identifier: MIT
#include "openfalcon/audio_player.h"
#include "openfalcon/host_audio_mixer.h"
#include "openfalcon/media_session.h"
#include "openfalcon/mpv_addon_runner.h"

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
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <strings.h>
#include <dirent.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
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
constexpr size_t kMaxRemoteDownloadBytes = 24u * 1024u * 1024u;

bool isRemoteUrl(const std::string &s) {
    return s.rfind("http://", 0) == 0 ||
           s.rfind("https://", 0) == 0 ||
           s.rfind("rtsp://", 0) == 0 ||
           s.rfind("rtmp://", 0) == 0;
}

bool isDataAudioUri(const std::string &s) {
    return s.rfind("data:", 0) == 0 || s.rfind("base64://", 0) == 0;
}

int b64Index(unsigned char c) {
    if (c >= 'A' && c <= 'Z') return c - 'A';
    if (c >= 'a' && c <= 'z') return c - 'a' + 26;
    if (c >= '0' && c <= '9') return c - '0' + 52;
    if (c == '+' || c == '-') return 62;
    if (c == '/' || c == '_') return 63;
    return -1;
}

std::vector<uint8_t> decodeBase64UriPayload(const std::string &uri) {
    size_t start = 0;
    if (uri.rfind("base64://", 0) == 0) {
        start = 9;
    } else {
        size_t comma = uri.find(',');
        if (comma == std::string::npos) return {};
        start = comma + 1;
    }
    std::vector<uint8_t> out;
    out.reserve(((uri.size() - start) * 3) / 4 + 4);
    uint32_t val = 0;
    int valb = -8;
    for (size_t i = start; i < uri.size(); ++i) {
        unsigned char c = static_cast<unsigned char>(uri[i]);
        if (c == '=') break;
        int d = b64Index(c);
        if (d == -1) continue;
        val = (val << 6) + static_cast<uint32_t>(d);
        valb += 6;
        if (valb >= 0) {
            out.push_back(static_cast<uint8_t>((val >> valb) & 0xFFu));
            valb -= 8;
        }
    }
    return out;
}

std::string extractSourceTitleHint(const std::string &src) {
    if (src.empty()) return {};
    if (isDataAudioUri(src)) return "音频片段";
    size_t q = src.find('?');
    std::string clean = (q == std::string::npos) ? src : src.substr(0, q);
    size_t sl = clean.rfind('/');
    return (sl == std::string::npos) ? clean : clean.substr(sl + 1);
}

int64_t monotonicAudioMs() {
    using namespace std::chrono;
    return duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
}

std::string resolveMediaBinary(const char *name) {
    if (!name || !*name) return {};
    const char *disableEnv = std::getenv("OPENFALCON_NO_FFMPEG");
    if (disableEnv && std::strcmp(disableEnv, "1") == 0) {
        return {};
    }
    static const char *kDirs[] = {
        "/userdisk/openfalcon/bin",
        "/usr/local/bin",
        "/usr/bin",
        "/bin",
    };
    for (const char *dir : kDirs) {
        std::string cand = std::string(dir) + "/" + name;
        if (::access(cand.c_str(), X_OK) == 0) {
            return cand;
        }
    }
    if (const char *pathEnv = std::getenv("PATH")) {
        std::string ps(pathEnv);
        size_t pos = 0;
        while (pos <= ps.size()) {
            size_t colon = ps.find(':', pos);
            std::string dir = (colon == std::string::npos) ? ps.substr(pos) : ps.substr(pos, colon - pos);
            if (!dir.empty()) {
                std::string cand = dir + "/" + name;
                if (::access(cand.c_str(), X_OK) == 0) {
                    return cand;
                }
            }
            if (colon == std::string::npos) break;
            pos = colon + 1;
        }
    }
    return {};
}

// Lightweight stereo WSOLA time-stretcher (preserves pitch when rate != 1.0 @ 48kHz)
class WsolaTimeStretcher {
public:
    static constexpr size_t kWinFrames = 960;      // 20 ms @ 48kHz
    static constexpr size_t kHalfWin = kWinFrames / 2; // 480 frames (10 ms overlap-add hop)
    static constexpr size_t kSeekTol = 240;      // +-5 ms correlation search radius

    WsolaTimeStretcher() {
        mHann.resize(kWinFrames);
        for (size_t i = 0; i < kWinFrames; ++i) {
            double ph = 2.0 * 3.14159265358979323846 * static_cast<double>(i) / static_cast<double>(kWinFrames);
            mHann[i] = static_cast<float>(0.5 * (1.0 - std::cos(ph)));
        }
        reset();
    }

    void reset() {
        mInBuf.clear();
        mInHead = 0;
        mOutBuf.clear();
        mOutBuf.resize(kWinFrames * 2, 0.0f);
        mHasStarted = false;
        mFracPos = 0.0;
    }

    void pushFrames(const int16_t *pcm, size_t frames) {
        if (!pcm || frames == 0) return;
        if (mInHead > 4096) {
            mInBuf.erase(mInBuf.begin(), mInBuf.begin() + static_cast<ptrdiff_t>(mInHead * 2));
            mInHead = 0;
        }
        size_t oldSz = mInBuf.size();
        mInBuf.resize(oldSz + frames * 2);
        std::memcpy(mInBuf.data() + oldSz, pcm, frames * 2 * sizeof(int16_t));
    }

    size_t availableInputFrames() const {
        return (mInBuf.size() / 2) - mInHead;
    }

    // Processes input chunks into interleaved stereo S16 output at `rate` (0.25 .. 4.0)
    void process(double rate, bool flushEnd, std::vector<int16_t> &outPcm) {
        outPcm.clear();
        double r = std::clamp(rate, 0.25, 4.0);
        const double analysisHop = static_cast<double>(kHalfWin) * r;

        while (true) {
            size_t avail = availableInputFrames();
            if (!mHasStarted) {
                if (avail < kWinFrames && !flushEnd) break;
                if (avail == 0) break;
                size_t copyFrames = std::min(avail, kWinFrames);
                for (size_t i = 0; i < copyFrames; ++i) {
                    float w = (i < kHalfWin) ? 1.0f : mHann[i];
                    size_t si = (mInHead + i) * 2;
                    mOutBuf[i * 2] = static_cast<float>(mInBuf[si]) * w;
                    mOutBuf[i * 2 + 1] = static_cast<float>(mInBuf[si + 1]) * w;
                }
                emitHalfWindow(outPcm);
                mHasStarted = true;
                mFracPos = analysisHop;
            }

            size_t targetOffset = static_cast<size_t>(std::llround(mFracPos));
            size_t maxNeed = targetOffset + kSeekTol + kWinFrames;
            if (avail < maxNeed && (!flushEnd || avail < targetOffset + kWinFrames / 2)) {
                break;
            }

            size_t minOff = (targetOffset > kSeekTol) ? (targetOffset - kSeekTol) : 0;
            size_t maxOff = targetOffset + kSeekTol;
            if (avail < maxOff + kWinFrames) {
                if (!flushEnd) break;
                if (avail <= kWinFrames) {
                    emitHalfWindow(outPcm);
                    mInHead = mInBuf.size() / 2;
                    break;
                }
                maxOff = avail - kWinFrames;
                if (minOff > maxOff) minOff = maxOff;
            }

            // Cross-correlate first half of candidate window against tail waiting in mOutBuf[0..kHalfWin)
            size_t bestOff = targetOffset;
            if (bestOff < minOff) bestOff = minOff;
            if (bestOff > maxOff) bestOff = maxOff;
            double bestCorr = -1e30;
            // Stride by 2 samples for fast similarity matching
            for (size_t off = minOff; off <= maxOff; ++off) {
                double corr = 0.0;
                const int16_t *cand = mInBuf.data() + (mInHead + off) * 2;
                for (size_t k = 0; k < kHalfWin; k += 2) {
                    float l = mOutBuf[k * 2];
                    float rCh = mOutBuf[k * 2 + 1];
                    corr += static_cast<double>(l) * static_cast<double>(cand[k * 2]) +
                            static_cast<double>(rCh) * static_cast<double>(cand[k * 2 + 1]);
                }
                if (corr > bestCorr) {
                    bestCorr = corr;
                    bestOff = off;
                }
            }

            const int16_t *winPtr = mInBuf.data() + (mInHead + bestOff) * 2;
            for (size_t i = 0; i < kWinFrames; ++i) {
                float w = mHann[i];
                mOutBuf[i * 2] += static_cast<float>(winPtr[i * 2]) * w;
                mOutBuf[i * 2 + 1] += static_cast<float>(winPtr[i * 2 + 1]) * w;
            }

            emitHalfWindow(outPcm);
            mFracPos += analysisHop;
            size_t consume = (mFracPos > static_cast<double>(kSeekTol + kHalfWin))
                                 ? static_cast<size_t>(mFracPos) - (kSeekTol + kHalfWin)
                                 : 0;
            if (consume > 0 && consume < availableInputFrames()) {
                mInHead += consume;
                mFracPos -= static_cast<double>(consume);
            }
        }
    }

private:
    void emitHalfWindow(std::vector<int16_t> &outPcm) {
        size_t oldSz = outPcm.size();
        outPcm.resize(oldSz + kHalfWin * 2);
        for (size_t i = 0; i < kHalfWin * 2; ++i) {
            int v = static_cast<int>(std::lround(mOutBuf[i]));
            outPcm[oldSz + i] = static_cast<int16_t>(std::clamp(v, -32768, 32767));
        }
        std::memmove(mOutBuf.data(), mOutBuf.data() + kHalfWin * 2, kHalfWin * 2 * sizeof(float));
        std::fill(mOutBuf.begin() + static_cast<ptrdiff_t>(kHalfWin * 2), mOutBuf.end(), 0.0f);
    }

    std::vector<float> mHann;
    std::vector<int16_t> mInBuf;
    size_t mInHead = 0;
    std::vector<float> mOutBuf;
    bool mHasStarted = false;
    double mFracPos = 0.0;
};

// Dynamic libcurl fetch for remote HTTP(S) fallback when ffmpeg is unavailable
struct CurlFetchCtx {
    std::vector<uint8_t> *buf = nullptr;
    std::atomic<bool> *stopFlag = nullptr;
    bool overflow = false;
};

size_t curlWriteCb(void *ptr, size_t size, size_t nmemb, void *userdata) {
    size_t total = size * nmemb;
    auto *ctx = static_cast<CurlFetchCtx *>(userdata);
    if (!ctx || !ctx->buf) return 0;
    if (ctx->stopFlag && ctx->stopFlag->load(std::memory_order_acquire)) return 0;
    if (ctx->buf->size() + total > kMaxRemoteDownloadBytes) {
        ctx->overflow = true;
        return 0;
    }
    const uint8_t *bytes = static_cast<const uint8_t *>(ptr);
    ctx->buf->insert(ctx->buf->end(), bytes, bytes + total);
    return total;
}

int curlXferCb(void *userdata, int64_t, int64_t, int64_t, int64_t) {
    auto *ctx = static_cast<CurlFetchCtx *>(userdata);
    if (ctx && ctx->stopFlag && ctx->stopFlag->load(std::memory_order_acquire)) {
        return 1; // abort transfer
    }
    return 0;
}

bool downloadUrlToMemory(const std::string &url,
                         const std::vector<std::pair<std::string, std::string>> &headers,
                         std::atomic<bool> &stopFlag,
                         std::vector<uint8_t> &outData,
                         std::string &outErr) {
    void *h = nullptr;
    for (const char *lib : {"libcurl.so.4", "libcurl-gnutls.so.4", "libcurl.so"}) {
        h = dlopen(lib, RTLD_LAZY | RTLD_LOCAL);
        if (h) break;
    }
    if (!h) {
        outErr = "libcurl unavailable for remote audio";
        return false;
    }
    using curl_easy_init_t = void *(*)();
    using curl_easy_setopt_t = int (*)(void *, int, ...);
    using curl_easy_perform_t = int (*)(void *);
    using curl_easy_getinfo_t = int (*)(void *, int, ...);
    using curl_easy_cleanup_t = void (*)(void *);
    using curl_slist_append_t = void *(*)(void *, const char *);
    using curl_slist_free_all_t = void (*)(void *);

    auto pInit = reinterpret_cast<curl_easy_init_t>(dlsym(h, "curl_easy_init"));
    auto pSetopt = reinterpret_cast<curl_easy_setopt_t>(dlsym(h, "curl_easy_setopt"));
    auto pPerform = reinterpret_cast<curl_easy_perform_t>(dlsym(h, "curl_easy_perform"));
    auto pGetinfo = reinterpret_cast<curl_easy_getinfo_t>(dlsym(h, "curl_easy_getinfo"));
    auto pCleanup = reinterpret_cast<curl_easy_cleanup_t>(dlsym(h, "curl_easy_cleanup"));
    auto pSlistAppend = reinterpret_cast<curl_slist_append_t>(dlsym(h, "curl_slist_append"));
    auto pSlistFreeAll = reinterpret_cast<curl_slist_free_all_t>(dlsym(h, "curl_slist_free_all"));
    if (!pInit || !pSetopt || !pPerform || !pGetinfo || !pCleanup) {
        dlclose(h);
        outErr = "libcurl symbols missing";
        return false;
    }

    void *curl = pInit();
    if (!curl) {
        dlclose(h);
        outErr = "curl_easy_init failed";
        return false;
    }

    outData.clear();
    CurlFetchCtx fctx{&outData, &stopFlag, false};

    // Standard libcurl CURLOPT numeric constants
    constexpr int kCURLOPT_URL = 10002;
    constexpr int kCURLOPT_WRITEFUNCTION = 20011;
    constexpr int kCURLOPT_WRITEDATA = 10001;
    constexpr int kCURLOPT_USERAGENT = 10018;
    constexpr int kCURLOPT_HTTPHEADER = 10023;
    constexpr int kCURLOPT_FOLLOWLOCATION = 52;
    constexpr int kCURLOPT_CONNECTTIMEOUT = 78;
    constexpr int kCURLOPT_TIMEOUT = 13;
    constexpr int kCURLOPT_NOPROGRESS = 43;
    constexpr int kCURLOPT_XFERINFOFUNCTION = 20219;
    constexpr int kCURLOPT_XFERINFODATA = 10057;
    constexpr int kCURLINFO_RESPONSE_CODE = 0x200002;

    std::string customUa;
    void *slist = nullptr;
    if (pSlistAppend && pSlistFreeAll) {
        for (const auto &kv : headers) {
            if (kv.first.empty()) continue;
            if (strcasecmp(kv.first.c_str(), "user-agent") == 0) {
                customUa = kv.second;
            }
            std::string line = kv.first + ": " + kv.second;
            slist = pSlistAppend(slist, line.c_str());
        }
    }

    pSetopt(curl, kCURLOPT_URL, url.c_str());
    pSetopt(curl, kCURLOPT_USERAGENT,
            customUa.empty() ? "Mozilla/5.0 (Linux; OpenFalcon)" : customUa.c_str());
    if (slist) {
        pSetopt(curl, kCURLOPT_HTTPHEADER, slist);
    }
    pSetopt(curl, kCURLOPT_FOLLOWLOCATION, 1L);
    pSetopt(curl, kCURLOPT_CONNECTTIMEOUT, 8L);
    pSetopt(curl, kCURLOPT_TIMEOUT, 30L);
    pSetopt(curl, kCURLOPT_WRITEFUNCTION, &curlWriteCb);
    pSetopt(curl, kCURLOPT_WRITEDATA, &fctx);
    pSetopt(curl, kCURLOPT_NOPROGRESS, 0L);
    pSetopt(curl, kCURLOPT_XFERINFOFUNCTION, &curlXferCb);
    pSetopt(curl, kCURLOPT_XFERINFODATA, &fctx);

    int rc = pPerform(curl);
    long httpCode = 0;
    pGetinfo(curl, kCURLINFO_RESPONSE_CODE, &httpCode);
    if (slist && pSlistFreeAll) {
        pSlistFreeAll(slist);
    }
    pCleanup(curl);
    dlclose(h);

    if (stopFlag.load(std::memory_order_acquire)) {
        outErr = "aborted";
        return false;
    }
    if (fctx.overflow) {
        outErr = "remote audio exceeds 24MB fallback limit";
        return false;
    }
    if (rc != 0 || (httpCode > 0 && httpCode >= 400) || outData.empty()) {
        outErr = "HTTP audio fetch failed (rc=" + std::to_string(rc) +
                 ", http=" + std::to_string(httpCode) + ")";
        return false;
    }
    return true;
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

int64_t probeAudioDurationMsViaFfprobe(const std::string &ffprobeBin, const std::string &source) {
    if (ffprobeBin.empty()) return 0;
    int pipeFds[2] = {-1, -1};
    if (pipe2(pipeFds, O_CLOEXEC) != 0) return 0;

    pid_t pid = fork();
    if (pid < 0) {
        close(pipeFds[0]);
        close(pipeFds[1]);
        return 0;
    }
    if (pid == 0) {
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
        const char *argv[] = {
            ffprobeBin.c_str(), "-v", "error",
            "-show_entries", "format=duration",
            "-of", "default=noprint_wrappers=1:nokey=1",
            source.c_str(),
            nullptr
        };
        execv(ffprobeBin.c_str(), const_cast<char *const *>(argv));
        _exit(127);
    }

    close(pipeFds[1]);
    char buf[64] = {};
    ssize_t n = read(pipeFds[0], buf, sizeof(buf) - 1);
    close(pipeFds[0]);
    int st = 0;
    while (waitpid(pid, &st, 0) < 0 && errno == EINTR) {}
    if (n <= 0) return 0;
    double sec = std::strtod(buf, nullptr);
    if (!std::isfinite(sec) || sec <= 0.0) return 0;
    return static_cast<int64_t>(std::llround(sec * 1000.0));
}

pid_t spawnFfmpegDecoder(const std::string &ffmpegBin,
                         const std::string &source,
                         int64_t startMs,
                         double rate,
                         const std::vector<std::pair<std::string, std::string>> &headers,
                         int &outReadFd) {
    if (ffmpegBin.empty()) return -1;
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
            dup2(devNull, STDOUT_FILENO);
            dup2(devNull, STDERR_FILENO);
            if (devNull > 2) close(devNull);
        }
        // Route PCM output through fd 3 instead of stdout because vendor libs (e.g. Rockchip librga)
        // print banner messages directly to fd 1 inside ffmpeg.
        if (pipeFds[1] != 3) {
            dup2(pipeFds[1], 3);
            close(pipeFds[1]);
        }
        int fl = fcntl(3, F_GETFD);
        if (fl >= 0) {
            fcntl(3, F_SETFD, fl & ~FD_CLOEXEC);
        }
        if (pipeFds[0] != 3) close(pipeFds[0]);
        closeExtraFdsFrom(4);

        std::vector<const char *> argv;
        argv.push_back(ffmpegBin.c_str());
        argv.push_back("-nostdin");
        argv.push_back("-hide_banner");
        argv.push_back("-loglevel");
        argv.push_back("error");
        std::string customUa;
        std::string headerBlock;
        if (remote && !headers.empty()) {
            for (const auto &kv : headers) {
                if (kv.first.empty()) continue;
                if (strcasecmp(kv.first.c_str(), "user-agent") == 0) {
                    customUa = kv.second;
                } else {
                    headerBlock += kv.first + ": " + kv.second + "\r\n";
                }
            }
        }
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
            argv.push_back(customUa.empty() ? "Mozilla/5.0 (Linux; aarch64) OpenFalcon/1.0" : customUa.c_str());
            if (!headerBlock.empty()) {
                argv.push_back("-headers");
                argv.push_back(headerBlock.c_str());
            }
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
        argv.push_back("pipe:3");
        argv.push_back(nullptr);

        execv(ffmpegBin.c_str(), const_cast<char *const *>(argv.data()));
        _exit(127);
    }

    close(pipeFds[1]);
    outReadFd = pipeFds[0];
    return pid;
}

} // namespace

struct AudioPlayerEngine::ActiveStream {
    std::string uuid;
    std::string appId;
    std::string source;
    std::string titleHint;
    std::vector<std::pair<std::string, std::string>> headers;
    int64_t startMs = 0;
    std::atomic<int64_t> currentPosMs{0};
    std::atomic<int64_t> durationMs{0};
    std::atomic<int64_t> pendingSeekMs{-1};
    std::atomic<double> streamRate{1.0};
    std::atomic<double> streamGain{1.0};
    std::atomic<bool> loop{false};
    std::atomic<bool> inProcessDecoder{false};
    AudioEventCallback onEvent;

    std::atomic<bool> stopRequested{false};
    std::atomic<bool> paused{false};
    std::atomic<bool> finished{false};

    std::mutex stateMutex;
    std::condition_variable stateCv;
    pid_t decoderPid = -1;
    int pipeFd = -1;
    std::shared_ptr<HostAudioMixer::InternalStream> mixerStream;
    std::thread worker;

    void requestAbort() {
        stopRequested.store(true, std::memory_order_release);
        paused.store(false, std::memory_order_release);
        {
            std::lock_guard<std::mutex> lk(stateMutex);
            if (decoderPid > 0) {
                kill(decoderPid, SIGKILL);
            }
            if (mixerStream) {
                mixerStream->close();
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
    MediaSessionManager::instance().reportImplicitActivity(old->appId, false, false);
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
                             AudioEventCallback onEvent,
                             const std::vector<std::pair<std::string, std::string>> &headers) {
    if (source.empty()) {
        outError = "empty audio source";
        return false;
    }

    std::string normSrc = source;
    if (normSrc.rfind("file://", 0) == 0) {
        normSrc = normSrc.substr(7);
    }

    const bool remote = isRemoteUrl(normSrc);
    const bool inlineData = isDataAudioUri(normSrc);
    if (!remote && !inlineData) {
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
    stream->titleHint = extractSourceTitleHint(normSrc);
    stream->headers = headers;
    stream->startMs = clampedStartMs;
    stream->currentPosMs.store(clampedStartMs, std::memory_order_relaxed);
    stream->streamRate.store(clampedRate, std::memory_order_relaxed);
    stream->streamGain.store(clampedVol, std::memory_order_relaxed);
    stream->loop.store(loop, std::memory_order_relaxed);
    stream->onEvent = std::move(onEvent);

    outUuid = stream->uuid;
    mCurrent = stream;

    MediaSessionManager::instance().requestAudioFocus(appId, AudioFocusType::Gain);
    MediaSessionManager::instance().reportImplicitActivity(
        appId, true, false, stream->titleHint, clampedStartMs, -1, clampedRate);

    stream->worker = std::thread([this, stream, remote, inlineData]() {
        pthread_setname_np(pthread_self(), "of_audio_out");
        int64_t passStartMs = stream->startMs;
        bool hadError = false;
        std::string errMsg;

        auto mixerStream = HostAudioMixer::instance().createInternalStream(stream->appId);
        {
            std::lock_guard<std::mutex> slk(stream->stateMutex);
            stream->mixerStream = mixerStream;
        }

        auto waitWhilePaused = [&]() -> bool {
            if (!stream->paused.load(std::memory_order_acquire)) return false;
            if (mixerStream) mixerStream->setPaused(true);
            std::unique_lock<std::mutex> slk(stream->stateMutex);
            stream->stateCv.wait_for(slk, std::chrono::milliseconds(200), [&]() {
                return stream->stopRequested.load(std::memory_order_acquire) ||
                       !stream->paused.load(std::memory_order_acquire);
            });
            if (!stream->paused.load(std::memory_order_acquire) && mixerStream) {
                mixerStream->setPaused(false);
            }
            return true;
        };

        // Try Tier 1: Statically-linked miniaudio/stb_vorbis decoder (local file or data:audio/* URI)
        ma_decoder maDec{};
        bool maActive = false;
        std::vector<uint8_t> memAudioBuf;
        ma_decoder_config decCfg = ma_decoder_config_init(ma_format_s16, kChannels, kSampleRate);

        if (inlineData) {
            memAudioBuf = decodeBase64UriPayload(stream->source);
            if (!memAudioBuf.empty() &&
                ma_decoder_init_memory(memAudioBuf.data(), memAudioBuf.size(), &decCfg, &maDec) == MA_SUCCESS) {
                maActive = true;
            }
        } else if (!remote) {
            if (ma_decoder_init_file(stream->source.c_str(), &decCfg, &maDec) == MA_SUCCESS) {
                maActive = true;
            }
        }

        // Try Tier 2: media-mpv-v1 worker (M4A/AAC/Opus/MP4/HTTP(S)/HLS with in-place seek/rate/loop)
        bool handledByMpv = false;
        if (!maActive && !inlineData && !hadError && !stream->stopRequested.load(std::memory_order_acquire) &&
            isMpvWorkerAvailable()) {
            MpvWorkerSession mpvSess;
            if (mpvSess.start(stream->appId, 0, 0, stream->headers)) {
                if (mixerStream) {
                    mixerStream->close();
                    mixerStream.reset();
                    std::lock_guard<std::mutex> slk(stream->stateMutex);
                    stream->mixerStream.reset();
                }
                int ctrlFd = mpvSess.ctrlFd();
                int fl = ::fcntl(ctrlFd, F_GETFL, 0);
                if (fl >= 0) ::fcntl(ctrlFd, F_SETFL, fl | O_NONBLOCK);

                bool curPaused = stream->paused.load(std::memory_order_acquire);
                double curRate = stream->streamRate.load(std::memory_order_relaxed);
                double curVol = std::clamp(stream->streamGain.load(std::memory_order_relaxed) * this->volume(), 0.0, 1.0);
                bool curLoop = stream->loop.load(std::memory_order_relaxed);

                if (mpvSess.load(stream->source, static_cast<double>(passStartMs) / 1000.0,
                                 curLoop, curRate, curVol, false)) {
                    stream->inProcessDecoder.store(true, std::memory_order_release);
                    if (curPaused) mpvSess.setPaused(true);

                    bool workerDone = false;
                    bool eofClean = false;
                    bool startedFile = false;
                    int64_t lastUiEmitMs = monotonicAudioMs();
                    std::string lineAcc;
                    std::string mpvErr;
                    char rbuf[1024];

                    auto handleMpvLine = [&](const std::string &line) {
                        if (line.empty()) return;
                        if (line == "LOADED") {
                            startedFile = true;
                            return;
                        }
                        if (line.rfind("META ", 0) == 0) {
                            double d = 0.0;
                            if (std::sscanf(line.c_str() + 5, "%lf", &d) >= 1 && d > 0.0) {
                                int64_t durMs = static_cast<int64_t>(std::llround(d * 1000.0));
                                stream->durationMs.store(durMs, std::memory_order_relaxed);
                                MediaSessionManager::instance().reportImplicitActivity(
                                    stream->appId, true, stream->paused.load(std::memory_order_acquire),
                                    stream->titleHint, stream->currentPosMs.load(std::memory_order_relaxed),
                                    durMs, stream->streamRate.load(std::memory_order_relaxed));
                                if (stream->onEvent) {
                                    stream->onEvent("metadata", stream->uuid, stream->appId, durMs, "");
                                }
                            }
                            return;
                        }
                        if (line.rfind("POS ", 0) == 0) {
                            startedFile = true;
                            double posSec = std::strtod(line.c_str() + 4, nullptr);
                            if (std::isfinite(posSec) && posSec >= 0.0) {
                                int64_t posMs = static_cast<int64_t>(std::llround(posSec * 1000.0));
                                stream->currentPosMs.store(posMs, std::memory_order_relaxed);
                                int64_t nowMs = monotonicAudioMs();
                                if (!stream->paused.load(std::memory_order_acquire) &&
                                    (nowMs - lastUiEmitMs) >= 300) {
                                    lastUiEmitMs = nowMs;
                                    MediaSessionManager::instance().reportImplicitActivity(
                                        stream->appId, true, false, "", posMs,
                                        stream->durationMs.load(std::memory_order_relaxed),
                                        stream->streamRate.load(std::memory_order_relaxed));
                                    if (stream->onEvent) {
                                        stream->onEvent("timeupdate", stream->uuid, stream->appId, posMs, "");
                                    }
                                }
                            }
                            return;
                        }
                        if (line == "EOF") {
                            eofClean = true;
                            workerDone = true;
                            return;
                        }
                        if (line.rfind("ERR ", 0) == 0) {
                            mpvErr = line.substr(4);
                            workerDone = true;
                            return;
                        }
                    };

                    while (!stream->stopRequested.load(std::memory_order_acquire) && !workerDone) {
                        int64_t seekReq = stream->pendingSeekMs.exchange(-1, std::memory_order_acq_rel);
                        if (seekReq >= 0) {
                            mpvSess.seek(static_cast<double>(seekReq) / 1000.0);
                            stream->currentPosMs.store(seekReq, std::memory_order_relaxed);
                            MediaSessionManager::instance().reportImplicitActivity(
                                stream->appId, !stream->paused.load(std::memory_order_acquire),
                                stream->paused.load(std::memory_order_acquire), "", seekReq,
                                stream->durationMs.load(std::memory_order_relaxed),
                                stream->streamRate.load(std::memory_order_relaxed));
                        }
                        bool nowPaused = stream->paused.load(std::memory_order_acquire);
                        if (nowPaused != curPaused) {
                            mpvSess.setPaused(nowPaused);
                            curPaused = nowPaused;
                        }
                        double nowRate = stream->streamRate.load(std::memory_order_relaxed);
                        if (std::fabs(nowRate - curRate) > 0.01) {
                            mpvSess.setRate(nowRate);
                            curRate = nowRate;
                        }
                        double nowVol = std::clamp(stream->streamGain.load(std::memory_order_relaxed) * this->volume(), 0.0, 1.0);
                        if (std::fabs(nowVol - curVol) > 0.01) {
                            mpvSess.setVolume(nowVol);
                            curVol = nowVol;
                        }
                        bool nowLoop = stream->loop.load(std::memory_order_relaxed);
                        if (nowLoop != curLoop) {
                            mpvSess.setLoop(nowLoop);
                            curLoop = nowLoop;
                        }

                        struct pollfd pfd{ctrlFd, POLLIN, 0};
                        int pr = ::poll(&pfd, 1, 50);
                        if (pr < 0) {
                            if (errno == EINTR) continue;
                            break;
                        }
                        if (pr == 0) continue;
                        if (pfd.revents & POLLIN) {
                            for (;;) {
                                ssize_t n = ::read(ctrlFd, rbuf, sizeof(rbuf));
                                if (n > 0) {
                                    lineAcc.append(rbuf, static_cast<size_t>(n));
                                    size_t nlPos = 0;
                                    while ((nlPos = lineAcc.find('\n')) != std::string::npos) {
                                        std::string one = lineAcc.substr(0, nlPos);
                                        if (!one.empty() && one.back() == '\r') one.pop_back();
                                        lineAcc.erase(0, nlPos + 1);
                                        handleMpvLine(one);
                                        if (workerDone) break;
                                    }
                                    if (workerDone) break;
                                } else if (n == 0) {
                                    workerDone = true;
                                    break;
                                } else {
                                    if (errno == EINTR) continue;
                                    break;
                                }
                            }
                        }
                        if (pfd.revents & (POLLHUP | POLLERR | POLLNVAL)) {
                            workerDone = true;
                        }
                    }

                    mpvSess.stop();
                    if (!startedFile && mpvErr.rfind("dlopen libmpv failed", 0) == 0 &&
                        !stream->stopRequested.load(std::memory_order_acquire)) {
                        stream->inProcessDecoder.store(false, std::memory_order_release);
                    } else {
                        handledByMpv = true;
                        if (!eofClean && !stream->stopRequested.load(std::memory_order_acquire) &&
                            !mpvErr.empty()) {
                            hadError = true;
                            errMsg = mpvErr;
                        }
                    }
                } else {
                    mpvSess.stop();
                }
            }
        }

        const std::string ffmpegBin = resolveMediaBinary("ffmpeg");
        const std::string ffprobeBin = resolveMediaBinary("ffprobe");

        // Tier 4 (before error): if remote URL and ffmpeg/mpv unavailable, download via libcurl & decode with ma_decoder
        if (!maActive && !handledByMpv && remote && ffmpegBin.empty()) {
            std::string fetchErr;
            if (downloadUrlToMemory(stream->source, stream->headers, stream->stopRequested, memAudioBuf, fetchErr)) {
                if (ma_decoder_init_memory(memAudioBuf.data(), memAudioBuf.size(), &decCfg, &maDec) == MA_SUCCESS) {
                    maActive = true;
                } else {
                    hadError = true;
                    errMsg = "unsupported remote audio codec without ffmpeg";
                }
            } else if (!stream->stopRequested.load(std::memory_order_acquire)) {
                hadError = true;
                errMsg = fetchErr;
            }
        }

        if (maActive) {
            stream->inProcessDecoder.store(true, std::memory_order_release);
            ma_uint64 totalFrames = 0;
            if (ma_decoder_get_length_in_pcm_frames(&maDec, &totalFrames) == MA_SUCCESS && totalFrames > 0) {
                int64_t durMs = static_cast<int64_t>((totalFrames * 1000ULL) / kSampleRate);
                stream->durationMs.store(durMs, std::memory_order_relaxed);
                MediaSessionManager::instance().reportImplicitActivity(
                    stream->appId, true, stream->paused.load(std::memory_order_acquire),
                    stream->titleHint, stream->currentPosMs.load(std::memory_order_relaxed),
                    durMs, stream->streamRate.load(std::memory_order_relaxed));
                if (stream->onEvent) {
                    stream->onEvent("metadata", stream->uuid, stream->appId, durMs, "");
                }
            }

            if (passStartMs > 0) {
                ma_uint64 seekF = static_cast<ma_uint64>((passStartMs * static_cast<int64_t>(kSampleRate)) / 1000);
                ma_decoder_seek_to_pcm_frame(&maDec, seekF);
                stream->currentPosMs.store(passStartMs, std::memory_order_relaxed);
            }

            WsolaTimeStretcher wsola;
            std::vector<int16_t> decBuf(kChunkFrames * kChannels);
            std::vector<int16_t> wsolaOut;
            int64_t srcFramesCursor = (passStartMs * static_cast<int64_t>(kSampleRate)) / 1000;
            int64_t lastUiEmitMs = monotonicAudioMs();

            while (!stream->stopRequested.load(std::memory_order_acquire)) {
                int64_t seekReq = stream->pendingSeekMs.exchange(-1, std::memory_order_acq_rel);
                if (seekReq >= 0) {
                    ma_uint64 targetF = static_cast<ma_uint64>((seekReq * static_cast<int64_t>(kSampleRate)) / 1000);
                    ma_decoder_seek_to_pcm_frame(&maDec, targetF);
                    wsola.reset();
                    srcFramesCursor = static_cast<int64_t>(targetF);
                    stream->currentPosMs.store(seekReq, std::memory_order_relaxed);
                    MediaSessionManager::instance().reportImplicitActivity(
                        stream->appId, !stream->paused.load(std::memory_order_acquire),
                        stream->paused.load(std::memory_order_acquire), "",
                        seekReq, stream->durationMs.load(std::memory_order_relaxed),
                        stream->streamRate.load(std::memory_order_relaxed));
                }

                if (waitWhilePaused()) {
                    continue;
                }

                ma_uint64 framesRead = 0;
                ma_result r = ma_decoder_read_pcm_frames(&maDec, decBuf.data(), kChunkFrames, &framesRead);
                if (framesRead == 0 || r != MA_SUCCESS) {
                    double curRate = stream->streamRate.load(std::memory_order_relaxed);
                    if (std::fabs(curRate - 1.0) > 0.01) {
                        wsola.process(curRate, true, wsolaOut);
                        if (!wsolaOut.empty() && mixerStream) {
                            double gain = stream->streamGain.load(std::memory_order_relaxed) * this->volume();
                            mixerStream->setGain(gain);
                            mixerStream->writePcm(wsolaOut.data(), wsolaOut.size() / kChannels);
                        }
                    }
                    if (stream->loop.load(std::memory_order_relaxed) &&
                        !stream->stopRequested.load(std::memory_order_acquire)) {
                        ma_decoder_seek_to_pcm_frame(&maDec, 0);
                        wsola.reset();
                        srcFramesCursor = 0;
                        stream->currentPosMs.store(0, std::memory_order_relaxed);
                        continue;
                    }
                    break;
                }

                srcFramesCursor += static_cast<int64_t>(framesRead);
                double curRate = stream->streamRate.load(std::memory_order_relaxed);
                double gain = stream->streamGain.load(std::memory_order_relaxed) * this->volume();

                if (std::fabs(curRate - 1.0) > 0.01) {
                    wsola.pushFrames(decBuf.data(), static_cast<size_t>(framesRead));
                    wsola.process(curRate, false, wsolaOut);
                    if (!wsolaOut.empty() && mixerStream) {
                        mixerStream->setGain(gain);
                        mixerStream->setPaused(false);
                        mixerStream->writePcm(wsolaOut.data(), wsolaOut.size() / kChannels);
                    }
                } else {
                    wsola.reset();
                    if (mixerStream) {
                        mixerStream->setGain(gain);
                        mixerStream->setPaused(false);
                        mixerStream->writePcm(decBuf.data(), static_cast<size_t>(framesRead));
                    }
                }

                int64_t posMs = (srcFramesCursor * 1000LL) / static_cast<int64_t>(kSampleRate);
                stream->currentPosMs.store(posMs, std::memory_order_relaxed);

                int64_t nowMs = monotonicAudioMs();
                if (nowMs - lastUiEmitMs >= 300) {
                    lastUiEmitMs = nowMs;
                    MediaSessionManager::instance().reportImplicitActivity(
                        stream->appId, true, false, "", posMs,
                        stream->durationMs.load(std::memory_order_relaxed), curRate);
                    if (stream->onEvent) {
                        stream->onEvent("timeupdate", stream->uuid, stream->appId, posMs, "");
                    }
                }
            }
            ma_decoder_uninit(&maDec);
        } else if (!handledByMpv && !hadError && !stream->stopRequested.load(std::memory_order_acquire)) {
            // Tier 3: FFmpeg subprocess fallback when media-mpv-v1 is not available
            if (!mixerStream) {
                mixerStream = HostAudioMixer::instance().createInternalStream(stream->appId);
                std::lock_guard<std::mutex> slk(stream->stateMutex);
                stream->mixerStream = mixerStream;
            }
            if (ffmpegBin.empty()) {
                hadError = true;
                errMsg = inlineData ? "unsupported inline audio format"
                                    : "unsupported audio format (ffmpeg not installed)";
            } else {
                int64_t probedDur = probeAudioDurationMsViaFfprobe(ffprobeBin, stream->source);
                if (probedDur > 0) {
                    stream->durationMs.store(probedDur, std::memory_order_relaxed);
                    MediaSessionManager::instance().reportImplicitActivity(
                        stream->appId, true, false, stream->titleHint,
                        passStartMs, probedDur, stream->streamRate.load(std::memory_order_relaxed));
                    if (stream->onEvent) {
                        stream->onEvent("metadata", stream->uuid, stream->appId, probedDur, "");
                    }
                }

                for (;;) {
                    if (stream->stopRequested.load(std::memory_order_acquire)) break;

                    int readFd = -1;
                    double curRate = stream->streamRate.load(std::memory_order_relaxed);
                    pid_t pid = spawnFfmpegDecoder(ffmpegBin, stream->source, passStartMs, curRate, stream->headers, readFd);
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

                    std::vector<uint8_t> pcmBuf(kChunkBytes);
                    uint64_t framesPlayedThisPass = 0;
                    uint64_t totalBytesDecoded = 0;
                    int64_t lastUiEmitMs = monotonicAudioMs();

                    while (!stream->stopRequested.load(std::memory_order_acquire)) {
                        if (waitWhilePaused()) {
                            continue;
                        }

                        size_t fill = 0;
                        while (fill < kChunkBytes && !stream->stopRequested.load(std::memory_order_acquire)) {
                            ssize_t n = read(readFd, pcmBuf.data() + fill, kChunkBytes - fill);
                            if (n > 0) {
                                fill += static_cast<size_t>(n);
                            } else if (n == 0) {
                                break;
                            } else {
                                if (errno == EINTR) continue;
                                break;
                            }
                        }

                        size_t usableBytes = fill - (fill % kBytesPerFrame);
                        if (usableBytes == 0) {
                            break;
                        }
                        totalBytesDecoded += usableBytes;

                        double gain = stream->streamGain.load(std::memory_order_relaxed) * this->volume();
                        size_t framesToWrite = usableBytes / kBytesPerFrame;
                        if (mixerStream) {
                            mixerStream->setGain(gain);
                            mixerStream->setPaused(false);
                            mixerStream->writePcm(reinterpret_cast<const int16_t *>(pcmBuf.data()), framesToWrite);
                        }

                        framesPlayedThisPass += static_cast<uint64_t>(framesToWrite);
                        int64_t mediaElapsedMs = static_cast<int64_t>(
                            std::llround(static_cast<double>(framesPlayedThisPass) * 1000.0 * curRate /
                                         static_cast<double>(kSampleRate)));
                        int64_t posMs = passStartMs + mediaElapsedMs;
                        stream->currentPosMs.store(posMs, std::memory_order_relaxed);

                        int64_t nowMs = monotonicAudioMs();
                        if (nowMs - lastUiEmitMs >= 300) {
                            lastUiEmitMs = nowMs;
                            MediaSessionManager::instance().reportImplicitActivity(
                                stream->appId, true, false, "", posMs,
                                stream->durationMs.load(std::memory_order_relaxed), curRate);
                            if (stream->onEvent) {
                                stream->onEvent("timeupdate", stream->uuid, stream->appId, posMs, "");
                            }
                        }

                        if (fill < kChunkBytes) {
                            break;
                        }
                    }

                    int status = 0;
                    {
                        std::lock_guard<std::mutex> slk(stream->stateMutex);
                        if (stream->pipeFd >= 0) {
                            close(stream->pipeFd);
                            stream->pipeFd = -1;
                        }
                        if (stream->decoderPid > 0 && stream->stopRequested.load(std::memory_order_acquire)) {
                            kill(stream->decoderPid, SIGKILL);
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
                    if (hadError || !stream->loop.load(std::memory_order_relaxed)) {
                        break;
                    }
                    passStartMs = 0;
                    stream->currentPosMs.store(0, std::memory_order_relaxed);
                }
            }
        }

        if (mixerStream) {
            mixerStream->close();
        }
        {
            std::lock_guard<std::mutex> slk(stream->stateMutex);
            stream->mixerStream.reset();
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

        if (!wasStopped) {
            MediaSessionManager::instance().reportImplicitActivity(stream->appId, false, false);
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
    std::string appId;
    int64_t posMs = 0;
    int64_t durMs = -1;
    double rate = 1.0;
    {
        std::lock_guard<std::mutex> lk(mMutex);
        if (!mCurrent || mCurrent->finished.load(std::memory_order_acquire)) return false;
        if (!uuid.empty() && mCurrent->uuid != uuid) return false;
        mCurrent->paused.store(true, std::memory_order_release);
        {
            std::lock_guard<std::mutex> slk(mCurrent->stateMutex);
            if (mCurrent->mixerStream) mCurrent->mixerStream->setPaused(true);
        }
        mCurrent->stateCv.notify_all();
        appId = mCurrent->appId;
        posMs = mCurrent->currentPosMs.load(std::memory_order_relaxed);
        durMs = mCurrent->durationMs.load(std::memory_order_relaxed);
        rate = mCurrent->streamRate.load(std::memory_order_relaxed);
    }
    MediaSessionManager::instance().reportImplicitActivity(appId, false, true, "", posMs, durMs > 0 ? durMs : -1, rate);
    return true;
}

bool AudioPlayerEngine::resume(const std::string &uuid) {
    std::string appId;
    int64_t posMs = 0;
    int64_t durMs = -1;
    double rate = 1.0;
    {
        std::lock_guard<std::mutex> lk(mMutex);
        if (!mCurrent || mCurrent->finished.load(std::memory_order_acquire)) return false;
        if (!uuid.empty() && mCurrent->uuid != uuid) return false;
        mCurrent->paused.store(false, std::memory_order_release);
        {
            std::lock_guard<std::mutex> slk(mCurrent->stateMutex);
            if (mCurrent->mixerStream) mCurrent->mixerStream->setPaused(false);
        }
        mCurrent->stateCv.notify_all();
        appId = mCurrent->appId;
        posMs = mCurrent->currentPosMs.load(std::memory_order_relaxed);
        durMs = mCurrent->durationMs.load(std::memory_order_relaxed);
        rate = mCurrent->streamRate.load(std::memory_order_relaxed);
    }
    MediaSessionManager::instance().reportImplicitActivity(appId, true, false, "", posMs, durMs > 0 ? durMs : -1, rate);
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
    int64_t clampedPos = std::max<int64_t>(0, positionMs);
    {
        std::lock_guard<std::mutex> lk(mMutex);
        if (!mCurrent || mCurrent->finished.load(std::memory_order_acquire)) return false;
        if (!uuid.empty() && mCurrent->uuid != uuid) return false;
        if (mCurrent->inProcessDecoder.load(std::memory_order_acquire)) {
            int64_t dur = mCurrent->durationMs.load(std::memory_order_relaxed);
            if (dur > 0 && clampedPos > dur) clampedPos = dur;
            mCurrent->pendingSeekMs.store(clampedPos, std::memory_order_release);
            mCurrent->currentPosMs.store(clampedPos, std::memory_order_relaxed);
            mCurrent->stateCv.notify_all();
            return true;
        }
        appId = mCurrent->appId;
        src = mCurrent->source;
        rate = mCurrent->streamRate.load(std::memory_order_relaxed);
        gain = mCurrent->streamGain.load(std::memory_order_relaxed);
        loop = mCurrent->loop.load(std::memory_order_relaxed);
        wasPaused = mCurrent->paused.load(std::memory_order_acquire);
        cb = mCurrent->onEvent;
    }
    bool ok = play(appId, src, clampedPos, rate, gain, loop, dummyUuid, dummyErr, std::move(cb));
    if (ok && wasPaused) {
        pause(dummyUuid);
    }
    return ok;
}

bool AudioPlayerEngine::setRate(double rate, const std::string &uuid) {
    double clampedRate = (std::isfinite(rate) && rate > 0.05) ? std::clamp(rate, 0.25, 4.0) : 1.0;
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
        if (std::fabs(mCurrent->streamRate.load(std::memory_order_relaxed) - clampedRate) < 0.01) return true;
        if (mCurrent->inProcessDecoder.load(std::memory_order_acquire)) {
            mCurrent->streamRate.store(clampedRate, std::memory_order_relaxed);
            return true;
        }
        appId = mCurrent->appId;
        src = mCurrent->source;
        pos = mCurrent->currentPosMs.load(std::memory_order_relaxed);
        gain = mCurrent->streamGain.load(std::memory_order_relaxed);
        loop = mCurrent->loop.load(std::memory_order_relaxed);
        wasPaused = mCurrent->paused.load(std::memory_order_acquire);
        cb = mCurrent->onEvent;
    }
    bool ok = play(appId, src, pos, clampedRate, gain, loop, dummyUuid, dummyErr, std::move(cb));
    if (ok && wasPaused) {
        pause(dummyUuid);
    }
    return ok;
}

bool AudioPlayerEngine::setLoop(bool loop, const std::string &uuid) {
    std::lock_guard<std::mutex> lk(mMutex);
    if (!mCurrent || mCurrent->finished.load(std::memory_order_acquire)) return false;
    if (!uuid.empty() && mCurrent->uuid != uuid) return false;
    mCurrent->loop.store(loop, std::memory_order_relaxed);
    return true;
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
        st.loop = mCurrent->loop.load(std::memory_order_relaxed);
        st.uuid = mCurrent->uuid;
        st.appId = mCurrent->appId;
        st.source = isDataAudioUri(mCurrent->source) ? std::string("data:audio/*") : mCurrent->source;
        st.positionMs = mCurrent->currentPosMs.load(std::memory_order_relaxed);
        st.durationMs = mCurrent->durationMs.load(std::memory_order_relaxed);
        st.rate = mCurrent->streamRate.load(std::memory_order_relaxed);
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
