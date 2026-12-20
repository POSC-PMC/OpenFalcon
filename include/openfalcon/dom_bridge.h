// SPDX-License-Identifier: MIT
#pragma once

#include "jquick/jquick_abi.h"
#include "openfalcon/dom_node.h"
#include "openfalcon/media_session.h"
#include "openfalcon/renderer.h"
#include "openfalcon/touch_filter.h"

#include <atomic>
#include <functional>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <unordered_map>
#include <unordered_set>

namespace openfalcon {

struct VideoPlayerState;

class DomBridge {
public:
    using LaunchAppCallback = std::function<bool(const std::string &appId, const std::string &page)>;
    using ExitAppCallback = std::function<void()>;

    explicit DomBridge(WlCairoWindow *window);
    ~DomBridge();

    static DomBridge *fromContext(JSContext *ctx);

    void attachContext(JSContext *ctx, const std::string &vueRuntimeJs,
                       const std::string &appId, const std::string &workspaceDir,
                       const std::string &dataDir, bool foreground = true);
    void attachProxyMetadata(const std::string &appId,
                             const std::string &workspaceDir,
                             const std::string &dataDir,
                             bool foreground = true);
    void detachContext();

    void setForeground(bool fg);
    bool isForeground() const { return mIsForeground; }
    void setHasActiveServices(bool v) { mHasActiveServices = v; }
    bool hasActiveServices() const { return mHasActiveServices; }
    void markPendingNav() { mHasPendingNavFlags = true; }
    bool consumePendingNavFlag() {
        if (!mHasPendingNavFlags) return false;
        mHasPendingNavFlags = false;
        return true;
    }
    void markWindowDirty();

    void setCoreCModuleLoaders(std::map<std::string, JQuickCModuleLoaderFn> loaders);
    void setCModuleLoaders(std::map<std::string, JQuickCModuleLoaderFn> loaders);
    void mergeCModuleLoaders(const std::map<std::string, JQuickCModuleLoaderFn> &loaders);
    JQuickCModuleLoaderFn findCModuleLoader(const std::string &name) const;
    bool isExternalCModuleLoader(const std::string &name, JQuickCModuleLoaderFn fn) const;
    void markUsedExternalCModule() { mUsedExternalCMod = true; }
    bool usedExternalCModule() const { return mUsedExternalCMod; }

    DomNode *activeRoot() const { return mActiveRoot; }
    void setActiveRoot(int nodeId);
    void setActivePageName(std::string name) { mActivePageName = std::move(name); }
    const std::string &activePageName() const { return mActivePageName; }

    DomNode *getNode(int id) const;
    int createNode(const std::string &tag);
    void destroySingleNode(int id);
    void destroySubtree(int rootId);
    void destroyAllNodes();
    size_t nodeCount() const { return mNodes.size(); }

    // Input dispatch from WlCairoWindow (eventTimeMs <= 0 falls back to monotonic clock)
    void onTouch(TouchPhase phase, float lx, float ly, int64_t eventTimeMs = -1, uint32_t pointerSlot = 0);
    void setImmersiveMode(bool immersive) { mImmersiveMode = immersive; }
    bool isImmersiveMode() const { return mImmersiveMode; }
    void setTouchModePref(TouchModePref pref) { mTouchModePref = pref; }
    TouchModePref touchModePref() const { return mTouchModePref; }
    bool isDraggingHorizontalScroller() const { return mDragging && mScrollNodeId > 0 && mScrollAxisHorizontal; }
    bool isDraggingVerticalScroller() const { return mDragging && mScrollNodeId > 0 && !mScrollAxisHorizontal; }
    bool isDraggingSeekbar() const { return mSeekbarNodeId > 0; }
    int activeSeekbarNodeId() const { return mSeekbarNodeId; }
    bool isSeekbarDragging() const { return mSeekbarNodeId > 0 && mSeekbarDragging; }
    bool canHorizontalScrollRightAt(float lx, float ly);

    // Frame-driven scroll/snap fling animations, press-feedback fade, and long-press timer
    int64_t tickAnimations(int64_t nowMs);
    bool hasActiveAnimation() const { return mScrollAnim.active || mActivePress.active; }
    bool hasPendingPressVisual() const { return mActivePress.active && mActivePress.unrenderedDown; }
    void markPressVisualPresented() { mActivePress.unrenderedDown = false; }
    void cancelScrollAnimation();
    void clearActivePressImmediate();

    // Ensure flex layout is up to date (O(1) no-op when subtreeLayoutDirty is false)
    void ensureLayout();
    void invalidateAllLayouts();

