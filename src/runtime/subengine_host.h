// SPDX-License-Identifier: MIT
#pragma once

#if !defined(OF_DISPLAY_SHM_PROXY)

#include "app_plugin_inspector.h"
#include "openfalcon/dom_bridge.h"
#include "openfalcon/platform_config.h"
#include "openfalcon/renderer.h"
#include "openfalcon/subengine_ipc.h"

#include <cairo.h>
#include <cstdint>
#include <string>
#include <sys/types.h>
#include <utility>
#include <vector>

namespace openfalcon::runtime_internal {

SubEngineCandidate detectSubEngineForApp(const std::string &workspaceDir,
                                         const openfalcon::AppOpenFalconManifest &ofManifest,
                                         const std::string &appNameForUi,
                                         const openfalcon::RuntimePlatformProfile &profile);

class SubEngineHostController {
public:
    struct ImeOpenReq {
        std::string uuid;
        std::string text;
        std::string placeholder;
        int maxLen = 256;
        int initialPage = 0;
    };
    struct ImeCloseReq {
        std::string uuid;
        bool invokeCancel = false;
    };
    struct ChannelRpcReqItem {
        uint32_t reqId = 0;
        std::string method;
        std::string argsJson;
    };

    SubEngineHostController() = default;
    ~SubEngineHostController();

    bool start(const SubEngineCandidate &cand,
               const std::string &appId,
               const std::string &workspaceDir,
               const std::string &dataDir,
               const std::string &entryPage,
               const std::string &profilePath,
               const openfalcon::AppOpenFalconManifest &ofManifest,
               const openfalcon::RuntimePlatformProfile &profile,
               openfalcon::DomBridge *domBridge,
               int logicalW,
               int logicalH,
               bool initialRotate180,
               std::string &outStartupToast);

    bool startStockSidecar(const openfalcon::RuntimePlatformProfile &profile,
                           const std::string &modDir,
                           const std::string &exeDir,
                           int logicalW,
                           int logicalH,
                           bool initialRotate180,
                           bool waitFirstFrame);

    bool waitFirstFrameReady(int timeoutMs);
    cairo_surface_t *currentSlotSurface() const;

    bool sendLaunchStockApp(const std::string &appId,
                            const std::string &page,
                            bool allowStockHome,
                            uint32_t policyBits = 0);
    bool sendSetGuardrailPolicy(uint32_t globalMode,
                                uint32_t categoryFlags,
                                const std::string &jsonTable);
    bool sendCloseStockApp(const std::string &appId, bool force);
    bool sendSetShellMode(bool allowStockHome);

    void detachDomBeforeDestroy();
    void shutdown();

    SubEngineKind kind() const { return mKind; }
    bool immersiveMode() const { return mImmersiveMode; }
    uint32_t requestedTouchProfile() const { return mRequestedTouchProfile; }
    bool hasActiveTextClient() const { return mHasActiveTextClient && !mExited; }
    int ipcFd() const { return mIpcFd; }
    pid_t pid() const { return mPid; }
    const std::string &sockPath() const { return mSockPath; }
    bool hasExited() const { return mExited; }
    bool checkAlive();
    bool requestedNavExit() const { return mRequestedNavExit; }
    int lastExitStatus() const { return mLastExitStatus; }
    uint32_t lastFrameSeq() const { return mLastFrameSeq; }

    bool sendTouch(openfalcon::TouchPhase phase,
                   float lx,
                   float ly,
                   int64_t eventTimeMs,
                   uint32_t pointerSlot = 0);
    bool sendKeyEvent(const std::string &keyName, bool down, uint32_t rawCode);
    bool sendNavigateBack();
    void syncRotate180(bool rotate180);
    void sendRotate180(bool rotate180);
    void sendLifecycleShow(bool visible);
    void sendFrameAckIfPending(int64_t nowMs);
    void sendImeResult(const std::string &uuid, const std::string &text, bool confirmed);
    void sendChannelRpcResp(uint32_t reqId, bool ok, const std::string &payloadJson);
    void sendAidEvent(const std::string &evType, const std::string &rawJson);
    void sendSetImeCapture(bool active);
    void sendVoiceControl(uint32_t action, const std::string &text = "");
    void sendInjectTestOcr(const std::string &text);
    void sendSyncStockToggle(bool isBluetooth, bool enabled);
    void sendSetAudioRoute(uint32_t stockType,
                           const std::string &btMac,
                           const std::string &devName);

    std::vector<std::pair<std::string, std::string>> takePendingAidEvents();
    std::vector<ImeOpenReq> takePendingImeOpens();
    std::vector<ImeCloseReq> takePendingImeCloses();
    std::vector<ChannelRpcReqItem> takePendingRpcs();

    void pollEvents(bool &outDirty,
                    std::string &outToast,
                    bool &outNavRequested,
                    std::string &outNavAppId,
                    std::string &outNavPage,
                    bool &outNavForceClose);

private:
    bool peerSupportsChunking() const;
    void bindFrameSlot(uint32_t slot, uint32_t packedRenderSize = 0, bool nearest = false);

    SubEngineKind mKind = SubEngineKind::None;
    pid_t mPid = -1;
    int mUiShmFd = -1;
    int mVfbShmFd = -1;
    int mAudioShmFd = -1;
    int mIpcFd = -1;
    uint8_t *mUiShmMap = nullptr;
    size_t mUiShmSize = 0;
    openfalcon::OfSubEngineShmHeader *mHdr = nullptr;
    cairo_surface_t *mSlotSurfaces[2] = {nullptr, nullptr};
    int mSlotRenderW[2] = {0, 0};
    int mSlotRenderH[2] = {0, 0};
    bool mSlotNearest[2] = {false, false};
    openfalcon::DomBridge *mDom = nullptr;
    int mCanvasNodeId = 0;
    int mLogicalW = 0;
    int mLogicalH = 0;
    std::string mSockPath;
    std::string mAppId;
    bool mLastRotate180 = false;
    bool mExited = false;
    bool mHasActiveTextClient = false;
    bool mRequestedNavExit = false;
    bool mFrameAckPending = false;
    bool mImmersiveMode = false;
    uint32_t mRequestedTouchProfile = 0;
    int mLastExitStatus = 0;
    uint32_t mLastFrameSeq = 0;
    std::vector<ImeOpenReq> mPendingImeOpens;
    std::vector<ImeCloseReq> mPendingImeCloses;
    std::vector<ChannelRpcReqItem> mPendingRpcs;
    std::vector<std::pair<std::string, std::string>> mPendingAidEvents;
    openfalcon::OfSubIpcChunkAssembler mIpcAssembler;
    bool mPeerSupportsChunkedIpc = false;
    uint64_t mActiveDmaRingId = 0;
    uint32_t mActiveDmaRingGen = 0;
    uint32_t mLastBoundDmaSlot = 0;
    bool mLastFrameWasDmaBuf = false;
};

} // namespace openfalcon::runtime_internal

#endif // !defined(OF_DISPLAY_SHM_PROXY)
