// SPDX-License-Identifier: MIT
#if !defined(OF_DISPLAY_SHM_PROXY)

#include "stock_sidecar_coordinator.h"
#include "elf_abi_probe.h"
#include "openfalcon/guardrail.h"
#include "openfalcon/platform_backend.h"

#include <algorithm>
#include <cstdio>
#include <ctime>
#include <unistd.h>

namespace openfalcon::runtime_internal {

namespace {

int64_t monotonicMsLocal() {
    struct timespec ts{};
    ::clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<int64_t>(ts.tv_sec) * 1000LL + static_cast<int64_t>(ts.tv_nsec / 1000000LL);
}

} // namespace

void StockSidecarCoordinator::shutdown() {
    if (mSidecar) {
        mSidecar->shutdown();
        mSidecar.reset();
    }
    mPrewarmPending = false;
    mHiddenSinceMs = 0;
    clearTouchState();
}

bool StockSidecarCoordinator::ensureAlive(const openfalcon::RuntimePlatformProfile &profile,
                                          const std::string &modDir,
                                          const std::string &exeDir,
                                          int logicalW,
                                          int logicalH,
                                          bool initialRotate180,
                                          bool waitFirstFrame,
                                          const StockSidecarHostDeps &deps) {
    if (mSidecar && mSidecar->checkAlive()) {
        if (waitFirstFrame) {
            (void)mSidecar->waitFirstFrameReady(1800);
        }
        return true;
    }
    if (mSidecar) {
        mSidecar->shutdown();
        mSidecar.reset();
    }
    auto ctrl = std::make_unique<SubEngineHostController>();
    if (!ctrl->startStockSidecar(profile, modDir, exeDir, logicalW, logicalH, initialRotate180, waitFirstFrame)) {
        return false;
    }
    mSidecar = std::move(ctrl);
    ++mColdSpawnCount;
    const bool inFg = deps.isStockInForeground && deps.isStockInForeground();
    mHiddenSinceMs = inFg ? 0 : monotonicMsLocal();
    syncGuardrailPolicy(profile, deps);
    if (mCachedAudioRoute.valid) {
        mSidecar->sendSetAudioRoute(
            static_cast<uint32_t>(mCachedAudioRoute.stockType),
            mCachedAudioRoute.btMac,
            mCachedAudioRoute.devName);
    }
    if (deps.isImeOcrCapturing && deps.isImeOcrCapturing()) {
        mSidecar->sendSetImeCapture(true);
    }
    return true;
}

uint32_t StockSidecarCoordinator::buildAppPolicyBits(const std::string &appId,
                                                     const StockSidecarHostDeps &deps) const {
    const auto pol = openfalcon::getRuntimeGuardrailPolicy();
    const auto ov = openfalcon::getAppRuntimePolicyOverride(appId);
    const auto effMode = openfalcon::resolveEffectiveGuardrailMode(appId);
    bool isPreset = false;
    if (deps.lookupAppIsPreset) {
        (void)deps.lookupAppIsPreset(appId, isPreset);
    }
    uint32_t bits = (static_cast<uint32_t>(effMode) & 0xFFu) |
                    ((pol.categoryFlags & 0xFFu) << 8);
    if (isPreset) bits |= 0x10000u;
    if (ov.guardrail != openfalcon::AppGuardrailChoice::Inherit) bits |= 0x20000u;
    return bits;
}

void StockSidecarCoordinator::syncGuardrailPolicy(const openfalcon::RuntimePlatformProfile &profile,
                                                  const StockSidecarHostDeps &deps) {
    if (!mSidecar || !mSidecar->checkAlive()) return;
    const auto pol = openfalcon::getRuntimeGuardrailPolicy();

    std::set<std::string> protectedSet;
    if (deps.collectProtectedPackageIds) {
        protectedSet = deps.collectProtectedPackageIds();
        std::vector<std::string> protectedList(protectedSet.begin(), protectedSet.end());
        openfalcon::setGuardrailProtectedPackageIds(protectedList);
    }

    // Chunked SubEngine IPC supports up to 256KB; keep a safe 32KB ceiling here.
    static constexpr size_t kMaxPolicyJsonBytes = 32768u;
    std::string json = "{\"presets\":[";
    bool firstP = true;
    for (const auto &pid : protectedSet) {
        std::string entry = (firstP ? std::string("") : std::string(",")) + "\"" + jsonEscapeStr(pid) + "\"";
        if (json.size() + entry.size() > kMaxPolicyJsonBytes / 2) break;
        json += entry;
        firstP = false;
    }
    json += "],\"ofApps\":[";
    bool firstOf = true;
    if (deps.listInstalledAppDirs) {
        const auto apps = deps.listInstalledAppDirs(false);
        for (const auto &kv : apps) {
            if (kv.first.empty()) continue;
            auto ofm = openfalcon::parseAppOpenFalconManifest(kv.second);
            if (!shouldRouteAppToStockSidecar(profile, false, kv.first, kv.second, ofm, deps)) {
                std::string entry = (firstOf ? std::string("") : std::string(",")) +
                                    "\"" + jsonEscapeStr(kv.first) + "\"";
                if (json.size() + entry.size() > (kMaxPolicyJsonBytes * 3) / 4) break;
                json += entry;
                firstOf = false;
            }
        }
    }
    json += "],\"overrides\":{";
    bool firstO = true;
    for (const auto &kv : pol.perApp) {
        if (kv.second.guardrail == openfalcon::AppGuardrailChoice::Inherit) continue;
        int mv = 2;
        if (kv.second.guardrail == openfalcon::AppGuardrailChoice::Off) mv = 0;
        else if (kv.second.guardrail == openfalcon::AppGuardrailChoice::Warn) mv = 1;
        std::string entry = (firstO ? std::string("") : std::string(",")) +
                            "\"" + jsonEscapeStr(kv.first) + "\":" + std::to_string(mv);
        if (json.size() + entry.size() > kMaxPolicyJsonBytes - 64u) break;
        json += entry;
        firstO = false;
    }
    json += "}}";
    (void)mSidecar->sendSetGuardrailPolicy(
        static_cast<uint32_t>(pol.globalMode), pol.categoryFlags, json);
}

bool StockSidecarCoordinator::detectExclusiveDrmConflict(
    const openfalcon::RuntimePlatformProfile &profile,
    bool isSubEngine,
    const std::string &appId,
    const std::string &workspaceDir,
    const std::string &appNameForUi,
    const openfalcon::AppOpenFalconManifest &ofManifest,
    std::string &outTitle,
    std::string &outDetail) const {
    if (isSubEngine || workspaceDir.empty()) return false;
#if !defined(OF_DISPLAY_KMS)
    if (!profile.quirks.useStockFalconSidecar) return false;
#endif
    if (openfalcon::resolveEffectiveGuardrailMode(appId) != openfalcon::GuardrailMode::Enforce) {
        return false;
    }
    const AppBinaryProfile bp = inspectAppBinaryProfile(workspaceDir, ofManifest, appNameForUi, profile);
    if (!bp.hasExclusiveDrmTakeover) return false;
    outTitle = "独占屏幕应用需在原厂系统运行";
    outDetail = "「" + appNameForUi + "」自带独立 DRM/Weston 显示进程，需要独占 " +
                profile.display.drmDevice + "，与 OpenFalcon 合成器冲突。请在 OpenFalcon Hub 切回原厂系统后运行。";
    return true;
}

bool StockSidecarCoordinator::shouldRouteAppToStockSidecar(
    const openfalcon::RuntimePlatformProfile &profile,
    bool isSubEngine,
    const std::string &appId,
    const std::string &workspaceDir,
    const openfalcon::AppOpenFalconManifest &ofManifest,
    const StockSidecarHostDeps &deps) const {
    if (!profile.quirks.useStockFalconSidecar || isSubEngine || appId.empty()) return false;
    const bool isOfExclusive =
        (appId == "openpen-home" || appId == "openfalcon-sysui" || appId == "openfalcon-video" ||
         appId == "8080261207849201" ||
         workspaceDir.find("/openfalcon/") != std::string::npos ||
         !ofManifest.runtime.empty() ||
         openfalcon::isOpenFalconExclusiveManifest(appId, workspaceDir) ||
         ::access((workspaceDir + "/of_app/app.js").c_str(), R_OK) == 0 ||
         ::access((workspaceDir + "/of_app/app.js.bin").c_str(), R_OK) == 0 ||
         ::access((workspaceDir + "/of_flutter").c_str(), F_OK) == 0 ||
         ::access((workspaceDir + "/of_game").c_str(), F_OK) == 0);
    if (isOfExclusive) return false;

    bool isSystemPreset = false;
    if (deps.lookupAppIsPreset) {
        (void)deps.lookupAppIsPreset(appId, isSystemPreset);
    }
    const AppBinaryProfile bp = inspectAppBinaryProfile(workspaceDir, ofManifest, appId, profile);
    const bool requiresCompatSubEngine =
        (bp.subEngine.kind == SubEngineKind::Compat32Uclibc ||
         bp.subEngine.kind == SubEngineKind::Compat32Glibc ||
         bp.subEngine.kind == SubEngineKind::Compat64Glibc);

    if (!isSystemPreset &&
        openfalcon::getAppRuntimePolicyOverride(appId).engine == openfalcon::AppEngineChoice::Auto &&
        bp.hasHostVhalVideoPlugin) {
        return false;
    }

    return openfalcon::resolveEffectiveEngine(
               appId, isSystemPreset, isOfExclusive, requiresCompatSubEngine, true) ==
           openfalcon::AppEngineChoice::StockSidecar;
}

bool StockSidecarCoordinator::hibernate(const char *reason,
                                        bool forceIgnoreOcr,
                                        const StockSidecarHostDeps &deps) {
    if (!mSidecar) return false;
    if (deps.isStockInForeground && deps.isStockInForeground()) return false;
    if (deps.isPlayingAudio && deps.isPlayingAudio()) return false;
    if (deps.isImeVoiceRecording && deps.isImeVoiceRecording()) return false;
    if (!forceIgnoreOcr && deps.isImeOcrCapturing && deps.isImeOcrCapturing()) return false;

    mPrewarmPending = false;
    mHiddenSinceMs = 0;
    if (deps.onBeforeHibernateDetach) {
        deps.onBeforeHibernateDetach(/*markNonHomeDestroyed=*/true);
    }
    mSidecar->shutdown();
    mSidecar.reset();
    ++mHibernateCount;
    mLastHibernateReason = reason ? reason : "auto";
    std::fprintf(stderr, "[OpenFalcon] Hibernated StockFalcon sidecar (reason=%s, MemAvailable=%ld KB)\n",
                 mLastHibernateReason.c_str(), readMemAvailableKB());
    return true;
}

int64_t StockSidecarCoordinator::evaluateAndMaybeHibernate(
    const openfalcon::RuntimePlatformProfile &profile,
    int64_t nowMs,
    bool heavySubEngineLaunching,
    const StockSidecarHostDeps &deps) {
    if (!mSidecar) return -1;

    openfalcon::StockSidecarEvalInput in;
    in.sidecarAlive = mSidecar->checkAlive();
    in.stockInForeground = deps.isStockInForeground && deps.isStockInForeground();
    in.stockShellMode = deps.isStockShellMode && deps.isStockShellMode();
    in.overlayPinned = deps.isOverlayPinned && deps.isOverlayPinned();
    in.playingAudio = deps.isPlayingAudio && deps.isPlayingAudio();
    in.imeVoiceRecording = deps.isImeVoiceRecording && deps.isImeVoiceRecording();
    in.imeOcrCapturing = deps.isImeOcrCapturing && deps.isImeOcrCapturing();
    in.heavySubEngineLaunching = heavySubEngineLaunching;
    in.hasBackStackStockSession = deps.hasBackStackStockSession && deps.hasBackStackStockSession();
    in.hasKeepAlivePinnedStockSession =
        deps.hasKeepAlivePinnedStockSession && deps.hasKeepAlivePinnedStockSession();
    in.memAvailableKB = readMemAvailableKB();
    in.thresholds = openfalcon::resolveStockSidecarThresholds(profile);

    if (!in.stockInForeground && !in.overlayPinned && !in.stockShellMode && mHiddenSinceMs == 0) {
        mHiddenSinceMs = nowMs;
    }
    in.hiddenElapsedMs = (mHiddenSinceMs > 0) ? std::max<int64_t>(0, nowMs - mHiddenSinceMs) : 0;

    const openfalcon::StockSidecarEvalDecision dec = openfalcon::evaluateStockSidecarRetention(in);
    if (dec.resetHiddenTimer) {
        mHiddenSinceMs = 0;
    }
    if (dec.shouldHibernate) {
        (void)hibernate(dec.reason, heavySubEngineLaunching, deps);
        return -1;
    }
    return dec.nextCheckAfterMs;
}

std::string StockSidecarCoordinator::exportDiagJson(
    const openfalcon::RuntimePlatformProfile &profile,
    int64_t nowMs,
    const StockSidecarHostDeps &deps) const {
    const auto t = openfalcon::resolveStockSidecarThresholds(profile);
    const bool alive = mSidecar && mSidecar->checkAlive();
    const bool overlayPinned = deps.isOverlayPinned && deps.isOverlayPinned();
    const bool stockFg = deps.isStockInForeground && deps.isStockInForeground();
    const bool stockShell = deps.isStockShellMode && deps.isStockShellMode();
    const long memAvailKb = readMemAvailableKB();
    const int64_t elapsedMs =
        (!stockFg && !overlayPinned && !stockShell && mHiddenSinceMs > 0)
            ? std::max<int64_t>(0, nowMs - mHiddenSinceMs)
            : 0;

    openfalcon::StockSidecarEvalInput in;
    in.sidecarAlive = alive;
    in.stockInForeground = stockFg;
    in.stockShellMode = stockShell;
    in.overlayPinned = overlayPinned;
    in.playingAudio = deps.isPlayingAudio && deps.isPlayingAudio();
    in.imeVoiceRecording = deps.isImeVoiceRecording && deps.isImeVoiceRecording();
    in.imeOcrCapturing = deps.isImeOcrCapturing && deps.isImeOcrCapturing();
    in.hasBackStackStockSession = deps.hasBackStackStockSession && deps.hasBackStackStockSession();
    in.hasKeepAlivePinnedStockSession =
        deps.hasKeepAlivePinnedStockSession && deps.hasKeepAlivePinnedStockSession();
    in.memAvailableKB = memAvailKb;
    in.hiddenElapsedMs = elapsedMs;
    in.thresholds = t;
    const auto dec = openfalcon::evaluateStockSidecarRetention(in);

    std::string out = "{";
    out += "\"enabled\":" + std::string(profile.quirks.useStockFalconSidecar ? "true" : "false");
    out += ",\"alive\":" + std::string(alive ? "true" : "false");
    out += ",\"pid\":" + std::to_string(alive ? static_cast<int>(mSidecar->pid()) : 0);
    out += ",\"stockInForeground\":" + std::string(stockFg ? "true" : "false");
    out += ",\"stockShellMode\":" + std::string(stockShell ? "true" : "false");
    out += ",\"overlayPinned\":" + std::string(overlayPinned ? "true" : "false");
    out += ",\"hasBackStackStock\":" + std::string(in.hasBackStackStockSession ? "true" : "false");
    out += ",\"hasKeepAliveStock\":" + std::string(in.hasKeepAlivePinnedStockSession ? "true" : "false");
    out += ",\"hiddenElapsedMs\":" + std::to_string(elapsedMs);
    out += ",\"nextHibernateInMs\":" + std::to_string(dec.nextCheckAfterMs);
    out += ",\"memAvailableKB\":" + std::to_string(memAvailKb);
    out += ",\"coldSpawnCount\":" + std::to_string(mColdSpawnCount);
    out += ",\"hibernateCount\":" + std::to_string(mHibernateCount);
    out += ",\"lastHibernateReason\":\"" + jsonEscapeStr(mLastHibernateReason) + "\"";
    out += ",\"thresholds\":{";
    out += "\"ramTier\":\"" + std::string(openfalcon::deviceRamTierToString(t.ramTier)) + "\"";
    out += ",\"abundantMemKB\":" + std::to_string(t.abundantMemKB);
    out += ",\"abundantIdleTimeoutMs\":" + std::to_string(t.abundantIdleTimeoutMs);
    out += ",\"pressureMemKB\":" + std::to_string(t.pressureMemKB);
    out += ",\"pressureIdleTimeoutMs\":" + std::to_string(t.pressureIdleTimeoutMs);
    out += ",\"criticalMemKB\":" + std::to_string(t.criticalMemKB);
    out += ",\"heavySubEngineCoexistMemKB\":" + std::to_string(t.heavySubEngineCoexistMemKB);
    out += "}}";
    return out;
}

} // namespace openfalcon::runtime_internal

#endif // !defined(OF_DISPLAY_SHM_PROXY)
