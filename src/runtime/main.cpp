// SPDX-License-Identifier: MIT
#include "runtime_host.h"

namespace openfalcon::runtime_internal {

RuntimeHost *g_activeHost = nullptr;

bool RuntimeHost::init(bool stripMode,
          const std::string &sockPath,
          const std::string &profilePath,
          int stripOverride,
          const std::string &initialAppOverride,
          const std::string &initialPageOverride,
          bool isSubEngine) {
    mIsSubEngine = isSubEngine;
#if defined(OF_DISPLAY_SHM_PROXY)
    mIsSubEngine = true;
#endif
    if (mIsSubEngine) {
        openfalcon::vhalSetSubEngineMode(true);
    }
    mActiveProfilePath = profilePath;
    if (mActiveProfilePath.empty() && ::access("/userdisk/openfalcon/current/device_profile.json", R_OK) == 0) {
        mActiveProfilePath = "/userdisk/openfalcon/current/device_profile.json";
    }
    openfalcon::initCompatAuditFromEnv();
    openfalcon::initGuardrailFromEnv();
    mMainThread = pthread_self();
    openfalcon::setGuardrailToastCallback([this](const std::string &msg) {
        if (pthread_equal(pthread_self(), mMainThread)) {
            mWindow.showToast(msg, 2600);
        } else {
            postMainCallback([this, msg]() { mWindow.showToast(msg, 2600); });
        }
    });
    if (!mIsSubEngine) {
        (void)openfalcon::reapStrayInputGrabs("startup");
    }
    JQuick::initJsapiTraceFromEnv();
    mProfile = openfalcon::detectPlatformProfile(stripMode, profilePath, stripOverride);
    if (mIsSubEngine) {
        mHomeAppId = "__host_home__";
        mProfile.defaultHomeAppId = "__host_home__";
        mProfile.quirks.useStockJsapiExport = false;
        mProfile.quirks.enableStockEdgeGestures = false;
        mProfile.bootServices.clear();
        mProfile.topPanelAppId.clear();
        mProfile.protectedResidentAppIds.clear();
        mProfile.memory.maxIdleBackgroundApps = 0;
        openfalcon::setActiveDeviceProfile(mProfile);
    } else {
        mHomeAppId = (initialAppOverride == "openpen-home") ? std::string("openpen-home")
                                                            : mProfile.defaultHomeAppId;
    }
    mPkgMgr.setReadOnlyStockMode(mIsSubEngine ? true : mProfile.quirks.readOnlyStockFs);
    {
        std::lock_guard<std::mutex> lk(mControlMutex);
        mPinnedKeepAliveApps = openfalcon::loadShellPrefs(mProfile).pinnedApps;
    }
    mTouchModePref = openfalcon::parseTouchModePref(openfalcon::loadTouchModePref(mProfile).c_str(),
                                                    openfalcon::TouchModePref::Auto);

    std::string resolvedSockPath = sockPath;
    if (!mIsSubEngine && !mProfile.storage.tempDir.empty() && mProfile.storage.tempDir != "/tmp") {
        std::string cur;
        for (size_t pos = 0; pos < mProfile.storage.tempDir.size();) {
            size_t sl = mProfile.storage.tempDir.find('/', pos + 1);
            if (sl == std::string::npos) {
                cur = mProfile.storage.tempDir;
                mkdir(cur.c_str(), 0755);
                break;
            }
            cur = mProfile.storage.tempDir.substr(0, sl);
            if (!cur.empty()) mkdir(cur.c_str(), 0755);
            pos = sl;
        }
        if (resolvedSockPath == "/var/run/miniapp-dbg.socket") {
            std::string dir = mProfile.storage.tempDir;
            while (dir.size() > 1 && dir.back() == '/') dir.pop_back();
            resolvedSockPath = dir + "/miniapp-dbg.socket";
        }
    }

    mExeDir = executableDir();
    mModDir = runtimeModuleDir();
    std::vector<std::string> vueCandidates;
    if (const char *envVue = std::getenv("OPENFALCON_VUE_RUNTIME")) {
        if (envVue[0]) vueCandidates.emplace_back(envVue);
    }
    vueCandidates.insert(vueCandidates.end(), {
        mModDir + "/vue.runtime.common.prod.js",
        mModDir + "/../vue.runtime.common.prod.js",
        "/userdisk/openfalcon/current/vue.runtime.common.prod.js",
        "/userdisk/openfalcon/vue.runtime.common.prod.js",
        "/usr/share/openfalcon/vue.runtime.common.prod.js",
        "/etc/miniapp/resources/vue.runtime.common.prod.js",
        mExeDir + "/../third_party/vue2/vue.runtime.common.prod.js",
        mExeDir + "/../../third_party/vue2/vue.runtime.common.prod.js",
        "./third_party/vue2/vue.runtime.common.prod.js"
    });
    std::string vuePath = findFirstExisting(vueCandidates);
    if (vuePath.empty()) {
        fprintf(stderr, "[OpenFalcon] Cannot find vue.runtime.common.prod.js\n");
        return false;
    }
    mVueRuntimeJs = readTextFile(vuePath);

    mHomeAppDir = resolveBuiltinAppDir("openpen-home");
    if (mHomeAppId == "openpen-home" && mHomeAppDir.empty()) {
        if (!mProfile.stockHomeAppId.empty()) {
            fprintf(stderr, "[OpenFalcon] Built-in openpen-home missing; falling back to stock home %s\n",
                    mProfile.stockHomeAppId.c_str());
            mHomeAppId = mProfile.stockHomeAppId;
            mProfile.defaultHomeAppId = mProfile.stockHomeAppId;
        } else {
            fprintf(stderr, "[OpenFalcon] Cannot find built-in apps/openpen-home\n");
            return false;
        }
    }
    if (mProfile.topPanelAppId == "openfalcon-sysui" && resolveBuiltinAppDir("openfalcon-sysui").empty()) {
        mProfile.topPanelAppId = mProfile.stockTopPanelAppId;
        openfalcon::setActiveDeviceProfile(mProfile);
    }

    if (!mWindow.init(mProfile.stripMode, mProfile.screenWidth, mProfile.screenHeight,
                      mProfile.yOffset, !mIsSubEngine && !mProfile.quirks.readOnlyStockFs)) {
        return false;
    }
    openfalcon::setActiveWindowRotated180(mWindow.isRotated180());

#if defined(OF_DISPLAY_SHM_PROXY)
    if (auto *shm = mWindow.shmProxyBackend()) {
        shm->setBackCallback([this]() {
            requestHardwareBackFromPlugin();
        });
        shm->setRotateCallback([](bool rot180) {
            openfalcon::setActiveWindowRotated180(rot180);
        });
        shm->setLifecycleShowCallback([this](bool vis) {
            if (auto *s = mWindow.shmProxyBackend()) {
                s->setVisible(vis);
            }
            if (mSession && mSession->domBridge) {
                mSession->domBridge->setForeground(vis);
                mSession->domBridge->dispatchLifecycleAppShow(vis);
            }
            if (!mCurrentAppId.empty()) {
                JQuick::notifyAppLifecycle(vis ? JQuick::LifecycleOnShow : JQuick::LifecycleOnHide, mCurrentAppId);
            }
            if (vis) mWindow.markDirty();
        });
        shm->setShutdownCallback([this]() {
            g_quitSignal = 1;
            wakeMainLooper();
        });
    }
#endif

    mBackend = openfalcon::createPlatformBackend(mProfile);

    mWindow.setTouchCallback([this](openfalcon::TouchPhase phase, float lx, float ly, int64_t eventTimeMs, uint32_t pointerSlot) {
        if (pointerSlot == 0 && phase == openfalcon::TouchPhase::Down) {
            mAutoIntentChainDepth = 0;
        }
        if (mBackend && mBackend->isScreenOff()) {
            cancelActiveSubEngineTouches(eventTimeMs);
            if (mPanelSlide.active) {
                cancelPanelSlide();
            }
            return;
        }
        if (pointerSlot == 0 && phase == openfalcon::TouchPhase::Down && mPanelSlide.active && mPanelSlide.settling) {
            commitPanelSlideFinish();
        }
        if (pointerSlot == 0) {
            openfalcon::vhalNotifyLogicalTouch(static_cast<int>(phase),
                                             static_cast<int>(std::lround(lx)),
                                             static_cast<int>(std::lround(ly)),
                                             mWindow.logicalWidth(),
                                             mWindow.logicalHeight());
        }
        auto *dom = activeDom();
        const bool stockSidecarActive = (mSession && mSession->isStockSidecarProxy);
        bool immersiveActive = (dom && dom->isImmersiveMode());
#if !defined(OF_DISPLAY_SHM_PROXY)
        if (mSession && mSession->subEngine && mSession->subEngine->immersiveMode()) {
            immersiveActive = true;
        }
#endif
        if (pointerSlot == 0 && mBackend &&
            mBackend->onTouchIntercept(phase, lx, ly, eventTimeMs,
                                       mCurrentAppId, mHomeAppId, dom,
                                       /*allowLeftSwipeBack=*/!stockSidecarActive,
                                       immersiveActive)) {
            cancelActiveSubEngineTouches(eventTimeMs);
#if !defined(OF_DISPLAY_SHM_PROXY)
            if (stockSidecarActive && mStockCoord.sidecar() && mStockCoord.forwardedDown()) {
                mStockCoord.sidecar()->sendTouch(openfalcon::TouchPhase::Cancel, lx, ly, eventTimeMs);
            }
            mStockCoord.clearTouchState();
#endif
            return;
        }
#if !defined(OF_DISPLAY_SHM_PROXY)
        if (stockSidecarActive && mStockCoord.sidecar()) {
            if (pointerSlot > 0) return;
            const bool trackingPanel = (mBackend && mBackend->isTrackingPanelGesture());
            if (phase == openfalcon::TouchPhase::Down) {
                if (trackingPanel) {
                    mStockCoord.setTouchHold(lx, ly, eventTimeMs);
                    return;
                }
                mStockCoord.markForwardedDown();
                mStockCoord.sidecar()->sendTouch(phase, lx, ly, eventTimeMs);
                return;
            }
            if (mStockCoord.touchHold()) {
                if (phase == openfalcon::TouchPhase::Move) {
                    if (trackingPanel) {
                        return;
                    }
                    mStockCoord.markForwardedDown();
                    mStockCoord.sidecar()->sendTouch(openfalcon::TouchPhase::Down,
                                                     mStockCoord.holdDownLx(),
                                                     mStockCoord.holdDownLy(),
                                                     mStockCoord.holdDownMs());
                    mStockCoord.sidecar()->sendTouch(phase, lx, ly, eventTimeMs);
                    return;
                }
                if (phase == openfalcon::TouchPhase::Up) {
                    mStockCoord.clearTouchState();
                    mStockCoord.sidecar()->sendTouch(openfalcon::TouchPhase::Down,
                                                     mStockCoord.holdDownLx(),
                                                     mStockCoord.holdDownLy(),
                                                     mStockCoord.holdDownMs());
                    mStockCoord.sidecar()->sendTouch(openfalcon::TouchPhase::Up, lx, ly, eventTimeMs);
                    return;
                }
                mStockCoord.clearTouchState();
                return;
            }
            if (phase == openfalcon::TouchPhase::Up || phase == openfalcon::TouchPhase::Cancel) {
                mStockCoord.clearTouchState();
            }
            mStockCoord.sidecar()->sendTouch(phase, lx, ly, eventTimeMs);
            return;
        }
        mStockCoord.clearTouchState();
        if (mSession && mSession->subEngine) {
            mSubTouchPipe.setViewport(mWindow.logicalWidth(), mWindow.logicalHeight());
            mSubTouchPipe.setProfile(resolveEffectiveTouchProfile());
            mSubTouchPipe.process(phase, lx, ly, eventTimeMs, pointerSlot,
                [this](openfalcon::TouchPhase ph, float fx, float fy, int64_t ts, uint32_t slot) {
                    if (mSession && mSession->subEngine) {
                        mSession->subEngine->sendTouch(ph, fx, fy, ts, slot);
                    }
                });
            return;
        }
#endif
        if (dom) {
            dom->setTouchModePref(mTouchModePref);
            dom->onTouch(phase, lx, ly, eventTimeMs, pointerSlot);
        }
    });

    mWindow.setAsyncWakeCallback([this]() {
        mWindow.markDirty();
        wakeMainLooper();
    });

    // Ensure main thread has a valid Looper before any native JSAPI plugin or IPC thread initializes
    mMainThreadId = jquick_thread_get_current();
    g_breadcrumbMainTid.store(mMainThreadId, std::memory_order_release);
    JQuick::Looper::prepareMainLooper();
    mBootstrapLooper = JQuick::Looper::myLooper();
    {
        JQuick::sp<JQuick::Looper> oldActiveLooper;
        {
            std::lock_guard<std::mutex> lk(mControlMutex);
            oldActiveLooper = std::move(mActiveLooper);
            mActiveLooper = mBootstrapLooper;
            mAcceptingControlTasks = true;
        }
    }

    if (!mControlServer.start(resolvedSockPath, [this](const std::string &m, const std::string &p, const std::string &b) {
            return handleControlCommand(m, p, b);
        })) {
        fprintf(stderr, "[OpenFalcon] Warning: could not bind debug socket %s\n", resolvedSockPath.c_str());
    }
    if (!mIsSubEngine) {
        if (const char *extraSock = getenv("OPENFALCON_EXTRA_SOCKET")) {
            if (extraSock[0] && resolvedSockPath != extraSock) {
                if (!mExtraControlServer.start(extraSock, [this](const std::string &m, const std::string &p, const std::string &b) {
                        return handleControlCommand(m, p, b);
                    })) {
                    fprintf(stderr, "[OpenFalcon] Warning: could not bind extra debug socket %s\n", extraSock);
                }
            }
        }
    }

    if ((mProfile.quirks.resolveHomeAliasFromRegistry && (mHomeAppId.empty() || mHomeAppId == "HOME")) ||
        mHomeAppId.empty() || !mProfile.quirks.readOnlyStockFs ||
        !mPkgMgr.registryFilePath().empty()) {
        // Bootstrap temporary parser runtime to initialize, normalize & warm package registry cache once
        JSRuntime *tmpRt = JS_NewRuntime();
        JSContext *tmpCtx = JS_NewContext(tmpRt);
        mPkgMgr.ensureDirectoriesAndRegistry(tmpCtx);
        refreshAppLookupCaches(tmpCtx);
        if (mProfile.quirks.resolveHomeAliasFromRegistry) {
            std::string resolvedHome = mPkgMgr.resolveAppIdAlias(tmpCtx, "HOME");
            if (!resolvedHome.empty() && resolvedHome != "HOME") {
                if (mProfile.stockHomeAppId.empty()) {
                    mProfile.stockHomeAppId = resolvedHome;
                    openfalcon::setActiveDeviceProfile(mProfile);
                }
                if (openfalcon::loadShellModePref(mProfile) == "stock") {
                    std::lock_guard<std::mutex> lk(mControlMutex);
                    mHomeAppId = resolvedHome;
                }
            }
        }
        JS_FreeContext(tmpCtx);
        JS_FreeRuntime(tmpRt);
    } else {
        mPkgMgr.ensureDirectoriesAndRegistry(nullptr);
        refreshAppLookupCaches(nullptr);
    }
    if (!mIsSubEngine) {
        validateAndSyncShellPrefs(/*toastOnFallback=*/false);
        if (!initialAppOverride.empty()) {
            // Keep explicit --app override for startup if requested, while profile remains synced.
        }
    }

    g_activeHost = this;
    JQuick::registerGetAppDataDirFunc([](const std::string &appid) -> std::string {
        if (appid.empty()) return {};
        if (g_activeHost) {
            return g_activeHost->resolveAppDataDir(appid);
        }
        return openfalcon::resolveAppDataDirectory(appid);
    });
    JQuick::registerExchangeAppidFunc([](const std::string &appid) -> std::string {
        if (!g_activeHost || appid.empty()) return appid;
        return g_activeHost->resolveAppAlias(appid);
    });
    auto onJQuickStartApp = [](const std::string &appid, const std::string &page,
                               const std::map<std::string, std::string> &params) {
        if (!g_activeHost || appid.empty()) return;
        std::string resolvedId = g_activeHost->resolveAppAlias(appid);
        if (!g_activeHost->mProfile.stockHomeAppId.empty() &&
            resolvedId == g_activeHost->mProfile.stockHomeAppId &&
            (page.empty() || page == "index") && params.empty()) {
            resolvedId = g_activeHost->currentHomeAppId();
        }
        std::string targetPage = page.empty() ? "index" : page;
        if (!params.empty()) {
            bool first = (targetPage.find('?') == std::string::npos);
            for (const auto &kv : params) {
                targetPage.push_back(first ? '?' : '&');
                first = false;
                targetPage += urlEncodeComponent(kv.first) + "=" + urlEncodeComponent(kv.second);
            }
        }
        g_activeHost->requestLaunchFromPlugin(resolvedId, targetPage);
    };
    JQuick::registerStartAppFunc(onJQuickStartApp);
    JQuick::registerStartAppServiceFunc([](const std::string &appid, const std::string &page,
                                           const std::map<std::string, std::string> & /*params*/) {
        if (!g_activeHost || appid.empty()) return;
        std::string resolvedId = g_activeHost->resolveAppAlias(appid);
        std::string svcName = page.empty() ? "index" : page;
        size_t sl = svcName.rfind('/');
        if (sl != std::string::npos) svcName = svcName.substr(sl + 1);
        size_t q = svcName.find('?');
        if (q != std::string::npos) svcName = svcName.substr(0, q);
        if (!resolvedId.empty() && !svcName.empty()) {
            g_activeHost->enqueueStartService("falcon://" + resolvedId + "/" + svcName);
        }
    });
    JQuick::registerCloseAppFunc([](const std::string &appid, bool force) {
        if (!g_activeHost || appid.empty()) return;
        g_activeHost->requestCloseFromPlugin(appid, force);
    });
    falcon::setPostMessageFunction([](void (*cb)(void *, int, char **), void *opaque,
                                        int argc, char **argv) -> bool {
        return g_activeHost && g_activeHost->enqueueHostJsMessage(cb, opaque, argc, argv);
    });
    mNormalizedBootServices.clear();
    for (const auto &bs : mProfile.bootServices) {
        if (!bs.empty()) {
            mNormalizedBootServices.insert(bs);
            std::string norm = normalizeServiceUrl(bs);
            if (!norm.empty()) mNormalizedBootServices.insert(norm);
        }
    }
    JQuick::addCustomEnvChangeListener(&RuntimeHost::onNativeCustomEnvChanged);

    openfalcon::PlatformHostCallbacks hostCbs;
    hostCbs.goHome = [this]() {
        {
            std::lock_guard<std::mutex> lk(mControlMutex);
            mPendingLaunchApp = mHomeAppId;
            mPendingLaunchPage = "index";
            mPendingForceCloseCurrent = false;
        }
        wakeMainLooper();
    };
    hostCbs.navigateBack = [this]() { requestHardwareBackFromPlugin(); };
    hostCbs.launchApp = [this](const std::string &appid, const std::string &page) {
        requestLaunchFromPlugin(appid, page);
    };
    hostCbs.wakeMainLooper = [this]() { wakeMainLooper(); };
    hostCbs.enqueueAidEvent = [this](const std::string &evType, const std::string &rawJson) {
        {
            std::lock_guard<std::mutex> lk(mControlMutex);
            mPendingAidEvents.emplace_back(evType, rawJson);
        }
        wakeMainLooper();
    };
    hostCbs.onSystemJsapisUpdated = [this](const std::map<std::string, JQuickCModuleLoaderFn> &loaders) {
        if (mSession && mSession->domBridge) {
            mSession->domBridge->mergeCModuleLoaders(loaders);
        }
        for (const auto &bg : mBackgroundSessions) {
            if (bg && bg->domBridge) {
                bg->domBridge->mergeCModuleLoaders(loaders);
            }
        }
    };
    hostCbs.onFontsReloaded = [this]() {
        openfalcon::clearLayoutFontCaches();
        if (mSession && mSession->domBridge) {
            mSession->domBridge->invalidateAllLayouts();
        }
        for (const auto &bg : mBackgroundSessions) {
            if (bg && bg->domBridge) {
                bg->domBridge->invalidateAllLayouts();
            }
        }
        mWindow.invalidateFontCaches();
    };
    hostCbs.onPanelPullMove = [this](bool pullingToShow, float ly, int64_t eventTimeMs) {
        handlePanelPullMove(pullingToShow, ly, eventTimeMs);
    };
    hostCbs.onRawKey = [this](const std::string &keyName, bool down, uint32_t rawCode) {
#if !defined(OF_DISPLAY_SHM_PROXY)
        if (mSession && mSession->subEngine) {
            mSession->subEngine->sendKeyEvent(keyName, down, rawCode);
        }
#else
        (void)keyName; (void)down; (void)rawCode;
#endif
    };
    hostCbs.onPanelPullRelease = [this](bool pullingToShow, float ly, float vyPxPerSec,
                                        bool cancelled, int64_t eventTimeMs) {
        handlePanelPullRelease(pullingToShow, ly, vyPxPerSec, cancelled, eventTimeMs);
    };
    if (mBackend) {
        mBackend->init(mProfile, &mWindow, &mPkgMgr, hostCbs);
    }
    mWindow.setImeActiveChangedCallback([this](bool active) {
        syncImeCaptureState();
        syncImeLocalSendState(active);
    });
#if !defined(OF_DISPLAY_SHM_PROXY)
    if (!mIsSubEngine && mProfile.quirks.useStockFalconSidecar) {
        mWindow.setImeVoiceCallback([this](bool cancelOnly) {
            if (cancelOnly) {
                if (mStockCoord.sidecar()) mStockCoord.sidecar()->sendVoiceControl(3u /*Cancel*/);
            } else {
                if ((mStockCoord.sidecar() || ensureStockSidecarAlive(/*waitFirstFrame=*/false)) && mStockCoord.sidecar()) {
                    mStockCoord.sidecar()->sendVoiceControl(0u /*Toggle*/);
                } else {
                    mWindow.showToast("原厂语音子引擎未就绪", 1800);
                }
            }
        });
    }
#endif
    if (!mIsSubEngine) {
        auto &hal = openfalcon::DeviceHalHub::instance();
#if defined(OF_PLATFORM_YOUDAO_STOCK)
        const bool enableHalKeyMonitor =
            mProfile.quirks.useStockFalconSidecar || !mProfile.quirks.useStockJsapiExport;
#else
        constexpr bool enableHalKeyMonitor = false;
#endif
        openfalcon::HalWindowBridge winBridge;
        winBridge.getGripHand = [this]() { return mWindow.gripHand(); };
        winBridge.setGripHand = [this](openfalcon::PenGripHand h) { mWindow.setGripHand(h); };
        winBridge.isRotated180 = [this]() { return mWindow.isRotated180(); };
        winBridge.markDirty = [this]() { mWindow.markDirty(); };
        winBridge.setScreenPower = [this](bool on) { mWindow.setScreenPower(on); };
        winBridge.onDisplayHardwareWoke = [this]() { mWindow.onDisplayHardwareWoke(); };
        winBridge.isSelfManagedCompositorActive = [this]() { return mWindow.isSelfManagedWestonActive(); };
        hal.init(mProfile, std::move(winBridge), enableHalKeyMonitor);
        if (enableHalKeyMonitor) {
            hal.setHomeLongPressHandler([this]() {
                postMainCallback([this]() {
                    if (mWindow.isImeActive()) {
                        mWindow.triggerImeVoiceToggle();
                    }
                });
            });
            hal.setHomeKeyHandler([this]() {
                postMainCallback([this]() {
                    mAutoIntentChainDepth = 0;
                    if (mWindow.isPowerMenuActive()) {
                        mWindow.closePowerMenu();
                        mWindow.markDirty();
                        return;
                    }
                    if (mWindow.isIntentChooserActive()) {
                        mWindow.closeIntentChooser(/*invokeCancel=*/true);
                        mWindow.markDirty();
                        return;
                    }
                    if (mWindow.isImeActive() && mWindow.isImeVoiceRecording()) {
                        mWindow.triggerImeVoiceToggle();
                        return;
                    }
                    if (mWindow.isImeActive()) {
                        mWindow.closeIme("", false);
                    }
                    if (mPanelSlide.active) {
                        cancelPanelSlide(true);
                    }
                    const auto prefs = openfalcon::loadShellPrefs(mProfile);
                    const std::string customHome =
                        prefs.selectedHomeAppId.empty() ? std::string("openpen-home") : prefs.selectedHomeAppId;
                    const std::string homeTarget =
                        (prefs.shellMode == "stock" && !mProfile.stockHomeAppId.empty())
                            ? mProfile.stockHomeAppId
                            : customHome;
                    {
                        std::lock_guard<std::mutex> lk(mControlMutex);
                        mHomeAppId = homeTarget;
                    }
#if !defined(OF_DISPLAY_SHM_PROXY)
                    if (mStockCoord.sidecar() && homeTarget != mProfile.stockHomeAppId) {
                        mStockCoord.sidecar()->sendLifecycleShow(false);
                        mStockCoord.markHiddenIfNeeded(monotonicNowMs());
                    }
#endif
                    launchApp(homeTarget, "index", /*forceCloseCurrent=*/false, /*recordBackStack=*/false);
                });
            });
            hal.setScreenWakeHandler([this]() {
                postMainCallback([this]() {
                    mWindow.setScreenPower(true);
                    mWindow.markDirty();
                });
            });
            hal.setPowerShortPressHandler([this]() {
                postMainCallback([this]() {
                    mAutoIntentChainDepth = 0;
                    if (mWindow.isPowerMenuActive()) {
                        mWindow.closePowerMenu();
                        mWindow.markDirty();
                        return;
                    }
                    if (mWindow.isIntentChooserActive()) {
                        mWindow.closeIntentChooser(/*invokeCancel=*/true);
                        mWindow.markDirty();
                        return;
                    }
                    if (mPanelSlide.active) {
                        cancelPanelSlide();
                    }
                    if (mBackend) {
                        mBackend->setScreenOff(true);
                    } else {
                        mWindow.setScreenPower(false);
                        openfalcon::DeviceHalHub::instance().setScreenOff(true);
                    }
                });
            });
            hal.setPowerMenuHandler([this]() {
                postMainCallback([this]() {
                    if (mWindow.isPowerMenuActive()) return;
                    mWindow.openPowerMenu([this](openfalcon::PowerAction act) {
                        switch (act) {
                            case openfalcon::PowerAction::ScreenOff:
                                if (mPanelSlide.active) {
                                    cancelPanelSlide();
                                }
                                if (mBackend) {
                                    mBackend->setScreenOff(true);
                                } else {
                                    mWindow.setScreenPower(false);
                                    openfalcon::DeviceHalHub::instance().setScreenOff(true);
                                }
                                break;
                            case openfalcon::PowerAction::SwitchStock: {
                                const std::string agentBin = openfalcon::resolveOpenFalconRootDir() + "/bin/of-agent";
                                if (::access(agentBin.c_str(), X_OK) == 0) {
                                    const std::string cmd = agentBin + " restore >/dev/null 2>&1 &";
                                    (void)::system(cmd.c_str());
                                }
                                break;
                            }
                            case openfalcon::PowerAction::Reboot:
                                ::sync();
                                (void)::system("reboot");
                                break;
                            case openfalcon::PowerAction::PowerOff:
                                ::sync();
                                (void)::system("poweroff");
                                break;
                            case openfalcon::PowerAction::Cancel:
                            default:
                                break;
                        }
                    });
                });
            });
            hal.setMediaKeyHandler([this](const char *action) {
                if (!action) return;
                openfalcon::MediaControlAction act = openfalcon::MediaControlAction::Toggle;
                if (std::strcmp(action, "play") == 0) {
                    act = openfalcon::MediaControlAction::Play;
                } else if (std::strcmp(action, "pause") == 0) {
                    act = openfalcon::MediaControlAction::Pause;
                } else if (std::strcmp(action, "stop") == 0) {
                    act = openfalcon::MediaControlAction::Stop;
                } else if (std::strcmp(action, "next") == 0) {
                    act = openfalcon::MediaControlAction::Next;
                } else if (std::strcmp(action, "prev") == 0) {
                    act = openfalcon::MediaControlAction::Previous;
                }
                openfalcon::MediaSessionManager::instance().dispatchControl(act);
            });
        }
#if defined(OF_PLATFORM_YOUDAO_STOCK)
        if (!mProfile.quirks.enableStockEdgeGestures && mProfile.quirks.useStockFalconSidecar) {
            // Keep sidecar raw key handler active on stock firmware as well
        }
        hal.setRawKeyHandler([this](const std::string &keyName, bool down, uint32_t rawCode) {
            postMainCallback([this, keyName, down, rawCode]() {
                if (auto *dom = activeDom()) {
                    dom->dispatchHardwareKey(keyName, down ? 1 : 0);
                }
#if !defined(OF_DISPLAY_SHM_PROXY)
                if (mSession && mSession->subEngine) {
                    mSession->subEngine->sendKeyEvent(keyName, down, rawCode);
                }
#else
                (void)rawCode;
#endif
            });
        });
#endif
        hal.setGripHandChangedCallback([this](openfalcon::PenGripHand, int, bool rotated180) {
#if !defined(OF_DISPLAY_SHM_PROXY)
            postMainCallback([this, rotated180]() {
                if (mSession && mSession->subEngine) {
                    mSession->subEngine->syncRotate180(rotated180);
                }
                if (mStockCoord.sidecar() && mStockCoord.sidecar()->checkAlive()) {
                    mStockCoord.sidecar()->syncRotate180(rotated180);
                }
                mWindow.markDirty();
            });
#else
            (void)rotated180;
            postMainCallback([this]() { mWindow.markDirty(); });
#endif
        });
        hal.setWifiToggleHook([this](bool enable) -> bool {
#if !defined(OF_DISPLAY_SHM_PROXY) && defined(OF_PLATFORM_YOUDAO_STOCK)
            if (mProfile.quirks.useStockFalconSidecar && mStockCoord.sidecar() && mStockCoord.sidecar()->checkAlive()) {
                mStockCoord.sidecar()->sendSyncStockToggle(/*isBluetooth=*/false, enable);
            }
#else
            (void)enable;
#endif
            return false; // Always proceed with DeviceHalHub hardware toggle
        });
        hal.setBluetoothToggleHook([this](bool enable) -> bool {
#if !defined(OF_DISPLAY_SHM_PROXY) && defined(OF_PLATFORM_YOUDAO_STOCK)
            if (mProfile.quirks.useStockFalconSidecar && mStockCoord.sidecar() && mStockCoord.sidecar()->checkAlive()) {
                mStockCoord.sidecar()->sendSyncStockToggle(/*isBluetooth=*/true, enable);
            }
#else
            (void)enable;
#endif
            return false; // Always proceed with DeviceHalHub hardware toggle
        });
        hal.setRouteChangedCallback([this](const openfalcon::AudioRouteState &prev,
                                           const openfalcon::AudioRouteState &curr,
                                           bool hardwareDisconnect) {
            openfalcon::HostAudioMixer::instance().notifyRouteChanged();
            if (hardwareDisconnect) {
                openfalcon::MediaSessionManager::instance().handleBecomingNoisy();
            }
            if (prev.btConnected != curr.btConnected) {
                openfalcon::NotificationPostOptions nopts;
                nopts.appId = mProfile.topPanelAppId.empty() ? std::string("openfalcon-sysui") : mProfile.topPanelAppId;
                nopts.appName = "音频";
                nopts.tag = "audio_route";
                nopts.title = curr.btConnected ? "蓝牙音频已连接" : "音频输出已切换";
                nopts.body = curr.btConnected ? ("当前输出: " + curr.deviceName)
                                              : "蓝牙已断开，已切回设备扬声器";
                nopts.priority = openfalcon::NotificationPriority::Default;
                openfalcon::NotificationCenter::instance().post(nopts);
            }
            postMainCallback([this]() { mWindow.markDirty(); });
        });
        hal.setStockRouteSyncCallback([this](int stockType,
                                             const std::string &btMac,
                                             const std::string &devName) {
#if !defined(OF_DISPLAY_SHM_PROXY)
            if (mProfile.quirks.useStockFalconSidecar) {
                auto &car = mStockCoord.cachedAudioRoute();
                car.valid = true;
                car.stockType = stockType;
                car.btMac = btMac;
                car.devName = devName;
                if (mStockCoord.sidecar() && mStockCoord.sidecar()->checkAlive()) {
                    mStockCoord.sidecar()->sendSetAudioRoute(static_cast<uint32_t>(stockType), btMac, devName);
                }
                return;
            }
#endif
#if defined(OF_PLATFORM_YOUDAO_STOCK)
            (void)openfalcon::StockOcrVoiceBridge::instance().selectStockAudioOutput(
                stockType, btMac, devName);
#else
            (void)stockType;
            (void)btMac;
            (void)devName;
#endif
        });
        auto &mixer = openfalcon::HostAudioMixer::instance();
        mixer.start();
        mixer.setActivityCallback([this](const std::string &appId, bool outputting) {
            openfalcon::MediaSessionManager::instance().reportImplicitActivity(appId, outputting, false);
            postMainCallback([this]() { mWindow.markDirty(); });
        });
        auto &media = openfalcon::MediaSessionManager::instance();
        media.setMetadataResolver([this](const std::string &appId, std::string &outName, std::string &outIcon) {
            std::lock_guard<std::mutex> lk(mControlMutex);
            auto it = mAppMetaCache.find(appId);
            if (it != mAppMetaCache.end()) {
                outName = it->second.first;
                outIcon = it->second.second;
            }
        });
        media.setActionDispatcher([this](const std::string &appId,
                                         openfalcon::MediaControlAction action,
                                         int64_t seekMs) {
            postMainCallback([this, appId, action, seekMs]() {
                dispatchMediaControlOnMain(appId, action, seekMs);
            });
        });
        media.setChangeCallback([this]() {
            postMainCallback([this]() {
                updateKeepScreenOnState();
                mWindow.markDirty();
            });
        });
        auto &nc = openfalcon::NotificationCenter::instance();
        nc.setHeadsUpCallback([this](const openfalcon::NotificationItem &item) {
            postMainCallback([this, item]() {
                if (!mProfile.topPanelAppId.empty() && mCurrentAppId == mProfile.topPanelAppId) {
                    return;
                }
                std::string appName = item.appName;
                if (appName.empty() && !item.appId.empty()) {
                    std::lock_guard<std::mutex> lk(mControlMutex);
                    auto it = mAppMetaCache.find(item.appId);
                    if (it != mAppMetaCache.end()) appName = it->second.first;
                }
                mWindow.showHeadsUpBanner(item.id, appName, item.title, item.body, item.actionUrl, 3200);
            });
        });
        nc.setChangeCallback([this]() {
            postMainCallback([this]() { mWindow.markDirty(); });
        });
        mWindow.setHeadsUpActionCallback([this](const std::string &actionUrl) {
            if (actionUrl.empty()) return;
            std::string rest = actionUrl;
            if (rest.rfind("falcon://", 0) == 0) rest = rest.substr(9);
            while (!rest.empty() && rest[0] == '/') rest.erase(0, 1);
            size_t sl = rest.find('/');
            std::string appPart = (sl != std::string::npos) ? rest.substr(0, sl) : rest;
            std::string pagePart = (sl != std::string::npos) ? rest.substr(sl + 1) : std::string("index");
            if (pagePart.empty()) pagePart = "index";
            std::string targetId = resolveAppAlias(appPart);
            if (!targetId.empty()) {
                launchApp(targetId, pagePart, false, true);
            }
        });
    }

    if (mStockPkgObsId == 0) {
        mStockPkgObsId = JQuick::PackageManager::instance()->addObserver(
            [this](JQuick::ObserverType type, const JQuick::PackageInfo &info) {
                dispatchPackageBridgeEventToSessions(type, info);
            });
    }

    std::string bootApp = initialAppOverride.empty() ? mHomeAppId : initialAppOverride;
    std::string bootPage = initialPageOverride.empty() ? std::string("index") : initialPageOverride;
    bool homeOk = launchApp(bootApp, bootPage);
    if (homeOk && mSession && mSession->bootFailed &&
        (!mSession->domBridge || !mSession->domBridge->activeRoot())) {
        homeOk = false;
    }
    if (!mIsSubEngine && !homeOk && bootApp != "openpen-home" && !mHomeAppDir.empty()) {
        homeOk = fallbackToBuiltinOpenpenHome(bootApp, /*forceCloseCurrent=*/true);
    }
#if defined(OF_DISPLAY_SHM_PROXY)
    if (auto *shm = mWindow.shmProxyBackend()) {
        shm->notifyBootResult(mSession ? mSession->bootFailed : !homeOk);
    }
#endif
    if (homeOk && mSession && mSession->bootFailed &&
        (!mSession->domBridge || !mSession->domBridge->activeRoot())) {
        homeOk = false;
    }
    if (!homeOk) {
        fprintf(stderr, "[OpenFalcon] Fatal: initial home app failed to boot; aborting startup\n");
        shutdown();
        return false;
    }
    if (!mIsSubEngine && mProfile.quirks.useStockFalconSidecar) {
#if !defined(OF_DISPLAY_SHM_PROXY)
        const bool stockShell = (openfalcon::loadShellModePref(mProfile) == "stock");
        if (stockShell && !(mSession && mSession->isStockSidecarProxy)) {
            mStockCoord.schedulePrewarm(monotonicNowMs() + 300);
        }
#endif
        if (!mProfile.topPanelAppId.empty() && mProfile.topPanelAppId != mCurrentAppId &&
            mProfile.memory.maxIdleBackgroundApps > 0) {
            mTopPanelPrewarmPending = true;
            mTopPanelPrewarmDueMs = monotonicNowMs() + 1200;
        }
    } else if (!mIsSubEngine && initialAppOverride != "openpen-home") {
        for (const auto &svc : mProfile.bootServices) {
            enqueueStartService(svc);
        }
        if (!mProfile.topPanelAppId.empty() && mProfile.topPanelAppId != mCurrentAppId &&
            mProfile.memory.maxIdleBackgroundApps > 0) {
            mTopPanelPrewarmPending = true;
            mTopPanelPrewarmDueMs = monotonicNowMs() + 1200;
        }
    }
    return homeOk;
}

void RuntimeHost::shutdown() {
    if (mStockPkgObsId != 0) {
        JQuick::PackageManager::instance()->removeObserver(mStockPkgObsId);
        mStockPkgObsId = 0;
    }
    JQuick::removeCustomEnvChangeListener(&RuntimeHost::onNativeCustomEnvChanged);
    falcon::setPostMessageFunction(nullptr);
    g_activeHost = nullptr;
    JQuick::registerStartAppFunc(nullptr);
    JQuick::registerStartAppServiceFunc(nullptr);
    JQuick::registerCloseAppFunc(nullptr);
    JQuick::registerExchangeAppidFunc(nullptr);
    JQuick::setTopApp("");
    JQuick::Looper::setMainLooper(JQuick::sp<JQuick::Looper>());
    mExtraControlServer.stop();
    mControlServer.stop();
    mKeepScreenOnApps.clear();
    updateKeepScreenOnState();
    {
        std::deque<std::shared_ptr<ControlSyncTask>> leftover;
        JQuick::sp<JQuick::Looper> oldActiveLooper;
        {
            std::lock_guard<std::mutex> lk(mControlMutex);
            mAcceptingControlTasks = false;
            leftover.swap(mPendingControlTasks);
            mPendingMainCallbacks.clear();
            oldActiveLooper = std::move(mActiveLooper);
        }
        for (auto &task : leftover) {
            if (!task) continue;
            {
                std::lock_guard<std::mutex> lk(task->mtx);
                task->canceled = true;
                task->done = true;
            }
            task->cv.notify_all();
        }
    }
    if (mSession) {
        destroySession(std::move(mSession));
    }
    mRt = nullptr;
    mCtx = nullptr;
    while (!mBackgroundSessions.empty()) {
        auto bg = std::move(mBackgroundSessions.back());
        mBackgroundSessions.pop_back();
        destroySession(std::move(bg));
    }
    openfalcon::forceReleasePluginMediaPipelines();
#if !defined(OF_DISPLAY_SHM_PROXY)
    mStockCoord.shutdown();
#endif
    reapRetiredSessions(true);
    if (mBootstrapLooper.get()) {
        mBootstrapLooper->stop();
        mBootstrapLooper->clearPendingTasks();
        mBootstrapLooper = JQuick::sp<JQuick::Looper>();
    }
    if (!mIsSubEngine) {
        mWindow.setImeActiveChangedCallback(nullptr);
        mImeLocalSend.stop();
        mWindow.setImeLocalSendHint("");
        mWindow.setImeVoiceCallback(nullptr);
        mWindow.setHeadsUpActionCallback(nullptr);
        openfalcon::NotificationCenter::instance().setHeadsUpCallback(nullptr);
        openfalcon::NotificationCenter::instance().setChangeCallback(nullptr);
        openfalcon::MediaSessionManager::instance().setMetadataResolver(nullptr);
        openfalcon::MediaSessionManager::instance().setActionDispatcher(nullptr);
        openfalcon::MediaSessionManager::instance().setChangeCallback(nullptr);
        openfalcon::HostAudioMixer::instance().setActivityCallback(nullptr);
        openfalcon::HostAudioMixer::instance().shutdown();
        openfalcon::DeviceHalHub::instance().setStockRouteSyncCallback(nullptr);
        openfalcon::DeviceHalHub::instance().setRouteChangedCallback(nullptr);
        openfalcon::DeviceHalHub::instance().shutdown();
    }
    if (mBackend) {
        mBackend->shutdown();
        mBackend.reset();
    }
    mWindow.shutdown();
    openfalcon::shutdownFontManager();
}

void RuntimeHost::runLoop() {
    while (!g_quitSignal) {
        int64_t nextReapMs = reapRetiredSessions(false);
        if (mPendingPkgSync.exchange(false, std::memory_order_acq_rel)) {
            syncPackagesAndNotifyHome();
        }
        drainCustomEnvUpdates();
        drainMainCallbacks();
        drainAidEvents();
        drainPendingHostJsMsgs();
        drainJobs();
        checkPendingServicesAndCommands();
        checkPendingNavigation();

        int64_t now = monotonicNowMs();
        int64_t nextLooperMs = drainAllLoopersAndJobs();
        drainCustomEnvUpdates();
        drainMainCallbacks();
        drainAidEvents();
        drainPendingHostJsMsgs();
        drainJobs();
        checkPendingServicesAndCommands();
        checkPendingNavigation();

        int64_t nextToastMs = mWindow.checkTimers(now);
        int64_t nextPowerMs = mBackend ? mBackend->checkTimers(now) : -1;
        drainCustomEnvUpdates();
        const bool screenOff = mBackend && mBackend->isScreenOff();
        if (screenOff && !mWasScreenOff) {
            mWindow.clearToast();
        } else if (!screenOff && mWasScreenOff) {
            mWindow.setScreenPower(true);
            mWindow.markDirty();
        }
        mWasScreenOff = screenOff;
        if (screenOff && mPanelSlide.active) {
            cancelPanelSlide();
        }

        openfalcon::DomBridge *fgDom = activeDom();
        int64_t nextPanelSlideMs = (!screenOff) ? tickPanelSlide(now) : -1;
        fgDom = activeDom();
        int64_t nextAnimMs = (!screenOff && fgDom) ? fgDom->tickAnimations(now) : -1;
        if (!screenOff && fgDom) {
            drainForegroundJobs();
            checkPendingNavigation();
            fgDom = activeDom();
        }

        now = monotonicNowMs();
        if (!screenOff && fgDom &&
            (fgDom->hasPendingPreRenderEvents() || mWindow.isDirty()) &&
            mWindow.canPresentFrame(now)) {
            if (fgDom->hasPendingPreRenderEvents()) {
                fgDom->flushPreRenderEvents(false);
                drainForegroundJobs();
                checkPendingNavigation();
                fgDom = activeDom();
            }
            if (fgDom) {
                fgDom->ensureLayout();
                fgDom->flushPostRenderEvents();
                drainForegroundJobs();
                checkPendingNavigation();
                fgDom = activeDom();
            }

            now = monotonicNowMs();
            if (!screenOff && mWindow.isDirty() && fgDom && mWindow.canPresentFrame(now)) {
                renderOrCaptureScene(nullptr);
#if !defined(OF_DISPLAY_SHM_PROXY)
                if (mSession && mSession->subEngine &&
                    mSession->subEngine->kind() == SubEngineKind::FlutterV1) {
                    mSession->subEngine->sendFrameAckIfPending(now);
                }
#endif
                fgDom->flushPostRenderEvents();
                drainForegroundJobs();
                checkPendingNavigation();
            }
        }
        mWindow.flush();

#if !defined(OF_DISPLAY_SHM_PROXY)
        if (mStockCoord.prewarmPending()) {
            now = monotonicNowMs();
            if (now >= mStockCoord.prewarmDueMs()) {
                fgDom = activeDom();
                const bool userBusy = mPanelSlide.active ||
                                      (fgDom && (fgDom->isDraggingHorizontalScroller() ||
                                                 fgDom->isDraggingVerticalScroller() ||
                                                 fgDom->isDraggingSeekbar() ||
                                                 fgDom->hasActiveAnimation()));
                if (userBusy) {
                    mStockCoord.schedulePrewarm(now + 350);
                } else {
                    mStockCoord.cancelPrewarm();
                    if (ensureStockSidecarAlive(/*waitFirstFrame=*/false) &&
                        mStockCoord.sidecar() && !(mSession && mSession->isStockSidecarProxy)) {
                        mStockCoord.markHiddenIfNeeded(now);
                    }
                }
            }
        }
#endif
        if (mTopPanelPrewarmPending) {
            now = monotonicNowMs();
            if (now >= mTopPanelPrewarmDueMs) {
                bool servicesIdle = !hasPendingServiceWork();
                fgDom = activeDom();
                const bool userBusy = mPanelSlide.active ||
                                      (fgDom && (fgDom->isDraggingHorizontalScroller() ||
                                                 fgDom->isDraggingVerticalScroller() ||
                                                 fgDom->isDraggingSeekbar() ||
                                                 fgDom->hasActiveAnimation()));
                if (!servicesIdle || userBusy) {
                    mTopPanelPrewarmDueMs = now + 350;
                } else {
                    mTopPanelPrewarmPending = false;
                    prewarmResidentApp(mProfile.topPanelAppId);
                }
            }
        }

        if (mDeferredLaunchCleanupPending) {
            now = monotonicNowMs();
            if (now >= mDeferredLaunchCleanupDueMs) {
                fgDom = activeDom();
                const bool userBusy = mPanelSlide.active || mWindow.isDirty() ||
                                      hasPendingServiceWork() ||
                                      (fgDom && (fgDom->isDraggingHorizontalScroller() ||
                                                 fgDom->isDraggingVerticalScroller() ||
                                                 fgDom->isDraggingSeekbar() ||
                                                 fgDom->hasActiveAnimation()));
                if (userBusy) {
                    mDeferredLaunchCleanupDueMs = now + 600;
                } else {
                    mDeferredLaunchCleanupPending = false;
                    pruneIdleHeadlessServiceSessions(now);
                    mLastIdleMemTrimMs = now;
                    runGcAcrossAllSessions();
                    if (mRt) {
                        JSMemoryUsage imu{};
                        JS_ComputeMemoryUsage(mRt, &imu);
                        mLastIdleGcMallocSize = imu.malloc_size;
                    }
                    trimProcessHeap();
                }
            }
        }

        now = monotonicNowMs();
        int64_t nextIdleSvcMs = nextIdleHeadlessServiceReapMs(now);
        int timeoutMs = -1;
        auto mergeTimeout = [&](int64_t t) {
            if (t < 0) return;
            int ti = static_cast<int>(std::min<int64_t>(t, 60000));
            if (timeoutMs < 0 || ti < timeoutMs) timeoutMs = ti;
        };
        mergeTimeout(nextLooperMs);
        mergeTimeout(nextPanelSlideMs);
        mergeTimeout(nextAnimMs);
        mergeTimeout(nextToastMs);
        mergeTimeout(nextPowerMs);
        mergeTimeout(nextReapMs);
        mergeTimeout(nextIdleSvcMs);
        if (!mIsSubEngine) {
            mergeTimeout(openfalcon::DeviceHalHub::instance().checkTimers(now));
        }
        mergeTimeout(mWindow.checkTouchTimers(now));
#if !defined(OF_DISPLAY_SHM_PROXY)
        mSubTouchPipe.flushDue(now, [this](openfalcon::TouchPhase ph, float fx, float fy, int64_t ts, uint32_t slot) {
            if (mSession && mSession->subEngine) {
                mSession->subEngine->sendTouch(ph, fx, fy, ts, slot);
            }
        });
        mergeTimeout(mSubTouchPipe.nextDeadlineMs(now));
#endif
        if (mTopPanelPrewarmPending) {
            mergeTimeout(std::max<int64_t>(0, mTopPanelPrewarmDueMs - now));
        }
#if !defined(OF_DISPLAY_SHM_PROXY)
        if (mStockCoord.prewarmPending()) {
            mergeTimeout(std::max<int64_t>(0, mStockCoord.prewarmDueMs() - now));
        }
        if (mStockCoord.hasSidecar()) {
            mergeTimeout(mStockCoord.evaluateAndMaybeHibernate(
                mProfile, now, /*heavySubEngineLaunching=*/false, makeStockSidecarDeps()));
        }
#endif
        if (mDeferredLaunchCleanupPending) {
            mergeTimeout(std::max<int64_t>(0, mDeferredLaunchCleanupDueMs - now));
        }
        fgDom = activeDom();
        if (!screenOff &&
            (mWindow.isDirty() || (fgDom && fgDom->hasPendingPreRenderEvents()))) {
            mergeTimeout(mWindow.canPresentFrame(now) ? 0 : mWindow.nextFrameWaitMs(now));
        } else if (screenOff && mWindow.isDirty()) {
            mergeTimeout(250);
        }

        std::vector<struct pollfd> pfds;
        int wlFd = mWindow.getDisplayFd();
        if (wlFd >= 0) pfds.push_back(pollfd{wlFd, POLLIN, 0});

        size_t looperFdCount = 0;
        if (mBootstrapLooper.get() &&
            (!mSession || mSession->rtOpaque.mainLooper.get() != mBootstrapLooper.get())) {
            int fd = mBootstrapLooper->getWakeFd();
            if (fd >= 0) {
                pfds.push_back(pollfd{fd, POLLIN, 0});
                ++looperFdCount;
            }
        }
        if (mSession && mSession->rtOpaque.mainLooper.get()) {
            int fd = mSession->rtOpaque.mainLooper->getWakeFd();
            if (fd >= 0) {
                pfds.push_back(pollfd{fd, POLLIN, 0});
                ++looperFdCount;
            }
        }
        for (const auto &bg : mBackgroundSessions) {
            if (bg && bg->rtOpaque.mainLooper.get()) {
                int fd = bg->rtOpaque.mainLooper->getWakeFd();
                if (fd >= 0) {
                    pfds.push_back(pollfd{fd, POLLIN, 0});
                    ++looperFdCount;
                }
            }
        }

        if (g_quitWakeFd >= 0) pfds.push_back(pollfd{g_quitWakeFd, POLLIN, 0});
        size_t winStartIdx = pfds.size();
        mWindow.appendPollFds(pfds);
        size_t evStartIdx = pfds.size();
        if (mBackend) mBackend->appendPollFds(pfds);
        size_t halStartIdx = pfds.size();
        if (!mIsSubEngine) openfalcon::DeviceHalHub::instance().appendPollFds(pfds);
#if !defined(OF_DISPLAY_SHM_PROXY)
        size_t subEngineIdx = pfds.size();
        int subEngineFd = -1;
        if (mSession && mSession->subEngine) {
            mSession->subEngine->syncRotate180(mWindow.isRotated180());
            if (mSession->subEngine->ipcFd() >= 0) {
                subEngineFd = mSession->subEngine->ipcFd();
                pfds.push_back(pollfd{subEngineFd, POLLIN, 0});
            }
        }
        size_t stockSidecarIdx = pfds.size();
        int stockSidecarFd = -1;
        if (mStockCoord.sidecar()) {
            mStockCoord.sidecar()->syncRotate180(mWindow.isRotated180());
            if (mStockCoord.sidecar()->ipcFd() >= 0) {
                stockSidecarFd = mStockCoord.sidecar()->ipcFd();
                pfds.push_back(pollfd{stockSidecarFd, POLLIN, 0});
            }
        }
#endif

        bool preparedWlRead = false;
        if (wlFd >= 0) {
            if (!mWindow.tryPrepareRead()) {
                if (!mWindow.dispatchPendingOnly()) {
                    fprintf(stderr, "[OpenFalcon] Wayland dispatch error\n");
                    break;
                }
                continue;
            }
            preparedWlRead = true;
        }
        int prc = poll(pfds.data(), pfds.size(), timeoutMs);
        if (prc < 0) {
            if (preparedWlRead) mWindow.finishRead(false);
            continue;
        }
        if (prc == 0) {
            if (preparedWlRead) {
                if (!mWindow.finishRead(false)) {
                    fprintf(stderr, "[OpenFalcon] Wayland dispatch error\n");
                    break;
                }
            }
            int64_t idleNow = monotonicNowMs();
            (void)mWindow.checkTouchTimers(idleNow);
#if !defined(OF_DISPLAY_SHM_PROXY)
            mSubTouchPipe.flushDue(idleNow, [this](openfalcon::TouchPhase ph, float fx, float fy, int64_t ts, uint32_t slot) {
                if (mSession && mSession->subEngine) {
                    mSession->subEngine->sendTouch(ph, fx, fy, ts, slot);
                }
            });
#endif
            fgDom = activeDom();
            const bool idleBusy = fgDom && (fgDom->isDraggingHorizontalScroller() ||
                                            fgDom->isDraggingVerticalScroller() ||
                                            fgDom->isDraggingSeekbar() ||
                                            fgDom->hasActiveAnimation());
            if (!idleBusy && !mWindow.isDirty() && (idleNow - mLastIdleMemTrimMs) >= 15000) {
                mLastIdleMemTrimMs = idleNow;
#if !defined(OF_DISPLAY_SHM_PROXY)
                if (mStockCoord.hasSidecar()) {
                    (void)mStockCoord.evaluateAndMaybeHibernate(
                        mProfile, idleNow, /*heavySubEngineLaunching=*/false, makeStockSidecarDeps());
                }
#endif
                bool reapedSvc = pruneIdleHeadlessServiceSessions(idleNow);
                if (mRt) {
                    JSMemoryUsage imu{};
                    JS_ComputeMemoryUsage(mRt, &imu);
                    if (reapedSvc || imu.malloc_size != mLastIdleGcMallocSize) {
                        JS_RunGC(mRt);
                        JS_ComputeMemoryUsage(mRt, &imu);
                        mLastIdleGcMallocSize = imu.malloc_size;
                        trimProcessHeap();
                    }
                } else if (reapedSvc) {
                    trimProcessHeap();
                }
            }
            continue;
        }

        size_t idx = 0;
        if (wlFd >= 0) {
            if (pfds[idx].revents & (POLLERR | POLLHUP)) {
                if (preparedWlRead) mWindow.finishRead(false);
                fprintf(stderr, "[OpenFalcon] Wayland connection closed\n");
                break;
            }
            if (preparedWlRead) {
                if (!mWindow.finishRead((pfds[idx].revents & POLLIN) != 0)) {
                    fprintf(stderr, "[OpenFalcon] Wayland dispatch error\n");
                    break;
                }
            }
            ++idx;
        }
        idx += looperFdCount; // drained at top of loop via drainAllLoopersAndJobs()
        if (g_quitWakeFd >= 0) {
            ++idx;
        }
        mWindow.processPollEvents(pfds, winStartIdx);
        if (mBackend) mBackend->processPollEvents(pfds, evStartIdx);
        if (!mIsSubEngine) openfalcon::DeviceHalHub::instance().processPollEvents(pfds, halStartIdx);
#if !defined(OF_DISPLAY_SHM_PROXY)
        if (mSession && mSession->subEngine) {
            SubEngineHostController *activeSub = mSession->subEngine.get();
            const bool hasSubEv = (subEngineFd >= 0 && subEngineIdx < pfds.size() &&
                                   (pfds[subEngineIdx].revents & (POLLIN | POLLHUP | POLLERR)) != 0);
            if (hasSubEv || activeSub->hasExited()) {
                bool dirty = false;
                bool navReq = false;
                bool navForce = false;
                std::string toastMsg, navApp, navPage;
                activeSub->pollEvents(dirty, toastMsg, navReq, navApp, navPage, navForce);
                if (dirty) mWindow.markDirty();
                if (!toastMsg.empty()) mWindow.showToast(toastMsg, 2400);

                auto imeOpens = activeSub->takePendingImeOpens();
                for (const auto &ireq : imeOpens) {
                    if (!mSession || mSession->subEngine.get() != activeSub) break;
                    cancelActiveSubEngineTouches(monotonicNowMs());
                    mWindow.openIme(
                        ireq.uuid, ireq.text, ireq.placeholder, ireq.maxLen,
                        [this, activeSub](const std::string &id, const std::string &finalText, bool confirmed) {
                            if (mSession && mSession->subEngine && mSession->subEngine.get() == activeSub) {
                                mSession->subEngine->sendImeResult(id, finalText, confirmed);
                            }
                        },
                        ireq.initialPage);
                }
                if (mSession && mSession->subEngine.get() == activeSub) {
                    auto imeCloses = activeSub->takePendingImeCloses();
                    for (const auto &creq : imeCloses) {
                        mWindow.closeIme(creq.uuid, creq.invokeCancel);
                    }
                    if (!imeOpens.empty() || !imeCloses.empty()) {
                        syncImeCaptureState();
                    }
                }

                if (mSession && mSession->subEngine.get() == activeSub) {
                    auto rpcs = activeSub->takePendingRpcs();
                    for (const auto &rpc : rpcs) {
                        if (!mSession || mSession->subEngine.get() != activeSub) break;
                        handleSubEngineRpc(activeSub, rpc);
                    }
                }

                if (mSession && mSession->subEngine.get() == activeSub) {
                    if (navReq) {
                        std::string nextApp = navApp.empty() ? popPreviousAppOrHome() : navApp;
                        std::string nextPage = navPage.empty() ? "index" : navPage;
                        const bool closeSub = navForce || navApp.empty();
                        launchApp(nextApp, nextPage, /*forceCloseCurrent=*/closeSub, /*recordBackStack=*/!closeSub);
                    } else if (activeSub->hasExited()) {
                        const bool isFlutter = (activeSub->kind() == SubEngineKind::FlutterV1);
                        const bool isNativeGame = (activeSub->kind() == SubEngineKind::NativeGameV1);
                        fprintf(stderr, "[OpenFalcon] %s sub-engine for '%s' exited unexpectedly (status=%d)\n",
                                isFlutter ? "flutter-v1" : (isNativeGame ? "native-game-v1" : "32-bit"),
                                mSession->appId.c_str(), activeSub->lastExitStatus());
                        mWindow.showToast(isFlutter ? "Flutter应用已退出"
                                                    : (isNativeGame ? "游戏已退出" : "32位应用已退出"),
                                          2200);
                        launchApp(popPreviousAppOrHome(), "index", /*forceCloseCurrent=*/true, /*recordBackStack=*/false);
                    }
                }
            }
        }
        if (mStockCoord.sidecar()) {
            const bool hasStockEv = (stockSidecarFd >= 0 && stockSidecarIdx < pfds.size() &&
                                     (pfds[stockSidecarIdx].revents & (POLLIN | POLLHUP | POLLERR)) != 0);
            if (hasStockEv || mStockCoord.sidecar()->hasExited()) {
                bool dirty = false, navReq = false, navForce = false;
                std::string toastMsg, navApp, navPage;
                mStockCoord.sidecar()->pollEvents(dirty, toastMsg, navReq, navApp, navPage, navForce);
                auto aidEvs = mStockCoord.sidecar()->takePendingAidEvents();
                if (!aidEvs.empty()) {
                    {
                        std::lock_guard<std::mutex> lk(mControlMutex);
                        for (auto &it : aidEvs) {
                            mPendingAidEvents.push_back(std::move(it));
                        }
                    }
                    wakeMainLooper();
                }
                if (dirty && mSession && mSession->isStockSidecarProxy) {
                    syncStockSidecarCanvas();
                    mWindow.markDirty();
                }
                if (!toastMsg.empty()) {
                    mWindow.showToast(toastMsg, 2400);
                }
                if (navReq) {
                    if (navPage == "__stock_destroyed__") {
                        if (!navApp.empty() && navApp != mProfile.stockHomeAppId) {
                            eraseFromBackStack(navApp);
                            for (size_t i = 0; i < mBackgroundSessions.size(); ++i) {
                                if (mBackgroundSessions[i] &&
                                    mBackgroundSessions[i]->isStockSidecarProxy &&
                                    mBackgroundSessions[i]->appId == navApp) {
                                    auto deadBg = std::move(mBackgroundSessions[i]);
                                    mBackgroundSessions.erase(
                                        mBackgroundSessions.begin() + static_cast<std::ptrdiff_t>(i));
                                    destroySession(std::move(deadBg), /*skipRemoteClose=*/true);
                                    break;
                                }
                            }
                            if (mSession && mSession->isStockSidecarProxy && mSession->appId == navApp) {
                                mSession->stockSidecarDestroyed = true;
                            }
                        }
                    } else {
                        if (mBackend && mBackend->isScreenOff()) {
                            mBackend->setScreenOff(false);
                        }
                        if (navPage == "__stock_resumed__") {
                            const bool isBgStockDaemon = isBackgroundOrOverlayStockApp(navApp);
                            const bool withinBgCloseWindow =
                                !(mSession && mSession->isStockSidecarProxy) &&
                                mStockCoord.lastBgStockCloseMs() > 0 &&
                                (monotonicNowMs() - mStockCoord.lastBgStockCloseMs()) < 1500;
                            if ((isBgStockDaemon || withinBgCloseWindow) &&
                                !(mSession && mSession->isStockSidecarProxy && mCurrentAppId == navApp)) {
                                if (!(mSession && mSession->isStockSidecarProxy) && mStockCoord.sidecar()) {
                                    mStockCoord.sidecar()->sendLifecycleShow(false);
                                    mStockCoord.markHiddenIfNeeded(monotonicNowMs());
                                }
                            } else if (!navApp.empty() && shouldCaptureImeOcr()) {
                                if (mStockCoord.sidecar()) {
                                    mStockCoord.sidecar()->sendLifecycleShow(false);
                                    mStockCoord.markHiddenIfNeeded(monotonicNowMs());
                                    mStockCoord.sidecar()->sendSetImeCapture(true);
                                }
                            } else if (!navApp.empty() &&
                                       !(mSession && mSession->isStockSidecarProxy && mCurrentAppId == navApp)) {
                                bool wantStock = false;
                                openfalcon::MiniAppInfo inf;
                                if (findAppFast(navApp, inf) && !inf.pkgDir.empty()) {
                                    wantStock = shouldRouteAppToStockSidecar(
                                        navApp, inf.pkgDir, openfalcon::parseAppOpenFalconManifest(inf.pkgDir));
                                } else {
                                    wantStock = shouldRouteAppToStockSidecar(
                                        navApp, "", openfalcon::AppOpenFalconManifest{});
                                }
                                if (!mProfile.stockHomeAppId.empty() && navApp == mProfile.stockHomeAppId &&
                                    mSession && mSession->isStockSidecarProxy &&
                                    mCurrentAppId != mProfile.stockHomeAppId &&
                                    !mAppBackStack.empty() && mAppBackStack.back() != mProfile.stockHomeAppId) {
                                    if (mStockCoord.sidecar()) {
                                        mStockCoord.sidecar()->sendLifecycleShow(false);
                                        mStockCoord.markHiddenIfNeeded(monotonicNowMs());
                                    }
                                    std::string prevApp = popPreviousAppOrHome();
                                    fprintf(stderr,
                                            "[OpenFalcon] Stock app '%s' finished to stock home; returning to '%s'\n",
                                            mCurrentAppId.c_str(), prevApp.c_str());
                                    launchApp(prevApp, "index",
                                              /*forceCloseCurrent=*/true,
                                              /*recordBackStack=*/false);
                                } else if (!wantStock) {
                                    if (mStockCoord.sidecar()) {
                                        mStockCoord.sidecar()->sendCloseStockApp(navApp, true);
                                        mStockCoord.sidecar()->sendLifecycleShow(false);
                                        mStockCoord.markHiddenIfNeeded(monotonicNowMs());
                                    }
                                    launchApp(navApp, "index",
                                              /*forceCloseCurrent=*/false,
                                              /*recordBackStack=*/(mCurrentAppId == mHomeAppId));
                                } else {
                                    launchApp(navApp, "__stock_resumed__",
                                              /*forceCloseCurrent=*/false,
                                              /*recordBackStack=*/(mCurrentAppId == mHomeAppId));
                                }
                            }
                        } else {
                            std::string target = navApp.empty() ? popPreviousAppOrHome() : navApp;
                            std::string pg = navPage.empty() ? std::string("index") : navPage;
                            const bool isSysUiTarget =
                                (target == "openfalcon-sysui" ||
                                 (!mProfile.topPanelAppId.empty() && target == mProfile.topPanelAppId));
                            const bool stockInFg = (mSession && mSession->isStockSidecarProxy);
                            if (isSysUiTarget && !stockInFg) {
                                fprintf(stderr,
                                        "[OpenFalcon] Ignored unsolicited stock sidecar panel nav '%s' while '%s' is foreground\n",
                                        target.c_str(), mCurrentAppId.c_str());
                            } else {
                                launchApp(target, pg, /*forceCloseCurrent=*/navForce, /*recordBackStack=*/!navForce);
                            }
                        }
                    }
                } else if (mStockCoord.sidecar()->hasExited()) {
                    fprintf(stderr, "[OpenFalcon] StockFalcon sidecar exited unexpectedly (status=%d)\n",
                            mStockCoord.sidecar()->lastExitStatus());
                    mStockCoord.resetHiddenTimer();
                    detachAllStockSidecarSurfaces(/*markNonHomeDestroyed=*/true);
                    mStockCoord.shutdown();
                    if (mSession && mSession->isStockSidecarProxy) {
                        mWindow.showToast("原厂引擎已重启", 2000);
                        launchApp(popPreviousAppOrHome(), "index",
                                  /*forceCloseCurrent=*/true, /*recordBackStack=*/false);
                    }
                    const bool heavyFg =
                        mSession && mSession->subEngine &&
                        (mSession->subEngine->kind() == SubEngineKind::FlutterV1 ||
                         mSession->subEngine->kind() == SubEngineKind::NativeGameV1);
                    if (!mIsSubEngine && mProfile.quirks.useStockFalconSidecar &&
                        isStockShellModeActive() && !heavyFg) {
                        mStockCoord.schedulePrewarm(monotonicNowMs() + 1500);
                    }
                }
            }
        }
#endif
    }
}

void RuntimeHost::wakeMainLooper() {
    JQuick::sp<JQuick::Looper> looper;
    {
        std::lock_guard<std::mutex> lk(mControlMutex);
        looper = mActiveLooper.get() ? mActiveLooper : mBootstrapLooper;
    }
    if (looper.get()) {
        class MarkDirtyTask : public JQuick::Task {
        public:
            openfalcon::WlCairoWindow *w;
            explicit MarkDirtyTask(openfalcon::WlCairoWindow *win) : w(win) {}
            void run() override { if (w) w->markDirty(); }
        };
        looper->enqueueAt(new MarkDirtyTask(&mWindow), jquick_get_current_time(), 0);
    }
}

void RuntimeHost::drainRuntimeJobs(JSRuntime *rt) {
    if (!rt) return;
    openfalcon::drainPendingMicrotasksAndRejections(rt);
}

void RuntimeHost::drainForegroundJobs() {
    if (mSession && mSession->rt) {
        if (JS_IsJobPending(mSession->rt)) {
            withSessionLooperScope(mSession.get(), [&]() {
                drainRuntimeJobs(mSession->rt);
            });
        }
    } else if (mRt && JS_IsJobPending(mRt)) {
        drainRuntimeJobs(mRt);
    }
}

void RuntimeHost::drainJobs() {
    drainForegroundJobs();
    if (mBackgroundSessions.empty()) return;
    std::vector<JsSession *> bgList;
    for (const auto &bg : mBackgroundSessions) {
        if (bg && bg->rt && JS_IsJobPending(bg->rt)) {
            bgList.push_back(bg.get());
        }
    }
    for (JsSession *bg : bgList) {
        bool stillPresent = false;
        for (const auto &cur : mBackgroundSessions) {
            if (cur.get() == bg) { stillPresent = true; break; }
        }
        if (!stillPresent || !bg->rt || !JS_IsJobPending(bg->rt)) continue;
        withSessionLooperScope(bg, [&]() {
            drainRuntimeJobs(bg->rt);
        });
    }
}

int64_t RuntimeHost::drainAllLoopersAndJobs() {
    drainPendingControlTasks();
    int64_t nextWakeMs = -1;
    auto merge = [&](int64_t w) {
        if (w < 0) return;
        if (nextWakeMs < 0 || w < nextWakeMs) nextWakeMs = w;
    };

    if (mBootstrapLooper.get() &&
        (!mSession || mSession->rtOpaque.mainLooper.get() != mBootstrapLooper.get())) {
        int64_t peek = mBootstrapLooper->peekNextDelayMs();
        if (peek == 0) {
            merge(mBootstrapLooper->drainDueTasks());
        } else {
            merge(peek);
        }
    }

    if (mSession && mSession->rtOpaque.mainLooper.get()) {
        int64_t peek = mSession->rtOpaque.mainLooper->peekNextDelayMs();
        bool hasJob = mSession->rt && JS_IsJobPending(mSession->rt);
        if (peek == 0 || hasJob) {
            withSessionLooperScope(mSession.get(), [&]() {
                merge(mSession->rtOpaque.mainLooper->drainDueTasks());
                drainRuntimeJobs(mSession->rt);
            });
        } else {
            merge(peek);
        }
    }

    // Snapshot raw pointers only for background sessions that actually have due tasks or pending jobs
    std::vector<JsSession *> dueBgList;
    for (const auto &bg : mBackgroundSessions) {
        if (!bg) continue;
        int64_t peek = bg->rtOpaque.mainLooper.get() ? bg->rtOpaque.mainLooper->peekNextDelayMs() : -1;
        bool hasJob = bg->rt && JS_IsJobPending(bg->rt);
        if (peek == 0 || hasJob) {
            dueBgList.push_back(bg.get());
        } else {
            merge(peek);
        }
    }
    for (JsSession *bg : dueBgList) {
        bool stillPresent = false;
        for (const auto &cur : mBackgroundSessions) {
            if (cur.get() == bg) { stillPresent = true; break; }
        }
        if (!stillPresent) continue;
        withSessionLooperScope(bg, [&]() {
            if (bg->rtOpaque.mainLooper.get()) {
                merge(bg->rtOpaque.mainLooper->drainDueTasks());
            }
            drainRuntimeJobs(bg->rt);
        });
    }
    return nextWakeMs;
}

void RuntimeHost::onNativeCustomEnvChanged(const std::string &key) {
    if (!g_activeHost || key.empty()) return;
    g_activeHost->enqueueCustomEnvUpdate(key);
}

void RuntimeHost::enqueueCustomEnvUpdate(const std::string &key) {
    {
        std::lock_guard<std::mutex> lk(mControlMutex);
        if (std::find(mPendingCustomEnvKeys.begin(), mPendingCustomEnvKeys.end(), key) ==
            mPendingCustomEnvKeys.end()) {
            mPendingCustomEnvKeys.push_back(key);
        }
    }
    wakeMainLooper();
}

void RuntimeHost::drainCustomEnvUpdates() {
    std::vector<std::string> keys;
    {
        std::lock_guard<std::mutex> lk(mControlMutex);
        if (mPendingCustomEnvKeys.empty()) return;
        keys.swap(mPendingCustomEnvKeys);
    }

    for (const std::string &key : keys) {
        if (key == "IsRightHandMode" && mProfile.supportsLeftHandMode) {
            bool isRight = true;
            if (JQuick::getCustomEnvBool(key, isRight) == 0) {
                mWindow.setGripHand(isRight ? openfalcon::PenGripHand::Right
                                            : openfalcon::PenGripHand::Left);
                openfalcon::setActiveWindowRotated180(mWindow.isRotated180());
            }
        }
        std::string jsLit;
        if (!JQuick::formatCustomEnvJsValue(key, jsLit)) continue;
        std::string callJs = "if (typeof __of_on_native_custom_env === 'function') "
                             "__of_on_native_custom_env('" + jsonEscapeStr(key) + "'," + jsLit + ");";

        auto pushToSession = [&](JsSession *sess) {
            if (!isLiveSession(sess) || !sess->ctx) return;
            withSessionLooperScope(sess, [&]() {
                JSValue r = JS_Eval(sess->ctx, callJs.c_str(), callJs.size(),
                                    "<custom_env>", JS_EVAL_TYPE_GLOBAL);
                JS_FreeValue(sess->ctx, r);
                if (isLiveSession(sess) && sess->rt) drainRuntimeJobs(sess->rt);
            });
        };
        std::vector<JsSession *> targets;
        if (mSession) targets.push_back(mSession.get());
        for (const auto &bg : mBackgroundSessions) {
            if (bg) targets.push_back(bg.get());
        }
        for (JsSession *sess : targets) {
            pushToSession(sess);
        }
    }
}

void RuntimeHost::postMainCallback(std::function<void()> fn) {
    if (!fn) return;
    {
        std::lock_guard<std::mutex> lk(mControlMutex);
        mPendingMainCallbacks.push_back(std::move(fn));
    }
    wakeMainLooper();
}

void RuntimeHost::drainMainCallbacks() {
    std::vector<std::function<void()>> batch;
    {
        std::lock_guard<std::mutex> lk(mControlMutex);
        if (mPendingMainCallbacks.empty()) return;
        batch.swap(mPendingMainCallbacks);
    }
    for (auto &fn : batch) {
        if (fn) fn();
    }
}

void RuntimeHost::dispatchMediaControlOnMain(const std::string &appId,
                                openfalcon::MediaControlAction action,
                                int64_t seekMs) {
    auto &audio = openfalcon::AudioPlayerEngine::instance();
    const auto beforeAudio = audio.status();
    JsSession *target = appId.empty() ? mSession.get() : findLiveSession(appId);
    if (target) {
#if !defined(OF_DISPLAY_SHM_PROXY)
        if (target->subEngine && target->subEngine->kind() == SubEngineKind::FlutterV1) {
            std::string raw = std::string("{\"action\":\"") + openfalcon::mediaControlActionToString(action) +
                              "\",\"seekMs\":" + std::to_string(seekMs) + "}";
            target->subEngine->sendAidEvent("media_action", raw);
            return;
        }
#endif
        if (target->ctx) {
            withSessionLooperScope(target, [&]() {
                std::string js = std::string("if (typeof __of_dispatch_media_action === 'function') { "
                                             "__of_dispatch_media_action('") +
                                 openfalcon::mediaControlActionToString(action) + "'," +
                                 std::to_string(seekMs) + "); }";
                JSValue r = JS_Eval(target->ctx, js.c_str(), js.size(), "<media_action>", JS_EVAL_TYPE_GLOBAL);
                JS_FreeValue(target->ctx, r);
                if (target->rt) drainRuntimeJobs(target->rt);
            });
        }
    }

    const auto afterAudio = audio.status();
    const bool matchAudio = beforeAudio.active && (appId.empty() || beforeAudio.appId == appId);
    const bool jsHandledAudio =
        (beforeAudio.uuid != afterAudio.uuid) ||
        (beforeAudio.active != afterAudio.active) ||
        (beforeAudio.paused != afterAudio.paused) ||
        (action == openfalcon::MediaControlAction::Seek &&
         std::llabs(beforeAudio.positionMs - afterAudio.positionMs) > 250);

    if (matchAudio && !jsHandledAudio) {
        switch (action) {
            case openfalcon::MediaControlAction::Play:
                audio.resume(afterAudio.uuid);
                return;
            case openfalcon::MediaControlAction::Pause:
                audio.pause(afterAudio.uuid);
                return;
            case openfalcon::MediaControlAction::Toggle:
                if (afterAudio.playing && !afterAudio.paused) audio.pause(afterAudio.uuid);
                else audio.resume(afterAudio.uuid);
                return;
            case openfalcon::MediaControlAction::Stop:
                audio.stop(afterAudio.uuid);
                return;
            case openfalcon::MediaControlAction::Seek:
                audio.seek(seekMs, afterAudio.uuid);
                return;
            default:
                break;
        }
    }

    if (target && target->domBridge && target->domBridge->hasActiveVideoPlayer()) {
        (void)target->domBridge->dispatchVideoMediaControl(action, seekMs);
    }
}

void RuntimeHost::drainAidEvents() {
    std::vector<std::pair<std::string, std::string>> batch;
    {
        std::lock_guard<std::mutex> lk(mControlMutex);
        if (mPendingAidEvents.empty()) return;
        batch.swap(mPendingAidEvents);
    }

#if !defined(OF_DISPLAY_SHM_PROXY)
    auto forwardAidToFlutter = [&](const std::string &ev, const std::string &raw) -> bool {
        if (mSession && mSession->subEngine &&
            mSession->subEngine->kind() == SubEngineKind::FlutterV1) {
            mSession->subEngine->sendAidEvent(ev, raw);
            return true;
        }
        return false;
    };
#else
    auto forwardAidToFlutter = [&](const std::string &, const std::string &) -> bool { return false; };
#endif

    for (const auto &item : batch) {
        const std::string &ev = item.first;
        const std::string &raw = item.second;

        if (ev == "__toast__") {
            mWindow.showToast(raw, 2200);
            continue;
        }

        if (ev == "scan_start") {
            if (mBackend) {
                if (mBackend->isScreenOff()) mBackend->setScreenOff(false);
                mBackend->notifyUserActivity();
            }
            mWindow.setImeScanState(true);
            if (!mWindow.isImeActive()) {
                if (!forwardAidToFlutter(ev, raw) && mCtx && mBackend) {
                    mBackend->dispatchAidEvent(mCtx, ev, raw);
                }
            }
            continue;
        }

        if (ev == "scan_result") {
            mWindow.setImeScanState(false);
            bool ok = jsonExtractFieldBool(raw, "ok", false);
            std::string text = jsonExtractFieldStr(raw, "text");

            if (mWindow.isImeActive()) {
                if (ok && !text.empty()) {
                    mWindow.appendImeText(text);
                } else {
                    mWindow.showToast("未识别到扫描文字", 1400);
                }
            } else if (!forwardAidToFlutter(ev, raw)) {
                int n = (mCtx && mBackend) ? mBackend->dispatchAidEvent(mCtx, ev, raw) : 0;
                if (n == 0 && ok && !text.empty()) {
                    mWindow.showToast("扫描: " + text, 2600);
                }
            }
            continue;
        }

        if (ev == "ocr_result") {
            if (!forwardAidToFlutter(ev, raw) && mCtx && mBackend) {
                mBackend->dispatchAidEvent(mCtx, ev, raw);
            }
            continue;
        }

        if (ev == "asr_start") {
            if (mBackend) {
                if (mBackend->isScreenOff()) mBackend->setScreenOff(false);
                mBackend->notifyUserActivity();
            }
            mWindow.setImeVoiceState(true, false);
            if (!mWindow.isImeActive() && !forwardAidToFlutter(ev, raw)) {
                int n = (mCtx && mBackend) ? mBackend->dispatchAidEvent(mCtx, ev, raw) : 0;
                if (n == 0) {
                    mWindow.showToast("● 正在聆听… 再按功能键结束", 15000);
                }
            }
            continue;
        }

        if (ev == "asr_level") {
            if (mBackend) mBackend->notifyUserActivity();
            if (!mWindow.isImeActive() && !forwardAidToFlutter(ev, raw) && mCtx && mBackend) {
                mBackend->dispatchAidEvent(mCtx, ev, raw);
            }
            continue;
        }

        if (ev == "asr_partial") {
            if (mBackend) mBackend->notifyUserActivity();
            std::string text = jsonExtractFieldStr(raw, "text");
            if (mWindow.isImeActive() && !text.empty()) {
                mWindow.updateImeVoicePartialText(text);
            } else if (!mWindow.isImeActive() && !forwardAidToFlutter(ev, raw) && mCtx && mBackend) {
                mBackend->dispatchAidEvent(mCtx, ev, raw);
            }
            continue;
        }

        if (ev == "asr_stop") {
            mWindow.setImeVoiceState(false, true);
            if (!mWindow.isImeActive() && !forwardAidToFlutter(ev, raw)) {
                int n = (mCtx && mBackend) ? mBackend->dispatchAidEvent(mCtx, ev, raw) : 0;
                if (n == 0) {
                    mWindow.showToast("正在识别语音…", 6000);
                }
            }
            continue;
        }

        if (ev == "asr_cancel") {
            mWindow.setImeVoiceState(false, false);
            if (mWindow.isImeActive()) {
                mWindow.cancelImeVoicePartialText();
            } else if (!forwardAidToFlutter(ev, raw) && mCtx && mBackend) {
                mBackend->dispatchAidEvent(mCtx, ev, raw);
            }
            continue;
        }

        if (ev == "asr_result") {
            mWindow.setImeVoiceState(false, false);
            bool ok = jsonExtractFieldBool(raw, "ok", false);
            std::string text = jsonExtractFieldStr(raw, "text");
            std::string err = jsonExtractFieldStr(raw, "error");

            if (mWindow.isImeActive()) {
                if (ok && !text.empty()) {
                    mWindow.commitImeVoiceFinalText(text);
                } else if (ok && mWindow.hasImeVoicePartialSpan()) {
                    mWindow.commitImeVoiceFinalText("");
                } else {
                    mWindow.cancelImeVoicePartialText();
                    mWindow.showToast(ok ? "未识别到语音" : ("语音错误: " + err), 1600);
                }
            } else if (!forwardAidToFlutter(ev, raw)) {
                int n = (mCtx && mBackend) ? mBackend->dispatchAidEvent(mCtx, ev, raw) : 0;
                if (n == 0) {
                    if (ok && !text.empty()) {
                        mWindow.showToast("语音: " + text, 2800);
                    } else {
                        mWindow.showToast(ok ? "未识别到语音" : ("语音错误: " + err), 1800);
                    }
                }
            }
            continue;
        }

        if (ev == "model_changed") {
            if (mCtx && mBackend) mBackend->dispatchAidEvent(mCtx, ev, raw);
            continue;
        }
    }
}

bool RuntimeHost::enqueueHostJsMessage(void (*cb)(void *, int, char **), void *opaque, int argc, char **argv) {
    if (!cb) return false;
    PendingHostJsMsg msg;
    msg.cb = cb;
    msg.opaque = opaque;
    int safeArgc = (argc > 0 && argc <= 64 && argv != nullptr) ? argc : 0;
    msg.args.reserve(static_cast<size_t>(safeArgc));
    msg.hasArg.reserve(static_cast<size_t>(safeArgc));
    for (int i = 0; i < safeArgc; ++i) {
        if (argv[i]) {
            msg.args.emplace_back(argv[i]);
            msg.hasArg.push_back(1);
        } else {
            msg.args.emplace_back();
            msg.hasArg.push_back(0);
        }
    }
    {
        std::lock_guard<std::mutex> lk(mControlMutex);
        mPendingHostJsMsgs.push_back(std::move(msg));
    }
    wakeMainLooper();
    return true;
}

void RuntimeHost::drainPendingHostJsMsgs() {
    std::vector<PendingHostJsMsg> batch;
    {
        std::lock_guard<std::mutex> lk(mControlMutex);
        if (mPendingHostJsMsgs.empty()) return;
        batch.swap(mPendingHostJsMsgs);
    }
    for (auto &msg : batch) {
        if (!msg.cb) continue;
        std::vector<char *> argvPtrs;
        argvPtrs.reserve(msg.args.size());
        for (size_t i = 0; i < msg.args.size(); ++i) {
            argvPtrs.push_back(msg.hasArg[i] ? const_cast<char *>(msg.args[i].c_str()) : nullptr);
        }
        auto runInvoke = [&]() {
            msg.cb(msg.opaque, static_cast<int>(argvPtrs.size()),
                   argvPtrs.empty() ? nullptr : argvPtrs.data());
        };
        if (mSession) {
            withSessionLooperScope(mSession.get(), runInvoke);
        } else {
            runInvoke();
        }
        drainJobs();
    }
    mWindow.markDirty();
}

bool RuntimeHost::hasPendingServiceWork() {
    std::lock_guard<std::mutex> lk(mControlMutex);
    return !mPendingFinishedServices.empty() || !mPendingServices.empty() ||
           !mPendingProxyConnects.empty() || !mPendingServiceCommands.empty() ||
           !mPendingHostJsMsgs.empty();
}


} // namespace openfalcon::runtime_internal

