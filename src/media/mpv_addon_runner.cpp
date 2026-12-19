/* SPDX-License-Identifier: MIT */
#include "openfalcon/mpv_addon_runner.h"
#include "openfalcon/platform_config.h"

#include <algorithm>
#include <cerrno>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <signal.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <sys/sysinfo.h>
#include <sys/wait.h>
#include <unistd.h>

namespace openfalcon {

namespace {

void setSelfOomScoreAdjMpv(int score) {
    if (score < -1000) score = -1000;
    if (score > 1000) score = 1000;
    char buf[16];
    char tmp[12];
    int pos = 0;
    unsigned int val = 0;
    if (score < 0) {
        buf[pos++] = '-';
        val = static_cast<unsigned int>(-score);
    } else {
        val = static_cast<unsigned int>(score);
    }
    int tlen = 0;
    if (val == 0) {
        tmp[tlen++] = '0';
    } else {
        while (val > 0 && tlen < static_cast<int>(sizeof(tmp))) {
            tmp[tlen++] = static_cast<char>('0' + (val % 10));
            val /= 10;
        }
    }
    while (tlen > 0 && pos + 1 < static_cast<int>(sizeof(buf))) {
        buf[pos++] = tmp[--tlen];
    }
    buf[pos++] = '\n';
    int fd = ::open("/proc/self/oom_score_adj", O_WRONLY | O_CLOEXEC);
    if (fd >= 0) {
        ssize_t unused = ::write(fd, buf, static_cast<size_t>(pos));
        (void)unused;
        ::close(fd);
    }
}

std::string resolveNamedWorkerBinary(const char *envVar, const char *binName) {
    std::vector<std::string> cands;
    if (envVar) {
        if (const char *envBin = std::getenv(envVar)) {
            if (envBin[0]) cands.emplace_back(envBin);
        }
    }
    Dl_info dli{};
    if (::dladdr(reinterpret_cast<const void *>(&isMpvWorkerAvailable), &dli) != 0 && dli.dli_fname) {
        std::string libPath(dli.dli_fname);
        size_t sl = libPath.rfind('/');
        if (sl != std::string::npos) {
            std::string libDir = libPath.substr(0, sl);
            cands.push_back(libDir + "/../bin/" + binName);
            cands.push_back(libDir + "/" + binName);
        }
    }
    char exeBuf[512] = {};
    ssize_t exeLen = ::readlink("/proc/self/exe", exeBuf, sizeof(exeBuf) - 1);
    if (exeLen > 0) {
        exeBuf[exeLen] = '\0';
        std::string exeStr(exeBuf);
        size_t sl = exeStr.rfind('/');
        if (sl != std::string::npos) {
            std::string binDir = exeStr.substr(0, sl);
            cands.push_back(binDir + "/" + binName);
        }
    }
    cands.emplace_back(std::string("/userdisk/openfalcon/current/bin/") + binName);
    cands.emplace_back(std::string("/userdisk/openfalcon/bin/") + binName);
    cands.emplace_back(std::string("/userdata/openfalcon/current/bin/") + binName);
    cands.emplace_back(std::string("/usr/bin/") + binName);
    for (const auto &c : cands) {
        if (!c.empty() && ::access(c.c_str(), X_OK) == 0) {
            return c;
        }
    }
    return {};
}

bool hasFirmwareLibPair(const char *libA, const char *libB) {
    static const char *kDirs[] = {
        "/usr/lib",
        "/lib",
        "/oem/YoudaoDictPen/output/libs",
        "/usr/lib/aarch64-linux-gnu",
        "/usr/lib/arm-linux-gnueabihf",
        "/usr/lib/x86_64-linux-gnu",
    };
    bool hasA = false;
    bool hasB = false;
    for (const char *d : kDirs) {
        std::string pa = std::string(d) + "/" + libA;
        std::string pb = std::string(d) + "/" + libB;
        if (::access(pa.c_str(), R_OK) == 0) hasA = true;
        if (::access(pb.c_str(), R_OK) == 0) hasB = true;
    }
    return hasA && hasB;
}

struct MpvLaunchEnv {
    bool valid = false;
    std::string workerBin;
    std::string ldLinuxPath;
    std::string ldLibPath;
    std::string alsaPluginDir;
    bool useOfAudioShm = false;
};

MpvLaunchEnv resolveMpvLaunchEnv() {
    MpvLaunchEnv env;
    const char *noMpv = std::getenv("OPENFALCON_NO_MPV");
    const bool mpvAllowed = !(noMpv && noMpv[0] == '1');

    if (mpvAllowed) {
        env.workerBin = resolveNamedWorkerBinary("OPENFALCON_MPV_WORKER", "of-mpv-worker");
        if (!env.workerBin.empty()) {
#if defined(__aarch64__)
            const std::string mpvDir = resolveAddonDir("media-mpv-v1");
            const std::string flutterDir = resolveFlutterV1AddonDir();
            if (!mpvDir.empty() && !flutterDir.empty()) {
                std::string ldCand = flutterDir + "/lib/ld-linux-aarch64.so.1";
                if (::access(ldCand.c_str(), X_OK) == 0) {
                    env.ldLinuxPath = ldCand;
                    std::vector<std::string> libs;
                    std::string mpvLib = mpvDir + "/lib";
                    std::string flutterLib = flutterDir + "/lib";
                    if (::access(mpvLib.c_str(), F_OK) == 0) libs.push_back(mpvLib);
                    if (::access(flutterLib.c_str(), F_OK) == 0) libs.push_back(flutterLib);
                    if (::access("/usr/lib/aarch64-linux-gnu", F_OK) == 0) libs.emplace_back("/usr/lib/aarch64-linux-gnu");
                    if (::access("/usr/lib", F_OK) == 0) libs.emplace_back("/usr/lib");
                    std::string fallback = mpvDir + "/lib/fallback";
                    if (::access(fallback.c_str(), F_OK) == 0) libs.push_back(fallback);
                    for (size_t i = 0; i < libs.size(); ++i) {
                        if (i > 0) env.ldLibPath.push_back(':');
                        env.ldLibPath += libs[i];
                    }
                    std::string addonAlsa = mpvDir + "/lib/alsa-lib";
                    std::string ofshmSo = resolveOfShmAlsaPluginSo({}, {}, addonAlsa);
                    if (!ofshmSo.empty() &&
                        buildMergedAlsaPluginDir("/tmp/of-flutter-alsa-plugins", addonAlsa, ofshmSo)) {
                        env.alsaPluginDir = "/tmp/of-flutter-alsa-plugins";
                        env.useOfAudioShm = true;
                    } else if (::access(addonAlsa.c_str(), F_OK) == 0) {
                        env.alsaPluginDir = addonAlsa;
                        env.useOfAudioShm =
                            (::access((addonAlsa + "/libasound_module_pcm_ofshm.so").c_str(), R_OK) == 0);
                    }
                    env.valid = true;
                    return env;
                }
            }
            // Check system native libmpv as fallback on non-sidecar aarch64
            for (const char *p : {"/usr/lib/aarch64-linux-gnu/libmpv.so.2", "/usr/lib/libmpv.so.2"}) {
                if (::access(p, R_OK) == 0) {
                    env.valid = true;
                    return env;
                }
            }
#else
            for (const char *p : {"/usr/lib/x86_64-linux-gnu/libmpv.so.2",
                                  "/usr/lib64/libmpv.so.2",
                                  "/usr/lib/libmpv.so.2"}) {
                if (::access(p, R_OK) == 0) {
                    env.valid = true;
                    return env;
                }
            }
            if (void *h = ::dlopen("libmpv.so.2", RTLD_LAZY | RTLD_LOCAL)) {
                ::dlclose(h);
                env.valid = true;
                return env;
            }
#endif
        }
    }

    // Universal built-in fallback: pure-C GStreamer worker using firmware codecs
    const char *noGst = std::getenv("OPENFALCON_NO_GST");
    if (!(noGst && noGst[0] == '1')) {
        std::string gstBin = resolveNamedWorkerBinary("OPENFALCON_GST_WORKER", "of-gst-worker");
        if (!gstBin.empty() && hasFirmwareLibPair("libgstreamer-1.0.so.0", "libgstapp-1.0.so.0")) {
            env.workerBin = gstBin;
            env.ldLinuxPath.clear();
            env.ldLibPath =
                "/usr/lib:/lib:/oem/YoudaoDictPen/output/libs:/usr/lib/aarch64-linux-gnu:/usr/lib/arm-linux-gnueabihf";
            env.alsaPluginDir.clear();
            env.useOfAudioShm = true;
            env.valid = true;
            return env;
        }
    }
    return env;
}

bool writeMpvAlsaConf() {
    return writeOfShmAlsaConf("/tmp/of-mpv-alsa.conf");
}

void reapChildPid(pid_t pid) {
    if (pid <= 0) return;
    for (int i = 0; i < 6; ++i) {
        int st = 0;
        pid_t r = ::waitpid(pid, &st, WNOHANG);
        if (r == pid || (r < 0 && errno == ECHILD)) return;
        ::usleep(10000);
    }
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

} // namespace

bool isLowRamVideoConstrainedDevice() {
    if (const char *force = std::getenv("OPENFALCON_FORCE_ENABLE_VIDEO")) {
        if (force[0] == '1') return false;
    }
    static const long kTotalRamKb = []() -> long {
        if (FILE *fp = std::fopen("/proc/meminfo", "r")) {
            char line[128];
            while (std::fgets(line, sizeof(line), fp)) {
                if (std::strncmp(line, "MemTotal:", 9) == 0) {
                    long kb = std::strtol(line + 9, nullptr, 10);
                    std::fclose(fp);
                    if (kb > 0) return kb;
                    break;
                }
            }
            std::fclose(fp);
        }
        struct ::sysinfo si{};
        if (::sysinfo(&si) == 0) {
            const uint64_t unit = si.mem_unit ? static_cast<uint64_t>(si.mem_unit) : 1ULL;
            return static_cast<long>((static_cast<uint64_t>(si.totalram) * unit) / 1024ULL);
        }
        return -1;
    }();
    return kTotalRamKb > 0 && kTotalRamKb < (256L * 1024L);
}

bool isMpvWorkerAvailable() {
    return resolveMpvLaunchEnv().valid;
}

MpvWorkerSession::~MpvWorkerSession() {
    stop();
}

bool MpvWorkerSession::start(const std::string &appId,
                             int videoW,
                             int videoH,
                             const std::vector<std::pair<std::string, std::string>> &headers) {
    stop();
    if (videoW > 0 && videoH > 0 && isLowRamVideoConstrainedDevice()) {
        std::fprintf(stderr,
                     "[OpenFalcon] Refusing <video> worker (%dx%d) on low-RAM (<256MB) device\n",
                     videoW, videoH);
        return false;
    }
    const MpvLaunchEnv env = resolveMpvLaunchEnv();
    if (!env.valid) return false;

    mAppId = appId;

    if (env.useOfAudioShm) {
        mAudioShmFd = static_cast<int>(::syscall(SYS_memfd_create, "of-mpv-audio", MFD_CLOEXEC));
        if (mAudioShmFd < 0 ||
            ::ftruncate(mAudioShmFd, static_cast<off_t>(sizeof(OfAudioShmRing))) != 0) {
            stop();
            return false;
        }
        void *amap = ::mmap(nullptr, sizeof(OfAudioShmRing), PROT_READ | PROT_WRITE, MAP_SHARED, mAudioShmFd, 0);
        if (amap == MAP_FAILED) {
            stop();
            return false;
        }
        mAudioRing = static_cast<OfAudioShmRing *>(amap);
        std::memset(mAudioRing, 0, sizeof(OfAudioShmRing));
        mAudioRing->magic = kOfAudioShmMagic;
        mAudioRing->version = kOfAudioShmVersion;
        mAudioRing->sampleRate = kOfAudioSampleRate;
        mAudioRing->channels = kOfAudioChannels;
        mAudioRing->capacityFrames = kOfAudioRingFrames;
        if (!writeMpvAlsaConf() || !HostAudioMixer::instance().registerSubEngineRing(appId, mAudioShmFd)) {
            stop();
            return false;
        }
    }

    if (videoW > 0 && videoH > 0) {
        uint32_t uw = static_cast<uint32_t>(videoW);
        uint32_t uh = static_cast<uint32_t>(videoH);
        uint32_t stride = ((uw * 4u) + 63u) & ~63u;
        uint32_t slotBytes = stride * uh;
        mVideoShmBytes = sizeof(OfMpvVideoShmHeader) + static_cast<size_t>(slotBytes) * 2u;
        mVideoShmFd = static_cast<int>(::syscall(SYS_memfd_create, "of-mpv-video", MFD_CLOEXEC));
        if (mVideoShmFd < 0 || ::ftruncate(mVideoShmFd, static_cast<off_t>(mVideoShmBytes)) != 0) {
            stop();
            return false;
        }
        void *vmap = ::mmap(nullptr, mVideoShmBytes, PROT_READ | PROT_WRITE, MAP_SHARED, mVideoShmFd, 0);
        if (vmap == MAP_FAILED) {
            stop();
            return false;
        }
        mVideoShm = static_cast<OfMpvVideoShmHeader *>(vmap);
        std::memset(mVideoShm, 0, sizeof(OfMpvVideoShmHeader));
        mVideoShm->magic = OF_MPV_VIDEO_SHM_MAGIC;
        mVideoShm->version = OF_MPV_VIDEO_SHM_VERSION;
        mVideoShm->width = uw;
        mVideoShm->height = uh;
        mVideoShm->stride = stride;
        mVideoShm->slotBytes = slotBytes;
    }

    int sv[2] = {-1, -1};
    if (::socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sv) != 0) {
        stop();
        return false;
    }

