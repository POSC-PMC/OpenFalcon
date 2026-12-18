// SPDX-License-Identifier: MIT
#include "openfalcon/device_hal.h"
#include "alsa_dyn.h"
#include "jquick/jquick_abi.h"
#include "openfalcon/guardrail.h"
#include "openfalcon/host_audio_mixer.h"
#include "openfalcon/renderer.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <fstream>
#include <linux/input.h>
#include <sys/inotify.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

namespace openfalcon {

namespace {

int64_t halNowMs() {
    using namespace std::chrono;
    return duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
}

std::string readSmallText(const std::string &path) {
    if (path.empty()) return {};
    std::ifstream ifs(path, std::ios::binary);
    if (!ifs.is_open()) return {};
    std::string out((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
    while (!out.empty() && (out.back() == '\n' || out.back() == '\r' || out.back() == ' ' || out.back() == '\0')) {
        out.pop_back();
    }
    return out;
}

std::string runFastCmdCapture(const std::string &cmd) {
    FILE *fp = ::popen(cmd.c_str(), "r");
    if (!fp) return {};
    std::string out;
    char buf[512];
    while (std::fgets(buf, sizeof(buf), fp)) {
        out += buf;
    }
    ::pclose(fp);
    return out;
}

bool hasEvBit(const unsigned long *bits, size_t words, int bit) {
    if (bit < 0) return false;
    constexpr size_t bitsPerWord = sizeof(unsigned long) * 8;
    size_t idx = static_cast<size_t>(bit) / bitsPerWord;
    if (idx >= words) return false;
    return (bits[idx] & (1UL << (static_cast<size_t>(bit) % bitsPerWord))) != 0;
}

void spawnDetachedShell(const char *cmd) {
    if (!cmd || !cmd[0]) return;
    pid_t pid = ::fork();
    if (pid < 0) return;
    if (pid == 0) {
        pid_t grand = ::fork();
        if (grand == 0) {
            int nullFd = ::open("/dev/null", O_RDWR);
            if (nullFd >= 0) {
                ::dup2(nullFd, STDIN_FILENO);
                ::dup2(nullFd, STDOUT_FILENO);
                ::dup2(nullFd, STDERR_FILENO);
                if (nullFd > STDERR_FILENO) ::close(nullFd);
            }
            ::execl("/bin/sh", "sh", "-c", cmd, static_cast<char *>(nullptr));
            ::_exit(127);
        }
        ::_exit(0);
    }
    int st = 0;
    while (::waitpid(pid, &st, 0) < 0 && errno == EINTR) {}
}

bool runBinaryWaitTimeout(const char *path, char *const argv[], int timeoutMs) {
    if (!path || !path[0] || ::access(path, X_OK) != 0) return false;
    pid_t pid = ::fork();
    if (pid < 0) return false;
    if (pid == 0) {
        int nullFd = ::open("/dev/null", O_RDWR);
        if (nullFd >= 0) {
            ::dup2(nullFd, STDIN_FILENO);
            ::dup2(nullFd, STDOUT_FILENO);
            ::dup2(nullFd, STDERR_FILENO);
            if (nullFd > STDERR_FILENO) ::close(nullFd);
        }
        ::execv(path, argv);
        ::_exit(127);
    }
    const int64_t deadline = halNowMs() + std::max(50, timeoutMs);
    for (;;) {
        int st = 0;
        pid_t r = ::waitpid(pid, &st, WNOHANG);
        if (r == pid) {
            return WIFEXITED(st) && WEXITSTATUS(st) == 0;
        }
        if (r < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        if (halNowMs() >= deadline) {
            ::kill(pid, SIGKILL);
            while (::waitpid(pid, &st, 0) < 0 && errno == EINTR) {}
            return false;
        }
        ::usleep(10000);
    }
}

bool writeSmallText(const std::string &path, const char *text) {
    if (path.empty() || !text) return false;
    int fd = ::open(path.c_str(), O_WRONLY | O_TRUNC | O_CLOEXEC);
    if (fd < 0) return false;
    size_t len = std::strlen(text);
    ssize_t wr = ::write(fd, text, len);
    ::close(fd);
    return wr == static_cast<ssize_t>(len);
}

bool isValidMacAddress(const std::string &s) {
    if (s.size() != 17) return false;
    for (size_t i = 0; i < 17; ++i) {
        if ((i % 3) == 2) {
            if (s[i] != ':') return false;
        } else {
            if (!std::isxdigit(static_cast<unsigned char>(s[i]))) return false;
        }
    }
    return true;
}

int codecRawToPercentHal(int raw, const HardwareHalConfig &hal) {
    if (raw <= 0) return 0;
    if (hal.volumeCurve == VolumeCurveKind::LinearPercent) {
        int hi = std::max(1, hal.volumeRawMax);
        return std::clamp((raw * 100 + hi / 2) / hi, 1, 100);
    }
    int rMin = std::max(1, hal.volumeRawMin);
    int rMax = std::max(rMin + 1, hal.volumeRawMax);
    int span = rMax - rMin;
    if (raw < rMin) return std::clamp((raw * 10 + rMin / 2) / rMin, 1, 10);
    int clamped = std::min(raw, rMax);
    return std::clamp(1 + ((clamped - rMin) * 99 + span / 2) / span, 1, 100);
}

int percentToCodecRawHal(int pct, const HardwareHalConfig &hal) {
    pct = std::clamp(pct, 0, 100);
    if (pct == 0) return 0;
    if (hal.volumeCurve == VolumeCurveKind::LinearPercent) {
        return (pct * std::max(1, hal.volumeRawMax) + 50) / 100;
    }
    int rMin = std::max(1, hal.volumeRawMin);
    int span = std::max(1, hal.volumeRawMax - rMin);
    return rMin + ((pct - 1) * span + 49) / 99;
}

bool readMixerElementRangeAndVal(const char *mixerDev,
                                 const std::vector<std::string> &preferredNames,
                                 const char *substrMatch,
                                 long &outMin,
                                 long &outMax,
                                 long &outVal,
                                 std::string *outElemName = nullptr) {
    auto &alsa = AlsaDyn::instance();
    if (!alsa.mixerAvailable() || !mixerDev || !mixerDev[0]) return false;

    snd_mixer_t *mixer = nullptr;
    if (alsa.snd_mixer_open(&mixer, 0) < 0 || !mixer) return false;
    if (alsa.snd_mixer_attach(mixer, mixerDev) < 0 ||
        alsa.snd_mixer_selem_register(mixer, nullptr, nullptr) < 0 ||
        alsa.snd_mixer_load(mixer) < 0) {
        alsa.snd_mixer_close(mixer);
        return false;
    }

    auto tryElem = [&](snd_mixer_elem_t *elem) -> bool {
        if (!elem || !alsa.snd_mixer_selem_has_playback_volume(elem)) return false;
        long lo = 0, hi = 100, val = 0;
        if (alsa.snd_mixer_selem_get_playback_volume_range(elem, &lo, &hi) < 0 || hi <= lo) return false;
        if (alsa.snd_mixer_selem_get_playback_volume(elem, 0, &val) < 0) return false;
        outMin = lo;
        outMax = hi;
        outVal = val;
        if (outElemName) {
            const char *nm = alsa.snd_mixer_selem_get_name(elem);
            *outElemName = nm ? nm : "";
        }
        return true;
    };

    for (const auto &pref : preferredNames) {
        if (pref.empty()) continue;
        for (snd_mixer_elem_t *e = alsa.snd_mixer_first_elem(mixer); e; e = alsa.snd_mixer_elem_next(e)) {
            const char *nm = alsa.snd_mixer_selem_get_name(e);
            if (nm && pref == nm && tryElem(e)) {
                alsa.snd_mixer_close(mixer);
                return true;
            }
        }
    }

    if (substrMatch && substrMatch[0]) {
        for (snd_mixer_elem_t *e = alsa.snd_mixer_first_elem(mixer); e; e = alsa.snd_mixer_elem_next(e)) {
            const char *nm = alsa.snd_mixer_selem_get_name(e);
            if (nm && std::strstr(nm, substrMatch) != nullptr && tryElem(e)) {
                alsa.snd_mixer_close(mixer);
                return true;
            }
        }
    }

    alsa.snd_mixer_close(mixer);
    return false;
}

bool writeMixerElementVal(const char *mixerDev,
                          const std::vector<std::string> &preferredNames,
                          const char *substrMatch,
                          int targetPct,
                          bool useRawCurve,
                          const HardwareHalConfig &hal) {
    auto &alsa = AlsaDyn::instance();
    if (!alsa.mixerAvailable() || !mixerDev || !mixerDev[0]) return false;

    snd_mixer_t *mixer = nullptr;
    if (alsa.snd_mixer_open(&mixer, 0) < 0 || !mixer) return false;
    if (alsa.snd_mixer_attach(mixer, mixerDev) < 0 ||
        alsa.snd_mixer_selem_register(mixer, nullptr, nullptr) < 0 ||
        alsa.snd_mixer_load(mixer) < 0) {
        alsa.snd_mixer_close(mixer);
        return false;
    }

    auto applyElem = [&](snd_mixer_elem_t *elem) -> bool {
        if (!elem || !alsa.snd_mixer_selem_has_playback_volume(elem)) return false;
        long lo = 0, hi = 100;
        if (alsa.snd_mixer_selem_get_playback_volume_range(elem, &lo, &hi) < 0 || hi <= lo) return false;
        long targetVal = lo;
        if (useRawCurve && hal.volumeCurve == VolumeCurveKind::Rk817Db && hi >= hal.volumeRawMax) {
            targetVal = std::clamp<long>(percentToCodecRawHal(targetPct, hal), lo, hi);
        } else {
            targetVal = lo + static_cast<long>(std::llround((static_cast<double>(hi - lo) * targetPct) / 100.0));
        }
        int rc = alsa.snd_mixer_selem_set_playback_volume_all(elem, targetVal);
        if (alsa.snd_mixer_selem_has_playback_switch && alsa.snd_mixer_selem_has_playback_switch(elem)) {
            (void)alsa.snd_mixer_selem_set_playback_switch_all(elem, targetPct > 0 ? 1 : 0);
        }
        return rc >= 0;
    };

    for (const auto &pref : preferredNames) {
        if (pref.empty()) continue;
        for (snd_mixer_elem_t *e = alsa.snd_mixer_first_elem(mixer); e; e = alsa.snd_mixer_elem_next(e)) {
            const char *nm = alsa.snd_mixer_selem_get_name(e);
            if (nm && pref == nm && applyElem(e)) {
                alsa.snd_mixer_close(mixer);
                return true;
            }
        }
    }

    if (substrMatch && substrMatch[0]) {
        for (snd_mixer_elem_t *e = alsa.snd_mixer_first_elem(mixer); e; e = alsa.snd_mixer_elem_next(e)) {
            const char *nm = alsa.snd_mixer_selem_get_name(e);
            if (nm && std::strstr(nm, substrMatch) != nullptr && applyElem(e)) {
                alsa.snd_mixer_close(mixer);
                return true;
            }
        }
    }

    alsa.snd_mixer_close(mixer);
    return false;
}

snd_mixer_elem_t *findBluealsaPlaybackElem(AlsaDyn &alsa, snd_mixer_t *mixer) {
    snd_mixer_elem_t *matchDashA2dp = nullptr;
    snd_mixer_elem_t *matchA2dp = nullptr;
    snd_mixer_elem_t *matchAny = nullptr;
    for (snd_mixer_elem_t *e = alsa.snd_mixer_first_elem(mixer); e; e = alsa.snd_mixer_elem_next(e)) {
        if (!alsa.snd_mixer_selem_has_playback_volume(e)) continue;
        const char *nm = alsa.snd_mixer_selem_get_name(e);
        if (!nm) continue;
        if (!matchDashA2dp && std::strstr(nm, " - A2DP") != nullptr) {
            matchDashA2dp = e;
            break;
        }
        if (!matchA2dp && std::strstr(nm, "A2DP") != nullptr) {
            matchA2dp = e;
        }
        if (!matchAny) {
            matchAny = e;
        }
    }
    return matchDashA2dp ? matchDashA2dp : (matchA2dp ? matchA2dp : matchAny);
}

bool readBluealsaA2dpVolume(long &outMin, long &outMax, long &outVal, std::string *outElemName = nullptr) {
    auto &alsa = AlsaDyn::instance();
    if (alsa.mixerAvailable()) {
        snd_mixer_t *mixer = nullptr;
        if (alsa.snd_mixer_open(&mixer, 0) >= 0 && mixer) {
            bool ok = false;
            if (alsa.snd_mixer_attach(mixer, "bluealsa") >= 0 &&
                alsa.snd_mixer_selem_register(mixer, nullptr, nullptr) >= 0 &&
                alsa.snd_mixer_load(mixer) >= 0) {
                if (snd_mixer_elem_t *elem = findBluealsaPlaybackElem(alsa, mixer)) {
                    long lo = 0, hi = 127, val = 0;
                    if (alsa.snd_mixer_selem_get_playback_volume_range(elem, &lo, &hi) >= 0 &&
                        hi > lo &&
                        alsa.snd_mixer_selem_get_playback_volume(elem, 0, &val) >= 0) {
                        outMin = lo;
                        outMax = hi;
                        outVal = val;
                        if (outElemName) {
                            const char *nm = alsa.snd_mixer_selem_get_name(elem);
                            *outElemName = nm ? nm : "";
                        }
                        ok = true;
                    }
                }
            }
            alsa.snd_mixer_close(mixer);
            if (ok) return true;
        }
    }

    // Fallback: parse raw amixer -D bluealsa controls ("'<DevName> - A2DP Playback Volume'")
    std::string out = runFastCmdCapture("amixer -D bluealsa contents 2>/dev/null");
    if (out.empty()) return false;
    size_t pos = out.find("A2DP Playback Volume");
    if (pos == std::string::npos) return false;
    size_t lineStart = out.rfind('\n', pos);
    lineStart = (lineStart == std::string::npos) ? 0 : lineStart + 1;
    if (outElemName) {
        size_t nameQuote1 = out.find("name='", lineStart);
        if (nameQuote1 != std::string::npos && nameQuote1 < pos) {
            nameQuote1 += 6;
            *outElemName = out.substr(nameQuote1, pos - nameQuote1);
            // trim trailing " - "
            if (outElemName->size() >= 3 && outElemName->substr(outElemName->size() - 3) == " - ") {
                outElemName->resize(outElemName->size() - 3);
            }
        }
    }
    long lo = 0, hi = 127, val = 0;
    size_t minPos = out.find("min=", pos);
    size_t maxPos = out.find("max=", pos);
    size_t valPos = out.find(": values=", pos);
    if (minPos != std::string::npos) lo = std::atol(out.c_str() + minPos + 4);
    if (maxPos != std::string::npos) hi = std::atol(out.c_str() + maxPos + 4);
    if (valPos != std::string::npos) {
        val = std::atol(out.c_str() + valPos + 9);
        outMin = lo;
        outMax = hi;
        outVal = val;
        return hi > lo;
    }
    return false;
}

bool writeBluealsaA2dpVolume(int targetPct) {
    targetPct = std::clamp(targetPct, 0, 100);
    auto &alsa = AlsaDyn::instance();
    if (alsa.mixerAvailable()) {
        snd_mixer_t *mixer = nullptr;
        if (alsa.snd_mixer_open(&mixer, 0) >= 0 && mixer) {
            bool ok = false;
            if (alsa.snd_mixer_attach(mixer, "bluealsa") >= 0 &&
                alsa.snd_mixer_selem_register(mixer, nullptr, nullptr) >= 0 &&
                alsa.snd_mixer_load(mixer) >= 0) {
                if (snd_mixer_elem_t *elem = findBluealsaPlaybackElem(alsa, mixer)) {
                    long lo = 0, hi = 127;
                    if (alsa.snd_mixer_selem_get_playback_volume_range(elem, &lo, &hi) >= 0 && hi > lo) {
                        long targetVal = lo + static_cast<long>(std::llround(
                                                  (static_cast<double>(hi - lo) * targetPct) / 100.0));
                        int rc = alsa.snd_mixer_selem_set_playback_volume_all(elem, targetVal);
                        if (alsa.snd_mixer_selem_has_playback_switch &&
                            alsa.snd_mixer_selem_has_playback_switch(elem)) {
                            (void)alsa.snd_mixer_selem_set_playback_switch_all(elem, targetPct > 0 ? 1 : 0);
                        }
                        ok = (rc >= 0);
                    }
                }
            }
            alsa.snd_mixer_close(mixer);
            if (ok) return true;
        }
    }

    // Fallback: locate numid via amixer -D bluealsa controls and write with cset
    std::string ctls = runFastCmdCapture("amixer -D bluealsa controls 2>/dev/null");
    int volNumid = -1;
    int swNumid = -1;
    size_t pos = 0;
    while (pos < ctls.size()) {
        size_t nl = ctls.find('\n', pos);
        if (nl == std::string::npos) nl = ctls.size();
        std::string line = ctls.substr(pos, nl - pos);
        if (line.find("A2DP Playback Volume") != std::string::npos && volNumid < 0) {
            size_t np = line.find("numid=");
            if (np != std::string::npos) volNumid = std::atoi(line.c_str() + np + 6);
        } else if (line.find("A2DP Playback Switch") != std::string::npos && swNumid < 0) {
            size_t np = line.find("numid=");
            if (np != std::string::npos) swNumid = std::atoi(line.c_str() + np + 6);
        }
        pos = nl + 1;
    }
    if (swNumid > 0) {
        char scmd[128];
        std::snprintf(scmd, sizeof(scmd), "amixer -D bluealsa -q cset numid=%d %s >/dev/null 2>&1",
                      swNumid, (targetPct > 0) ? "on" : "off");
        (void)::system(scmd);
    }
    if (volNumid > 0) {
        char cmd[128];
        std::snprintf(cmd, sizeof(cmd), "amixer -D bluealsa -q cset numid=%d %d%% >/dev/null 2>&1",
                      volNumid, targetPct);
        return ::system(cmd) == 0;
    }
    return false;
}

std::string parseCapturePcmFromAsoundConf() {
    std::ifstream ifs("/etc/asound.conf", std::ios::binary);
    if (!ifs.is_open()) return {};
    std::string line;
    while (std::getline(ifs, line)) {
        size_t commentPos = line.find('#');
        if (commentPos != std::string::npos) line.resize(commentPos);
        size_t pos = line.find("capture.pcm");
        if (pos == std::string::npos) continue;
        size_t q1 = line.find('"', pos + 11);
        if (q1 == std::string::npos) continue;
        size_t q2 = line.find('"', q1 + 1);
        if (q2 != std::string::npos && q2 > q1 + 1) {
            return line.substr(q1 + 1, q2 - q1 - 1);
        }
    }
    return {};
}

std::string parseCapturePcmFromProcAsound() {
    std::ifstream ifs("/proc/asound/pcm", std::ios::binary);
    if (!ifs.is_open()) return {};
    std::string line;
    while (std::getline(ifs, line)) {
        if (line.find(": capture ") == std::string::npos) continue;
        int card = -1, dev = -1;
        if (std::sscanf(line.c_str(), "%d-%d:", &card, &dev) == 2 && card >= 0 && dev >= 0) {
            return "plughw:" + std::to_string(card) + "," + std::to_string(dev);
        }
    }
    return {};
}

void syncWestonSpinConf(PenGripHand hand, const RuntimePlatformProfile &prof, bool forceCreate) {
#if defined(OF_DISPLAY_WAYLAND)
    if (!prof.supportsLeftHandMode) return;
    constexpr const char *kSpinConf = "/tmp/.weston_spin_drm.conf";
    constexpr const char *kSpinTmp = "/tmp/.weston_spin_drm.conf.tmp";
    if (!forceCreate && ::access(kSpinConf, F_OK) != 0) return;
    const bool rot180 = (gripHandScreenRotationDeg(hand, prof.gripRightRotates180, prof.supportsLeftHandMode) == 180);
    const char *payload = rot180 ? "output:all:rotate180\n" : "output:all:rotate0\n";
    if (FILE *fp = ::fopen(kSpinTmp, "wb")) {
        std::fputs(payload, fp);
        std::fclose(fp);
        (void)::rename(kSpinTmp, kSpinConf);
    }
#else
    (void)hand;
    (void)prof;
    (void)forceCreate;
#endif
}

const std::vector<std::string> &writableTouchSuspendNodes() {
    static const std::vector<std::string> sNodes = []() {
        std::vector<std::string> candidates = {
            "/sys/devices/platform/ff220000.spi/spi_master/spi0/spi0.0/sitronix_ts_spi.0/ts_suspend",
            "/sys/devices/platform/ff270000.spi/spi_master/spi0/spi0.0/sitronix_ts_spi.0/ts_suspend",
            "/sys/devices/platform/4190000.spi1/spi_master/spi1/spi1.0/sitronix_ts_spi.0/ts_suspend",
            "/sys/kernel/touchscreen/tp_suspend",
        };
        if (DIR *plat = ::opendir("/sys/devices/platform")) {
            struct dirent *de = nullptr;
            while ((de = ::readdir(plat)) != nullptr) {
                if (std::strstr(de->d_name, ".spi") == nullptr) continue;
                for (const char *bus : {"spi0", "spi1"}) {
                    std::string devDir = std::string("/sys/devices/platform/") + de->d_name +
                                         "/spi_master/" + bus + "/" + bus + ".0";
                    if (DIR *sd = ::opendir(devDir.c_str())) {
                        struct dirent *se = nullptr;
                        while ((se = ::readdir(sd)) != nullptr) {
                            if (std::strncmp(se->d_name, "sitronix", 8) == 0 ||
                                std::strstr(se->d_name, "_ts") != nullptr) {
                                std::string p = devDir + "/" + se->d_name + "/ts_suspend";
                                if (std::find(candidates.begin(), candidates.end(), p) == candidates.end()) {
                                    candidates.push_back(std::move(p));
                                }
                            }
                        }
                        ::closedir(sd);
                    }
                }
            }
            ::closedir(plat);
        }
        std::vector<std::string> writable;
        for (const auto &path : candidates) {
            struct stat st{};
            // Explicitly check mode write bits because CAP_DAC_OVERRIDE makes access(W_OK) pass on 0400 debugfs files.
            if (::stat(path.c_str(), &st) == 0 && S_ISREG(st.st_mode) && (st.st_mode & 0222) != 0) {
                writable.push_back(path);
            }
        }
        return writable;
    }();
    return sNodes;
}

bool isAnyTouchscreenSuspended() {
    for (const auto &path : writableTouchSuspendNodes()) {
        const std::string cur = readSmallText(path);
        if (cur == "1" || cur == "true") {
            return true;
        }
    }
    return false;
}

void resumeKnownTouchscreenNodes() {
    for (const auto &path : writableTouchSuspendNodes()) {
        const std::string cur = readSmallText(path);
        if (cur != "0" && cur != "false") {
            writeSmallText(path, "0\n");
        }
    }
}

bool isWifiIfaceUp(const std::string &iface, bool *outExists = nullptr) {
    const std::string flagsPath = "/sys/class/net/" + iface + "/flags";
    if (::access(flagsPath.c_str(), F_OK) != 0) {
        if (outExists) *outExists = false;
        return false;
    }
    if (outExists) *outExists = true;
    const std::string txt = readSmallText(flagsPath);
    if (txt.empty()) return false;
    const unsigned long fl = std::strtoul(txt.c_str(), nullptr, 0);
    return (fl & 0x1UL) != 0;
}

} // namespace

const char *audioOutputKindToString(AudioOutputKind kind) {
    switch (kind) {
        case AudioOutputKind::BluetoothA2dp:     return "bluetooth";
        case AudioOutputKind::UsbDigitalHeadset: return "usb_headset";
        case AudioOutputKind::AnalogHeadset:     return "analog_headset";
        case AudioOutputKind::Speaker:
        default:                                 return "speaker";
    }
}

DeviceHalHub &DeviceHalHub::instance() {
    static DeviceHalHub sInst;
    return sInst;
}

void DeviceHalHub::init(const RuntimePlatformProfile &profile, WlCairoWindow *window, bool enableKeyMonitor) {
    {
        std::lock_guard<std::mutex> lk(mMutex);
        mProfile = profile;
        mWindow = window;
        mEnableKeyMonitor = enableKeyMonitor;
        mManualSpeakerOverride = false;
        mCachedBrightnessRaw = std::clamp(profile.hal.backlightDefault, 1, std::max(1, profile.hal.backlightMax));

        if (mInotifyFd < 0) {
            mInotifyFd = ::inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
            if (mInotifyFd >= 0) {
                mInotifyWd = ::inotify_add_watch(
                    mInotifyFd, "/tmp",
                    IN_CLOSE_WRITE | IN_MOVED_TO | IN_CREATE | IN_DELETE);
                if (mEnableKeyMonitor || mRawKeyCb) {
                    mInputInotifyWd = ::inotify_add_watch(
                        mInotifyFd, "/dev/input",
                        IN_CREATE | IN_DELETE | IN_ATTRIB);
                }
            }
        }
        if (mEnableKeyMonitor || mRawKeyCb) {
            rescanInputKeyDevicesLocked();
        } else {
            closeInputKeyDevicesLocked();
        }
        mInitialized = true;
    }
    if (profile.quirks.westonHandlesSpinRotation && window && hasSavedGripHandPref()) {
        syncWestonSpinConf(window->gripHand(), profile, /*forceCreate=*/true);
    } else if (hasSavedGripHandPref() && window && profile.supportsLeftHandMode) {
        syncWestonSpinConf(window->gripHand(), profile, /*forceCreate=*/false);
    }
    if (mEnableKeyMonitor || (::access("/usr/bin/hal-screen", X_OK) == 0)) {
        // Recover touch input if a prior hal-screen session left ts_suspend asserted (e.g. RK3562 Y02-1),
        // only when panel backlight is powered so an unpowered TDDI IC is not poked over SPI.
        const std::string bootBl = readSmallText(resolveBacklightBrightnessPath());
        const int bootBlVal = !bootBl.empty() ? std::atoi(bootBl.c_str()) : 1;
        if (bootBlVal > 0 || (::access("/usr/bin/hal-screen", X_OK) != 0)) {
            resumeKnownTouchscreenNodes();
        }
        if (bootBlVal > 0) {
            const std::string iface = profile.hal.wifiIface.empty() ? std::string("wlan0") : profile.hal.wifiIface;
            healStrandedWifiIfNeeded(iface);
        }
    }
    {
        const int curRaw = getBacklightRaw();
        if (curRaw > 5) {
            const std::string cfgBr = detail::readSysConfigValue("brightness");
            if (!cfgBr.empty()) {
                int cfgPct = std::atoi(cfgBr.c_str());
                if (cfgPct >= 1 && cfgPct <= 100) {
                    mUserBrightnessPct.store(cfgPct, std::memory_order_release);
                    mUserBrightnessRawExpected.store(curRaw, std::memory_order_release);
                }
            }
        }
        mLastObservedPhysicalOff.store(curRaw <= 0, std::memory_order_release);
    }
    refreshAudioRoute(/*triggerCallbacks=*/false);
    std::fprintf(stderr, "[OpenFalcon/HAL] Initialized audio route: kind=%s pcm='%s' dev='%s' keyMon=%d\n",
                 audioOutputKindToString(mRoute.kind),
                 mRoute.alsaPcm.c_str(),
                 mRoute.deviceName.c_str(),
                 mEnableKeyMonitor ? 1 : 0);
}

void DeviceHalHub::shutdown() {
    stopHalScreenSyncWorker();
    std::lock_guard<std::mutex> lk(mMutex);
    closeInputKeyDevicesLocked();
    if (mInotifyFd >= 0) {
        if (mInotifyWd >= 0) {
            ::inotify_rm_watch(mInotifyFd, mInotifyWd);
            mInotifyWd = -1;
        }
        if (mInputInotifyWd >= 0) {
            ::inotify_rm_watch(mInotifyFd, mInputInotifyWd);
            mInputInotifyWd = -1;
        }
        ::close(mInotifyFd);
        mInotifyFd = -1;
    }
    mWindow = nullptr;
    mInitialized = false;
}

void DeviceHalHub::closeInputKeyDevicesLocked() {
    for (auto &d : mKeyEvdevDevs) {
        if (d.fd >= 0) ::close(d.fd);
    }
    mKeyEvdevDevs.clear();
    mHeldHomeCode = 0;
    mHomeHoldConsumed = false;
    mHomeWakeConsumed = false;
    mPowerKeyHeld = false;
    mPowerHoldConsumed = false;
    mPowerWakeConsumed = false;
}

void DeviceHalHub::rescanInputKeyDevicesLocked() {
    if (!mEnableKeyMonitor && !mRawKeyCb) return;
    DIR *dir = ::opendir("/dev/input");
    if (!dir) return;
    struct dirent *ent = nullptr;
    while ((ent = ::readdir(dir)) != nullptr) {
        if (std::strncmp(ent->d_name, "event", 5) != 0) continue;
        std::string devPath = std::string("/dev/input/") + ent->d_name;
        bool alreadyOpen = false;
        for (const auto &d : mKeyEvdevDevs) {
            if (d.path == devPath) {
                alreadyOpen = true;
                break;
            }
        }
        if (alreadyOpen) continue;

        int fd = ::open(devPath.c_str(), O_RDONLY | O_NONBLOCK | O_CLOEXEC);
        if (fd < 0) continue;

        unsigned long evbits[(EV_MAX + sizeof(unsigned long) * 8) / (sizeof(unsigned long) * 8)] = {};
        if (::ioctl(fd, EVIOCGBIT(0, sizeof(evbits)), evbits) < 0) {
            ::close(fd);
            continue;
        }
        const size_t nEvWords = sizeof(evbits) / sizeof(evbits[0]);
        if (!hasEvBit(evbits, nEvWords, EV_KEY) || hasEvBit(evbits, nEvWords, EV_ABS)) {
            ::close(fd);
            continue;
        }
        mKeyEvdevDevs.push_back(KeyEvdevDev{fd, devPath});
    }
    ::closedir(dir);
}

void DeviceHalHub::appendPollFds(std::vector<struct pollfd> &pfds) const {
    std::lock_guard<std::mutex> lk(mMutex);
    if (mInotifyFd >= 0) {
        pfds.push_back(pollfd{mInotifyFd, POLLIN, 0});
    }
    if (mEnableKeyMonitor || mRawKeyCb) {
        for (const auto &d : mKeyEvdevDevs) {
            if (d.fd >= 0) {
                pfds.push_back(pollfd{d.fd, POLLIN, 0});
            }
        }
    }
}

void DeviceHalHub::processPollEvents(const std::vector<struct pollfd> &pfds, size_t startIdx) {
    int inotifyFd = -1;
    int tmpWd = -1;
    int inputWd = -1;
    bool keyMon = false;
    bool hasRawKey = false;
    std::vector<int> keyFds;
    {
        std::lock_guard<std::mutex> lk(mMutex);
        inotifyFd = mInotifyFd;
        tmpWd = mInotifyWd;
        inputWd = mInputInotifyWd;
        keyMon = mEnableKeyMonitor;
        hasRawKey = static_cast<bool>(mRawKeyCb);
        for (const auto &d : mKeyEvdevDevs) {
            keyFds.push_back(d.fd);
        }
    }

    size_t idx = startIdx;
    bool headSetChanged = false;
    bool inputChanged = false;
    bool screenStateFileChanged = false;
    if (inotifyFd >= 0) {
        if (idx < pfds.size() && pfds[idx].fd == inotifyFd && (pfds[idx].revents & POLLIN) != 0) {
            alignas(struct inotify_event) char buf[2048];
            for (;;) {
                ssize_t n = ::read(inotifyFd, buf, sizeof(buf));
                if (n <= 0) break;
                ssize_t off = 0;
                while (off < n) {
                    const auto *ev = reinterpret_cast<const struct inotify_event *>(buf + off);
                    if (ev->len > 0) {
                        if (ev->wd == tmpWd && std::strcmp(ev->name, "headSetStatus") == 0) {
                            headSetChanged = true;
                        } else if (ev->wd == tmpWd &&
                                   (std::strcmp(ev->name, ".weston_drm.conf") == 0 ||
                                    std::strcmp(ev->name, ".screen_state") == 0)) {
                            screenStateFileChanged = true;
                        } else if (ev->wd == inputWd && std::strncmp(ev->name, "event", 5) == 0) {
                            inputChanged = true;
                        }
                    }
                    off += static_cast<ssize_t>(sizeof(struct inotify_event)) + static_cast<ssize_t>(ev->len);
                }
            }
        }
        ++idx;
    }
    if (screenStateFileChanged) {
        mLastScreenProbeMs.store(0, std::memory_order_release);
        mLastHealthCheckMs = 0;
        (void)pollScreenAndTouchHealth(halNowMs());
    }

    if (headSetChanged) {
        refreshAudioRoute(/*triggerCallbacks=*/true);
    }

    bool fireHome = false;
    bool firePowerShort = false;
    std::vector<const char *> mediaActions;
    struct RawKeyEvItem {
        std::string keyName;
        bool down;
        uint32_t rawCode;
    };
    std::vector<RawKeyEvItem> rawKeyEvents;
    std::vector<int> deadFds;

    if (keyMon || hasRawKey) {
        HardwareHalConfig hal;
        {
            std::lock_guard<std::mutex> lk(mMutex);
            hal = mProfile.hal;
        }
        const int64_t now = halNowMs();
        auto rawKeyNameForCode = [&](int c) -> std::string {
            if (hal.isPenTipKey(c)) return (c == 184) ? "PEN_BTN" : "PEN_TIP";
            if (c == hal.powerKeyCode) return "POWER";
            if (hal.isFuncKey(c) || hal.isHomeKey(c)) return "FUNC";
            if (c == 114) return "VOLUMEDOWN";
            if (c == 115) return "VOLUMEUP";
            return "KEY_" + std::to_string(c);
        };
        for (size_t k = 0; k < keyFds.size() && (idx + k) < pfds.size(); ++k) {
            int fd = keyFds[k];
            if (pfds[idx + k].fd != fd) continue;
            if (pfds[idx + k].revents & (POLLERR | POLLHUP | POLLNVAL)) {
                deadFds.push_back(fd);
                continue;
            }
            if (!(pfds[idx + k].revents & POLLIN)) continue;

            struct input_event ev{};
            for (;;) {
                ssize_t rn = ::read(fd, &ev, sizeof(ev));
                if (rn < 0) {
                    if (errno == ENODEV) deadFds.push_back(fd);
                    break;
                }
                if (rn != sizeof(ev)) break;
                if (ev.type != EV_KEY || ev.value == 2) continue;

                const int code = ev.code;
                const bool down = (ev.value == 1);
                if (hasRawKey && !isScreenOff() && code != hal.powerKeyCode) {
                    rawKeyEvents.push_back(RawKeyEvItem{rawKeyNameForCode(code), down, static_cast<uint32_t>(code)});
                }
                if (!keyMon) continue;
                if (hal.isPenTipKey(code)) continue;

                if (hal.isHomeKey(code)) {
                    const bool asleep = isScreenOff() || isScreenDimmed();
                    bool needWake = false;
                    {
                        std::lock_guard<std::mutex> lk(mMutex);
                        if (down) {
                            mHeldHomeCode = code;
                            mHomeDownMs = now;
                            mHomeHoldConsumed = false;
                            if (asleep) {
                                mHomeWakeConsumed = true;
                                needWake = true;
                            } else {
                                mHomeWakeConsumed = false;
                            }
                        } else {
                            const bool wakeOnly = mHomeWakeConsumed;
                            const bool holdDone = mHomeHoldConsumed;
                            const bool matchCode = (mHeldHomeCode == code);
                            mHeldHomeCode = 0;
                            mHomeHoldConsumed = false;
                            mHomeWakeConsumed = false;
                            if (asleep) {
                                needWake = true;
                            } else if (matchCode && !holdDone && !wakeOnly) {
                                fireHome = true;
                            }
                        }
                    }
                    if (needWake) {
                        setScreenOff(false);
                    }
                } else if (code == hal.powerKeyCode) {
                    const bool asleep = isScreenOff() || isScreenDimmed();
                    bool needWake = false;
                    bool needShortPower = false;
                    {
                        std::lock_guard<std::mutex> lk(mMutex);
                        if (down) {
                            mPowerKeyHeld = true;
                            mPowerDownMs = now;
                            mPowerHoldConsumed = false;
                            if (asleep) {
                                mPowerWakeConsumed = true;
                                needWake = true;
                            } else {
                                mPowerWakeConsumed = false;
                            }
                        } else {
                            const bool wasHeld = mPowerKeyHeld;
                            const bool holdDone = mPowerHoldConsumed;
                            const bool wakeDone = mPowerWakeConsumed;
                            mPowerKeyHeld = false;
                            mPowerHoldConsumed = false;
                            mPowerWakeConsumed = false;
                            // If kernel PMIC mem-suspend wakeup swallowed the KEY_POWER press edge,
                            // releasing while still asleep must wake the screen on this single key press.
                            if (asleep) {
                                needWake = true;
                            } else if (wasHeld && !holdDone && !wakeDone) {
                                needShortPower = true;
                            }
                        }
                    }
                    if (needWake) {
                        setScreenOff(false);
                    } else if (needShortPower) {
                        firePowerShort = true;
                    }
                } else if (down) {
                    switch (code) {
                        case 164: mediaActions.push_back("toggle"); break; // KEY_PLAYPAUSE
                        case 200:
                        case 207: mediaActions.push_back("play"); break;   // KEY_PLAYCD / KEY_PLAY
                        case 201:
                        case 119: mediaActions.push_back("pause"); break;  // KEY_PAUSECD / KEY_PAUSE
                        case 166:
                        case 128: mediaActions.push_back("stop"); break;   // KEY_STOPCD / KEY_STOP
                        case 163: mediaActions.push_back("next"); break;   // KEY_NEXTSONG
                        case 165: mediaActions.push_back("prev"); break;   // KEY_PREVIOUSSONG
                        default: break;
                    }
                }
            }
        }
    }

    if (!deadFds.empty() || inputChanged) {
        std::lock_guard<std::mutex> lk(mMutex);
        for (int dfd : deadFds) {
            for (auto it = mKeyEvdevDevs.begin(); it != mKeyEvdevDevs.end(); ) {
                if (it->fd == dfd) {
                    ::close(it->fd);
                    it = mKeyEvdevDevs.erase(it);
                } else {
                    ++it;
                }
            }
        }
        if (inputChanged) {
            rescanInputKeyDevicesLocked();
        }
    }

    std::function<void()> homeCb;
    std::function<void()> powerShortCb;
    std::function<void(const char *)> mediaCb;
    RawKeyCallback rawKeyCb;
    {
        std::lock_guard<std::mutex> lk(mMutex);
        homeCb = mHomeKeyHandler;
        powerShortCb = mPowerShortPressHandler;
        mediaCb = mMediaKeyHandler;
        rawKeyCb = mRawKeyCb;
    }
    if (firePowerShort) {
        if (powerShortCb) {
            powerShortCb();
        } else {
            setScreenOff(true);
        }
    }
    if (fireHome && homeCb) {
        homeCb();
    }
    if (mediaCb) {
        for (const char *act : mediaActions) {
            mediaCb(act);
        }
    }
    if (rawKeyCb) {
        for (const auto &rk : rawKeyEvents) {
            rawKeyCb(rk.keyName, rk.down, rk.rawCode);
        }
    }
}

int64_t DeviceHalHub::checkTimers(int64_t nowMs) {
    bool triggerPwr = false;
    bool triggerHomeLong = false;
    std::function<void()> homeLongCb;
    int64_t nextMs = -1;
    const int64_t now = (nowMs > 0) ? nowMs : halNowMs();
    auto mergeMs = [&](int64_t t) {
        if (t < 0) return;
        if (nextMs < 0 || t < nextMs) nextMs = t;
    };

    mergeMs(pollScreenAndTouchHealth(now));

    {
        std::lock_guard<std::mutex> lk(mMutex);
        if (mEnableKeyMonitor) {
            if (mHeldHomeCode != 0 && !mHomeHoldConsumed) {
                int64_t elapsed = std::max<int64_t>(0, now - mHomeDownMs);
                if (elapsed >= 480) {
                    mHomeHoldConsumed = true;
                    triggerHomeLong = true;
                    homeLongCb = mHomeLongPressHandler;
                } else {
                    mergeMs(480 - elapsed);
                }
            }
            if (mPowerKeyHeld && !mPowerHoldConsumed) {
                int64_t elapsed = std::max<int64_t>(0, now - mPowerDownMs);
                if (elapsed >= 750) {
                    mPowerHoldConsumed = true;
                    triggerPwr = true;
                } else {
                    mergeMs(750 - elapsed);
                }
            }
        }
    }
    if (triggerHomeLong && homeLongCb) {
        homeLongCb();
    }
    if (triggerPwr) {
        triggerPowerMenu();
    }
    return nextMs;
}

bool DeviceHalHub::hasPcmSpeakerInAsoundConf() const {
    std::string conf = readSmallText("/etc/asound.conf");
    return conf.find("pcm.speaker") != std::string::npos;
}

std::string DeviceHalHub::probeBluealsaDeviceName(const std::string &mac) const {
    long lo = 0, hi = 0, val = 0;
    std::string elemName;
    if (readBluealsaA2dpVolume(lo, hi, val, &elemName) && !elemName.empty()) {
        size_t pos = elemName.find(" - A2DP");
        if (pos != std::string::npos && pos > 0) {
            return elemName.substr(0, pos);
        }
        pos = elemName.find(" Playback Volume");
        if (pos != std::string::npos && pos > 0) {
            return elemName.substr(0, pos);
        }
        return elemName;
    }
    if (mac.size() >= 17) {
        return std::string("蓝牙耳机 (") + mac.substr(12) + ")";
    }
    return "蓝牙耳机";
}

AudioRouteState DeviceHalHub::probeAudioRouteLocked() {
    AudioRouteState st;
    const std::string speakerPcm = hasPcmSpeakerInAsoundConf() ? "speaker" : "default";

    // Parse stock /tmp/headSetStatus (format: "4@0B:4B:EA:29:16:96@", "0@@", "1@@", or "2@@")
    std::string raw = readSmallText("/tmp/headSetStatus");
    const bool hasHeadSetFile = !raw.empty();
    int code = 0;
    std::string payload;
    if (hasHeadSetFile) {
        size_t at1 = raw.find('@');
        if (at1 != std::string::npos) {
            code = std::atoi(raw.substr(0, at1).c_str());
            size_t at2 = raw.find('@', at1 + 1);
            if (at2 != std::string::npos) {
                payload = raw.substr(at1 + 1, at2 - at1 - 1);
            } else {
                payload = raw.substr(at1 + 1);
            }
        } else {
            code = std::atoi(raw.c_str());
        }
    }

    bool btFound = false;
    std::string btMac;
    if (code == 4 && isValidMacAddress(payload)) {
        btFound = true;
        btMac = payload;
    } else if (::access("/usr/bin/bluealsa-aplay", X_OK) == 0) {
        std::string btOut = runFastCmdCapture("bluealsa-aplay -L 2>/dev/null");
        size_t pos = 0;
        while ((pos = btOut.find("DEV=", pos)) != std::string::npos) {
            pos += 4;
            if (pos + 17 <= btOut.size()) {
                std::string mac = btOut.substr(pos, 17);
                size_t lineEnd = btOut.find('\n', pos);
                std::string lineRest = (lineEnd == std::string::npos)
                                           ? btOut.substr(pos)
                                           : btOut.substr(pos, lineEnd - pos);
                if (isValidMacAddress(mac) && lineRest.find("PROFILE=a2dp") != std::string::npos) {
                    btFound = true;
                    btMac = mac;
                    break;
                }
            }
        }
    }

    if (!btFound) {
        mManualSpeakerOverride = false;
        mPendingOpenFalconSpeakerOverride = false;
    } else if (hasHeadSetFile && (code != mLastHeadSetFileCode || payload != mLastHeadSetFileMac)) {
        if (code == 4 && isValidMacAddress(payload)) {
            if (!mPendingOpenFalconSpeakerOverride) {
                mManualSpeakerOverride = false;
            }
        } else if (code == 0) {
            mPendingOpenFalconSpeakerOverride = false;
            if (mLastHeadSetFileCode == 4) {
                // Stock UI (YHeadSetModule::selectHeadset(0)) switched to speaker while BT stays connected
                mManualSpeakerOverride = true;
            }
        }
    }

    mLastHeadSetFileCode = hasHeadSetFile ? code : -1;
    mLastHeadSetFileMac = payload;

    st.manualSpeakerOverride = mManualSpeakerOverride;
    if (btFound) {
        st.btConnected = true;
        st.btMac = btMac;
        st.deviceName = probeBluealsaDeviceName(btMac);
        if (!mManualSpeakerOverride) {
            st.kind = AudioOutputKind::BluetoothA2dp;
            st.alsaPcm = "bluealsa:PROFILE=a2dp,DEV=" + btMac;
            return st;
        }
    } else if (code == 2 || (code > 0 && ::access("/proc/asound/card2", F_OK) == 0)) {
        if (!mManualSpeakerOverride) {
            st.kind = AudioOutputKind::UsbDigitalHeadset;
            st.alsaPcm = "tc_digital";
            st.deviceName = "Type-C 数字耳机";
            return st;
        }
    } else if (code == 1 || code == 3) {
        if (!mManualSpeakerOverride) {
            st.kind = AudioOutputKind::AnalogHeadset;
            st.alsaPcm = "tc_analog";
            st.deviceName = "有线耳机";
            return st;
        }
    }

    st.kind = AudioOutputKind::Speaker;
    st.alsaPcm = speakerPcm;
    if (!st.btConnected) {
        st.deviceName = "扬声器";
    }
    return st;
}

std::string DeviceHalHub::resolveAlsaCapturePcmForProfile(const RuntimePlatformProfile &prof) {
    if (!prof.hal.alsaCapturePcm.empty()) {
        return prof.hal.alsaCapturePcm;
    }
    std::string fromAsound = parseCapturePcmFromAsoundConf();
    if (!fromAsound.empty()) return fromAsound;
    return parseCapturePcmFromProcAsound();
}

std::string DeviceHalHub::resolveAlsaCapturePcm() const {
    RuntimePlatformProfile profCopy;
    {
        std::lock_guard<std::mutex> lk(mMutex);
        profCopy = mProfile;
    }
    return resolveAlsaCapturePcmForProfile(profCopy);
}

void DeviceHalHub::writeDynamicAsoundConf(const std::string &alsaPcm) const {
    if (alsaPcm.empty()) return;
    std::string body = "# Auto-generated by OpenFalcon DeviceHalHub\n";
    if (::access("/usr/share/alsa/alsa.conf", R_OK) == 0) {
        body += "</usr/share/alsa/alsa.conf>\n";
    }
    if (::access("/etc/asound.conf", R_OK) == 0) {
        body += "</etc/asound.conf>\n";
    }
    if (::access("/etc/alsa/conf.d/20-bluealsa.conf", R_OK) == 0) {
        body += "</etc/alsa/conf.d/20-bluealsa.conf>\n";
    }
    const std::string capPcm = resolveAlsaCapturePcm();
    if (!capPcm.empty()) {
        body += "pcm.!default {\n"
                "    type asym\n"
                "    playback.pcm \"" + alsaPcm + "\"\n"
                "    capture.pcm \"" + capPcm + "\"\n"
                "}\n";
    } else {
        body += "pcm.!default {\n"
                "    type plug\n"
                "    slave.pcm \"" + alsaPcm + "\"\n"
                "}\n";
    }

    const char *tmpPath = "/tmp/openfalcon_asound.conf.tmp";
    const char *dstPath = "/tmp/openfalcon_asound.conf";
    FILE *fp = ::fopen(tmpPath, "wb");
    if (!fp) return;
    std::fwrite(body.data(), 1, body.size(), fp);
    std::fclose(fp);
    (void)::rename(tmpPath, dstPath);
}

void DeviceHalHub::refreshAudioRoute(bool triggerCallbacks) {
    AudioRouteState prev;
    AudioRouteState curr;
    RouteChangedCallback cb;
    bool changed = false;
    bool hwDisconnect = false;
    {
        std::lock_guard<std::mutex> lk(mMutex);
        prev = mRoute;
        curr = probeAudioRouteLocked();
        if (curr.kind != prev.kind ||
            curr.alsaPcm != prev.alsaPcm ||
            curr.btMac != prev.btMac ||
            curr.btConnected != prev.btConnected ||
            curr.manualSpeakerOverride != prev.manualSpeakerOverride) {
            changed = true;
            hwDisconnect = (prev.kind != AudioOutputKind::Speaker &&
                            curr.kind == AudioOutputKind::Speaker &&
                            !curr.manualSpeakerOverride);
        }
        mRoute = curr;
        cb = mRouteChangedCb;
        mLastBtProbeMs = 0; // invalidate cached BT summary
    }
    if (changed) {
        writeDynamicAsoundConf(curr.alsaPcm);
        if (curr.kind != AudioOutputKind::BluetoothA2dp) {
            HostAudioMixer::instance().setMasterGain(1.0);
        }
        std::fprintf(stderr, "[OpenFalcon/HAL] Audio route changed: %s -> %s (pcm='%s', dev='%s', hwDisconnect=%d)\n",
                     audioOutputKindToString(prev.kind),
                     audioOutputKindToString(curr.kind),
                     curr.alsaPcm.c_str(),
                     curr.deviceName.c_str(),
                     hwDisconnect ? 1 : 0);
        if (triggerCallbacks && cb) {
            cb(prev, curr, hwDisconnect);
        }
    }
}

AudioRouteState DeviceHalHub::currentAudioRoute() const {
    std::lock_guard<std::mutex> lk(mMutex);
    return mRoute;
}

bool DeviceHalHub::setManualSpeakerOverride(bool forceSpeaker) {
    {
        std::lock_guard<std::mutex> lk(mMutex);
        mManualSpeakerOverride = forceSpeaker;
        mPendingOpenFalconSpeakerOverride = forceSpeaker;
    }
    refreshAudioRoute(/*triggerCallbacks=*/true);

    AudioRouteState routeCopy;
    StockRouteSyncCallback syncCb;
    {
        std::lock_guard<std::mutex> lk(mMutex);
        routeCopy = mRoute;
        syncCb = mStockRouteSyncCb;
    }
    if (syncCb && (routeCopy.btConnected || forceSpeaker)) {
        if (forceSpeaker) {
            syncCb(0, std::string(), std::string());
        } else {
            syncCb(4, routeCopy.btMac, routeCopy.deviceName);
        }
    }
    return true;
}

int DeviceHalHub::getVolumePercent() const {
    AudioRouteState route;
    HardwareHalConfig hal;
    {
        std::lock_guard<std::mutex> lk(mMutex);
        route = mRoute;
        hal = mProfile.hal;
    }

    if (route.kind == AudioOutputKind::BluetoothA2dp) {
        long lo = 0, hi = 127, val = 0;
        if (readBluealsaA2dpVolume(lo, hi, val) && hi > lo) {
            int pct = std::clamp(static_cast<int>(std::llround((static_cast<double>(val - lo) * 100.0) / static_cast<double>(hi - lo))), 0, 100);
            mCachedBtVolumePct = pct;
            return pct;
        }
        return mCachedBtVolumePct;
    }

    std::vector<std::string> ctrls;
    if (!hal.alsaVolumeControl.empty()) ctrls.push_back(hal.alsaVolumeControl);
    if (!hal.alsaFallbackControl.empty()) ctrls.push_back(hal.alsaFallbackControl);
    ctrls.emplace_back("Master Playback Volume");
    ctrls.emplace_back("Master");
    ctrls.emplace_back("DAC Playback Volume");
    ctrls.emplace_back("DAC");
    ctrls.emplace_back("Speaker");

    int cards[3] = {hal.alsaCard, 1, 0};
    for (int i = 0; i < 3; ++i) {
        if (i > 0 && cards[i] == hal.alsaCard) continue;
        std::string dev = "hw:" + std::to_string(cards[i]);
        long lo = 0, hi = 100, val = 0;
        std::string matchedName;
        if (readMixerElementRangeAndVal(dev.c_str(), ctrls, nullptr, lo, hi, val, &matchedName) && hi > lo) {
            int pct = 65;
            if (hal.volumeCurve == VolumeCurveKind::Rk817Db && hi >= hal.volumeRawMax) {
                pct = codecRawToPercentHal(static_cast<int>(val), hal);
            } else {
                pct = std::clamp(static_cast<int>(std::llround((static_cast<double>(val - lo) * 100.0) / static_cast<double>(hi - lo))), 0, 100);
            }
            mCachedVolumePct = pct;
            return pct;
        }
    }

    // Also try default mixer (softvol on P5)
    long lo = 0, hi = 255, val = 0;
    if (readMixerElementRangeAndVal("default", ctrls, nullptr, lo, hi, val) && hi > lo) {
        int pct = std::clamp(static_cast<int>(std::llround((static_cast<double>(val - lo) * 100.0) / static_cast<double>(hi - lo))), 0, 100);
        mCachedVolumePct = pct;
        return pct;
    }
    return mCachedVolumePct;
}

bool DeviceHalHub::setVolumePercent(int pct) {
    pct = std::clamp(pct, 0, 100);
    AudioRouteState route;
    HardwareHalConfig hal;
    {
        std::lock_guard<std::mutex> lk(mMutex);
        route = mRoute;
        hal = mProfile.hal;
    }

    if (route.kind == AudioOutputKind::BluetoothA2dp) {
        mCachedBtVolumePct = pct;
        if (writeBluealsaA2dpVolume(pct)) {
            HostAudioMixer::instance().setMasterGain(1.0);
            return true;
        }
        HostAudioMixer::instance().setMasterGain(static_cast<double>(pct) / 100.0);
        return true;
    }
    HostAudioMixer::instance().setMasterGain(1.0);

    mCachedVolumePct = pct;
    std::vector<std::string> ctrls;
    if (!hal.alsaVolumeControl.empty()) ctrls.push_back(hal.alsaVolumeControl);
    if (!hal.alsaFallbackControl.empty()) ctrls.push_back(hal.alsaFallbackControl);
    ctrls.emplace_back("Master Playback Volume");
    ctrls.emplace_back("Master");
    ctrls.emplace_back("DAC Playback Volume");
    ctrls.emplace_back("DAC");
    ctrls.emplace_back("Speaker");

    int cards[3] = {hal.alsaCard, 1, 0};
    for (int i = 0; i < 3; ++i) {
        if (i > 0 && cards[i] == hal.alsaCard) continue;
        std::string dev = "hw:" + std::to_string(cards[i]);
        if (writeMixerElementVal(dev.c_str(), ctrls, nullptr, pct, true, hal)) {
            return true;
        }
    }
    if (writeMixerElementVal("default", ctrls, nullptr, pct, false, hal)) {
        return true;
    }
    return false;
}

int DeviceHalHub::getBacklightRaw() const {
    HardwareHalConfig hal;
    {
        std::lock_guard<std::mutex> lk(mMutex);
        hal = mProfile.hal;
    }
    int maxBl = std::max(1, hal.backlightMax);
    if (!hal.backlightPath.empty()) {
        std::string txt = readSmallText(hal.backlightPath);
        if (!txt.empty()) {
            int v = std::clamp(std::atoi(txt.c_str()), 0, maxBl);
            mCachedBrightnessRaw = v;
            return v;
        }
    }
    return std::clamp(mCachedBrightnessRaw, 0, maxBl);
}

void DeviceHalHub::persistStockBrightnessConfig(int pct) const {
    const std::string val = std::to_string(std::clamp(pct, 1, 100));
    (void)detail::writeSysConfigValue("brightness", val);

    struct stat stUser{}, stData{};
    if (::stat(detail::kSysConfigPath, &stUser) == 0 &&
        ::stat("/data/cfg", &stData) == 0 && S_ISDIR(stData.st_mode)) {
        struct stat stDataCfg{};
        bool sameFile = (::stat("/data/cfg/sys_config.conf", &stDataCfg) == 0 &&
                         stDataCfg.st_dev == stUser.st_dev &&
                         stDataCfg.st_ino == stUser.st_ino);
        if (!sameFile) {
            (void)detail::writeSysConfigValueToFile("/data/cfg/sys_config.conf", "brightness", val);
        }
    }
}

void DeviceHalHub::scheduleHalScreenBrightnessSync(int pct) {
    if (::access("/usr/bin/hal-screen", X_OK) != 0) return;
    pct = std::clamp(pct, 1, 100);
    std::lock_guard<std::mutex> lk(mHalScreenSyncMtx);
    mPendingHalScreenPct = pct;
    if (!mHalScreenSyncThreadStarted) {
        mHalScreenSyncStopping = false;
        mHalScreenSyncThreadStarted = true;
        mHalScreenSyncThread = std::thread([this]() {
            for (;;) {
                int targetPct = -1;
                {
                    std::unique_lock<std::mutex> ulk(mHalScreenSyncMtx);
                    mHalScreenSyncCv.wait(ulk, [this]() {
                        return mHalScreenSyncStopping || mPendingHalScreenPct >= 0;
                    });
                    if (mHalScreenSyncStopping) break;
                    // Coalesce rapid slider drags (~90ms) so we don't fork hal-screen per tick.
                    while (!mHalScreenSyncStopping) {
                        int cur = mPendingHalScreenPct;
                        if (mHalScreenSyncCv.wait_for(ulk, std::chrono::milliseconds(90)) == std::cv_status::timeout) {
                            break;
                        }
                        if (mPendingHalScreenPct == cur && !mHalScreenSyncStopping) break;
                    }
                    if (mHalScreenSyncStopping) break;
                    targetPct = mPendingHalScreenPct;
                    mPendingHalScreenPct = -1;
                }
                if (targetPct < 1 || mLogicalScreenOff.load(std::memory_order_acquire)) {
                    continue;
                }
                char pctBuf[16];
                std::snprintf(pctBuf, sizeof(pctBuf), "%d", targetPct);
                char *const argv[] = {
                    const_cast<char *>("hal-screen"),
                    const_cast<char *>("set"),
                    pctBuf,
                    nullptr
                };
                if (runBinaryWaitTimeout("/usr/bin/hal-screen", argv, 1500) &&
                    !mLogicalScreenOff.load(std::memory_order_acquire)) {
                    const std::string rawTxt = readSmallText(resolveBacklightBrightnessPath());
                    if (!rawTxt.empty()) {
                        int hwRaw = std::atoi(rawTxt.c_str());
                        if (hwRaw > 0) {
                            mCachedBrightnessRaw = hwRaw;
                            mSavedPreOffBrightnessRaw.store(hwRaw, std::memory_order_release);
                            mUserBrightnessRawExpected.store(hwRaw, std::memory_order_release);
                        }
                    }
                }
            }
        });
    }
    mHalScreenSyncCv.notify_one();
}

void DeviceHalHub::stopHalScreenSyncWorker() {
    std::thread toJoin;
    {
        std::lock_guard<std::mutex> lk(mHalScreenSyncMtx);
        if (!mHalScreenSyncThreadStarted) return;
        mHalScreenSyncStopping = true;
        mHalScreenSyncCv.notify_all();
    }
    if (mHalScreenSyncThread.joinable()) {
        mHalScreenSyncThread.join();
    }
    std::lock_guard<std::mutex> lk(mHalScreenSyncMtx);
    mHalScreenSyncThreadStarted = false;
    mHalScreenSyncStopping = false;
    mPendingHalScreenPct = -1;
}

bool DeviceHalHub::setBacklightRawInternal(int raw, bool syncStockStore) {
    HardwareHalConfig hal;
    {
        std::lock_guard<std::mutex> lk(mMutex);
        hal = mProfile.hal;
    }
    int maxBl = std::max(1, hal.backlightMax);
    int clamped = std::clamp(raw, 0, maxBl);
    mCachedBrightnessRaw = clamped;
    if (clamped > 0) {
        mSavedPreOffBrightnessRaw.store(clamped, std::memory_order_release);
    }

    bool wrote = false;
    if (!hal.backlightPath.empty()) {
        if (FILE *fp = ::fopen(hal.backlightPath.c_str(), "w")) {
            std::fprintf(fp, "%d\n", clamped);
            ::fclose(fp);
            wrote = true;
        }
    }
    if (clamped > 0 && ::access("/usr/bin/hal-screen", X_OK) == 0) {
        static bool sCheckedScreen = false;
        if (!sCheckedScreen) {
            sCheckedScreen = true;
            char *const onArgv[] = {
                const_cast<char *>("hal-screen"),
                const_cast<char *>("on"),
                nullptr
            };
            (void)runBinaryWaitTimeout("/usr/bin/hal-screen", onArgv, 1500);
        }
    }
    if (syncStockStore && clamped > 0) {
        int pct = std::clamp(static_cast<int>(std::lround((static_cast<double>(clamped) * 100.0) / static_cast<double>(maxBl))), 1, 100);
        mUserBrightnessPct.store(pct, std::memory_order_release);
        mUserBrightnessRawExpected.store(clamped, std::memory_order_release);
        mUserBrightnessSetMs.store(halNowMs(), std::memory_order_release);
        persistStockBrightnessConfig(pct);
        scheduleHalScreenBrightnessSync(pct);
    }
    return wrote;
}

bool DeviceHalHub::setBacklightRaw(int raw) {
    return setBacklightRawInternal(raw, /*syncStockStore=*/true);
}

int DeviceHalHub::getBrightnessPercent() const {
    int maxBl = 255;
    {
        std::lock_guard<std::mutex> lk(mMutex);
        maxBl = std::max(1, mProfile.hal.backlightMax);
    }
    int raw = getBacklightRaw();
    const int userPct = mUserBrightnessPct.load(std::memory_order_acquire);
    const int expectedRaw = mUserBrightnessRawExpected.load(std::memory_order_acquire);
    const int64_t setAgeMs = halNowMs() - mUserBrightnessSetMs.load(std::memory_order_acquire);
    if (userPct >= 1 && userPct <= 100 && raw > 5 &&
        ((expectedRaw > 0 && std::abs(raw - expectedRaw) <= 6) || (setAgeMs >= 0 && setAgeMs < 1500))) {
        return userPct;
    }
    return std::clamp(static_cast<int>(std::lround((static_cast<double>(raw) * 100.0) / static_cast<double>(maxBl))), 1, 100);
}

bool DeviceHalHub::setBrightnessPercent(int pct) {
    int maxBl = 255;
    {
        std::lock_guard<std::mutex> lk(mMutex);
        maxBl = std::max(1, mProfile.hal.backlightMax);
    }
    pct = std::clamp(pct, 1, 100);
    int raw = std::clamp(static_cast<int>(std::lround((static_cast<double>(pct) * static_cast<double>(maxBl)) / 100.0)), 1, maxBl);
    mUserBrightnessPct.store(pct, std::memory_order_release);
    mUserBrightnessRawExpected.store(raw, std::memory_order_release);
    mUserBrightnessSetMs.store(halNowMs(), std::memory_order_release);
    bool ok = setBacklightRawInternal(raw, /*syncStockStore=*/false);
    persistStockBrightnessConfig(pct);
    scheduleHalScreenBrightnessSync(pct);
    return ok;
}

PenGripHand DeviceHalHub::getGripHand() const {
    std::lock_guard<std::mutex> lk(mMutex);
    if (mWindow) return mWindow->gripHand();
    return queryGripHand();
}

bool DeviceHalHub::setGripHand(PenGripHand hand) {
    WlCairoWindow *win = nullptr;
    RuntimePlatformProfile profCopy;
    bool supportsLeft = true;
    {
        std::lock_guard<std::mutex> lk(mMutex);
        win = mWindow;
        profCopy = mProfile;
        supportsLeft = mProfile.supportsLeftHandMode;
    }
    if (!supportsLeft) hand = PenGripHand::Right;
    saveGripHand(hand);
    syncWestonSpinConf(hand, profCopy, /*forceCreate=*/profCopy.quirks.westonHandlesSpinRotation);
    if (win) {
        win->setGripHand(hand);
        setActiveWindowRotated180(win->isRotated180());
        win->markDirty();
    }
    JQuick::setCustomEnvBool("IsRightHandMode", hand == PenGripHand::Right);
    return true;
}

HalBatteryStatus DeviceHalHub::getBatteryStatus() const {
    HalBatteryStatus st;
    std::vector<std::string> paths;
    {
        std::lock_guard<std::mutex> lk(mMutex);
        paths = mProfile.hal.batteryPaths;
    }
    for (const auto &bp : paths) {
        if (bp.empty()) continue;
        std::string capTxt = readSmallText(bp + "/capacity");
        if (!capTxt.empty()) {
            st.level = std::clamp(std::atoi(capTxt.c_str()), 0, 100);
            std::string statusTxt = readSmallText(bp + "/status");
            st.charging = (statusTxt.find("Charging") != std::string::npos ||
                           statusTxt.find("Full") != std::string::npos);
            return st;
        }
    }
    return st;
}

HalWifiSummary DeviceHalHub::getWifiSummary(bool forceRefresh) const {
    int64_t now = halNowMs();
    std::string iface;
    {
        std::lock_guard<std::mutex> lk(mMutex);
        if (!forceRefresh && mLastWifiProbeMs > 0 && (now - mLastWifiProbeMs) < 1500) {
            return mCachedWifi;
        }
        iface = mProfile.hal.wifiIface.empty() ? std::string("wlan0") : mProfile.hal.wifiIface;
    }

    HalWifiSummary res;
    bool ifaceExists = false;
    const bool iffUp = isWifiIfaceUp(iface, &ifaceExists);
    if (!ifaceExists) {
        res.enabled = false;
        res.connected = false;
    } else {
        if (!iffUp) {
            healStrandedWifiIfNeeded(iface);
        }
        res.enabled = iffUp;
        std::string out = runFastCmdCapture("wpa_cli -i " + iface + " status 2>/dev/null");
        if (!out.empty()) {
            auto extractField = [&](const char *key) -> std::string {
                std::string k = std::string(key) + "=";
                size_t searchFrom = 0;
                size_t pos = std::string::npos;
                while ((pos = out.find(k, searchFrom)) != std::string::npos) {
                    if (pos == 0 || out[pos - 1] == '\n') break;
                    searchFrom = pos + 1;
                }
                if (pos == std::string::npos) return {};
                size_t start = pos + k.size();
                size_t end = out.find('\n', start);
                std::string val = (end == std::string::npos) ? out.substr(start) : out.substr(start, end - start);
                while (!val.empty() && (val.back() == '\r' || val.back() == ' ')) val.pop_back();
                return val;
            };
            std::string state = extractField("wpa_state");
            res.enabled = iffUp && (state != "INTERFACE_DISABLED");
            res.ssid = extractField("ssid");
            res.ip = extractField("ip_address");
            res.connected = res.enabled && (state == "COMPLETED");
        }
    }

    std::lock_guard<std::mutex> lk(mMutex);
    mCachedWifi = res;
    mLastWifiProbeMs = now;
    return res;
}

bool DeviceHalHub::setWifiEnabled(bool enable) {
    mUserDisabledWifi.store(!enable, std::memory_order_release);
    (void)detail::writeSysConfigValue("wifi", enable ? "1" : "0");

    ConnectivityToggleHook hook;
    std::string iface;
    {
        std::lock_guard<std::mutex> lk(mMutex);
        hook = mWifiToggleHook;
        iface = mProfile.hal.wifiIface.empty() ? std::string("wlan0") : mProfile.hal.wifiIface;
        mLastWifiProbeMs = 0;
    }
    if (hook && hook(enable)) {
        return true;
    }
    std::string cmd = "ifconfig " + iface + (enable ? " up" : " down") + " >/dev/null 2>&1";
    bool ok = (::system(cmd.c_str()) == 0);
    if (enable) {
        (void)::system(("wpa_cli -i " + iface + " enable_network all >/dev/null 2>&1").c_str());
        (void)::system(("wpa_cli -i " + iface + " reconnect >/dev/null 2>&1").c_str());
    }
    return ok;
}

HalBluetoothSummary DeviceHalHub::getBluetoothSummary(bool forceRefresh) const {
    int64_t now = halNowMs();
    AudioRouteState route;
    {
        std::lock_guard<std::mutex> lk(mMutex);
        if (!forceRefresh && mLastBtProbeMs > 0 && (now - mLastBtProbeMs) < 1500) {
            return mCachedBt;
        }
        route = mRoute;
    }

    HalBluetoothSummary res;
    res.supported = (::access("/sys/class/bluetooth/hci0", F_OK) == 0);
    if (res.supported) {
        if (route.btConnected) {
            res.enabled = true;
            res.connected = true;
            res.deviceName = route.deviceName;
            res.deviceMac = route.btMac;
        } else {
            std::string hci = runFastCmdCapture("hciconfig hci0 2>/dev/null");
            res.enabled = (hci.find("UP RUNNING") != std::string::npos);
        }
    }

    std::lock_guard<std::mutex> lk(mMutex);
    mCachedBt = res;
    mLastBtProbeMs = now;
    return res;
}

bool DeviceHalHub::setBluetoothEnabled(bool enable) {
    ConnectivityToggleHook hook;
    {
        std::lock_guard<std::mutex> lk(mMutex);
        hook = mBtToggleHook;
        mLastBtProbeMs = 0;
    }
    if (hook && hook(enable)) {
        return true;
    }
    if (::access("/usr/bin/bluetoothctl", X_OK) == 0) {
        if (::system(enable ? "bluetoothctl power on >/dev/null 2>&1"
                            : "bluetoothctl power off >/dev/null 2>&1") == 0) {
            return true;
        }
    }
    return ::system(enable ? "hciconfig hci0 up >/dev/null 2>&1"
                           : "hciconfig hci0 down >/dev/null 2>&1") == 0;
}

void DeviceHalHub::setRouteChangedCallback(RouteChangedCallback cb) {
    std::lock_guard<std::mutex> lk(mMutex);
    mRouteChangedCb = std::move(cb);
}

void DeviceHalHub::setStockRouteSyncCallback(StockRouteSyncCallback cb) {
    std::lock_guard<std::mutex> lk(mMutex);
    mStockRouteSyncCb = std::move(cb);
}

void DeviceHalHub::setWifiToggleHook(ConnectivityToggleHook hook) {
    std::lock_guard<std::mutex> lk(mMutex);
    mWifiToggleHook = std::move(hook);
}

void DeviceHalHub::setBluetoothToggleHook(ConnectivityToggleHook hook) {
    std::lock_guard<std::mutex> lk(mMutex);
    mBtToggleHook = std::move(hook);
}

void DeviceHalHub::setPowerMenuHandler(std::function<void()> cb) {
    std::lock_guard<std::mutex> lk(mMutex);
    mPowerMenuHandler = std::move(cb);
}

void DeviceHalHub::triggerPowerMenu() {
    std::function<void()> cb;
    {
        std::lock_guard<std::mutex> lk(mMutex);
        cb = mPowerMenuHandler;
    }
    if (cb) cb();
}

void DeviceHalHub::setHomeKeyHandler(std::function<void()> cb) {
    std::lock_guard<std::mutex> lk(mMutex);
    mHomeKeyHandler = std::move(cb);
}

void DeviceHalHub::setRawKeyHandler(RawKeyCallback cb) {
    std::lock_guard<std::mutex> lk(mMutex);
    mRawKeyCb = std::move(cb);
    if (mInitialized && mRawKeyCb) {
        if (mInotifyFd >= 0 && mInputInotifyWd < 0) {
            mInputInotifyWd = ::inotify_add_watch(
                mInotifyFd, "/dev/input",
                IN_CREATE | IN_DELETE | IN_ATTRIB);
        }
        if (mKeyEvdevDevs.empty()) {
            rescanInputKeyDevicesLocked();
        }
    }
}

void DeviceHalHub::setHomeLongPressHandler(std::function<void()> cb) {
    std::lock_guard<std::mutex> lk(mMutex);
    mHomeLongPressHandler = std::move(cb);
}

void DeviceHalHub::setMediaKeyHandler(std::function<void(const char *action)> cb) {
    std::lock_guard<std::mutex> lk(mMutex);
    mMediaKeyHandler = std::move(cb);
}

void DeviceHalHub::setPowerShortPressHandler(std::function<void()> cb) {
    std::lock_guard<std::mutex> lk(mMutex);
    mPowerShortPressHandler = std::move(cb);
}

void DeviceHalHub::setScreenWakeHandler(std::function<void()> cb) {
    std::lock_guard<std::mutex> lk(mMutex);
    mScreenWakeHandler = std::move(cb);
}

std::string DeviceHalHub::resolveBacklightBrightnessPath() const {
    std::lock_guard<std::mutex> lk(mMutex);
    if (!mProfile.hal.backlightPath.empty()) {
        return mProfile.hal.backlightPath;
    }
    return "/sys/class/backlight/backlight/brightness";
}

std::string DeviceHalHub::resolveBacklightPowerPath() const {
    std::string bpath = resolveBacklightBrightnessPath();
    size_t sl = bpath.rfind('/');
    if (sl != std::string::npos && sl > 0) {
        return bpath.substr(0, sl) + "/bl_power";
    }
    return "/sys/class/backlight/backlight/bl_power";
}

bool DeviceHalHub::isScreenOff() const {
    const int64_t now = halNowMs();
    const int64_t lastMs = mLastScreenTransitionMs.load(std::memory_order_acquire);
    if (lastMs > 0 && now >= lastMs && (now - lastMs) < 350) {
        return mLogicalScreenOff.load(std::memory_order_acquire);
    }
    const int64_t lastProbe = mLastScreenProbeMs.load(std::memory_order_acquire);
    if (lastProbe > 0 && now >= lastProbe && (now - lastProbe) < 400) {
        return mLogicalScreenOff.load(std::memory_order_acquire);
    }
    mLastScreenProbeMs.store(now, std::memory_order_release);

    const std::string westonConf = readSmallText("/tmp/.weston_drm.conf");
    if (!westonConf.empty()) {
        if (westonConf.rfind("compositor:state:off", 0) == 0) {
            mLogicalScreenOff.store(true, std::memory_order_release);
            return true;
        }
    }

    const std::string blPower = readSmallText(resolveBacklightPowerPath());
    const std::string blBright = readSmallText(resolveBacklightBrightnessPath());
    if (!blPower.empty() && std::atoi(blPower.c_str()) != 0) {
        mLogicalScreenOff.store(true, std::memory_order_release);
        return true;
    }
    if (!blBright.empty() && std::atoi(blBright.c_str()) <= 0) {
        mLogicalScreenOff.store(true, std::memory_order_release);
        return true;
    }

    if (!westonConf.empty() && westonConf.rfind("compositor:state:on", 0) == 0) {
        mLogicalScreenOff.store(false, std::memory_order_release);
        return false;
    }

    // Some platforms (e.g. RK3562 Y02-1 X7 Pro) have /usr/bin/hal-screen using modetest DPMS
    // without writing /tmp/.weston_drm.conf. If bl_power is active (0 or absent) and brightness > 0
    // outside the brief transition guard, the display is physically on (including external wakes).
    if ((blPower.empty() || std::atoi(blPower.c_str()) == 0) &&
        !blBright.empty() && std::atoi(blBright.c_str()) > 0) {
        mLogicalScreenOff.store(false, std::memory_order_release);
        return false;
    }

    return mLogicalScreenOff.load(std::memory_order_acquire);
}

bool DeviceHalHub::isScreenDimmed() const {
    if (isScreenOff()) return false;
    int maxBl = 255;
    {
        std::lock_guard<std::mutex> lk(mMutex);
        maxBl = std::max(1, mProfile.hal.backlightMax);
    }
    const std::string rawTxt = readSmallText(resolveBacklightBrightnessPath());
    if (rawTxt.empty()) return false;
    const int raw = std::atoi(rawTxt.c_str());
    const int cachedPct = std::clamp(
        static_cast<int>(std::lround((static_cast<double>(mCachedBrightnessRaw) * 100.0) / static_cast<double>(maxBl))),
        1, 100);
    return (raw > 0 && raw <= 5 && cachedPct > 8);
}

void DeviceHalHub::healStrandedWifiIfNeeded(const std::string &iface) const {
    if (iface.empty()) return;
    if (mLogicalScreenOff.load(std::memory_order_acquire) ||
        mUserDisabledWifi.load(std::memory_order_acquire)) {
        return;
    }
    bool exists = false;
    if (isWifiIfaceUp(iface, &exists) || !exists) {
        return;
    }
    // Leave interface alone while stock bes_dev_suspend / sleep transition is legitimately active.
    if (::access("/tmp/.bes2600_suspended", F_OK) == 0 ||
        ::access("/tmp/wifi_status", F_OK) == 0) {
        return;
    }
    if (detail::readSysConfigValue("wifi") != "1") {
        return;
    }
    const int64_t now = halNowMs();
    int64_t prev = mLastWifiAutoHealMs.load(std::memory_order_acquire);
    if (prev > 0 && (now - prev) < 30000) {
        return;
    }
    if (!mLastWifiAutoHealMs.compare_exchange_strong(prev, now, std::memory_order_acq_rel)) {
        return;
    }
    std::string cmd = "ifconfig " + iface + " up >/dev/null 2>&1; "
                      "wpa_cli -i " + iface + " enable_network all >/dev/null 2>&1; "
                      "wpa_cli -i " + iface + " reconnect >/dev/null 2>&1";
    spawnDetachedShell(cmd.c_str());
}

int64_t DeviceHalHub::pollScreenAndTouchHealth(int64_t nowMs) {
    const bool hasHalScreen = (::access("/usr/bin/hal-screen", X_OK) == 0);
    WlCairoWindow *win = nullptr;
    std::string blPath;
    std::string wifiIface = "wlan0";
    std::function<void()> wakeCb;
    bool initialized = false;
    {
        std::lock_guard<std::mutex> lk(mMutex);
        initialized = mInitialized;
        win = mWindow;
        blPath = mProfile.hal.backlightPath;
        if (!mProfile.hal.wifiIface.empty()) wifiIface = mProfile.hal.wifiIface;
        wakeCb = mScreenWakeHandler;
    }
    if (!initialized || blPath.empty() || !hasHalScreen) {
        return -1;
    }

    const bool hasWritableTouchSuspend = !writableTouchSuspendNodes().empty();
    const bool needsPeriodicPoll = hasWritableTouchSuspend || (win && win->isSelfManagedWestonActive());
    constexpr int64_t kHealthIntervalMs = 1500;
    const int64_t nextRet = needsPeriodicPoll ? kHealthIntervalMs : -1;

    if (mLastHealthCheckMs > 0) {
        if (!needsPeriodicPoll) {
            return -1;
        }
        if ((nowMs - mLastHealthCheckMs) < kHealthIntervalMs) {
            return kHealthIntervalMs - (nowMs - mLastHealthCheckMs);
        }
    }
    mLastHealthCheckMs = nowMs;

    const std::string blTxt = readSmallText(blPath);
    if (blTxt.empty()) return nextRet;
    const int blVal = std::atoi(blTxt.c_str());

    if (mLogicalScreenOff.load(std::memory_order_acquire)) {
        if (blVal <= 0) {
            mLastObservedPhysicalOff.store(true, std::memory_order_release);
        }
        return nextRet;
    }

    if (blVal <= 0) {
        mLastObservedPhysicalOff.store(true, std::memory_order_release);
        if (win) win->setScreenPower(false);
        return nextRet;
    }

    const bool extWoke = mLastObservedPhysicalOff.exchange(false, std::memory_order_acq_rel);
    if (extWoke) {
        // Panel is already awake; do NOT call /usr/bin/hal-screen on (which re-touches /tmp/.screen_state).
        if (win) {
            win->onDisplayHardwareWoke();
        }
        if (wakeCb) {
            wakeCb();
        }
        healStrandedWifiIfNeeded(wifiIface);
    }

    if (hasWritableTouchSuspend && isAnyTouchscreenSuspended() && nowMs >= mTouchResumeCooldownUntilMs) {
        mTouchResumeCooldownUntilMs = nowMs + 8000;
        std::thread([]() {
            char *const onArgv[] = {
                const_cast<char *>("hal-screen"),
                const_cast<char *>("on"),
                nullptr
            };
            (void)runBinaryWaitTimeout("/usr/bin/hal-screen", onArgv, 1500);
            ::usleep(60000);
            resumeKnownTouchscreenNodes();
        }).detach();
    }
    return nextRet;
}

bool DeviceHalHub::setScreenOff(bool off) {
    const int64_t now = halNowMs();
    const bool wasLogicalOff = mLogicalScreenOff.exchange(off, std::memory_order_acq_rel);
    const bool wasPhysOff = mLastObservedPhysicalOff.load(std::memory_order_acquire);
    mLastScreenTransitionMs.store(now, std::memory_order_release);
    mLastScreenProbeMs.store(now, std::memory_order_release);

    WlCairoWindow *win = nullptr;
    {
        std::lock_guard<std::mutex> lk(mMutex);
        win = mWindow;
    }

    const bool hasHalScreen = (::access("/usr/bin/hal-screen", X_OK) == 0);
    const bool hasScreenOnoff = (::access("/usr/bin/screen_onoff", X_OK) == 0);
    const bool hasWestonConf = (::access("/tmp/.weston_drm.conf", F_OK) == 0);

    if (off) {
        if (win) win->setScreenPower(false);
        mLastObservedPhysicalOff.store(true, std::memory_order_release);
        const std::string curBlTxt = readSmallText(resolveBacklightBrightnessPath());
        const int curBlRaw = !curBlTxt.empty() ? std::atoi(curBlTxt.c_str()) : 0;
        if (curBlRaw > 0) {
            mSavedPreOffBrightnessRaw.store(curBlRaw, std::memory_order_release);
        } else if (mSavedPreOffBrightnessRaw.load(std::memory_order_acquire) <= 0) {
            mSavedPreOffBrightnessRaw.store(std::max(12, mCachedBrightnessRaw), std::memory_order_release);
        }

        if (hasHalScreen) {
            spawnDetachedShell("/usr/bin/hal-screen off");
        } else if (hasScreenOnoff) {
            spawnDetachedShell("/usr/bin/screen_onoff off");
        } else {
            if (hasWestonConf) {
                writeSmallText("/tmp/.weston_drm.conf", "compositor:state:off\n");
            }
            writeSmallText(resolveBacklightPowerPath(), "4\n");
            writeSmallText(resolveBacklightBrightnessPath(), "0\n");
        }
        return true;
    }

    mLastObservedPhysicalOff.store(false, std::memory_order_release);
    // Never write to sitronix_ts_spi.0/ts_suspend before /usr/bin/hal-screen on powers the MIPI-DSI bridge,
    // or TDDI SPI firmware download fails (`sitronix_spi_hdl_fw fail`).
    if (!hasHalScreen) {
        resumeKnownTouchscreenNodes();
        writeSmallText(resolveBacklightPowerPath(), "0\n");
    }
    if (hasWestonConf) {
        writeSmallText("/tmp/.weston_drm.conf", "compositor:state:on\n");
    }
    int restoreRaw = mSavedPreOffBrightnessRaw.load(std::memory_order_acquire);
    if (restoreRaw <= 0) restoreRaw = std::max(12, mCachedBrightnessRaw);
    const std::string blPath = resolveBacklightBrightnessPath();
    const std::string curBlTxt = blPath.empty() ? std::string() : readSmallText(blPath);
    const int curBlRaw = !curBlTxt.empty() ? std::atoi(curBlTxt.c_str()) : -1;

    // Fast path: display is already powered on; never re-invoke hal-screen on or rebound/kill self-managed Weston.
    if (!wasLogicalOff && !wasPhysOff && curBlRaw > 0) {
        if (!blPath.empty() && curBlRaw < restoreRaw && isScreenDimmed()) {
            writeSmallText(blPath, (std::to_string(restoreRaw) + "\n").c_str());
        }
        if (win) {
            win->setScreenPower(true);
            win->markDirty();
        }
        return true;
    }

    if (!hasHalScreen && !hasScreenOnoff) {
        if (curBlRaw <= 0 && !blPath.empty()) {
            writeSmallText(blPath, (std::to_string(restoreRaw) + "\n").c_str());
        }
    }
    if (hasHalScreen) {
        char *const onArgv[] = {
            const_cast<char *>("hal-screen"),
            const_cast<char *>("on"),
            nullptr
        };
        (void)runBinaryWaitTimeout("/usr/bin/hal-screen", onArgv, 1500);
        ::usleep(60000);
        resumeKnownTouchscreenNodes();
        if (!blPath.empty()) {
            const std::string wakeBlTxt = readSmallText(blPath);
            const int wakeBlRaw = !wakeBlTxt.empty() ? std::atoi(wakeBlTxt.c_str()) : 0;
            if (wakeBlRaw <= 0) {
                writeSmallText(blPath, (std::to_string(restoreRaw) + "\n").c_str());
            }
        }
        spawnDetachedShell(
            "if [ -e /tmp/.bes2600_suspended ] || [ -e /tmp/wifi_status ]; then /usr/bin/system_post_wakeup; fi; "
            "if [ -x /usr/bin/hal-gsensor ]; then /usr/bin/hal-gsensor wakeup 0; fi");
    } else if (hasScreenOnoff) {
        std::string cmd = "/usr/bin/screen_onoff on";
        if (!blPath.empty()) {
            cmd += "; b=$(cat '" + blPath + "' 2>/dev/null || echo 0); "
                   "[ \"${b:-0}\" -le 0 ] 2>/dev/null && echo " + std::to_string(restoreRaw) + " > '" + blPath + "'";
        }
        spawnDetachedShell(cmd.c_str());
    }

    if (win) {
        win->onDisplayHardwareWoke();
    }

    std::string wakeWifiIface = "wlan0";
    std::function<void()> wakeCb;
    {
        std::lock_guard<std::mutex> lk(mMutex);
        if (!mProfile.hal.wifiIface.empty()) wakeWifiIface = mProfile.hal.wifiIface;
        wakeCb = mScreenWakeHandler;
    }
    healStrandedWifiIfNeeded(wakeWifiIface);
    if (wakeCb) wakeCb();
    return true;
}

} // namespace openfalcon