    // Flush coalesced scroll/loadmore events once per frame before layout & render
    bool hasPendingPreRenderEvents() const { return mPendingScrollNodeId > 0; }
    void flushPreRenderEvents(bool forceFinalScroll = false);

    // Post-render image load/error & viewport appear/disappear event dispatch
    void flushPostRenderEvents();

    void registerAppearNode(int nodeId, bool enabled);
    bool scrollToNode(int nodeId, float offsetPx);
    bool applyCachedStyle(int nodeId, const std::string &cacheKey);
    bool lookupCachedStyle(const std::string &cacheKey, ComputedStyle &outStyle);
    void storeCachedStyle(const std::string &cacheKey, const ComputedStyle &st);
    void commitNodeStyle(DomNode *n, ComputedStyle &fresh);

    void setDesignViewportWidth(float width);
    void setDesignViewportHeight(float height, bool scalePxByHeight = false);
    float designViewportWidth() const { return mDesignViewportWidth; }
    float designViewportHeight() const { return mDesignViewportHeight; }
    bool isScaleByHeight() const { return mScaleByHeight; }
    float pxScale() const;

    // Per-app persistent KV storage & timer cancellation
    std::string storageGet(const std::string &key, bool &found) const;
    std::vector<std::string> storageKeys() const;
    void storageSet(const std::string &key, std::string val);
    void storageRemove(const std::string &key);
    void storageClear();
    void flushKvStoreNow();

    void cancelTimer(int id);
    bool consumeCancelledTimer(int id);
    void uncancelTimer(int id);

    // Hardware key navigation: returns true if consumed by JS or page stack back
    bool dispatchNavigateBack();
    void dispatchHardwareKey(const std::string &keyName, int action);
    void dispatchLifecycleAppShow(bool visible);

    void setLaunchAppCallback(LaunchAppCallback cb) { mLaunchAppCb = std::move(cb); }
    void setExitAppCallback(ExitAppCallback cb) { mExitAppCb = std::move(cb); }

    WlCairoWindow *window() const { return mWindow; }
    JSContext *context() const { return mCtx; }
    uint64_t contextGeneration() const { return mContextGen; }
    bool isNodeInActiveTree(int nodeId) const;
    const std::string &appId() const { return mAppId; }
    const std::string &workspaceDir() const { return mWorkspaceDir; }
    const std::string &dataDir() const { return mDataDir; }

    struct CanvasDrawState {
        ColorRGBA fill{1, 1, 1, 1};
        ColorRGBA stroke{1, 1, 1, 1};
        double lineWidth = 1.0;
        double fontSize = 18.0;
        bool fontBold = false;
        bool fontItalic = false;
        int textAlign = 0; // 0=left, 1=center, 2=right
        bool imageSmoothing = true;
        double alpha = 1.0;
        cairo_t *cr = nullptr;
    };
    CanvasDrawState &canvasState(int nodeId) { return mCanvasStates[nodeId]; }

    bool handleVideoCommand(int nodeId, const std::string &cmd, double numArg);
    void stopVideoPlayer(int nodeId);
    bool hasActiveVideoPlayer() const;
    bool isPlayingVideo() const;
    bool isVideoNodePlaying(int nodeId) const;
    bool dispatchVideoMediaControl(MediaControlAction action, int64_t seekMs = 0);
    void emitDomEvent(int nodeId, const char *type, float x, float y, bool bubble, JSValue extraObj = JS_UNDEFINED);
    void emitTouchSlotEvent(uint32_t slot, int nodeId, const char *type, float x, float y, bool bubble);

private:
    void loadKvStore(JSContext *ctx, const std::string &path);
    void saveKvStore();
    void scheduleKvFlush();

    DomNode *hitTest(DomNode *node, float px, float py, float offsetX, float offsetY);
    DomNode *hitTestInteractive(DomNode *node, float px, float py, float offsetX, float offsetY);
    DomNode *hitTestTouchAdjusted(float px, float py, DomNode *&outRawHit);
    DomNode *findScrollableAncestor(DomNode *node);

    WlCairoWindow *mWindow = nullptr;
    JSContext *mCtx = nullptr;
    uint64_t mContextGen = 0;
    bool mIsForeground = true;
    bool mHasActiveServices = false;
    bool mHasPendingNavFlags = false;
    std::string mAppId;
    std::string mActivePageName = "index";
    std::string mWorkspaceDir;
    std::string mDataDir;

