// SPDX-License-Identifier: MIT
#pragma once

#include "openfalcon/device_identity.h"
#include "openfalcon/dirty_region.h"
#include "openfalcon/dom_node.h"

#include <atomic>
#include <cairo/cairo.h>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <poll.h>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#if defined(OF_DISPLAY_WAYLAND)
struct wl_display;
struct wl_registry;
struct wl_compositor;
struct wl_shm;
struct wl_buffer;
struct wl_seat;
struct wl_pointer;
struct wl_touch;
struct wl_surface;
struct wl_callback;
struct xdg_wm_base;
struct xdg_surface;
struct xdg_toplevel;
#endif

namespace openfalcon {

namespace ime {
class ImeController;
} // namespace ime

#if defined(OF_DISPLAY_WAYLAND)
class Gles2Renderer;

struct ShmBuffer {
    struct wl_buffer *buffer = nullptr;
    void *data = nullptr;
    size_t size = 0;
    int width = 0;
    int height = 0;
    int stride = 0;
    bool busy = false;
    uint64_t paintedGen = 0;
    cairo_surface_t *cairoSurface = nullptr;
};
#endif

#if defined(OF_DISPLAY_KMS)
class KmsDisplayBackend;
#endif
#if defined(OF_DISPLAY_SHM_PROXY)
class ShmProxyDisplayBackend;
#endif

#ifndef OPENFALCON_TOUCH_PHASE_DEFINED
#define OPENFALCON_TOUCH_PHASE_DEFINED
enum class TouchPhase : uint8_t {
    Down = 0,
    Move = 1,
    Up = 2,
    Cancel = 3
};
#endif

constexpr uint32_t kOfMaxTouchSlots = 5;

enum class PowerAction : uint8_t {
    Cancel = 0,
    ScreenOff = 1,
    SwitchStock = 2,
    Reboot = 3,
    PowerOff = 4
};

class WlCairoWindow {
public:
    struct PendingImageEvent {
        int nodeId = 0;
        bool success = false;
        int naturalW = 0;
        int naturalH = 0;
    };

    using TouchCallback = std::function<void(TouchPhase phase, float lx, float ly, int64_t eventTimeMs, uint32_t pointerSlot)>;
    using PreTouchCallback = std::function<bool(TouchPhase phase)>;
    using ImeFinishCallback = std::function<void(const std::string &uuid, const std::string &text, bool confirmed)>;
    using ImeVoiceCallback = std::function<void(bool cancelOnly)>;
    using ImeActiveChangedCallback = std::function<void(bool active)>;
    using PowerActionCallback = std::function<void(PowerAction action)>;
    using AsyncWakeCallback = std::function<void()>;

    WlCairoWindow();
    ~WlCairoWindow();

    bool init(bool x3sStripMode, int logicalW = 800, int logicalH = 254,
              int stripOffsetY = 113, bool manageSysConfig = true);
    void shutdown();

    int getDisplayFd() const;
    bool dispatchPending();
    bool tryPrepareRead();
    bool dispatchPendingOnly();
    bool finishRead(bool hasInput);
    void flush();
    bool canPresentFrame(int64_t nowMs) const;
    int64_t nextFrameWaitMs(int64_t nowMs) const;
    void onSurfaceFrameDone();
    void appendPollFds(std::vector<struct pollfd> &pfds) const;
    void processPollEvents(const std::vector<struct pollfd> &pfds, size_t startIdx);
    int64_t checkTouchTimers(int64_t nowMs);
    void setScreenPower(bool on);
    void onDisplayHardwareWoke();

    void setAppWorkspace(const std::string &workspaceDir,
                         const std::string &dataDir = "",
                         const std::string &appId = "");
    void setPreTouchCallback(PreTouchCallback cb) { mPreTouchCb = std::move(cb); }
    void setTouchCallback(TouchCallback cb) { mTouchCb = std::move(cb); }
    void setAsyncWakeCallback(AsyncWakeCallback cb) { mAsyncWakeCb = std::move(cb); }

    cairo_t *getMeasureContext() const { return mMeasureCr; }
    int logicalWidth() const { return mLogicalW; }
    int logicalHeight() const { return mLogicalH; }
    int surfaceWidth() const { return mBufW; }
    int surfaceHeight() const { return mBufH; }

    void markDirty() { mDirty.store(true, std::memory_order_release); }
    bool isDirty() const { return mDirty.load(std::memory_order_acquire); }
    bool isSelfManagedWestonActive() const {
#if defined(OF_DISPLAY_WAYLAND)
        return mSelfManagedWestonActive;
#else
        return false;
#endif
    }

