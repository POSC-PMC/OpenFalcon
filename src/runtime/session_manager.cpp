// SPDX-License-Identifier: MIT
#include "runtime_host.h"

namespace openfalcon::runtime_internal {

void RuntimeHost::requestPkgRegistrySyncFromJs(const std::string & /*appId*/, bool /*hidden*/) {
    mPendingPkgSync.store(true, std::memory_order_release);
    wakeMainLooper();
}

void RuntimeHost::dispatchPackageBridgeEventToSessions(JQuick::ObserverType type, const JQuick::PackageInfo &info) {
    std::vector<JsSession *> targets;
    if (mSession && mSession->ctx) targets.push_back(mSession.get());
    for (const auto &bg : mBackgroundSessions) {
        if (bg && bg->ctx) targets.push_back(bg.get());
    }
    const std::string prevApp = mCurrentAppId;
    for (JsSession *sess : targets) {
        if (!isLiveSession(sess) || !sess->ctx) continue;
        withSessionLooperScope(sess, [&]() {
            if (!sess->appId.empty()) falcon::setJSModuleContext(sess->appId);
            int fired = openfalcon::dispatchStockPackageEventToJs(sess->ctx, type, info);
            if (fired > 0 && isLiveSession(sess)) {
                if (sess->rtOpaque.mainLooper.get()) {
                    (void)sess->rtOpaque.mainLooper->drainDueTasks();
                }
                if (isLiveSession(sess) && sess->rt) {
                    drainRuntimeJobs(sess->rt);
                }
            }
            falcon::setJSModuleContext(prevApp);
        });
    }
    mWindow.markDirty();
}

void RuntimeHost::syncPackagesAndNotifyHome(openfalcon::StockPkgReloadSummary *outSummary) {
    TempJsParser parser;
    if (parser.ctx) {
        mPkgMgr.reload(parser.ctx);
        refreshAppLookupCaches(parser.ctx);
        const auto protectedSet = mPkgMgr.collectProtectedPackageIds(parser.ctx);
        std::vector<std::string> protectedList(protectedSet.begin(), protectedSet.end());
        openfalcon::setGuardrailProtectedPackageIds(protectedList);
    } else {
        mPkgMgr.invalidateCache();
    }
    JsSession *homeSess = findLiveSession(mHomeAppId);
    if (homeSess) {
        withSessionLooperScope(homeSess, [&]() {
            openfalcon::reloadStockPackageBridge(outSummary);
            if (homeSess->rtOpaque.mainLooper.get()) {
                (void)homeSess->rtOpaque.mainLooper->drainDueTasks();
            }
            if (homeSess->rt) {
                drainRuntimeJobs(homeSess->rt);
            }
        });
    } else {
        openfalcon::reloadStockPackageBridge(outSummary);
    }
#if !defined(OF_DISPLAY_SHM_PROXY)
    auto notifySubPkgChanged = [](JsSession *s) {
        if (s && s->subEngine && s->subEngine->kind() == SubEngineKind::FlutterV1) {
            s->subEngine->sendAidEvent("package_changed", "{}");
        }
    };
    notifySubPkgChanged(mSession.get());
    for (const auto &bg : mBackgroundSessions) {
        notifySubPkgChanged(bg.get());
    }
    syncGuardrailPolicyToSidecar();
#endif
    if (!mIsSubEngine) {
        validateAndSyncShellPrefs(/*toastOnFallback=*/true);
    }
    mWindow.markDirty();
}

void RuntimeHost::registerRuntimeGlobalHooks(JSContext *ctx) {
    if (!ctx) return;
    JSValue g = JS_GetGlobalObject(ctx);
    JSValue fn = JS_NewCFunction(
        ctx,
        [](JSContext *c, JSValueConst, int argc, JSValueConst *argv) -> JSValue {
            std::string appId;
            bool hidden = false;
            if (argc >= 1 && JS_IsString(argv[0])) {
                const char *s = JS_ToCString(c, argv[0]);
                if (s) {
                    appId = s;
                    JS_FreeCString(c, s);
                }
            }
            if (argc >= 2) {
                hidden = (JS_ToBool(c, argv[1]) > 0);
            }
            if (g_activeHost) {
                g_activeHost->requestPkgRegistrySyncFromJs(appId, hidden);
            }
            return JS_UNDEFINED;
        },
        "__of_notify_pkg_registry_changed", 2);
    JS_SetPropertyStr(ctx, g, "__of_notify_pkg_registry_changed", fn);
    JS_FreeValue(ctx, g);
}

void RuntimeHost::refreshAppLookupCaches(JSContext *parseCtx) {
    auto apps = mPkgMgr.listInstalledApps(parseCtx, true);
    std::unordered_map<std::string, std::string> dirCache;
    std::unordered_map<std::string, std::string> aliasCache;
    std::unordered_map<std::string, std::pair<std::string, std::string>> metaCache;
    for (const auto &a : apps) {
        if (a.appid.empty()) continue;
        metaCache[a.appid] = {a.appName, a.iconPath};
        if (!a.pkgDir.empty()) {
            dirCache[a.appid] = openfalcon::resolveAppDataDirectory(a.appid, a.pkgDir);
        }
        aliasCache[a.appid] = a.appid;
        if (!a.category.empty() && aliasCache.find(a.category) == aliasCache.end()) {
            aliasCache[a.category] = a.appid;
        }
        for (const auto &alias : a.bootupAliases) {
            if (!alias.empty() && aliasCache.find(alias) == aliasCache.end()) {
                aliasCache[alias] = a.appid;
            }
        }
    }
    if (mSession && !mSession->appId.empty()) {
        if (!mSession->dataDir.empty()) dirCache[mSession->appId] = mSession->dataDir;
        aliasCache[mSession->appId] = mSession->appId;
    }
    for (const auto &bg : mBackgroundSessions) {
        if (bg && !bg->appId.empty()) {
            if (!bg->dataDir.empty()) dirCache[bg->appId] = bg->dataDir;
            aliasCache[bg->appId] = bg->appId;
        }
    }
    std::lock_guard<std::mutex> lk(mControlMutex);
    mAppDataDirCache.swap(dirCache);
    mAppAliasCache.swap(aliasCache);
    mAppMetaCache.swap(metaCache);
}

bool RuntimeHost::findAppFast(const std::string &idOrAlias, openfalcon::MiniAppInfo &outInfo) {
    if (idOrAlias.empty()) return false;
    if (mPkgMgr.findApp(nullptr, idOrAlias, outInfo)) {
        return true;
    }
    TempJsParser parser;
    if (!parser.ctx) return false;
    return mPkgMgr.findApp(parser.ctx, idOrAlias, outInfo);
}

std::string RuntimeHost::resolveAppDataDir(const std::string &appId) {
    if (appId.empty()) return {};
    if (mMainThreadId != 0 && jquick_thread_get_current() != mMainThreadId) {
        {
            std::lock_guard<std::mutex> lk(mControlMutex);
            auto it = mAppDataDirCache.find(appId);
            if (it != mAppDataDirCache.end()) return it->second;
        }
        return openfalcon::resolveAppDataDirectory(appId);
    }
    if (JsSession *live = findLiveSession(appId)) {
        if (!live->dataDir.empty()) return live->dataDir;
        return openfalcon::resolveAppDataDirectory(appId, live->workspaceDir);
    }
    openfalcon::MiniAppInfo info;
    if (findAppFast(appId, info) && !info.pkgDir.empty()) {
        return openfalcon::resolveAppDataDirectory(info.appid, info.pkgDir);
    }
    return openfalcon::resolveAppDataDirectory(appId);
}

std::string RuntimeHost::resolveBuiltinAppDir(const std::string &appId) const {
    if (appId.empty()) return {};
    return findFirstExisting({
        mModDir + "/../apps/" + appId,
        mModDir + "/apps/" + appId,
        "/userdisk/openfalcon/current/apps/" + appId,
        "/userdisk/openfalcon/apps/" + appId,
        "/usr/share/openfalcon/apps/" + appId,
        mExeDir + "/../apps/" + appId,
        mExeDir + "/../../apps/" + appId,
        "./apps/" + appId
    });
}

std::string RuntimeHost::resolveAppAlias(const std::string &idOrAlias) {
    if (idOrAlias.empty()) return idOrAlias;
    if (idOrAlias == "HOME" || idOrAlias == "home") return currentHomeAppId();
    if (idOrAlias == "CUSTOM_HOME") {
        return openfalcon::loadShellPrefs(mProfile).selectedHomeAppId;
    }
    if (idOrAlias == "BUILTIN_SYSUI") {
        return builtinSysUiAppId();
    }
    if (idOrAlias == "SYSTEM_UI" || idOrAlias == "TOP_PANEL" || idOrAlias == "sysui") {
        return !mProfile.topPanelAppId.empty() ? mProfile.topPanelAppId : builtinSysUiAppId();
    }
    if (idOrAlias == "STOCK_HOME") {
        return !mProfile.stockHomeAppId.empty() ? mProfile.stockHomeAppId : std::string("8080222437664451");
    }
    if (idOrAlias == "STOCK_SETTINGS") {
        return resolveStockSettingsAppId();
    }
    if (mMainThreadId != 0 && jquick_thread_get_current() != mMainThreadId) {
        std::lock_guard<std::mutex> lk(mControlMutex);
        if (idOrAlias == mHomeAppId) return idOrAlias;
        auto it = mAppAliasCache.find(idOrAlias);
        if (it != mAppAliasCache.end()) return it->second;
        return idOrAlias;
    }
    if (idOrAlias == mHomeAppId) return idOrAlias;
    if (findLiveSession(idOrAlias) != nullptr) return idOrAlias;
    openfalcon::MiniAppInfo info;
    if (findAppFast(idOrAlias, info) && !info.appid.empty()) {
        return info.appid;
    }
    return idOrAlias;
}

void RuntimeHost::enqueueStartService(const std::string &serviceKey) {
    if (serviceKey.empty()) return;
    {
        std::lock_guard<std::mutex> lk(mControlMutex);
        if (std::find(mPendingServices.begin(), mPendingServices.end(), serviceKey) == mPendingServices.end()) {
            mPendingServices.push_back(serviceKey);
        }
    }
    wakeMainLooper();
}

std::string RuntimeHost::normalizeServiceUrl(const std::string &rawUrl) {
    if (rawUrl.empty()) return {};
    std::string s = rawUrl;
    if (s.rfind("falcon://", 0) == 0) s = s.substr(9);
    while (!s.empty() && s[0] == '/') s.erase(0, 1);
    size_t sl = s.find('/');
    if (sl == std::string::npos) return {};
    std::string appPart = s.substr(0, sl);
    std::string svcPart = s.substr(sl + 1);
    size_t q = svcPart.find('?');
    if (q != std::string::npos) svcPart = svcPart.substr(0, q);
    while (!svcPart.empty() && svcPart[0] == '/') svcPart.erase(0, 1);
    if (appPart.empty() || svcPart.empty()) return {};
    std::string resolvedApp = resolveAppAlias(appPart);
    if (resolvedApp.empty()) return {};
    return "falcon://" + resolvedApp + "/" + svcPart;
}

bool RuntimeHost::parseServiceKey(const std::string &serviceKey, std::string &outAppId, std::string &outSvcName) {
    if (serviceKey.rfind("falcon://", 0) != 0) return false;
    std::string rest = serviceKey.substr(9);
    size_t sl = rest.find('/');
    if (sl == std::string::npos) return false;
    outAppId = rest.substr(0, sl);
    outSvcName = rest.substr(sl + 1);
    return !outAppId.empty() && !outSvcName.empty();
}

void RuntimeHost::requestHardwareBackFromPlugin() {
    {
        std::lock_guard<std::mutex> lk(mControlMutex);
        mPendingBackKey = true;
    }
    wakeMainLooper();
}

void RuntimeHost::requestLaunchFromPlugin(const std::string &appid, const std::string &page) {
    {
        std::lock_guard<std::mutex> lk(mControlMutex);
        mPendingLaunchApp = appid;
        mPendingLaunchPage = page.empty() ? "index" : page;
        mWakeScreenOnLaunch = true;
        mPendingForceCloseCurrent = false;
    }
    wakeMainLooper();
}

void RuntimeHost::requestCloseFromPlugin(const std::string &appid, bool force) {
    {
        std::lock_guard<std::mutex> lk(mControlMutex);
        mPendingCloseApps.emplace_back(appid, force);
    }
    wakeMainLooper();
}

void RuntimeHost::eraseFromBackStack(const std::string &appId) {
    if (appId.empty()) return;
    mAppBackStack.erase(std::remove(mAppBackStack.begin(), mAppBackStack.end(), appId),
                        mAppBackStack.end());
}

std::string RuntimeHost::popPreviousAppOrHome() {
    while (!mAppBackStack.empty()) {
        std::string prev = std::move(mAppBackStack.back());
        mAppBackStack.pop_back();
        if (!prev.empty() && prev != mCurrentAppId &&
            (prev == mHomeAppId || hasLiveSession(prev))) {
            return prev;
        }
    }
    return mHomeAppId;
}

void RuntimeHost::showMissingAppToastThrottled(const std::string &appId) {
    const int64_t nowMs = monotonicNowMs();
    if (appId == mLastMissingToastAppId &&
        mLastMissingToastMs > 0 &&
        (nowMs - mLastMissingToastMs) < 10000) {
        return;
    }
    mLastMissingToastAppId = appId;
    mLastMissingToastMs = nowMs;
    mWindow.showToast("未找到应用: " + appId);
}

bool RuntimeHost::isStockVideoPlayerAppId(const std::string &id) const {
    if (id.empty()) return false;
    if (id == "8001661999525016") return true;
    openfalcon::MiniAppInfo info;
    return const_cast<openfalcon::PackageManager &>(mPkgMgr).findApp(nullptr, id, info) &&
           info.category == "VIDEOPLAYER";
}

bool RuntimeHost::isBackgroundOrOverlayStockApp(const std::string &id) {
    if (id.empty()) return false;
    if (id == "8001671616562847" ||
        id == "8080282263329158" ||
        id == "8080282888534774" ||
        id == "8001666679481944" ||
        id == "8080272540443923") {
        return true;
    }
    openfalcon::MiniAppInfo info;
    return findAppFast(id, info) && openfalcon::isBackgroundOrOverlayStockCategory(info.category);
}

bool RuntimeHost::canResolveLaunchTarget(const std::string &rawAppId, const std::string &entryPage) {
    std::string appId = resolveAppAlias(rawAppId);
    if (appId.empty()) return false;
    if (mIsSubEngine && (appId == mCurrentAppId || rawAppId == "__host_home__")) {
        return true;
    }
    if (appId == "openpen-home") {
        size_t qPos = entryPage.find('?');
        std::string basePage = (qPos == std::string::npos) ? entryPage : entryPage.substr(0, qPos);
        while (!basePage.empty() && basePage[0] == '/') basePage.erase(0, 1);
        if (basePage == "settings" || basePage == "tasks") {
            std::string targetSysUi, targetPage;
            if (resolveSysUiTarget(basePage, false, targetSysUi, targetPage)) {
                appId = targetSysUi;
            }
        }
    }
    if (appId == mCurrentAppId || hasLiveSession(appId)) {
        return true;
    }
    if (appId == "openpen-home" || appId == "openfalcon-sysui" || appId == "openfalcon-video") {
        if (!resolveBuiltinAppDir(appId).empty()) return true;
    }
    if (openfalcon::hasStockPackageBridgeChangedOnDisk()) {
        mPkgMgr.invalidateCache();
        openfalcon::reloadStockPackageBridge();
    }
    openfalcon::MiniAppInfo info;
    if (findAppFast(appId, info) && !info.pkgDir.empty()) {
        return true;
    }
    if (isStockVideoPlayerAppId(appId) && !resolveBuiltinAppDir("openfalcon-video").empty()) {
        return true;
    }
    return false;
}

bool RuntimeHost::fallbackToBuiltinOpenpenHome(const std::string &failedAppId, bool forceCloseCurrent) {
    if (mIsSubEngine || failedAppId == "openpen-home" || mHomeAppDir.empty()) {
        return false;
    }
    fprintf(stderr, "[OpenFalcon] Home app '%s' failed or missing; falling back to built-in openpen-home\n",
            failedAppId.c_str());
    auto prefs = openfalcon::loadShellPrefs(mProfile);
    if (prefs.selectedHomeAppId == failedAppId) {
        prefs.selectedHomeAppId = "openpen-home";
    }
    prefs.shellMode = "openfalcon";
    openfalcon::saveShellPrefs(prefs, mProfile);
    openfalcon::applyShellPrefsToProfile(mProfile, prefs);
    openfalcon::setActiveDeviceProfile(mProfile);
    {
        std::lock_guard<std::mutex> lk(mControlMutex);
        mHomeAppId = "openpen-home";
    }
    return launchApp(mHomeAppId, "index", forceCloseCurrent, /*recordBackStack=*/false);
}

bool RuntimeHost::launchApp(const std::string &rawAppId, const std::string &entryPage,
               bool forceCloseCurrent, bool recordBackStack) {
    const int64_t launchT0Ms = monotonicNowMs();
    std::string appId = resolveAppAlias(rawAppId);
    if (!canResolveLaunchTarget(appId, entryPage)) {
        fprintf(stderr, "[OpenFalcon] App not found: %s\n", appId.c_str());
        showMissingAppToastThrottled(appId);
        return false;
    }
    std::string effectiveEntryPage = entryPage;
    size_t qPos = effectiveEntryPage.find('?');
    std::string basePage = (qPos == std::string::npos) ? effectiveEntryPage : effectiveEntryPage.substr(0, qPos);
    while (!basePage.empty() && basePage[0] == '/') basePage.erase(0, 1);
    if (basePage.empty()) basePage = "index";
    if (appId == "openpen-home" && (basePage == "settings" || basePage == "tasks")) {
        std::string targetSysUi, targetPage;
        if (resolveSysUiTarget(basePage, false, targetSysUi, targetPage)) {
            appId = targetSysUi;
            if (qPos != std::string::npos) {
                effectiveEntryPage = targetPage + effectiveEntryPage.substr(qPos);
            } else {
                effectiveEntryPage = targetPage;
            }
            basePage = targetPage;
        }
    }
    if (appId != mCurrentAppId && !mCurrentAppId.empty()) {
        const std::string leavingApp = mCurrentAppId;
        cancelActiveSubEngineTouches(launchT0Ms);
        if (mWindow.isIntentChooserActive()) {
            mWindow.closeIntentChooser(/*invokeCancel=*/true);
        }
        cancelPendingIntentResultsForExitedApp(leavingApp);
    }
    if (mPanelSlide.active && appId != mCurrentAppId) {
        cancelPanelSlide(/*hideBackgroundPanelIfNotified=*/appId != mProfile.topPanelAppId);
    }
    if (appId == mHomeAppId) {
        mAppBackStack.clear();
    } else if (recordBackStack && !mCurrentAppId.empty() &&
               mCurrentAppId != appId &&
               (mProfile.topPanelAppId.empty() || mCurrentAppId != mProfile.topPanelAppId)) {
        eraseFromBackStack(appId);
        if (mAppBackStack.empty() || mAppBackStack.back() != mCurrentAppId) {
            mAppBackStack.push_back(mCurrentAppId);
        }
    }
    std::string bp = jsonEscapeStr(basePage);
    std::string ep = jsonEscapeStr(entryPage.empty() ? "index" : entryPage);

#if !defined(OF_DISPLAY_SHM_PROXY)
    if (mSession && mSession->subEngine && appId == mCurrentAppId) {
        if (!entryPage.empty()) {
            std::string reqBody = "{\"appID\":\"" + jsonEscapeStr(appId) +
                                  "\",\"page\":\"" + jsonEscapeStr(entryPage) + "\"}";
            std::string dummy;
            (void)forwardHttpUnixCommand(mSession->subEngine->sockPath(), "POST", "/start", reqBody, dummy);
        }
        mWindow.markDirty();
        return true;
    }
    if (mSession && mSession->isStockSidecarProxy && appId == mCurrentAppId) {
        if (mStockCoord.sidecar()) {
            mStockCoord.sidecar()->sendLifecycleShow(true);
            mStockCoord.resetHiddenTimer();
            if (entryPage != "__stock_resumed__" && !entryPage.empty()) {
                mStockCoord.sidecar()->sendLaunchStockApp(
                    appId, entryPage, (!mProfile.stockHomeAppId.empty() && appId == mProfile.stockHomeAppId),
                    buildStockAppPolicyBits(appId));
            }
        }
        mWindow.markDirty();
        return true;
    }
#endif

    if (mCtx && appId == mCurrentAppId) {
        if (!entryPage.empty()) {
            std::string navCall =
                "(function(){ var ps = $falcon.getCurrentPages();"
                " var topP = ps.length ? ps[ps.length-1] : null;"
                " var top = topP ? topP.pageName : '';"
                " if (top === '" + bp + "') {"
                "   if ('" + ep + "'.indexOf('?') >= 0 && topP) {"
                "     var _dec = function(s){ try { return decodeURIComponent(s); } catch(_){ try { return decodeURIComponent(String(s).replace(/%(?![0-9A-Fa-f]{2})[0-9A-Fa-f]?/g, '%25')); } catch(__){ return s; } } };"
                "     var q = {}; '" + ep + "'.split('?')[1].split('&').forEach(function(kv){"
                "       if (!kv) return; var eq = kv.indexOf('=');"
                "       if (eq >= 0) q[_dec(kv.slice(0,eq))] = _dec(kv.slice(eq+1));"
                "       else q[_dec(kv)] = '';"
                "     });"
                "     topP.options = q; topP.loadOptions = q; topP.$options = q;"
                "     try { if (typeof topP.onNewOptions === 'function') topP.onNewOptions(q); } catch(_){}"
                "     try { if (topP.$vm && typeof topP.$vm.onNewOptions === 'function') topP.$vm.onNewOptions(q); } catch(_){}"
                "   }"
                "   return;"
                " }"
                " if ('" + bp + "' === 'index') {"
                "   while ($falcon.getCurrentPages().length > 1) $falcon.finish();"
                "   var rem = $falcon.getCurrentPages();"
                "   if (!rem.length || rem[rem.length-1].pageName !== 'index' || rem[rem.length-1]._aborted) $falcon.redirectTo('" + ep + "');"
                " } else if (" + std::string((appId == "openfalcon-sysui" || (!mProfile.topPanelAppId.empty() && appId == mProfile.topPanelAppId)) ? "true" : "false") + ") {"
                "   $falcon.redirectTo('" + ep + "');"
                " } else {"
                "   $falcon.navTo('" + ep + "');"
                " }"
                "})();";
            JSValue nr = JS_Eval(mCtx, navCall.c_str(), navCall.size(), "<nav>", JS_EVAL_TYPE_GLOBAL);
            JS_FreeValue(mCtx, nr);
        }
        drainJobs();
        mWindow.markDirty();
        return true;
    }

    // Check if target app is already resident in mBackgroundSessions
    for (size_t i = 0; i < mBackgroundSessions.size(); ++i) {
        if (mBackgroundSessions[i] && mBackgroundSessions[i]->appId == appId) {
#if !defined(OF_DISPLAY_SHM_PROXY)
            if (mBackgroundSessions[i]->subEngine && !mBackgroundSessions[i]->subEngine->checkAlive()) {
                auto deadSess = std::move(mBackgroundSessions[i]);
                mBackgroundSessions.erase(mBackgroundSessions.begin() + static_cast<std::ptrdiff_t>(i));
                destroySession(std::move(deadSess));
                break;
            }
#endif
            std::unique_ptr<JsSession> target = std::move(mBackgroundSessions[i]);
            mBackgroundSessions.erase(mBackgroundSessions.begin() + static_cast<std::ptrdiff_t>(i));

            if (mWindow.isImeActive()) mWindow.closeIme("", false);
    if (!mProfile.topPanelAppId.empty() && appId == mProfile.topPanelAppId) {
        mWindow.dismissHeadsUpBanner();
    }
            presentPendingPressBeforeTransition();
            if (mSession) {
                if (forceCloseCurrent && !isProtectedResidentApp(mSession->appId)) {
                    if (mSession->hasActiveServices) {
                        closeUiPagesKeepServices(mSession.get());
                        mSession->lastActiveMs = monotonicNowMs();
                        mBackgroundSessions.push_back(std::move(mSession));
                        mRt = nullptr;
                        mCtx = nullptr;
                        pruneBackgroundSessions();
                    } else {
                        destroySession(std::move(mSession));
                    }
                } else {
                    suspendCurrentSession();
                }
            }

            mSession = std::move(target);
            setCrashBreadcrumb(mSession->appId.c_str(), "resume", entryPage.c_str());
            mSession->lastActiveMs = monotonicNowMs();
#if !defined(OF_DISPLAY_SHM_PROXY)
            if (mSession->isStockSidecarProxy) {
                const bool sidecarColdSpawned = !(mStockCoord.sidecar() && mStockCoord.sidecar()->checkAlive());
                if (!ensureStockSidecarAlive(/*waitFirstFrame=*/true)) {
                    destroySession(std::move(mSession));
                    mRt = nullptr;
                    mCtx = nullptr;
                    mCurrentAppId.clear();
                    mWindow.showToast("原厂引擎未就绪", 2200);
                    if (appId != mHomeAppId) {
                        launchApp(popPreviousAppOrHome(), "index", false, false);
                    }
                    return false;
                }
                mRt = nullptr;
                mCtx = nullptr;
                mCurrentAppId = mSession->appId;
                mCurrentWorkspace = mSession->workspaceDir;
                {
                    JQuick::sp<JQuick::Looper> oldActiveLooper;
                    {
                        std::lock_guard<std::mutex> lk(mControlMutex);
                        mCurrentAppIdCopy = mCurrentAppId;
                        mActiveSubEnginePid = mStockCoord.sidecar()->pid();
                        mActiveSubEngineSockPath.clear();
                        oldActiveLooper = std::move(mActiveLooper);
                        mActiveLooper = mBootstrapLooper;
                    }
                }
                JQuick::setTopApp(mCurrentAppId);
                JQuick::Looper::setMainLooper(mBootstrapLooper);
                openfalcon::vhalSetCurrentAppId(mCurrentAppId);
                openfalcon::vhalSetForegroundAppId(mCurrentAppId);
                if (mBackend) mBackend->onActiveDomChanged(mSession->domBridge.get());
                updateKeepScreenOnState();
                mSession->domBridge->setForeground(true);
            mSession->backgroundSinceMs = 0;
                syncStockSidecarCanvas();
                mStockCoord.sidecar()->sendLifecycleShow(true);
                mStockCoord.resetHiddenTimer();
                if (sidecarColdSpawned || entryPage != "__stock_resumed__") {
                    const std::string targetPage =
                        (entryPage == "__stock_resumed__" || entryPage.empty()) ? std::string("index") : entryPage;
                    mStockCoord.sidecar()->sendLaunchStockApp(
                        mCurrentAppId, targetPage,
                        (!mProfile.stockHomeAppId.empty() && mCurrentAppId == mProfile.stockHomeAppId),
                        buildStockAppPolicyBits(mCurrentAppId));
                }
                updateLastLaunchSnapshot();
                mWindow.markDirty();
                return true;
            }
            if (mSession->subEngine) {
                if (mSession->subEngine->kind() == SubEngineKind::FlutterV1 ||
                    mSession->subEngine->kind() == SubEngineKind::NativeGameV1) {
                    (void)mStockCoord.evaluateAndMaybeHibernate(
                        mProfile, monotonicNowMs(), /*heavySubEngineLaunching=*/true, makeStockSidecarDeps());
                    mWindow.trimImageCache();
                }
                mRt = nullptr;
                mCtx = nullptr;
                mCurrentAppId = mSession->appId;
                mCurrentWorkspace = mSession->workspaceDir;
                {
                    JQuick::sp<JQuick::Looper> oldActiveLooper;
                    {
                        std::lock_guard<std::mutex> lk(mControlMutex);
                        mCurrentAppIdCopy = mCurrentAppId;
                        mActiveSubEnginePid = mSession->subEngine->pid();
                        mActiveSubEngineSockPath = mSession->subEngine->sockPath();
                        oldActiveLooper = std::move(mActiveLooper);
                        mActiveLooper = mBootstrapLooper;
                    }
                }
                JQuick::setTopApp(mCurrentAppId);
                JQuick::Looper::setMainLooper(mBootstrapLooper);
                openfalcon::vhalSetCurrentAppId(mCurrentAppId);
                openfalcon::vhalSetForegroundAppId(mCurrentAppId);
                if (mBackend) mBackend->onActiveDomChanged(mSession->domBridge.get());
                updateKeepScreenOnState();
                mSession->domBridge->setForeground(true);
            mSession->backgroundSinceMs = 0;
                mSession->subEngine->sendRotate180(mWindow.isRotated180());
                {
                    bool dDirty = false, dNavReq = false, dNavForce = false;
                    std::string dToast, dNavApp, dNavPage;
                    mSession->subEngine->pollEvents(dDirty, dToast, dNavReq, dNavApp, dNavPage, dNavForce);
                }
                mSession->subEngine->sendLifecycleShow(true);
                if (!entryPage.empty() && basePage != "index") {
                    std::string reqBody = "{\"appID\":\"" + jsonEscapeStr(appId) +
                                          "\",\"page\":\"" + jsonEscapeStr(entryPage) + "\"}";
                    std::string dummy;
                    (void)forwardHttpUnixCommand(mSession->subEngine->sockPath(), "POST", "/start", reqBody, dummy);
                }
                updateLastLaunchSnapshot();
                mWindow.markDirty();
                return true;
            }
#endif
            mRt = mSession->rt;
            mCtx = mSession->ctx;
            mCurrentAppId = mSession->appId;
            mCurrentWorkspace = mSession->workspaceDir;

            {
                JQuick::sp<JQuick::Looper> oldActiveLooper;
                {
                    std::lock_guard<std::mutex> lk(mControlMutex);
                    mCurrentAppIdCopy = mCurrentAppId;
                    mActiveSubEnginePid = 0;
                    mActiveSubEngineSockPath.clear();
                    oldActiveLooper = std::move(mActiveLooper);
                    mActiveLooper = mSession->rtOpaque.mainLooper;
                }
            }
            JQuick::setTopApp(mCurrentAppId);
            JQuick::Looper::setMainLooper(mSession->rtOpaque.mainLooper);
            openfalcon::vhalSetCurrentAppId(mCurrentAppId);
            openfalcon::setActiveGuardrailAppContext(
                mCurrentAppId,
                openfalcon::resolveEffectiveGuardrailMode(mCurrentAppId),
                openfalcon::getRuntimeGuardrailPolicy().categoryFlags);
            if (mBackend) mBackend->onActiveDomChanged(mSession->domBridge.get());
            updateKeepScreenOnState();
            mSession->domBridge->setForeground(true);
            mSession->backgroundSinceMs = 0;
            if (mCtx) {
                openfalcon::flushDeferredServiceMessagesForContext(mCtx);
            }
            if (mSession->hasNativeJsapi) {
                mLastNativePluginAppId = mCurrentAppId;
            }

            if (mCtx) {
                const bool isSysUiApp =
                    (appId == "openfalcon-sysui" ||
                     (!mProfile.topPanelAppId.empty() && appId == mProfile.topPanelAppId));
                std::string navCall;
                if ((appId == mHomeAppId || isSysUiApp) && basePage == "index") {
                    navCall =
                        "(function(){ while ($falcon.getCurrentPages().length > 1) $falcon.finish();"
                        " var rem = $falcon.getCurrentPages();"
                        " if (!rem.length || rem[rem.length-1].pageName !== 'index' || rem[rem.length-1]._aborted) $falcon.redirectTo('" + ep + "');"
                        "})();";
                } else if (basePage != "index") {
                    const char *openFn = isSysUiApp ? "$falcon.redirectTo" : "$falcon.navTo";
                    navCall =
                        "(function(){ var ps = $falcon.getCurrentPages();"
                        " if (!ps.length) { $falcon.redirectTo('" + ep + "'); return; }"
                        " var topP = ps[ps.length-1];"
                        " var top = topP ? topP.pageName : '';"
                        " if (top !== '" + bp + "' || topP._aborted) { " + std::string(openFn) + "('" + ep + "'); }"
                        " else if ('" + ep + "'.indexOf('?') >= 0 && topP) {"
                        "   var _dec = function(s){ try { return decodeURIComponent(s); } catch(_){ try { return decodeURIComponent(String(s).replace(/%(?![0-9A-Fa-f]{2})[0-9A-Fa-f]?/g, '%25')); } catch(__){ return s; } } };"
                        "   var q = {}; '" + ep + "'.split('?')[1].split('&').forEach(function(kv){"
                        "     if (!kv) return; var eq = kv.indexOf('=');"
                        "     if (eq >= 0) q[_dec(kv.slice(0,eq))] = _dec(kv.slice(eq+1));"
                        "     else q[_dec(kv)] = '';"
                        "   });"
                        "   topP.options = q; topP.loadOptions = q; topP.$options = q;"
                        "   try { if (typeof topP.onNewOptions === 'function') topP.onNewOptions(q); } catch(_){}"
                        "   try { if (topP.$vm && typeof topP.$vm.onNewOptions === 'function') topP.$vm.onNewOptions(q); } catch(_){}"
                        " }"
                        "})();";
                } else {
                    navCall =
                        "(function(){ var ps = $falcon.getCurrentPages();"
                        " if (!ps.length) { $falcon.redirectTo('" + ep + "'); return; }"
                        " var topP = ps[ps.length-1];"
                        " if (topP && topP.pageName === '" + bp + "' && '" + ep + "'.indexOf('?') >= 0) {"
                        "   var _dec = function(s){ try { return decodeURIComponent(s); } catch(_){ try { return decodeURIComponent(String(s).replace(/%(?![0-9A-Fa-f]{2})[0-9A-Fa-f]?/g, '%25')); } catch(__){ return s; } } };"
                        "   var q = {}; '" + ep + "'.split('?')[1].split('&').forEach(function(kv){"
                        "     if (!kv) return; var eq = kv.indexOf('=');"
                        "     if (eq >= 0) q[_dec(kv.slice(0,eq))] = _dec(kv.slice(eq+1));"
                        "     else q[_dec(kv)] = '';"
                        "   });"
                        "   topP.options = q; topP.loadOptions = q; topP.$options = q;"
                        "   try { if (typeof topP.onNewOptions === 'function') topP.onNewOptions(q); } catch(_){}"
                        "   try { if (topP.$vm && typeof topP.$vm.onNewOptions === 'function') topP.$vm.onNewOptions(q); } catch(_){}"
                        " }"
                        "})();";
                }
                JSValue nr = JS_Eval(mCtx, navCall.c_str(), navCall.size(), "<resume_nav>", JS_EVAL_TYPE_GLOBAL);
                JS_FreeValue(mCtx, nr);
                drainForegroundJobs();
            }

            // Present Frame 0 of already-mounted resident apps (e.g. TOP_PANEL / HOME)
            // immediately before synchronous onShow hardware UBUS queries run.
            if (appId == mHomeAppId &&
                (mPendingPkgSync.exchange(false, std::memory_order_acq_rel) ||
                 openfalcon::hasStockPackageBridgeChangedOnDisk())) {
                syncPackagesAndNotifyHome();
            } else if (mPendingPkgSync.exchange(false, std::memory_order_acq_rel)) {
                syncPackagesAndNotifyHome();
            }
            const bool screenOffNow = mBackend && mBackend->isScreenOff();
            if (!screenOffNow && mSession->domBridge->activeRoot() &&
                mWindow.canPresentFrame(monotonicNowMs())) {
                mSession->domBridge->ensureLayout();
                mWindow.renderAndPresent(mSession->domBridge->activeRoot());
                mSession->domBridge->flushPostRenderEvents();
            }

            JQuick::notifyAppLifecycle(JQuick::LifecycleOnShow, mCurrentAppId);
            mSession->domBridge->dispatchLifecycleAppShow(true);

            drainAllLoopersAndJobs();
            fprintf(stderr, "[OpenFalcon] Resumed resident '%s' in %lld ms (bg_count=%zu)\n",
                    appId.c_str(), static_cast<long long>(monotonicNowMs() - launchT0Ms),
                    mBackgroundSessions.size());
            return true;
        }
    }

    std::string workspaceDir;
    if (openfalcon::hasStockPackageBridgeChangedOnDisk()) {
        mPkgMgr.invalidateCache();
        openfalcon::reloadStockPackageBridge();
    }
    std::string builtinDir;
    if (appId == "openpen-home" || appId == "openfalcon-sysui" || appId == "openfalcon-video") {
        builtinDir = resolveBuiltinAppDir(appId);
    }
    if (!builtinDir.empty()) {
        workspaceDir = builtinDir;
    } else {
        openfalcon::MiniAppInfo info;
        if (!findAppFast(appId, info) || info.pkgDir.empty()) {
            if (isStockVideoPlayerAppId(appId)) {
                std::string fallbackVideoDir = resolveBuiltinAppDir("openfalcon-video");
                if (!fallbackVideoDir.empty()) {
                    fprintf(stderr,
                            "[OpenFalcon] Stock system player '%s' missing on disk; falling back to 'openfalcon-video'\n",
                            appId.c_str());
                    appId = "openfalcon-video";
                    workspaceDir = fallbackVideoDir;
                }
            }
            if (workspaceDir.empty()) {
                fprintf(stderr, "[OpenFalcon] App not found: %s\n", appId.c_str());
                showMissingAppToastThrottled(appId);
                return false;
            }
        } else {
            appId = info.appid;
            workspaceDir = info.pkgDir;
        }
    }

    if (mWindow.isImeActive()) mWindow.closeIme("", false);
    if (!mProfile.topPanelAppId.empty() && appId == mProfile.topPanelAppId) {
        mWindow.dismissHeadsUpBanner();
    }
    presentPendingPressBeforeTransition();
    if (mSession) {
        if (forceCloseCurrent && !isProtectedResidentApp(mSession->appId)) {
            if (mSession->hasActiveServices) {
                closeUiPagesKeepServices(mSession.get());
                mSession->lastActiveMs = monotonicNowMs();
                mBackgroundSessions.push_back(std::move(mSession));
                mRt = nullptr;
                mCtx = nullptr;
                pruneBackgroundSessions();
            } else {
                destroySession(std::move(mSession));
            }
        } else {
            suspendCurrentSession();
        }
    }
    reapRetiredSessions(false);

    std::string appNameForUi = appId;
    openfalcon::AppOpenFalconManifest ofManifest =
        openfalcon::parseAppOpenFalconManifest(workspaceDir, &appNameForUi);

    mCurrentAppId = appId;
    mCurrentWorkspace = workspaceDir;
    setCrashBreadcrumb(appId.c_str(), "launch", entryPage.c_str());
    std::string dataDir = openfalcon::resolveAppDataDirectory(appId, workspaceDir);
    openfalcon::vhalSetCurrentAppId(appId);
    openfalcon::vhalSetForegroundAppId(appId);
    openfalcon::setActiveGuardrailAppContext(
        appId,
        openfalcon::resolveEffectiveGuardrailMode(appId),
        openfalcon::getRuntimeGuardrailPolicy().categoryFlags);

    std::string precomputedGuardTitle;
    std::string precomputedGuardDetail;
#if !defined(OF_DISPLAY_SHM_PROXY)
    (void)detectExclusiveDrmConflict(appId, workspaceDir, appNameForUi, ofManifest,
                                     precomputedGuardTitle, precomputedGuardDetail);
    if (precomputedGuardTitle.empty() && shouldRouteAppToStockSidecar(appId, workspaceDir, ofManifest)) {
        if (ensureStockSidecarAlive(/*waitFirstFrame=*/true)) {
            mRt = nullptr;
            mCtx = nullptr;
            mSession = std::make_unique<JsSession>();
            mSession->appId = appId;
            mSession->workspaceDir = workspaceDir;
            mSession->dataDir = dataDir;
            mSession->ofManifest = ofManifest;
            mSession->lastActiveMs = monotonicNowMs();
            mSession->isStockSidecarProxy = true;
            mSession->domBridge = std::make_unique<openfalcon::DomBridge>(&mWindow);
            mSession->domBridge->setTouchModePref(mTouchModePref);
            mSession->domBridge->attachProxyMetadata(appId, workspaceDir, dataDir, true);
            mSession->stockCanvasNodeId = mSession->domBridge->createNode("canvas");
            if (openfalcon::DomNode *root = mSession->domBridge->getNode(mSession->stockCanvasNodeId)) {
                root->style.width = openfalcon::CssLength{
                    openfalcon::UnitType::Px, static_cast<float>(mWindow.logicalWidth())};
                root->style.height = openfalcon::CssLength{
                    openfalcon::UnitType::Px, static_cast<float>(mWindow.logicalHeight())};
                root->layout.x = 0.0f;
                root->layout.y = 0.0f;
                root->layout.w = static_cast<float>(mWindow.logicalWidth());
                root->layout.h = static_cast<float>(mWindow.logicalHeight());
                if (cairo_surface_t *surf = mStockCoord.sidecar()->currentSlotSurface()) {
                    root->canvasSurface = cairo_surface_reference(surf);
                    ++root->canvasGen;
                }
                mSession->domBridge->setActiveRoot(mSession->stockCanvasNodeId);
            }
            {
                JQuick::sp<JQuick::Looper> oldActiveLooper;
                {
                    std::lock_guard<std::mutex> lk(mControlMutex);
                    mCurrentAppIdCopy = appId;
                    mActiveSubEnginePid = mStockCoord.sidecar()->pid();
                    mActiveSubEngineSockPath.clear();
                    mAppDataDirCache[appId] = dataDir;
                    mAppAliasCache[appId] = appId;
                    oldActiveLooper = std::move(mActiveLooper);
                    mActiveLooper = mBootstrapLooper;
                }
            }
            JQuick::setTopApp(appId);
            JQuick::Looper::setMainLooper(mBootstrapLooper);
            if (mBackend) mBackend->onActiveDomChanged(mSession->domBridge.get());
            updateKeepScreenOnState();
            mStockCoord.sidecar()->sendLifecycleShow(true);
            mStockCoord.resetHiddenTimer();
            if (entryPage != "__stock_resumed__") {
                mStockCoord.sidecar()->sendLaunchStockApp(
                    appId, entryPage,
                    (!mProfile.stockHomeAppId.empty() && appId == mProfile.stockHomeAppId),
                    buildStockAppPolicyBits(appId));
            }
            updateLastLaunchSnapshot();
            const bool screenOffAtLaunch = mBackend && mBackend->isScreenOff();
            if (!screenOffAtLaunch && mSession->domBridge->activeRoot() &&
                mWindow.canPresentFrame(monotonicNowMs())) {
                mSession->domBridge->ensureLayout();
                mWindow.renderAndPresent(mSession->domBridge->activeRoot());
                mWindow.flush();
            } else {
                mWindow.markDirty();
            }
            fprintf(stderr,
                    "[OpenFalcon] Routed '%s' to StockFalcon sidecar (pid=%d) in %lld ms\n",
                    appId.c_str(), static_cast<int>(mStockCoord.sidecar()->pid()),
                    static_cast<long long>(monotonicNowMs() - launchT0Ms));
            syncImeCaptureState();
            return true;
        }
        mWindow.showToast("原厂子引擎启动失败", 2200);
        if (appId != mHomeAppId) {
            launchApp(popPreviousAppOrHome(), "index", false, false);
        } else {
            (void)fallbackToBuiltinOpenpenHome(appId, /*forceCloseCurrent=*/false);
        }
        return false;
    }
    if (effectiveEntryPage == "__stock_resumed__") {
        effectiveEntryPage = "index";
        basePage = "index";
    }
    {
        if (ofManifest.minApiLevel > openfalcon::kOpenFalconApiLevel) {
            precomputedGuardTitle = "请升级 OpenFalcon";
            precomputedGuardDetail = "「" + appNameForUi + "」需要 OpenFalcon API Level " +
                                   std::to_string(ofManifest.minApiLevel) + "（当前为 Level " +
                                   std::to_string(openfalcon::kOpenFalconApiLevel) + "）";
        } else {
            const bool gpuOk = mWindow.isGpuAccelerated();
            for (const std::string &reqCap : ofManifest.requiresCapabilities) {
                if (!openfalcon::hasRuntimeCapability(reqCap, gpuOk, mProfile)) {
                    precomputedGuardTitle = "当前机型不支持此应用";
                    precomputedGuardDetail = "「" + appNameForUi + "」依赖能力 [" + reqCap + "]，无法在 " +
                                           mProfile.shortModel + " 上运行";
                    break;
                }
            }
        }
        SubEngineCandidate subCand;
        if (precomputedGuardTitle.empty()) {
            subCand = detectSubEngineForApp(workspaceDir, ofManifest, appNameForUi, mProfile);
        }
        if (subCand.needed && subCand.binPath.empty() && !subCand.guardTitle.empty()) {
            precomputedGuardTitle = subCand.guardTitle;
            precomputedGuardDetail = subCand.guardDetail;
        } else if (subCand.needed && !subCand.binPath.empty()) {
            if (subCand.kind == SubEngineKind::FlutterV1 ||
                subCand.kind == SubEngineKind::NativeGameV1) {
                evictIdleUnpinnedHeavySubEngines();
                (void)mStockCoord.evaluateAndMaybeHibernate(
                    mProfile, monotonicNowMs(), /*heavySubEngineLaunching=*/true, makeStockSidecarDeps());
                mWindow.trimImageCache();
                runGcAcrossAllSessions();
                trimProcessHeap();
            }
            mRt = nullptr;
            mCtx = nullptr;
            mSession = std::make_unique<JsSession>();
            mSession->appId = appId;
            mSession->workspaceDir = workspaceDir;
            mSession->dataDir = dataDir;
            mSession->ofManifest = ofManifest;
            mSession->lastActiveMs = monotonicNowMs();
            mSession->hasNativeJsapi = (subCand.kind != SubEngineKind::FlutterV1 &&
                                        subCand.kind != SubEngineKind::NativeGameV1);
            mSession->domBridge = std::make_unique<openfalcon::DomBridge>(&mWindow);
            mSession->domBridge->setTouchModePref(mTouchModePref);
            mSession->domBridge->attachProxyMetadata(appId, workspaceDir, dataDir, true);
            mSession->domBridge->setImmersiveMode(ofManifest.immersive);

            auto subCtrl = std::make_unique<SubEngineHostController>();
            std::string startupToast;
            if (subCtrl->start(subCand, appId, workspaceDir, dataDir, effectiveEntryPage, mActiveProfilePath,
                               ofManifest, mProfile,
                               mSession->domBridge.get(),
                               mWindow.logicalWidth(), mWindow.logicalHeight(),
                               mWindow.isRotated180(), startupToast)) {
                mSession->subEngine = std::move(subCtrl);
                {
                    JQuick::sp<JQuick::Looper> oldActiveLooper;
                    {
                        std::lock_guard<std::mutex> lk(mControlMutex);
                        mCurrentAppIdCopy = appId;
                        mActiveSubEnginePid = mSession->subEngine->pid();
                        mActiveSubEngineSockPath = mSession->subEngine->sockPath();
                        mAppDataDirCache[appId] = dataDir;
                        mAppAliasCache[appId] = appId;
                        oldActiveLooper = std::move(mActiveLooper);
                        mActiveLooper = mBootstrapLooper;
                    }
                }
                JQuick::setTopApp(appId);
                JQuick::Looper::setMainLooper(mBootstrapLooper);
                if (mBackend) mBackend->onActiveDomChanged(mSession->domBridge.get());
                updateKeepScreenOnState();
                if (!startupToast.empty()) mWindow.showToast(startupToast, 2600);
                updateLastLaunchSnapshot();
                const bool screenOffAtLaunch = mBackend && mBackend->isScreenOff();
                if (!screenOffAtLaunch && mSession->domBridge->activeRoot() &&
                    mWindow.canPresentFrame(monotonicNowMs())) {
                    mSession->domBridge->ensureLayout();
                    mWindow.renderAndPresent(mSession->domBridge->activeRoot());
                    mWindow.flush();
                } else {
                    mWindow.markDirty();
                }
                fprintf(stderr,
                        "[OpenFalcon] Launched '%s' in %s sub-engine (pid=%d) in %lld ms\n",
                        appId.c_str(), subCand.libcKind.c_str(),
                        static_cast<int>(mSession->subEngine->pid()),
                        static_cast<long long>(monotonicNowMs() - launchT0Ms));
                syncImeCaptureState();
                return true;
            }
            // Sub-engine failed immediately before rendering Frame 0: clean up & restore previous app/home
            mSession->domBridge.reset();
            mSession.reset();
            mCurrentAppId.clear();
            mCurrentWorkspace.clear();
            {
                std::lock_guard<std::mutex> lk(mControlMutex);
                mCurrentAppIdCopy.clear();
                mActiveSubEnginePid = 0;
                mActiveSubEngineSockPath.clear();
            }
            mWindow.showToast(subCand.kind == SubEngineKind::FlutterV1
                                  ? "Flutter子引擎启动失败"
                                  : (subCand.kind == SubEngineKind::NativeGameV1
                                         ? "原生游戏引擎启动失败"
                                         : (subCand.kind == SubEngineKind::Compat64Glibc
                                                ? "64位兼容子引擎启动失败"
                                                : "32位子引擎启动失败")),
                              2400);
            if (appId != mHomeAppId) {
                launchApp(popPreviousAppOrHome(), "index", false, false);
            }
            return false;
        }
    }
#endif

    mSession = std::make_unique<JsSession>();
    mSession->appId = appId;
    mSession->workspaceDir = workspaceDir;
    mSession->dataDir = dataDir;
    mSession->ofManifest = ofManifest;
    mSession->lastActiveMs = monotonicNowMs();
    mSession->domBridge = std::make_unique<openfalcon::DomBridge>(&mWindow);
    mSession->domBridge->setTouchModePref(mTouchModePref);
    if (ofManifest.designWidth > 0.0f) {
        mSession->domBridge->setDesignViewportWidth(ofManifest.designWidth);
    }
    if (ofManifest.present) {
        mSession->domBridge->setDesignViewportHeight(
            ofManifest.designHeight,
            ofManifest.scaleMode == "fixed-height");
        mSession->domBridge->setImmersiveMode(ofManifest.immersive);
    }

    mRt = JS_NewRuntime();
    mSession->rt = mRt;
    JS_SetMaxStackSize(mRt, mProfile.memory.jsStackLimitBytes);
    JS_SetMemoryLimit(mRt, mProfile.memory.jsHeapLimitBytes);

    mSession->rtOpaque.mainLooper = JQuick::sp<JQuick::Looper>(new JQuick::Looper());
    mSession->rtOpaque.mainHandlerSp = JQuick::sp<JQuick::Handler>(new JQuick::Handler(mSession->rtOpaque.mainLooper));
    mSession->rtOpaque.mainHandler = mSession->rtOpaque.mainHandlerSp.get();
    JS_SetRuntimeOpaque(mRt, &mSession->rtOpaque);
    JS_SetModuleLoaderFunc(mRt, moduleNormalize, moduleLoader, this);
    JS_SetCModulePostInitFunc(mRt, openfalcon::onCModuleInitialized, nullptr);

    mCtx = JS_NewContext(mRt);
    mSession->ctx = mCtx;
    mSession->ctxOpaque.appid = appId;
    mSession->ctxOpaque.workspace = workspaceDir;
    mSession->ctxOpaque.dataDir = dataDir;
    JS_SetContextOpaque(mCtx, &mSession->ctxOpaque);

    {
        JQuick::sp<JQuick::Looper> oldActiveLooper;
        {
            std::lock_guard<std::mutex> lk(mControlMutex);
            mCurrentAppIdCopy = appId;
            mActiveSubEnginePid = 0;
            mActiveSubEngineSockPath.clear();
            oldActiveLooper = std::move(mActiveLooper);
            mActiveLooper = mSession->rtOpaque.mainLooper;
            mAppDataDirCache[appId] = dataDir;
            mAppAliasCache[appId] = appId;
        }
    }
    JQuick::setTopApp(appId);
    JQuick::Looper::setMainLooper(mSession->rtOpaque.mainLooper);
    if (mBackend) mBackend->onActiveDomChanged(mSession->domBridge.get());
    updateKeepScreenOnState();

    // Register system JSAPIs + app's native libs/libjsapi_*.so plugins
    JQuick::clearCModuleLoaders();
    falcon::setJSModuleContext(appId);
    openfalcon::registerCoreSystemJsapis(&mWindow, &mPkgMgr, makeSessionHooks());
    mSession->domBridge->setCoreCModuleLoaders(JQuick::snapshotCModuleLoaders());
    if (mBackend) {
        mBackend->registerSessionJsapis(&mWindow, &mPkgMgr, makeSessionHooks());
    }
    if (precomputedGuardTitle.empty()) {
        mSession->hasNativeJsapi = loadAppNativeLibraries(
            workspaceDir + "/libs", &mSession->loadedPlugins, &mSession->failedPlugins,
            &mSession->failedPluginDiags);
    }
    falcon::setJSModuleContext("");
    if (mSession->hasNativeJsapi) {
        mLastNativePluginAppId = appId;
    }
    auto loadersSnap = JQuick::snapshotCModuleLoaders();
    for (const auto &lkv : loadersSnap) {
        mSession->cmoduleNames.push_back(lkv.first);
    }
    mSession->domBridge->setCModuleLoaders(std::move(loadersSnap));

    JQuick::notifyAppLifecycle(JQuick::LifecycleOnCreate, appId);
    JQuick::notifyAppLifecycle(JQuick::LifecycleOnLaunch, appId);
    JQuick::notifyAppLifecycle(JQuick::LifecycleOnShow, appId);

    mSession->domBridge->attachContext(mCtx, mVueRuntimeJs, appId, workspaceDir, dataDir);
    openfalcon::registerServiceRuntimeGlobals(mCtx);
    registerRuntimeGlobalHooks(mCtx);
    configureSessionEntryGlobals(mCtx, ofManifest);
    if (appId == "8001687764241400" || appId == "8001687764241342") {
        static const char kCalcShuntingShim[] = R"JS(
(function(g) {
  var kPrec = { "+": 1, "-": 1, "*": 2, "/": 2, "u-": 3, "^": 4 };
  if (typeof g.prec !== "function") {
Object.defineProperty(g, "prec", {
  value: function(op) { return Object.prototype.hasOwnProperty.call(kPrec, op) ? kPrec[op] : 0; },
  writable: true, enumerable: false, configurable: true
});
  }
  if (typeof g.isRightAssoc !== "function") {
Object.defineProperty(g, "isRightAssoc", {
  value: function(op) { return op === "^" || op === "u-"; },
  writable: true, enumerable: false, configurable: true
});
  }
})(globalThis);
)JS";
        JSValue sr = JS_Eval(mCtx, kCalcShuntingShim, sizeof(kCalcShuntingShim) - 1,
                             "<calc_shunting_shim>", JS_EVAL_TYPE_GLOBAL);
        if (JS_IsException(sr)) {
            JS_FreeValue(mCtx, JS_GetException(mCtx));
        } else {
            mSession->activeShims.push_back("calculator_shunting_yard_shim");
        }
        JS_FreeValue(mCtx, sr);
    }

