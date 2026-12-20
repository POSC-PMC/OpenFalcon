// SPDX-License-Identifier: MIT
#pragma once

#include "jquick/jquick_abi.h"
#include "jquick/jquick_pkg_bridge.h"
#include "openfalcon/dom_bridge.h"
#include "openfalcon/pkg_manager.h"
#include "openfalcon/renderer.h"

#include <functional>
#include <string>
#include <vector>

namespace openfalcon {

class PowerManager;

struct RunningAppStatus {
    std::string appId;
    bool foreground = false;
    bool playingAudio = false;
    bool pausedAudio = false;
    bool pinned = false;
    bool hasActiveServices = false;
    int64_t jsHeapBytes = 0;
    int64_t backgroundSinceMs = 0;
};

struct SessionAudioSnapshot {
    bool active = false;
    bool playing = false;
    bool paused = false;
    std::string appId;
    std::string uuid;
    int64_t positionMs = 0;
    double rate = 1.0;
};

struct ShellConfigSnapshot {
    std::string shellMode = "openfalcon";
    bool stockShellAvailable = false;
    std::string activeHomeAppId;
    std::string selectedHomeAppId = "openpen-home";
    std::string selectedHomeAppName = "OpenFalcon 桌面";
    std::string activeSysUiAppId;
    std::string selectedSysUiAppId = "openfalcon-sysui";
    std::string selectedSysUiAppName = "控制与通知中心";
    std::string stockHomeAppId;
    std::vector<ShellProviderInfo> launchers;
    std::vector<ShellProviderInfo> sysuis;
};

struct SystemSessionHooks {
    std::function<std::vector<RunningAppStatus>()> listRunningApps;
    std::function<std::vector<std::string>()> listPinnedApps;
    std::function<bool(const std::string &appId)> isAppPinned;
    std::function<bool(const std::string &appId, bool pinned, std::string &outErr)> setAppPinned;
    std::function<int()> getMaxPinnedApps;
    std::function<bool(const std::string &appId)> stopApp;
    std::function<void(const std::string &appId)> stopAudioForApp;
    std::function<SessionAudioSnapshot()> queryAudioStatus;
    std::function<std::string(const std::string &rawUrl)> normalizeServiceUrl;
    std::function<void(const std::string &serviceKey)> requestStartService;
    std::function<void(const std::string &serviceKey)> requestStopService;
    std::function<void(uint64_t proxyId)> scheduleProxyConnected;
    std::function<void(const std::string &serviceKey, int32_t reqId, const std::string &action,
                       const std::string &paramsJson)>
        dispatchServiceCommand;
    std::function<void(const std::string &serviceKey, bool connected)> notifyServiceLinkState;
    std::function<std::string()> getShellMode;
    std::function<bool(const std::string &mode)> setShellMode;
    std::function<std::string()> getTouchMode;
    std::function<bool(const std::string &mode)> setTouchMode;
    std::function<std::string()> getEffectiveTouchProfile;
    std::function<ShellConfigSnapshot()> getShellConfig;
    std::function<bool(const std::string &appId, bool activateNow)> selectHomeApp;
    std::function<bool(const std::string &appId)> selectSysUiApp;
    std::function<bool()> openControlShade;
    std::function<bool()> closeControlShade;
    std::function<std::string()> getHomeAppId;
    std::function<std::string()> getTopPanelAppId;
    std::function<std::string()> getStockSettingsAppId;
    std::function<bool()> goHome;
    std::function<bool()> openMultitasking;
    std::function<bool(const std::string &tab)> openSystemSettings;
    std::function<bool(const std::string &tab)> openBuiltinSystemSettings;
    std::function<bool(const std::string &page)> openStockSettings;
    std::function<bool()> isStockSidecarAvailable;
    std::function<bool(const std::string &callerAppId, const std::string &perm, const std::string &apiName)>
        checkShellPermission;
    std::function<void(const std::string &appId)> onAppRuntimePolicyChanged;
    std::function<bool(const std::string &appId, bool keepOn)> setKeepScreenOn;
    std::function<bool(const std::string &appId)> isKeepScreenOn;
    std::function<std::string(const std::string &appId)> inspectAppDom;
    std::function<bool(const std::string &outPath)> captureViewport;
    std::function<void(bool enabled)> setVerboseJsLogs;
    std::function<void(const std::string &senderAppId, const std::string &action, const std::string &payloadJson)>
        emitBroadcast;
    std::function<void(const std::string &callerAppId, const std::string &reqJson, int64_t promiseTicket)>
        startIntentAsync;
    std::function<std::string(const std::string &callerAppId, const std::string &reqJson)>
        queryIntentHandlersJson;
    std::function<bool(const std::string &calleeAppId, const std::string &resultJson)>
        finishIntentResult;
    std::function<bool(uint32_t voiceAction, std::string &outJson)> controlStockVoice;
    std::function<bool(std::string &outJson)> queryStockAiStatus;
    std::function<std::string()> buildSystemSnapshotJson;
};

void notifyServiceReady(const std::string &serviceKey);
void notifyProxyConnectedById(uint64_t proxyId);
void deliverServiceMessage(const std::string &serviceKey, const std::string &topic,
                           const std::string &payloadJson);
void flushDeferredServiceMessagesForContext(JSContext *ctx);
void deliverServiceCommandReply(int32_t reqId, int32_t code, const std::string &resultJson);
bool serviceHasConnection(const std::string &serviceKey);
bool isServicePersistent(const std::string &serviceKey);
size_t countServiceConnections(const std::string &serviceKey);
size_t countDeferredServiceMessages(JSContext *ctx);
size_t countPendingServiceCommands();
void unregisterServiceKey(const std::string &serviceKey);
void cleanupServiceProxiesForContext(JSContext *ctx);
void registerServiceRuntimeGlobals(JSContext *ctx);

void registerCoreSystemJsapis(WlCairoWindow *window,
                              PackageManager *pkgMgr,
                              const SystemSessionHooks &hooks = {});

void registerAllSystemJsapis(WlCairoWindow *window,
                             PackageManager *pkgMgr,
                             PowerManager *powerMgr,
                             const SystemSessionHooks &hooks = {});

bool isBuiltinSystemCModuleLoader(JQuickCModuleLoaderFn fn);

// Dispatches an event from openpen-aid (/run/openpen/ai.sock) to active JS listeners
// on ocr / scan / asr / voice / ai / global modules. Returns total JS listener count invoked.
int dispatchAidEventToJs(JSContext *ctx, const std::string &eventType, const std::string &rawJson);

int dispatchStockPackageEventToJs(JSContext *ctx,
                                  JQuick::ObserverType type,
                                  const JQuick::PackageInfo &info);
size_t countJsPackageListeners(JSContext *ctx);

int dispatchBroadcastToJs(JSContext *ctx,
                          const std::string &senderAppId,
                          const std::string &action,
                          const std::string &payloadJson);

int dispatchIntentToJs(JSContext *ctx, const std::string &intentJson);
void resolveIntentPromiseTicket(int64_t ticket, const std::string &resultJson);
void cleanupPendingIntentPromisesForContext(JSContext *ctx);
void closeWebSocketsForApp(const std::string &appId);

} // namespace openfalcon