    void showToast(const std::string &msg, int64_t durationMs = 2200);
    void clearToast();
    void showHeadsUpBanner(uint64_t id,
                           const std::string &appName,
                           const std::string &title,
                           const std::string &body,
                           const std::string &actionUrl,
                           int64_t durationMs = 3200);
    void dismissHeadsUpBanner();
    void setHeadsUpActionCallback(std::function<void(const std::string &actionUrl)> cb) {
        mHeadsUpActionCb = std::move(cb);
    }
    int64_t checkTimers(int64_t nowMs);

    // Pure-black On-Screen Keyboard (IME) for global.startTextEdit & <textarea>/<input>
    // Supports direct pen-tip scan-to-input (no scan button needed) and tap-start/tap-stop voice input
    void openIme(const std::string &uuid, const std::string &initialText,
                 const std::string &placeholder, int maxLen, ImeFinishCallback cb,
                 int initialPage = 0, void *ownerTag = nullptr);
    void closeIme(const std::string &uuid, bool invokeCancel = false);
    bool isImeActive() const;
    void *imeOwnerTag() const { return isImeActive() ? mImeOwnerTag : nullptr; }
    std::string activeImeUuid() const;
    void setImeVoiceCallback(ImeVoiceCallback cb);
    void triggerImeVoiceToggle();
    void setImeActiveChangedCallback(ImeActiveChangedCallback cb);
    void setImeScanState(bool scanning);
    void setImeVoiceState(bool recording, bool transcribing);
    void appendImeText(const std::string &str);
    void updateImeVoicePartialText(const std::string &str);
    void commitImeVoiceFinalText(const std::string &str);
    void cancelImeVoicePartialText();
    bool hasImeVoicePartialSpan() const;
    bool isImeVoiceRecording() const;
    std::string imeText() const;

    void setImeLocalSendHint(const std::string &addr);
    std::string imeLocalSendHint() const;
    void showImeRemoteTextPrompt(uint64_t requestId, const std::string &source,
                                 const std::string &sender, const std::string &text,
                                 std::function<void(bool)> cb);
    void dismissImeRemoteTextPrompt(uint64_t requestId);
    bool hasImePendingRemoteText() const;
    bool triggerImeActionForDiag(const std::string &action);

    // Pure-black Hardware Power Menu
    void openPowerMenu(PowerActionCallback cb);
    void closePowerMenu();
    bool isPowerMenuActive() const { return mPowerMenu.active; }

    // Strip-Screen "打开方式" Intent Chooser Overlay
    struct IntentChooserItem {
        std::string appId;
        std::string appName;
        std::string subtitle;
        std::string iconPath;
    };
    using IntentChooserCallback = std::function<void(int selectedIndex, bool setAsDefault)>;
    void showIntentChooser(const std::string &title,
                           const std::vector<IntentChooserItem> &items,
                           bool allowDefaultToggle,
                           IntentChooserCallback cb);
    void closeIntentChooser(bool invokeCancel = false);
    bool isIntentChooserActive() const { return mIntentChooser.active; }

    // Render active DOM tree + overlays into SHM buffer and present to Wayland
    void renderAndPresent(DomNode *root);

    // Optional sliding top-panel overlay composited over the base DOM tree during pull-down/push-up gestures
    void setSlideOverlay(DomNode *overlayRoot,
                         float overlayOffsetY,
                         const std::string &overlayWorkspaceDir,
                         const std::string &overlayDataDir,
                         const std::string &overlayAppId);
    void clearSlideOverlay();
    bool hasSlideOverlay() const { return mSlideOverlay.root != nullptr; }
    DomNode *slideOverlayRoot() const { return mSlideOverlay.root; }
    const std::string &slideOverlayAppId() const { return mSlideOverlay.appId; }

    // Save current 800x254 logical viewport to PNG (or raw physical framebuffer on KMS/FBDEV)
    bool captureViewportPng(const std::string &outPath, DomNode *root);
    bool captureRawFramebufferPng(const std::string &outPath, DomNode *root);

    // Image cache management (for miniapp_cli trimImageCache & <image>.reload())
    void trimImageCache();
    void invalidateCachedImage(const std::string &src);
    cairo_surface_t *resolveCanvasImageSurface(const std::string &src, int *outW = nullptr, int *outH = nullptr);
    void invalidateFontCaches();
    size_t imageCacheCount() const { return mImageCache.size(); }
    size_t imageCacheBytes() const { return mImageCacheBytes; }
    size_t scaledSpriteCount() const { return mScaledSprites.size(); }
    size_t scaledSpriteBytes() const { return mScaledSpriteBytes; }
    std::vector<PendingImageEvent> takePendingImageEvents();

