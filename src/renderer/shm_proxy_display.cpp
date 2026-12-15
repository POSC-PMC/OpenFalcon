// SPDX-License-Identifier: MIT
#include "openfalcon/shm_proxy_display.h"
#include "openfalcon/vhal.h"

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

namespace openfalcon {

namespace {

ShmProxyDisplayBackend *g_activeShmProxy = nullptr;

int64_t shmMonotonicMs() {
    struct timespec ts{};
    ::clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<int64_t>(ts.tv_sec) * 1000LL + ts.tv_nsec / 1000000LL;
}

int64_t shmMonotonicUs() {
    struct timespec ts{};
    ::clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<int64_t>(ts.tv_sec) * 1000000LL + ts.tv_nsec / 1000LL;
}

int parseEnvFd(const char *name) {
    const char *v = std::getenv(name);
    if (!v || !v[0]) return -1;
    char *endp = nullptr;
    long fd = std::strtol(v, &endp, 10);
    if (!endp || *endp != '\0' || fd < 0) return -1;
    return static_cast<int>(fd);
}

} // namespace

ShmProxyDisplayBackend *ShmProxyDisplayBackend::activeInstance() {
    return g_activeShmProxy;
}

ShmProxyDisplayBackend::ShmProxyDisplayBackend() = default;

ShmProxyDisplayBackend::~ShmProxyDisplayBackend() {
    shutdown();
}

bool ShmProxyDisplayBackend::init(int logicalW, int logicalH) {
    shutdown();

    mShmFd = parseEnvFd("OPENFALCON_SHM_FD");
    mVfbFd = parseEnvFd("OPENFALCON_VFB_FD");
    mIpcFd = parseEnvFd("OPENFALCON_IPC_FD");
    if (mShmFd < 0 || mIpcFd < 0 || logicalW <= 0 || logicalH <= 0) {
        std::fprintf(stderr,
                     "[OpenFalcon/ShmProxy] Missing IPC env fds (shm=%d vfb=%d ipc=%d size=%dx%d)\n",
                     mShmFd, mVfbFd, mIpcFd, logicalW, logicalH);
        return false;
    }

    int flags = ::fcntl(mIpcFd, F_GETFL, 0);
    if (flags >= 0) {
        (void)::fcntl(mIpcFd, F_SETFL, flags | O_NONBLOCK);
    }

    mWidth = logicalW;
    mHeight = logicalH;
    mStride = logicalW * 4;
    const size_t frameBytes = static_cast<size_t>(mStride) * static_cast<size_t>(mHeight);
    mUiShmSize = kOfSubEngineShmPageAlign + 2ULL * frameBytes;

    struct stat st{};
    if (::fstat(mShmFd, &st) != 0 || static_cast<size_t>(st.st_size) < mUiShmSize) {
        std::fprintf(stderr, "[OpenFalcon/ShmProxy] Shared UI memfd too small (%lld < %zu)\n",
                     static_cast<long long>(st.st_size), mUiShmSize);
        shutdown();
        return false;
    }

    void *uiMap = ::mmap(nullptr, mUiShmSize, PROT_READ | PROT_WRITE, MAP_SHARED, mShmFd, 0);
    if (uiMap == MAP_FAILED) {
        std::fprintf(stderr, "[OpenFalcon/ShmProxy] mmap ui memfd failed: %s\n", std::strerror(errno));
        shutdown();
        return false;
    }
    mUiShmMap = static_cast<uint8_t *>(uiMap);
    mHdr = reinterpret_cast<OfSubEngineShmHeader *>(mUiShmMap);

    if (mHdr->magic != kOfSubEngineShmMagic || mHdr->version != kOfSubEngineShmVersion ||
        mHdr->width != static_cast<uint32_t>(mWidth) ||
        mHdr->height != static_cast<uint32_t>(mHeight)) {
        mHdr->magic = kOfSubEngineShmMagic;
        mHdr->version = kOfSubEngineShmVersion;
        mHdr->width = static_cast<uint32_t>(mWidth);
        mHdr->height = static_cast<uint32_t>(mHeight);
        mHdr->stride = static_cast<uint32_t>(mStride);
        mHdr->frameBytes = static_cast<uint32_t>(frameBytes);
        mHdr->uiOffset[0] = kOfSubEngineShmPageAlign;
        mHdr->uiOffset[1] = static_cast<uint32_t>(kOfSubEngineShmPageAlign + frameBytes);
        __atomic_store_n(&mHdr->uiReadySlot, 0u, __ATOMIC_RELEASE);
        __atomic_store_n(&mHdr->uiFrameSeq, 0u, __ATOMIC_RELEASE);
    }

    for (int i = 0; i < 2; ++i) {
        uint8_t *plane = mUiShmMap + mHdr->uiOffset[i];
        mSlotSurfaces[i] = cairo_image_surface_create_for_data(
            plane, CAIRO_FORMAT_ARGB32, mWidth, mHeight, mStride);
        if (!mSlotSurfaces[i] || cairo_surface_status(mSlotSurfaces[i]) != CAIRO_STATUS_SUCCESS) {
            std::fprintf(stderr, "[OpenFalcon/ShmProxy] Failed creating cairo slot surface %d\n", i);
            shutdown();
            return false;
        }
    }

    if (mVfbFd >= 0) {
        const size_t expectedVfb = frameBytes * 2ULL;
        struct stat vst{};
        if (::fstat(mVfbFd, &vst) == 0 && static_cast<size_t>(vst.st_size) >= expectedVfb) {
            void *vmap = ::mmap(nullptr, expectedVfb, PROT_READ | PROT_WRITE, MAP_SHARED, mVfbFd, 0);
            if (vmap != MAP_FAILED) {
                mVfbMap = static_cast<uint8_t *>(vmap);
                mVfbSize = expectedVfb;
                std::memset(mVfbMap, 0, mVfbSize);
            }
        }
        vhalConfigureExternalVfb(
            mVfbFd, mWidth, mHeight,
            [this](uint32_t yOffset) {
                if (mHdr) {
                    __atomic_store_n(&mHdr->vfbYOffset, yOffset, __ATOMIC_RELEASE);
                    __atomic_store_n(&mHdr->vfbActive, 1u, __ATOMIC_RELEASE);
                    __atomic_add_fetch(&mHdr->vfbFrameSeq, 1u, __ATOMIC_RELEASE);
                }
                ++mVfbPanCount;
                mVfbEverVisible = true;
                if (mWakeCb) mWakeCb();
            },
            [this](bool active) {
                if (mHdr) {
                    __atomic_store_n(&mHdr->vfbActive, active ? 1u : 0u, __ATOMIC_RELEASE);
                    if (!active) {
                        __atomic_store_n(&mHdr->vfbYOffset, 0u, __ATOMIC_RELEASE);
                    }
                    __atomic_add_fetch(&mHdr->vfbFrameSeq, 1u, __ATOMIC_RELEASE);
                }
                if (!active) {
                    mVfbPanCount = 0;
                    mVfbEverVisible = false;
                }
                if (mWakeCb) mWakeCb();
            });
    }

    mCurSlot = static_cast<int>(__atomic_load_n(&mHdr->uiReadySlot, __ATOMIC_ACQUIRE) & 1u);
    mReady = true;
    g_activeShmProxy = this;
    std::fprintf(stderr, "[OpenFalcon/ShmProxy] Initialized (%dx%d, vfb=%s)\n",
                 mWidth, mHeight, mVfbMap ? "ready" : "off");
    return true;
}

void ShmProxyDisplayBackend::shutdown() {
    if (g_activeShmProxy == this) {
        g_activeShmProxy = nullptr;
    }
    mReady = false;
    for (int i = 0; i < 2; ++i) {
        if (mSlotSurfaces[i]) {
            cairo_surface_destroy(mSlotSurfaces[i]);
            mSlotSurfaces[i] = nullptr;
        }
    }
    if (mVfbMap && mVfbSize > 0) {
        ::munmap(mVfbMap, mVfbSize);
        mVfbMap = nullptr;
        mVfbSize = 0;
    }
    if (mUiShmMap && mUiShmSize > 0) {
        ::munmap(mUiShmMap, mUiShmSize);
        mUiShmMap = nullptr;
        mUiShmSize = 0;
    }
    mHdr = nullptr;
    if (mIpcFd >= 0) { ::close(mIpcFd); mIpcFd = -1; }
    if (mShmFd >= 0) { ::close(mShmFd); mShmFd = -1; }
    if (mVfbFd >= 0) { ::close(mVfbFd); mVfbFd = -1; }
}

bool ShmProxyDisplayBackend::canPresentFrame(int64_t nowMs) const {
    return (nowMs - mLastPresentMs) >= 16;
}

int64_t ShmProxyDisplayBackend::nextFrameWaitMs(int64_t nowMs) const {
    int64_t elapsed = nowMs - mLastPresentMs;
    if (elapsed >= 16) return 0;
    return std::max<int64_t>(1, 16 - elapsed);
}

void ShmProxyDisplayBackend::appendPollFds(std::vector<struct pollfd> &pfds) const {
    if (mIpcFd >= 0) {
        pfds.push_back(pollfd{mIpcFd, POLLIN, 0});
    }
}

void ShmProxyDisplayBackend::processPollEvents(const std::vector<struct pollfd> &pfds, size_t startIdx) {
    if (mIpcFd < 0 || startIdx >= pfds.size()) return;
    const short rev = pfds[startIdx].revents;
    if (rev & (POLLERR | POLLHUP)) {
        if (mShutdownCb) mShutdownCb();
        return;
    }
    if (!(rev & POLLIN)) return;

    for (;;) {
        OfSubEngineMsg msg{};
        ssize_t n = ::recv(mIpcFd, &msg, sizeof(msg), MSG_DONTWAIT);
        if (n <= 0) {
            if (n == 0) {
                if (mShutdownCb) mShutdownCb();
            } else if (errno == EINTR) {
                continue;
            }
            break;
        }
        if (static_cast<size_t>(n) < sizeof(OfSubEngineMsg)) continue;

        switch (static_cast<OfSubMsgType>(msg.type)) {
            case OfSubMsgType::TouchEvent:
                if (mTouchCb) {
                    mTouchCb(static_cast<TouchPhase>(msg.param0), msg.x, msg.y, msg.timestampMs, msg.param1);
                }
                break;
            case OfSubMsgType::NavigateBack:
                if (mBackCb) mBackCb();
                break;
            case OfSubMsgType::SetRotate180:
                if (mHdr) {
                    __atomic_store_n(&mHdr->rotate180, msg.param0 ? 1u : 0u, __ATOMIC_RELEASE);
                }
                if (mRotateCb) mRotateCb(msg.param0 != 0);
                break;
            case OfSubMsgType::LifecycleShow:
                if (mLifecycleShowCb) mLifecycleShowCb(msg.param0 != 0);
                break;
            case OfSubMsgType::Shutdown:
                if (mShutdownCb) mShutdownCb();
                return;
            default:
                break;
        }
    }
}

bool ShmProxyDisplayBackend::hasNonZeroVfbPixels(uint32_t yOffset) const {
    if (!mVfbMap || mHeight <= 0 || mStride <= 0) return false;
    const size_t byteOff = static_cast<size_t>(yOffset) * static_cast<size_t>(mStride);
    const size_t planeBytes = static_cast<size_t>(mHeight) * static_cast<size_t>(mStride);
    if (byteOff + planeBytes > mVfbSize) return false;
    const uint64_t *p = reinterpret_cast<const uint64_t *>(mVfbMap + byteOff);
    const size_t words = planeBytes / sizeof(uint64_t);
    for (size_t i = 0; i < words; i += 8) {
        if (p[i] != 0) return true;
    }
    return false;
}

void ShmProxyDisplayBackend::renderAndPresent(const std::function<void(cairo_t *)> &paintFn, bool hasHole) {
    if (!mReady || !mHdr || !mVisible) return;
    int64_t t0 = shmMonotonicUs();

    int nextSlot = 1 - (mCurSlot & 1);
    cairo_surface_t *surf = mSlotSurfaces[nextSlot];
    if (!surf) return;

    cairo_t *cr = cairo_create(surf);
    paintFn(cr);

    const bool vfbActive = (__atomic_load_n(&mHdr->vfbActive, __ATOMIC_ACQUIRE) != 0);
    if (vfbActive && mVfbMap && mVfbSize > 0) {
        uint32_t yOff = __atomic_load_n(&mHdr->vfbYOffset, __ATOMIC_ACQUIRE);
        if (yOff > static_cast<uint32_t>(mHeight)) yOff = 0;
        const size_t byteOff = static_cast<size_t>(yOff) * static_cast<size_t>(mStride);
        const size_t planeBytes = static_cast<size_t>(mHeight) * static_cast<size_t>(mStride);
        if (byteOff + planeBytes <= mVfbSize) {
            if (!mVfbEverVisible && (mVfbPanCount > 0 || hasNonZeroVfbPixels(yOff))) {
                mVfbEverVisible = true;
            }
            if (hasHole || mVfbEverVisible) {
                cairo_surface_t *vfbSurf = cairo_image_surface_create_for_data(
                    mVfbMap + byteOff, CAIRO_FORMAT_RGB24, mWidth, mHeight, mStride);
                if (vfbSurf && cairo_surface_status(vfbSurf) == CAIRO_STATUS_SUCCESS) {
                    cairo_save(cr);
                    cairo_set_operator(cr, hasHole ? CAIRO_OPERATOR_DEST_OVER : CAIRO_OPERATOR_OVER);
                    cairo_set_source_surface(cr, vfbSurf, 0.0, 0.0);
                    cairo_paint(cr);
                    cairo_restore(cr);
                }
                if (vfbSurf) cairo_surface_destroy(vfbSurf);
            }
        }
    }

    cairo_destroy(cr);
    cairo_surface_flush(surf);

    mCurSlot = nextSlot;
    __atomic_store_n(&mHdr->uiReadySlot, static_cast<uint32_t>(nextSlot), __ATOMIC_RELEASE);
    uint32_t seq = __atomic_add_fetch(&mHdr->uiFrameSeq, 1u, __ATOMIC_RELEASE);

    mLastPresentMs = shmMonotonicMs();
    mLastFrameUs = shmMonotonicUs() - t0;

    OfSubEngineMsg msg{};
    msg.type = static_cast<uint32_t>(OfSubMsgType::FramePresented);
    msg.param0 = seq;
    msg.param1 = static_cast<uint32_t>(nextSlot);
    msg.timestampMs = mLastPresentMs;
    (void)sendMsg(msg);
}

void ShmProxyDisplayBackend::notifyBootResult(bool bootFailed) {
    if (!mHdr) return;
    __atomic_store_n(&mHdr->bootFailed, bootFailed ? 1u : 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&mHdr->bootDone, 1u, __ATOMIC_RELEASE);
}

void ShmProxyDisplayBackend::setVisible(bool visible) {
    mVisible = visible;
}

namespace {

void copySafeSubEngineText(char *dst, size_t dstCap, const std::string &src) {
    if (!dst || dstCap == 0) return;
    size_t n = std::min(src.size(), dstCap - 1);
    // Avoid splitting a trailing UTF-8 multi-byte sequence
    if (n == src.size() || n == 0) {
        std::memcpy(dst, src.data(), n);
        dst[n] = '\0';
        return;
    }
    while (n > 0 && (static_cast<unsigned char>(src[n]) & 0xC0u) == 0x80u) {
        --n;
    }
    // Avoid splitting a trailing `%` or `%X` URL percent-escape
    if (n > 0 && src[n - 1] == '%') {
        --n;
    } else if (n > 1 && src[n - 2] == '%' &&
               std::isxdigit(static_cast<unsigned char>(src[n - 1]))) {
        n -= 2;
    }
    std::memcpy(dst, src.data(), n);
    dst[n] = '\0';
}

} // namespace

bool ShmProxyDisplayBackend::sendNavRequest(const std::string &appId,
                                            const std::string &page,
                                            bool forceClose) {
    OfSubEngineMsg msg{};
    msg.type = static_cast<uint32_t>(OfSubMsgType::NavRequest);
    msg.param0 = forceClose ? 1u : 0u;
    if (!appId.empty()) {
        std::snprintf(msg.appId, sizeof(msg.appId), "%s", appId.c_str());
    }
    if (!page.empty()) {
        copySafeSubEngineText(msg.text, sizeof(msg.text), page);
    }
    return sendMsg(msg);
}

bool ShmProxyDisplayBackend::sendToastRequest(const std::string &text, int64_t durationMs) {
    OfSubEngineMsg msg{};
    msg.type = static_cast<uint32_t>(OfSubMsgType::ToastRequest);
    msg.param1 = static_cast<uint32_t>(std::max<int64_t>(500, durationMs));
    copySafeSubEngineText(msg.text, sizeof(msg.text), text);
    return sendMsg(msg);
}

bool ShmProxyDisplayBackend::sendMsg(const OfSubEngineMsg &msg) {
    if (mIpcFd < 0) return false;
    ssize_t n = ::send(mIpcFd, &msg, sizeof(msg), MSG_NOSIGNAL);
    return n == static_cast<ssize_t>(sizeof(msg));
}

} // namespace openfalcon
