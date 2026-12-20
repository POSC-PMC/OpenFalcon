// SPDX-License-Identifier: MIT
#include "runtime_host.h"

namespace openfalcon::runtime_internal {

bool RuntimeHost::isValidShellProviderDir(const std::string &pkgDir,
                             const openfalcon::AppOpenFalconManifest &ofm,
                             const std::string &expectedRole) const {
    if (pkgDir.empty()) return false;
    if (expectedRole == "launcher" && !ofm.isLauncherRole()) return false;
    if (expectedRole == "sysui" && !ofm.isSysUiRole()) return false;
    if (ofm.runtime == "flutter-v1" && !openfalcon::isFlutterV1AddonInstalled()) {
        return false;
    }
    return true;
}

openfalcon::AppOpenFalconManifest RuntimeHost::loadManifestForApp(const std::string &appId, std::string *outPkgDir) {
    if (outPkgDir) outPkgDir->clear();
    if (appId.empty()) return {};
    if (appId == "openpen-home" || appId == "openfalcon-sysui" || appId == "openfalcon-video") {
        std::string bdir = resolveBuiltinAppDir(appId);
        if (outPkgDir) *outPkgDir = bdir;
        return bdir.empty() ? openfalcon::AppOpenFalconManifest{} : openfalcon::parseAppOpenFalconManifest(bdir);
    }
    if (JsSession *live = findLiveSession(appId)) {
        if (outPkgDir) *outPkgDir = live->workspaceDir;
        if (live->ofManifest.present) return live->ofManifest;
        if (!live->workspaceDir.empty()) return openfalcon::parseAppOpenFalconManifest(live->workspaceDir);
    }
    openfalcon::MiniAppInfo info;
    if (findAppFast(appId, info) && !info.pkgDir.empty()) {
        if (outPkgDir) *outPkgDir = info.pkgDir;
        return openfalcon::parseAppOpenFalconManifest(info.pkgDir);
    }
    return {};
}

std::string RuntimeHost::builtinSysUiAppId() const {
    if (!resolveBuiltinAppDir("openfalcon-sysui").empty()) {
        return "openfalcon-sysui";
    }
    return !mProfile.stockTopPanelAppId.empty() ? mProfile.stockTopPanelAppId : std::string("openfalcon-sysui");
}

bool RuntimeHost::resolveSysUiTarget(const std::string &surface,
                        bool forceBuiltin,
                        std::string &outAppId,
                        std::string &outPage) {
    const std::string builtinId = builtinSysUiAppId();
    const std::string defaultPage =
        (surface == "tasks") ? std::string("tasks")
      : (surface == "settings") ? std::string("settings")
                                : std::string("index");

    if (forceBuiltin) {
        outAppId = builtinId;
        outPage = defaultPage;
        return !outAppId.empty();
    }

    const auto prefs = openfalcon::loadShellPrefs(mProfile);
    if (prefs.shellMode == "stock" && !mProfile.quirks.useStockFalconSidecar &&
        !mProfile.stockTopPanelAppId.empty()) {
        outAppId = mProfile.stockTopPanelAppId;
        outPage = defaultPage;
        return true;
    }

    const std::string selSysUi =
        prefs.selectedSysUiAppId.empty() ? std::string("openfalcon-sysui") : prefs.selectedSysUiAppId;
    if (selSysUi == "openfalcon-sysui") {
        outAppId = builtinId;
        outPage = defaultPage;
        return !outAppId.empty();
    }

    std::string pkgDir;
    const auto ofm = loadManifestForApp(selSysUi, &pkgDir);
    if (!isValidShellProviderDir(pkgDir, ofm, "sysui")) {
        outAppId = builtinId;
        outPage = defaultPage;
        return !outAppId.empty();
    }

    if (surface == "tasks") {
        if (!ofm.sysui.tasks.empty()) {
            outAppId = selSysUi;
            outPage = ofm.sysui.tasks;
        } else {
            outAppId = builtinId;
            outPage = "tasks";
        }
        return !outAppId.empty();
    }
    if (surface == "settings") {
        if (!ofm.sysui.settings.empty()) {
            outAppId = selSysUi;
            outPage = ofm.sysui.settings;
        } else {
            outAppId = builtinId;
            outPage = "settings";
        }
        return !outAppId.empty();
    }

    outAppId = selSysUi;
    outPage = ofm.sysui.shade.empty() ? std::string("index") : ofm.sysui.shade;
    return !outAppId.empty();
}

void RuntimeHost::validateAndSyncShellPrefs(bool toastOnFallback) {
    if (mIsSubEngine) return;
    openfalcon::ShellPreferences prefs = openfalcon::loadShellPrefs(mProfile);
    bool dirty = false;
    std::string fallbackMsg;

    if (prefs.selectedHomeAppId.empty()) {
        prefs.selectedHomeAppId = "openpen-home";
        dirty = true;
    } else if (prefs.selectedHomeAppId != "openpen-home") {
        std::string pkgDir;
        const auto ofm = loadManifestForApp(prefs.selectedHomeAppId, &pkgDir);
        if (!isValidShellProviderDir(pkgDir, ofm, "launcher")) {
            if (!resolveBuiltinAppDir("openpen-home").empty()) {
                prefs.selectedHomeAppId = "openpen-home";
                dirty = true;
                fallbackMsg = "三方桌面不可用，已恢复默认桌面";
            }
        }
    }
    if (prefs.selectedHomeAppId == "openpen-home" && resolveBuiltinAppDir("openpen-home").empty() &&
        !mProfile.stockHomeAppId.empty()) {
        prefs.shellMode = "stock";
    }

    if (prefs.selectedSysUiAppId.empty()) {
        prefs.selectedSysUiAppId = "openfalcon-sysui";
        dirty = true;
    } else if (prefs.selectedSysUiAppId != "openfalcon-sysui") {
        std::string pkgDir;
        const auto ofm = loadManifestForApp(prefs.selectedSysUiAppId, &pkgDir);
        if (!isValidShellProviderDir(pkgDir, ofm, "sysui")) {
            prefs.selectedSysUiAppId = "openfalcon-sysui";
            dirty = true;
            if (fallbackMsg.empty()) {
                fallbackMsg = "三方 SysUI 不可用，已恢复默认控制中心";
            }
        }
    }

    if (dirty) {
        openfalcon::saveShellPrefs(prefs, mProfile);
    }
    openfalcon::applyShellPrefsToProfile(mProfile, prefs);
    if (mProfile.topPanelAppId == "openfalcon-sysui" && resolveBuiltinAppDir("openfalcon-sysui").empty() &&
        !mProfile.stockTopPanelAppId.empty()) {
        mProfile.topPanelAppId = mProfile.stockTopPanelAppId;
    }
    openfalcon::setActiveDeviceProfile(mProfile);
    {
        std::lock_guard<std::mutex> lk(mControlMutex);
        mHomeAppId = mProfile.defaultHomeAppId;
    }
    if (toastOnFallback && !fallbackMsg.empty()) {
        mWindow.showToast(fallbackMsg, 2400);
    }
}

openfalcon::ShellConfigSnapshot RuntimeHost::buildShellConfigSnapshot() {
    openfalcon::ShellConfigSnapshot snap;
    const auto prefs = openfalcon::loadShellPrefs(mProfile);
    snap.shellMode = (prefs.shellMode == "stock" && !mProfile.stockHomeAppId.empty())
                         ? std::string("stock")
                         : std::string("openfalcon");
    snap.stockShellAvailable = !mProfile.stockHomeAppId.empty();
    snap.activeHomeAppId = currentHomeAppId();
    snap.selectedHomeAppId =
        prefs.selectedHomeAppId.empty() ? std::string("openpen-home") : prefs.selectedHomeAppId;
    snap.activeSysUiAppId = mProfile.topPanelAppId;
    snap.selectedSysUiAppId =
        prefs.selectedSysUiAppId.empty() ? std::string("openfalcon-sysui") : prefs.selectedSysUiAppId;
    snap.stockHomeAppId = mProfile.stockHomeAppId;

    if (!resolveBuiltinAppDir("openpen-home").empty()) {
        openfalcon::ShellProviderInfo bi;
        bi.appid = "openpen-home";
        bi.appName = "OpenFalcon 桌面";
        bi.version = "2.0.0";
        bi.pkgDir = resolveBuiltinAppDir("openpen-home");
        bi.role = "launcher";
        bi.runtime = "quickjs";
        bi.isBuiltin = true;
        snap.launchers.push_back(std::move(bi));
    }
    if (!resolveBuiltinAppDir("openfalcon-sysui").empty()) {
        openfalcon::ShellProviderInfo bi;
        bi.appid = "openfalcon-sysui";
        bi.appName = "控制与通知中心";
        bi.version = "1.0.0";
        bi.pkgDir = resolveBuiltinAppDir("openfalcon-sysui");
        bi.role = "sysui";
        bi.runtime = "quickjs";
        bi.isBuiltin = true;
        bi.shadePage = "index";
        bi.tasksPage = "tasks";
        bi.settingsPage = "settings";
        snap.sysuis.push_back(std::move(bi));
    }

    std::vector<openfalcon::ShellProviderInfo> installed;
    {
        TempJsParser parser;
        installed = mPkgMgr.listInstalledShellProviders(parser.ctx);
    }
    for (auto &sp : installed) {
        if (sp.runtime == "flutter-v1" && !openfalcon::isFlutterV1AddonInstalled()) {
            continue;
        }
        if (sp.role == "launcher") {
            snap.launchers.push_back(std::move(sp));
        } else if (sp.role == "sysui") {
            snap.sysuis.push_back(std::move(sp));
        }
    }

    snap.selectedHomeAppName = snap.selectedHomeAppId;
    for (const auto &l : snap.launchers) {
        if (l.appid == snap.selectedHomeAppId) {
            snap.selectedHomeAppName = l.appName;
            break;
        }
    }
    snap.selectedSysUiAppName = snap.selectedSysUiAppId;
    for (const auto &s : snap.sysuis) {
        if (s.appid == snap.selectedSysUiAppId) {
            snap.selectedSysUiAppName = s.appName;
            break;
        }
    }
    return snap;
}

bool RuntimeHost::checkCallerShellPermission(const std::string &callerAppId,
                                const std::string &permSpec,
                                const std::string &apiName) {
    if (permSpec.empty()) return true;
    if (callerAppId.empty() || callerAppId == "openpen-home" ||
        callerAppId == "openfalcon-sysui" || callerAppId == "8080261207849201" ||
        (!mProfile.stockHomeAppId.empty() && callerAppId == mProfile.stockHomeAppId) ||
        (!mProfile.stockTopPanelAppId.empty() && callerAppId == mProfile.stockTopPanelAppId)) {
        return true;
    }
    const auto prefs = openfalcon::loadShellPrefs(mProfile);
    const auto ofm = loadManifestForApp(callerAppId);

    auto hasSinglePerm = [&](const std::string &p) -> bool {
        if (p.empty()) return true;
        if (p == "shell.launcher" && callerAppId == prefs.selectedHomeAppId) return true;
        if (p == "shell.sysui" && callerAppId == prefs.selectedSysUiAppId) return true;
        return ofm.hasPermission(p);
    };

    bool granted = false;
    size_t pos = 0;
    while (pos <= permSpec.size()) {
        size_t bar = permSpec.find('|', pos);
        std::string tok = (bar == std::string::npos) ? permSpec.substr(pos)
                                                     : permSpec.substr(pos, bar - pos);
        if (hasSinglePerm(tok)) {
            granted = true;
            break;
        }
        if (bar == std::string::npos) break;
        pos = bar + 1;
    }
    if (granted) return true;

    const auto effGuard = openfalcon::resolveEffectiveGuardrailMode(callerAppId);
    if (effGuard == openfalcon::GuardrailMode::Off) {
        return true;
    }
    // Empty apiName indicates a silent capability check (e.g. branching app-local
    // stop vs global stop, or checking shell privilege alongside self-session ownership).
    if (apiName.empty()) {
        return false;
    }
    const bool block = (effGuard == openfalcon::GuardrailMode::Enforce);
    openfalcon::recordGuardrailEvent(
        callerAppId, "shell_permission", apiName,
        block ? "blocked" : "warned", permSpec,
        "Missing manifest permission: " + permSpec, "openfalcon");
    return !block;
}

void RuntimeHost::setShellModeOnMain(const std::string &mode) {
    openfalcon::ShellPreferences prefs = openfalcon::loadShellPrefs(mProfile);
    std::string req = mode;
    if (req == "custom") req = "openfalcon";
    if (req == "toggle") {
        req = (prefs.shellMode == "stock") ? "openfalcon" : "stock";
    }
    const std::string norm = (req == "stock" && !mProfile.stockHomeAppId.empty()) ? "stock" : "openfalcon";
    prefs.shellMode = norm;
    if (norm == "openfalcon") {
        if (prefs.selectedHomeAppId != "openpen-home") {
            std::string pkgDir;
            const auto ofm = loadManifestForApp(prefs.selectedHomeAppId, &pkgDir);
            if (!isValidShellProviderDir(pkgDir, ofm, "launcher")) {
                prefs.selectedHomeAppId = "openpen-home";
            }
        }
        if (prefs.selectedHomeAppId == "openpen-home" && resolveBuiltinAppDir("openpen-home").empty()) {
            mWindow.showToast("未安装 OpenFalcon 桌面资源", 2200);
            return;
        }
    }
    openfalcon::saveShellPrefs(prefs, mProfile);
    openfalcon::applyShellPrefsToProfile(mProfile, prefs);
    if (mProfile.topPanelAppId == "openfalcon-sysui" && resolveBuiltinAppDir("openfalcon-sysui").empty()) {
        mProfile.topPanelAppId = mProfile.stockTopPanelAppId;
    }
    openfalcon::setActiveDeviceProfile(mProfile);
    {
        std::lock_guard<std::mutex> lk(mControlMutex);
        mHomeAppId = mProfile.defaultHomeAppId;
    }
    mAppBackStack.clear();
    syncPackagesAndNotifyHome();
#if !defined(OF_DISPLAY_SHM_PROXY)
    if (norm != "stock") {
        mStockCoord.cancelPrewarm();
        if (mStockCoord.sidecar()) {
            mStockCoord.markHiddenIfNeeded(monotonicNowMs());
        }
    } else {
        mStockCoord.resetHiddenTimer();
    }
    if (mStockCoord.sidecar()) {
        mStockCoord.sidecar()->sendSetShellMode(norm == "stock");
    }
#endif
    if (!mProfile.topPanelAppId.empty() && mProfile.memory.maxIdleBackgroundApps > 0) {
        mTopPanelPrewarmPending = true;
        mTopPanelPrewarmDueMs = monotonicNowMs() + 500;
    }
    launchApp(mHomeAppId, "index", /*forceCloseCurrent=*/true, /*recordBackStack=*/false);
}

bool RuntimeHost::selectHomeAppOnMain(const std::string &appId, bool activateNow) {
    if (appId.empty()) return false;
    if (appId == "openpen-home") {
        if (resolveBuiltinAppDir("openpen-home").empty()) {
            mWindow.showToast("未找到内置 OpenFalcon 桌面", 2200);
            return false;
        }
    } else {
        std::string pkgDir;
        const auto ofm = loadManifestForApp(appId, &pkgDir);
        if (!isValidShellProviderDir(pkgDir, ofm, "launcher")) {
            mWindow.showToast("该应用未声明有效 launcher 桌面角色", 2200);
            return false;
        }
    }

    openfalcon::ShellPreferences prefs = openfalcon::loadShellPrefs(mProfile);
    const std::string prevSelected = prefs.selectedHomeAppId;
    prefs.selectedHomeAppId = appId;
    if (activateNow) {
        prefs.shellMode = "openfalcon";
    }
    openfalcon::saveShellPrefs(prefs, mProfile);
    openfalcon::applyShellPrefsToProfile(mProfile, prefs);
    openfalcon::setActiveDeviceProfile(mProfile);
    {
        std::lock_guard<std::mutex> lk(mControlMutex);
        mHomeAppId = mProfile.defaultHomeAppId;
    }
    if (prevSelected != appId && !prevSelected.empty() &&
        !(mSession && mSession->appId == prevSelected)) {
        stopAppById(prevSelected);
    }
    syncPackagesAndNotifyHome();
#if !defined(OF_DISPLAY_SHM_PROXY)
    if (activateNow) {
        mStockCoord.cancelPrewarm();
        if (mStockCoord.sidecar()) {
            mStockCoord.sidecar()->sendSetShellMode(false);
            mStockCoord.markHiddenIfNeeded(monotonicNowMs());
        }
    }
#endif
    if (activateNow) {
        mAppBackStack.clear();
        launchApp(mHomeAppId, "index", /*forceCloseCurrent=*/true, /*recordBackStack=*/false);
    }
    return true;
}

bool RuntimeHost::selectSysUiAppOnMain(const std::string &appId) {
    if (appId.empty()) return false;
    if (appId == "openfalcon-sysui") {
        if (resolveBuiltinAppDir("openfalcon-sysui").empty()) {
            mWindow.showToast("未找到内置控制中心", 2200);
            return false;
        }
    } else {
        std::string pkgDir;
        const auto ofm = loadManifestForApp(appId, &pkgDir);
        if (!isValidShellProviderDir(pkgDir, ofm, "sysui")) {
            mWindow.showToast("该应用未声明有效 sysui 角色", 2200);
            return false;
        }
    }

    openfalcon::ShellPreferences prefs = openfalcon::loadShellPrefs(mProfile);
    const std::string prevSysUi = prefs.selectedSysUiAppId;
    prefs.selectedSysUiAppId = appId;
    openfalcon::saveShellPrefs(prefs, mProfile);
    openfalcon::applyShellPrefsToProfile(mProfile, prefs);
    openfalcon::setActiveDeviceProfile(mProfile);
    if (prevSysUi != appId && !prevSysUi.empty()) {
        for (size_t i = 0; i < mBackgroundSessions.size(); ++i) {
            if (mBackgroundSessions[i] && mBackgroundSessions[i]->appId == prevSysUi &&
                !mBackgroundSessions[i]->hasActiveServices) {
                auto dead = std::move(mBackgroundSessions[i]);
                mBackgroundSessions.erase(mBackgroundSessions.begin() + static_cast<std::ptrdiff_t>(i));
                destroySession(std::move(dead));
                break;
            }
        }
    }
    syncPackagesAndNotifyHome();
    if (!mProfile.topPanelAppId.empty() && mProfile.memory.maxIdleBackgroundApps > 0) {
        mTopPanelPrewarmPending = true;
        mTopPanelPrewarmDueMs = monotonicNowMs() + 250;
    }
    return true;
}

std::string RuntimeHost::resolveStockSettingsAppId() {
    std::string resolved = resolveAppAlias("SETTING");
    if (!resolved.empty() && resolved != "SETTING") return resolved;
    return "8080272425914438";
}

std::string RuntimeHost::currentHomeAppId() const {
    std::lock_guard<std::mutex> lk(mControlMutex);
    return mHomeAppId;
}

bool RuntimeHost::isStockShellModeActive() const {
    return !mProfile.stockHomeAppId.empty() && currentHomeAppId() == mProfile.stockHomeAppId;
}

RuntimeHost::JsSession *RuntimeHost::peekUnderlyingSessionForTopPanel() const {
    for (auto it = mAppBackStack.rbegin(); it != mAppBackStack.rend(); ++it) {
        if (!it->empty() && *it != mCurrentAppId) {
            if (JsSession *s = findLiveSession(*it)) {
                if (s->domBridge && s->domBridge->activeRoot()) return s;
            }
        }
    }
    if (!mHomeAppId.empty() && mHomeAppId != mCurrentAppId) {
        if (JsSession *home = findLiveSession(mHomeAppId)) {
            if (home->domBridge && home->domBridge->activeRoot()) return home;
        }
    }
    return nullptr;
}

RuntimeHost::JsSession *RuntimeHost::ensureResidentTopPanelReady() {
    if (mProfile.topPanelAppId.empty()) return nullptr;
    JsSession *panelSess = findLiveSession(mProfile.topPanelAppId);
    if (!panelSess) {
        mTopPanelPrewarmPending = false;
        prewarmResidentApp(mProfile.topPanelAppId);
        panelSess = findLiveSession(mProfile.topPanelAppId);
    }
    if (!panelSess || !panelSess->domBridge || !panelSess->domBridge->activeRoot()) {
        return nullptr;
    }
    return panelSess;
}

void RuntimeHost::notifyBackgroundTopPanelVisibility(RuntimeHost::JsSession *panelSess, bool visible) {
    if (!panelSess || !panelSess->domBridge) return;
#if !defined(OF_DISPLAY_SHM_PROXY)
    if (panelSess->subEngine) {
        panelSess->subEngine->sendLifecycleShow(visible);
        bool dirty = false, wantNav = false, nForce = false;
        std::string toast, nApp, nPage;
        panelSess->subEngine->pollEvents(dirty, toast, wantNav, nApp, nPage, nForce);
        return;
    }
#endif
    withSessionLooperScope(panelSess, [&]() {
        if (!panelSess->appId.empty()) falcon::setJSModuleContext(panelSess->appId);
        if (visible) {
            JQuick::notifyAppLifecycle(JQuick::LifecycleOnShow, panelSess->appId);
            panelSess->domBridge->dispatchLifecycleAppShow(true);
        } else {
            panelSess->domBridge->dispatchLifecycleAppShow(false);
            JQuick::notifyAppLifecycle(JQuick::LifecycleOnHide, panelSess->appId);
        }
        if (panelSess->rtOpaque.mainLooper.get()) {
            (void)panelSess->rtOpaque.mainLooper->drainDueTasks();
        }
        drainRuntimeJobs(panelSess->rt);
        falcon::setJSModuleContext(mCurrentAppId);
    });
    if (visible && panelSess->domBridge->activeRoot()) {
        panelSess->domBridge->ensureLayout();
    }
}

void RuntimeHost::handlePanelPullMove(bool pullingToShow, float ly, int64_t /*eventTimeMs*/) {
    if (mProfile.topPanelAppId.empty() || (mBackend && mBackend->isScreenOff())) return;
    const float vh = static_cast<float>(std::max(1, mWindow.logicalHeight()));
    const float offsetY = std::clamp(ly - vh, -vh, 0.0f);

    if (pullingToShow) {
        if (mCurrentAppId == mProfile.topPanelAppId) return;
        JsSession *panelSess = ensureResidentTopPanelReady();
        if (!panelSess) return;
        if (!mPanelSlide.active || !mPanelSlide.pullingToShow || !mPanelSlide.notifiedPanelShow) {
            notifyBackgroundTopPanelVisibility(panelSess, true);
            mPanelSlide.notifiedPanelShow = true;
        }
        mPanelSlide.active = true;
        mPanelSlide.dragging = true;
        mPanelSlide.settling = false;
        mPanelSlide.pullingToShow = true;
        mPanelSlide.offsetY = offsetY;
        panelSess->domBridge->ensureLayout();
        mWindow.setSlideOverlay(panelSess->domBridge->activeRoot(),
                                mPanelSlide.offsetY,
                                panelSess->workspaceDir,
                                panelSess->dataDir,
                                panelSess->appId);
    } else {
        if (mCurrentAppId != mProfile.topPanelAppId) return;
        mPanelSlide.active = true;
        mPanelSlide.dragging = true;
        mPanelSlide.settling = false;
        mPanelSlide.pullingToShow = false;
        mPanelSlide.offsetY = offsetY;
        mWindow.markDirty();
    }
}

void RuntimeHost::handlePanelPullRelease(bool pullingToShow, float ly, float vyPxPerSec,
                            bool cancelled, int64_t eventTimeMs) {
    if (mProfile.topPanelAppId.empty()) return;
    const float vh = static_cast<float>(std::max(1, mWindow.logicalHeight()));
    const int64_t nowMs = (eventTimeMs > 0) ? eventTimeMs : monotonicNowMs();

    if (!mPanelSlide.active) {
        if (cancelled) return;
        handlePanelPullMove(pullingToShow, ly, nowMs);
        if (!mPanelSlide.active) return;
    } else {
        mPanelSlide.offsetY = std::clamp(ly - vh, -vh, 0.0f);
    }

    bool targetOpen = false;
    if (pullingToShow) {
        targetOpen = !cancelled &&
                     (vyPxPerSec > 60.0f ||
                      (vyPxPerSec >= -60.0f && mPanelSlide.offsetY > -vh * 0.55f));
    } else {
        targetOpen = cancelled ||
                     (vyPxPerSec > 60.0f ||
                      (vyPxPerSec >= -60.0f && mPanelSlide.offsetY > -vh * 0.22f));
    }

    const float targetY = targetOpen ? 0.0f : -vh;
    const float dist = std::fabs(targetY - mPanelSlide.offsetY);
    mPanelSlide.dragging = false;
    mPanelSlide.targetOpen = targetOpen;
    mPanelSlide.startOffsetY = mPanelSlide.offsetY;
    mPanelSlide.targetOffsetY = targetY;
    if (dist < 0.5f) {
        commitPanelSlideFinish();
        return;
    }

    const float speed = std::max(std::fabs(vyPxPerSec), 950.0f);
    mPanelSlide.settling = true;
    mPanelSlide.animStartMs = nowMs;
    mPanelSlide.animDurationMs =
        static_cast<int64_t>(std::clamp((dist / speed) * 1000.0f * 1.35f, 120.0f, 240.0f));
    mWindow.markDirty();
}

void RuntimeHost::startAutoCloseTopPanel() {
    if (mProfile.topPanelAppId.empty() || mCurrentAppId != mProfile.topPanelAppId) return;
    if (!peekUnderlyingSessionForTopPanel()) {
        launchApp(popPreviousAppOrHome(), "index", /*forceCloseCurrent=*/false, /*recordBackStack=*/false);
        return;
    }
    const float vh = static_cast<float>(std::max(1, mWindow.logicalHeight()));
    const float startY = mPanelSlide.active ? mPanelSlide.offsetY : 0.0f;
    mPanelSlide.active = true;
    mPanelSlide.dragging = false;
    mPanelSlide.settling = true;
    mPanelSlide.pullingToShow = false;
    mPanelSlide.targetOpen = false;
    mPanelSlide.offsetY = startY;
    mPanelSlide.startOffsetY = startY;
    mPanelSlide.targetOffsetY = -vh;
    mPanelSlide.animStartMs = monotonicNowMs();
    mPanelSlide.animDurationMs = 210;
    mWindow.markDirty();
}

void RuntimeHost::cancelPanelSlide(bool hideBackgroundPanelIfNotified) {
    if (!mPanelSlide.active) {
        mWindow.clearSlideOverlay();
        return;
    }
    const bool needHideBg = hideBackgroundPanelIfNotified &&
                            mPanelSlide.pullingToShow &&
                            mPanelSlide.notifiedPanelShow &&
                            !mProfile.topPanelAppId.empty() &&
                            mCurrentAppId != mProfile.topPanelAppId;
    mPanelSlide = PanelSlideState{};
    mWindow.clearSlideOverlay();
    if (needHideBg) {
        if (JsSession *panelSess = findLiveSession(mProfile.topPanelAppId)) {
            notifyBackgroundTopPanelVisibility(panelSess, false);
        }
    }
}

void RuntimeHost::commitPanelSlideFinish() {
    if (!mPanelSlide.active) return;
    const bool wasPullingToShow = mPanelSlide.pullingToShow;
    const bool shouldOpen = mPanelSlide.targetOpen;
    const bool hadNotifiedShow = mPanelSlide.notifiedPanelShow;
    mPanelSlide = PanelSlideState{};
    mWindow.clearSlideOverlay();
    if (wasPullingToShow) {
        if (shouldOpen && !mProfile.topPanelAppId.empty()) {
            std::string panelId, shadePage;
            if (resolveSysUiTarget("shade", false, panelId, shadePage)) {
                launchApp(panelId, shadePage);
            } else {
                launchApp(mProfile.topPanelAppId, "index");
            }
        } else {
            if (hadNotifiedShow && !mProfile.topPanelAppId.empty() &&
                mCurrentAppId != mProfile.topPanelAppId) {
                if (JsSession *panelSess = findLiveSession(mProfile.topPanelAppId)) {
                    notifyBackgroundTopPanelVisibility(panelSess, false);
                }
            }
            mWindow.markDirty();
        }
    } else {
        if (!shouldOpen && !mProfile.topPanelAppId.empty() &&
            mCurrentAppId == mProfile.topPanelAppId) {
            launchApp(popPreviousAppOrHome(), "index",
                      /*forceCloseCurrent=*/false, /*recordBackStack=*/false);
        } else {
            mWindow.markDirty();
        }
    }
}

int64_t RuntimeHost::tickPanelSlide(int64_t nowMs) {
    if (!mPanelSlide.active || !mPanelSlide.settling) return -1;
    const int64_t elapsed = std::max<int64_t>(0, nowMs - mPanelSlide.animStartMs);
    const int64_t dur = std::max<int64_t>(1, mPanelSlide.animDurationMs);
    if (elapsed >= dur) {
        mPanelSlide.offsetY = mPanelSlide.targetOffsetY;
        commitPanelSlideFinish();
        return -1;
    }
    const float t = std::clamp(static_cast<float>(elapsed) / static_cast<float>(dur), 0.0f, 1.0f);
    const float inv = 1.0f - t;
    const float eased = 1.0f - inv * inv * inv; // cubic ease-out
    mPanelSlide.offsetY =
        mPanelSlide.startOffsetY + (mPanelSlide.targetOffsetY - mPanelSlide.startOffsetY) * eased;
    mWindow.markDirty();
    return 16;
}

bool RuntimeHost::renderOrCaptureScene(const std::string *captureOutPath) {
    openfalcon::DomBridge *fgDom = activeDom();
    if (!fgDom) return false;
    if (!captureOutPath) {
        updateKeepScreenOnState();
    }
    setCrashBreadcrumb(mCurrentAppId.c_str(), "layout");
    fgDom->ensureLayout();
    setCrashBreadcrumb(mCurrentAppId.c_str(), captureOutPath ? "capture" : "paint");

    if (mPanelSlide.active) {
        if (mPanelSlide.pullingToShow && !mProfile.topPanelAppId.empty() &&
            mCurrentAppId != mProfile.topPanelAppId) {
            bool appliedOverlay = false;
            if (JsSession *panelSess = findLiveSession(mProfile.topPanelAppId)) {
                if (panelSess->domBridge && panelSess->domBridge->activeRoot()) {
                    panelSess->domBridge->ensureLayout();
                    mWindow.setSlideOverlay(panelSess->domBridge->activeRoot(),
                                            mPanelSlide.offsetY,
                                            panelSess->workspaceDir,
                                            panelSess->dataDir,
                                            panelSess->appId);
                    appliedOverlay = true;
                }
            }
            if (!appliedOverlay && mWindow.hasSlideOverlay()) {
                mWindow.clearSlideOverlay();
            }
            bool ok = true;
            if (captureOutPath) {
                ok = mWindow.captureViewportPng(*captureOutPath, fgDom->activeRoot());
            } else {
                mWindow.renderAndPresent(fgDom->activeRoot());
            }
            setCrashBreadcrumb(mCurrentAppId.c_str(), "idle");
            return ok;
        }
        if (!mPanelSlide.pullingToShow && !mProfile.topPanelAppId.empty() &&
            mCurrentAppId == mProfile.topPanelAppId && mSession) {
            if (JsSession *underSess = peekUnderlyingSessionForTopPanel()) {
                underSess->domBridge->ensureLayout();
                mWindow.setSlideOverlay(fgDom->activeRoot(),
                                        mPanelSlide.offsetY,
                                        mSession->workspaceDir,
                                        mSession->dataDir,
                                        mSession->appId);
                mWindow.setAppWorkspace(underSess->workspaceDir,
                                        underSess->dataDir,
                                        underSess->appId);
                bool ok = true;
                if (captureOutPath) {
                    ok = mWindow.captureViewportPng(*captureOutPath, underSess->domBridge->activeRoot());
                } else {
                    mWindow.renderAndPresent(underSess->domBridge->activeRoot());
                }
                mWindow.setAppWorkspace(mSession->workspaceDir,
                                        mSession->dataDir,
                                        mSession->appId);
                setCrashBreadcrumb(mCurrentAppId.c_str(), "idle");
                return ok;
            }
        }
    }

    if (mWindow.hasSlideOverlay()) {
        mWindow.clearSlideOverlay();
    }
    bool ok = true;
    if (captureOutPath) {
        ok = mWindow.captureViewportPng(*captureOutPath, fgDom->activeRoot());
    } else {
        mWindow.renderAndPresent(fgDom->activeRoot());
    }
    setCrashBreadcrumb(mCurrentAppId.c_str(), "idle");
    return ok;
}

bool RuntimeHost::shouldCaptureImeOcr() const {
    if (mWindow.isImeActive()) return true;
#if !defined(OF_DISPLAY_SHM_PROXY)
    if (mSession && mSession->subEngine &&
        mSession->subEngine->kind() == SubEngineKind::FlutterV1 &&
        mSession->subEngine->hasActiveTextClient()) {
        return true;
    }
#endif
    return false;
}

void RuntimeHost::syncImeCaptureState() {
    const bool want = shouldCaptureImeOcr();
    if (mBackend) {
        mBackend->onImeActiveChanged(want);
    }
#if !defined(OF_DISPLAY_SHM_PROXY)
    if (mProfile.quirks.useStockFalconSidecar) {
        if (want) {
            const bool sidecarAlive = (mStockCoord.sidecar() && mStockCoord.sidecar()->checkAlive());
            const bool heavyFg =
                mSession && mSession->subEngine &&
                (mSession->subEngine->kind() == SubEngineKind::FlutterV1 ||
                 mSession->subEngine->kind() == SubEngineKind::NativeGameV1);
            const long memAvailKb = readMemAvailableKB();
            const bool deferSidecarForHeavyLowMem =
                !sidecarAlive && heavyFg && (memAvailKb >= 0 && memAvailKb < 340 * 1024);
            if (!deferSidecarForHeavyLowMem) {
                (void)ensureStockSidecarAlive(/*waitFirstFrame=*/false);
            }
        }
        if (mStockCoord.sidecar()) {
            mStockCoord.sidecar()->sendSetImeCapture(want);
        }
    }
#endif
}

void RuntimeHost::syncImeLocalSendState(bool imeActive) {
    if (mIsSubEngine) return;
    if (imeActive) {
        if (!mImeLocalSend.isRunning()) {
            openfalcon::ime::ImeLocalSendConfig cfg;
            cfg.alias = (mProfile.shortModel.empty() ? std::string("词典笔") : mProfile.shortModel) + " 输入法";
            cfg.deviceModel = mProfile.deviceModel.empty() ? std::string("Youdao Dictionary Pen") : mProfile.deviceModel;
            cfg.port = 53317;
            cfg.enableMulticast = true;
            bool ok = mImeLocalSend.start(
                cfg,
                [this](const std::string &hint) {
                    postMainCallback([this, hint]() {
                        if (mWindow.isImeActive()) {
                            mWindow.setImeLocalSendHint(hint);
                        }
                    });
                },
                [this](const openfalcon::ime::RemoteTextPrompt &prompt) {
                    postMainCallback([this, prompt]() {
                        if (!mWindow.isImeActive()) {
                            mImeLocalSend.resolvePrompt(prompt.requestId, false);
                            return;
                        }
                        mWindow.showImeRemoteTextPrompt(
                            prompt.requestId,
                            prompt.source,
                            prompt.senderAlias,
                            prompt.text,
                            [this, reqId = prompt.requestId](bool accepted) {
                                mImeLocalSend.resolvePrompt(reqId, accepted);
                            });
                    });
                },
                [this](uint64_t requestId) {
                    postMainCallback([this, requestId]() {
                        mWindow.dismissImeRemoteTextPrompt(requestId);
                    });
                });
            if (!ok) {
                mWindow.setImeLocalSendHint("");
            }
        }
    } else {
        mImeLocalSend.stop();
        mWindow.setImeLocalSendHint("");
    }
}

void RuntimeHost::updateKeepScreenOnState() {
    const openfalcon::DomBridge *fgDom = activeDom();
    const bool videoPlaying = fgDom && fgDom->isPlayingVideo();
    const bool active = (!mCurrentAppId.empty() && mKeepScreenOnApps.count(mCurrentAppId) > 0) || videoPlaying;
    if (mBackend) mBackend->setAppKeepScreenOn(active);
}


} // namespace openfalcon::runtime_internal