    // GPU acceleration status & diagnostics
    bool isGpuAccelerated() const;
    std::string rendererName() const;
    size_t glTextureCacheCount() const;
    int64_t lastFrameUs() const;
    std::string exportDisplayDiagJson() const;
    std::string exportTouchDiagJson() const;
    void clearTouchDiag();
    void setTouchDiagOverlay(bool enabled) { mTouchDiagOverlay = enabled; invalidateDirtyTracking(); mDirty = true; }
    bool touchDiagOverlay() const { return mTouchDiagOverlay; }

    // Pen grip hand (Left = 0 deg, Right = 180 deg screen/touch rotation + reversed OCR stitch axis)
    PenGripHand gripHand() const { return mGripHand; }
    bool isRotated180() const { return mRotate180; }
    int screenRotationDeg() const { return mRotate180 ? 180 : 0; }
    OcrStitchDirection ocrStitchDirection() const { return gripHandToOcrStitchDirection(mGripHand); }
    void setGripHand(PenGripHand hand);

    // Public display listener hooks
    void onGlobal(uint32_t name, const char *interface, uint32_t version);
    void onSeatCapabilities(uint32_t caps);
    void onSurfaceInput(TouchPhase phase, double sx, double sy, int64_t eventTimeMs = -1, uint32_t pointerSlot = 0);
    void injectLogicalTouch(TouchPhase phase, float lx, float ly, int64_t eventTimeMs = -1, uint32_t pointerSlot = 0);

#if defined(OF_DISPLAY_WAYLAND)
    struct xdg_wm_base *wmBase() const { return mWmBase; }
#endif
#if defined(OF_DISPLAY_SHM_PROXY)
    ShmProxyDisplayBackend *shmProxyBackend() const { return mShmProxy.get(); }
#endif
    bool configured() const { return mConfigured; }
    void setConfigured(bool c) { mConfigured = c; mDirty = true; }

    // Zero-copy external DMA-BUF texture ring bridge (GLES2 Wayland only)
    bool supportsExternalDmaBuf() const;
    bool importExternalDmaBufRing(int nodeId,
                                  uint64_t ringId,
                                  int w,
                                  int h,
                                  uint32_t drmFourcc,
                                  const int fds[4],
                                  const uint32_t pitches[4]);
    void releaseExternalDmaBufRing(int nodeId);

private:
#if defined(OF_DISPLAY_WAYLAND)
    bool connectWaylandClientAndRenderer(bool allowBootstrapWeston);
    void disconnectWaylandClientOnly();
    bool rebindSelfManagedWeston();
    bool createShmBuffer(ShmBuffer &buf, int w, int h);
    void destroyShmBuffer(ShmBuffer &buf);
    bool bootstrapSelfManagedWeston(int bufW, int bufH);
    void stopSelfManagedWeston();
    void initWaylandEvdevFallback();
    void closeWaylandEvdevFallback();
    void drainWaylandEvdevEvents();
    void emitMappedWaylandEvdevTouch(TouchPhase phase, int rawX, int rawY, int64_t eventTimeMs, uint32_t pointerSlot = 0);
#endif
    void paintScene(cairo_t *cr, DomNode *root, bool flip180 = false);
    void invalidateDirtyTracking();
    SceneDirtyTracker::SceneParams buildDirtySceneParams(const DomNode *root,
                                                         bool hasModal,
                                                         const std::string &modalSig) const;
#if !defined(OF_DISPLAY_SHM_PROXY)
    void initHostVfb();
    void shutdownHostVfb();
    bool hasNonZeroHostVfbPixels(uint32_t yOffset) const;
    void paintHostVfbLayer(cairo_t *cr, DomNode *root);
#endif
    void paintNode(cairo_t *cr, DomNode *node);
    void paintImeOverlay(cairo_t *cr);
    void paintPowerMenuOverlay(cairo_t *cr);
    void paintIntentChooserOverlay(cairo_t *cr);
    void paintToastOverlay(cairo_t *cr);
    void paintHeadsUpOverlay(cairo_t *cr);
    void paintHudOverlays(cairo_t *cr);
    std::string hudOverlaySignature() const;
    void headsUpBounds(double &outX, double &outY, double &outW, double &outH) const;
    void rebuildPowerMenuButtons();

    bool handleImeTouch(TouchPhase phase, float lx, float ly);
    bool handlePowerMenuTouch(TouchPhase phase, float lx, float ly);
    bool handleIntentChooserTouch(TouchPhase phase, float lx, float ly);
    bool handleHeadsUpTouch(TouchPhase phase, float lx, float ly);