    const std::string ctrlFdStr = std::to_string(sv[1]);
    const std::string audioFdStr = (mAudioShmFd >= 0) ? std::to_string(mAudioShmFd) : std::string();
    const std::string videoFdStr = (mVideoShmFd >= 0) ? std::to_string(mVideoShmFd) : std::string();
    std::string headersEnv;
    for (const auto &kv : headers) {
        if (kv.first.empty()) continue;
        // Strip CR/LF to prevent header injection
        std::string k = kv.first, v = kv.second;
        k.erase(std::remove_if(k.begin(), k.end(), [](char c) { return c == '\r' || c == '\n' || c == ':'; }), k.end());
        v.erase(std::remove_if(v.begin(), v.end(), [](char c) { return c == '\r' || c == '\n'; }), v.end());
        if (!k.empty()) headersEnv += k + ": " + v + "\n";
    }

    pid_t pid = ::fork();
    if (pid < 0) {
        ::close(sv[0]);
        ::close(sv[1]);
        stop();
        return false;
    }

    if (pid == 0) {
        (void)::setpgid(0, 0);
        setSelfOomScoreAdjMpv(350);
        ::close(sv[0]);
        ::fcntl(sv[1], F_SETFD, 0);
        if (mAudioShmFd >= 0) ::fcntl(mAudioShmFd, F_SETFD, 0);
        if (mVideoShmFd >= 0) ::fcntl(mVideoShmFd, F_SETFD, 0);

        int devNull = ::open("/dev/null", O_RDWR);
        if (devNull >= 0) {
            ::dup2(devNull, STDIN_FILENO);
            ::dup2(devNull, STDOUT_FILENO);
            ::dup2(devNull, STDERR_FILENO);
            if (devNull > 2) ::close(devNull);
        }

        if (DIR *fdDir = ::opendir("/proc/self/fd")) {
            int dfd = dirfd(fdDir);
            std::vector<int> toClose;
            struct dirent *ent = nullptr;
            while ((ent = ::readdir(fdDir)) != nullptr) {
                if (ent->d_name[0] < '0' || ent->d_name[0] > '9') continue;
                int fd = std::atoi(ent->d_name);
                if (fd >= 3 && fd != dfd && fd != sv[1] && fd != mAudioShmFd && fd != mVideoShmFd) {
                    toClose.push_back(fd);
                }
            }
            ::closedir(fdDir);
            for (int fd : toClose) ::close(fd);
        }

        ::unsetenv("LD_PRELOAD");
        ::setenv("LC_NUMERIC", "C", 1);
        ::setenv("OPENFALCON_MPV_CTRL_FD", ctrlFdStr.c_str(), 1);
        if (!videoFdStr.empty()) {
            ::setenv("OPENFALCON_MPV_VIDEO_SHM_FD", videoFdStr.c_str(), 1);
        } else {
            ::unsetenv("OPENFALCON_MPV_VIDEO_SHM_FD");
        }
        if (!audioFdStr.empty()) {
            ::setenv("OPENFALCON_AUDIO_SHM_FD", audioFdStr.c_str(), 1);
        } else {
            ::unsetenv("OPENFALCON_AUDIO_SHM_FD");
        }
        if (!env.ldLibPath.empty()) {
            ::setenv("LD_LIBRARY_PATH", env.ldLibPath.c_str(), 1);
        }
        if (!env.alsaPluginDir.empty()) {
            ::setenv("ALSA_PLUGIN_DIR", env.alsaPluginDir.c_str(), 1);
        }
        if (env.useOfAudioShm) {
            ::setenv("ALSA_CONFIG_PATH", "/tmp/of-mpv-alsa.conf", 1);
        } else if (::access("/tmp/openfalcon_asound.conf", R_OK) == 0) {
            ::setenv("ALSA_CONFIG_PATH", "/tmp/openfalcon_asound.conf", 1);
        }
        if (::access("/etc/ssl/certs/ca-certificates.crt", R_OK) == 0) {
            ::setenv("CURL_CA_BUNDLE", "/etc/ssl/certs/ca-certificates.crt", 1);
            ::setenv("SSL_CERT_FILE", "/etc/ssl/certs/ca-certificates.crt", 1);
        }
        if (!headersEnv.empty()) {
            ::setenv("OF_VIDEO_HEADERS", headersEnv.c_str(), 1);
        } else {
            ::unsetenv("OF_VIDEO_HEADERS");
        }

        std::vector<const char *> argv;
        if (!env.ldLinuxPath.empty()) {
            argv.push_back("ld-linux-aarch64.so.1");
            argv.push_back("--inhibit-cache");
            argv.push_back("--library-path");
            argv.push_back(env.ldLibPath.c_str());
        }
        argv.push_back(env.workerBin.c_str());
        argv.push_back(nullptr);

        const char *execPath = !env.ldLinuxPath.empty() ? env.ldLinuxPath.c_str() : env.workerBin.c_str();
        ::execv(execPath, const_cast<char *const *>(argv.data()));
        _exit(127);
    }

