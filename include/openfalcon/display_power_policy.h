// SPDX-License-Identifier: MIT
#pragma once

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <dirent.h>
#include <fcntl.h>
#include <string>
#include <unistd.h>

namespace openfalcon::display_power {

enum class DrmDpmsState : uint8_t {
    Unknown = 0,
    On = 1,
    Off = 2,
};

enum class SelfWestonCommitGate : uint8_t {
    Allow = 0,
    BlockScreenOff = 1,
    DeferWaitForDpmsOn = 2,
};

enum class TouchResumeAction : uint8_t {
    None = 0,
    ResumeDirectlyAfterSettle = 1,
    RunHalScreenOnThenResume = 2,
};

struct DisplayHardwareSample {
    int backlightRaw = -1; // -1 = unknown/unreadable
    int blPower = 0;       // 0 = active (FB_BLANK_UNBLANK), non-zero = off
    DrmDpmsState drmDpms = DrmDpmsState::Unknown;
    int westonConfState = -1; // -1 = absent/other, 0 = off, 1 = on
    bool anyTouchSuspended = false;
};

struct ExternalHealthTransition {
    bool nextLogicalOff = false;
    bool nextObservedPhysOff = false;
    bool transitionedToOff = false;
    bool externalWoke = false;
};

inline std::string trimAsciiLocal(const std::string &raw) {
    size_t start = 0;
    while (start < raw.size() && std::isspace(static_cast<unsigned char>(raw[start]))) {
        ++start;
    }
    size_t end = raw.size();
    while (end > start &&
           (std::isspace(static_cast<unsigned char>(raw[end - 1])) || raw[end - 1] == '\0')) {
        --end;
    }
    return raw.substr(start, end - start);
}

inline std::string toLowerAsciiLocal(std::string s) {
    for (char &c : s) {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    return s;
}

inline DrmDpmsState parseDrmDpmsText(const std::string &raw) {
    const std::string t = toLowerAsciiLocal(trimAsciiLocal(raw));
    if (t == "on") {
        return DrmDpmsState::On;
    }
    if (t == "off" || t == "suspend" || t == "standby") {
        return DrmDpmsState::Off;
    }
    return DrmDpmsState::Unknown;
}

inline int parseWestonDrmConfState(const std::string &raw) {
    if (raw.rfind("compositor:state:off", 0) == 0) {
        return 0;
    }
    if (raw.rfind("compositor:state:on", 0) == 0) {
        return 1;
    }
    return -1;
}

inline std::string readSysfsTokenFast(const std::string &path) {
    if (path.empty()) return {};
    const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) return {};
    char buf[64]{};
    const ssize_t n = ::read(fd, buf, sizeof(buf) - 1);
    ::close(fd);
    if (n <= 0) return {};
    return std::string(buf, static_cast<size_t>(n));
}

inline std::string resolveConnectedDrmDpmsPath(const std::string &drmDevice) {
    std::string card = "card0";
    if (!drmDevice.empty()) {
        const size_t sl = drmDevice.rfind('/');
        card = (sl != std::string::npos) ? drmDevice.substr(sl + 1) : drmDevice;
        if (card.empty()) card = "card0";
    }
    const std::string prefix = card + "-";
    DIR *d = ::opendir("/sys/class/drm");
    if (!d) return {};

    std::string found;
    struct dirent *ent = nullptr;
    while ((ent = ::readdir(d)) != nullptr) {
        if (ent->d_name[0] == '.') continue;
        std::string nm(ent->d_name);
        if (nm.rfind(prefix, 0) != 0) continue;
        if (nm.find("Writeback") != std::string::npos) continue;

        const std::string statusPath = "/sys/class/drm/" + nm + "/status";
        const std::string status = toLowerAsciiLocal(trimAsciiLocal(readSysfsTokenFast(statusPath)));
        if (status.rfind("connected", 0) != 0) continue;

        const std::string dpmsPath = "/sys/class/drm/" + nm + "/dpms";
        if (::access(dpmsPath.c_str(), R_OK) == 0) {
            found = dpmsPath;
            break;
        }
    }
    ::closedir(d);
    return found;
}

inline DrmDpmsState readDrmConnectorDpmsState(const std::string &dpmsPath) {
    if (dpmsPath.empty()) return DrmDpmsState::Unknown;
    const int fd = ::open(dpmsPath.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) return DrmDpmsState::Unknown;
    char buf[32]{};
    const ssize_t n = ::read(fd, buf, sizeof(buf) - 1);
    ::close(fd);
    if (n <= 0) return DrmDpmsState::Unknown;
    return parseDrmDpmsText(std::string(buf, static_cast<size_t>(n)));
}

inline bool evaluatePhysicalScreenOff(const DisplayHardwareSample &s, bool prevLogicalOff) {
    if (s.westonConfState == 0) return true;
    if (s.blPower != 0) return true;
    if (s.backlightRaw == 0) return true;
    if (s.westonConfState == 1) return false;
    if (s.blPower == 0 && s.backlightRaw > 0) return false;
    return prevLogicalOff;
}

inline SelfWestonCommitGate evaluateSelfWestonCommitGate(bool selfManagedWeston,
                                                         bool wlScreenPowerOff,
                                                         const DisplayHardwareSample &s,
                                                         int64_t dpmsWaitElapsedMs,
                                                         int64_t maxDpmsWaitMs = 450) {
    if (!selfManagedWeston) {
        return wlScreenPowerOff ? SelfWestonCommitGate::BlockScreenOff
                                : SelfWestonCommitGate::Allow;
    }
    if (wlScreenPowerOff || s.blPower != 0 || s.backlightRaw == 0) {
        return SelfWestonCommitGate::BlockScreenOff;
    }
    if (s.drmDpms == DrmDpmsState::Off && dpmsWaitElapsedMs < maxDpmsWaitMs) {
        return SelfWestonCommitGate::DeferWaitForDpmsOn;
    }
    return SelfWestonCommitGate::Allow;
}

inline TouchResumeAction evaluateTouchResumeAction(bool hasWritableTouchSuspend,
                                                   const DisplayHardwareSample &s) {
    if (!hasWritableTouchSuspend || !s.anyTouchSuspended) {
        return TouchResumeAction::None;
    }
    if (s.blPower != 0 || s.backlightRaw == 0) {
        return TouchResumeAction::None;
    }
    if (s.drmDpms == DrmDpmsState::On) {
        return TouchResumeAction::ResumeDirectlyAfterSettle;
    }
    return TouchResumeAction::RunHalScreenOnThenResume;
}

inline ExternalHealthTransition evaluateExternalHealthTransition(bool wasLogicalOff,
                                                                   bool wasObservedPhysOff,
                                                                   int64_t sinceLastTransitionMs,
                                                                   const DisplayHardwareSample &s,
                                                                   int64_t turnOffGuardMs = 450) {
    const bool hwOff = (s.westonConfState == 0) || (s.blPower != 0) || (s.backlightRaw == 0);
    if (hwOff) {
        return ExternalHealthTransition{
            /*nextLogicalOff=*/true,
            /*nextObservedPhysOff=*/true,
            /*transitionedToOff=*/!wasObservedPhysOff,
            /*externalWoke=*/false,
        };
    }
    if (wasLogicalOff && sinceLastTransitionMs >= 0 && sinceLastTransitionMs < turnOffGuardMs) {
        // Async `hal-screen off` has not dropped backlight yet; stay logically off during the guard window.
        return ExternalHealthTransition{
            /*nextLogicalOff=*/true,
            /*nextObservedPhysOff=*/wasObservedPhysOff,
            /*transitionedToOff=*/false,
            /*externalWoke=*/false,
        };
    }
    if (s.backlightRaw > 0 || s.westonConfState == 1) {
        const bool woke = wasLogicalOff || wasObservedPhysOff;
        return ExternalHealthTransition{
            /*nextLogicalOff=*/false,
            /*nextObservedPhysOff=*/false,
            /*transitionedToOff=*/false,
            /*externalWoke=*/woke,
        };
    }
    return ExternalHealthTransition{
        /*nextLogicalOff=*/wasLogicalOff,
        /*nextObservedPhysOff=*/wasObservedPhysOff,
        /*transitionedToOff=*/false,
        /*externalWoke=*/false,
    };
}

} // namespace openfalcon::display_power