    // Enforce openfalcon.minApiLevel & openfalcon.requires before executing app bundle
    std::string guardTitle = precomputedGuardTitle;
    std::string guardDetail = precomputedGuardDetail;
    if (!guardTitle.empty()) {
        // Precomputed by sub-engine probe (e.g., missing compat-flutter-v1 or ABI mismatch)
    } else if (ofManifest.minApiLevel > openfalcon::kOpenFalconApiLevel) {
        guardTitle = "请升级 OpenFalcon";
        guardDetail = "「" + appNameForUi + "」需要 OpenFalcon API Level " +
                      std::to_string(ofManifest.minApiLevel) + "（当前为 Level " +
                      std::to_string(openfalcon::kOpenFalconApiLevel) + "）";
    } else {
        const bool gpuOk = mWindow.isGpuAccelerated();
        for (const std::string &reqCap : ofManifest.requiresCapabilities) {
            if (!openfalcon::hasRuntimeCapability(reqCap, gpuOk, mProfile)) {
                guardTitle = "当前机型不支持此应用";
                guardDetail = "「" + appNameForUi + "」依赖能力 [" + reqCap + "]，无法在 " +
                              mProfile.shortModel + " 上运行";
                break;
            }
        }
    }

    if (!guardTitle.empty()) {
        fprintf(stderr, "[OpenFalcon] Blocked '%s': %s — %s\n",
                appId.c_str(), guardTitle.c_str(), guardDetail.c_str());
        if (mSession) {
            mSession->bootFailed = true;
            mSession->guardReason = guardTitle + ": " + guardDetail;
        }
        updateLastLaunchSnapshot();
        std::string guardCall =
            "__of_mount_guard_page(\"" + jsonEscapeStr(guardTitle) + "\", \"" +
            jsonEscapeStr(guardDetail) + "\", \"返回桌面\");";
        JSValue gr = JS_Eval(mCtx, guardCall.c_str(), guardCall.size(), "<guard>", JS_EVAL_TYPE_GLOBAL);
        JS_FreeValue(mCtx, gr);
        drainAllLoopersAndJobs();
        mWindow.markDirty();
        syncImeCaptureState();
        return true;
    }