using openfalcon::runtime_internal::RuntimeHost;
using openfalcon::runtime_internal::g_activeHost;
using namespace openfalcon::runtime_internal;


extern "C" __attribute__((visibility("default"))) int falcon_entry(int argc, char **argv) {
#if defined(__GLIBC__) && !defined(__UCLIBC__)
#ifdef M_MMAP_THRESHOLD
    mallopt(M_MMAP_THRESHOLD, 128 * 1024);
#endif
#ifdef M_TRIM_THRESHOLD
    mallopt(M_TRIM_THRESHOLD, 64 * 1024);
#endif
#if INTPTR_MAX == INT32_MAX
#ifdef M_ARENA_MAX
    if (sysconf(_SC_NPROCESSORS_ONLN) <= 2) {
        mallopt(M_ARENA_MAX, 1);
    }
#endif
    {
        struct rlimit rl{};
        if (getrlimit(RLIMIT_STACK, &rl) == 0) {
            constexpr rlim_t kStackCap = 2 * 1024 * 1024;
            if (rl.rlim_cur == RLIM_INFINITY || rl.rlim_cur > kStackCap) {
                rl.rlim_cur = kStackCap;
                (void)setrlimit(RLIMIT_STACK, &rl);
            }
        }
    }
#endif
#endif
    g_quitSignal = 0;
    {
        const std::string crashPath = openfalcon::resolveOpenFalconRootDir() + "/last_crash.log";
        if (crashPath.size() < sizeof(g_crashLogPath)) {
            std::snprintf(g_crashLogPath, sizeof(g_crashLogPath), "%s", crashPath.c_str());
        }
    }
    setenv("LC_ALL", "zh_CN.utf8", 0);
    setenv("LANG", "zh_CN.utf8", 0);
    if (!getenv("PATH") || !getenv("PATH")[0]) {
        setenv("PATH", "/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin", 1);
    }
    if (const char *curPath = getenv("PATH")) {
        const std::string ofRoot = openfalcon::resolveOpenFalconRootDir();
        const std::string curBinDir = ofRoot + "/current/bin";
        const std::string rootBinDir = ofRoot + "/bin";
        std::string pStr(curPath);
        std::string prefix;
        if (access((curBinDir + "/miniapp_cli").c_str(), X_OK) == 0 &&
            pStr.find(curBinDir) == std::string::npos) {
            prefix += curBinDir + ":";
        }
        if (access((rootBinDir + "/of-agent").c_str(), X_OK) == 0 &&
            pStr.find(rootBinDir) == std::string::npos) {
            prefix += rootBinDir + ":";
        }
        if (!prefix.empty()) {
            pStr = prefix + pStr;
            setenv("PATH", pStr.c_str(), 1);
        }
    }
#if !defined(OF_DISPLAY_SHM_PROXY)
    {
        const std::vector<std::string> extraLibsDirs = resolveExtraLibsDirs();
        for (const auto &d : extraLibsDirs) {
            const std::string gstExtraDir = d + "/gstreamer-1.0";
            if (::access(gstExtraDir.c_str(), F_OK) == 0) {
                appendColonEnvUnique("GST_PLUGIN_PATH_1_0", gstExtraDir);
                appendColonEnvUnique("GST_PLUGIN_PATH", gstExtraDir);
            }
            appendColonEnvUnique("LD_LIBRARY_PATH", d);
        }
        if (::access("/oem/YoudaoDictPen/output/libs", F_OK) == 0) {
            appendColonEnvUnique("LD_LIBRARY_PATH", "/oem/YoudaoDictPen/output/libs");
        }
    }
#endif
    bool earlySubEngine = false;
    for (int i = 1; i < argc; ++i) {
        if (argv[i] && std::strcmp(argv[i], "--subengine") == 0) {
            earlySubEngine = true;
            break;
        }
    }
    const char *ldPreloadEnv = std::getenv("LD_PRELOAD");
    scrubStartupInheritedFds(ldPreloadEnv && ldPreloadEnv[0]);
    if (!earlySubEngine) {
        setSelfOomScoreAdj(-300);
        static std::once_flag sAtForkFlag;
        std::call_once(sAtForkFlag, []() {
            (void)::pthread_atfork(nullptr, nullptr, +[]() {
                setSelfOomScoreAdj(0);
            });
        });
    } else {
        setSelfOomScoreAdj(400);
    }

    g_quitWakeFd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    struct sigaction sa{};
    sa.sa_handler = onSignal;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = 0; // Do not set SA_RESTART so poll() wakes immediately
    sigaction(SIGINT, &sa, nullptr);
    sigaction(SIGTERM, &sa, nullptr);
    signal(SIGPIPE, SIG_IGN);
    struct sigaction crashSa{};
    crashSa.sa_sigaction = onCrashSignal;
    sigemptyset(&crashSa.sa_mask);
    crashSa.sa_flags = SA_SIGINFO | SA_RESETHAND;
    sigaction(SIGSEGV, &crashSa, nullptr);
    sigaction(SIGABRT, &crashSa, nullptr);
    sigaction(SIGBUS, &crashSa, nullptr);

#if defined(__aarch64__) || defined(__arm__)
    bool stripMode = true;
    int stripOverride = -1;
#else
    bool stripMode = false;
    int stripOverride = 0;
#endif
    std::string sockPath = "/var/run/miniapp-dbg.socket";
    std::string profilePath;
    std::string initialApp;
    std::string initialPage = "index";
    bool isSubEngine = false;

    for (int i = 1; i < argc; ++i) {
        if (!argv[i]) continue;
        std::string a = argv[i];
        if (a == "--windowed") {
            stripMode = false;
            stripOverride = 0;
        } else if (a == "--strip" || a == "--x3s-strip") {
            stripMode = true;
            stripOverride = 1;
        } else if (a == "--subengine") {
            isSubEngine = true;
        } else if (a == "--profile" && i + 1 < argc) profilePath = argv[++i];
        else if (a == "--socket" && i + 1 < argc) sockPath = argv[++i];
        else if (a == "--app" && i + 1 < argc) initialApp = argv[++i];
        else if (a == "--page" && i + 1 < argc) initialPage = argv[++i];
    }
    if (isSubEngine) {
        (void)::setpgid(0, 0);
    }
    if (const char *envWin = getenv("OPENFALCON_WINDOWED")) {
        if (strcmp(envWin, "1") == 0) {
            stripMode = false;
            stripOverride = 0;
        } else if (strcmp(envWin, "0") == 0) {
            stripMode = true;
            stripOverride = 1;
        }
    }
    if (const char *envSock = getenv("OPENFALCON_SOCKET")) {
        if (envSock[0]) sockPath = envSock;
    }
    if (const char *envApp = getenv("OPENFALCON_BOOT_APP")) {
        if (envApp[0] && initialApp.empty()) initialApp = envApp;
    }

    RuntimeHost host;
    if (!host.init(stripMode, sockPath, profilePath, stripOverride, initialApp, initialPage, isSubEngine)) {
        return 1;
    }
    host.runLoop();
    host.shutdown();
    if (g_quitWakeFd >= 0) {
        close(g_quitWakeFd);
        g_quitWakeFd = -1;
    }
    fflush(stdout);
    fflush(stderr);
    _exit(0);
}

#if !defined(OF_TARGET_LIBFALCON_SO)
int main(int argc, char **argv) {
    return falcon_entry(argc, argv);
}
#endif