    cairo_surface_t *resolveImageSurface(const std::string &src, DomNode *ownerNode);
    cairo_surface_t *resolveScaledSprite(const std::string &src,
                                         cairo_surface_t *baseSurf,
                                         int targetW,
                                         int targetH,
                                         float radius,
                                         const std::string &resizeMode);
    void clearScaledSprites();
    void evictScaledSpritesForSurface(const cairo_surface_t *baseSurf);
    void drainCompletedImageDecodes();
    void insertImageCacheEntry(const std::string &src, cairo_surface_t *surf, int origW, int origH,
                               int64_t mtimeSec = 0, int64_t mtimeNsec = 0, int64_t fileSize = -1);

    struct CachedImageEntry {
        cairo_surface_t *surface = nullptr;
        const cairo_surface_t *sourceSurface = nullptr;
        int origW = 0;
        int origH = 0;
        size_t byteSize = 0;
        uint64_t lastUse = 0;
        int64_t fileMtimeSec = 0;
        int64_t fileMtimeNsec = 0;
        int64_t fileSize = -1;
    };

    struct CompletedImageDecode {
        std::string src;
        cairo_surface_t *surface = nullptr;
        int origW = 0;
        int origH = 0;
    };

    struct DownloadSyncState {
        std::mutex mtx;
        uint64_t cacheEpoch = 1;
        bool windowAlive = true;
        std::atomic<bool> hasCompletedDecodes{false};
        std::unordered_set<std::string> pendingDownloads;
        std::unordered_set<std::string> failedDownloads;
        std::vector<CompletedImageDecode> completedDecodes;
    };

#if defined(OF_DISPLAY_WAYLAND)
    struct wl_display *mDisplay = nullptr;
    struct wl_registry *mRegistry = nullptr;
    struct wl_compositor *mCompositor = nullptr;
    struct wl_shm *mShm = nullptr;
    struct wl_seat *mSeat = nullptr;
    struct wl_pointer *mPointer = nullptr;
    struct wl_touch *mTouch = nullptr;
    struct wl_surface *mSurface = nullptr;
    struct wl_callback *mFrameCallback = nullptr;
    struct xdg_wm_base *mWmBase = nullptr;
    struct xdg_surface *mXdgSurface = nullptr;
    struct xdg_toplevel *mXdgToplevel = nullptr;
#endif

    bool mStripMode = true;
    int mBufW = 800;
    int mBufH = 480;
    int mLogicalW = 800;
    int mLogicalH = 254;
    int mOffsetY = 113;
    PenGripHand mGripHand = PenGripHand::Right;
    bool mRotate180 = true;
    bool mSceneFlip180 = false;
    float mActiveLayerOffsetY = 0.0f;

    struct SlideOverlayState {
        DomNode *root = nullptr;
        float offsetY = 0.0f;
        std::string workspaceDir;
        std::string dataDir;
        std::string appId;
    } mSlideOverlay;

    bool mConfigured = false;
    std::atomic<bool> mDirty{true};
    bool mFrameCallbackPending = false;
    int64_t mFrameCallbackArmedMs = 0;
    int64_t mLastPresentMs = 0;
    double mPointerX = 0.0;
    double mPointerY = 0.0;
    bool mPointerDown = false;
    bool mTouchDiagOverlay = false;
    bool mHasLastTouch = false;
    float mLastTouchLx = 0.0f;
    float mLastTouchLy = 0.0f;
    TouchPhase mLastTouchPhase = TouchPhase::Up;
    int64_t mLastTouchMs = 0;

#if defined(OF_DISPLAY_WAYLAND)
    ShmBuffer mBuffers[2];
    int mCurBuf = 0;
    int64_t mLastShmFrameUs = 0;
    std::unique_ptr<Gles2Renderer> mGlRenderer;
    int mSelfWestonPid = -1;
    bool mSelfManagedWestonActive = false;
    int64_t mLastWestonRebindMs = 0;
    std::string mSelfWestonRuntimeDir;
    std::string mSelfWestonSocketPath;
    std::string mSelfWestonDrmDpmsPath;
    int64_t mDpmsWaitStartMs = 0;
    bool mWakeFrameProbeArmed = false;
    int64_t mWakeFrameProbeDeadlineMs = 0;
    int mWlEvdevFd = -1;
    int mWlEvdevMinX = 0;
    int mWlEvdevMaxX = 0;
    int mWlEvdevMinY = 0;
    int mWlEvdevMaxY = 0;
    int mWlEvdevSlot = 0;
    int mWlLastRawX = 0;
    int mWlLastRawY = 0;
    int mWlTpDirection = 0;
    int mWlTpXOffset = 0;
    int mWlTpYOffset = 0;
    struct WlEvdevSlotState {
        bool down = false;
        bool hasCoords = false;
        bool syntheticFrame = false;
        bool rawXIsSynthetic = false;
        bool rawYIsSynthetic = false;
        bool hasExplicitMt = false;
        int lastRawX = 0;
        int lastRawY = 0;
        int64_t synthHoldUntilMs = 0;
    };
    WlEvdevSlotState mWlEvdevSlots[kOfMaxTouchSlots]{};
    bool mWlTouchDown = false;
    bool mWlEvdevHasCoords = false;
    bool mWlEvdevSyntheticFrame = false;
    bool mWlFilterSyntheticTap = false;
    bool mWlScreenPowerOff = false;
    std::string mOpaqueRegionSig = "full";
#endif
#if defined(OF_DISPLAY_KMS)
    std::unique_ptr<KmsDisplayBackend> mKms;
#endif
#if defined(OF_DISPLAY_SHM_PROXY)
    std::unique_ptr<ShmProxyDisplayBackend> mShmProxy;
#endif
#if !defined(OF_DISPLAY_SHM_PROXY)
    int mHostVfbFd = -1;
    uint8_t *mHostVfbMap = nullptr;
    size_t mHostVfbSize = 0;
    std::atomic<uint32_t> mHostVfbYOffset{0};
    std::atomic<bool> mHostVfbActive{false};
    std::atomic<uint32_t> mHostVfbPanCount{0};
    bool mHostVfbEverVisible = false;
#endif