    // Boot app entry
    setCrashBreadcrumb(appId.c_str(), "boot_js", effectiveEntryPage.c_str());
    bool bootExc = false;
    std::string bootCall =
        "__of_boot_app(\"" + jsonEscapeStr(effectiveEntryPage.empty() ? "index" : effectiveEntryPage) + "\");";
    JSValue r = JS_Eval(mCtx, bootCall.c_str(), bootCall.size(), "<boot>", JS_EVAL_TYPE_GLOBAL);
    if (JS_IsException(r)) {
        bootExc = true;
        JSValue exc = JS_GetException(mCtx);
        const char *es = JS_ToCString(mCtx, exc);
        fprintf(stderr, "[OpenFalcon] Boot exception: %s\n", es ? es : "?");
        if (es) JS_FreeCString(mCtx, es);
        JS_FreeValue(mCtx, exc);
    }
    JS_FreeValue(mCtx, r);
    drainAllLoopersAndJobs();
    std::string lastPageErr;
    if (mSession && mCtx) {
        JSValue g = JS_GetGlobalObject(mCtx);
        JSValue bf = JS_GetPropertyStr(mCtx, g, "__of_boot_failed");
        if (bootExc || JS_ToBool(mCtx, bf) > 0) {
            mSession->bootFailed = true;
        }
        JS_FreeValue(mCtx, bf);
        JSValue pe = JS_GetPropertyStr(mCtx, g, "__of_last_page_error");
        if (JS_IsString(pe)) {
            const char *ps = JS_ToCString(mCtx, pe);
            if (ps) { lastPageErr = ps; JS_FreeCString(mCtx, ps); }
        }
        JS_FreeValue(mCtx, pe);
        JS_FreeValue(mCtx, g);
    }
    if (!mIsSubEngine && mSession && mCtx && appId == mHomeAppId &&
        appId != "openpen-home" && appId != mProfile.stockHomeAppId &&
        (mSession->bootFailed || !mSession->domBridge || !mSession->domBridge->activeRoot()) &&
        !resolveBuiltinAppDir("openpen-home").empty()) {
        fprintf(stderr, "[OpenFalcon] Custom launcher '%s' failed to boot; falling back to openpen-home\n",
                appId.c_str());
        auto prefs = openfalcon::loadShellPrefs(mProfile);
        prefs.selectedHomeAppId = "openpen-home";
        prefs.shellMode = "openfalcon";
        openfalcon::saveShellPrefs(prefs, mProfile);
        openfalcon::applyShellPrefsToProfile(mProfile, prefs);
        openfalcon::setActiveDeviceProfile(mProfile);
        {
            std::lock_guard<std::mutex> lk(mControlMutex);
            mHomeAppId = "openpen-home";
        }
        mWindow.showToast("三方桌面启动异常，已回退默认桌面", 2400);
        return launchApp("openpen-home", "index", /*forceCloseCurrent=*/true, /*recordBackStack=*/false);
    }
    if (!mIsSubEngine && mSession && mCtx && appId == mProfile.topPanelAppId &&
        appId != "openfalcon-sysui" && appId != mProfile.stockTopPanelAppId &&
        (mSession->bootFailed || !mSession->domBridge || !mSession->domBridge->activeRoot()) &&
        !resolveBuiltinAppDir("openfalcon-sysui").empty()) {
        fprintf(stderr, "[OpenFalcon] Custom SysUI '%s' failed to boot; falling back to openfalcon-sysui\n",
                appId.c_str());
        auto prefs = openfalcon::loadShellPrefs(mProfile);
        prefs.selectedSysUiAppId = "openfalcon-sysui";
        openfalcon::saveShellPrefs(prefs, mProfile);
        openfalcon::applyShellPrefsToProfile(mProfile, prefs);
        openfalcon::setActiveDeviceProfile(mProfile);
        mWindow.showToast("三方 SysUI 启动异常，已回退默认控制中心", 2400);
        return launchApp("openfalcon-sysui", effectiveEntryPage, /*forceCloseCurrent=*/true, /*recordBackStack=*/false);
    }
    if (mSession && mCtx && appId != mHomeAppId &&
        (mSession->bootFailed || !mSession->domBridge || !mSession->domBridge->activeRoot())) {
        std::string fbTitle;
        std::string fbDetail;
        if (!mSession->failedPluginDiags.empty()) {
            fbTitle = mSession->failedPluginDiags.front().uiTitle;
            fbDetail = mSession->failedPluginDiags.front().uiDetail;
        } else {
            fbTitle = "应用启动失败";
            fbDetail = "入口页面 (" + basePage + ") 加载失败" +
                       (lastPageErr.empty() ? std::string("") : (": " + lastPageErr));
        }
        mSession->bootFailed = true;
        mSession->guardReason = fbTitle + ": " + fbDetail;
        fprintf(stderr, "[OpenFalcon] Mounting boot-failure guard for '%s': %s — %s\n",
                appId.c_str(), fbTitle.c_str(), fbDetail.c_str());
        std::string guardCall =
            "__of_mount_guard_page(\"" + jsonEscapeStr(fbTitle) + "\", \"" +
            jsonEscapeStr(fbDetail) + "\", \"返回桌面\");";
        JSValue gr = JS_Eval(mCtx, guardCall.c_str(), guardCall.size(), "<guard_boot>", JS_EVAL_TYPE_GLOBAL);
        JS_FreeValue(mCtx, gr);
        drainAllLoopersAndJobs();
    }
    updateLastLaunchSnapshot();
    scheduleDeferredLaunchCleanup();
    const bool screenOffAtLaunch = mBackend && mBackend->isScreenOff();
    if (!screenOffAtLaunch && mSession && mSession->domBridge &&
        mSession->domBridge->activeRoot() && mWindow.canPresentFrame(monotonicNowMs())) {
        mSession->domBridge->ensureLayout();
        mWindow.renderAndPresent(mSession->domBridge->activeRoot());
        mWindow.flush();
        mSession->domBridge->flushPostRenderEvents();
        drainForegroundJobs();
    } else {
        mWindow.markDirty();
    }
    for (int svcRound = 0; svcRound < 4 && hasPendingServiceWork(); ++svcRound) {
        checkPendingServicesAndCommands();
        drainAllLoopersAndJobs();
    }
    syncImeCaptureState();
    fprintf(stderr, "[OpenFalcon] Launched '%s' (page='%s') in %lld ms from %s\n",
            appId.c_str(), entryPage.c_str(),
            static_cast<long long>(monotonicNowMs() - launchT0Ms), workspaceDir.c_str());
    return true;
}

void RuntimeHost::configureSessionEntryGlobals(JSContext *ctx,
                                         const openfalcon::AppOpenFalconManifest &ofManifest) {
    if (!ctx) return;
    std::string entrySpec = "./app.js";
    std::string baseDir = "./";
    if (!ofManifest.entry.empty()) {
        entrySpec = "./" + ofManifest.entry;
        size_t sl = ofManifest.entry.rfind('/');
        if (sl != std::string::npos) {
            baseDir = "./" + ofManifest.entry.substr(0, sl + 1);
        }
    }
    JSValue g = JS_GetGlobalObject(ctx);
    JS_SetPropertyStr(ctx, g, "__of_app_entry", JS_NewString(ctx, entrySpec.c_str()));
    JS_SetPropertyStr(ctx, g, "__of_entry_base_dir", JS_NewString(ctx, baseDir.c_str()));
    JS_FreeValue(ctx, g);
}

bool RuntimeHost::isProcessAlsaPlaybackRunning() {
    const pid_t selfPid = getpid();
    for (const char *p : {"/proc/asound/card0/pcm0p/sub0/status",
                          "/proc/asound/card1/pcm0p/sub0/status"}) {
        std::ifstream ifs(p);
        if (!ifs) continue;
        bool running = false;
        pid_t ownerPid = -1;
        std::string line;
        while (std::getline(ifs, line)) {
            if (line.find("state:") != std::string::npos &&
                line.find("RUNNING") != std::string::npos) {
                running = true;
            } else if (line.find("owner_pid") != std::string::npos) {
                size_t col = line.find(':');
                if (col != std::string::npos) {
                    ownerPid = static_cast<pid_t>(std::atoi(line.c_str() + col + 1));
                }
            }
        }
        if (running && (ownerPid <= 0 || ownerPid == selfPid)) {
            return true;
        }
    }
    return false;
}

bool RuntimeHost::isProtectedResidentApp(const std::string &appId) const {
    if (appId.empty()) return false;
    if (appId == mHomeAppId) return true;
    if (appId == "openpen-home" && !mHomeAppDir.empty()) return true;
    const auto prefs = openfalcon::loadShellPrefs(mProfile);
    if (appId == prefs.selectedHomeAppId || appId == prefs.selectedSysUiAppId) return true;
    return mProfile.isProtectedResidentApp(appId);
}

bool RuntimeHost::isShellOrOverlayApp(const std::string &appId) const {
    if (appId.empty()) return true;
    const auto prefs = openfalcon::loadShellPrefs(mProfile);
    if (appId == mHomeAppId || appId == "openpen-home" || appId == "openfalcon-sysui" ||
        appId == prefs.selectedHomeAppId || appId == prefs.selectedSysUiAppId ||
        (!mProfile.stockHomeAppId.empty() && appId == mProfile.stockHomeAppId) ||
        (!mProfile.stockTopPanelAppId.empty() && appId == mProfile.stockTopPanelAppId) ||
        appId == "8080222437664451" || appId == "8080222501178405" ||
        appId == "8080282888534774" || appId == "8001666679481944") {
        return true;
    }
    if (const JsSession *live = findLiveSession(appId)) {
        if (live->ofManifest.isShellProviderRole()) return true;
    }
    return mProfile.isProtectedResidentApp(appId);
}

void RuntimeHost::closeUiPagesKeepServices(RuntimeHost::JsSession *s) {
    if (!s) return;
    if (mWindow.isImeActive() && s == mSession.get()) {
        mWindow.closeIme("", false);
    }
    if (mBackend) mBackend->onSessionClosing(s->domBridge.get(), s->appId);
    if (s->ctx) {
        withSessionLooperScope(s, [&]() {
            const char *closeJs =
                "if (typeof __of_close_all_pages_keep_services === 'function') "
                "__of_close_all_pages_keep_services();";
            JSValue r = JS_Eval(s->ctx, closeJs, strlen(closeJs), "<close_pages>", JS_EVAL_TYPE_GLOBAL);
            JS_FreeValue(s->ctx, r);
            drainRuntimeJobs(s->rt);
        });
    }
    if (s->domBridge) {
        s->domBridge->setActiveRoot(0);
        s->domBridge->setForeground(false);
        s->domBridge->flushKvStoreNow();
    }
    if (!s->appId.empty()) {
        JQuick::notifyAppLifecycle(JQuick::LifecycleOnHide, s->appId);
    }
    if (s->rt) JS_RunGC(s->rt);
    trimProcessHeap();
}

bool RuntimeHost::hasLiveSession(const std::string &appId) const {
    if (appId.empty()) return false;
    if (mSession && mSession->appId == appId) return true;
    for (const auto &bg : mBackgroundSessions) {
        if (bg && bg->appId == appId) return true;
    }
    return false;
}

bool RuntimeHost::isAppPlayingAudio(const std::string &appId) const {
    if (appId.empty() || appId == mHomeAppId) return false;
    if (openfalcon::MediaSessionManager::instance().isAppPlaying(appId)) {
        return true;
    }
    if (openfalcon::HostAudioMixer::instance().isAppOutputtingAudio(appId)) {
        return true;
    }
    if (mBackend) {
        auto st = mBackend->queryAudioStatus();
        if (st.playing) {
            return st.appId == appId;
        }
    }
    if (appId == mLastNativePluginAppId && hasLiveSession(appId)) {
        return isProcessAlsaPlaybackRunning();
    }
    return false;
}

openfalcon::DomBridge *RuntimeHost::activeDom() const {
    return mSession ? mSession->domBridge.get() : nullptr;
}

int RuntimeHost::maxPinnedKeepAliveApps() const {
    if (mProfile.memory.maxIdleBackgroundApps >= 2) return 4;
    if (mProfile.memory.maxIdleBackgroundApps == 1) return 2;
    return 1;
}

bool RuntimeHost::isUserKeepAlivePinned(const std::string &appId) const {
    if (appId.empty()) return false;
    std::lock_guard<std::mutex> lk(mControlMutex);
    return std::find(mPinnedKeepAliveApps.begin(), mPinnedKeepAliveApps.end(), appId) != mPinnedKeepAliveApps.end();
}

std::vector<std::string> RuntimeHost::listUserKeepAlivePinned() const {
    std::lock_guard<std::mutex> lk(mControlMutex);
    return mPinnedKeepAliveApps;
}

bool RuntimeHost::setUserKeepAlivePinned(const std::string &appId, bool pinned, std::string &outErr) {
    if (appId.empty()) {
        outErr = "empty_appid";
        return false;
    }
    if (pinned && isShellOrOverlayApp(appId)) {
        outErr = "cannot_pin_system_shell";
        return false;
    }
    std::vector<std::string> snapshot;
    {
        std::lock_guard<std::mutex> lk(mControlMutex);
        auto it = std::find(mPinnedKeepAliveApps.begin(), mPinnedKeepAliveApps.end(), appId);
        if (pinned) {
            if (it == mPinnedKeepAliveApps.end()) {
                const int limit = maxPinnedKeepAliveApps();
                if (static_cast<int>(mPinnedKeepAliveApps.size()) >= limit) {
                    outErr = "max_pinned_reached";
                    return false;
                }
                mPinnedKeepAliveApps.push_back(appId);
            }
        } else {
            if (it != mPinnedKeepAliveApps.end()) {
                mPinnedKeepAliveApps.erase(it);
            }
        }
        snapshot = mPinnedKeepAliveApps;
    }
    auto prefs = openfalcon::loadShellPrefs(mProfile);
    prefs.pinnedApps = snapshot;
    (void)openfalcon::saveShellPrefs(prefs, mProfile);
    return true;
}