    ::close(sv[1]);
    mCtrlFd = sv[0];
    mPid = pid;
    return true;
}

void MpvWorkerSession::stop() {
    if (mCtrlFd >= 0) {
        (void)sendLine("QUIT");
        ::close(mCtrlFd);
        mCtrlFd = -1;
    }
    if (mPid > 0) {
        reapChildPid(mPid);
        mPid = -1;
    }
    if (mAudioShmFd >= 0) {
        HostAudioMixer::instance().unregisterSubEngineRingFd(mAudioShmFd);
    }
    if (mAudioRing) {
        ::munmap(mAudioRing, sizeof(OfAudioShmRing));
        mAudioRing = nullptr;
    }
    if (mAudioShmFd >= 0) {
        ::close(mAudioShmFd);
        mAudioShmFd = -1;
    }
    if (mVideoShm) {
        ::munmap(mVideoShm, mVideoShmBytes);
        mVideoShm = nullptr;
        mVideoShmBytes = 0;
    }
    if (mVideoShmFd >= 0) {
        ::close(mVideoShmFd);
        mVideoShmFd = -1;
    }
    mAppId.clear();
}

bool MpvWorkerSession::sendLine(const std::string &line) {
    std::lock_guard<std::mutex> lk(mWriteMtx);
    if (mCtrlFd < 0) return false;
    std::string msg = line + "\n";
    size_t off = 0;
    while (off < msg.size()) {
        ssize_t n = ::send(mCtrlFd, msg.data() + off, msg.size() - off, MSG_NOSIGNAL);
        if (n > 0) {
            off += static_cast<size_t>(n);
        } else if (n < 0 && errno == EINTR) {
            continue;
        } else {
            return false;
        }
    }
    return true;
}

bool MpvWorkerSession::load(const std::string &url,
                            double startSec,
                            bool loop,
                            double rate,
                            double vol0to1,
                            bool muted) {
    if (url.empty()) return false;
    std::string cleanUrl = url;
    for (char &ch : cleanUrl) {
        if (ch == '\r' || ch == '\n') ch = ' ';
    }
    double r = std::isfinite(rate) ? std::clamp(rate, 0.25, 4.0) : 1.0;
    double v = std::isfinite(vol0to1) ? std::clamp(vol0to1, 0.0, 1.0) * 100.0 : 100.0;
    double s = std::isfinite(startSec) ? std::max(0.0, startSec) : 0.0;
    char hdr[128];
    std::snprintf(hdr, sizeof(hdr), "LOAD %.3f %d %.3f %.1f %d ",
                  s, loop ? 1 : 0, r, v, muted ? 1 : 0);
    return sendLine(std::string(hdr) + cleanUrl);
}

bool MpvWorkerSession::setPaused(bool paused) {
    if (mAudioRing) {
        __atomic_store_n(&mAudioRing->paused, paused ? 1u : 0u, __ATOMIC_RELEASE);
    }
    return sendLine(paused ? "PAUSE 1" : "PAUSE 0");
}

bool MpvWorkerSession::seek(double sec) {
    char buf[64];
    double s = std::isfinite(sec) ? std::max(0.0, sec) : 0.0;
    std::snprintf(buf, sizeof(buf), "SEEK %.3f", s);
    return sendLine(buf);
}

bool MpvWorkerSession::setRate(double rate) {
    char buf[64];
    double r = std::isfinite(rate) ? std::clamp(rate, 0.25, 4.0) : 1.0;
    std::snprintf(buf, sizeof(buf), "SPEED %.3f", r);
    return sendLine(buf);
}

bool MpvWorkerSession::setVolume(double vol0to1) {
    char buf[64];
    double v = std::isfinite(vol0to1) ? std::clamp(vol0to1, 0.0, 1.0) * 100.0 : 100.0;
    std::snprintf(buf, sizeof(buf), "VOL %.1f", v);
    return sendLine(buf);
}

bool MpvWorkerSession::setMuted(bool muted) {
    return sendLine(muted ? "MUTE 1" : "MUTE 0");
}

bool MpvWorkerSession::setLoop(bool loop) {
    return sendLine(loop ? "LOOP 1" : "LOOP 0");
}

bool MpvWorkerSession::copyLatestVideoFrame(uint64_t &ioLastSeq,
                                            std::vector<uint8_t> &outTightBgra,
                                            int &outW,
                                            int &outH) const {
    if (!mVideoShm) return false;
    uint64_t seq1 = __atomic_load_n(&mVideoShm->frameSeq, __ATOMIC_ACQUIRE);
    if (seq1 == 0 || seq1 == ioLastSeq) return false;
    uint32_t slot = __atomic_load_n(&mVideoShm->activeSlot, __ATOMIC_ACQUIRE);
    if (slot > 1u) return false;

    uint32_t w = mVideoShm->width;
    uint32_t h = mVideoShm->height;
    uint32_t stride = mVideoShm->stride;
    uint32_t slotBytes = mVideoShm->slotBytes;
    if (w == 0 || h == 0 || stride < w * 4u ||
        sizeof(OfMpvVideoShmHeader) + static_cast<size_t>(slotBytes) * 2u > mVideoShmBytes) {
        return false;
    }

    const uint8_t *slotBase = reinterpret_cast<const uint8_t *>(mVideoShm) +
                              sizeof(OfMpvVideoShmHeader) +
                              static_cast<size_t>(slot) * static_cast<size_t>(slotBytes);
    const size_t tightRow = static_cast<size_t>(w) * 4u;
    outTightBgra.resize(tightRow * static_cast<size_t>(h));
    for (uint32_t y = 0; y < h; ++y) {
        std::memcpy(outTightBgra.data() + static_cast<size_t>(y) * tightRow,
                    slotBase + static_cast<size_t>(y) * static_cast<size_t>(stride),
                    tightRow);
    }

    uint64_t seq2 = __atomic_load_n(&mVideoShm->frameSeq, __ATOMIC_ACQUIRE);
    if (seq2 != seq1 && __atomic_load_n(&mVideoShm->activeSlot, __ATOMIC_ACQUIRE) != slot) {
        // Retry once cleanly from the new active slot if a swap happened mid-copy.
        slot = __atomic_load_n(&mVideoShm->activeSlot, __ATOMIC_ACQUIRE);
        if (slot > 1u) return false;
        slotBase = reinterpret_cast<const uint8_t *>(mVideoShm) +
                   sizeof(OfMpvVideoShmHeader) +
                   static_cast<size_t>(slot) * static_cast<size_t>(slotBytes);
        for (uint32_t y = 0; y < h; ++y) {
            std::memcpy(outTightBgra.data() + static_cast<size_t>(y) * tightRow,
                        slotBase + static_cast<size_t>(y) * static_cast<size_t>(stride),
                        tightRow);
        }
        seq1 = __atomic_load_n(&mVideoShm->frameSeq, __ATOMIC_ACQUIRE);
    }
    ioLastSeq = seq1;
    outW = static_cast<int>(w);
    outH = static_cast<int>(h);
    return true;
}

} // namespace openfalcon