    int mNextNodeId = 1;
    std::unordered_map<int, std::unique_ptr<DomNode>> mNodes;
    std::unordered_set<int> mAppearNodes;
    std::unordered_set<int> mImageFrameNodes;
    struct CachedStyleEntry {
        ComputedStyle style;
        uint64_t lastUseSeq = 0;
    };
    uint64_t mStyleCacheSeq = 0;
    std::unordered_map<std::string, CachedStyleEntry> mStyleCache;
    std::unordered_map<int, CanvasDrawState> mCanvasStates;
    std::unordered_map<int, std::shared_ptr<VideoPlayerState>> mVideoPlayers;
    std::map<std::string, JQuickCModuleLoaderFn> mCoreCModLoaders;
    std::map<std::string, JQuickCModuleLoaderFn> mCModLoaders;
    bool mUsedExternalCMod = false;
    DomNode *mActiveRoot = nullptr;

    // Per-app KV storage & timer state
    std::string mStorageFilePath;
    std::map<std::string, std::string> mKvStore;
    bool mKvDirty = false;
    bool mKvFlushScheduled = false;
    std::set<int> mCancelledTimers;

    // Touch / scroll gesture state
    bool mPointerDown = false;
    bool mSeenMove = false;
    bool mDragging = false;
    bool mDownHasTouchListener = false;
    bool mClickValid = false;
    bool mAbsorbedFlingTap = false;
    bool mLongPressFired = false;
    bool mSeekbarDragging = false;
    bool mScrollAxisHorizontal = false;
    bool mTouchCancelledToChild = false;
    bool mImmersiveMode = false;
    TouchModePref mTouchModePref = TouchModePref::Auto;
    struct TouchSlotState {
        bool active = false;
        int targetNodeId = 0;
        int clickTargetId = 0;
        bool hasTouchListener = false;
        bool clickValid = false;
        float downX = 0.0f;
        float downY = 0.0f;
        float lx = 0.0f;
        float ly = 0.0f;
    };
    TouchSlotState mTouchSlots[kOfMaxTouchSlots]{};
    float mDesignViewportWidth = 800.0f;
    float mDesignViewportHeight = 240.0f;
    bool mScaleByHeight = false;
    int mSeekbarNodeId = 0;
    int mClickTargetId = 0;
    int mLongPressNodeId = 0;
    bool mScrollStartedEmitted = false;
    float mDownX = 0.0f;
    float mDownY = 0.0f;
    float mLastX = 0.0f;
    float mLastY = 0.0f;
    float mLastRawX = 0.0f;
    float mLastRawY = 0.0f;
    int64_t mDownTimeMs = 0;
    int64_t mLastSeekbarEmitMs = 0;
    double mLastSeekbarVal = -1e9;
    int mDownNodeId = 0;
    int mRawDownNodeId = 0;
    int mScrollNodeId = 0;
    float mScrollStartOffset = 0.0f;
    int mPendingScrollNodeId = 0;
    float mPendingScrollLx = 0.0f;
    float mPendingScrollLy = 0.0f;

    WearableTouchConditioner mTouchCond;
    ImpulseVelocityTracker2D mVelTracker;
    SplineOverScroller1D mFlingScroller;

    struct ScrollAnimState {
        bool active = false;
        int nodeId = 0;
        bool isSlider = false;
        bool horizontal = false;
        float startPos = 0.0f;
        float targetPos = 0.0f;
        float velocity = 0.0f;
        int64_t startMs = 0;
        int64_t durationMs = 0;
        int64_t lastTickMs = 0;
    } mScrollAnim;

    struct ActivePressState {
        bool active = false;
        bool releasing = false;
        bool unrenderedDown = false;
        int rootNodeId = 0;
        std::vector<int> nodeIds;
        int64_t downMs = 0;
        int64_t fadeStartMs = 0;
        int64_t fadeDurationMs = 110;
    } mActivePress;

    void activatePressForTarget(int rootNodeId, int64_t nowMs);
    void releaseActivePress(int64_t nowMs);

    LaunchAppCallback mLaunchAppCb;
    ExitAppCallback mExitAppCb;
};

bool isVerboseJsLogEnabled();
void setVerboseJsLogEnabled(bool enabled);
std::string exportJsLogRingJson(size_t tail = 100, bool clear = false);

void recordJsErrorDiagnostic(const std::string &appId,
                             const std::string &source,
                             const std::string &message);
void recordPendingJsException(JSContext *ctx, const char *source);
void drainPendingMicrotasksAndRejections(JSRuntime *rt, JSContext *hintCtx = nullptr);
std::string exportJsErrorDiagJson(size_t tail = 32, bool clear = false);

} // namespace openfalcon