openfalcon::SystemSessionHooks RuntimeHost::makeSessionHooks() {
    openfalcon::SystemSessionHooks hooks;
    hooks.listRunningApps = [this]() {
        std::vector<openfalcon::RunningAppStatus> out;
        const auto ms = openfalcon::MediaSessionManager::instance().currentSession();
        auto fill = [&](const JsSession *s, bool fg) {
            openfalcon::RunningAppStatus st;
            st.appId = s->appId;
            st.foreground = fg;
            st.playingAudio = isAppPlayingAudio(s->appId);
            st.pausedAudio = !st.playingAudio && ms.active && ms.paused && ms.appId == s->appId;
            st.pinned = isUserKeepAlivePinned(s->appId);
            st.hasActiveServices = s->hasActiveServices;
            st.backgroundSinceMs = fg ? 0 : s->backgroundSinceMs;
            if (s->rt) {
                JSMemoryUsage mu{};
                JS_ComputeMemoryUsage(s->rt, &mu);
                st.jsHeapBytes = mu.memory_used_size;
            }
            return st;
        };
        if (mSession && !mSession->appId.empty() && !isShellOrOverlayApp(mSession->appId)) {
            out.push_back(fill(mSession.get(), true));
        }
        for (auto it = mBackgroundSessions.rbegin(); it != mBackgroundSessions.rend(); ++it) {
            const auto &bg = *it;
            if (!bg || bg->appId.empty() || isShellOrOverlayApp(bg->appId)) continue;
            if (!bg->domBridge || !bg->domBridge->activeRoot()) continue;
            out.push_back(fill(bg.get(), false));
        }
        return out;
    };
    hooks.listPinnedApps = [this]() {
        return listUserKeepAlivePinned();
    };
    hooks.isAppPinned = [this](const std::string &targetAppId) {
        return isUserKeepAlivePinned(targetAppId);
    };
    hooks.setAppPinned = [this](const std::string &targetAppId, bool pinned, std::string &outErr) {
        return setUserKeepAlivePinned(targetAppId, pinned, outErr);
    };
    hooks.getMaxPinnedApps = [this]() {
        return maxPinnedKeepAliveApps();
    };
    hooks.stopApp = [this](const std::string &targetAppId) {
        return stopAppById(targetAppId);
    };
    hooks.stopAudioForApp = [this](const std::string &targetAppId) {
        if (mBackend) mBackend->stopAudioForApp(targetAppId);
        openfalcon::AudioPlayerEngine::instance().stopForApp(targetAppId);
        openfalcon::closeWebSocketsForApp(targetAppId);
        openfalcon::MediaSessionManager::instance().clearSession(targetAppId);
    };
    hooks.queryAudioStatus = [this]() {
        openfalcon::SessionAudioSnapshot snap;
        auto ms = openfalcon::MediaSessionManager::instance().currentSession();
        if (ms.active) {
            snap.active = true;
            snap.playing = ms.playing;
            snap.paused = ms.paused;
            snap.appId = ms.appId;
            snap.positionMs = ms.estimatedPositionMs();
            snap.rate = ms.rate;
            return snap;
        }
        if (mBackend) {
            auto st = mBackend->queryAudioStatus();
            snap.active = st.active;
            snap.playing = st.playing;
            snap.paused = st.paused;
            snap.appId = st.appId;
            snap.uuid = st.uuid;
            snap.positionMs = st.positionMs;
            snap.rate = st.rate;
        }
        return snap;
    };
    hooks.normalizeServiceUrl = [this](const std::string &rawUrl) {
        return normalizeServiceUrl(rawUrl);
    };
    hooks.requestStartService = [this](const std::string &serviceKey) {
        enqueueStartService(serviceKey);
    };
    hooks.requestStopService = [this](const std::string &serviceKey) {
        if (serviceKey.empty()) return;
        {
            std::lock_guard<std::mutex> lk(mControlMutex);
            if (std::find(mPendingFinishedServices.begin(), mPendingFinishedServices.end(), serviceKey) ==
                mPendingFinishedServices.end()) {
                mPendingFinishedServices.push_back(serviceKey);
            }
        }
        wakeMainLooper();
    };
    hooks.scheduleProxyConnected = [this](uint64_t proxyId) {
        {
            std::lock_guard<std::mutex> lk(mControlMutex);
            mPendingProxyConnects.push_back(proxyId);
        }
        wakeMainLooper();
    };
    hooks.dispatchServiceCommand = [this](const std::string &serviceKey, int32_t reqId,
                                          const std::string &action, const std::string &paramsJson) {
        {
            std::lock_guard<std::mutex> lk(mControlMutex);
            mPendingServiceCommands.push_back({serviceKey, reqId, action, paramsJson});
        }
        wakeMainLooper();
    };
    hooks.notifyServiceLinkState = [this](const std::string &serviceKey, bool connected) {
        std::string appId, svcName;
        if (!parseServiceKey(serviceKey, appId, svcName)) return;
        JsSession *sess = findLiveSession(appId);
        if (!sess || !sess->ctx || sess->activeServices.count(serviceKey) == 0) return;
        sess->lastActiveMs = monotonicNowMs();
        setCrashBreadcrumb(appId.c_str(), "svc_link", connected ? "connect" : "disconnect");
        withSessionLooperScope(sess, [&]() {
            std::string js = "__of_dispatch_service_link('" + jsonEscapeStr(serviceKey) + "'," +
                             (connected ? "true" : "false") + ");";
            JSValue r = JS_Eval(sess->ctx, js.c_str(), js.size(), "<svc_link>", JS_EVAL_TYPE_GLOBAL);
            JS_FreeValue(sess->ctx, r);
            if (sess->rt) drainRuntimeJobs(sess->rt);
        });
    };
    hooks.getShellMode = [this]() {
        if (!mProfile.stockHomeAppId.empty() && mHomeAppId == mProfile.stockHomeAppId) {
            return std::string("stock");
        }
        const auto prefs = openfalcon::loadShellPrefs(mProfile);
        return (prefs.shellMode == "stock" && !mProfile.stockHomeAppId.empty())
                   ? std::string("stock")
                   : std::string("openfalcon");
    };
    hooks.setShellMode = [this](const std::string &mode) {
        postMainCallback([this, mode]() { setShellModeOnMain(mode); });
        return true;
    };
    hooks.getTouchMode = [this]() {
        return std::string(openfalcon::touchModePrefToString(mTouchModePref));
    };
    hooks.setTouchMode = [this](const std::string &mode) {
        postMainCallback([this, mode]() { setTouchModeOnMain(mode); });
        return true;
    };
    hooks.getEffectiveTouchProfile = [this]() {
        return std::string(openfalcon::touchProfileKindToString(resolveEffectiveTouchProfile()));
    };
    hooks.getShellConfig = [this]() {
        return buildShellConfigSnapshot();
    };
    hooks.selectHomeApp = [this](const std::string &appId, bool activateNow) {
        postMainCallback([this, appId, activateNow]() { (void)selectHomeAppOnMain(appId, activateNow); });
        return true;
    };
    hooks.selectSysUiApp = [this](const std::string &appId) {
        postMainCallback([this, appId]() { (void)selectSysUiAppOnMain(appId); });
        return true;
    };
    hooks.openControlShade = [this]() {
        std::string sysUiId, shadePage;
        if (!resolveSysUiTarget("shade", false, sysUiId, shadePage)) return false;
        postMainCallback([this, sysUiId, shadePage]() {
            if (!sysUiId.empty() && mCurrentAppId != sysUiId) {
                launchApp(sysUiId, shadePage, false, true);
            }
        });
        return true;
    };
    hooks.closeControlShade = [this]() {
        if (mProfile.topPanelAppId.empty()) return false;
        postMainCallback([this]() { startAutoCloseTopPanel(); });
        return true;
    };
    hooks.getHomeAppId = [this]() {
        std::lock_guard<std::mutex> lk(mControlMutex);
        return mHomeAppId;
    };
    hooks.getTopPanelAppId = [this]() {
        return mProfile.topPanelAppId;
    };
    hooks.getStockSettingsAppId = [this]() {
        return resolveStockSettingsAppId();
    };
    hooks.goHome = [this]() {
        postMainCallback([this]() {
            std::string homeTarget;
            {
                std::lock_guard<std::mutex> lk(mControlMutex);
                homeTarget = mHomeAppId;
            }
            if (homeTarget.empty()) {
                homeTarget = openfalcon::loadShellPrefs(mProfile).selectedHomeAppId;
            }
            if (homeTarget.empty()) homeTarget = "openpen-home";
            launchApp(homeTarget, "index", /*forceCloseCurrent=*/false, /*recordBackStack=*/false);
        });
        return true;
    };
    hooks.openMultitasking = [this]() {
        postMainCallback([this]() {
            std::string sysUiId, tasksPage;
            if (resolveSysUiTarget("tasks", false, sysUiId, tasksPage)) {
                launchApp(sysUiId, tasksPage, /*forceCloseCurrent=*/false, /*recordBackStack=*/true);
            }
        });
        return true;
    };
    hooks.openSystemSettings = [this](const std::string &tab) {
        postMainCallback([this, tab]() {
            std::string sysUiId, settingsPage;
            if (resolveSysUiTarget("settings", false, sysUiId, settingsPage)) {
                std::string page = tab.empty() ? settingsPage : (settingsPage + "?tab=" + tab);
                launchApp(sysUiId, page, /*forceCloseCurrent=*/false, /*recordBackStack=*/true);
            }
        });
        return true;
    };
    hooks.openBuiltinSystemSettings = [this](const std::string &tab) {
        postMainCallback([this, tab]() {
            std::string sysUiId, settingsPage;
            if (resolveSysUiTarget("settings", true, sysUiId, settingsPage)) {
                std::string page = tab.empty() ? settingsPage : (settingsPage + "?tab=" + tab);
                launchApp(sysUiId, page, /*forceCloseCurrent=*/false, /*recordBackStack=*/true);
            }
        });
        return true;
    };
    hooks.checkShellPermission = [this](const std::string &callerAppId,
                                        const std::string &perm,
                                        const std::string &apiName) {
        return checkCallerShellPermission(callerAppId, perm, apiName);
    };
    hooks.openStockSettings = [this](const std::string &page) {
        std::string normPage = openfalcon::normalizeStockSettingsPage(page);
        postMainCallback([this, normPage]() {
            std::string sid = resolveStockSettingsAppId();
            if (!sid.empty()) {
                launchApp(sid, normPage, /*forceCloseCurrent=*/false, /*recordBackStack=*/true);
            }
        });
        return true;
    };
    hooks.controlStockVoice = [this](uint32_t action, std::string &outJson) {
        return controlStockVoiceFromHost(action, outJson);
    };
    hooks.queryStockAiStatus = [this](std::string &outJson) {
        return queryStockAiStatusFromHost(outJson);
    };
    hooks.buildSystemSnapshotJson = [this]() {
        return buildUnifiedSystemSnapshotJson();
    };
    hooks.isStockSidecarAvailable = [this]() {
        return !mIsSubEngine && mProfile.quirks.useStockFalconSidecar;
    };
    hooks.onAppRuntimePolicyChanged = [this](const std::string &changedAppId) {
        postMainCallback([this, changedAppId]() {
            openfalcon::setActiveGuardrailAppContext(
                mCurrentAppId,
                openfalcon::resolveEffectiveGuardrailMode(mCurrentAppId),
                openfalcon::getRuntimeGuardrailPolicy().categoryFlags);
#if !defined(OF_DISPLAY_SHM_PROXY)
            syncGuardrailPolicyToSidecar();
            if (!changedAppId.empty()) {
                openfalcon::MiniAppInfo info;
                if (findAppFast(changedAppId, info) && !info.pkgDir.empty()) {
                    auto ofm = openfalcon::parseAppOpenFalconManifest(info.pkgDir);
                    const bool wantStock = shouldRouteAppToStockSidecar(changedAppId, info.pkgDir, ofm);
                    if (JsSession *live = findLiveSession(changedAppId)) {
                        if (live->isStockSidecarProxy != wantStock) {
                            if (live->isStockSidecarProxy && mStockCoord.sidecar()) {
                                if (!(mSession && mSession->isStockSidecarProxy)) {
                                    mStockCoord.noteBgStockClose(monotonicNowMs());
                                }
                                mStockCoord.sidecar()->sendCloseStockApp(changedAppId, true);
                            }
                            stopAppById(changedAppId);
                        }
                    } else if (!wantStock && mStockCoord.sidecar()) {
                        if (!(mSession && mSession->isStockSidecarProxy)) {
                            mStockCoord.noteBgStockClose(monotonicNowMs());
                        }
                        mStockCoord.sidecar()->sendCloseStockApp(changedAppId, true);
                    }
                }
            }
#else
            (void)changedAppId;
#endif
        });
    };
    hooks.setKeepScreenOn = [this](const std::string &callerAppId, bool keepOn) {
        std::string app = callerAppId.empty() ? mCurrentAppId : callerAppId;
        if (app.empty()) return false;
        if (keepOn) mKeepScreenOnApps.insert(app);
        else mKeepScreenOnApps.erase(app);
        updateKeepScreenOnState();
        return true;
    };
    hooks.isKeepScreenOn = [this](const std::string &callerAppId) {
        std::string app = callerAppId.empty() ? mCurrentAppId : callerAppId;
        return !app.empty() && mKeepScreenOnApps.count(app) > 0;
    };
    hooks.inspectAppDom = [this](const std::string &targetAppId) -> std::string {
        std::string resp;
        runOnMainThreadTimed([&]() {
            openfalcon::DomBridge *dom = nullptr;
            std::string resolvedApp = targetAppId.empty() ? mCurrentAppId : resolveAppAlias(targetAppId);
            if (targetAppId.empty() || (mSession && mSession->appId == resolvedApp)) {
                dom = activeDom();
                if (mSession) resolvedApp = mSession->appId;
            } else if (JsSession *sess = findLiveSession(resolvedApp)) {
                dom = sess->domBridge.get();
            }
            resp = serializeDomTreeJson(dom, resolvedApp, true);
        });
        return resp.empty() ? "{\"ret\":0,\"code\":0,\"root\":null,\"overflowNodes\":[]}" : resp;
    };
    hooks.captureViewport = [this](const std::string &outPath) -> bool {
        if (outPath.empty()) return false;
        bool ok = false;
        runOnMainThreadTimed([&]() {
            ok = renderOrCaptureScene(&outPath);
        });
        return ok;
    };
    hooks.setVerboseJsLogs = [this](bool enabled) {
        openfalcon::setVerboseJsLogEnabled(enabled);
        runOnMainThreadTimed([&]() {
            auto syncCtx = [&](JSContext *c) {
                if (!c) return;
                JSValue g = JS_GetGlobalObject(c);
                JS_SetPropertyStr(c, g, "__of_js_log_verbose", JS_NewBool(c, enabled));
                JS_FreeValue(c, g);
            };
            if (mSession) syncCtx(mSession->ctx);
            for (const auto &bg : mBackgroundSessions) {
                if (bg) syncCtx(bg->ctx);
            }
        });
    };
    hooks.emitBroadcast = [this](const std::string &senderAppId,
                                 const std::string &action,
                                 const std::string &payloadJson) {
        if (action.empty()) return;
        postMainCallback([this, senderAppId, action, payloadJson]() {
            std::vector<JsSession *> targets;
            if (mSession && mSession->ctx) targets.push_back(mSession.get());
            for (const auto &bg : mBackgroundSessions) {
                if (bg && bg->ctx) targets.push_back(bg.get());
            }
            for (JsSession *sess : targets) {
                if (!isLiveSession(sess) || !sess->ctx) continue;
                withSessionLooperScope(sess, [&]() {
                    (void)openfalcon::dispatchBroadcastToJs(sess->ctx, senderAppId, action, payloadJson);
                    if (isLiveSession(sess) && sess->rt) drainRuntimeJobs(sess->rt);
                });
            }
        });
    };
    hooks.queryIntentHandlersJson = [this](const std::string &callerAppId,
                                           const std::string &reqJson) -> std::string {
        std::string callersWs, callersData;
        if (JsSession *cs = findLiveSession(callerAppId)) {
            callersWs = cs->workspaceDir;
            callersData = cs->dataDir;
        }
        openfalcon::IntentRequestSpec req;
        std::string err;
        if (!openfalcon::IntentBroker::parseIntentRequestJson(
                callerAppId, callersWs, callersData, reqJson, req, err)) {
            return "[]";
        }
        if (openfalcon::hasStockPackageBridgeChangedOnDisk()) {
            mPkgMgr.invalidateCache();
            openfalcon::reloadStockPackageBridge();
        }
        TempJsParser tmpParser;
        JSContext *parseCtx = mCtx ? mCtx : tmpParser.ctx;
        auto installed = mPkgMgr.listInstalledApps(parseCtx, true);
        auto cands = openfalcon::IntentBroker::instance().queryMatchingHandlers(req, installed);
        return openfalcon::IntentBroker::candidatesToJson(cands);
    };
    hooks.startIntentAsync = [this](const std::string &callerAppId,
                                    const std::string &reqJson,
                                    int64_t promiseTicket) {
        postMainCallback([this, callerAppId, reqJson, promiseTicket]() {
            handleStartIntentOnMain(callerAppId, reqJson, promiseTicket);
        });
    };
    hooks.finishIntentResult = [this](const std::string &calleeAppId,
                                      const std::string &resultJson) -> bool {
        openfalcon::PendingIntentResultCall call;
        if (!openfalcon::IntentBroker::instance().takePendingResultForCallee(calleeAppId, call)) {
            return false;
        }
        std::string calleeWs, calleeData;
        if (JsSession *cs = findLiveSession(calleeAppId)) {
            calleeWs = cs->workspaceDir;
            calleeData = cs->dataDir;
        }
        std::string finalJson;
        (void)openfalcon::IntentBroker::instance().prepareResultUriForCaller(
            calleeAppId, calleeWs, calleeData, call.callerAppId, resultJson,
            /*grantWrite=*/true, /*allowPersist=*/true, finalJson);
        postMainCallback([this, call, finalJson]() {
            if (mCurrentAppId == call.targetAppId && !call.callerAppId.empty() &&
                call.callerAppId != mCurrentAppId) {
                std::string backTarget = popPreviousAppOrHome();
                if (backTarget != call.callerAppId && hasLiveSession(call.callerAppId)) {
                    backTarget = call.callerAppId;
                }
                launchApp(backTarget, "index", /*forceCloseCurrent=*/false, /*recordBackStack=*/false);
            }
            resolveIntentTicketForApp(call.callerAppId, call.promiseTicket, finalJson);
        });
        return true;
    };
    return hooks;
}

void RuntimeHost::resolveIntentTicketForApp(const std::string &callerAppId,
                               int64_t promiseTicket,
                               const std::string &resultJson) {
    if (promiseTicket <= 0) return;
    JsSession *callerSess = findLiveSession(callerAppId);
    if (!callerSess || !callerSess->ctx) return;
    withSessionLooperScope(callerSess, [&]() {
        openfalcon::resolveIntentPromiseTicket(promiseTicket, resultJson);
        if (isLiveSession(callerSess) && callerSess->rt) {
            drainRuntimeJobs(callerSess->rt);
        }
    });
    mWindow.markDirty();
}

void RuntimeHost::cancelPendingIntentResultsForExitedApp(const std::string &exitedAppId) {
    auto canceled = openfalcon::IntentBroker::instance().takeCanceledResultsForTargetExit(exitedAppId);
    if (canceled.empty()) return;
    for (const auto &call : canceled) {
        const int64_t t = call.promiseTicket;
        const std::string caller = call.callerAppId;
        postMainCallback([this, caller, t]() {
            resolveIntentTicketForApp(
                caller, t, "{\"ok\":false,\"canceled\":true,\"code\":\"CANCELED\"}");
        });
    }
}

void RuntimeHost::executeResolvedIntentLaunch(const std::string &callerAppId,
                                 const openfalcon::IntentMatchCandidate &cand,
                                 const openfalcon::IntentRequestSpec &req,
                                 int64_t promiseTicket) {
    std::string outUri, outScope, outName, outMime, pErr;
    bool writableGrant = false;
    if (!openfalcon::IntentBroker::instance().prepareOutgoingUri(
            req, cand.appId, outUri, outScope, outName, outMime, writableGrant, pErr)) {
        resolveIntentTicketForApp(
            callerAppId, promiseTicket,
            "{\"ok\":false,\"code\":\"URI_DENIED\",\"message\":\"" + jsonEscapeStr(pErr) + "\"}");
        return;
    }

    openfalcon::IntentPayloadSpec payload;
    payload.requestId = "intent-" + std::to_string(promiseTicket);
    payload.callerAppId = callerAppId;
    payload.targetAppId = cand.appId;
    payload.targetPage = cand.page.empty() ? "index" : cand.page;
    payload.action = req.action;
    payload.uri = outUri;
    payload.uriScope = outScope;
    payload.fileName = outName;
    payload.mimeType = outMime;
    payload.title = !req.title.empty() ? req.title : outName;
    payload.extrasJson = req.extrasJson;
    payload.expectResult = req.expectResult;
    payload.writableGrant = writableGrant;
    payload.timestampMs = monotonicNowMs();

    if (req.expectResult) {
        openfalcon::PendingIntentResultCall call;
        call.requestId = payload.requestId;
        call.promiseTicket = promiseTicket;
        call.callerAppId = callerAppId;
        call.targetAppId = cand.appId;
        call.createdAtMs = payload.timestampMs;
        openfalcon::IntentBroker::instance().registerPendingResultCall(call);
    }

    openfalcon::IntentBroker::instance().pushPendingIntentForTarget(cand.appId, payload);
    const std::string payloadJson = openfalcon::IntentBroker::payloadToJson(payload);

    const bool wasAlreadyResident = (findLiveSession(cand.appId) != nullptr);
    ++mAutoIntentChainDepth;
    bool launched = launchApp(cand.appId, payload.targetPage,
                              /*forceCloseCurrent=*/false, /*recordBackStack=*/true);
    if (!launched) {
        if (req.expectResult) {
            openfalcon::PendingIntentResultCall dummy;
            openfalcon::IntentBroker::instance().takePendingResultForCallee(cand.appId, dummy);
        }
        resolveIntentTicketForApp(
            callerAppId, promiseTicket,
            "{\"ok\":false,\"code\":\"LAUNCH_FAILED\",\"message\":\"Failed to launch target app\"}");
        return;
    }

    // For already-resident QuickJS apps (or self-launch), dispatch immediately to registered onIntent listeners
    if (wasAlreadyResident) {
        if (JsSession *targetSess = findLiveSession(cand.appId)) {
            if (targetSess->ctx) {
                withSessionLooperScope(targetSess, [&]() {
                    (void)openfalcon::dispatchIntentToJs(targetSess->ctx, payloadJson);
                    if (isLiveSession(targetSess) && targetSess->rt) {
                        drainRuntimeJobs(targetSess->rt);
                    }
                });
            }
        }
    }

    if (!req.expectResult) {
        std::string okJson =
            "{\"ok\":true,\"targetAppId\":\"" + jsonEscapeStr(cand.appId) +
            "\",\"uri\":\"" + jsonEscapeStr(outUri) +
            "\",\"uriScope\":\"" + jsonEscapeStr(outScope) + "\"}";
        resolveIntentTicketForApp(callerAppId, promiseTicket, okJson);
    }
}

void RuntimeHost::handleStartIntentOnMain(const std::string &callerAppId,
                             const std::string &reqJson,
                             int64_t promiseTicket) {
    const bool isTrustedShell =
        (!mHomeAppId.empty() && callerAppId == mHomeAppId) ||
        (!mProfile.topPanelAppId.empty() && callerAppId == mProfile.topPanelAppId) ||
        callerAppId == "openpen-home" || callerAppId == "openfalcon-sysui";
    if (!callerAppId.empty() && callerAppId != mCurrentAppId && !isTrustedShell) {
        resolveIntentTicketForApp(
            callerAppId, promiseTicket,
            "{\"ok\":false,\"code\":\"BACKGROUND_DENIED\",\"message\":\"Background intent launch denied\"}");
        return;
    }
    if (mAutoIntentChainDepth >= 3 && !isTrustedShell) {
        resolveIntentTicketForApp(
            callerAppId, promiseTicket,
            "{\"ok\":false,\"code\":\"RATE_LIMITED\",\"message\":\"Intent chain depth limit exceeded\"}");
        return;
    }

    std::string callerWs, callerData;
    if (JsSession *cs = findLiveSession(callerAppId)) {
        callerWs = cs->workspaceDir;
        callerData = cs->dataDir;
    }
    openfalcon::IntentRequestSpec req;
    std::string parseErr;
    if (!openfalcon::IntentBroker::parseIntentRequestJson(
            callerAppId, callerWs, callerData, reqJson, req, parseErr)) {
        resolveIntentTicketForApp(
            callerAppId, promiseTicket,
            "{\"ok\":false,\"code\":\"INVALID_ARGUMENT\",\"message\":\"" + jsonEscapeStr(parseErr) + "\"}");
        return;
    }

    if (openfalcon::hasStockPackageBridgeChangedOnDisk()) {
        mPkgMgr.invalidateCache();
        openfalcon::reloadStockPackageBridge();
    }
    TempJsParser tmpParser;
    JSContext *parseCtx = mCtx ? mCtx : tmpParser.ctx;
    auto installed = mPkgMgr.listInstalledApps(parseCtx, true);
    std::string defaultAppId;
    auto cands = openfalcon::IntentBroker::instance().queryMatchingHandlers(req, installed, &defaultAppId);
    if (cands.empty()) {
        if (!req.silent) {
            mWindow.showToast("未找到可处理该内容的应用", 2000);
        }
        resolveIntentTicketForApp(
            callerAppId, promiseTicket,
            "{\"ok\":false,\"code\":\"NO_HANDLER\",\"message\":\"No matching handler installed\"}");
        return;
    }

    if (!req.preferChooser) {
        if (cands.size() == 1) {
            executeResolvedIntentLaunch(callerAppId, cands.front(), req, promiseTicket);
            return;
        }
        if (!defaultAppId.empty()) {
            for (const auto &c : cands) {
                if (c.appId == defaultAppId) {
                    executeResolvedIntentLaunch(callerAppId, c, req, promiseTicket);
                    return;
                }
            }
        }
    }

    std::vector<openfalcon::WlCairoWindow::IntentChooserItem> uiItems;
    uiItems.reserve(cands.size());
    for (const auto &c : cands) {
        openfalcon::WlCairoWindow::IntentChooserItem item;
        item.appId = c.appId;
        item.appName = c.appName;
        item.subtitle = !c.label.empty() ? c.label : c.appId;
        item.iconPath = c.iconPath;
        uiItems.push_back(std::move(item));
    }
    std::string fileTitle = !req.title.empty()
                                ? req.title
                                : openfalcon::IntentBroker::extractFileName(req.uri);
    std::string chooserTitle = fileTitle.empty() ? "打开方式" : ("打开方式 · " + fileTitle);
    const std::string defKey = openfalcon::IntentBroker::defaultKeyForRequest(req);

    mWindow.showIntentChooser(
        chooserTitle,
        uiItems,
        req.targetAppId.empty(),
        [this, callerAppId, cands, req, promiseTicket, defKey](int selectedIdx, bool setAsDefault) {
            mAutoIntentChainDepth = 0;
            if (selectedIdx < 0 || static_cast<size_t>(selectedIdx) >= cands.size()) {
                resolveIntentTicketForApp(
                    callerAppId, promiseTicket,
                    "{\"ok\":false,\"canceled\":true,\"code\":\"CANCELED\"}");
                return;
            }
            const auto &picked = cands[static_cast<size_t>(selectedIdx)];
            if (setAsDefault) {
                openfalcon::IntentBroker::instance().setDefaultHandler(defKey, picked.appId);
            }
            executeResolvedIntentLaunch(callerAppId, picked, req, promiseTicket);
        });
}

bool RuntimeHost::isLiveSession(const RuntimeHost::JsSession *ptr) const {
    if (!ptr) return false;
    if (mSession.get() == ptr) return true;
    for (const auto &bg : mBackgroundSessions) {
        if (bg.get() == ptr) return true;
    }
    return false;
}

