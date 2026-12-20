// SPDX-License-Identifier: MIT
#include "dom_internal.h"
#include "openfalcon/dom_bridge.h"
#include "openfalcon/font_manager.h"
#include "openfalcon/host_audio_mixer.h"
#include "openfalcon/mpv_addon_runner.h"
#include "openfalcon/platform_config.h"
#include "openfalcon/renderer.h"
#include "openfalcon/system_jsapis.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <fcntl.h>
#include <fstream>
#include <sstream>
#include <memory>
#include <mutex>
#include <poll.h>
#include <signal.h>
#include <string>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>
#include <vector>

namespace openfalcon {
using dom_internal::bridgeMonotonicMs;
using dom_internal::drainPendingMicrotasks;

// ---------------------------------------------------------------------------
// FFmpeg + HostAudioMixer backed <video> element implementation
// ---------------------------------------------------------------------------
struct PendingVideoEvent {
    std::string type;
    int state = 0;
    int duration = 0;
    int position = 0;
    int bufferPercent = 100;
    int width = 0;
    int height = 0;
    int code = 0;
    std::string msg;
};

struct VideoPlayerState : public std::enable_shared_from_this<VideoPlayerState> {
    std::mutex mtx;
    std::condition_variable pauseCv;
    std::atomic<bool> stopRequested{false};
    std::atomic<bool> pausedAtomic{false};
    std::atomic<uint64_t> runGen{0};
    std::thread worker;

    pid_t videoPid = -1;
    pid_t audioPid = -1;

    bool playing = false;
    bool paused = false;
    bool loop = false;
    bool muted = false;
    double volume = 1.0;
    double rate = 1.0;
    double curPosSec = 0.0;
    double durationSec = 0.0;
    int outW = 480;
    int outH = 266;
    int srcW = 0;
    int srcH = 0;
    std::string activeSrc;
    std::string lastStartedSrc;
    std::string appId;
    std::string titleHint;
    std::vector<std::pair<std::string, std::string>> headers;

    std::shared_ptr<HostAudioMixer::InternalStream> mixerStream;
    std::shared_ptr<MpvWorkerSession> mpvSession;

    std::vector<uint8_t> frontBgra;
    int frontW = 0;
    int frontH = 0;
    uint64_t pendingFrameSeq = 0;
    uint64_t appliedFrameSeq = 0;

    std::vector<PendingVideoEvent> events;
    bool uiSyncScheduled = false;