    cairo_surface_t *mMeasureSurface = nullptr;
    cairo_t *mMeasureCr = nullptr;

    std::string mWorkspaceDir;
    std::string mDataDir;
    std::string mAppId;
    uint64_t mImageUseSeq = 0;
    size_t mImageCacheBytes = 0;
    std::unordered_map<std::string, CachedImageEntry> mImageCache;
    std::unordered_map<std::string, int64_t> mFailedLocalImages;
    size_t mScaledSpriteBytes = 0;
    std::unordered_map<std::string, CachedImageEntry> mScaledSprites;
    std::shared_ptr<DownloadSyncState> mDownloadState = std::make_shared<DownloadSyncState>();
    std::vector<PendingImageEvent> mPendingImageEvents;

    PreTouchCallback mPreTouchCb;
    TouchCallback mTouchCb;
    ImeVoiceCallback mImeVoiceCb;
    ImeActiveChangedCallback mImeActiveChangedCb;
    AsyncWakeCallback mAsyncWakeCb;

    struct ToastState {
        std::string text;
        int64_t expireMs = 0;
    } mToast;

    struct HeadsUpBannerState {
        bool active = false;
        uint64_t id = 0;
        std::string appName;
        std::string title;
        std::string body;
        std::string actionUrl;
        int64_t expireMs = 0;
        bool dragging = false;
        float downX = 0.0f;
        float downY = 0.0f;
        float dragOffsetY = 0.0f;
    } mHeadsUp;
    std::function<void(const std::string &actionUrl)> mHeadsUpActionCb;

    struct KeyRect {
        float x, y, w, h;
        std::string label;
        std::string action;
    };

    std::unique_ptr<ime::ImeController> mIme;
    void *mImeOwnerTag = nullptr;

    struct PowerMenuState {
        bool active = false;
        uint64_t openSeq = 0;
        float downX = 0.0f;
        float downY = 0.0f;
        std::string pressedAction;
        PowerActionCallback cb;
        std::vector<KeyRect> buttons;
    } mPowerMenu;

    struct IntentChooserState {
        bool active = false;
        uint64_t openSeq = 0;
        std::string title;
        std::vector<IntentChooserItem> items;
        bool allowDefaultToggle = true;
        bool alwaysChecked = false;
        float scrollX = 0.0f;
        float maxScrollX = 0.0f;
        float downX = 0.0f;
        float downY = 0.0f;
        float lastX = 0.0f;
        bool dragging = false;
        int pressedIdx = -1; // >=0 card index, -2 cancel, -3 always
        IntentChooserCallback cb;
    } mIntentChooser;
    uint64_t mLastExternalVideoSeq = 0;
    SceneDirtyTracker mSceneDirtyTracker;
    DamageHistoryRing mSurfaceDamageHistory;
    std::vector<DirtyRectI> mActivePhysicalDamageRects;
    uint64_t mImageCacheMutationEpoch = 1;
    bool mDirtyRectEnabled = true;
    size_t mLastDirtyRectCount = 0;
    int mLastDirtyAreaPct = 100;
};

} // namespace openfalcon