RuntimeHost::JsSession *RuntimeHost::findLiveSession(const std::string &appId) const {
    if (mSession && mSession->appId == appId) return mSession.get();
    for (const auto &bg : mBackgroundSessions) {
        if (bg && bg->appId == appId) return bg.get();
    }
    return nullptr;
}

RuntimeHost::JsSession *RuntimeHost::ensureBackgroundAppSessionForService(const std::string &rawAppId,
                                                 const std::string &serviceName) {
    std::string appId = resolveAppAlias(rawAppId);
    if (JsSession *existing = findLiveSession(appId)) {
        return existing;
    }

    std::string workspaceDir;
    if (openfalcon::hasStockPackageBridgeChangedOnDisk()) {
        mPkgMgr.invalidateCache();
        openfalcon::reloadStockPackageBridge();
    }
    std::string builtinDir;
    if (appId == "openpen-home" || appId == "openfalcon-sysui" || appId == "openfalcon-video") {
        builtinDir = resolveBuiltinAppDir(appId);
    }
    if (!builtinDir.empty()) {
        workspaceDir = builtinDir;
    } else {
        openfalcon::MiniAppInfo info;
        if (!findAppFast(appId, info) || info.pkgDir.empty()) return nullptr;
        appId = info.appid;
        workspaceDir = info.pkgDir;
    }

    openfalcon::AppOpenFalconManifest ofManifest =
        openfalcon::parseAppOpenFalconManifest(workspaceDir);
    std::string entryDirPrefix;
    if (!ofManifest.entry.empty()) {
        size_t sl = ofManifest.entry.rfind('/');
        if (sl != std::string::npos) {
            entryDirPrefix = ofManifest.entry.substr(0, sl + 1);
        }
    }

    struct stat st{};
    std::string svcBin = workspaceDir + "/services/" + serviceName + ".js.bin";
    std::string svcJs = workspaceDir + "/services/" + serviceName + ".js";
    bool hasEntryDirSvc = false;
    if (!entryDirPrefix.empty()) {
        std::string subBin = workspaceDir + "/" + entryDirPrefix + "services/" + serviceName + ".js.bin";
        std::string subJs = workspaceDir + "/" + entryDirPrefix + "services/" + serviceName + ".js";
        hasEntryDirSvc = (stat(subBin.c_str(), &st) == 0 || stat(subJs.c_str(), &st) == 0);
    }
    if (!hasEntryDirSvc && stat(svcBin.c_str(), &st) != 0 && stat(svcJs.c_str(), &st) != 0) {
        static std::set<std::string> sWarnedMissing;
        std::string mk = appId + "/" + serviceName;
        if (sWarnedMissing.insert(mk).second) {
            fprintf(stderr, "[OpenFalcon] Service script not found: %s/services/%s.js(.bin)\n",
                    workspaceDir.c_str(), serviceName.c_str());
        }
        return nullptr;
    }

    if (JsSession *existingResolved = findLiveSession(appId)) {
        return existingResolved;
    }

    // Preserve foreground context / looper / JQuick loader registry while instantiating headless session
    auto savedLoaders = JQuick::snapshotCModuleLoaders();
    std::string savedTopApp = JQuick::getTopApp();
    JQuick::sp<JQuick::Looper> savedMainLooper = JQuick::Looper::getMainLooper();

    auto sess = std::make_unique<JsSession>();
    sess->appId = appId;
    sess->workspaceDir = workspaceDir;
    sess->dataDir = openfalcon::resolveAppDataDirectory(appId, workspaceDir);
    sess->ofManifest = ofManifest;
    sess->lastActiveMs = monotonicNowMs();
    sess->hasActiveServices = true;
    sess->domBridge = std::make_unique<openfalcon::DomBridge>(&mWindow);
    sess->domBridge->setTouchModePref(mTouchModePref);
    sess->domBridge->setHasActiveServices(true);

    sess->rt = JS_NewRuntime();
    JS_SetMaxStackSize(sess->rt, mProfile.memory.jsStackLimitBytes);
    JS_SetMemoryLimit(sess->rt, mProfile.memory.jsHeapLimitBytes);
    sess->rtOpaque.mainLooper = JQuick::sp<JQuick::Looper>(new JQuick::Looper());
    sess->rtOpaque.mainHandlerSp = JQuick::sp<JQuick::Handler>(new JQuick::Handler(sess->rtOpaque.mainLooper));
    sess->rtOpaque.mainHandler = sess->rtOpaque.mainHandlerSp.get();
    JS_SetRuntimeOpaque(sess->rt, &sess->rtOpaque);
    JS_SetModuleLoaderFunc(sess->rt, moduleNormalize, moduleLoader, this);
    JS_SetCModulePostInitFunc(sess->rt, openfalcon::onCModuleInitialized, nullptr);

    sess->ctx = JS_NewContext(sess->rt);
    sess->ctxOpaque.appid = appId;
    sess->ctxOpaque.workspace = workspaceDir;
    sess->ctxOpaque.dataDir = sess->dataDir;
    JS_SetContextOpaque(sess->ctx, &sess->ctxOpaque);

    setCrashBreadcrumb(appId.c_str(), "svc_boot", serviceName.c_str());
    JQuick::setTopApp(appId);
    JQuick::Looper::setMainLooper(sess->rtOpaque.mainLooper);
    JQuick::clearCModuleLoaders();
    falcon::setJSModuleContext(appId);
    openfalcon::registerCoreSystemJsapis(&mWindow, &mPkgMgr, makeSessionHooks());
    sess->domBridge->setCoreCModuleLoaders(JQuick::snapshotCModuleLoaders());
    if (mBackend) {
        mBackend->registerSessionJsapis(&mWindow, &mPkgMgr, makeSessionHooks());
    }
    sess->hasNativeJsapi = loadAppNativeLibraries(workspaceDir + "/libs");
    falcon::setJSModuleContext("");
    if (sess->hasNativeJsapi && mLastNativePluginAppId.empty()) {
        mLastNativePluginAppId = appId;
    }
    sess->domBridge->setCModuleLoaders(JQuick::snapshotCModuleLoaders());

    JQuick::notifyAppLifecycle(JQuick::LifecycleOnCreate, appId);
    JQuick::notifyAppLifecycle(JQuick::LifecycleOnLaunch, appId);

    sess->domBridge->attachContext(sess->ctx, mVueRuntimeJs, appId, workspaceDir, sess->dataDir,
                                   /*foreground=*/false);
    openfalcon::registerServiceRuntimeGlobals(sess->ctx);
    configureSessionEntryGlobals(sess->ctx, ofManifest);

    const char *bootOnly = "__of_boot_app_only('');";
    JSValue r = JS_Eval(sess->ctx, bootOnly, strlen(bootOnly), "<boot_svc>", JS_EVAL_TYPE_GLOBAL);
    if (JS_IsException(r)) {
        JSValue exc = JS_GetException(sess->ctx);
        const char *es = JS_ToCString(sess->ctx, exc);
        fprintf(stderr, "[OpenFalcon] Service app boot error (%s): %s\n", appId.c_str(), es ? es : "?");
        if (es) JS_FreeCString(sess->ctx, es);
        JS_FreeValue(sess->ctx, exc);
    }
    JS_FreeValue(sess->ctx, r);
    drainRuntimeJobs(sess->rt);
    if (sess->rt) JS_RunGC(sess->rt);

    // Restore foreground JQuick globals after app boot / microtasks bind to this session's looper
    JQuick::restoreCModuleLoaders(savedLoaders);
    JQuick::setTopApp(savedTopApp);
    falcon::setJSModuleContext(savedTopApp);
    JQuick::Looper::setMainLooper(savedMainLooper);

    JsSession *rawPtr = sess.get();
    {
        std::lock_guard<std::mutex> lk(mControlMutex);
        mAppDataDirCache[sess->appId] = sess->dataDir;
        mAppAliasCache[sess->appId] = sess->appId;
    }
    mBackgroundSessions.push_back(std::move(sess));
    fprintf(stderr, "[OpenFalcon] Started headless service session '%s'\n", appId.c_str());
    return rawPtr;
}

void RuntimeHost::prewarmResidentApp(const std::string &rawAppId) {
    std::string appId = resolveAppAlias(rawAppId);
    if (appId.empty() || hasLiveSession(appId)) return;

    std::string pkgDir;
    if (appId == "openpen-home" && !mHomeAppDir.empty()) {
        pkgDir = mHomeAppDir;
    } else {
        pkgDir = resolveBuiltinAppDir(appId);
    }
    if (pkgDir.empty()) {
        openfalcon::MiniAppInfo info;
        if (!findAppFast(appId, info) || info.pkgDir.empty()) return;
        appId = info.appid;
        pkgDir = info.pkgDir;
    }
    if (hasLiveSession(appId)) return;

    std::string appNameForUi = appId;
    openfalcon::AppOpenFalconManifest ofManifest =
        openfalcon::parseAppOpenFalconManifest(pkgDir, &appNameForUi);
    const std::string shadePage =
        (ofManifest.isSysUiRole() && !ofManifest.sysui.shade.empty())
            ? ofManifest.sysui.shade
            : std::string("index");

    auto fallbackToBuiltinSysUi = [&](const char *reason) {
        if (appId == "openfalcon-sysui" || appId != mProfile.topPanelAppId ||
            resolveBuiltinAppDir("openfalcon-sysui").empty()) {
            return;
        }
        fprintf(stderr, "[OpenFalcon] Prewarm fallback for '%s' (%s) -> openfalcon-sysui\n",
                appId.c_str(), reason ? reason : "error");
        auto prefs = openfalcon::loadShellPrefs(mProfile);
        prefs.selectedSysUiAppId = "openfalcon-sysui";
        openfalcon::saveShellPrefs(prefs, mProfile);
        openfalcon::applyShellPrefsToProfile(mProfile, prefs);
        openfalcon::setActiveDeviceProfile(mProfile);
        mWindow.showToast("三方 SysUI 预热失败，已回退默认控制中心", 2400);
        prewarmResidentApp("openfalcon-sysui");
    };

#if !defined(OF_DISPLAY_SHM_PROXY)
    {
        SubEngineCandidate subCand = detectSubEngineForApp(pkgDir, ofManifest, appNameForUi, mProfile);
        if (subCand.needed) {
            if (subCand.binPath.empty()) {
                fallbackToBuiltinSysUi("missing_subengine");
                return;
            }
            auto sess = std::make_unique<JsSession>();
            sess->appId = appId;
            sess->workspaceDir = pkgDir;
            sess->dataDir = openfalcon::resolveAppDataDirectory(appId, pkgDir);
            sess->ofManifest = ofManifest;
            sess->lastActiveMs = monotonicNowMs();
            sess->hasNativeJsapi = (subCand.kind != SubEngineKind::FlutterV1 &&
                                    subCand.kind != SubEngineKind::NativeGameV1);
            sess->domBridge = std::make_unique<openfalcon::DomBridge>(&mWindow);
            sess->domBridge->setTouchModePref(mTouchModePref);
            sess->domBridge->attachProxyMetadata(appId, pkgDir, sess->dataDir, true);
            sess->domBridge->setImmersiveMode(ofManifest.immersive);
            auto subCtrl = std::make_unique<SubEngineHostController>();
            std::string startupToast;
            if (subCtrl->start(subCand, appId, pkgDir, sess->dataDir, shadePage, mActiveProfilePath,
                               ofManifest, mProfile, sess->domBridge.get(),
                               mWindow.logicalWidth(), mWindow.logicalHeight(),
                               mWindow.isRotated180(), startupToast)) {
                subCtrl->sendLifecycleShow(false);
                sess->subEngine = std::move(subCtrl);
                {
                    std::lock_guard<std::mutex> lk(mControlMutex);
                    mAppDataDirCache[sess->appId] = sess->dataDir;
                    mAppAliasCache[sess->appId] = sess->appId;
                }
                mBackgroundSessions.push_back(std::move(sess));
                fprintf(stderr, "[OpenFalcon] Prewarmed sub-engine resident panel '%s'\n", appId.c_str());
            } else {
                fallbackToBuiltinSysUi("subengine_start_failed");
            }
            return;
        }
    }
#endif

    auto savedLoaders = JQuick::snapshotCModuleLoaders();
    std::string savedTopApp = JQuick::getTopApp();
    JQuick::sp<JQuick::Looper> savedMainLooper = JQuick::Looper::getMainLooper();

    auto sess = std::make_unique<JsSession>();
    sess->appId = appId;
    sess->workspaceDir = pkgDir;
    sess->dataDir = openfalcon::resolveAppDataDirectory(appId, pkgDir);
    sess->ofManifest = ofManifest;
    sess->lastActiveMs = monotonicNowMs();
    sess->domBridge = std::make_unique<openfalcon::DomBridge>(&mWindow);
    sess->domBridge->setTouchModePref(mTouchModePref);
    if (ofManifest.designWidth > 0.0f) {
        sess->domBridge->setDesignViewportWidth(ofManifest.designWidth);
    }
    if (ofManifest.present) {
        sess->domBridge->setDesignViewportHeight(
            ofManifest.designHeight,
            ofManifest.scaleMode == "fixed-height");
    }

    sess->rt = JS_NewRuntime();
    JS_SetMaxStackSize(sess->rt, mProfile.memory.jsStackLimitBytes);
    JS_SetMemoryLimit(sess->rt, mProfile.memory.jsHeapLimitBytes);
    sess->rtOpaque.mainLooper = JQuick::sp<JQuick::Looper>(new JQuick::Looper());
    sess->rtOpaque.mainHandlerSp = JQuick::sp<JQuick::Handler>(new JQuick::Handler(sess->rtOpaque.mainLooper));
    sess->rtOpaque.mainHandler = sess->rtOpaque.mainHandlerSp.get();
    JS_SetRuntimeOpaque(sess->rt, &sess->rtOpaque);
    JS_SetModuleLoaderFunc(sess->rt, moduleNormalize, moduleLoader, this);
    JS_SetCModulePostInitFunc(sess->rt, openfalcon::onCModuleInitialized, nullptr);

    sess->ctx = JS_NewContext(sess->rt);
    sess->ctxOpaque.appid = appId;
    sess->ctxOpaque.workspace = pkgDir;
    sess->ctxOpaque.dataDir = sess->dataDir;
    JS_SetContextOpaque(sess->ctx, &sess->ctxOpaque);

    JQuick::setTopApp(appId);
    JQuick::Looper::setMainLooper(sess->rtOpaque.mainLooper);
    JQuick::clearCModuleLoaders();
    falcon::setJSModuleContext(appId);
    openfalcon::registerCoreSystemJsapis(&mWindow, &mPkgMgr, makeSessionHooks());
    sess->domBridge->setCoreCModuleLoaders(JQuick::snapshotCModuleLoaders());
    if (mBackend) {
        mBackend->registerSessionJsapis(&mWindow, &mPkgMgr, makeSessionHooks());
    }
    sess->hasNativeJsapi = loadAppNativeLibraries(
        pkgDir + "/libs", &sess->loadedPlugins, &sess->failedPlugins);
    falcon::setJSModuleContext("");
    auto bgLoaders = JQuick::snapshotCModuleLoaders();
    for (const auto &lkv : bgLoaders) {
        sess->cmoduleNames.push_back(lkv.first);
    }
    sess->domBridge->setCModuleLoaders(std::move(bgLoaders));

    JQuick::notifyAppLifecycle(JQuick::LifecycleOnCreate, appId);
    JQuick::notifyAppLifecycle(JQuick::LifecycleOnLaunch, appId);

    sess->domBridge->attachContext(sess->ctx, mVueRuntimeJs, appId, pkgDir, sess->dataDir,
                                   /*foreground=*/false);
    openfalcon::registerServiceRuntimeGlobals(sess->ctx);
    registerRuntimeGlobalHooks(sess->ctx);
    configureSessionEntryGlobals(sess->ctx, ofManifest);

    bool bootExc = false;
    std::string bootCall = "__of_boot_app(\"" + jsonEscapeStr(shadePage) + "\");";
    JSValue r = JS_Eval(sess->ctx, bootCall.c_str(), bootCall.size(), "<prewarm>", JS_EVAL_TYPE_GLOBAL);
    if (JS_IsException(r)) {
        bootExc = true;
        JSValue exc = JS_GetException(sess->ctx);
        const char *es = JS_ToCString(sess->ctx, exc);
        fprintf(stderr, "[OpenFalcon] Prewarm exception (%s): %s\n", appId.c_str(), es ? es : "?");
        if (es) JS_FreeCString(sess->ctx, es);
        JS_FreeValue(sess->ctx, exc);
    }
    JS_FreeValue(sess->ctx, r);
    drainRuntimeJobs(sess->rt);
    if (sess->rtOpaque.mainLooper.get()) {
        (void)sess->rtOpaque.mainLooper->drainDueTasks();
        drainRuntimeJobs(sess->rt);
    }
    {
        JSValue g = JS_GetGlobalObject(sess->ctx);
        JSValue bf = JS_GetPropertyStr(sess->ctx, g, "__of_boot_failed");
        if (JS_ToBool(sess->ctx, bf) > 0) bootExc = true;
        JS_FreeValue(sess->ctx, bf);
        JS_FreeValue(sess->ctx, g);
    }
    if (sess->domBridge->activeRoot()) {
        sess->domBridge->ensureLayout();
    }
    sess->domBridge->dispatchLifecycleAppShow(false);
    JQuick::notifyAppLifecycle(JQuick::LifecycleOnHide, appId);
    drainRuntimeJobs(sess->rt);
    if (sess->rt) JS_RunGC(sess->rt);

    JQuick::restoreCModuleLoaders(savedLoaders);
    JQuick::setTopApp(savedTopApp);
    falcon::setJSModuleContext(savedTopApp);
    JQuick::Looper::setMainLooper(savedMainLooper);

    if (bootExc || !sess->domBridge->activeRoot()) {
        destroySession(std::move(sess));
        fallbackToBuiltinSysUi("boot_failed");
        return;
    }
    {
        std::lock_guard<std::mutex> lk(mControlMutex);
        mAppDataDirCache[sess->appId] = sess->dataDir;
        mAppAliasCache[sess->appId] = sess->appId;
    }
    mBackgroundSessions.push_back(std::move(sess));
    trimProcessHeap();
    fprintf(stderr, "[OpenFalcon] Prewarmed resident panel '%s' (page='%s') in background\n",
            appId.c_str(), shadePage.c_str());
}

void RuntimeHost::startAppServiceByKey(const std::string &serviceKey) {
    std::string appId, svcName;
    if (!parseServiceKey(serviceKey, appId, svcName)) return;
    JsSession *sess = ensureBackgroundAppSessionForService(appId, svcName);
    if (!sess || !sess->ctx) return;
    sess->lastActiveMs = monotonicNowMs();
    sess->hasActiveServices = true;
    if (sess->domBridge) sess->domBridge->setHasActiveServices(true);
    sess->activeServices.insert(serviceKey);
    withSessionLooperScope(sess, [&]() {
        setCrashBreadcrumb(appId.c_str(), "svc_start", svcName.c_str());
        if (!sess->appId.empty()) falcon::setJSModuleContext(sess->appId);
        std::string call = "__of_start_service('" + jsonEscapeStr(serviceKey) + "','" +
                           jsonEscapeStr(svcName) + "',{});";
        JSValue r = JS_Eval(sess->ctx, call.c_str(), call.size(), "<start_svc>", JS_EVAL_TYPE_GLOBAL);
        if (JS_IsException(r)) {
            JSValue exc = JS_GetException(sess->ctx);
            const char *es = JS_ToCString(sess->ctx, exc);
            fprintf(stderr, "[OpenFalcon] startService exception (%s): %s\n", serviceKey.c_str(), es ? es : "?");
            if (es) JS_FreeCString(sess->ctx, es);
            JS_FreeValue(sess->ctx, exc);
        }
        JS_FreeValue(sess->ctx, r);
        drainRuntimeJobs(sess->rt);
        if (sess->rt) JS_RunGC(sess->rt);
        falcon::setJSModuleContext(mCurrentAppId);
    });
}

bool RuntimeHost::hasAnyServiceConnection(const RuntimeHost::JsSession *s) {
    if (!s) return false;
    for (const std::string &sk : s->activeServices) {
        if (openfalcon::serviceHasConnection(sk)) return true;
    }
    return false;
}

bool RuntimeHost::isProtectedServiceSession(const RuntimeHost::JsSession *s) const {
    if (!s) return false;
    for (const std::string &sk : s->activeServices) {
        if (openfalcon::isServicePersistent(sk)) return true;
        if (mNormalizedBootServices.count(sk) > 0) return true;
    }
    return false;
}

bool RuntimeHost::isIdleHeadlessServiceReapable(const RuntimeHost::JsSession *s) const {
    if (!s) return false;
    if (s->domBridge && s->domBridge->activeRoot()) return false;
    if (!s->hasActiveServices) return false;
    if (isProtectedResidentApp(s->appId) || isProtectedServiceSession(s) || isAppPlayingAudio(s->appId)) {
        return false;
    }
    if (hasAnyServiceConnection(s)) return false;
    return true;
}

int64_t RuntimeHost::nextIdleHeadlessServiceReapMs(int64_t nowMs) const {
    int64_t minWait = -1;
    for (const auto &s : mBackgroundSessions) {
        if (!isIdleHeadlessServiceReapable(s.get())) continue;
        int64_t age = std::max<int64_t>(0, nowMs - s->lastActiveMs);
        int64_t wait = (age >= 15000) ? 0 : (15000 - age);
        if (minWait < 0 || wait < minWait) minWait = wait;
    }
    return minWait;
}

bool RuntimeHost::pruneIdleHeadlessServiceSessions(int64_t nowMs) {
    bool reapedAny = false;
    for (size_t i = 0; i < mBackgroundSessions.size(); ) {
        JsSession *s = mBackgroundSessions[i].get();
        if (!isIdleHeadlessServiceReapable(s) || (nowMs - s->lastActiveMs) < 15000) {
            ++i;
            continue;
        }
        if (s->ctx) {
            withSessionLooperScope(s, [&]() {
                const char *stopJs =
                    "if (typeof __of_stop_all_services === 'function') __of_stop_all_services();";
                JSValue r = JS_Eval(s->ctx, stopJs, strlen(stopJs), "<stop_svcs>", JS_EVAL_TYPE_GLOBAL);
                JS_FreeValue(s->ctx, r);
                drainRuntimeJobs(s->rt);
            });
        }
        auto it = std::find_if(mBackgroundSessions.begin(), mBackgroundSessions.end(),
                               [s](const std::unique_ptr<JsSession> &p) { return p.get() == s; });
        if (it == mBackgroundSessions.end()) {
            continue;
        }
        auto dead = std::move(*it);
        mBackgroundSessions.erase(it);
        fprintf(stderr, "[OpenFalcon] Reaping idle unconnected headless service '%s'\n",
                dead->appId.c_str());
        destroySession(std::move(dead));
        reapedAny = true;
    }
    return reapedAny;
}

