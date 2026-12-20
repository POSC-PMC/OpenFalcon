// SPDX-License-Identifier: MIT
#include "runtime_host.h"

namespace openfalcon::runtime_internal {

void RuntimeHost::drainPendingControlTasks() {
    for (;;) {
        std::shared_ptr<ControlSyncTask> task;
        {
            std::lock_guard<std::mutex> lk(mControlMutex);
            if (mPendingControlTasks.empty()) break;
            task = std::move(mPendingControlTasks.front());
            mPendingControlTasks.pop_front();
        }
        if (!task) continue;
        bool shouldRun = false;
        {
            std::lock_guard<std::mutex> lk(task->mtx);
            if (!task->canceled) {
                task->started = true;
                shouldRun = true;
            } else {
                task->done = true;
            }
        }
        if (shouldRun && task->work) {
            task->work();
        }
        {
            std::lock_guard<std::mutex> lk(task->mtx);
            task->done = true;
        }
        task->cv.notify_all();
    }
}

bool RuntimeHost::runOnMainThreadTimed(const std::function<void()> &fn, int timeoutMs) {
    if (mMainThreadId != 0 && jquick_thread_get_current() == mMainThreadId) {
        fn();
        return true;
    }
    auto state = std::make_shared<ControlSyncTask>();
    state->work = fn;
    {
        std::lock_guard<std::mutex> lk(mControlMutex);
        if (!mAcceptingControlTasks) return false;
        mPendingControlTasks.push_back(state);
    }
    wakeMainLooper();
    std::unique_lock<std::mutex> lk(state->mtx);
    if (!state->cv.wait_for(lk, std::chrono::milliseconds(timeoutMs), [&]() { return state->done; })) {
        if (!state->started) {
            state->canceled = true;
            return false;
        }
        // Main thread already started executing state->work() with [&] stack references; wait to avoid UAF
        state->cv.wait(lk, [&]() { return state->done; });
        return true;
    }
    return true;
}

std::string RuntimeHost::buildBusyMainThreadJson(const std::string &uri) {
    CrashBreadcrumbs bc{};
    int64_t ageMs = -1;
    readMainBreadcrumbSnapshot(bc, ageMs);
    std::string activeApp;
    LastLaunchSnapshot snap;
    size_t pendingTasks = 0;
    uintptr_t mainTid = mMainThreadId;
    {
        std::unique_lock<std::mutex> lk(mControlMutex, std::try_to_lock);
        if (lk.owns_lock()) {
            activeApp = mCurrentAppIdCopy;
            snap = mLastLaunchSnapshot;
            pendingTasks = mPendingControlTasks.size();
        }
    }
    auto emitArr = [&](const std::vector<std::string> &v) {
        std::string s = "[";
        for (size_t i = 0; i < v.size(); ++i) {
            if (i > 0) s += ",";
            s += "\"" + jsonEscapeStr(v[i]) + "\"";
        }
        s += "]";
        return s;
    };
    std::string out = "{\"ret\":-1,\"code\":-1,\"message\":\"main thread busy\"";
    out += ",\"endpoint\":\"" + jsonEscapeStr(uri) +
           "\",\"activeApp\":\"" + jsonEscapeStr(activeApp) +
           "\",\"mainThreadTid\":" + std::to_string(static_cast<unsigned long long>(mainTid)) +
           ",\"pendingControlTasks\":" + std::to_string(pendingTasks) +
           ",\"breadcrumb\":{\"appId\":\"" + jsonEscapeStr(bc.appId) +
           "\",\"phase\":\"" + jsonEscapeStr(bc.phase) +
           "\",\"detail\":\"" + jsonEscapeStr(bc.detail) +
           "\",\"ageMs\":" + std::to_string(ageMs) + "}" +
           ",\"lastLaunch\":{\"appId\":\"" + jsonEscapeStr(snap.appId) +
           "\",\"bootFailed\":" + (snap.bootFailed ? "true" : "false") +
           ",\"guardReason\":\"" + jsonEscapeStr(snap.guardReason) +
           "\",\"loadedPlugins\":" + emitArr(snap.loadedPlugins) +
           ",\"failedPluginReasons\":" + emitArr(snap.failedPluginReasons) + "}}";
    return out;
}

std::string RuntimeHost::handleControlCommand(const std::string &method, const std::string &uri, const std::string &body) {
    if (uri == "/ping") {
        CrashBreadcrumbs bc{};
        int64_t ageMs = -1;
        readMainBreadcrumbSnapshot(bc, ageMs);
        std::string activeApp;
        LastLaunchSnapshot snap;
        size_t pendingTasks = 0;
        pid_t subPid = 0;
        {
            std::unique_lock<std::mutex> lk(mControlMutex, std::try_to_lock);
            if (lk.owns_lock()) {
                activeApp = mCurrentAppIdCopy;
                snap = mLastLaunchSnapshot;
                pendingTasks = mPendingControlTasks.size();
                subPid = mActiveSubEnginePid;
            }
        }
        return std::string("{\"ret\":0,\"code\":0,\"pong\":true,\"pid\":") +
               std::to_string(static_cast<int>(getpid())) +
               ",\"subEnginePid\":" + std::to_string(static_cast<int>(subPid)) +
               ",\"activeApp\":\"" + jsonEscapeStr(activeApp) +
               "\",\"pendingControlTasks\":" + std::to_string(pendingTasks) +
               ",\"breadcrumb\":{\"appId\":\"" + jsonEscapeStr(bc.appId) +
               "\",\"phase\":\"" + jsonEscapeStr(bc.phase) +
               "\",\"detail\":\"" + jsonEscapeStr(bc.detail) +
               "\",\"ageMs\":" + std::to_string(ageMs) + "}" +
               ",\"lastLaunchApp\":\"" + jsonEscapeStr(snap.appId) +
               "\",\"lastLaunchGuard\":\"" + jsonEscapeStr(snap.guardReason) + "\"}";
    }

    if (uri == "/dumpDom" || uri == "/compat" || uri == "/dumpVue" ||
        uri == "/eval" || uri == "/disasm" || uri == "/decompile" ||
        uri == "/trace" ||
        (uri == "/guardrail" && body.find("\"reload\"") == std::string::npos &&
         body.find("\"reap\"") == std::string::npos) ||
        uri == "/mod-diag" || uri == "/logs" || uri == "/net-diag") {
        std::string subSock;
        {
            std::lock_guard<std::mutex> lk(mControlMutex);
            subSock = mActiveSubEngineSockPath;
        }
        if (!subSock.empty()) {
            std::string fwdResp;
            if (forwardHttpUnixCommand(subSock, method, uri, body, fwdResp)) {
                return fwdResp;
            }
            return "{\"ret\":-1,\"code\":-1,\"message\":\"sub-engine control socket unreachable\"}";
        }
    }

    std::string curApp;
    {
        std::lock_guard<std::mutex> lk(mControlMutex);
        curApp = mCurrentAppIdCopy;
    }
    setCrashBreadcrumb(curApp.c_str(), "ipc", uri.c_str());
    TempJsParser parser;
    if (!parser.ctx) {
        return "{\"ret\":-1,\"code\":-1,\"message\":\"parser init failed\"}";
    }

    auto parseField = [&](const char *k1, const char *k2 = nullptr) -> std::string {
        if (body.empty()) return {};
        JSValue b = JS_ParseJSON(parser.ctx, body.c_str(), body.size(), "<ipc>");
        std::string out;
        if (JS_IsObject(b)) {
            JSValue v = JS_GetPropertyStr(parser.ctx, b, k1);
            if (JS_IsUndefined(v) && k2) {
                JS_FreeValue(parser.ctx, v);
                v = JS_GetPropertyStr(parser.ctx, b, k2);
            }
            if (JS_IsString(v)) {
                const char *s = JS_ToCString(parser.ctx, v);
                if (s) { out = s; JS_FreeCString(parser.ctx, s); }
            }
            JS_FreeValue(parser.ctx, v);
        }
        JS_FreeValue(parser.ctx, b);
        return out;
    };

    auto parseNumField = [&](const char *k, double defVal = 0.0) -> double {
        if (body.empty()) return defVal;
        JSValue b = JS_ParseJSON(parser.ctx, body.c_str(), body.size(), "<ipc>");
        double out = defVal;
        if (JS_IsObject(b)) {
            JSValue v = JS_GetPropertyStr(parser.ctx, b, k);
            if (JS_IsNumber(v)) JS_ToFloat64(parser.ctx, &out, v);
            JS_FreeValue(parser.ctx, v);
        }
        JS_FreeValue(parser.ctx, b);
        return out;
    };

    if (uri == "/profile-diag" || uri == "/profileDiag") {
        return openfalcon::exportEffectiveProfileDiagJson(mProfile);
    }

    if (uri == "/stock-diag" || uri == "/stockDiag") {
#if defined(OF_PLATFORM_YOUDAO_STOCK)
        const auto snap = openfalcon::StockOcrVoiceBridge::instance().getDiagSnapshot();
        return openfalcon::exportStockDiagJson(mProfile.quirks.useStockFalconSidecar,
                                               mProfile.platformId,
                                               &snap);
#else
        return "{\"ok\":true,\"stockDalCompiled\":false,\"platformId\":\"" +
               jsonEscapeStr(mProfile.platformId) + "\",\"aidSocketPresent\":" +
               std::string(::access(openfalcon::AidClient::socketPath().c_str(), F_OK) == 0 ? "true" : "false") +
               "}";
#endif
    }

    if (uri == "/sidecar-diag" || uri == "/sidecarDiag") {
#if !defined(OF_DISPLAY_SHM_PROXY)
        std::string out = "{\"ok\":true";
        out += ",\"stockSidecar\":" + mStockCoord.exportDiagJson(mProfile, monotonicNowMs(), makeStockSidecarDeps());
        out += ",\"activeSubEngine\":";
        if (mSession && mSession->subEngine) {
            out += "{\"appId\":\"" + jsonEscapeStr(mSession->appId) + "\"" +
                   ",\"kind\":" + std::to_string(static_cast<int>(mSession->subEngine->kind())) +
                   ",\"pid\":" + std::to_string(static_cast<int>(mSession->subEngine->pid())) +
                   ",\"alive\":" + (mSession->subEngine->checkAlive() ? "true" : "false") + "}";
        } else {
            out += "null";
        }
        out += ",\"backgroundSubEngines\":[";
        bool firstBg = true;
        for (const auto &bg : mBackgroundSessions) {
            if (!bg || (!bg->subEngine && !bg->isStockSidecarProxy)) continue;
            if (!firstBg) out += ",";
            firstBg = false;
            out += "{\"appId\":\"" + jsonEscapeStr(bg->appId) + "\"" +
                   ",\"isStockSidecarProxy\":" + (bg->isStockSidecarProxy ? "true" : "false") +
                   ",\"hasSubEngine\":" + (bg->subEngine ? "true" : "false") +
                   ",\"keepAlive\":" + (isUserKeepAlivePinned(bg->appId) ? "true" : "false") + "}";
        }
        out += "]";
        out += ",\"addons\":" + openfalcon::exportRegisteredAddonsDiagJson(mModDir, mExeDir);
        out += ",\"pluginProfileCache\":" + exportAppPluginCacheDiagJson();
        out += "}";
        return out;
#else
        return "{\"ok\":true,\"isSubEngine\":true}";
#endif
    }

    if (uri == "/touch") {
        std::string act = parseField("action");
        if (act == "down" || act == "move" || act == "up" || act == "cancel") {
            float x = static_cast<float>(parseNumField("x"));
            float y = static_cast<float>(parseNumField("y"));
            uint32_t slot = static_cast<uint32_t>(std::max(0, static_cast<int>(parseNumField("slot"))));
            openfalcon::TouchPhase ph = openfalcon::TouchPhase::Down;
            if (act == "move") ph = openfalcon::TouchPhase::Move;
            else if (act == "up") ph = openfalcon::TouchPhase::Up;
            else if (act == "cancel") ph = openfalcon::TouchPhase::Cancel;
            bool ran = runOnMainThreadTimed([&]() {
                if (mBackend) mBackend->notifyUserActivity();
                mWindow.injectLogicalTouch(ph, x, y, -1, slot);
                drainJobs();
                mWindow.markDirty();
            });
            return ran ? "{\"ret\":0,\"code\":0,\"success\":true}" : "{\"ret\":-1,\"code\":-1}";
        }
        if (act == "tap") {
            float x = static_cast<float>(parseNumField("x"));
            float y = static_cast<float>(parseNumField("y"));
            uint32_t slot = static_cast<uint32_t>(std::max(0, static_cast<int>(parseNumField("slot"))));
            bool ran = runOnMainThreadTimed([&]() {
                if (mBackend) mBackend->notifyUserActivity();
                mWindow.injectLogicalTouch(openfalcon::TouchPhase::Down, x, y, -1, slot);
                mWindow.injectLogicalTouch(openfalcon::TouchPhase::Up, x, y, -1, slot);
                drainJobs();
                mWindow.markDirty();
            });
            return ran ? "{\"ret\":0,\"code\":0,\"success\":true}" : "{\"ret\":-1,\"code\":-1}";
        }
        if (act == "swipe") {
            float x1 = static_cast<float>(parseNumField("x1"));
            float y1 = static_cast<float>(parseNumField("y1"));
            float x2 = static_cast<float>(parseNumField("x2"));
            float y2 = static_cast<float>(parseNumField("y2"));
            int durMs = std::clamp(static_cast<int>(parseNumField("durationMs", 120.0)), 0, 2000);
            bool ran = runOnMainThreadTimed([&]() {
                if (mBackend) mBackend->notifyUserActivity();
                mWindow.injectLogicalTouch(openfalcon::TouchPhase::Down, x1, y1);
                const int kSteps = 8;
                const int stepUs = (durMs > 0) ? (durMs * 1000) / kSteps : 0;
                for (int s = 1; s <= kSteps; ++s) {
                    if (stepUs > 0) usleep(static_cast<useconds_t>(stepUs));
                    float t = static_cast<float>(s) / static_cast<float>(kSteps);
                    mWindow.injectLogicalTouch(openfalcon::TouchPhase::Move,
                                               x1 + (x2 - x1) * t, y1 + (y2 - y1) * t);
                }
                mWindow.injectLogicalTouch(openfalcon::TouchPhase::Up, x2, y2);
                drainJobs();
                mWindow.markDirty();
            });
            return ran ? "{\"ret\":0,\"code\":0,\"success\":true}" : "{\"ret\":-1,\"code\":-1}";
        }
    }

    if (uri == "/install") {
        std::string amrPath = parseField("path", "file");
        std::string appId, err;
        if (amrPath.empty() || !mPkgMgr.installAmr(parser.ctx, amrPath, appId, err)) {
            return "{\"ret\":-1,\"code\":-1,\"success\":false,\"message\":\"" + jsonEscapeStr(err) + "\"}";
        }
        (void)runOnMainThreadTimed([&]() {
            if (isUserKeepAlivePinned(appId)) {
                std::string dummyErr;
                (void)setUserKeepAlivePinned(appId, false, dummyErr);
            }
            syncPackagesAndNotifyHome();
        });
        mWindow.markDirty();
        wakeMainLooper();
        return "{\"ret\":0,\"code\":0,\"success\":true,\"status\":\"ok\",\"appID\":\"" +
               jsonEscapeStr(appId) + "\",\"appid\":\"" + jsonEscapeStr(appId) + "\"}";
    }

    if (uri == "/uninstall") {
        std::string appId = parseField("appID", "appid");
        std::string err;
        int stockCode = 0;
        if (appId.empty()) {
            return "{\"ret\":-1,\"code\":-1,\"success\":false,\"message\":\"missing appID\"}";
        }
        if (!mPkgMgr.canUninstallApp(parser.ctx, appId, &err, &stockCode)) {
            const int errCode = (stockCode != 0) ? stockCode : -1;
            return "{\"ret\":-1,\"code\":" + std::to_string(errCode) +
                   ",\"success\":false,\"message\":\"" + jsonEscapeStr(err) + "\"}";
        }
        (void)runOnMainThreadTimed([&]() {
            if (mBackend) mBackend->stopAudioForApp(appId);
            stopAppById(appId);
        });
        if (!mPkgMgr.uninstallApp(parser.ctx, appId, err, &stockCode)) {
            const int errCode = (stockCode != 0) ? stockCode : -1;
            return "{\"ret\":-1,\"code\":" + std::to_string(errCode) +
                   ",\"success\":false,\"message\":\"" + jsonEscapeStr(err) + "\"}";
        }
        (void)runOnMainThreadTimed([&]() {
            if (isUserKeepAlivePinned(appId)) {
                std::string dummyErr;
                (void)setUserKeepAlivePinned(appId, false, dummyErr);
            }
            syncPackagesAndNotifyHome();
        });
        mWindow.markDirty();
        wakeMainLooper();
        return "{\"ret\":0,\"code\":0,\"success\":true,\"status\":\"ok\"}";
    }

    if (uri == "/start") {
        std::string appId = parseField("appID", "appid");
        std::string page = parseField("page");
        if (page.rfind("--", 0) == 0) page.erase(0, 2);
        if (appId.empty()) {
            return "{\"ret\":-1,\"code\":-1,\"message\":\"missing appID\"}";
        }
        const std::string resolvedPage = page.empty() ? std::string("index") : page;
        if (!mIsSubEngine) {
            bool exists = true;
            const bool checked = runOnMainThreadTimed([&]() {
                exists = canResolveLaunchTarget(appId, resolvedPage);
            });
            if (checked && !exists) {
                fprintf(stderr, "[OpenFalcon/IPC] Rejecting /start for missing app '%s'\n", appId.c_str());
                return "{\"ret\":-1,\"code\":404,\"success\":false,\"message\":\"app not found: " +
                       jsonEscapeStr(appId) + "\"}";
            }
        }
        {
            std::lock_guard<std::mutex> lk(mControlMutex);
            mPendingLaunchApp = appId;
            mPendingLaunchPage = resolvedPage;
            mWakeScreenOnLaunch = true;
            mPendingForceCloseCurrent = false;
        }
        wakeMainLooper();
        return "{\"ret\":0,\"code\":0,\"success\":true,\"status\":\"ok\",\"appID\":\"" + jsonEscapeStr(appId) + "\"}";
    }

    if (uri == "/stop") {
        std::string targetApp = parseField("appID", "appid");
        bool killFlag = jsonExtractFieldBool(body, "kill", false) || jsonExtractFieldBool(body, "force", false);
        if (!targetApp.empty() && killFlag) {
            (void)runOnMainThreadTimed([&]() { stopAppById(targetApp); });
            return "{\"ret\":0,\"code\":0,\"success\":true,\"status\":\"ok\"}";
        }
        {
            std::lock_guard<std::mutex> lk(mControlMutex);
            mPendingLaunchApp = mHomeAppId;
            mPendingLaunchPage = "index";
            mPendingForceCloseCurrent = killFlag;
        }
        wakeMainLooper();
        return "{\"ret\":0,\"code\":0,\"success\":true,\"status\":\"ok\"}";
    }

    if (uri == "/list") {
        auto apps = mPkgMgr.listInstalledApps(parser.ctx, true);
        std::string out = "{\"ret\":0,\"code\":0,\"packages\":[";
        for (size_t i = 0; i < apps.size(); ++i) {
            if (i > 0) out += ",";
            out += "{\"appid\":\"" + jsonEscapeStr(apps[i].appid) +
                   "\",\"appName\":\"" + jsonEscapeStr(apps[i].appName) +
                   "\",\"version\":\"" + jsonEscapeStr(apps[i].version) +
                   "\",\"showOnDesktop\":" + (apps[i].showOnDesktop ? "true" : "false") + "}";
        }
        out += "]}";
        return out;
    }

    if (uri == "/running") {
        std::string resp;
        bool ran = runOnMainThreadTimed([&]() {
            struct Entry {
                std::string appid;
                std::string appName;
                bool foreground;
                bool playingAudio;
            };
            std::vector<Entry> items;
            auto addApp = [&](const std::string &id, bool fg) {
                if (id.empty() || id == mHomeAppId) return;
                Entry e;
                e.appid = id;
                e.foreground = fg;
                e.playingAudio = isAppPlayingAudio(id);
                openfalcon::MiniAppInfo info;
                if (mPkgMgr.findApp(parser.ctx, id, info) && !info.appName.empty()) {
                    e.appName = info.appName;
                } else {
                    e.appName = id;
                }
                items.push_back(std::move(e));
            };
            if (mSession) {
                addApp(mSession->appId, true);
            }
            for (auto it = mBackgroundSessions.rbegin(); it != mBackgroundSessions.rend(); ++it) {
                const auto &bg = *it;
                if (!bg || isProtectedResidentApp(bg->appId)) continue;
                if (!bg->domBridge || !bg->domBridge->activeRoot()) continue;
                addApp(bg->appId, false);
            }
            size_t bgCount = 0;
            for (const auto &bg : mBackgroundSessions) {
                if (bg && !isProtectedResidentApp(bg->appId) &&
                    bg->domBridge && bg->domBridge->activeRoot()) {
                    ++bgCount;
                }
            }
            pid_t fgSubPid = 0;
#if !defined(OF_DISPLAY_SHM_PROXY)
            if (mSession && mSession->subEngine) fgSubPid = mSession->subEngine->pid();
#endif
            std::string out = "{\"ret\":0,\"code\":0,\"activeApp\":\"" + jsonEscapeStr(mCurrentAppId) +
                              "\",\"subEnginePid\":" + std::to_string(static_cast<int>(fgSubPid)) +
                              ",\"backgroundCount\":" + std::to_string(bgCount) + ",\"apps\":[";
            for (size_t i = 0; i < items.size(); ++i) {
                if (i > 0) out += ",";
                out += "{\"appid\":\"" + jsonEscapeStr(items[i].appid) +
                       "\",\"appName\":\"" + jsonEscapeStr(items[i].appName) +
                       "\",\"foreground\":" + (items[i].foreground ? "true" : "false") +
                       ",\"playingAudio\":" + (items[i].playingAudio ? "true" : "false") + "}";
            }
            out += "]}";
            resp = std::move(out);
        });
        if (!ran) return buildBusyMainThreadJson(uri);
        return resp;
    }

    if (uri == "/capture") {
        std::string outPath = parseField("path");
        bool rawFb = jsonExtractFieldBool(body, "rawFb", false);
        if (outPath.empty()) {
            const std::string &tmpDir = mProfile.storage.tempDir.empty()
                                            ? std::string("/tmp")
                                            : mProfile.storage.tempDir;
            outPath = tmpDir + "/miniapp_capture.png";
        }
        bool ok = false;
        bool ran = runOnMainThreadTimed([&]() {
            if (rawFb) {
                openfalcon::DomBridge *fgDom = activeDom();
                if (fgDom) fgDom->ensureLayout();
                ok = mWindow.captureRawFramebufferPng(outPath, fgDom ? fgDom->activeRoot() : nullptr);
            } else {
                ok = renderOrCaptureScene(&outPath);
            }
        });
        if (!ran) return buildBusyMainThreadJson(uri);
        if (!ok) return "{\"ret\":-1,\"code\":-1,\"message\":\"capture failed\"}";
        return "{\"ret\":0,\"code\":0,\"success\":true,\"rawFb\":" +
               std::string(rawFb ? "true" : "false") +
               ",\"path\":\"" + jsonEscapeStr(outPath) + "\"}";
    }

    if (uri == "/memoryUsage") {
        std::string resp;
        bool ran = runOnMainThreadTimed([&]() {
            JSMemoryUsage mu{};
            if (mRt) JS_ComputeMemoryUsage(mRt, &mu);
            int64_t totalJsMalloc = mu.malloc_size;
            int64_t totalJsUsed = mu.memory_used_size;
            for (const auto &bg : mBackgroundSessions) {
                if (bg && bg->rt) {
                    JSMemoryUsage bmu{};
                    JS_ComputeMemoryUsage(bg->rt, &bmu);
                    totalJsMalloc += bmu.malloc_size;
                    totalJsUsed += bmu.memory_used_size;
                }
            }
            for (const auto &rs : mRetiredSessions) {
                if (rs && rs->rt) {
                    JSMemoryUsage rmu{};
                    JS_ComputeMemoryUsage(rs->rt, &rmu);
                    totalJsMalloc += rmu.malloc_size;
                    totalJsUsed += rmu.memory_used_size;
                }
            }
            long rssPages = 0;
            FILE *fp = fopen("/proc/self/statm", "r");
            if (fp) {
                long totalPages = 0;
                (void)fscanf(fp, "%ld %ld", &totalPages, &rssPages);
                fclose(fp);
            }
            long rssKb = rssPages * (sysconf(_SC_PAGESIZE) / 1024);
            long rssAnonKb = 0, rssFileKb = 0, rssShmemKb = 0;
            if (std::ifstream sifs("/proc/self/status"); sifs.is_open()) {
                std::string line;
                while (std::getline(sifs, line)) {
                    if (line.rfind("RssAnon:", 0) == 0) rssAnonKb = std::atol(line.c_str() + 8);
                    else if (line.rfind("RssFile:", 0) == 0) rssFileKb = std::atol(line.c_str() + 8);
                    else if (line.rfind("RssShmem:", 0) == 0) rssShmemKb = std::atol(line.c_str() + 9);
                }
            }
            openfalcon::PenGripHand grip = mWindow.gripHand();
            std::string audioApp;
            bool audioPlaying = false;
            openfalcon::BackendAudioStatus audioSt = mBackend ? mBackend->queryAudioStatus() : openfalcon::BackendAudioStatus{};
            if (audioSt.playing) {
                audioPlaying = true;
                audioApp = audioSt.appId;
            } else if (!mLastNativePluginAppId.empty() && isAppPlayingAudio(mLastNativePluginAppId)) {
                audioPlaying = true;
                audioApp = mLastNativePluginAppId;
            }
            size_t domNodes = (mSession && mSession->domBridge) ? mSession->domBridge->nodeCount() : 0;
            char buf[1536];
            snprintf(buf, sizeof(buf),
                     "{\"ret\":0,\"code\":0,\"activeApp\":\"%s\",\"backgroundSessionCount\":%zu,"
                     "\"retiredSessionCount\":%zu,\"audioPlaying\":%s,\"audioApp\":\"%s\","
                     "\"rssKB\":%ld,\"rssAnonKB\":%ld,\"rssFileKB\":%ld,\"rssShmemKB\":%ld,"
                     "\"jsMallocSize\":%lld,\"jsMemoryUsedSize\":%lld,"
                     "\"totalJsMallocSize\":%lld,\"totalJsMemoryUsedSize\":%lld,"
                     "\"domNodeCount\":%zu,\"imageCacheCount\":%zu,\"imageCacheBytes\":%zu,"
                     "\"scaledSpriteCount\":%zu,\"scaledSpriteBytes\":%zu,\"gpuAccelerated\":%s,"
                     "\"renderer\":\"%s\",\"glTextureCacheCount\":%zu,\"lastFrameUs\":%lld,"
                     "\"gripHand\":\"%s\",\"screenRotation\":%d,\"ocrStitchDirection\":\"%s\"}",
                     jsonEscapeStr(mCurrentAppId).c_str(),
                     mBackgroundSessions.size(),
                     mRetiredSessions.size(),
                     audioPlaying ? "true" : "false",
                     jsonEscapeStr(audioApp).c_str(),
                     rssKb, rssAnonKb, rssFileKb, rssShmemKb,
                     static_cast<long long>(mu.malloc_size),
                     static_cast<long long>(mu.memory_used_size),
                     static_cast<long long>(totalJsMalloc),
                     static_cast<long long>(totalJsUsed),
                     domNodes,
                     mWindow.imageCacheCount(),
                     mWindow.imageCacheBytes(),
                     mWindow.scaledSpriteCount(),
                     mWindow.scaledSpriteBytes(),
                     mWindow.isGpuAccelerated() ? "true" : "false",
                     jsonEscapeStr(mWindow.rendererName()).c_str(),
                     mWindow.glTextureCacheCount(),
                     static_cast<long long>(mWindow.lastFrameUs()),
                     openfalcon::gripHandToString(grip),
                     mWindow.screenRotationDeg(),
                     openfalcon::ocrStitchDirectionToString(grip));
            resp = buf;
        });
        if (!ran) return buildBusyMainThreadJson(uri);
        return resp;
    }

    if (uri == "/grip") {
        std::string requested = parseField("gripHand", "hand");
        if (requested.empty()) requested = parseField("mode");
        std::string resp;
        bool ran = runOnMainThreadTimed([&]() {
            const auto &prof = openfalcon::activeDeviceProfile();
            openfalcon::PenGripHand grip = mWindow.gripHand();
            if (!requested.empty()) {
                grip = prof.supportsLeftHandMode
                           ? openfalcon::parseGripHand(requested, grip)
                           : openfalcon::PenGripHand::Right;
                openfalcon::DeviceHalHub::instance().setGripHand(grip);
                mWindow.setGripHand(grip);
                openfalcon::setActiveWindowRotated180(mWindow.isRotated180());
                mWindow.markDirty();
            }
            char buf[320];
            snprintf(buf, sizeof(buf),
                     "{\"ret\":0,\"code\":0,\"success\":true,\"gripHand\":\"%s\","
                     "\"screenRotation\":%d,\"supportsLeftHandMode\":%s,\"ocrStitchDirection\":\"%s\"}",
                     openfalcon::gripHandToString(grip),
                     mWindow.screenRotationDeg(),
                     prof.supportsLeftHandMode ? "true" : "false",
                     openfalcon::ocrStitchDirectionToString(grip));
            resp = buf;
        });
        if (!ran) return buildBusyMainThreadJson(uri);
        return resp;
    }

    if (uri == "/touchMode" || uri == "/touch-mode") {
        std::string requested = parseField("mode", "touchMode");
        std::string resp;
        bool ran = runOnMainThreadTimed([&]() {
            if (!requested.empty()) {
                setTouchModeOnMain(requested);
            }
            char buf[256];
            snprintf(buf, sizeof(buf),
                     "{\"ret\":0,\"code\":0,\"success\":true,\"touchMode\":\"%s\",\"effectiveTouchProfile\":\"%s\"}",
                     openfalcon::touchModePrefToString(mTouchModePref),
                     openfalcon::touchProfileKindToString(resolveEffectiveTouchProfile()));
            resp = buf;
        });
        if (!ran) return buildBusyMainThreadJson(uri);
        return resp;
    }

    if (uri == "/trimImageCache") {
        bool ran = runOnMainThreadTimed([&]() {
            mWindow.trimImageCache();
            runGcAcrossAllSessions();
            (void)reapRetiredSessions(false);
            trimProcessHeap();
            mWindow.markDirty();
        });
        if (!ran) return buildBusyMainThreadJson(uri);
        return "{\"ret\":0,\"code\":0,\"success\":true}";
    }

    if (uri == "/dumpDom") {
        std::string resp;
        bool ran = runOnMainThreadTimed([&]() {
            resp = serializeDomTreeJson(activeDom(), mCurrentAppId, true);
        });
        if (!ran) return buildBusyMainThreadJson(uri);
        return resp;
    }

    if (uri == "/compat") {
        std::string act = parseField("action");
        std::string modeStr = parseField("mode");
        std::string filterApp = parseField("appID", "appid");
        if (act == "clear") {
            openfalcon::clearCompatIssues();
        }
        if (!modeStr.empty()) {
            openfalcon::setCompatAuditMode(openfalcon::parseCompatAuditModeStr(modeStr));
        } else if (act == "on" || act == "warn") {
            openfalcon::setCompatAuditMode(openfalcon::CompatAuditMode::Warn);
        } else if (act == "mock") {
            openfalcon::setCompatAuditMode(openfalcon::CompatAuditMode::Mock);
        } else if (act == "off") {
            openfalcon::setCompatAuditMode(openfalcon::CompatAuditMode::Off);
        }
        return openfalcon::exportCompatReportJson(filterApp);
    }

    auto resolveInspectDom = [&](const std::string &reqAppId) -> openfalcon::DomBridge * {
        if (!reqAppId.empty()) {
            if (mSession && mSession->appId == reqAppId && mSession->domBridge) {
                return mSession->domBridge.get();
            }
            for (const auto &bg : mBackgroundSessions) {
                if (bg && bg->appId == reqAppId && bg->domBridge) {
                    return bg->domBridge.get();
                }
            }
            return nullptr;
        }
        return activeDom();
    };

    if (uri == "/dumpVue") {
        std::string targetApp = parseField("appID", "appid");
        int maxDepth = std::clamp(static_cast<int>(parseNumField("maxDepth", 12.0)), 1, 32);
        std::string resp;
        bool ran = runOnMainThreadTimed([&]() {
            openfalcon::DomBridge *dom = resolveInspectDom(targetApp);
            JSContext *ctx = dom ? dom->context() : nullptr;
            if (!ctx) {
                resp = "{\"ret\":-1,\"code\":-1,\"message\":\"no active JSContext\"}";
                return;
            }
            JSValue global = JS_GetGlobalObject(ctx);
            JSValue fn = JS_GetPropertyStr(ctx, global, "__of_dump_vue_tree");
            if (JS_IsFunction(ctx, fn)) {
                JSValue arg = JS_NewInt32(ctx, maxDepth);
                JSValue r = JS_Call(ctx, fn, global, 1, &arg);
                JS_FreeValue(ctx, arg);
                if (JS_IsException(r)) {
                    JSValue exc = JS_GetException(ctx);
                    const char *es = JS_ToCString(ctx, exc);
                    resp = "{\"ret\":-1,\"code\":-1,\"message\":\"" + jsonEscapeStr(es ? es : "dumpVue error") + "\"}";
                    if (es) JS_FreeCString(ctx, es);
                    JS_FreeValue(ctx, exc);
                } else {
                    const char *s = JS_ToCString(ctx, r);
                    resp = s ? s : "{\"ret\":-1,\"code\":-1,\"message\":\"empty dumpVue\"}";
                    if (s) JS_FreeCString(ctx, s);
                }
                JS_FreeValue(ctx, r);
            } else {
                resp = "{\"ret\":-1,\"code\":-1,\"message\":\"__of_dump_vue_tree unavailable\"}";
            }
            JS_FreeValue(ctx, fn);
            JS_FreeValue(ctx, global);
        });
        if (!ran) return buildBusyMainThreadJson(uri);
        return resp;
    }

    if (uri == "/eval" || uri == "/disasm" || uri == "/decompile") {
        const bool isDisasm = (uri == "/disasm");
        const bool isDecompile = (uri == "/decompile");
        std::string expr = parseField("expr", "code");
        std::string targetApp = parseField("appID", "appid");
        std::string filterStr = parseField("filter");
        bool recursive = jsonExtractFieldBool(body, "recursive", false);
        if (expr.empty()) {
            return "{\"ret\":-1,\"code\":-1,\"message\":\"missing expr\"}";
        }
        std::string resp;
        bool ran = runOnMainThreadTimed([&]() {
            openfalcon::DomBridge *dom = resolveInspectDom(targetApp);
            JSContext *ctx = dom ? dom->context() : nullptr;
            if (!ctx) {
                resp = "{\"ret\":-1,\"code\":-1,\"message\":\"no active JSContext\"}";
                return;
            }
            JSValue val = JS_Eval(ctx, expr.c_str(), expr.size(), "<cli_eval>", JS_EVAL_TYPE_GLOBAL);
            drainJobs();
            if (dom) dom->markWindowDirty();
            if (JS_IsException(val)) {
                JSValue exc = JS_GetException(ctx);
                const char *es = JS_ToCString(ctx, exc);
                std::string stackStr;
                if (JS_IsObject(exc)) {
                    JSValue st = JS_GetPropertyStr(ctx, exc, "stack");
                    const char *ss = JS_IsUndefined(st) ? nullptr : JS_ToCString(ctx, st);
                    if (ss) {
                        stackStr = ss;
                        JS_FreeCString(ctx, ss);
                    }
                    JS_FreeValue(ctx, st);
                }
                resp = "{\"ret\":-1,\"code\":-1,\"error\":\"" +
                       jsonEscapeStr(es ? es : "EvalError") + "\",\"stack\":\"" +
                       jsonEscapeStr(stackStr) + "\"}";
                if (es) JS_FreeCString(ctx, es);
                JS_FreeValue(ctx, exc);
                return;
            }
            if (isDisasm || isDecompile) {
                JSValue bcStr = isDecompile
                    ? JS_DecompileFunctionBytecodeToString(
                          ctx, val, recursive ? 1 : 0,
                          filterStr.empty() ? nullptr : filterStr.c_str())
                    : JS_DumpFunctionBytecodeToString(ctx, val, recursive ? 1 : 0);
                const char *bs = JS_ToCString(ctx, bcStr);
                resp = "{\"ret\":0,\"code\":0,\"app\":\"" + jsonEscapeStr(dom->appId()) +
                       "\",\"expr\":\"" + jsonEscapeStr(expr) +
                       (isDecompile ? "\",\"source\":\"" : "\",\"bytecode\":\"") +
                       jsonEscapeStr(bs ? bs : "") + "\"}";
                if (bs) JS_FreeCString(ctx, bs);
                JS_FreeValue(ctx, bcStr);
                JS_FreeValue(ctx, val);
                return;
            }
            std::string resultField = "null";
            if (JS_IsUndefined(val)) {
                resultField = "\"[undefined]\"";
            } else if (JS_IsFunction(ctx, val)) {
                const char *fs = JS_ToCString(ctx, val);
                resultField = "\"" + jsonEscapeStr(fs ? fs : "[Function]") + "\"";
                if (fs) JS_FreeCString(ctx, fs);
            } else {
                JSValue jstr = JS_JSONStringify(ctx, val, JS_UNDEFINED, JS_UNDEFINED);
                if (!JS_IsException(jstr) && JS_IsString(jstr)) {
                    const char *js = JS_ToCString(ctx, jstr);
                    if (js) {
                        resultField = js;
                        JS_FreeCString(ctx, js);
                    }
                } else {
                    if (JS_IsException(jstr)) JS_FreeValue(ctx, JS_GetException(ctx));
                    const char * fb = JS_ToCString(ctx, val);
                    resultField = "\"" + jsonEscapeStr(fb ? fb : "") + "\"";
                    if (fb) JS_FreeCString(ctx, fb);
                }
                JS_FreeValue(ctx, jstr);
            }
            resp = "{\"ret\":0,\"code\":0,\"app\":\"" + jsonEscapeStr(dom->appId()) +
                   "\",\"result\":" + resultField + "}";
            JS_FreeValue(ctx, val);
        });
        if (!ran) return buildBusyMainThreadJson(uri);
        return resp;
    }

    if (uri == "/trace") {
        std::string act = parseField("action");
        std::string path = parseField("path", "file");
        bool clearCmod = false;
        if (act == "record") {
            if (path.empty()) {
                const std::string &tmpDir = mProfile.storage.tempDir.empty()
                                                ? std::string("/tmp")
                                                : mProfile.storage.tempDir;
                path = tmpDir + "/openfalcon_jsapi_trace.jsonl";
            }
            if (!JQuick::startJsapiRecord(path)) {
                return "{\"ret\":-1,\"code\":-1,\"message\":\"failed to open trace file\"}";
            }
            openfalcon::setCModuleTraceEnabled(true);
        } else if (act == "replay") {
            std::string err;
            if (path.empty() || !JQuick::startJsapiReplay(parser.ctx, path, err)) {
                return "{\"ret\":-1,\"code\":-1,\"message\":\"" +
                       jsonEscapeStr(err.empty() ? "missing replay path" : err) + "\"}";
            }
        } else if (act == "off" || act == "stop") {
            JQuick::stopJsapiTrace();
            openfalcon::setCModuleTraceEnabled(false);
        } else if (act == "cmod-on" || act == "cmodOn") {
            openfalcon::setCModuleTraceEnabled(true);
        } else if (act == "cmod-off" || act == "cmodOff") {
            openfalcon::setCModuleTraceEnabled(false);
        } else if (act == "cmod-clear" || act == "cmodClear") {
            clearCmod = true;
        }
        std::string baseJson = JQuick::exportJsapiTraceStatusJson();
        if (!baseJson.empty() && baseJson.back() == '}') {
            baseJson.pop_back();
            baseJson += ",\"cmodTrace\":" + openfalcon::exportCModuleTraceJson(50, clearCmod) + "}";
        }
        return baseJson;
    }

    if (uri == "/guardrail") {
        std::string act = parseField("action");
        std::string changedAppId = parseField("appId");
        int tail = std::clamp(static_cast<int>(parseNumField("tail", 50.0)), 1, 256);
        int reaped = 0;
        if (act == "enforce" || act == "warn" || act == "off") {
            openfalcon::setGuardrailMode(openfalcon::parseGuardrailModeStr(act));
        } else if (act == "reload") {
            (void)openfalcon::reloadRuntimeGuardrailPolicyFromDisk(true);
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
        } else if (act == "reap") {
            reaped = openfalcon::reapStrayInputGrabs("hub_ipc");
        }
        std::string diagJson = openfalcon::exportGuardrailDiagJson(static_cast<size_t>(tail), act == "clear");
        if (act == "reap" && !diagJson.empty() && diagJson.back() == '}') {
            diagJson.pop_back();
            diagJson += ",\"reaped\":" + std::to_string(reaped) + "}";
        }
        return diagJson;
    }

    if (uri == "/displayDiag") {
        std::string resp;
        bool ran = runOnMainThreadTimed([&]() {
            resp = "{\"ret\":0,\"code\":0,\"display\":" + mWindow.exportDisplayDiagJson() + "}";
        });
        if (!ran) return buildBusyMainThreadJson(uri);
        return resp;
    }

    if (uri == "/touchDiag") {
        std::string act = parseField("action");
        std::string resp;
        bool ran = runOnMainThreadTimed([&]() {
            if (act == "on") {
                mWindow.setTouchDiagOverlay(true);
                mWindow.markDirty();
            } else if (act == "off") {
                mWindow.setTouchDiagOverlay(false);
                mWindow.markDirty();
            } else if (act == "clear") {
                mWindow.clearTouchDiag();
                mWindow.markDirty();
            }
            resp = "{\"ret\":0,\"code\":0,\"overlay\":" +
                   std::string(mWindow.touchDiagOverlay() ? "true" : "false") +
                   ",\"touch\":" + mWindow.exportTouchDiagJson() + "}";
        });
        if (!ran) return buildBusyMainThreadJson(uri);
        return resp;
    }

    if (uri == "/services") {
        std::string resp;
        bool ran = runOnMainThreadTimed([&]() {
            int64_t nowMs = monotonicNowMs();
            std::string out = "{\"ret\":0,\"code\":0,\"pendingCommands\":" +
                              std::to_string(openfalcon::countPendingServiceCommands());
            {
                std::lock_guard<std::mutex> lk(mControlMutex);
                out += ",\"pendingHostJsMsgs\":" + std::to_string(mPendingHostJsMsgs.size());
            }
            out += ",\"sessions\":[";
            bool firstSess = true;
            auto emitSess = [&](const JsSession *s, bool isFg) {
                if (!s) return;
                const bool hasMounted = s->domBridge && s->domBridge->activeRoot() != nullptr;
                const bool protRes = isProtectedResidentApp(s->appId);
                const bool protSvc = isProtectedServiceSession(s);
                if (!isFg && !s->hasActiveServices && s->activeServices.empty() && !protRes) return;
                if (!firstSess) out += ",";
                firstSess = false;
                int64_t idleAge = std::max<int64_t>(0, nowMs - s->lastActiveMs);
                bool reapable = !isFg && isIdleHeadlessServiceReapable(s);
                int64_t reapIn = reapable ? std::max<int64_t>(0, 15000 - idleAge) : -1;
                out += "{\"appId\":\"" + jsonEscapeStr(s->appId) +
                       "\",\"foreground\":" + (isFg ? "true" : "false") +
                       ",\"hasMountedUi\":" + (hasMounted ? "true" : "false") +
                       ",\"protectedResident\":" + (protRes ? "true" : "false") +
                       ",\"protectedService\":" + (protSvc ? "true" : "false") +
                       ",\"idleAgeMs\":" + std::to_string(idleAge) +
                       ",\"reapable\":" + (reapable ? "true" : "false") +
                       ",\"reapInMs\":" + std::to_string(reapIn) +
                       ",\"deferredMessages\":" + std::to_string(openfalcon::countDeferredServiceMessages(s->ctx)) +
                       ",\"services\":[";
                bool firstSvc = true;
                for (const std::string &sk : s->activeServices) {
                    if (!firstSvc) out += ",";
                    firstSvc = false;
                    out += "{\"key\":\"" + jsonEscapeStr(sk) +
                           "\",\"persistent\":" + (openfalcon::isServicePersistent(sk) ? "true" : "false") +
                           ",\"bootService\":" + (mNormalizedBootServices.count(sk) ? "true" : "false") +
                           ",\"connections\":" + std::to_string(openfalcon::countServiceConnections(sk)) + "}";
                }
                out += "]}";
            };
            emitSess(mSession.get(), true);
            for (const auto &bg : mBackgroundSessions) {
                emitSess(bg.get(), false);
            }
            out += "],\"ariver\":" + JQuick::exportAriverDiagJson() + "}";
            resp = std::move(out);
        });
        if (!ran) return buildBusyMainThreadJson(uri);
        return resp;
    }

    if (uri == "/logs") {
        std::string act = parseField("action");
        int tail = std::clamp(static_cast<int>(parseNumField("tail", 100.0)), 1, 500);
        if (act == "on" || act == "off") {
            const bool on = (act == "on");
            openfalcon::setVerboseJsLogEnabled(on);
            bool ran = runOnMainThreadTimed([&]() {
                auto syncCtx = [&](JSContext *c) {
                    if (!c) return;
                    JSValue g = JS_GetGlobalObject(c);
                    JS_SetPropertyStr(c, g, "__of_js_log_verbose", JS_NewBool(c, on));
                    JS_FreeValue(c, g);
                };
                if (mSession) syncCtx(mSession->ctx);
                for (const auto &bg : mBackgroundSessions) {
                    if (bg) syncCtx(bg->ctx);
                }
            });
            if (!ran) return buildBusyMainThreadJson(uri);
        }
        return "{\"ret\":0,\"code\":0,\"logs\":" +
               openfalcon::exportJsLogRingJson(static_cast<size_t>(tail), act == "clear") +
               ",\"jsErrors\":" + openfalcon::exportJsErrorDiagJson(32, act == "clear") + "}";
    }

    if (uri == "/doctor") {
        std::string resp;
        bool ran = runOnMainThreadTimed([&]() {
            long vmSizeKb = 0, vmRssKb = 0, rssAnonKb = 0, rssFileKb = 0, vmStkKb = 0, threads = 0;
            if (std::ifstream sifs("/proc/self/status"); sifs.is_open()) {
                std::string line;
                while (std::getline(sifs, line)) {
                    if (line.rfind("VmSize:", 0) == 0) vmSizeKb = std::atol(line.c_str() + 7);
                    else if (line.rfind("VmRSS:", 0) == 0) vmRssKb = std::atol(line.c_str() + 6);
                    else if (line.rfind("RssAnon:", 0) == 0) rssAnonKb = std::atol(line.c_str() + 8);
                    else if (line.rfind("RssFile:", 0) == 0) rssFileKb = std::atol(line.c_str() + 8);
                    else if (line.rfind("VmStk:", 0) == 0) vmStkKb = std::atol(line.c_str() + 6);
                    else if (line.rfind("Threads:", 0) == 0) threads = std::atol(line.c_str() + 8);
                }
            }
            long long stackLimitKb = -1;
            struct rlimit rl{};
            if (getrlimit(RLIMIT_STACK, &rl) == 0 && rl.rlim_cur != RLIM_INFINITY) {
                stackLimitKb = static_cast<long long>(rl.rlim_cur / 1024);
            }
            int64_t totalJsMalloc = 0, totalJsUsed = 0;
            if (mRt) {
                JSMemoryUsage mu{};
                JS_ComputeMemoryUsage(mRt, &mu);
                totalJsMalloc += mu.malloc_size;
                totalJsUsed += mu.memory_used_size;
            }
            for (const auto &bg : mBackgroundSessions) {
                if (bg && bg->rt) {
                    JSMemoryUsage bmu{};
                    JS_ComputeMemoryUsage(bg->rt, &bmu);
                    totalJsMalloc += bmu.malloc_size;
                    totalJsUsed += bmu.memory_used_size;
                }
            }
            for (const auto &rs : mRetiredSessions) {
                if (rs && rs->rt) {
                    JSMemoryUsage rmu{};
                    JS_ComputeMemoryUsage(rs->rt, &rmu);
                    totalJsMalloc += rmu.malloc_size;
                    totalJsUsed += rmu.memory_used_size;
                }
            }
            long long arenaBytes = 0, uordblksBytes = 0, fordblksBytes = 0, hblkhdBytes = 0;
#if defined(__GLIBC__) && !defined(__UCLIBC__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wdeprecated-declarations"
            struct mallinfo mi = mallinfo();
            arenaBytes = static_cast<unsigned int>(mi.arena);
            uordblksBytes = static_cast<unsigned int>(mi.uordblks);
            fordblksBytes = static_cast<unsigned int>(mi.fordblks);
            hblkhdBytes = static_cast<unsigned int>(mi.hblkhd);
#pragma GCC diagnostic pop
#endif
            std::string lastCrashPath;
            struct stat cst{};
            if (stat(g_crashLogPath, &cst) == 0 && cst.st_size > 0) {
                lastCrashPath = g_crashLogPath;
            } else if (stat("/userdisk/openfalcon/last_crash.log", &cst) == 0 && cst.st_size > 0) {
                lastCrashPath = "/userdisk/openfalcon/last_crash.log";
            } else if (stat("/tmp/openfalcon_last_crash.log", &cst) == 0 && cst.st_size > 0) {
                lastCrashPath = "/tmp/openfalcon_last_crash.log";
            }
            std::string out = "{\"ret\":0,\"code\":0";
            out += ",\"device\":{\"boardId\":\"" + jsonEscapeStr(mProfile.boardId) +
                   "\",\"shortModel\":\"" + jsonEscapeStr(mProfile.shortModel) +
                   "\",\"platformId\":\"" + jsonEscapeStr(mProfile.platformId) +
                   "\",\"bits\":" + std::to_string(static_cast<int>(sizeof(void *) * 8)) + "}";
            out += ",\"process\":{\"vmSizeKB\":" + std::to_string(vmSizeKb) +
                   ",\"vmRssKB\":" + std::to_string(vmRssKb) +
                   ",\"rssAnonKB\":" + std::to_string(rssAnonKb) +
                   ",\"rssFileKB\":" + std::to_string(rssFileKb) +
                   ",\"vmStkKB\":" + std::to_string(vmStkKb) +
                   ",\"stackLimitKB\":" + std::to_string(stackLimitKb) +
                   ",\"threads\":" + std::to_string(threads) +
                   ",\"glibcArenaBytes\":" + std::to_string(arenaBytes) +
                   ",\"glibcUsedBytes\":" + std::to_string(uordblksBytes) +
                   ",\"glibcFreeBytes\":" + std::to_string(fordblksBytes) +
                   ",\"glibcMmapBytes\":" + std::to_string(hblkhdBytes) + "}";
            out += ",\"sessions\":{\"activeApp\":\"" + jsonEscapeStr(mCurrentAppId) +
                   "\",\"backgroundCount\":" + std::to_string(mBackgroundSessions.size()) +
                   ",\"retiredCount\":" + std::to_string(mRetiredSessions.size()) +
                   ",\"totalJsMallocBytes\":" + std::to_string(totalJsMalloc) +
                   ",\"totalJsUsedBytes\":" + std::to_string(totalJsUsed) +
                   ",\"lastCrashLog\":\"" + jsonEscapeStr(lastCrashPath) + "\"}";
            out += ",\"fonts\":" + openfalcon::exportFontFallbackDiagJson();
            out += ",\"display\":" + mWindow.exportDisplayDiagJson();
            out += ",\"guardrail\":" + openfalcon::exportGuardrailSummaryJson();
            out += ",\"ariver\":" + JQuick::exportAriverDiagJson();
            out += "}";
            resp = std::move(out);
        });
        if (!ran) return buildBusyMainThreadJson(uri);
        return resp;
    }

    if (uri == "/pkg-diag") {
        std::string resp;
        bool ran = runOnMainThreadTimed([&]() {
            mPkgMgr.reloadIfChanged(parser.ctx);
            auto apps = mPkgMgr.listInstalledApps(parser.ctx, true);
            std::string out = "{\"ret\":0,\"code\":0";
            out += ",\"platformId\":\"" + jsonEscapeStr(mProfile.platformId) +
                   "\",\"theme\":\"" + jsonEscapeStr(mProfile.theme) +
                   "\",\"registryFile\":\"" + jsonEscapeStr(mPkgMgr.registryFilePath()) +
                   "\",\"openfalconPackageCount\":" + std::to_string(apps.size()) +
                   ",\"openfalconPackages\":[";
            for (size_t i = 0; i < apps.size(); ++i) {
                const auto &a = apps[i];
                if (i > 0) out += ",";
                out += "{\"appid\":\"" + jsonEscapeStr(a.appid) +
                       "\",\"name\":\"" + jsonEscapeStr(a.appName) +
                       "\",\"version\":\"" + jsonEscapeStr(a.version) +
                       "\",\"flag\":" + std::to_string(a.flag) +
                       ",\"isThirdParty0x4000\":" + ((a.flag & 0x4000) ? "true" : "false") +
                       ",\"isSystem\":" + (a.isSystem ? "true" : "false") +
                       ",\"installPath\":\"" + jsonEscapeStr(a.installPath) +
                       "\",\"showOnDesktop\":" + (a.showOnDesktop ? "true" : "false") + "}";
            }
            out += "],\"stockBridge\":" + openfalcon::exportStockPackageBridgeDiagJson() + "}";
            resp = std::move(out);
        });
        if (!ran) return buildBusyMainThreadJson(uri);
        return resp;
    }

    if (uri == "/pkg-reload") {
        std::string resp;
        bool ran = runOnMainThreadTimed([&]() {
            openfalcon::StockPkgReloadSummary summary;
            syncPackagesAndNotifyHome(&summary);
            auto emitArr = [&](const std::vector<std::string> &v) {
                std::string s = "[";
                for (size_t i = 0; i < v.size(); ++i) {
                    if (i > 0) s += ",";
                    s += "\"" + jsonEscapeStr(v[i]) + "\"";
                }
                s += "]";
                return s;
            };
            resp = std::string("{\"ret\":0,\"code\":0,\"changed\":") +
                   (summary.changed ? "true" : "false") +
                   ",\"installed\":" + emitArr(summary.installed) +
                   ",\"removed\":" + emitArr(summary.removed) +
                   ",\"updated\":" + emitArr(summary.updated) +
                   ",\"desktopShown\":" + emitArr(summary.desktopShown) +
                   ",\"desktopHidden\":" + emitArr(summary.desktopHidden) + "}";
        });
        if (!ran) return buildBusyMainThreadJson(uri);
        return resp;
    }

    if (uri == "/mod-diag") {
        std::string resp;
        bool ran = runOnMainThreadTimed([&]() {
            auto emitVec = [&](const std::vector<std::string> &v) {
                std::string s = "[";
                for (size_t i = 0; i < v.size(); ++i) {
                    if (i > 0) s += ",";
                    s += "\"" + jsonEscapeStr(v[i]) + "\"";
                }
                s += "]";
                return s;
            };
            std::string out = "{\"ret\":0,\"code\":0,\"sessions\":[";
            bool first = true;
            auto emitSess = [&](const JsSession *s, bool fg) {
                if (!s) return;
                if (!first) out += ",";
                first = false;
                bool consoleOverridden = false;
                if (s->ctx) {
                    JSValue r = JS_Eval(s->ctx,
                        "(typeof console==='object'&&console&&typeof console.log==='function'"
                        "&&String(console.log).indexOf('[native code]')>=0&&typeof __of_orig_console_log==='function'&&console.log!==__of_orig_console_log)",
                        157, "<mod_diag>", JS_EVAL_TYPE_GLOBAL);
                    if (JS_IsException(r)) {
                        JS_FreeValue(s->ctx, JS_GetException(s->ctx));
                    } else {
                        consoleOverridden = (JS_ToBool(s->ctx, r) > 0);
                        JS_FreeValue(s->ctx, r);
                    }
                }
                std::vector<std::string> failedReasons;
                for (const auto &fd : s->failedPluginDiags) {
                    failedReasons.push_back(fd.summary);
                }
                out += "{\"appId\":\"" + jsonEscapeStr(s->appId) +
                       "\",\"foreground\":" + (fg ? "true" : "false") +
                       ",\"workspace\":\"" + jsonEscapeStr(s->workspaceDir) +
                       "\",\"hasNativeJsapi\":" + (s->hasNativeJsapi ? "true" : "false") +
                       ",\"usedExternalCModule\":" + ((s->domBridge && s->domBridge->usedExternalCModule()) ? "true" : "false") +
                       ",\"bootFailed\":" + (s->bootFailed ? "true" : "false") +
                       ",\"guardReason\":\"" + jsonEscapeStr(s->guardReason) +
                       "\",\"consoleOverriddenByPlugin\":" + (consoleOverridden ? "true" : "false") +
                       ",\"loadedPlugins\":" + emitVec(s->loadedPlugins) +
                       ",\"failedPlugins\":" + emitVec(s->failedPlugins) +
                       ",\"failedPluginReasons\":" + emitVec(failedReasons) +
                       ",\"cmodules\":" + emitVec(s->cmoduleNames) +
                       ",\"cmoduleExports\":" + openfalcon::exportCModuleSchemasJson(s->appId) +
                       ",\"activeShims\":" + emitVec(s->activeShims) +
                       ",\"pmPackageListeners\":" +
                       std::to_string(s->ctx ? openfalcon::countJsPackageListeners(s->ctx) : 0) +
                       ",\"compat\":" + openfalcon::exportCompatReportJson(s->appId) + "}";
            };
            emitSess(mSession.get(), true);
            for (const auto &bg : mBackgroundSessions) {
                emitSess(bg.get(), false);
            }
            out += "],\"guardrail\":" + openfalcon::exportGuardrailSummaryJson() +
                   ",\"cmodTrace\":" + openfalcon::exportCModuleTraceJson(30, false) +
                   ",\"jsErrors\":" + openfalcon::exportJsErrorDiagJson(20, false) +
                   ",\"logsTail\":" + openfalcon::exportJsLogRingJson(20, false) + "}";
            resp = std::move(out);
        });
        if (!ran) return buildBusyMainThreadJson(uri);
        return resp;
    }

    if (uri == "/net-diag") {
        auto hexIpv4ToStr = [](const std::string &hex) -> std::string {
            if (hex.size() != 8) return hex;
            uint32_t v = 0;
            if (sscanf(hex.c_str(), "%8x", &v) != 1) return hex;
            struct in_addr ia{};
            ia.s_addr = v;
            char buf[INET_ADDRSTRLEN] = {};
            const char *s = inet_ntop(AF_INET, &ia, buf, sizeof(buf));
            return s ? std::string(s) : hex;
        };
        auto hexIpv6ToStr = [](const std::string &hex) -> std::string {
            if (hex.size() != 32) return hex;
            struct in6_addr ia{};
            for (int w = 0; w < 4; ++w) {
                uint32_t word = 0;
                if (sscanf(hex.c_str() + w * 8, "%8x", &word) != 1) return hex;
                std::memcpy(&ia.s6_addr[w * 4], &word, 4);
            }
            char buf[INET6_ADDRSTRLEN] = {};
            const char *s = inet_ntop(AF_INET6, &ia, buf, sizeof(buf));
            return s ? std::string(s) : hex;
        };
        auto decodeAddrPort = [&](const std::string &tok, bool isV6) -> std::string {
            size_t col = tok.rfind(':');
            if (col == std::string::npos) return tok;
            std::string ipHex = tok.substr(0, col);
            unsigned int port = 0;
            sscanf(tok.substr(col + 1).c_str(), "%x", &port);
            std::string ip = isV6 ? hexIpv6ToStr(ipHex) : hexIpv4ToStr(ipHex);
            return isV6 ? ("[" + ip + "]:" + std::to_string(port))
                        : (ip + ":" + std::to_string(port));
        };
        auto tcpStateName = [](const std::string &stHex) -> const char * {
            unsigned int st = 0;
            sscanf(stHex.c_str(), "%x", &st);
            switch (st) {
                case 1:  return "ESTABLISHED";
                case 2:  return "SYN_SENT";
                case 3:  return "SYN_RECV";
                case 4:  return "FIN_WAIT1";
                case 5:  return "FIN_WAIT2";
                case 6:  return "TIME_WAIT";
                case 7:  return "CLOSE";
                case 8:  return "CLOSE_WAIT";
                case 9:  return "LAST_ACK";
                case 10: return "LISTEN";
                case 11: return "CLOSING";
                default: return "UNKNOWN";
            }
        };

        // 1. Loaded network / crypto / C-runtime libs from /proc/self/maps
        std::vector<std::string> netLibs;
        {
            std::unordered_set<std::string> seen;
            std::ifstream mifs("/proc/self/maps");
            std::string line;
            while (std::getline(mifs, line)) {
                size_t sl = line.find('/');
                if (sl == std::string::npos) continue;
                std::string p = line.substr(sl);
                while (!p.empty() && (p.back() == '\n' || p.back() == '\r' || p.back() == ' ')) {
                    p.pop_back();
                }
                if (p.empty() || !seen.insert(p).second) continue;
                if (p.find("curl") != std::string::npos ||
                    p.find("ssl") != std::string::npos ||
                    p.find("crypto") != std::string::npos ||
                    p.find("mbed") != std::string::npos ||
                    p.find("sqlite") != std::string::npos ||
                    p.find("uClibc") != std::string::npos ||
                    p.find("/libc.") != std::string::npos ||
                    p.find("/libc-") != std::string::npos ||
                    p.find("resolv") != std::string::npos ||
                    p.find("nss_") != std::string::npos ||
                    p.find("jsapi_bridge") != std::string::npos ||
                    p.find("/libs/") != std::string::npos) {
                    netLibs.push_back(std::move(p));
                }
            }
        }

        // 2. DNS nameservers & active IPv4 routes
        std::vector<std::string> nameservers;
        {
            std::ifstream rifs("/etc/resolv.conf");
            std::string line;
            while (std::getline(rifs, line)) {
                if (line.rfind("nameserver", 0) != 0) continue;
                size_t p = 10;
                while (p < line.size() && (line[p] == ' ' || line[p] == '\t')) ++p;
                size_t end = p;
                while (end < line.size() && !std::isspace(static_cast<unsigned char>(line[end]))) ++end;
                if (end > p) nameservers.push_back(line.substr(p, end - p));
            }
        }
        struct RouteInfo {
            std::string iface;
            std::string dest;
            std::string gateway;
            bool isDefault = false;
        };
        std::vector<RouteInfo> routes;
        {
            std::ifstream rtifs("/proc/net/route");
            std::string line;
            std::getline(rtifs, line); // header
            while (std::getline(rtifs, line) && routes.size() < 16) {
                char iface[64] = {}, destHex[16] = {}, gwHex[16] = {};
                if (sscanf(line.c_str(), "%63s %15s %15s", iface, destHex, gwHex) == 3) {
                    if (std::strcmp(iface, "lo") == 0) continue;
                    RouteInfo r;
                    r.iface = iface;
                    r.dest = hexIpv4ToStr(destHex);
                    r.gateway = hexIpv4ToStr(gwHex);
                    r.isDefault = (r.dest == "0.0.0.0" && r.gateway != "0.0.0.0");
                    routes.push_back(std::move(r));
                }
            }
        }

        // 3. TLS CA bundle status
        const char *envCa = std::getenv("CURL_CA_BUNDLE");
        const std::string caPath = (envCa && envCa[0]) ? envCa : "/etc/ssl/certs/ca-certificates.crt";
        struct stat caSt{};
        const bool caExists = (stat(caPath.c_str(), &caSt) == 0);
        const bool caReadable = caExists && (access(caPath.c_str(), R_OK) == 0);
        const long long caSize = caExists ? static_cast<long long>(caSt.st_size) : 0;

        // 4. Owned sockets from /proc/self/fd matched against /proc/self/net/{tcp,tcp6,udp,udp6}
        std::unordered_set<std::string> ownedSocketInodes;
        if (DIR *fddir = opendir("/proc/self/fd")) {
            struct dirent *de = nullptr;
            char linkBuf[256];
            while ((de = readdir(fddir)) != nullptr) {
                if (de->d_name[0] == '.') continue;
                std::string fdPath = std::string("/proc/self/fd/") + de->d_name;
                ssize_t n = readlink(fdPath.c_str(), linkBuf, sizeof(linkBuf) - 1);
                if (n > 8) {
                    linkBuf[n] = '\0';
                    if (std::strncmp(linkBuf, "socket:[", 8) == 0) {
                        char *rb = std::strchr(linkBuf + 8, ']');
                        if (rb) {
                            *rb = '\0';
                            ownedSocketInodes.emplace(linkBuf + 8);
                        }
                    }
                }
            }
            closedir(fddir);
        }
        struct NetSocketInfo {
            std::string proto;
            std::string local;
            std::string remote;
            std::string state;
            std::string inode;
        };
        std::vector<NetSocketInfo> sockets;
        struct NetTableSpec {
            const char *proto;
            const char *path;
            bool isV6;
        };
        static constexpr NetTableSpec kNetTables[] = {
            {"tcp",  "/proc/self/net/tcp",  false},
            {"tcp6", "/proc/self/net/tcp6", true},
            {"udp",  "/proc/self/net/udp",  false},
            {"udp6", "/proc/self/net/udp6", true},
        };
        for (const auto &tbl : kNetTables) {
            if (ownedSocketInodes.empty()) break;
            std::ifstream nifs(tbl.path);
            if (!nifs.is_open()) continue;
            std::string line;
            std::getline(nifs, line); // header
            while (std::getline(nifs, line) && sockets.size() < 64) {
                char localTok[80] = {}, remTok[80] = {}, stHex[16] = {}, inodeBuf[32] = {};
                // Format: sl local_address rem_address st tx_queue:rx_queue tr:tm->when retrnsmt uid timeout inode ...
                int parsed = sscanf(line.c_str(), " %*d: %79s %79s %15s %*s %*s %*s %*u %*d %31s",
                                    localTok, remTok, stHex, inodeBuf);
                if (parsed == 4 && ownedSocketInodes.count(inodeBuf) > 0) {
                    NetSocketInfo si;
                    si.proto = tbl.proto;
                    si.local = decodeAddrPort(localTok, tbl.isV6);
                    si.remote = decodeAddrPort(remTok, tbl.isV6);
                    si.state = tcpStateName(stHex);
                    si.inode = inodeBuf;
                    sockets.push_back(std::move(si));
                }
            }
        }

        // 5. Thread names, states & wchan
        struct ThreadInfo {
            std::string tid;
            std::string name;
            std::string state;
            std::string wchan;
        };
        std::vector<ThreadInfo> threads;
        if (DIR *tdir = opendir("/proc/self/task")) {
            struct dirent *de = nullptr;
            while ((de = readdir(tdir)) != nullptr && threads.size() < 64) {
                if (de->d_name[0] < '0' || de->d_name[0] > '9') continue;
                ThreadInfo ti;
                ti.tid = de->d_name;
                std::string base = std::string("/proc/self/task/") + ti.tid;
                if (std::ifstream cifs(base + "/comm"); cifs.is_open()) {
                    std::getline(cifs, ti.name);
                    while (!ti.name.empty() && (ti.name.back() == '\n' || ti.name.back() == '\r')) {
                        ti.name.pop_back();
                    }
                }
                if (std::ifstream sifs(base + "/stat"); sifs.is_open()) {
                    std::string sl;
                    std::getline(sifs, sl);
                    size_t rp = sl.rfind(')');
                    if (rp != std::string::npos && rp + 2 < sl.size()) {
                        ti.state = std::string(1, sl[rp + 2]);
                    }
                }
                if (std::ifstream wifs(base + "/wchan"); wifs.is_open()) {
                    std::getline(wifs, ti.wchan);
                    while (!ti.wchan.empty() && (ti.wchan.back() == '\n' || ti.wchan.back() == '\r')) {
                        ti.wchan.pop_back();
                    }
                }
                threads.push_back(std::move(ti));
            }
            closedir(tdir);
        }

        // 6. Optional quick check (non-blocking if main thread is busy) for Vue __ob__ pollution
        std::string vuePollutedStatus = "skipped";
        runOnMainThreadTimed([&]() {
            if (!mSession || !mSession->ctx) {
                vuePollutedStatus = "no_session";
                return;
            }
            bool hasBridgeMod = false;
            for (const auto &cn : mSession->cmoduleNames) {
                if (cn == "bridge") {
                    hasBridgeMod = true;
                    break;
                }
            }
            if (!hasBridgeMod) {
                vuePollutedStatus = "no_bridge_cmodule";
                return;
            }
            static const char *kCheckJs =
                "(function(){"
                "var b=typeof require==='function'?require('bridge'):null;"
                "if(!b)return 'missing';"
                "if(b.__ob__)return 'polluted:bridge';"
                "for(var k in b){try{var v=b[k];if(v&&typeof v==='object'&&v.__ob__)return 'polluted:bridge.'+k;}catch(e){}}"
                "return 'clean';"
                "})()";
            JSValue r = JS_Eval(mSession->ctx, kCheckJs, std::strlen(kCheckJs), "<net_diag>", JS_EVAL_TYPE_GLOBAL);
            if (JS_IsException(r)) {
                JS_FreeValue(mSession->ctx, JS_GetException(mSession->ctx));
                vuePollutedStatus = "eval_error";
            } else {
                const char *cs = JS_ToCString(mSession->ctx, r);
                vuePollutedStatus = cs ? cs : "unknown";
                if (cs) JS_FreeCString(mSession->ctx, cs);
                JS_FreeValue(mSession->ctx, r);
            }
        }, 500);

        std::string out = "{\"ret\":0,\"code\":0";
        out += ",\"process\":{\"pid\":" + std::to_string(static_cast<int>(getpid())) +
               ",\"bits\":" + std::to_string(static_cast<int>(sizeof(void *) * 8)) +
               ",\"isSubEngine\":" + (mIsSubEngine ? "true" : "false") +
               ",\"activeApp\":\"" + jsonEscapeStr(curApp) + "\"}";
        out += ",\"cmoduleVueIntegrity\":\"" + jsonEscapeStr(vuePollutedStatus) + "\"";
        out += ",\"loadedNetLibs\":[";
        for (size_t i = 0; i < netLibs.size(); ++i) {
            if (i > 0) out += ",";
            out += "\"" + jsonEscapeStr(netLibs[i]) + "\"";
        }
        out += "],\"dns\":{\"nameservers\":[";
        for (size_t i = 0; i < nameservers.size(); ++i) {
            if (i > 0) out += ",";
            out += "\"" + jsonEscapeStr(nameservers[i]) + "\"";
        }
        out += "],\"routes\":[";
        for (size_t i = 0; i < routes.size(); ++i) {
            if (i > 0) out += ",";
            out += "{\"iface\":\"" + jsonEscapeStr(routes[i].iface) +
                   "\",\"dest\":\"" + jsonEscapeStr(routes[i].dest) +
                   "\",\"gateway\":\"" + jsonEscapeStr(routes[i].gateway) +
                   "\",\"default\":" + (routes[i].isDefault ? "true" : "false") + "}";
        }
        out += "]}";
        out += ",\"tls\":{\"caBundlePath\":\"" + jsonEscapeStr(caPath) +
               "\",\"exists\":" + (caExists ? "true" : "false") +
               ",\"readable\":" + (caReadable ? "true" : "false") +
               ",\"sizeBytes\":" + std::to_string(caSize) + "}";
        out += ",\"sockets\":[";
        for (size_t i = 0; i < sockets.size(); ++i) {
            if (i > 0) out += ",";
            out += "{\"proto\":\"" + sockets[i].proto +
                   "\",\"local\":\"" + jsonEscapeStr(sockets[i].local) +
                   "\",\"remote\":\"" + jsonEscapeStr(sockets[i].remote) +
                   "\",\"state\":\"" + sockets[i].state +
                   "\",\"inode\":\"" + sockets[i].inode + "\"}";
        }
        out += "],\"threads\":[";
        for (size_t i = 0; i < threads.size(); ++i) {
            if (i > 0) out += ",";
            out += "{\"tid\":" + threads[i].tid +
                   ",\"name\":\"" + jsonEscapeStr(threads[i].name) +
                   "\",\"state\":\"" + jsonEscapeStr(threads[i].state) +
                   "\",\"wchan\":\"" + jsonEscapeStr(threads[i].wchan) + "\"}";
        }
        out += "],\"jsErrors\":" + openfalcon::exportJsErrorDiagJson(20, false) + "}";
        return out;
    }

    if (uri == "/ime-diag") {
        std::string act = parseField("action");
        if (act.empty()) act = "status";
        std::string txt = parseField("text");
        std::string resp;
        bool ran = runOnMainThreadTimed([&]() {
            if (act == "voice-toggle") {
                mWindow.triggerImeVoiceToggle();
            } else if (act == "voice-start" || act == "voice-stop" || act == "voice-cancel") {
                uint32_t code = (act == "voice-start") ? 1u : ((act == "voice-stop") ? 2u : 3u);
#if !defined(OF_DISPLAY_SHM_PROXY)
                if (mProfile.quirks.useStockFalconSidecar) {
                    if (ensureStockSidecarAlive(/*waitFirstFrame=*/false) && mStockCoord.sidecar()) {
                        mStockCoord.sidecar()->sendVoiceControl(code);
                    }
                    mWindow.setImeVoiceState(code == 1u, code == 2u);
                } else
#endif
                {
#if defined(OF_PLATFORM_YOUDAO_STOCK)
                    openfalcon::StockOcrVoiceBridge::instance().controlVoice(
                        static_cast<openfalcon::StockVoiceAction>(code));
                    mWindow.setImeVoiceState(
                        openfalcon::StockOcrVoiceBridge::instance().isVoiceRecording(), false);
#endif
                }
            } else if (act == "test-ocr") {
#if !defined(OF_DISPLAY_SHM_PROXY)
                if (mProfile.quirks.useStockFalconSidecar) {
                    if (ensureStockSidecarAlive(/*waitFirstFrame=*/false) && mStockCoord.sidecar()) {
                        mStockCoord.sidecar()->sendInjectTestOcr(txt);
                    }
                } else
#endif
                {
#if defined(OF_PLATFORM_YOUDAO_STOCK)
                    openfalcon::StockOcrVoiceBridge::instance().injectSyntheticOcrForTest(txt);
#endif
                }
            } else if (act == "remote-accept") {
                mWindow.triggerImeActionForDiag("__REMOTE_ACCEPT_INSERT__");
            } else if (act == "remote-replace") {
                mWindow.triggerImeActionForDiag("__REMOTE_ACCEPT_REPLACE__");
            } else if (act == "remote-submit") {
                mWindow.triggerImeActionForDiag("__REMOTE_ACCEPT_SUBMIT__");
            } else if (act == "remote-reject") {
                mWindow.triggerImeActionForDiag("__REMOTE_REJECT__");
            }
            resp = "{\"ret\":0,\"code\":0,\"imeActive\":" +
                   std::string(mWindow.isImeActive() ? "true" : "false") +
                   ",\"voiceRecording\":" +
                   std::string(mWindow.isImeVoiceRecording() ? "true" : "false") +
                   ",\"hasVoiceSpan\":" +
                   std::string(mWindow.hasImeVoicePartialSpan() ? "true" : "false") +
                   ",\"localSendListening\":" +
                   std::string(mImeLocalSend.isRunning() ? "true" : "false") +
                   ",\"localSendPort\":" + std::to_string(mImeLocalSend.boundPort()) +
                   ",\"localSendAddr\":\"" + jsonEscapeStr(mImeLocalSend.addressHint()) + "\"" +
                   ",\"hasPendingRemote\":" +
                   std::string(mWindow.hasImePendingRemoteText() ? "true" : "false") +
                   ",\"imeText\":\"" + jsonEscapeStr(mWindow.imeText()) + "\"}";
        });
        if (!ran) return buildBusyMainThreadJson(uri);
        return resp;
    }

    return "{\"ret\":-1,\"code\":-1,\"message\":\"unknown endpoint\"}";
}

std::string RuntimeHost::serializeDomTreeJson(openfalcon::DomBridge *dom,
                                 const std::string &appId,
                                 bool includeOverflow) {
    const int sw = mWindow.logicalWidth();
    const int sh = mWindow.logicalHeight();
    if (!dom || !dom->activeRoot()) {
        return "{\"ret\":0,\"code\":0,\"app\":\"" + jsonEscapeStr(appId) +
               "\",\"screenWidth\":" + std::to_string(sw) +
               ",\"screenHeight\":" + std::to_string(sh) +
               ",\"root\":null,\"nodeCount\":0,\"overflowNodes\":[]}";
    }
    dom->ensureLayout();
    std::string out = "{\"ret\":0,\"code\":0,\"app\":\"" + jsonEscapeStr(appId) +
                      "\",\"screenWidth\":" + std::to_string(sw) +
                      ",\"screenHeight\":" + std::to_string(sh) + ",\"root\":";
    int emitted = 0;
    constexpr int kMaxNodes = 600;
    struct OverflowRec {
        int id;
        std::string tag;
        float x, y, w, h;
        std::string reason;
    };
    std::vector<OverflowRec> overflows;
    auto dumpNode = [&](auto &self, openfalcon::DomNode *n, bool insideScroller) -> void {
        if (!n || emitted >= kMaxNodes) {
            out += "null";
            return;
        }
        ++emitted;
        const auto &l = n->layout;
        const auto &s = n->style;
        char buf[384];
        snprintf(buf, sizeof(buf),
                 "{\"id\":%d,\"tag\":\"%s\",\"x\":%.1f,\"y\":%.1f,\"w\":%.1f,\"h\":%.1f,"
                 "\"cw\":%.1f,\"ch\":%.1f,\"sx\":%.1f,\"sy\":%.1f,\"fs\":%.1f,\"lh\":%.1f,"
                 "\"dir\":\"%s\",\"none\":%s,\"ov\":%s,\"clk\":%s,\"iclk\":%s",
                 n->id, jsonEscapeStr(n->tag).c_str(),
                 l.x, l.y, l.w, l.h, l.contentW, l.contentH, n->scrollX, n->scrollY,
                 s.fontSize, s.lineHeight,
                 (s.flexDirection == openfalcon::FlexDir::Row) ? "row" : "col",
                 s.displayNone ? "true" : "false",
                 s.overflowHidden ? "true" : "false",
                 n->hasEventClick ? "true" : "false",
                 n->hasEventItemClick ? "true" : "false");
        out += buf;
        if (includeOverflow && !s.displayNone && !insideScroller && overflows.size() < 64) {
            std::string reason;
            if (l.x < -1.0f) reason = "left_clip";
            else if (l.y < -1.0f) reason = "top_clip";
            else if (l.x + l.w > static_cast<float>(sw) + 1.0f) reason = "right_overflow";
            else if (l.y + l.h > static_cast<float>(sh) + 1.0f) reason = "bottom_overflow";
            if (!reason.empty()) {
                overflows.push_back(OverflowRec{n->id, n->tag, l.x, l.y, l.w, l.h, reason});
            }
        }
        std::string txt = n->text;
        if (txt.empty() && n->attrs.count("value")) txt = n->attrs.at("value");
        if (!txt.empty()) {
            if (txt.size() > 80) {
                size_t cut = 80;
                while (cut > 0 && (static_cast<unsigned char>(txt[cut]) & 0xC0) == 0x80) {
                    --cut;
                }
                txt.resize(cut);
            }
            out += ",\"txt\":\"" + jsonEscapeStr(txt) + "\"";
        }
        if (auto itSrc = n->attrs.find("src"); itSrc != n->attrs.end() && !itSrc->second.empty()) {
            out += ",\"src\":\"" + jsonEscapeStr(itSrc->second) + "\"";
        }
        if (auto itPr = n->attrs.find("pseudoRef"); itPr != n->attrs.end() && !itPr->second.empty()) {
            out += ",\"pseudoRef\":\"" + jsonEscapeStr(itPr->second) + "\"";
        }
        const bool nextInsideScroller = insideScroller || n->tag == "scroller" || n->tag == "list";
        if (!n->children.empty() && emitted < kMaxNodes) {
            out += ",\"children\":[";
            for (size_t i = 0; i < n->children.size(); ++i) {
                if (i > 0) out += ",";
                if (emitted >= kMaxNodes) {
                    out += "{\"truncated\":true}";
                    break;
                }
                self(self, n->children[i], nextInsideScroller);
            }
            out += "]";
        }
        out += "}";
    };
    dumpNode(dumpNode, dom->activeRoot(), false);
    out += ",\"nodeCount\":" + std::to_string(emitted);
    if (includeOverflow) {
        out += ",\"overflowNodes\":[";
        for (size_t i = 0; i < overflows.size(); ++i) {
            const auto &ov = overflows[i];
            if (i > 0) out += ",";
            char obuf[256];
            snprintf(obuf, sizeof(obuf),
                     "{\"id\":%d,\"tag\":\"%s\",\"x\":%.1f,\"y\":%.1f,\"w\":%.1f,\"h\":%.1f,\"reason\":\"%s\"}",
                     ov.id, jsonEscapeStr(ov.tag).c_str(), ov.x, ov.y, ov.w, ov.h, ov.reason.c_str());
            out += obuf;
        }
        out += "]";
    }
    out += "}";
    return out;
}


} // namespace openfalcon::runtime_internal