    JQuick::sp<JQuick::Looper> looper;
    JSContext *ctx = nullptr;
    uint64_t ctxGen = 0;
    int nodeId = 0;
};

namespace {

std::string resolveVideoMediaBinary(const char *name) {
    if (!name || !*name) return {};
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

std::string extractVideoTitleHint(const std::string &src) {
    if (src.empty()) return {};
    size_t q = src.find('?');
    std::string clean = (q == std::string::npos) ? src : src.substr(0, q);
    size_t sl = clean.rfind('/');
    return (sl == std::string::npos) ? clean : clean.substr(sl + 1);
}

bool spawnMediaChild(const std::vector<std::string> &args,
                     int captureFd,
                     pid_t &outPid,
                     int &outReadFd) {
    outPid = -1;
    outReadFd = -1;
    if (args.empty()) return false;

    int fds[2] = {-1, -1};
    if (captureFd > 0) {
#ifdef __linux__
        if (::pipe2(fds, O_CLOEXEC) != 0) return false;
#else
        if (::pipe(fds) != 0) return false;
#endif
    }

    pid_t pid = ::fork();
    if (pid < 0) {
        if (captureFd > 0) {
            ::close(fds[0]);
            ::close(fds[1]);
        }
        return false;
    }

    if (pid == 0) {
        (void)::setpgid(0, 0);
        (void)::prctl(PR_SET_PDEATHSIG, SIGTERM);
        if (const char *ldp = ::getenv("LD_LIBRARY_PATH")) {
            if (std::strstr(ldp, "compat32") != nullptr) {
                ::unsetenv("LD_LIBRARY_PATH");
            }
        }
        int devNull = ::open("/dev/null", O_RDWR);
        if (devNull >= 0) {
            ::dup2(devNull, STDIN_FILENO);
            if (captureFd != STDOUT_FILENO) ::dup2(devNull, STDOUT_FILENO);
            ::dup2(devNull, STDERR_FILENO);
            if (devNull > 2) ::close(devNull);
        }
        if (captureFd > 0) {
            if (fds[1] != captureFd) {
                ::dup2(fds[1], captureFd);
                ::close(fds[1]);
            }
            int fl = ::fcntl(captureFd, F_GETFD);
            if (fl >= 0) {
                (void)::fcntl(captureFd, F_SETFD, fl & ~FD_CLOEXEC);
            }
            if (fds[0] != captureFd) {
                ::close(fds[0]);
            }
        }
        for (int fd = 3; fd < 256; ++fd) {
            if (fd != captureFd) ::close(fd);
        }
        std::vector<char *> cArgs;
        cArgs.reserve(args.size() + 1);
        for (const auto &a : args) {
            cArgs.push_back(const_cast<char *>(a.c_str()));
        }
        cArgs.push_back(nullptr);
        ::execv(cArgs[0], cArgs.data());
        _exit(127);
    }

    if (captureFd > 0) {
        ::close(fds[1]);
        outReadFd = fds[0];
    }
    outPid = pid;
    return true;
}

void killAndReapPid(pid_t pid) {
    if (pid <= 0) return;
    ::kill(-pid, SIGTERM);
    ::kill(pid, SIGTERM);
    for (int i = 0; i < 4; ++i) {
        int st = 0;
        pid_t r = ::waitpid(pid, &st, WNOHANG);
        if (r == pid || (r < 0 && errno == ECHILD)) return;
        ::usleep(15000);
    }
    ::kill(-pid, SIGKILL);
    ::kill(pid, SIGKILL);
    int st = 0;
    while (::waitpid(pid, &st, 0) < 0 && errno == EINTR) {}
}

class VideoUiSyncTask : public JQuick::Task {
public:
    explicit VideoUiSyncTask(std::shared_ptr<VideoPlayerState> st) : mState(std::move(st)) {}

    void run() override {
        if (!mState) return;
        JSContext *ctx = nullptr;
        uint64_t ctxGen = 0;
        int nodeId = 0;
        std::vector<PendingVideoEvent> evs;
        std::vector<uint8_t> frameCopy;
        int fw = 0, fh = 0;
        bool hasFrame = false;

        {
            std::lock_guard<std::mutex> lk(mState->mtx);
            mState->uiSyncScheduled = false;
            ctx = mState->ctx;
            ctxGen = mState->ctxGen;
            nodeId = mState->nodeId;
            evs.swap(mState->events);
            if (mState->pendingFrameSeq != mState->appliedFrameSeq &&
                !mState->frontBgra.empty() && mState->frontW > 0 && mState->frontH > 0) {
                frameCopy.swap(mState->frontBgra);
                fw = mState->frontW;
                fh = mState->frontH;
                mState->appliedFrameSeq = mState->pendingFrameSeq;
                hasFrame = true;
            }
        }

        DomBridge *bridge = DomBridge::fromContext(ctx);
        if (!bridge || bridge->contextGeneration() != ctxGen) return;
        DomNode *n = bridge->getNode(nodeId);
        if (!n) return;

        if (hasFrame && fw > 0 && fh > 0) {
            if (!n->canvasSurface ||
                cairo_image_surface_get_width(n->canvasSurface) != fw ||
                cairo_image_surface_get_height(n->canvasSurface) != fh) {
                if (n->canvasSurface) cairo_surface_destroy(n->canvasSurface);
                n->canvasSurface = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, fw, fh);
            }
            if (n->canvasSurface) {
                cairo_surface_flush(n->canvasSurface);
                uint8_t *dst = cairo_image_surface_get_data(n->canvasSurface);
                const int dstStride = cairo_image_surface_get_stride(n->canvasSurface);
                const size_t rowBytes = static_cast<size_t>(fw) * 4ULL;
                if (dst && frameCopy.size() >= rowBytes * static_cast<size_t>(fh)) {
                    for (int row = 0; row < fh; ++row) {
                        std::memcpy(dst + static_cast<size_t>(row) * static_cast<size_t>(dstStride),
                                    frameCopy.data() + static_cast<size_t>(row) * rowBytes,
                                    rowBytes);
                    }
                    cairo_surface_mark_dirty(n->canvasSurface);
                    ++n->canvasGen;
                    bridge->markWindowDirty();
                }
            }
        }

        for (const auto &ev : evs) {
            if (DomBridge::fromContext(ctx) != bridge || bridge->contextGeneration() != ctxGen) {
                break;
            }
            if (!bridge->getNode(nodeId)) break;
            JSValue extra = JS_NewObject(ctx);
            if (ev.type == "state") {
                JS_SetPropertyStr(ctx, extra, "state", JS_NewInt32(ctx, ev.state));
            } else if (ev.type == "info" || ev.type == "loadedmetadata") {
                JS_SetPropertyStr(ctx, extra, "duration", JS_NewInt32(ctx, ev.duration));
                JS_SetPropertyStr(ctx, extra, "width", JS_NewInt32(ctx, ev.width));
                JS_SetPropertyStr(ctx, extra, "height", JS_NewInt32(ctx, ev.height));
            } else if (ev.type == "position" || ev.type == "timeupdate") {
                JS_SetPropertyStr(ctx, extra, "position", JS_NewInt32(ctx, ev.position));
            } else if (ev.type == "bufferPercent") {
                JS_SetPropertyStr(ctx, extra, "bufferPercent", JS_NewInt32(ctx, ev.bufferPercent));
            } else if (ev.type == "error") {
                JS_SetPropertyStr(ctx, extra, "code", JS_NewInt32(ctx, ev.code));
                JS_SetPropertyStr(ctx, extra, "msg", JS_NewString(ctx, ev.msg.c_str()));
            }
            bridge->emitDomEvent(nodeId, ev.type.c_str(), 0.0f, 0.0f, false, extra);
        }
        if (!evs.empty()) {
            drainPendingMicrotasks(ctx);
        }
    }

private:
    std::shared_ptr<VideoPlayerState> mState;
};

void enqueueVideoUiSyncLocked(const std::shared_ptr<VideoPlayerState> &st) {
    if (st->uiSyncScheduled || !st->looper.get()) return;
    st->uiSyncScheduled = true;
    st->looper->enqueueAt(new VideoUiSyncTask(st), jquick_get_current_time(), 0);
}

void pushVideoEvent(const std::shared_ptr<VideoPlayerState> &st, PendingVideoEvent ev) {
    std::lock_guard<std::mutex> lk(st->mtx);
    st->events.push_back(std::move(ev));
    enqueueVideoUiSyncLocked(st);
}

std::string buildAudioTempoFilter(double rate) {
    std::string af = "aresample=48000";
    double r = std::clamp(rate, 0.25, 4.0);
    if (std::fabs(r - 1.0) > 0.01) {
        while (r < 0.5) {
            af += ",atempo=0.5";
            r *= 2.0;
        }
        while (r > 2.0) {
            af += ",atempo=2.0";
            r *= 0.5;
        }
        if (std::fabs(r - 1.0) > 0.005) {
            char buf[32];
            std::snprintf(buf, sizeof(buf), ",atempo=%.4f", r);
            af += buf;
        }
    }
    return af;
}

bool probeMediaStream(const std::shared_ptr<VideoPlayerState> &st,
                      uint64_t myGen,
                      const std::string &ffprobeBin,
                      const std::string &src,
                      double &outDurationSec,
                      int &outW,
                      int &outH,
                      bool &outHasAudio,
                      std::string &outVideoCodec) {
    outDurationSec = 0.0;
    outW = 0;
    outH = 0;
    outHasAudio = false;
    outVideoCodec.clear();
    if (ffprobeBin.empty()) return false;

    std::vector<std::string> args = {
        ffprobeBin, "-v", "error",
        "-rw_timeout", "8000000",
        "-show_entries", "format=duration",
        "-show_entries", "stream=codec_type,codec_name,width,height",
        "-of", "default=noprint_wrappers=1",
        src
    };
    pid_t pid = -1;
    int rfd = -1;
    if (!spawnMediaChild(args, STDOUT_FILENO, pid, rfd)) return false;

    std::string output;
    char buf[1024];
    for (;;) {
        if (st->stopRequested.load(std::memory_order_acquire) ||
            st->runGen.load(std::memory_order_acquire) != myGen) {
            break;
        }
        struct pollfd pfd{rfd, POLLIN, 0};
        int pr = ::poll(&pfd, 1, 100);
        if (pr < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (pr == 0) continue;
        ssize_t n = ::read(rfd, buf, sizeof(buf));
        if (n <= 0) break;
        output.append(buf, static_cast<size_t>(n));
        if (output.size() > 32768) break;
    }
    ::close(rfd);
    killAndReapPid(pid);

    if (output.empty()) return false;
    std::istringstream iss(output);
    std::string line;
    bool sawVideo = false;
    bool inVideoStream = false;
    std::string pendingCodec;
    while (std::getline(iss, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.rfind("codec_name=", 0) == 0) {
            pendingCodec = line.substr(11);
            if (inVideoStream && outVideoCodec.empty()) {
                outVideoCodec = pendingCodec;
            }
        } else if (line == "codec_type=audio") {
            inVideoStream = false;
            outHasAudio = true;
            pendingCodec.clear();
        } else if (line == "codec_type=video") {
            sawVideo = true;
            inVideoStream = true;
            if (outVideoCodec.empty() && !pendingCodec.empty()) {
                outVideoCodec = pendingCodec;
            }
        } else if (line.rfind("width=", 0) == 0 && outW <= 0) {
            outW = std::atoi(line.c_str() + 6);
        } else if (line.rfind("height=", 0) == 0 && outH <= 0) {
            outH = std::atoi(line.c_str() + 7);
        } else if (line.rfind("duration=", 0) == 0) {
            double d = std::strtod(line.c_str() + 9, nullptr);
            if (std::isfinite(d) && d > 0.0) outDurationSec = d;
        }
    }
    return sawVideo || outHasAudio || outDurationSec > 0.0;
}

std::string mapSafeSoftwareVideoDecoder(const std::string &codecName) {
    if (codecName == "h264" || codecName == "hevc" ||
        codecName == "vp8" || codecName == "vp9") {
        return codecName;
    }
    return {};
}

bool runMpvVideoWorker(const std::shared_ptr<VideoPlayerState> &st,
                       uint64_t myGen,
                       const std::string &src,
                       double startPosSec,
                       double rate,
                       int targetW,
                       int targetH) {
    auto aborted = [&]() -> bool {
        return st->stopRequested.load(std::memory_order_acquire) ||
               st->runGen.load(std::memory_order_acquire) != myGen;
    };

    bool initLoop = false;
    bool initMuted = false;
    double initVol = 1.0;
    std::vector<std::pair<std::string, std::string>> initHeaders;
    {
        std::lock_guard<std::mutex> lk(st->mtx);
        initLoop = st->loop;
        initMuted = st->muted;
        initVol = st->volume;
        initHeaders = st->headers;
    }

    auto mpv = std::make_shared<MpvWorkerSession>();
    if (!mpv->start(st->appId, targetW, targetH, initHeaders)) {
        return false;
    }
    if (aborted()) {
        mpv->stop();
        return true;
    }
    {
        std::lock_guard<std::mutex> lk(st->mtx);
        st->mpvSession = mpv;
    }

    const double effRate = std::clamp(rate, 0.25, 4.0);
    if (!mpv->load(src, startPosSec, initLoop, effRate, initVol, initMuted)) {
        std::lock_guard<std::mutex> lk(st->mtx);
        if (st->mpvSession == mpv) st->mpvSession.reset();
        mpv->stop();
        return false;
    }

    int ctrlFd = mpv->ctrlFd();
    int fl = ::fcntl(ctrlFd, F_GETFL, 0);
    if (fl >= 0) {
        (void)::fcntl(ctrlFd, F_SETFL, fl | O_NONBLOCK);
    }

    uint64_t lastFrameSeq = 0;
    uint64_t frameCountTotal = 0;
    int lastReportedPos = static_cast<int>(startPosSec);
    double prevPosSec = startPosSec;
    double curDurSec = 0.0;
    int64_t durMs = -1;
    bool eofClean = false;
    bool workerDone = false;
    std::string errMsg;
    std::string lineAcc;
    std::vector<uint8_t> frameBuf;
    char rbuf[2048];

    auto processLine = [&](const std::string &line) {
        if (line.empty()) return;
        if (line.rfind("META ", 0) == 0) {
            double d = 0.0;
            int w = 0, h = 0;
            if (std::sscanf(line.c_str() + 5, "%lf %d %d", &d, &w, &h) >= 1) {
                if (d > 0.0) {
                    curDurSec = d;
                    durMs = static_cast<int64_t>(std::llround(d * 1000.0));
                }
                int durInt = (curDurSec > 0.0) ? static_cast<int>(std::llround(curDurSec)) : 0;
                {
                    std::lock_guard<std::mutex> lk(st->mtx);
                    if (durInt > 0) st->durationSec = curDurSec;
                    if (w > 0) st->srcW = w;
                    if (h > 0) st->srcH = h;
                }
                if (durInt > 0 || w > 0) {
                    for (const char *evN : {"info", "loadedmetadata"}) {
                        PendingVideoEvent infoEv;
                        infoEv.type = evN;
                        infoEv.duration = durInt;
                        infoEv.width = (w > 0) ? w : targetW;
                        infoEv.height = (h > 0) ? h : targetH;
                        pushVideoEvent(st, std::move(infoEv));
                    }
                    double curRateNow = effRate;
                    double curPosNow = startPosSec;
                    bool isPausedNow = false;
                    {
                        std::lock_guard<std::mutex> lk(st->mtx);
                        curRateNow = st->rate;
                        curPosNow = st->curPosSec;
                        isPausedNow = st->paused;
                    }
                    MediaSessionManager::instance().reportImplicitActivity(
                        st->appId, !isPausedNow, isPausedNow, st->titleHint,
                        static_cast<int64_t>(std::llround(curPosNow * 1000.0)), durMs, curRateNow);
                }
            }
            return;
        }
        if (line.rfind("FRAME ", 0) == 0) {
            int fw = 0, fh = 0;
            if (!mpv->copyLatestVideoFrame(lastFrameSeq, frameBuf, fw, fh) ||
                fw != targetW || fh != targetH) {
                return;
            }
            bool reportFirst = false;
            double posForSession = 0.0;
            double rateForSession = effRate;
            {
                std::lock_guard<std::mutex> lk(st->mtx);
                st->frontBgra.swap(frameBuf);
                st->frontW = fw;
                st->frontH = fh;
                ++st->pendingFrameSeq;
                posForSession = st->curPosSec;
                rateForSession = st->rate;
                if (frameCountTotal == 0) {
                    const int curSecInt = static_cast<int>(posForSession);
                    PendingVideoEvent bufEv;
                    bufEv.type = "bufferPercent";
                    bufEv.bufferPercent = 100;
                    st->events.push_back(std::move(bufEv));

                    PendingVideoEvent stEv;
                    stEv.type = "state";
                    stEv.state = 4; // PLAYING
                    st->events.push_back(std::move(stEv));

                    for (const char *evN : {"resumed", "play"}) {
                        PendingVideoEvent pEv;
                        pEv.type = evN;
                        st->events.push_back(std::move(pEv));
                    }
                    for (const char *evN : {"position", "timeupdate"}) {
                        PendingVideoEvent posEv;
                        posEv.type = evN;
                        posEv.position = curSecInt;
                        st->events.push_back(std::move(posEv));
                    }
                    lastReportedPos = curSecInt;
                    reportFirst = true;
                }
                enqueueVideoUiSyncLocked(st);
            }
            ++frameCountTotal;
            if (reportFirst) {
                MediaSessionManager::instance().reportImplicitActivity(
                    st->appId, true, false, st->titleHint,
                    static_cast<int64_t>(std::llround(posForSession * 1000.0)), durMs, rateForSession);
            }
            return;
        }
        if (line.rfind("POS ", 0) == 0) {
            double posSec = std::strtod(line.c_str() + 4, nullptr);
            if (!std::isfinite(posSec) || posSec < 0.0) posSec = 0.0;
            const int curSecInt = static_cast<int>(posSec);
            const bool wrapped = (posSec + 0.5 < prevPosSec);
            prevPosSec = posSec;
            bool shouldReport = false;
            bool isPausedNow = false;
            double rateNow = effRate;
            {
                std::lock_guard<std::mutex> lk(st->mtx);
                st->curPosSec = posSec;
                isPausedNow = st->paused;
                rateNow = st->rate;
                if (frameCountTotal > 0 && (wrapped || curSecInt != lastReportedPos)) {
                    for (const char *evN : {"position", "timeupdate"}) {
                        PendingVideoEvent posEv;
                        posEv.type = evN;
                        posEv.position = curSecInt;
                        st->events.push_back(std::move(posEv));
                    }
                    lastReportedPos = curSecInt;
                    shouldReport = true;
                    enqueueVideoUiSyncLocked(st);
                }
            }
            if (shouldReport && !isPausedNow) {
                MediaSessionManager::instance().reportImplicitActivity(
                    st->appId, true, false, st->titleHint,
                    static_cast<int64_t>(std::llround(posSec * 1000.0)), durMs, rateNow);
            }
            return;
        }
        if (line == "EOF") {
            eofClean = true;
            workerDone = true;
            return;
        }
        if (line.rfind("ERR ", 0) == 0) {
            errMsg = line.substr(4);
            workerDone = true;
            return;
        }
    };

    while (!aborted() && !workerDone) {
        struct pollfd pfd{ctrlFd, POLLIN, 0};
        int pr = ::poll(&pfd, 1, 100);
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
                        processLine(one);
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

    {
        std::lock_guard<std::mutex> lk(st->mtx);
        if (st->mpvSession == mpv) st->mpvSession.reset();
    }
    mpv->stop();

    if (frameCountTotal == 0 && !aborted() &&
        errMsg.rfind("dlopen libmpv failed", 0) == 0) {
        return false;
    }

    {
        std::lock_guard<std::mutex> lk(st->mtx);
        if (!aborted()) {
            st->playing = false;
            st->paused = false;
            st->pausedAtomic.store(false, std::memory_order_release);
        }
    }
    if (aborted()) return true;

    MediaSessionManager::instance().reportImplicitActivity(st->appId, false, false);
    if (frameCountTotal > 0 && eofClean) {
        PendingVideoEvent stEv;
        stEv.type = "state";
        stEv.state = 1; // NULL / finished
        pushVideoEvent(st, std::move(stEv));
        for (const char *evN : {"complete", "ended"}) {
            PendingVideoEvent cmpEv;
            cmpEv.type = evN;
            pushVideoEvent(st, std::move(cmpEv));
        }
    } else if (frameCountTotal == 0) {
        PendingVideoEvent errEv;
        errEv.type = "error";
        errEv.code = -1;
        errEv.msg = !errMsg.empty() ? errMsg : "mpv produced no video frames";
        pushVideoEvent(st, std::move(errEv));
    }
    return true;
}

void runVideoWorker(std::shared_ptr<VideoPlayerState> st,
                    uint64_t myGen,
                    std::string src,
                    double startPosSec,
                    double rate,
                    int targetW,
                    int targetH) {
    auto aborted = [&]() -> bool {
        return st->stopRequested.load(std::memory_order_acquire) ||
               st->runGen.load(std::memory_order_acquire) != myGen;
    };

    if (isLowRamVideoConstrainedDevice()) {
        PendingVideoEvent errEv;
        errEv.type = "error";
        errEv.code = -2;
        errEv.msg = "video playback disabled on <256MB low-RAM device";
        pushVideoEvent(st, std::move(errEv));
        return;
    }

    if (isMpvWorkerAvailable() &&
        runMpvVideoWorker(st, myGen, src, startPosSec, rate, targetW, targetH)) {
        return;
    }
    if (aborted()) return;

    const std::string ffmpegBin = resolveVideoMediaBinary("ffmpeg");
    const std::string ffprobeBin = resolveVideoMediaBinary("ffprobe");
    if (ffmpegBin.empty()) {
        PendingVideoEvent errEv;
        errEv.type = "error";
        errEv.code = -1;
        errEv.msg = "ffmpeg not found for <video> decoding";
        pushVideoEvent(st, std::move(errEv));
        return;
    }

    double probedDur = 0.0;
    int probedW = 0, probedH = 0;
    bool hasAudio = false;
    std::string probedVideoCodec;
    (void)probeMediaStream(st, myGen, ffprobeBin, src, probedDur, probedW, probedH, hasAudio, probedVideoCodec);
    if (aborted()) return;
    const std::string swVideoDec = mapSafeSoftwareVideoDecoder(probedVideoCodec);

    int durInt = (probedDur > 0.0) ? static_cast<int>(std::llround(probedDur)) : 0;
    int64_t durMs = (probedDur > 0.0) ? static_cast<int64_t>(std::llround(probedDur * 1000.0)) : -1;
    {
        std::lock_guard<std::mutex> lk(st->mtx);
        if (durInt > 0) st->durationSec = probedDur;
        if (probedW > 0) st->srcW = probedW;
        if (probedH > 0) st->srcH = probedH;
    }
    if (durInt > 0 || probedW > 0) {
        for (const char *evN : {"info", "loadedmetadata"}) {
            PendingVideoEvent infoEv;
            infoEv.type = evN;
            infoEv.duration = durInt;
            infoEv.width = (probedW > 0) ? probedW : targetW;
            infoEv.height = (probedH > 0) ? probedH : targetH;
            pushVideoEvent(st, std::move(infoEv));
        }
        MediaSessionManager::instance().reportImplicitActivity(
            st->appId, true, false, st->titleHint,
            static_cast<int64_t>(std::llround(startPosSec * 1000.0)), durMs, rate);
    }

    constexpr double kFps = 24.0;
    const double effRate = std::clamp(rate, 0.5, 2.0);
    const std::string vfFilter =
        "fps=24,scale=" + std::to_string(targetW) + ":" + std::to_string(targetH) +
        ":force_original_aspect_ratio=decrease,pad=" +
        std::to_string(targetW) + ":" + std::to_string(targetH) +
        ":(ow-iw)/2:(oh-ih)/2:black";

    auto mixerStream = HostAudioMixer::instance().createInternalStream(st->appId);
    {
        std::lock_guard<std::mutex> lk(st->mtx);
        st->mixerStream = mixerStream;
        if (mixerStream) {
            mixerStream->setGain(st->muted ? 0.0 : st->volume);
            mixerStream->setPaused(st->paused);
        }
    }

    double passStartSec = startPosSec;
    uint64_t frameCountTotal = 0;
    bool eofClean = false;

    for (;;) {
        if (aborted()) break;
        eofClean = false;

        std::vector<std::string> vArgs = {
            ffmpegBin, "-nostdin", "-hide_banner", "-loglevel", "error"
        };
        if (passStartSec > 0.1) {
            char ssBuf[32];
            std::snprintf(ssBuf, sizeof(ssBuf), "%.3f", passStartSec);
            vArgs.emplace_back("-ss");
            vArgs.emplace_back(ssBuf);
        }
        if (!swVideoDec.empty()) {
            vArgs.emplace_back("-threads");
            vArgs.emplace_back("2");
            vArgs.emplace_back("-c:v");
            vArgs.push_back(swVideoDec);
        }
        vArgs.emplace_back("-i");
        vArgs.push_back(src);
        vArgs.emplace_back("-an");
        vArgs.emplace_back("-vf");
        vArgs.push_back(vfFilter);
        vArgs.emplace_back("-f");
        vArgs.emplace_back("rawvideo");
        vArgs.emplace_back("-pix_fmt");
        vArgs.emplace_back("bgra");
        vArgs.emplace_back("pipe:3");

        pid_t vPid = -1;
        int vFd = -1;
        if (!spawnMediaChild(vArgs, 3, vPid, vFd)) {
            PendingVideoEvent errEv;
            errEv.type = "error";
            errEv.code = -1;
            errEv.msg = "ffmpeg spawn failed";
            pushVideoEvent(st, std::move(errEv));
            break;
        }

        pid_t aPid = -1;
        int aFd = -1;
        std::thread audioThread;
        if (hasAudio && mixerStream && !aborted()) {
            std::vector<std::string> aArgs = {
                ffmpegBin, "-nostdin", "-hide_banner", "-loglevel", "error"
            };
            if (passStartSec > 0.1) {
                char ssBuf[32];
                std::snprintf(ssBuf, sizeof(ssBuf), "%.3f", passStartSec);
                aArgs.emplace_back("-ss");
                aArgs.emplace_back(ssBuf);
            }
            if (!swVideoDec.empty()) {
                aArgs.emplace_back("-c:v");
                aArgs.push_back(swVideoDec);
            }
            aArgs.emplace_back("-i");
            aArgs.push_back(src);
            aArgs.emplace_back("-vn");
            aArgs.emplace_back("-af");
            aArgs.push_back(buildAudioTempoFilter(effRate));
            aArgs.emplace_back("-ac");
            aArgs.emplace_back("2");
            aArgs.emplace_back("-ar");
            aArgs.emplace_back("48000");
            aArgs.emplace_back("-f");
            aArgs.emplace_back("s16le");
            aArgs.emplace_back("-acodec");
            aArgs.emplace_back("pcm_s16le");
            aArgs.emplace_back("pipe:3");
            if (spawnMediaChild(aArgs, 3, aPid, aFd) && aFd >= 0) {
                audioThread = std::thread([st, mixerStream, aFd, myGen]() {
                    constexpr size_t kAudFrames = 1024;
                    constexpr size_t kAudBytes = kAudFrames * 2 * sizeof(int16_t);
                    std::vector<uint8_t> buf(kAudBytes);
                    for (;;) {
                        if (st->stopRequested.load(std::memory_order_acquire) ||
                            st->runGen.load(std::memory_order_acquire) != myGen) {
                            break;
                        }
                        if (st->pausedAtomic.load(std::memory_order_acquire)) {
                            std::unique_lock<std::mutex> lk(st->mtx);
                            st->pauseCv.wait_for(lk, std::chrono::milliseconds(150), [&]() {
                                return st->stopRequested.load(std::memory_order_acquire) ||
                                       st->runGen.load(std::memory_order_acquire) != myGen ||
                                       !st->pausedAtomic.load(std::memory_order_acquire);
                            });
                            continue;
                        }
                        size_t fill = 0;
                        while (fill < kAudBytes &&
                               !st->stopRequested.load(std::memory_order_acquire) &&
                               st->runGen.load(std::memory_order_acquire) == myGen) {
                            struct pollfd pfd{aFd, POLLIN, 0};
                            int pr = ::poll(&pfd, 1, 100);
                            if (pr < 0) {
                                if (errno == EINTR) continue;
                                break;
                            }
                            if (pr == 0) {
                                if (st->pausedAtomic.load(std::memory_order_acquire)) break;
                                continue;
                            }
                            ssize_t n = ::read(aFd, buf.data() + fill, kAudBytes - fill);
                            if (n > 0) fill += static_cast<size_t>(n);
                            else if (n == 0) break;
                            else if (errno != EINTR) break;
                        }
                        size_t usable = fill - (fill % (2 * sizeof(int16_t)));
                        if (usable == 0) {
                            if (st->pausedAtomic.load(std::memory_order_acquire)) continue;
                            break;
                        }
                        mixerStream->writePcm(reinterpret_cast<const int16_t *>(buf.data()),
                                              usable / (2 * sizeof(int16_t)));
                        if (fill < kAudBytes && !st->pausedAtomic.load(std::memory_order_acquire)) {
                            break;
                        }
                    }
                    ::close(aFd);
                });
            }
        }

        {
            std::lock_guard<std::mutex> lk(st->mtx);
            if (aborted()) {
                killAndReapPid(vPid);
                killAndReapPid(aPid);
                ::close(vFd);
                if (audioThread.joinable()) audioThread.join();
                break;
            }
            st->videoPid = vPid;
            st->audioPid = aPid;
        }

        const size_t frameBytes = static_cast<size_t>(targetW) * static_cast<size_t>(targetH) * 4ULL;
        std::vector<uint8_t> frameBuf(frameBytes);
        uint64_t frameCountPass = 0;
        int64_t firstFrameMs = 0;
        int64_t pausedAccumMs = 0;
        int lastReportedPos = static_cast<int>(passStartSec);

        while (!aborted()) {
            if (st->pausedAtomic.load(std::memory_order_acquire)) {
                int64_t pStart = bridgeMonotonicMs();
                {
                    std::unique_lock<std::mutex> lk(st->mtx);
                    st->pauseCv.wait_for(lk, std::chrono::milliseconds(150), [&]() {
                        return aborted() || !st->pausedAtomic.load(std::memory_order_acquire);
                    });
                }
                pausedAccumMs += std::max<int64_t>(0, bridgeMonotonicMs() - pStart);
                continue;
            }

            size_t got = 0;
            while (got < frameBytes && !aborted()) {
                if (st->pausedAtomic.load(std::memory_order_acquire)) break;
                struct pollfd pfd{vFd, POLLIN, 0};
                int pr = ::poll(&pfd, 1, 100);
                if (pr < 0) {
                    if (errno == EINTR) continue;
                    break;
                }
                if (pr == 0) continue;
                ssize_t n = ::read(vFd, frameBuf.data() + got, frameBytes - got);
                if (n < 0) {
                    if (errno == EINTR) continue;
                    break;
                }
                if (n == 0) {
                    eofClean = (got == 0);
                    break;
                }
                got += static_cast<size_t>(n);
            }
            if (st->pausedAtomic.load(std::memory_order_acquire) && got < frameBytes) {
                // Drain partial frame after resume or break on abort
                while (got < frameBytes && !aborted()) {
                    if (st->pausedAtomic.load(std::memory_order_acquire)) {
                        int64_t pStart = bridgeMonotonicMs();
                        std::unique_lock<std::mutex> lk(st->mtx);
                        st->pauseCv.wait_for(lk, std::chrono::milliseconds(150), [&]() {
                            return aborted() || !st->pausedAtomic.load(std::memory_order_acquire);
                        });
                        pausedAccumMs += std::max<int64_t>(0, bridgeMonotonicMs() - pStart);
                        continue;
                    }
                    struct pollfd pfd{vFd, POLLIN, 0};
                    int pr = ::poll(&pfd, 1, 100);
                    if (pr <= 0) continue;
                    ssize_t n = ::read(vFd, frameBuf.data() + got, frameBytes - got);
                    if (n <= 0) break;
                    got += static_cast<size_t>(n);
                }
            }
            if (aborted() || got < frameBytes) {
                if (got == 0 && !aborted()) eofClean = true;
                break;
            }

            for (size_t px = 3; px < frameBytes; px += 4) {
                frameBuf[px] = 0xFF;
            }

            const int64_t nowMs = bridgeMonotonicMs();
            if (frameCountPass == 0) {
                firstFrameMs = nowMs - pausedAccumMs;
            } else {
                const int64_t targetMs = firstFrameMs + pausedAccumMs +
                    static_cast<int64_t>((static_cast<double>(frameCountPass) * 1000.0) / (kFps * effRate));
                const int64_t waitMs = targetMs - nowMs;
                if (waitMs > 2 && waitMs < 500) {
                    ::usleep(static_cast<useconds_t>(waitMs * 1000));
                    if (aborted()) break;
                }
            }

            const double curSec = passStartSec + (static_cast<double>(frameCountPass) / kFps);
            const int curSecInt = static_cast<int>(curSec);
            bool shouldReportSession = false;

            {
                std::lock_guard<std::mutex> lk(st->mtx);
                st->frontBgra.swap(frameBuf);
                frameBuf.resize(frameBytes);
                st->frontW = targetW;
                st->frontH = targetH;
                ++st->pendingFrameSeq;
                st->curPosSec = curSec;

                if (frameCountTotal == 0) {
                    PendingVideoEvent bufEv;
                    bufEv.type = "bufferPercent";
                    bufEv.bufferPercent = 100;
                    st->events.push_back(std::move(bufEv));

                    PendingVideoEvent stEv;
                    stEv.type = "state";
                    stEv.state = 4; // PLAYING
                    st->events.push_back(std::move(stEv));

                    for (const char *evN : {"resumed", "play"}) {
                        PendingVideoEvent pEv;
                        pEv.type = evN;
                        st->events.push_back(std::move(pEv));
                    }

                    for (const char *evN : {"position", "timeupdate"}) {
                        PendingVideoEvent posEv;
                        posEv.type = evN;
                        posEv.position = curSecInt;
                        st->events.push_back(std::move(posEv));
                    }
                    lastReportedPos = curSecInt;
                    shouldReportSession = true;
                } else if (curSecInt != lastReportedPos) {
                    for (const char *evN : {"position", "timeupdate"}) {
                        PendingVideoEvent posEv;
                        posEv.type = evN;
                        posEv.position = curSecInt;
                        st->events.push_back(std::move(posEv));
                    }
                    lastReportedPos = curSecInt;
                    shouldReportSession = true;
                }
                enqueueVideoUiSyncLocked(st);
            }
            if (shouldReportSession) {
                MediaSessionManager::instance().reportImplicitActivity(
                    st->appId, true, false, st->titleHint,
                    static_cast<int64_t>(std::llround(curSec * 1000.0)), durMs, effRate);
            }
            ++frameCountPass;
            ++frameCountTotal;
        }

        ::close(vFd);
        pid_t remV = -1, remA = -1;
        {
            std::lock_guard<std::mutex> lk(st->mtx);
            remV = st->videoPid;
            remA = st->audioPid;
            st->videoPid = -1;
            st->audioPid = -1;
        }
        killAndReapPid(remV);
        killAndReapPid(remA);
        if (audioThread.joinable()) audioThread.join();

        bool shouldLoop = false;
        {
            std::lock_guard<std::mutex> lk(st->mtx);
            shouldLoop = st->loop;
        }
        if (aborted() || !eofClean || !shouldLoop || frameCountTotal == 0) {
            break;
        }
        passStartSec = 0.0;
        lastReportedPos = -1;
    }

    if (mixerStream) {
        mixerStream->close();
    }
    {
        std::lock_guard<std::mutex> lk(st->mtx);
        st->mixerStream.reset();
        if (!aborted()) {
            st->playing = false;
            st->paused = false;
            st->pausedAtomic.store(false, std::memory_order_release);
        }
    }

    if (aborted()) return;

    MediaSessionManager::instance().reportImplicitActivity(st->appId, false, false);
    if (frameCountTotal > 0 && eofClean) {
        PendingVideoEvent stEv;
        stEv.type = "state";
        stEv.state = 1; // NULL / finished
        pushVideoEvent(st, std::move(stEv));

        for (const char *evN : {"complete", "ended"}) {
            PendingVideoEvent cmpEv;
            cmpEv.type = evN;
            pushVideoEvent(st, std::move(cmpEv));
        }
    } else if (frameCountTotal == 0) {
        PendingVideoEvent errEv;
        errEv.type = "error";
        errEv.code = -1;
        errEv.msg = "ffmpeg produced no video frames";
        pushVideoEvent(st, std::move(errEv));
    }
}

void haltVideoWorker(const std::shared_ptr<VideoPlayerState> &st) {
    if (!st) return;
    st->stopRequested.store(true, std::memory_order_release);
    st->pausedAtomic.store(false, std::memory_order_release);
    st->runGen.fetch_add(1, std::memory_order_acq_rel);

    pid_t vPid = -1, aPid = -1;
    std::shared_ptr<HostAudioMixer::InternalStream> mStream;
    std::shared_ptr<MpvWorkerSession> mpvSess;
    std::thread toJoin;
    {
        std::lock_guard<std::mutex> lk(st->mtx);
        vPid = st->videoPid;
        aPid = st->audioPid;
        st->videoPid = -1;
        st->audioPid = -1;
        mStream = st->mixerStream;
        mpvSess = std::move(st->mpvSession);
        if (st->worker.joinable()) {
            toJoin = std::move(st->worker);
        }
    }
    st->pauseCv.notify_all();
    if (mpvSess) mpvSess->stop();
    if (mStream) mStream->close();
    killAndReapPid(vPid);
    killAndReapPid(aPid);
    if (toJoin.joinable() && toJoin.get_id() != std::this_thread::get_id()) {
        toJoin.join();
    }
}

std::string resolveVideoSourceUrl(const DomBridge *bridge, const std::string &rawInput) {
    if (rawInput.empty()) return {};
    std::string rawSrc = (rawInput.rfind("bundle://", 0) == 0)
                             ? (std::string("app://") + rawInput.substr(9))
                             : rawInput;
    if (rawSrc.rfind("http://", 0) == 0 || rawSrc.rfind("https://", 0) == 0 ||
        rawSrc.rfind("rtsp://", 0) == 0 || rawSrc.rfind("rtmp://", 0) == 0) {
        return rawSrc;
    }
    if (rawSrc.rfind("file://", 0) == 0) {
        return rawSrc.substr(7);
    }
    if (bridge) {
        bool isVirt = false;
        std::string virt = resolveVirtualUriPath(
            rawSrc, bridge->workspaceDir(), bridge->dataDir(), bridge->appId(), &isVirt, nullptr);
        if (isVirt && !virt.empty()) {
            return virt;
        }
    }
    if (rawSrc[0] == '/') return rawSrc;
    if (rawSrc.rfind("falcon://", 0) == 0) {
        std::string rel = rawSrc.substr(9);
        while (!rel.empty() && rel[0] == '/') rel.erase(0, 1);
        if (bridge && !bridge->workspaceDir().empty()) {
            return bridge->workspaceDir() + "/" + rel;
        }
        return rel;
    }
    if (bridge && !bridge->workspaceDir().empty()) {
        return bridge->workspaceDir() + "/" + rawSrc;
    }
    return rawSrc;
}

} // namespace

void DomBridge::stopVideoPlayer(int nodeId) {
    auto it = mVideoPlayers.find(nodeId);
    if (it == mVideoPlayers.end()) return;
    std::shared_ptr<VideoPlayerState> st = std::move(it->second);
    mVideoPlayers.erase(it);
    haltVideoWorker(st);
    MediaSessionManager::instance().reportImplicitActivity(mAppId, false, false);
}

bool DomBridge::hasActiveVideoPlayer() const {
    for (const auto &kv : mVideoPlayers) {
        if (!kv.second) continue;
        std::lock_guard<std::mutex> lk(kv.second->mtx);
        if (kv.second->playing || kv.second->paused) return true;
    }
    return false;
}

bool DomBridge::isPlayingVideo() const {
    for (const auto &kv : mVideoPlayers) {
        if (!kv.second) continue;
        std::lock_guard<std::mutex> lk(kv.second->mtx);
        if (kv.second->playing && !kv.second->paused) return true;
    }
    return false;
}

bool DomBridge::isVideoNodePlaying(int nodeId) const {
    auto it = mVideoPlayers.find(nodeId);
    if (it == mVideoPlayers.end() || !it->second) return false;
    std::lock_guard<std::mutex> lk(it->second->mtx);
    return it->second->playing;
}

bool DomBridge::dispatchVideoMediaControl(MediaControlAction action, int64_t seekMs) {
    int targetId = -1;
    bool isPaused = false;
    for (const auto &kv : mVideoPlayers) {
        if (!kv.second) continue;
        std::lock_guard<std::mutex> lk(kv.second->mtx);
        if (kv.second->playing || kv.second->paused) {
            targetId = kv.first;
            isPaused = kv.second->paused;
            if (kv.second->playing && !kv.second->paused) break;
        }
    }
    if (targetId < 0) return false;
    switch (action) {
        case MediaControlAction::Play:
            return handleVideoCommand(targetId, "resume", 0.0);
        case MediaControlAction::Pause:
            return handleVideoCommand(targetId, "pause", 0.0);
        case MediaControlAction::Toggle:
            return handleVideoCommand(targetId, isPaused ? "resume" : "pause", 0.0);
        case MediaControlAction::Stop:
            return handleVideoCommand(targetId, "stop", 0.0);
        case MediaControlAction::Seek:
            return handleVideoCommand(targetId, "seekto", static_cast<double>(seekMs) / 1000.0);
        default:
            return false;
    }
}

bool DomBridge::handleVideoCommand(int nodeId, const std::string &cmd, double numArg) {
    DomNode *n = getNode(nodeId);
    if (!n || !mCtx) return false;

    auto &sp = mVideoPlayers[nodeId];
    if (!sp) {
        sp = std::make_shared<VideoPlayerState>();
    }

    auto readBoolAttr = [&](const char *k) -> bool {
        auto it = n->attrs.find(k);
        return it != n->attrs.end() && !it->second.empty() && it->second != "false" && it->second != "0";
    };

    auto startWorkerFrom = [&](const std::string &resolvedSrc, double startSec, double rateVal) {
        haltVideoWorker(sp);

        ensureLayout();
        const auto &prof = activeDeviceProfile();
        int vw = (n->layout.w > 16.0f) ? static_cast<int>(std::lround(n->layout.w))
                                        : ((mWindow && mWindow->logicalWidth() > 0) ? mWindow->logicalWidth()
                                                                                    : prof.screenWidth);
        int vh = (n->layout.h > 16.0f) ? static_cast<int>(std::lround(n->layout.h))
                                        : ((mWindow && mWindow->logicalHeight() > 0) ? mWindow->logicalHeight()
                                                                                     : prof.screenHeight);
        vw = std::clamp((vw + 1) & ~1, 16, 960);
        vh = std::clamp((vh + 1) & ~1, 16, 540);

        bool loopAttr = readBoolAttr("loop");
        bool mutedAttr = readBoolAttr("muted");
        std::vector<std::pair<std::string, std::string>> parsedHeaders;
        if (auto hit = n->attrs.find("headers"); hit != n->attrs.end() && !hit->second.empty()) {
            JSValue hObj = JS_ParseJSON(mCtx, hit->second.c_str(), hit->second.size(), "<video-headers>");
            if (!JS_IsException(hObj) && JS_IsObject(hObj)) {
                JSPropertyEnum *props = nullptr;
                uint32_t propLen = 0;
                if (JS_GetOwnPropertyNames(mCtx, &props, &propLen, hObj, JS_GPN_STRING_MASK | JS_GPN_ENUM_ONLY) == 0 && props) {
                    for (uint32_t pi = 0; pi < propLen; ++pi) {
                        const char *pk = JS_AtomToCString(mCtx, props[pi].atom);
                        if (pk) {
                            JSValue pv = JS_GetProperty(mCtx, hObj, props[pi].atom);
                            const char *pvs = JS_ToCString(mCtx, pv);
                            if (pvs && pvs[0]) {
                                parsedHeaders.emplace_back(pk, pvs);
                            }
                            if (pvs) JS_FreeCString(mCtx, pvs);
                            JS_FreeValue(mCtx, pv);
                            JS_FreeCString(mCtx, pk);
                        }
                        JS_FreeAtom(mCtx, props[pi].atom);
                    }
                    js_free(mCtx, props);
                }
            }
            JS_FreeValue(mCtx, hObj);
        }

        MediaSessionManager::instance().requestAudioFocus(mAppId, AudioFocusType::Gain);

        JQuick::sp<JQuick::Looper> lp = JQuick::getJSLooper(JS_GetRuntime(mCtx));
        uint64_t nextGen = sp->runGen.load(std::memory_order_acquire) + 1;
        {
            std::lock_guard<std::mutex> lk(sp->mtx);
            sp->stopRequested.store(false, std::memory_order_release);
            sp->pausedAtomic.store(false, std::memory_order_release);
            sp->runGen.store(nextGen, std::memory_order_release);
            sp->playing = true;
            sp->paused = false;
            sp->loop = sp->loop || loopAttr;
            sp->muted = sp->muted || mutedAttr;
            sp->rate = rateVal;
            sp->curPosSec = std::max(0.0, startSec);
            sp->outW = vw;
            sp->outH = vh;
            sp->activeSrc = resolvedSrc;
            sp->lastStartedSrc = resolvedSrc;
            sp->appId = mAppId;
            sp->titleHint = extractVideoTitleHint(resolvedSrc);
            sp->headers = std::move(parsedHeaders);
            sp->looper = lp;
            sp->ctx = mCtx;
            sp->ctxGen = mContextGen;
            sp->nodeId = nodeId;
            PendingVideoEvent pendEv;
            pendEv.type = "state";
            pendEv.state = 0; // PENDING
            sp->events.push_back(std::move(pendEv));
            enqueueVideoUiSyncLocked(sp);
            sp->worker = std::thread(runVideoWorker, sp, nextGen, resolvedSrc,
                                     sp->curPosSec, rateVal, vw, vh);
        }
    };

    if (cmd == "setLoop") {
        std::shared_ptr<MpvWorkerSession> mpv;
        bool val = (numArg > 0.5);
        {
            std::lock_guard<std::mutex> lk(sp->mtx);
            sp->loop = val;
            mpv = sp->mpvSession;
        }
        if (mpv) mpv->setLoop(val);
        return true;
    }

    if (cmd == "setMuted") {
        std::shared_ptr<MpvWorkerSession> mpv;
        bool val = (numArg > 0.5);
        {
            std::lock_guard<std::mutex> lk(sp->mtx);
            sp->muted = val;
            if (sp->mixerStream) sp->mixerStream->setGain(sp->muted ? 0.0 : sp->volume);
            mpv = sp->mpvSession;
        }
        if (mpv) mpv->setMuted(val);
        return true;
    }

    if (cmd == "setVolume") {
        double vol = std::isfinite(numArg) ? std::clamp(numArg, 0.0, 1.0) : 1.0;
        std::shared_ptr<MpvWorkerSession> mpv;
        {
            std::lock_guard<std::mutex> lk(sp->mtx);
            sp->volume = vol;
            if (sp->mixerStream) sp->mixerStream->setGain(sp->muted ? 0.0 : sp->volume);
            mpv = sp->mpvSession;
        }
        if (mpv) mpv->setVolume(vol);
        return true;
    }

    if (cmd == "play") {
        std::string rawSrc;
        if (auto it = n->attrs.find("src"); it != n->attrs.end()) rawSrc = it->second;
        std::string resolved = resolveVideoSourceUrl(this, rawSrc);
        if (resolved.empty()) {
            std::lock_guard<std::mutex> lk(sp->mtx);
            sp->looper = JQuick::getJSLooper(JS_GetRuntime(mCtx));
            sp->ctx = mCtx;
            sp->ctxGen = mContextGen;
            sp->nodeId = nodeId;
            PendingVideoEvent errEv;
            errEv.type = "error";
            errEv.code = -1;
            errEv.msg = "empty video src";
            sp->events.push_back(std::move(errEv));
            enqueueVideoUiSyncLocked(sp);
            return false;
        }
        bool sameSrc = false;
        bool wasPausedSame = false;
        bool workerAlive = false;
        double rateVal = 1.0;
        {
            std::lock_guard<std::mutex> lk(sp->mtx);
            sameSrc = (!sp->lastStartedSrc.empty() && sp->lastStartedSrc == resolved);
            wasPausedSame = sameSrc && sp->paused && !sp->playing;
            workerAlive = sp->worker.joinable();
            rateVal = sp->rate;
            if (!sameSrc) {
                sp->durationSec = 0.0;
                PendingVideoEvent rstPos;
                rstPos.type = "position";
                rstPos.position = 0;
                sp->events.push_back(std::move(rstPos));
            }
        }
        if (wasPausedSame && workerAlive && numArg <= 0.0) {
            return handleVideoCommand(nodeId, "resume", 0.0);
        }
        double startPos = sameSrc ? std::max(0.0, numArg) : 0.0;
        startWorkerFrom(resolved, startPos, rateVal);
        return true;
    }

    if (cmd == "pause") {
        int64_t posMs = 0, durMs = -1;
        double rVal = 1.0;
        std::shared_ptr<MpvWorkerSession> mpv;
        {
            std::lock_guard<std::mutex> lk(sp->mtx);
            if (!sp->playing && sp->paused) return true;
            sp->paused = true;
            sp->playing = false;
            sp->pausedAtomic.store(true, std::memory_order_release);
            if (sp->mixerStream) sp->mixerStream->setPaused(true);
            mpv = sp->mpvSession;
            sp->looper = JQuick::getJSLooper(JS_GetRuntime(mCtx));
            sp->ctx = mCtx;
            sp->ctxGen = mContextGen;
            sp->nodeId = nodeId;
            posMs = static_cast<int64_t>(std::llround(sp->curPosSec * 1000.0));
            if (sp->durationSec > 0.0) durMs = static_cast<int64_t>(std::llround(sp->durationSec * 1000.0));
            rVal = sp->rate;
            PendingVideoEvent stEv;
            stEv.type = "state";
            stEv.state = 3; // PAUSE
            sp->events.push_back(std::move(stEv));
            PendingVideoEvent pEv;
            pEv.type = "pause";
            sp->events.push_back(std::move(pEv));
            enqueueVideoUiSyncLocked(sp);
        }
        if (mpv) mpv->setPaused(true);
        sp->pauseCv.notify_all();
        MediaSessionManager::instance().reportImplicitActivity(mAppId, false, true, "", posMs, durMs, rVal);
        return true;
    }

    if (cmd == "resume") {
        std::string rawSrc;
        if (auto it = n->attrs.find("src"); it != n->attrs.end()) rawSrc = it->second;
        std::string resolved = resolveVideoSourceUrl(this, rawSrc);
        double pos = 0.0, rateVal = 1.0, durSec = 0.0;
        bool alreadyPlaying = false;
        bool resumedInPlace = false;
        std::shared_ptr<MpvWorkerSession> mpv;
        {
            std::lock_guard<std::mutex> lk(sp->mtx);
            if (resolved.empty()) resolved = sp->activeSrc;
            pos = sp->curPosSec;
            rateVal = sp->rate;
            durSec = sp->durationSec;
            alreadyPlaying = sp->playing;
            if (!alreadyPlaying && sp->paused && sp->worker.joinable() &&
                !sp->stopRequested.load(std::memory_order_acquire) &&
                resolved == sp->activeSrc) {
                sp->paused = false;
                sp->playing = true;
                sp->pausedAtomic.store(false, std::memory_order_release);
                if (sp->mixerStream) sp->mixerStream->setPaused(false);
                mpv = sp->mpvSession;
                sp->looper = JQuick::getJSLooper(JS_GetRuntime(mCtx));
                sp->ctx = mCtx;
                sp->ctxGen = mContextGen;
                sp->nodeId = nodeId;
                PendingVideoEvent stEv;
                stEv.type = "state";
                stEv.state = 4;
                sp->events.push_back(std::move(stEv));
                for (const char *evN : {"resumed", "play"}) {
                    PendingVideoEvent pEv;
                    pEv.type = evN;
                    sp->events.push_back(std::move(pEv));
                }
                enqueueVideoUiSyncLocked(sp);
                resumedInPlace = true;
            }
        }
        if (alreadyPlaying) return true;
        if (resumedInPlace) {
            if (mpv) mpv->setPaused(false);
            sp->pauseCv.notify_all();
            MediaSessionManager::instance().requestAudioFocus(mAppId, AudioFocusType::Gain);
            MediaSessionManager::instance().reportImplicitActivity(
                mAppId, true, false, extractVideoTitleHint(resolved),
                static_cast<int64_t>(std::llround(pos * 1000.0)),
                durSec > 0.0 ? static_cast<int64_t>(std::llround(durSec * 1000.0)) : -1,
                rateVal);
            return true;
        }
        if (resolved.empty()) return false;
        startWorkerFrom(resolved, pos, rateVal);
        return true;
    }

    if (cmd == "stop") {
        haltVideoWorker(sp);
        {
            std::lock_guard<std::mutex> lk(sp->mtx);
            sp->playing = false;
            sp->paused = false;
            sp->pausedAtomic.store(false, std::memory_order_release);
            sp->curPosSec = 0.0;
            sp->looper = JQuick::getJSLooper(JS_GetRuntime(mCtx));
            sp->ctx = mCtx;
            sp->ctxGen = mContextGen;
            sp->nodeId = nodeId;
            PendingVideoEvent stEv;
            stEv.type = "state";
            stEv.state = 1; // NULL / STOPPED
            sp->events.push_back(std::move(stEv));
            enqueueVideoUiSyncLocked(sp);
        }
        MediaSessionManager::instance().reportImplicitActivity(mAppId, false, false);
        return true;
    }

    if (cmd == "seekto") {
        std::string resolved;
        double rateVal = 1.0;
        double targetPos = std::max(0.0, numArg);
        bool wasPlaying = false;
        std::shared_ptr<MpvWorkerSession> mpv;
        {
            std::lock_guard<std::mutex> lk(sp->mtx);
            sp->curPosSec = targetPos;
            resolved = sp->activeSrc;
            rateVal = sp->rate;
            wasPlaying = sp->playing;
            mpv = sp->mpvSession;
        }
        if (mpv) {
            mpv->seek(targetPos);
            return true;
        }
        if (resolved.empty()) {
            if (auto it = n->attrs.find("src"); it != n->attrs.end()) {
                resolved = resolveVideoSourceUrl(this, it->second);
            }
        }
        if (wasPlaying && !resolved.empty()) {
            startWorkerFrom(resolved, targetPos, rateVal);
        }
        return true;
    }

    if (cmd == "setRate") {
        double nr = std::clamp(numArg, 0.25, 4.0);
        std::string resolved;
        double pos = 0.0;
        bool wasPlaying = false;
        std::shared_ptr<MpvWorkerSession> mpv;
        {
            std::lock_guard<std::mutex> lk(sp->mtx);
            sp->rate = nr;
            resolved = sp->activeSrc;
            pos = sp->curPosSec;
            wasPlaying = sp->playing;
            mpv = sp->mpvSession;
        }
        if (mpv) {
            mpv->setRate(nr);
            return true;
        }
        if (wasPlaying && !resolved.empty()) {
            startWorkerFrom(resolved, pos, nr);
        }
        return true;
    }

    return false;
}

} // namespace openfalcon