void RuntimeHost::checkPendingServicesAndCommands() {
    std::vector<std::string> finishedSvcs;
    std::vector<std::string> pendingSvcs;
    std::vector<uint64_t> pendingConns;
    std::vector<PendingSvcCmd> pendingCmds;
    {
        std::lock_guard<std::mutex> lk(mControlMutex);
        if (!mPendingFinishedServices.empty()) finishedSvcs.swap(mPendingFinishedServices);
        if (!mPendingServices.empty()) pendingSvcs.swap(mPendingServices);
        if (!mPendingProxyConnects.empty()) pendingConns.swap(mPendingProxyConnects);
        if (!mPendingServiceCommands.empty()) pendingCmds.swap(mPendingServiceCommands);
    }
    bool needPruneBg = false;
    for (const std::string &sk : finishedSvcs) {
        std::string appId, svcName;
        if (!parseServiceKey(sk, appId, svcName)) continue;
        JsSession *sess = findLiveSession(appId);
        if (!sess) continue;
        sess->activeServices.erase(sk);
        if (sess->activeServices.empty()) {
            sess->hasActiveServices = false;
            if (sess->domBridge) sess->domBridge->setHasActiveServices(false);
            if (sess != mSession.get()) {
                const bool headless = (!sess->domBridge || !sess->domBridge->activeRoot());
                if (headless && !isProtectedResidentApp(sess->appId) && !isAppPlayingAudio(sess->appId)) {
                    for (size_t bi = 0; bi < mBackgroundSessions.size(); ++bi) {
                        if (mBackgroundSessions[bi].get() == sess) {
                            auto dead = std::move(mBackgroundSessions[bi]);
                            mBackgroundSessions.erase(mBackgroundSessions.begin() + static_cast<std::ptrdiff_t>(bi));
                            fprintf(stderr, "[OpenFalcon] Destroying finished headless service '%s'\n",
                                    dead->appId.c_str());
                            destroySession(std::move(dead));
                            break;
                        }
                    }
                } else {
                    needPruneBg = true;
                }
            }
        }
    }
    if (needPruneBg) {
        pruneBackgroundSessions();
    }
    bool coldBooted = false;
    std::vector<std::string> deferredSvcs;
    for (const std::string &sk : pendingSvcs) {
        std::string appId, svcName;
        bool needColdBoot = parseServiceKey(sk, appId, svcName) &&
                            (findLiveSession(resolveAppAlias(appId)) == nullptr);
        if (needColdBoot && coldBooted) {
            deferredSvcs.push_back(sk);
            continue;
        }
        if (needColdBoot) coldBooted = true;
        startAppServiceByKey(sk);
    }

    for (uint64_t pid : pendingConns) {
        openfalcon::notifyProxyConnectedById(pid);
    }
    if (!pendingConns.empty() || !pendingSvcs.empty()) {
        drainAllLoopersAndJobs();
    }

    std::vector<PendingSvcCmd> deferredCmds;
    for (const auto &cmd : pendingCmds) {
        std::string appId, svcName;
        if (!parseServiceKey(cmd.serviceKey, appId, svcName)) continue;
        JsSession *sess = findLiveSession(appId);
        if (!sess || !sess->ctx || sess->activeServices.count(cmd.serviceKey) == 0) {
            bool deferredBySvc = (std::find(deferredSvcs.begin(), deferredSvcs.end(), cmd.serviceKey) != deferredSvcs.end());
            bool needColdBoot = (findLiveSession(resolveAppAlias(appId)) == nullptr);
            if (deferredBySvc || (needColdBoot && coldBooted)) {
                deferredCmds.push_back(cmd);
                continue;
            }
            if (needColdBoot) coldBooted = true;
            startAppServiceByKey(cmd.serviceKey);
            sess = findLiveSession(appId);
        }
        if (!sess || !sess->ctx || sess->activeServices.count(cmd.serviceKey) == 0) {
            openfalcon::deliverServiceCommandReply(cmd.reqId, 50, "");
            continue;
        }
        sess->lastActiveMs = monotonicNowMs();
        setCrashBreadcrumb(appId.c_str(), "svc_cmd", cmd.action.c_str());
        withSessionLooperScope(sess, [&]() {
            std::string js = "__of_dispatch_service_command('" + jsonEscapeStr(cmd.serviceKey) + "'," +
                             std::to_string(cmd.reqId) + ",'" + jsonEscapeStr(cmd.action) + "','" +
                             jsonEscapeStr(cmd.paramsJson) + "');";
            JSValue r = JS_Eval(sess->ctx, js.c_str(), js.size(), "<svc_cmd>", JS_EVAL_TYPE_GLOBAL);
            if (JS_IsException(r)) {
                JSValue exc = JS_GetException(sess->ctx);
                const char *es = JS_ToCString(sess->ctx, exc);
                fprintf(stderr, "[OpenFalcon] Service cmd exception (%s/%s): %s\n",
                        cmd.serviceKey.c_str(), cmd.action.c_str(), es ? es : "?");
                if (es) JS_FreeCString(sess->ctx, es);
                JS_FreeValue(sess->ctx, exc);
            }
            JS_FreeValue(sess->ctx, r);
        });
        drainAllLoopersAndJobs();
        mWindow.markDirty();
    }

    if (!deferredSvcs.empty() || !deferredCmds.empty()) {
        {
            std::lock_guard<std::mutex> lk(mControlMutex);
            if (!deferredSvcs.empty()) {
                std::vector<std::string> merged;
                merged.reserve(deferredSvcs.size() + mPendingServices.size());
                for (const std::string &sk : deferredSvcs) {
                    if (std::find(merged.begin(), merged.end(), sk) == merged.end()) {
                        merged.push_back(sk);
                    }
                }
                for (const std::string &sk : mPendingServices) {
                    if (std::find(merged.begin(), merged.end(), sk) == merged.end()) {
                        merged.push_back(sk);
                    }
                }
                mPendingServices.swap(merged);
            }
            if (!deferredCmds.empty()) {
                mPendingServiceCommands.insert(mPendingServiceCommands.begin(),
                                               deferredCmds.begin(), deferredCmds.end());
            }
        }
        wakeMainLooper();
    }
}

bool RuntimeHost::stopAppById(const std::string &targetAppId) {
    if (targetAppId.empty() || targetAppId == mHomeAppId) return false;
    eraseFromBackStack(targetAppId);
    if (mBackend) mBackend->stopAudioForApp(targetAppId);
    for (size_t i = 0; i < mBackgroundSessions.size(); ++i) {
        if (mBackgroundSessions[i] && mBackgroundSessions[i]->appId == targetAppId) {
            if (isProtectedResidentApp(targetAppId)) {
                mWindow.markDirty();
                return true;
            }
            if (mBackgroundSessions[i]->hasActiveServices) {
                closeUiPagesKeepServices(mBackgroundSessions[i].get());
                mWindow.markDirty();
                return true;
            }
            auto dead = std::move(mBackgroundSessions[i]);
            mBackgroundSessions.erase(mBackgroundSessions.begin() + static_cast<std::ptrdiff_t>(i));
            destroySession(std::move(dead));
            mWindow.markDirty();
            return true;
        }
    }
    if (mSession && mSession->appId == targetAppId) {
        const bool keepAlive = mSession->hasActiveServices || isProtectedResidentApp(targetAppId);
        if (mSession->hasActiveServices && !isProtectedResidentApp(targetAppId)) {
            closeUiPagesKeepServices(mSession.get());
        }
        {
            std::lock_guard<std::mutex> lk(mControlMutex);
            mPendingLaunchApp = popPreviousAppOrHome();
            mPendingLaunchPage = "index";
            mPendingForceCloseCurrent = !keepAlive;
        }
        wakeMainLooper();
        return true;
    }
    return false;
}

void RuntimeHost::consumeSessionNavFlags(RuntimeHost::JsSession *s,
                                   std::string &outLaunchApp,
                                   std::string &outLaunchPage,
                                   bool &outWantClose,
                                   bool &outWantExit) {
    outLaunchApp.clear();
    outLaunchPage.clear();
    outWantClose = false;
    outWantExit = false;
    if (!s || !s->ctx || !s->domBridge || !s->domBridge->consumePendingNavFlag()) return;
    JSContext *ctx = s->ctx;
    JSValue global = JS_GetGlobalObject(ctx);

    JSValue req = JS_GetPropertyStr(ctx, global, "__of_pending_launch");
    if (JS_IsObject(req)) {
        JS_SetPropertyStr(ctx, global, "__of_pending_launch", JS_UNDEFINED);
        JSValue av = JS_GetPropertyStr(ctx, req, "appId");
        JSValue pv = JS_GetPropertyStr(ctx, req, "page");
        const char *as = JS_IsString(av) ? JS_ToCString(ctx, av) : nullptr;
        const char *ps = JS_IsString(pv) ? JS_ToCString(ctx, pv) : nullptr;
        if (as) {
            outLaunchApp = as;
            JS_FreeCString(ctx, as);
        }
        outLaunchPage = ps ? ps : "index";
        if (ps) JS_FreeCString(ctx, ps);
        JS_FreeValue(ctx, av);
        JS_FreeValue(ctx, pv);
    }
    JS_FreeValue(ctx, req);

    JSValue cl = JS_GetPropertyStr(ctx, global, "__of_pending_close");
    outWantClose = JS_ToBool(ctx, cl) > 0;
    if (outWantClose) {
        JS_SetPropertyStr(ctx, global, "__of_pending_close", JS_FALSE);
    }
    JS_FreeValue(ctx, cl);

    JSValue ex = JS_GetPropertyStr(ctx, global, "__of_pending_exit");
    outWantExit = JS_ToBool(ctx, ex) > 0;
    if (outWantExit) {
        JS_SetPropertyStr(ctx, global, "__of_pending_exit", JS_FALSE);
    }
    JS_FreeValue(ctx, ex);
    JS_FreeValue(ctx, global);
}

void RuntimeHost::checkPendingNavigation() {
    std::string pendingApp, pendingPage;
    bool wakeScreen = false;
    bool forceClose = false;
    bool recordBackStack = true;
    bool pendingBack = false;
    std::vector<std::pair<std::string, bool>> pendingCloses;
    {
        std::lock_guard<std::mutex> lk(mControlMutex);
        pendingBack = mPendingBackKey;
        mPendingBackKey = false;
        if (!mPendingCloseApps.empty()) {
            pendingCloses.swap(mPendingCloseApps);
        }
        if (!mPendingLaunchApp.empty()) {
            pendingApp = std::move(mPendingLaunchApp);
            pendingPage = std::move(mPendingLaunchPage);
            wakeScreen = mWakeScreenOnLaunch;
            forceClose = mPendingForceCloseCurrent;
            mPendingLaunchApp.clear();
            mPendingLaunchPage.clear();
            mWakeScreenOnLaunch = false;
            mPendingForceCloseCurrent = false;
        }
    }
    if (pendingBack) {
        mAutoIntentChainDepth = 0;
        if (mWindow.isIntentChooserActive()) {
            mWindow.closeIntentChooser(/*invokeCancel=*/true);
            mWindow.markDirty();
            return;
        }
        if (mWindow.isImeActive()) {
            mWindow.closeIme("", true);
            return;
        }
#if !defined(OF_DISPLAY_SHM_PROXY)
        if (mSession && mSession->isStockSidecarProxy) {
            if (mStockCoord.sidecar()) {
                (void)mStockCoord.sidecar()->sendNavigateBack();
            } else {
                launchApp(popPreviousAppOrHome(), "index", /*forceCloseCurrent=*/true, /*recordBackStack=*/false);
            }
            return;
        }
        if (mSession && mSession->subEngine) {
            if (!mSession->subEngine->sendNavigateBack()) {
                launchApp(popPreviousAppOrHome(), "index", /*forceCloseCurrent=*/true, /*recordBackStack=*/false);
            }
            return;
        }
#endif
        if (auto *dom = activeDom()) {
            if (dom->dispatchNavigateBack()) {
                drainJobs();
                mWindow.markDirty();
                return;
            }
        }
        if (mIsSubEngine) {
            if (mSession && mSession->domBridge) {
                mSession->domBridge->flushKvStoreNow();
            }
#if defined(OF_DISPLAY_SHM_PROXY)
            if (auto *shm = mWindow.shmProxyBackend()) {
                shm->sendNavRequest("", "index", true);
            }
#endif
            g_quitSignal = 1;
            return;
        }
        if (!mCurrentAppId.empty() && mCurrentAppId != mHomeAppId) {
            if (!mProfile.topPanelAppId.empty() && mCurrentAppId == mProfile.topPanelAppId &&
                (!activeDom() || activeDom()->activePageName().empty() || activeDom()->activePageName() == "index") &&
                !(mBackend && mBackend->isScreenOff())) {
                startAutoCloseTopPanel();
                return;
            }
            launchApp(popPreviousAppOrHome(), "index", /*forceCloseCurrent=*/false, /*recordBackStack=*/false);
            return;
        }
    }

    // Harvest pending JS navigation flags from background sessions (e.g. resident HOME handling physical Home key)
    for (const auto &bg : mBackgroundSessions) {
        if (!bg || !bg->ctx) continue;
        std::string bgLaunchApp, bgLaunchPage;
        bool bgWantClose = false, bgWantExit = false;
        consumeSessionNavFlags(bg.get(), bgLaunchApp, bgLaunchPage, bgWantClose, bgWantExit);
        if (bgWantExit && bg->appId != mHomeAppId) {
            eraseFromBackStack(bg->appId);
        }
        if (bgWantClose && bg->appId != mHomeAppId) {
            eraseFromBackStack(bg->appId);
            if (!isAppPlayingAudio(bg->appId)) {
                pendingCloses.emplace_back(bg->appId, true);
            }
        }
        if (!bgLaunchApp.empty() && (pendingApp.empty() || bg->appId == mHomeAppId)) {
            pendingApp = std::move(bgLaunchApp);
            pendingPage = std::move(bgLaunchPage);
        }
    }

    // Harvest pending JS navigation flags from foreground session
    if (mSession && mSession->ctx) {
        std::string fgLaunchApp, fgLaunchPage;
        bool fgWantClose = false, fgWantExit = false;
        consumeSessionNavFlags(mSession.get(), fgLaunchApp, fgLaunchPage, fgWantClose, fgWantExit);
        if (!fgLaunchApp.empty()) {
            if (pendingApp.empty()) {
                pendingApp = std::move(fgLaunchApp);
                pendingPage = std::move(fgLaunchPage);
                if (fgWantClose && mCurrentAppId != mHomeAppId && !isAppPlayingAudio(mCurrentAppId)) {
                    forceClose = true;
                }
                if (fgWantClose || fgWantExit) {
                    recordBackStack = false;
                }
            }
        } else if ((fgWantClose || fgWantExit) && mCurrentAppId != mHomeAppId) {
            if (pendingApp.empty()) {
                pendingApp = popPreviousAppOrHome();
                pendingPage = "index";
                forceClose = fgWantClose && !isAppPlayingAudio(mCurrentAppId);
                recordBackStack = false;
            }
        }
    }

    for (const auto &clItem : pendingCloses) {
        const std::string &cid = clItem.first;
        bool cforce = clItem.second;
        if (cid.empty() || cid == mHomeAppId) continue;
        eraseFromBackStack(cid);
        if (mSession && mSession->appId == cid) {
            if (pendingApp.empty()) {
                pendingApp = popPreviousAppOrHome();
                pendingPage = "index";
                recordBackStack = false;
            }
            if (pendingApp != cid) {
                if (cforce && !isProtectedResidentApp(cid)) {
                    if (mSession->hasActiveServices) {
                        closeUiPagesKeepServices(mSession.get());
                        mSession->lastActiveMs = monotonicNowMs();
                        mBackgroundSessions.push_back(std::move(mSession));
                        pruneBackgroundSessions();
                    } else {
                        destroySession(std::move(mSession));
                    }
                } else {
                    suspendCurrentSession();
                }
                mRt = nullptr;
                mCtx = nullptr;
                mCurrentAppId.clear();
                JQuick::setTopApp("");
            }
        } else {
            stopAppById(cid);
        }
    }
    if (!pendingApp.empty()) {
        if (mIsSubEngine && pendingApp != mCurrentAppId) {
            if (mSession && mSession->domBridge) {
                mSession->domBridge->flushKvStoreNow();
            }
            std::string targetApp = (pendingApp == "__host_home__") ? std::string("") : pendingApp;
#if defined(OF_DISPLAY_SHM_PROXY)
            if (auto *shm = mWindow.shmProxyBackend()) {
                shm->sendNavRequest(targetApp, pendingPage, forceClose);
            }
#endif
            if (forceClose || targetApp.empty()) {
                g_quitSignal = 1;
            }
            return;
        }
        if (!canResolveLaunchTarget(pendingApp, pendingPage)) {
            fprintf(stderr, "[OpenFalcon] Pending launch target not found: %s\n", pendingApp.c_str());
            showMissingAppToastThrottled(resolveAppAlias(pendingApp));
            return;
        }
        if (wakeScreen && mBackend && mBackend->isScreenOff()) {
            mBackend->setScreenOff(false);
        }
        launchApp(pendingApp, pendingPage, forceClose, recordBackStack);
        return;
    }
}

void RuntimeHost::suspendCurrentSession() {
    if (!mSession) return;
#if !defined(OF_DISPLAY_SHM_PROXY)
    if (mSession->isStockSidecarProxy) {
        if (mWindow.isImeActive()) mWindow.closeIme("", false);
        if (mBackend) mBackend->onSessionClosing(mSession->domBridge.get(), mSession->appId);
        if (mSession->domBridge) mSession->domBridge->setForeground(false);
        if (mStockCoord.sidecar()) {
            mStockCoord.sidecar()->sendLifecycleShow(false);
            mStockCoord.markHiddenIfNeeded(monotonicNowMs());
        }
        {
            std::lock_guard<std::mutex> lk(mControlMutex);
            mActiveSubEnginePid = 0;
            mActiveSubEngineSockPath.clear();
        }
        if (mSession->stockSidecarDestroyed) {
            destroySession(std::move(mSession), /*skipRemoteClose=*/true);
            mRt = nullptr;
            mCtx = nullptr;
            return;
        }
        mSession->lastActiveMs = monotonicNowMs();
        mBackgroundSessions.push_back(std::move(mSession));
        mRt = nullptr;
        mCtx = nullptr;
        pruneBackgroundSessions();
        scheduleDeferredLaunchCleanup();
        return;
    }
    if (mSession->subEngine) {
        const bool isHeavySub =
            (mSession->subEngine->kind() == SubEngineKind::FlutterV1 ||
             mSession->subEngine->kind() == SubEngineKind::NativeGameV1);
        if (mWindow.isImeActive()) mWindow.closeIme("", false);
        if (mBackend) mBackend->onSessionClosing(mSession->domBridge.get(), mSession->appId);
        if (mSession->domBridge) mSession->domBridge->setForeground(false);
        mSession->subEngine->sendLifecycleShow(false);
        {
            std::lock_guard<std::mutex> lk(mControlMutex);
            mActiveSubEnginePid = 0;
            mActiveSubEngineSockPath.clear();
        }
        if (isHeavySub) {
            evictIdleUnpinnedHeavySubEngines();
            if (!isSessionPinnedFromEviction(mSession->appId)) {
                const long memAvailKb = readMemAvailableKB();
                const bool lowMem = (memAvailKb >= 0 && memAvailKb < 220 * 1024);
                if (lowMem || mProfile.memory.maxIdleBackgroundApps <= 1) {
                    fprintf(stderr,
                            "[OpenFalcon] Evicting idle heavy sub-engine session '%s' on suspend (MemAvailable=%ld KB)\n",
                            mSession->appId.c_str(), memAvailKb);
                    destroySession(std::move(mSession));
                    mRt = nullptr;
                    mCtx = nullptr;
                    syncImeCaptureState();
                    scheduleDeferredLaunchCleanup();
                    return;
                }
            }
        }
        mSession->lastActiveMs = monotonicNowMs();
        mBackgroundSessions.push_back(std::move(mSession));
        mRt = nullptr;
        mCtx = nullptr;
        syncImeCaptureState();
        pruneBackgroundSessions();
        scheduleDeferredLaunchCleanup();
        return;
    }
#endif
    const bool keepServiceOnly = (!mSession->domBridge || !mSession->domBridge->activeRoot() || mSession->bootFailed)
                                 && mSession->hasActiveServices;
    if ((!mSession->domBridge || !mSession->domBridge->activeRoot() || mSession->bootFailed) && !keepServiceOnly) {
        fprintf(stderr, "[OpenFalcon] Not suspending broken/unmounted session '%s'\n",
                mSession->appId.c_str());
        destroySession(std::move(mSession));
        mRt = nullptr;
        mCtx = nullptr;
        return;
    }
    if (mWindow.isImeActive()) mWindow.closeIme("", false);
    if (mBackend) mBackend->onSessionClosing(mSession->domBridge.get(), mSession->appId);
    if (mSession->domBridge && !keepServiceOnly) {
        if (!mProfile.topPanelAppId.empty() && mSession->appId == mProfile.topPanelAppId &&
            mSession->ctx && mSession->domBridge->activePageName() != "index") {
            withSessionLooperScope(mSession.get(), [&]() {
                const char *resetJs = "$falcon.redirectTo('index');";
                JSValue r = JS_Eval(mSession->ctx, resetJs, strlen(resetJs), "<reset_sysui>", JS_EVAL_TYPE_GLOBAL);
                JS_FreeValue(mSession->ctx, r);
                drainRuntimeJobs(mSession->rt);
            });
        }
        mSession->domBridge->clearActivePressImmediate();
        mSession->domBridge->setForeground(false);
        mSession->domBridge->dispatchLifecycleAppShow(false);
        mSession->domBridge->flushKvStoreNow();
    }
    if (!mSession->appId.empty() && !keepServiceOnly) {
        JQuick::notifyAppLifecycle(JQuick::LifecycleOnHide, mSession->appId);
    }
    drainRuntimeJobs(mSession->rt);
    if (mSession->rt) JS_RunGC(mSession->rt);
    mSession->lastActiveMs = monotonicNowMs();
    mSession->backgroundSinceMs = mSession->lastActiveMs;
    mBackgroundSessions.push_back(std::move(mSession));
    mRt = nullptr;
    mCtx = nullptr;
    pruneBackgroundSessions();
    scheduleDeferredLaunchCleanup();
}

bool RuntimeHost::isVideoProxyOwnerPinned(const std::string &id) const {
    if (id.empty() || mLastNativePluginAppId.empty() || id != mLastNativePluginAppId) return false;
    if (mCurrentAppId == "openfalcon-video" || isStockVideoPlayerAppId(mCurrentAppId)) return true;
    for (const auto &b : mAppBackStack) {
        if (b == "openfalcon-video" || isStockVideoPlayerAppId(b)) return true;
    }
    return false;
}

bool RuntimeHost::isSessionPinnedFromEviction(const std::string &id) const {
    if (id.empty()) return false;
    if (isProtectedResidentApp(id)) return true;
    if (isAppPlayingAudio(id)) return true;
    if (isVideoProxyOwnerPinned(id)) return true;
    return std::find(mAppBackStack.begin(), mAppBackStack.end(), id) != mAppBackStack.end();
}

void RuntimeHost::evictIdleUnpinnedHeavySubEngines() {
#if !defined(OF_DISPLAY_SHM_PROXY)
    const long availKb = readMemAvailableKB();
    const bool criticalOom = (availKb > 0 && availKb < 140 * 1024);
    for (size_t i = 0; i < mBackgroundSessions.size();) {
        const auto &bg = mBackgroundSessions[i];
        if (bg && bg->subEngine &&
            (bg->subEngine->kind() == SubEngineKind::FlutterV1 ||
             bg->subEngine->kind() == SubEngineKind::NativeGameV1) &&
            !isSessionPinnedFromEviction(bg->appId) &&
            (criticalOom || !isUserKeepAlivePinned(bg->appId))) {
            fprintf(stderr, "[OpenFalcon] Reclaiming idle background sub-engine '%s'\n",
                    bg->appId.c_str());
            auto victim = std::move(mBackgroundSessions[i]);
            mBackgroundSessions.erase(mBackgroundSessions.begin() + static_cast<std::ptrdiff_t>(i));
            destroySession(std::move(victim));
            continue;
        }
        ++i;
    }
#endif
}

