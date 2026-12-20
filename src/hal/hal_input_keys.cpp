// SPDX-License-Identifier: MIT
#include "openfalcon/device_hal.h"
#include "device_hal_internal.h"

#include <cerrno>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <linux/input.h>
#include <sys/inotify.h>
#include <sys/ioctl.h>
#include <unistd.h>

namespace openfalcon {

namespace {

using hal_internal::halNowMs;

bool hasEvBit(const unsigned long *bits, size_t words, int bit) {
    if (bit < 0) return false;
    constexpr size_t bitsPerWord = sizeof(unsigned long) * 8;
    size_t idx = static_cast<size_t>(bit) / bitsPerWord;
    if (idx >= words) return false;
    return (bits[idx] & (1UL << (static_cast<size_t>(bit) % bitsPerWord))) != 0;
}

} // namespace

void DeviceHalHub::closeInputKeyDevicesLocked() {
    for (auto &d : mKeyEvdevDevs) {
        if (d.fd >= 0) ::close(d.fd);
    }
    mKeyEvdevDevs.clear();
    mKeyState.reset();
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
                const bool screenOff = isScreenOff();
                const bool asleep = screenOff || isScreenDimmed();
                hal_key::HalKeyDispatchResult res;
                {
                    std::lock_guard<std::mutex> lk(mMutex);
                    res = mKeyState.onKeyEvent(code, down, now, screenOff, asleep,
                                               keyMon, hasRawKey, hal);
                }
                if (res.emitRawKey) {
                    rawKeyEvents.push_back(RawKeyEvItem{std::move(res.rawKeyName), down, static_cast<uint32_t>(code)});
                }
                if (res.wakeScreen) {
                    setScreenOff(false);
                } else if (res.firePowerShort) {
                    firePowerShort = true;
                }
                if (res.fireHome) fireHome = true;
                if (res.mediaAction) mediaActions.push_back(res.mediaAction);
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
        mergeMs(mKeyState.onTimerTick(now, mEnableKeyMonitor, triggerHomeLong, triggerPwr));
        if (triggerHomeLong) {
            homeLongCb = mHomeLongPressHandler;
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

} // namespace openfalcon