void RuntimeHost::pruneBackgroundSessions() {
#if !defined(OF_DISPLAY_SHM_PROXY)
    const long memAvailKb = readMemAvailableKB();
    if ((memAvailKb >= 0 && memAvailKb < 220 * 1024) || mProfile.memory.maxIdleBackgroundApps <= 1) {
        evictIdleUnpinnedHeavySubEngines();
    }
    (void)mStockCoord.evaluateAndMaybeHibernate(
        mProfile, monotonicNowMs(), /*heavySubEngineLaunching=*/false, makeStockSidecarDeps());
#endif
    const size_t kMaxIdleMiniApps = mProfile.memory.maxIdleBackgroundApps;
    for (;;) {
        size_t idleCount = 0;
        size_t oldestPureJsIdx = mBackgroundSessions.size();
        size_t oldestAnyIdx = mBackgroundSessions.size();
        for (size_t i = 0; i < mBackgroundSessions.size(); ++i) {
            const auto &s = mBackgroundSessions[i];
            if (!s) continue;
            if (isProtectedResidentApp(s->appId)) continue;
            if (isVideoProxyOwnerPinned(s->appId)) continue;
            if (std::find(mAppBackStack.begin(), mAppBackStack.end(), s->appId) != mAppBackStack.end()) {
                continue;
            }
            const bool hasMountedUi = s->domBridge && (s->domBridge->activeRoot() != nullptr);
            if (s->hasActiveServices && !hasMountedUi) continue;
            if (isAppPlayingAudio(s->appId)) continue;
            if (isUserKeepAlivePinned(s->appId)) continue;
            ++idleCount;
            if (oldestAnyIdx == mBackgroundSessions.size()) {
                oldestAnyIdx = i;
            }
            if (!s->hasNativeJsapi && !s->hasActiveServices && oldestPureJsIdx == mBackgroundSessions.size()) {
                oldestPureJsIdx = i;
            }
        }
        size_t oldestIdleIdx = (oldestPureJsIdx < mBackgroundSessions.size())
                                   ? oldestPureJsIdx
                                   : oldestAnyIdx;
        if (idleCount <= kMaxIdleMiniApps || oldestIdleIdx >= mBackgroundSessions.size()) {
            break;
        }
        if (mBackgroundSessions[oldestIdleIdx]->hasActiveServices) {
            JsSession *svcSess = mBackgroundSessions[oldestIdleIdx].get();
            eraseFromBackStack(svcSess->appId);
            fprintf(stderr, "[OpenFalcon] Unmounting idle background UI of service session '%s'\n",
                    svcSess->appId.c_str());
            closeUiPagesKeepServices(svcSess);
            if (isLiveSession(svcSess) && svcSess->domBridge && svcSess->domBridge->activeRoot() != nullptr) {
                svcSess->domBridge->setActiveRoot(0);
            }
            continue;
        }
        auto evicted = std::move(mBackgroundSessions[oldestIdleIdx]);
        mBackgroundSessions.erase(mBackgroundSessions.begin() + static_cast<std::ptrdiff_t>(oldestIdleIdx));
        eraseFromBackStack(evicted->appId);
        fprintf(stderr, "[OpenFalcon] Evicting idle background session '%s'\n", evicted->appId.c_str());
        destroySession(std::move(evicted));
    }

    for (;;) {
        const long totalRamKb = readMemTotalKB();
        const bool ultraLowRamDevice = (totalRamKb > 0 && totalRamKb < 256 * 1024);
        const long lowMemThreshKb = ultraLowRamDevice ? (32 * 1024) : (180 * 1024);
        const long critMemThreshKb = ultraLowRamDevice ? (18 * 1024) : (130 * 1024);
        const long nowAvailKb = readMemAvailableKB();
        const bool lowMem = (nowAvailKb > 0 && nowAvailKb < lowMemThreshKb);
        const bool criticalLowMem = (nowAvailKb > 0 && nowAvailKb < critMemThreshKb);
        const size_t pinnedCount = listUserKeepAlivePinned().size();
        const bool tooManyBg = (mBackgroundSessions.size() > kMaxIdleMiniApps + 3 + pinnedCount);
        if (!lowMem && !tooManyBg) break;

        size_t victimIdx = mBackgroundSessions.size();
        bool reclaimedPinned = false;
        for (size_t i = 0; i < mBackgroundSessions.size(); ++i) {
            const auto &s = mBackgroundSessions[i];
            if (!s) continue;
            if (isProtectedResidentApp(s->appId)) continue;
            if (isVideoProxyOwnerPinned(s->appId)) continue;
            if (!mHomeAppId.empty() && s->appId == mHomeAppId) continue;
            if (isAppPlayingAudio(s->appId)) continue;
            if (isUserKeepAlivePinned(s->appId)) continue;
            if (!mAppBackStack.empty() && s->appId == mAppBackStack.back()) continue;
            const bool hasMountedUi = s->domBridge && (s->domBridge->activeRoot() != nullptr);
            if (s->hasActiveServices && !hasMountedUi) continue;
            victimIdx = i;
            break;
        }
        if (victimIdx >= mBackgroundSessions.size() && criticalLowMem) {
            for (size_t i = 0; i < mBackgroundSessions.size(); ++i) {
                const auto &s = mBackgroundSessions[i];
                if (!s) continue;
                if (isProtectedResidentApp(s->appId)) continue;
                if (isVideoProxyOwnerPinned(s->appId)) continue;
                if (!mHomeAppId.empty() && s->appId == mHomeAppId) continue;
                if (isAppPlayingAudio(s->appId)) continue;
                if (!mAppBackStack.empty() && s->appId == mAppBackStack.back()) continue;
                const bool hasMountedUi = s->domBridge && (s->domBridge->activeRoot() != nullptr);
                if (s->hasActiveServices && !hasMountedUi) continue;
                victimIdx = i;
                reclaimedPinned = true;
                break;
            }
        }
        if (victimIdx >= mBackgroundSessions.size()) break;

        if (mBackgroundSessions[victimIdx]->hasActiveServices) {
            JsSession *svcSess = mBackgroundSessions[victimIdx].get();
            fprintf(stderr,
                    "[OpenFalcon] Low-memory unmounting deep back-stack UI of service session '%s' (MemAvailable=%ld KB)\n",
                    svcSess->appId.c_str(), nowAvailKb);
            closeUiPagesKeepServices(svcSess);
            if (isLiveSession(svcSess) && svcSess->domBridge && svcSess->domBridge->activeRoot() != nullptr) {
                svcSess->domBridge->setActiveRoot(0);
            }
            continue;
        }
        auto victim = std::move(mBackgroundSessions[victimIdx]);
        mBackgroundSessions.erase(mBackgroundSessions.begin() + static_cast<std::ptrdiff_t>(victimIdx));
        if (reclaimedPinned) {
            fprintf(stderr,
                    "[OpenFalcon] Critical low-memory (<%ldMB) reclaiming pinned session '%s' (MemAvailable=%ld KB)\n",
                    critMemThreshKb / 1024, victim->appId.c_str(), nowAvailKb);
        } else {
            fprintf(stderr,
                    "[OpenFalcon] Evicting deep back-stack session '%s' (MemAvailable=%ld KB, preserving back-stack)\n",
                    victim->appId.c_str(), nowAvailKb);
        }
        destroySession(std::move(victim));
    }
}

void RuntimeHost::runGcAcrossAllSessions() {
    setCrashBreadcrumb(mCurrentAppId.c_str(), "gc");
    if (mRt) JS_RunGC(mRt);
    for (const auto &bg : mBackgroundSessions) {
        if (bg && bg->rt) JS_RunGC(bg->rt);
    }
}

void RuntimeHost::destroySession(std::unique_ptr<JsSession> s, bool skipRemoteClose) {
    if (!s) return;
    setCrashBreadcrumb(s->appId.c_str(), "destroy");
    if (mBackend) mBackend->onSessionClosing(s->domBridge.get(), s->appId);
    if (!s->appId.empty()) {
        mKeepScreenOnApps.erase(s->appId);
        updateKeepScreenOnState();
        if (mBackend) mBackend->stopAudioForApp(s->appId);
        openfalcon::AudioPlayerEngine::instance().stopForApp(s->appId);
        openfalcon::closeWebSocketsForApp(s->appId);
        openfalcon::MediaSessionManager::instance().clearSession(s->appId);
        openfalcon::vhalCleanupForSessionClosing(s->appId);
        cancelPendingIntentResultsForExitedApp(s->appId);
        openfalcon::IntentBroker::instance().onSessionDestroyed(s->appId);
        if (mLastNativePluginAppId == s->appId) {
            mLastNativePluginAppId.clear();
        }
        JQuick::notifyAppLifecycle(JQuick::LifecycleOnHide, s->appId);
        JQuick::notifyAppLifecycle(JQuick::LifecycleOnDestroy, s->appId);
    }
    terminateOrphanAppProcesses(s->workspaceDir);
    if (!s->appId.empty()) {
        openfalcon::forceReleasePluginMediaPipelinesForApp(s->appId);
    }
    (void)openfalcon::reapStrayInputGrabs("session_destroy");
    const bool usedExternalCMod = s->domBridge && s->domBridge->usedExternalCModule();
    if (s->domBridge) {
        s->domBridge->detachContext();
        s->domBridge.reset();
    }
#if !defined(OF_DISPLAY_SHM_PROXY)
    if (s->isStockSidecarProxy) {
        {
            std::lock_guard<std::mutex> lk(mControlMutex);
            if (mStockCoord.sidecar() && mActiveSubEnginePid == mStockCoord.sidecar()->pid()) {
                mActiveSubEnginePid = 0;
                mActiveSubEngineSockPath.clear();
            }
        }
        if (!skipRemoteClose && mStockCoord.sidecar() && !s->appId.empty() && s->appId != mProfile.stockHomeAppId) {
            if (!(mSession && mSession->isStockSidecarProxy)) {
                mStockCoord.noteBgStockClose(monotonicNowMs());
            }
            mStockCoord.sidecar()->sendCloseStockApp(s->appId, true);
        }
    }
    if (s->subEngine) {
        {
            std::lock_guard<std::mutex> lk(mControlMutex);
            if (mActiveSubEnginePid == s->subEngine->pid()) {
                mActiveSubEnginePid = 0;
                mActiveSubEngineSockPath.clear();
            }
        }
        s->subEngine->detachDomBeforeDestroy();
        s->subEngine->shutdown();
        s->subEngine.reset();
    }
#endif
    if (s->rtOpaque.mainLooper.get()) {
        s->rtOpaque.mainLooper->stop();
        s->rtOpaque.mainLooper->clearPendingTasks();
    }
    const bool hasExternalNativeRefs =
        s->hasNativeJsapi || (mProfile.quirks.useStockJsapiExport && usedExternalCMod);
    if (s->ctx) {
        openfalcon::cleanupPendingIntentPromisesForContext(s->ctx);
        openfalcon::cleanupServiceProxiesForContext(s->ctx);
        JQuick::pruneAriverContext(s->ctx);
        for (const std::string &sk : s->activeServices) {
            openfalcon::unregisterServiceKey(sk);
        }
        s->activeServices.clear();
        if (mCtx == s->ctx) mCtx = nullptr;
        if (hasExternalNativeRefs) {
            // Stock/native C++ singletons & worker threads (YWifiModule, YHttpManager,
            // YUserCenterManager, YLittlePManager) may retain raw (JSContext*, JSValue) pointers
            // briefly after close. Drop all heavy JS app/Vue/DOM globals and compact immediately,
            // then run a second delayed GC pass once in-flight worker tasks settle.
            JSValue g = JS_GetGlobalObject(s->ctx);
            for (const char *prop : {"$app", "$page", "$pages", "Vue", "$falcon",
                                     "__of_node_registry", "__of_vm_stack", "__of_global_styles",
                                     "__of_services", "__of_rt_state", "__of_cmod_cache", "__of_bridge",
                                     "document", "window"}) {
                JS_SetPropertyStr(s->ctx, g, prop, JS_UNDEFINED);
            }
            JS_FreeValue(s->ctx, g);
            if (mRt == s->rt) mRt = nullptr;
            if (s->rt) JS_RunGC(s->rt);
            s->keepContextShell = true;
            s->shellCompacted = false;
            s->reapAttempts = 0;
            s->nextReapMs = monotonicNowMs() + 1500;
            mRetiredSessions.push_back(std::move(s));
            mWindow.trimImageCache();
            trimProcessHeap();
            return;
        }
        JS_FreeContext(s->ctx);
        s->ctx = nullptr;
    }

    if (s->rt) {
        if (mRt == s->rt) mRt = nullptr;
        JS_RunGC(s->rt);
        if (QJS_CanFreeRuntime(s->rt) != 0) {
            JS_FreeRuntime(s->rt);
            s->rt = nullptr;
        } else {
            // Detached native plugin worker threads still hold JSValue callbacks;
            // retire session until worker threads complete and release their refs.
            s->reapAttempts = 0;
            s->nextReapMs = monotonicNowMs() + 1500;
            mRetiredSessions.push_back(std::move(s));
        }
    }
    mWindow.trimImageCache();
    trimProcessHeap();
}

int64_t RuntimeHost::reapRetiredSessions(bool shuttingDown) {
    int64_t now = monotonicNowMs();
    int64_t nextWakeMs = -1;
    bool freedAny = false;
    for (auto it = mRetiredSessions.begin(); it != mRetiredSessions.end(); ) {
        JsSession *s = it->get();
        if (s->rtOpaque.mainLooper.get()) {
            s->rtOpaque.mainLooper->clearPendingTasks();
        }
        if (!s->rt) {
            it = mRetiredSessions.erase(it);
            continue;
        }
        if (s->keepContextShell) {
            if (shuttingDown) {
                (void)it->release();
                it = mRetiredSessions.erase(it);
                continue;
            }
            if (!s->shellCompacted && now >= s->nextReapMs) {
                JS_RunGC(s->rt);
                s->shellCompacted = true;
                s->reapAttempts = 99;
                s->nextReapMs = INT64_MAX;
                freedAny = true;
            }
            if (!s->shellCompacted) {
                int64_t waitMs = std::max<int64_t>(50, s->nextReapMs - now);
                if (nextWakeMs < 0 || waitMs < nextWakeMs) nextWakeMs = waitMs;
            }
            ++it;
            continue;
        }
        if (shuttingDown || (s->reapAttempts < 3 && now >= s->nextReapMs)) {
            JS_RunGC(s->rt);
            freedAny = true;
            if (QJS_CanFreeRuntime(s->rt) != 0) {
                JS_FreeRuntime(s->rt);
                s->rt = nullptr;
                it = mRetiredSessions.erase(it);
                continue;
            }
            if (shuttingDown) {
                // Leave process exit to OS cleanup rather than tripping GC assert
                (void)it->release();
                it = mRetiredSessions.erase(it);
                continue;
            }
            ++s->reapAttempts;
            if (s->reapAttempts < 3) {
                s->nextReapMs = now + static_cast<int64_t>(s->reapAttempts) * 2000;
            }
        }
        if (s->reapAttempts < 3) {
            int64_t waitMs = std::max<int64_t>(50, s->nextReapMs - now);
            if (nextWakeMs < 0 || waitMs < nextWakeMs) nextWakeMs = waitMs;
        }
        ++it;
    }

    if (!shuttingDown) {
        const size_t maxCompactedShells =
            (openfalcon::runtimeDeviceTier(mProfile) == "lite" ||
             mProfile.memory.maxIdleBackgroundApps <= 4) ? 2 : 8;
        size_t compactedCount = 0;
        for (const auto &rs : mRetiredSessions) {
            if (rs && rs->keepContextShell && rs->shellCompacted) {
                ++compactedCount;
            }
        }
        for (auto it = mRetiredSessions.begin();
             compactedCount > maxCompactedShells && it != mRetiredSessions.end(); ) {
            JsSession *s = it->get();
            if (!s || !s->keepContextShell || !s->shellCompacted) {
                ++it;
                continue;
            }
            --compactedCount;
            freedAny = true;
            if (s->ctx) {
                JQuick::pruneAriverContext(s->ctx);
                JS_FreeContext(s->ctx);
                s->ctx = nullptr;
            }
            if (s->rt) {
                JS_RunGC(s->rt);
                if (QJS_CanFreeRuntime(s->rt) != 0) {
                    JS_FreeRuntime(s->rt);
                    s->rt = nullptr;
                    it = mRetiredSessions.erase(it);
                    continue;
                }
                // Native singleton still holds a live JSValue ref; context is freed, keep tiny rt shell
                s->keepContextShell = false;
                s->reapAttempts = 99;
                s->nextReapMs = INT64_MAX;
            }
            ++it;
        }
        if (freedAny) {
            trimProcessHeap();
        }
    }
    return nextWakeMs;
}

bool RuntimeHost::isSystemCoreHelperLib(const std::string &fn) {
    static const char *const kSkipPrefixes[] = {
        "libc.so", "libm.so", "libdl.so", "libpthread.so", "librt.so",
        "libstdc++.so", "libgcc_s.so", "libcurl.so", "libsqlite3.so", "libz.so"
    };
    for (const char *pfx : kSkipPrefixes) {
        if (fn.rfind(pfx, 0) == 0) return true;
    }
    return false;
}

bool RuntimeHost::loadAppNativeLibraries(const std::string &libsDir,
                            std::vector<std::string> *outLoaded,
                            std::vector<std::string> *outFailed,
                            std::vector<FailedPluginDiag> *outFailedDiags) {
    std::vector<std::string> searchDirs;
#if defined(__aarch64__)
    {
        std::string platStem = mProfile.platformId;
        if (platStem.size() > 9 && platStem.compare(platStem.size() - 9, 9, "_platform") == 0) {
            platStem.erase(platStem.size() - 9);
        }
        if (!platStem.empty()) {
            searchDirs.push_back(libsDir + "/arm64-" + platStem);
        }
    }
    searchDirs.push_back(libsDir + "/arm64");
    searchDirs.push_back(libsDir + "/arm64-v8a");
    if (DIR *ld = opendir(libsDir.c_str())) {
        std::vector<std::string> extraArmDirs;
        struct dirent *ent;
        while ((ent = readdir(ld)) != nullptr) {
            std::string dn = ent->d_name;
            if (dn.rfind("arm64-", 0) == 0 && dn != "arm64-v8a") {
                std::string full = libsDir + "/" + dn;
                if (std::find(searchDirs.begin(), searchDirs.end(), full) == searchDirs.end()) {
                    extraArmDirs.push_back(full);
                }
            }
        }
        closedir(ld);
        std::sort(extraArmDirs.begin(), extraArmDirs.end());
        searchDirs.insert(searchDirs.end(), extraArmDirs.begin(), extraArmDirs.end());
    }
#elif defined(__arm__)
    searchDirs.push_back(libsDir + "/armeabi-v7a");
    searchDirs.push_back(libsDir + "/arm");
    searchDirs.push_back(libsDir + "/armeabi");
#elif defined(__x86_64__)
    searchDirs.push_back(libsDir + "/x86_64");
#endif
    searchDirs.push_back(libsDir);

    std::set<std::string> seenBasenames;
    std::vector<std::string> helperLibs;
    std::vector<std::string> jsapiPlugins;

    for (const auto &dirPath : searchDirs) {
        DIR *d = opendir(dirPath.c_str());
        if (!d) continue;
        std::vector<std::string> dirEntries;
        struct dirent *ent;
        while ((ent = readdir(d)) != nullptr) {
            std::string fn = ent->d_name;
            if (fn.size() <= 3 || fn.find(".so") == std::string::npos) continue;
            dirEntries.push_back(fn);
        }
        closedir(d);
        std::sort(dirEntries.begin(), dirEntries.end());

        for (const auto &fn : dirEntries) {
            if (!seenBasenames.insert(fn).second) continue;
            std::string fullPath = dirPath + "/" + fn;
            if (fn.rfind("libjsapi_", 0) == 0) {
                jsapiPlugins.push_back(fullPath);
            } else if (!isSystemCoreHelperLib(fn)) {
                helperLibs.push_back(fullPath);
            }
        }
    }

    // Preload libcurl with RTLD_GLOBAL for plugins built without DT_NEEDED: libcurl.so.4
    // (avoid RTLD_GLOBAL on libsqlite3 so bundled app libsqlite3.so versions don't interpose).
    if (!jsapiPlugins.empty()) {
        static std::once_flag sSysDepsOnce;
        std::call_once(sSysDepsOnce, []() {
            dlopen("libcurl.so.4", RTLD_LAZY | RTLD_GLOBAL);
        });
    }

    // Load libjsapi_*.so plugins first so system libraries (libcurl.so.4, libsqlite3.so.0)
    // satisfy DT_NEEDED cleanly without RTLD_GLOBAL symbol interposition across apps.
    bool loadedAnyPlugin = false;
    std::vector<std::string> failedPlugins;
    std::unordered_map<std::string, std::string> lastErrors;
    auto baseOf = [](const std::string &p) -> std::string {
        size_t sl = p.rfind('/');
        return (sl == std::string::npos) ? p : p.substr(sl + 1);
    };
    for (const auto &pl : jsapiPlugins) {
        std::string err;
        if (JQuick::loadNativeJsapiPlugin(pl.c_str(), &err)) {
            openfalcon::installPluginMediaHooks(pl);
            loadedAnyPlugin = true;
            if (outLoaded) outLoaded->push_back(baseOf(pl));
        } else {
            lastErrors[pl] = err;
            failedPlugins.push_back(pl);
        }
    }

    std::vector<std::string> finalFailed = failedPlugins;
    if (!finalFailed.empty()) {
        const std::vector<std::string> extraDirs = resolveExtraLibsDirs();
        if (!extraDirs.empty() || ::access("/oem/YoudaoDictPen/output/libs", F_OK) == 0) {
            std::vector<std::string> retriedFailed;
            for (const auto &pl : finalFailed) {
                FailedPluginDiag diag = inspectFailedPluginElf(pl, "", "");
                for (const auto &dep : diag.dtNeeded) {
                    if (isSystemCoreHelperLib(dep) || dep.find('/') != std::string::npos) continue;
                    std::vector<std::string> depCandidates;
                    depCandidates.reserve(extraDirs.size() + 1);
                    for (const auto &d : extraDirs) {
                        depCandidates.push_back(d + "/" + dep);
                    }
                    depCandidates.push_back("/oem/YoudaoDictPen/output/libs/" + dep);
                    std::string candDep = findFirstExisting(depCandidates);
                    if (!candDep.empty()) {
                        (void)dlopen(candDep.c_str(), RTLD_LAZY | RTLD_LOCAL);
                    }
                }
                std::string err;
                if (JQuick::loadNativeJsapiPlugin(pl.c_str(), &err)) {
                    openfalcon::installPluginMediaHooks(pl);
                    loadedAnyPlugin = true;
                    if (outLoaded) outLoaded->push_back(baseOf(pl));
                } else {
                    lastErrors[pl] = err;
                    retriedFailed.push_back(pl);
                }
            }
            finalFailed = std::move(retriedFailed);
        }
    }
    if (!finalFailed.empty() && !helperLibs.empty()) {
        std::vector<std::string> baseFailed = std::move(finalFailed);
        // Load bundled helper SONAMEs with RTLD_LOCAL first so DT_NEEDED resolves via SONAME
        // without exposing conflicting C++ template symbols (e.g. RapidJSON) into RTLD_GLOBAL.
        for (const auto &hl : helperLibs) {
            if (!dlopen(hl.c_str(), RTLD_LAZY | RTLD_LOCAL)) {
                fprintf(stderr, "[OpenFalcon] Helper lib note (%s): %s\n", hl.c_str(), dlerror());
            }
        }
        std::vector<std::string> stillFailed;
        for (const auto &pl : baseFailed) {
            std::string err;
            if (JQuick::loadNativeJsapiPlugin(pl.c_str(), &err)) {
                openfalcon::installPluginMediaHooks(pl);
                loadedAnyPlugin = true;
                if (outLoaded) outLoaded->push_back(baseOf(pl));
            } else {
                lastErrors[pl] = err;
                stillFailed.push_back(pl);
            }
        }
        finalFailed.clear();
        if (!stillFailed.empty()) {
            for (const auto &hl : helperLibs) {
                (void)dlopen(hl.c_str(), RTLD_LAZY | RTLD_GLOBAL);
            }
            for (const auto &pl : stillFailed) {
                std::string err;
                if (JQuick::loadNativeJsapiPlugin(pl.c_str(), &err)) {
                    openfalcon::installPluginMediaHooks(pl);
                    loadedAnyPlugin = true;
                    if (outLoaded) outLoaded->push_back(baseOf(pl));
                } else {
                    lastErrors[pl] = err;
                    finalFailed.push_back(pl);
                }
            }
        }
    }
    if (outFailed) {
        for (const auto &pl : finalFailed) {
            outFailed->push_back(baseOf(pl));
        }
    }
    if (outFailedDiags) {
        for (const auto &pl : finalFailed) {
            outFailedDiags->push_back(
                inspectFailedPluginElf(pl, lastErrors[pl], mProfile.shortModel));
        }
    }
    return loadedAnyPlugin;
}

void RuntimeHost::updateLastLaunchSnapshot() {
    LastLaunchSnapshot snap;
    if (mSession) {
        snap.appId = mSession->appId;
        snap.bootFailed = mSession->bootFailed;
        snap.guardReason = mSession->guardReason;
        snap.loadedPlugins = mSession->loadedPlugins;
        for (const auto &fd : mSession->failedPluginDiags) {
            snap.failedPluginReasons.push_back(fd.summary);
        }
    }
    std::lock_guard<std::mutex> lk(mControlMutex);
    mLastLaunchSnapshot = std::move(snap);
}

char *RuntimeHost::moduleNormalize(JSContext *ctx, const char *base_name, const char *name, void * /*opaque*/) {
    if (!name || !name[0]) return js_strdup(ctx, "");
    // Bare module specifiers ('bridge', 'global', 'pstore_license', 'wifi', etc.) stay untouched!
    if (name[0] != '.' && name[0] != '/') {
        return js_strdup(ctx, name);
    }

    std::string baseDir;
    if (base_name && base_name[0] != '<') {
        std::string bn(base_name);
        size_t sl = bn.rfind('/');
        if (sl != std::string::npos) baseDir = bn.substr(0, sl);
    }

    std::string combined = (name[0] == '/') ? std::string(name + 1)
                         : (baseDir.empty() ? std::string(name) : (baseDir + "/" + name));

    // Canonicalize '.' and '..' segments so normalized name matches .js.bin internal module_name!
    std::vector<std::string> parts;
    size_t pos = 0;
    while (pos <= combined.size()) {
        size_t sl = combined.find('/', pos);
        std::string seg = (sl == std::string::npos) ? combined.substr(pos) : combined.substr(pos, sl - pos);
        if (seg == "..") {
            if (!parts.empty()) parts.pop_back();
        } else if (!seg.empty() && seg != ".") {
            parts.push_back(seg);
        }
        if (sl == std::string::npos) break;
        pos = sl + 1;
    }

    std::string norm;
    for (size_t i = 0; i < parts.size(); ++i) {
        if (i > 0) norm.push_back('/');
        norm += parts[i];
    }
    return js_strdup(ctx, norm.c_str());
}

JSModuleDef *RuntimeHost::moduleLoader(JSContext *ctx, const char *module_name, void *opaque) {
    auto *self = static_cast<RuntimeHost *>(opaque);
    openfalcon::DomBridge *dom = openfalcon::DomBridge::fromContext(ctx);
    if (dom && module_name) {
        if (auto cmod = dom->findCModuleLoader(module_name)) {
            if (dom->isExternalCModuleLoader(module_name, cmod)) {
                dom->markUsedExternalCModule();
            }
            return cmod(ctx, module_name);
        }
    }
    if (auto cmod = JQuick::findCModuleLoader(module_name)) {
        if (dom && module_name && dom->isExternalCModuleLoader(module_name, cmod)) {
            dom->markUsedExternalCModule();
        }
        return cmod(ctx, module_name);
    }

    if (module_name && strcmp(module_name, "events") == 0) {
        static const char kEventsModuleJs[] = R"JS(
export function EventEmitter() {
  this._events = Object.create(null);
}
EventEmitter.prototype.on = function(type, fn) {
  if (typeof fn !== "function") return this;
  (this._events[type] || (this._events[type] = [])).push(fn);
  return this;
};
EventEmitter.prototype.addListener = EventEmitter.prototype.on;
EventEmitter.prototype.once = function(type, fn) {
  if (typeof fn !== "function") return this;
  var self = this;
  function wrap() {
self.off(type, wrap);
fn.apply(this, arguments);
  }
  wrap._orig = fn;
  return this.on(type, wrap);
};
EventEmitter.prototype.off = function(type, fn) {
  var list = this._events[type];
  if (!list) return this;
  this._events[type] = list.filter(function(f) { return f !== fn && f._orig !== fn; });
  return this;
};
EventEmitter.prototype.removeListener = EventEmitter.prototype.off;
EventEmitter.prototype.removeAllListeners = function(type) {
  if (type === undefined) this._events = Object.create(null);
  else delete this._events[type];
  return this;
};
EventEmitter.prototype.listeners = function(type) {
  return (this._events[type] || []).slice();
};
EventEmitter.prototype.listenerCount = function(type) {
  return (this._events[type] || []).length;
};
EventEmitter.prototype.emit = function(type) {
  var list = this._events[type];
  if (!list || !list.length) return false;
  var args = Array.prototype.slice.call(arguments, 1);
  var snap = list.slice();
  for (var i = 0; i < snap.length; i++) snap[i].apply(this, args);
  return true;
};
export default EventEmitter;
)JS";
        JSValue funcVal = JS_Eval(ctx, kEventsModuleJs, sizeof(kEventsModuleJs) - 1,
                                  "events", JS_EVAL_TYPE_MODULE | JS_EVAL_FLAG_COMPILE_ONLY);
        if (JS_IsException(funcVal)) return nullptr;
        auto *m = static_cast<JSModuleDef *>(JS_VALUE_GET_PTR(funcVal));
        JS_FreeValue(ctx, funcVal);
        return m;
    }

    if (module_name && strcmp(module_name, "util") == 0) {
        static const char kUtilModuleJs[] = R"JS(
export function inherits(ctor, superCtor) {
  if (ctor && superCtor) {
ctor.super_ = superCtor;
Object.setPrototypeOf(ctor.prototype, superCtor.prototype);
  }
}
export function format(fmt) {
  var args = Array.prototype.slice.call(arguments, 1);
  if (typeof fmt !== "string") {
return Array.prototype.map.call(arguments, function(a) {
  return typeof a === "string" ? a : inspect(a);
}).join(" ");
  }
  var i = 0;
  var out = fmt.replace(/%[sdjifO%]/g, function(tok) {
if (tok === "%%") return "%";
if (i >= args.length) return tok;
var v = args[i++];
if (tok === "%s") return String(v);
if (tok === "%d" || tok === "%i") return String(parseInt(v, 10));
if (tok === "%f") return String(parseFloat(v));
try { return JSON.stringify(v); } catch (_) { return String(v); }
  });
  while (i < args.length) out += " " + inspect(args[i++]);
  return out;
}
export function inspect(v) {
  if (typeof v === "string") return JSON.stringify(v);
  if (v && typeof v === "object") {
try { return JSON.stringify(v); } catch (_) {}
  }
  return String(v);
}
export function promisify(fn) {
  return function() {
var args = Array.prototype.slice.call(arguments);
var self = this;
return new Promise(function(resolve, reject) {
  args.push(function(err, res) {
    if (err) reject(err);
    else resolve(res);
  });
  fn.apply(self, args);
});
  };
}
export default { inherits: inherits, format: format, inspect: inspect, promisify: promisify };
)JS";
        JSValue funcVal = JS_Eval(ctx, kUtilModuleJs, sizeof(kUtilModuleJs) - 1,
                                  "util", JS_EVAL_TYPE_MODULE | JS_EVAL_FLAG_COMPILE_ONLY);
        if (JS_IsException(funcVal)) return nullptr;
        auto *m = static_cast<JSModuleDef *>(JS_VALUE_GET_PTR(funcVal));
        JS_FreeValue(ctx, funcVal);
        return m;
    }

    std::string rel = module_name ? module_name : "";
    while (!rel.empty() && rel[0] == '/') rel.erase(0, 1);
    if (rel.rfind("./", 0) == 0) rel.erase(0, 2);

    std::string ws = JQuick::getWorkspace(ctx);
    if (ws.empty() && dom) ws = dom->workspaceDir();
    if (ws.empty()) ws = self->mCurrentWorkspace;
    std::string foundPath = findFirstExisting({
        ws + "/" + rel + ".bin",
        ws + "/" + rel,
        ws + "/" + rel + ".js.bin",
        ws + "/" + rel + ".js",
        ws + "/of_app/chunks/" + rel + ".bin",
        ws + "/of_app/chunks/" + rel,
        ws + "/of_app/chunks/" + rel + ".js.bin",
        ws + "/of_app/chunks/" + rel + ".js",
        ws + "/of_app/" + rel + ".bin",
        ws + "/of_app/" + rel,
    });

    if (foundPath.empty()) {
        const bool isBareSpec = (module_name && module_name[0] != '.' && module_name[0] != '/');
        if (openfalcon::isCompatAuditEnabled()) {
            openfalcon::recordCompatIssue(
                isBareSpec ? "missing_module" : "missing_relative_module",
                module_name ? module_name : "<null>",
                "workspace=" + ws,
                dom ? dom->appId() : self->mCurrentAppId);
            if (isBareSpec && openfalcon::isCompatAuditMockEnabled()) {
                std::string escName = jsonEscapeStr(module_name);
                std::string mockSrc =
                    "const __m = (typeof globalThis.__of_make_audit_mock_module === 'function') "
                    "? globalThis.__of_make_audit_mock_module(\"" + escName + "\") : {};\n"
                    "export default __m;\n";
                JSValue funcVal = JS_Eval(ctx, mockSrc.c_str(), mockSrc.size(),
                                          module_name, JS_EVAL_TYPE_MODULE | JS_EVAL_FLAG_COMPILE_ONLY);
                if (!JS_IsException(funcVal)) {
                    auto *m = static_cast<JSModuleDef *>(JS_VALUE_GET_PTR(funcVal));
                    JS_FreeValue(ctx, funcVal);
                    return m;
                }
                JS_FreeValue(ctx, JS_GetException(ctx));
            }
        }
        JS_ThrowReferenceError(ctx, "OpenFalcon could not find module '%s' in %s",
                               module_name, ws.c_str());
        return nullptr;
    }

    std::vector<uint8_t> buf;
    if (!readBinaryFile(foundPath, buf) || buf.empty()) {
        JS_ThrowReferenceError(ctx, "OpenFalcon failed reading module '%s'", foundPath.c_str());
        return nullptr;
    }

    bool isBytecode = (foundPath.size() > 4 && foundPath.substr(foundPath.size() - 4) == ".bin") ||
                      buf[0] == 0x01 || buf[0] == 0x05 || buf[0] == 0x81 || buf[0] == 0x0c;

    if (isBytecode) {
        JSValue obj = JS_ReadObject(ctx, buf.data(), buf.size(), JS_READ_OBJ_BYTECODE);
        if (JS_IsException(obj)) {
            return nullptr;
        }
        if (JS_VALUE_GET_TAG(obj) != JS_TAG_MODULE) {
            JS_FreeValue(ctx, obj);
            JS_ThrowTypeError(ctx, "'%s' is not an ES module bytecode file", foundPath.c_str());
            return nullptr;
        }

        std::string modSpecStr = module_name ? module_name : "";
        size_t slPos = rel.rfind('/');
        std::string relBase = (slPos == std::string::npos) ? rel : rel.substr(slPos + 1);
        if (relBase.rfind("desktop_icon", 0) == 0 && modSpecStr.rfind("__of_raw__/", 0) != 0) {
            std::vector<std::string> exportNames;
            JSValue meta = JS_InspectBytecodeMetadata(ctx, obj);
            if (JS_IsObject(meta)) {
                JSValue expArr = JS_GetPropertyStr(ctx, meta, "exports");
                if (JS_IsArray(ctx, expArr)) {
                    uint32_t elen = 0;
                    JSValue lv = JS_GetPropertyStr(ctx, expArr, "length");
                    JS_ToUint32(ctx, &elen, lv);
                    JS_FreeValue(ctx, lv);
                    for (uint32_t i = 0; i < elen; ++i) {
                        JSValue ev = JS_GetPropertyUint32(ctx, expArr, i);
                        if (JS_IsString(ev)) {
                            const char *es = JS_ToCString(ctx, ev);
                            if (es && es[0]) exportNames.emplace_back(es);
                            if (es) JS_FreeCString(ctx, es);
                        }
                        JS_FreeValue(ctx, ev);
                    }
                }
                JS_FreeValue(ctx, expArr);
            }
            JS_FreeValue(ctx, meta);

            auto isValidIdent = [](const std::string &id) -> bool {
                if (id.empty()) return false;
                unsigned char c0 = static_cast<unsigned char>(id[0]);
                if (!((c0 >= 'a' && c0 <= 'z') || (c0 >= 'A' && c0 <= 'Z') || c0 == '_' || c0 == '$')) {
                    return false;
                }
                for (size_t k = 1; k < id.size(); ++k) {
                    unsigned char ck = static_cast<unsigned char>(id[k]);
                    if (!((ck >= 'a' && ck <= 'z') || (ck >= 'A' && ck <= 'Z') ||
                          (ck >= '0' && ck <= '9') || ck == '_' || ck == '$')) {
                        return false;
                    }
                }
                return true;
            };

            if (!exportNames.empty()) {
                auto *rawM = static_cast<JSModuleDef *>(JS_VALUE_GET_PTR(obj));
                JSAtom origAtom = JS_DupAtom(ctx, JS_GetModuleName(ctx, rawM));
                std::string rawSpec = "__of_raw__/" + modSpecStr;
                JSAtom rawAtom = JS_NewAtom(ctx, rawSpec.c_str());
                QJS_SetModuleName(ctx, rawM, rawAtom);
                JS_FreeAtom(ctx, rawAtom);

                std::string wrapSrc =
                    "import * as __raw from \"" + jsonEscapeStr(rawSpec) + "\";\n"
                    "function __of_wrap_val(v) {\n"
                    "  if (typeof v === 'function') {\n"
                    "    var nm = v.name || '';\n"
                    "    if (nm === 'platformKeyFromSku') {\n"
                    "      return function platformKeyFromSku(sku) {\n"
                    "        var r = v.apply(this, arguments);\n"
                    "        if (!r && typeof $falcon === 'object' && $falcon && $falcon.env && $falcon.env.platform) {\n"
                    "          return String($falcon.env.platform);\n"
                    "        }\n"
                    "        return r;\n"
                    "      };\n"
                    "    }\n"
                    "    if (nm === 'isShownOnDesktop' || nm === 'isHiddenProps' || nm === 'collectHiddenIds') {\n"
                    "      var fn = function() {\n"
                    "        var args = Array.prototype.slice.call(arguments);\n"
                    "        if (!args[1] && typeof $falcon === 'object' && $falcon && $falcon.env && $falcon.env.platform) {\n"
                    "          args[1] = String($falcon.env.platform);\n"
                    "        }\n"
                    "        return v.apply(this, args);\n"
                    "      };\n"
                    "      try { Object.defineProperty(fn, 'name', { value: nm }); } catch (_) {}\n"
                    "      return fn;\n"
                    "    }\n"
                    "    if (nm === 'applyIconState') {\n"
                    "      return function applyIconState() {\n"
                    "        var r = v.apply(this, arguments);\n"
                    "        try {\n"
                    "          if (r && r.ok && typeof globalThis.__of_notify_pkg_registry_changed === 'function') {\n"
                    "            globalThis.__of_notify_pkg_registry_changed(String(arguments[1] || ''), !!arguments[2]);\n"
                    "          }\n"
                    "        } catch (_) {}\n"
                    "        return r;\n"
                    "      };\n"
                    "    }\n"
                    "    return v;\n"
                    "  }\n"
                    "  if (v && typeof v === 'object' && typeof v.platformKeyFromSku === 'function') {\n"
                    "    var copy = Object.assign({}, v);\n"
                    "    ['platformKeyFromSku', 'isShownOnDesktop', 'isHiddenProps', 'collectHiddenIds', 'applyIconState'].forEach(function(k) {\n"
                    "      if (typeof copy[k] === 'function') copy[k] = __of_wrap_val(copy[k]);\n"
                    "    });\n"
                    "    return copy;\n"
                    "  }\n"
                    "  return v;\n"
                    "}\n";
                for (const std::string &exp : exportNames) {
                    if (exp == "default") {
                        wrapSrc += "export default __of_wrap_val(__raw.default);\n";
                    } else if (isValidIdent(exp)) {
                        wrapSrc += "export const " + exp + " = __of_wrap_val(__raw[\"" + exp + "\"]);\n";
                    }
                }
                JSValue funcVal = JS_Eval(ctx, wrapSrc.c_str(), wrapSrc.size(),
                                          module_name, JS_EVAL_TYPE_MODULE | JS_EVAL_FLAG_COMPILE_ONLY);
                if (!JS_IsException(funcVal)) {
                    JS_FreeAtom(ctx, origAtom);
                    JS_FreeValue(ctx, obj);
                    if (self) {
                        auto recordShim = [&](JsSession *s) {
                            if (s && s->ctx == ctx) {
                                if (std::find(s->activeShims.begin(), s->activeShims.end(),
                                              "desktop_icon_platform_shim") == s->activeShims.end()) {
                                    s->activeShims.push_back("desktop_icon_platform_shim");
                                }
                            }
                        };
                        recordShim(self->mSession.get());
                        for (const auto &bg : self->mBackgroundSessions) {
                            recordShim(bg.get());
                        }
                    }
                    auto *wm = static_cast<JSModuleDef *>(JS_VALUE_GET_PTR(funcVal));
                    JS_FreeValue(ctx, funcVal);
                    fprintf(stderr, "[OpenFalcon] Applied desktop_icon_platform_shim to %s (%zu exports)\n",
                            modSpecStr.c_str(), exportNames.size());
                    return wm;
                }
                JS_FreeValue(ctx, JS_GetException(ctx));
                QJS_SetModuleName(ctx, rawM, origAtom);
                JS_FreeAtom(ctx, origAtom);
            }
        }

        auto *m = static_cast<JSModuleDef *>(JS_VALUE_GET_PTR(obj));
        JS_FreeValue(ctx, obj);
        return m;
    }

    size_t srcLen = buf.size();
    buf.push_back(0); // QuickJS JS_Eval requires NUL-terminated buffer at input[input_len]
    JSValue funcVal = JS_Eval(ctx, reinterpret_cast<const char *>(buf.data()), srcLen,
                              module_name, JS_EVAL_TYPE_MODULE | JS_EVAL_FLAG_COMPILE_ONLY);
    if (JS_IsException(funcVal)) {
        return nullptr;
    }
    auto *m = static_cast<JSModuleDef *>(JS_VALUE_GET_PTR(funcVal));
    JS_FreeValue(ctx, funcVal);
    return m;
}

void RuntimeHost::scheduleDeferredLaunchCleanup() {
    mDeferredLaunchCleanupPending = true;
    mDeferredLaunchCleanupDueMs = monotonicNowMs() + 1800;
}

void RuntimeHost::presentPendingPressBeforeTransition() {
    if (mBackend && mBackend->isScreenOff()) return;
    if (!mSession || !mSession->domBridge || !mSession->domBridge->hasPendingPressVisual()) return;
    if (!mSession->domBridge->activeRoot()) return;
    mSession->domBridge->ensureLayout();
    if (mWindow.canPresentFrame(monotonicNowMs())) {
        mWindow.renderAndPresent(mSession->domBridge->activeRoot());
        mWindow.flush();
        mSession->domBridge->markPressVisualPresented();
    }
}

#if !defined(OF_DISPLAY_SHM_PROXY)
bool RuntimeHost::isStockSidecarOverlayPinned() const {
    if (mPanelSlide.active && mSession && mSession->isStockSidecarProxy) {
        return true;
    }
    if (mWindow.isIntentChooserActive() && mSession && mSession->isStockSidecarProxy) {
        return true;
    }
    if (!mProfile.topPanelAppId.empty() && mCurrentAppId == mProfile.topPanelAppId) {
        if (JsSession *under = peekUnderlyingSessionForTopPanel()) {
            if (under->isStockSidecarProxy) return true;
        }
        for (auto it = mAppBackStack.rbegin(); it != mAppBackStack.rend(); ++it) {
            if (!it->empty() && *it != mProfile.topPanelAppId) {
                if (JsSession *bg = findLiveSession(*it)) {
                    if (bg->isStockSidecarProxy) return true;
                }
                break;
            }
        }
    }
    return false;
}

#endif
#if !defined(OF_DISPLAY_SHM_PROXY)
bool RuntimeHost::hasBackStackStockSession() const {
    for (const auto &bg : mBackgroundSessions) {
        if (!bg || !bg->isStockSidecarProxy) continue;
        if (std::find(mAppBackStack.begin(), mAppBackStack.end(), bg->appId) != mAppBackStack.end()) {
            return true;
        }
    }
    return false;
}

#endif
#if !defined(OF_DISPLAY_SHM_PROXY)
bool RuntimeHost::hasKeepAlivePinnedStockSession() const {
    if (mSession && mSession->isStockSidecarProxy && isUserKeepAlivePinned(mSession->appId)) {
        return true;
    }
    for (const auto &bg : mBackgroundSessions) {
        if (bg && bg->isStockSidecarProxy && isUserKeepAlivePinned(bg->appId)) {
            return true;
        }
    }
    return false;
}

#endif
#if !defined(OF_DISPLAY_SHM_PROXY)
StockSidecarHostDeps RuntimeHost::makeStockSidecarDeps() {
    StockSidecarHostDeps d;
    d.lookupAppIsPreset = [this](const std::string &appId, bool &outIsPreset) {
        openfalcon::MiniAppInfo info;
        if (findAppFast(appId, info)) {
            outIsPreset = info.isSystemPreset || info.isSystem;
            return true;
        }
        outIsPreset = false;
        return false;
    };
    d.collectProtectedPackageIds = [this]() -> std::set<std::string> {
        TempJsParser parser;
        if (!parser.ctx) return {};
        return mPkgMgr.collectProtectedPackageIds(parser.ctx);
    };
    d.listInstalledAppDirs = [this](bool includeSystem) {
        std::vector<std::pair<std::string, std::string>> out;
        TempJsParser parser;
        if (!parser.ctx) return out;
        auto allApps = mPkgMgr.listInstalledApps(parser.ctx, true);
        for (const auto &a : allApps) {
            if (!includeSystem && (a.isSystemPreset || a.isSystem)) continue;
            if (a.appid.empty()) continue;
            out.emplace_back(a.appid, a.pkgDir);
        }
        return out;
    };
    d.isStockInForeground = [this]() { return mSession && mSession->isStockSidecarProxy; };
    d.isStockShellMode = [this]() { return isStockShellModeActive(); };
    d.isOverlayPinned = [this]() { return isStockSidecarOverlayPinned(); };
    d.isPlayingAudio = [this]() { return isAppPlayingAudio("stock-falcon"); };
    d.isImeVoiceRecording = [this]() { return mWindow.isImeActive() && mWindow.isImeVoiceRecording(); };
    d.isImeOcrCapturing = [this]() { return shouldCaptureImeOcr(); };
    d.hasBackStackStockSession = [this]() { return hasBackStackStockSession(); };
    d.hasKeepAlivePinnedStockSession = [this]() { return hasKeepAlivePinnedStockSession(); };
    d.onBeforeHibernateDetach = [this](bool markNonHomeDestroyed) {
        detachAllStockSidecarSurfaces(markNonHomeDestroyed);
    };
    return d;
}

#endif
#if !defined(OF_DISPLAY_SHM_PROXY)
bool RuntimeHost::ensureStockSidecarAlive(bool waitFirstFrame) {
    return mStockCoord.ensureAlive(mProfile, mModDir, mExeDir,
                                   mWindow.logicalWidth(), mWindow.logicalHeight(),
                                   mWindow.isRotated180(), waitFirstFrame,
                                   makeStockSidecarDeps());
}

#endif
#if !defined(OF_DISPLAY_SHM_PROXY)
uint32_t RuntimeHost::buildStockAppPolicyBits(const std::string &appId) {
    return mStockCoord.buildAppPolicyBits(appId, makeStockSidecarDeps());
}

#endif
#if !defined(OF_DISPLAY_SHM_PROXY)
void RuntimeHost::syncGuardrailPolicyToSidecar() {
    mStockCoord.syncGuardrailPolicy(mProfile, makeStockSidecarDeps());
}

#endif
#if !defined(OF_DISPLAY_SHM_PROXY)
bool RuntimeHost::detectExclusiveDrmConflict(const std::string &appId,
                                const std::string &workspaceDir,
                                const std::string &appNameForUi,
                                const openfalcon::AppOpenFalconManifest &ofManifest,
                                std::string &outTitle,
                                std::string &outDetail) const {
    return mStockCoord.detectExclusiveDrmConflict(
        mProfile, mIsSubEngine, appId, workspaceDir, appNameForUi, ofManifest, outTitle, outDetail);
}

#endif
#if !defined(OF_DISPLAY_SHM_PROXY)
bool RuntimeHost::shouldRouteAppToStockSidecar(const std::string &appId,
                                  const std::string &workspaceDir,
                                  const openfalcon::AppOpenFalconManifest &ofManifest) {
    return mStockCoord.shouldRouteAppToStockSidecar(
        mProfile, mIsSubEngine, appId, workspaceDir, ofManifest, makeStockSidecarDeps());
}

#endif
#if !defined(OF_DISPLAY_SHM_PROXY)
void RuntimeHost::syncStockSidecarCanvas() {
    SubEngineHostController *sc = mStockCoord.sidecar();
    if (!sc || !mSession || !mSession->isStockSidecarProxy ||
        !mSession->domBridge || mSession->stockCanvasNodeId <= 0) {
        return;
    }
    openfalcon::DomNode *node = mSession->domBridge->getNode(mSession->stockCanvasNodeId);
    cairo_surface_t *surf = sc->currentSlotSurface();
    if (!node || !surf) return;
    cairo_surface_t *old = node->canvasSurface;
    node->canvasSurface = cairo_surface_reference(surf);
    ++node->canvasGen;
    if (old) cairo_surface_destroy(old);
}

#endif
#if !defined(OF_DISPLAY_SHM_PROXY)
void RuntimeHost::detachAllStockSidecarSurfaces(bool markNonHomeDestroyed) {
    auto detachSessionSurf = [&](JsSession *s) {
        if (!s || !s->isStockSidecarProxy) return;
        if (s->domBridge && s->stockCanvasNodeId > 0) {
            if (openfalcon::DomNode *node = s->domBridge->getNode(s->stockCanvasNodeId)) {
                if (node->canvasSurface) {
                    cairo_surface_destroy(node->canvasSurface);
                    node->canvasSurface = nullptr;
                    ++node->canvasGen;
                }
            }
        }
        if (markNonHomeDestroyed && !s->appId.empty() && s->appId != mProfile.stockHomeAppId) {
            s->stockSidecarDestroyed = true;
        }
    };
    detachSessionSurf(mSession.get());
    for (size_t i = 0; i < mBackgroundSessions.size();) {
        JsSession *bg = mBackgroundSessions[i].get();
        detachSessionSurf(bg);
        if (markNonHomeDestroyed && bg && bg->isStockSidecarProxy &&
            !bg->appId.empty() && bg->appId != mProfile.stockHomeAppId) {
            auto deadBg = std::move(mBackgroundSessions[i]);
            mBackgroundSessions.erase(mBackgroundSessions.begin() + static_cast<std::ptrdiff_t>(i));
            destroySession(std::move(deadBg), /*skipRemoteClose=*/true);
            continue;
        }
        ++i;
    }
}

#endif
#if !defined(OF_DISPLAY_SHM_PROXY)
bool RuntimeHost::hibernateStockSidecar(const char *reason, bool forceForHeavySubEngine) {
    return mStockCoord.hibernate(reason, forceForHeavySubEngine, makeStockSidecarDeps());
}

#endif

} // namespace openfalcon::runtime_internal
