// SPDX-License-Identifier: MIT
#include "runtime_host.h"

namespace openfalcon::runtime_internal {

bool RuntimeHost::controlStockVoiceFromHost(uint32_t action, std::string &outJson) {
#if defined(OF_PLATFORM_YOUDAO_STOCK)
    if (action > 3u) {
        outJson = "{\"ok\":false,\"error\":\"invalid voice action\"}";
        return false;
    }
    if (mProfile.quirks.useStockFalconSidecar) {
        postMainCallback([this, action]() {
            if (ensureStockSidecarAlive(/*waitFirstFrame=*/false) && mStockCoord.sidecar()) {
                mStockCoord.sidecar()->sendVoiceControl(action);
            }
            mWindow.setImeVoiceState(action == 1u, action == 2u);
        });
    } else {
        postMainCallback([this, action]() {
            openfalcon::StockOcrVoiceBridge::instance().controlVoice(
                static_cast<openfalcon::StockVoiceAction>(action));
            mWindow.setImeVoiceState(
                openfalcon::StockOcrVoiceBridge::instance().isVoiceRecording(), false);
        });
    }
    outJson = "{\"ok\":true,\"backend\":\"stock\"}";
    return true;
#else
    (void)action;
    (void)outJson;
    return false;
#endif
}

bool RuntimeHost::queryStockAiStatusFromHost(std::string &outJson) {
#if defined(OF_PLATFORM_YOUDAO_STOCK)
    const bool sidecarMode = mProfile.quirks.useStockFalconSidecar;
    const bool offlineModel = openfalcon::StockOcrVoiceBridge::instance().hasOfflineAsrModel();
    outJson = std::string("{\"ok\":true,\"backend\":\"stock\",\"asrAvailable\":true,"
                          "\"ocrHardwareScan\":true,\"sidecarMode\":") +
              (sidecarMode ? "true" : "false") +
              ",\"offlineAsrModel\":" + (offlineModel ? "true" : "false") + "}";
    return true;
#else
    (void)outJson;
    return false;
#endif
}

std::string RuntimeHost::buildUnifiedSystemSnapshotJson() {
    auto &hal = openfalcon::DeviceHalHub::instance();
    const auto bat = hal.getBatteryStatus();
    const auto wifi = hal.getWifiSummary(false);
    const auto bt = hal.getBluetoothSummary(false);
    const auto route = hal.currentAudioRoute();
    const auto ms = openfalcon::MediaSessionManager::instance().currentSession();
    const auto sc = buildShellConfigSnapshot();
    const auto gPol = openfalcon::getRuntimeGuardrailPolicy();
    const auto gStats = openfalcon::getGuardrailStats();
    const openfalcon::PenGripHand grip = hal.getGripHand();
    const int curRot = openfalcon::gripHandScreenRotationDeg(
        grip, mProfile.gripRightRotates180, mProfile.supportsLeftHandMode);
    const bool sidecarAvail = !mIsSubEngine && mProfile.quirks.useStockFalconSidecar;
    std::time_t now = std::time(nullptr);
    struct tm tmBuf{};
    localtime_r(&now, &tmBuf);
    char timeBuf[16];
    char dateBuf[16];
    std::snprintf(timeBuf, sizeof(timeBuf), "%02d:%02d", tmBuf.tm_hour, tmBuf.tm_min);
    std::snprintf(dateBuf, sizeof(dateBuf), "%02d-%02d", tmBuf.tm_mon + 1, tmBuf.tm_mday);

    std::string json = "{";
    json += "\"timeStr\":\"" + jsonEscapeStr(timeBuf) + "\"";
    json += ",\"dateStr\":\"" + jsonEscapeStr(dateBuf) + "\"";
    json += ",\"battery\":{\"level\":" + std::to_string(bat.level) +
            ",\"charging\":" + (bat.charging ? "true" : "false") + "}";
    json += ",\"wifi\":{\"enabled\":" + std::string(wifi.enabled ? "true" : "false") +
            ",\"connected\":" + (wifi.connected ? "true" : "false") +
            ",\"ssid\":\"" + jsonEscapeStr(wifi.ssid) + "\"" +
            ",\"ip\":\"" + jsonEscapeStr(wifi.ip) + "\"}";
    json += ",\"bluetooth\":{\"supported\":" + std::string(bt.supported ? "true" : "false") +
            ",\"enabled\":" + (bt.enabled ? "true" : "false") +
            ",\"connected\":" + (bt.connected ? "true" : "false") +
            ",\"deviceName\":\"" + jsonEscapeStr(bt.deviceName) + "\"" +
            ",\"deviceMac\":\"" + jsonEscapeStr(bt.deviceMac) + "\"}";
    json += ",\"audioRoute\":{\"kind\":\"" + jsonEscapeStr(openfalcon::audioOutputKindToString(route.kind)) +
            "\",\"deviceName\":\"" + jsonEscapeStr(route.deviceName) + "\"" +
            ",\"btMac\":\"" + jsonEscapeStr(route.btMac) + "\"" +
            ",\"btConnected\":" + (route.btConnected ? "true" : "false") +
            ",\"manualSpeakerOverride\":" + (route.manualSpeakerOverride ? "true" : "false") + "}";
    json += ",\"volume\":" + std::to_string(hal.getVolumePercent());
    json += ",\"brightness\":" + std::to_string(hal.getBrightnessPercent());
    json += ",\"gripHand\":\"" + jsonEscapeStr(openfalcon::gripHandToString(grip)) + "\"";
    json += ",\"supportsLeftHandMode\":" + std::string(mProfile.supportsLeftHandMode ? "true" : "false");
    json += ",\"gripRightRotates180\":" + std::string(mProfile.gripRightRotates180 ? "true" : "false");
    json += ",\"screenRotation\":" + std::to_string(curRot);
    json += ",\"homeAppId\":\"" + jsonEscapeStr(sc.activeHomeAppId) + "\"";
    json += ",\"topPanelAppId\":\"" + jsonEscapeStr(sc.activeSysUiAppId) + "\"";
    json += ",\"selectedHomeAppId\":\"" + jsonEscapeStr(sc.selectedHomeAppId) + "\"";
    json += ",\"selectedHomeAppName\":\"" + jsonEscapeStr(sc.selectedHomeAppName) + "\"";
    json += ",\"selectedSysUiAppId\":\"" + jsonEscapeStr(sc.selectedSysUiAppId) + "\"";
    json += ",\"selectedSysUiAppName\":\"" + jsonEscapeStr(sc.selectedSysUiAppName) + "\"";
    json += ",\"stockHomeAppId\":\"" + jsonEscapeStr(sc.stockHomeAppId) + "\"";
    json += ",\"stockSettingsAppId\":\"" + jsonEscapeStr(resolveStockSettingsAppId()) + "\"";
    json += ",\"shellMode\":\"" + jsonEscapeStr(sc.shellMode) + "\"";
    json += ",\"stockShellAvailable\":" + std::string(sc.stockShellAvailable ? "true" : "false");
    json += ",\"stockSidecarAvailable\":" + std::string(sidecarAvail ? "true" : "false");
    json += ",\"touchMode\":\"" + jsonEscapeStr(openfalcon::touchModePrefToString(mTouchModePref)) + "\"";
    json += ",\"effectiveTouchProfile\":\"" + jsonEscapeStr(openfalcon::touchProfileKindToString(resolveEffectiveTouchProfile())) + "\"";
    json += ",\"guardrailMode\":\"" + jsonEscapeStr(openfalcon::guardrailModeName(gPol.globalMode)) + "\"";
    json += ",\"guardrailInterceptCount\":" + std::to_string(static_cast<int64_t>(gStats.blockedCount + gStats.sanitizedCount));
    json += ",\"guardrailWarnCount\":" + std::to_string(static_cast<int64_t>(gStats.warnedCount));
    json += ",\"unreadNotifications\":" +
            std::to_string(openfalcon::NotificationCenter::instance().unreadCount());
    json += ",\"mediaSession\":{\"active\":" + std::string(ms.active ? "true" : "false") +
            ",\"playing\":" + (ms.playing ? "true" : "false") +
            ",\"paused\":" + (ms.paused ? "true" : "false") +
            ",\"appId\":\"" + jsonEscapeStr(ms.appId) + "\"" +
            ",\"appName\":\"" + jsonEscapeStr(ms.appName) + "\"" +
            ",\"title\":\"" + jsonEscapeStr(ms.title) + "\"" +
            ",\"artist\":\"" + jsonEscapeStr(ms.artist) + "\"" +
            ",\"coverUri\":\"" + jsonEscapeStr(ms.coverUri) + "\"" +
            ",\"positionMs\":" + std::to_string(ms.estimatedPositionMs()) +
            ",\"durationMs\":" + std::to_string(ms.durationMs) +
            ",\"rate\":" + std::to_string(ms.rate) +
            ",\"explicitSdk\":" + (ms.explicitSdk ? "true" : "false") +
            ",\"capabilitiesMask\":" + std::to_string(ms.capabilitiesMask) + "}";
    json += "}";
    return json;
}

#if !defined(OF_DISPLAY_SHM_PROXY)
void RuntimeHost::handleSubEngineRpc(SubEngineHostController *sub,
                        const SubEngineHostController::ChannelRpcReqItem &rpc) {
    if (!sub) return;
    const std::string &m = rpc.method;
    if (m == "device.getInfo") {
        auto &hal = openfalcon::DeviceHalHub::instance();
        const openfalcon::HalBatteryStatus bat = hal.getBatteryStatus();
        const int brightness = hal.getBacklightRaw();
        const openfalcon::PenGripHand grip = mWindow.gripHand();
        const std::string dataDir =
            mSession ? mSession->dataDir : openfalcon::resolveAppDataDirectory(mCurrentAppId, mCurrentWorkspace);
        const std::string tmpDir = openfalcon::resolveAppTempDirectory(mCurrentAppId, mProfile);
        const std::string sharedDir = openfalcon::resolveSharedStorageDirectory(mProfile);
        const int designH = (mSession && mSession->ofManifest.designHeight >= 60.0f)
                                ? static_cast<int>(mSession->ofManifest.designHeight)
                                : 240;
        char buf[1600];
        std::snprintf(
            buf, sizeof(buf),
            "{\"boardId\":\"%s\",\"platformId\":\"%s\",\"deviceModel\":\"%s\","
            "\"shortModel\":\"%s\",\"osName\":\"%s\",\"screenWidth\":%d,"
            "\"screenHeight\":%d,\"designHeight\":%d,\"gripHand\":\"%s\","
            "\"supportsLeftHandMode\":%s,\"screenRotation\":%d,"
            "\"batteryPercent\":%d,\"charging\":%s,\"brightness\":%d,"
            "\"backlightMax\":%d,\"memAvailableKB\":%ld,"
            "\"dirs\":{\"app\":\"%s\",\"data\":\"%s\",\"tmp\":\"%s\",\"shared\":\"%s\"}}",
            jsonEscapeStr(mProfile.boardId).c_str(),
            jsonEscapeStr(mProfile.platformId).c_str(),
            jsonEscapeStr(mProfile.deviceModel).c_str(),
            jsonEscapeStr(mProfile.shortModel).c_str(),
            jsonEscapeStr(mProfile.osName).c_str(),
            mWindow.logicalWidth(),
            mWindow.logicalHeight(),
            designH,
            openfalcon::gripHandToString(grip),
            mProfile.supportsLeftHandMode ? "true" : "false",
            mWindow.screenRotationDeg(),
            bat.level,
            bat.charging ? "true" : "false",
            brightness,
            std::max(1, mProfile.hal.backlightMax),
            readMemAvailableKB(),
            jsonEscapeStr(mCurrentWorkspace).c_str(),
            jsonEscapeStr(dataDir).c_str(),
            jsonEscapeStr(tmpDir).c_str(),
            jsonEscapeStr(sharedDir).c_str());
        sub->sendChannelRpcResp(rpc.reqId, true, buf);
        return;
    }
    if (m == "device.setBrightness") {
        auto &hal = openfalcon::DeviceHalHub::instance();
        int val = jsonExtractFieldInt(rpc.argsJson, "value", mProfile.hal.backlightDefault);
        bool wrote = hal.setBacklightRaw(val);
        sub->sendChannelRpcResp(rpc.reqId, true,
                                std::string("{\"ok\":") + (wrote ? "true" : "false") +
                                    ",\"brightness\":" + std::to_string(hal.getBacklightRaw()) + "}");
        return;
    }
    if (m == "device.setGripHand") {
        std::string handStr = jsonExtractFieldStr(rpc.argsJson, "hand");
        openfalcon::PenGripHand grip = mWindow.gripHand();
        if (!handStr.empty()) {
            grip = mProfile.supportsLeftHandMode
                       ? openfalcon::parseGripHand(handStr, grip)
                       : openfalcon::PenGripHand::Right;
            openfalcon::DeviceHalHub::instance().setGripHand(grip);
        }
        sub->sendChannelRpcResp(
            rpc.reqId, true,
            std::string("{\"gripHand\":\"") + openfalcon::gripHandToString(grip) +
                "\",\"screenRotation\":" + std::to_string(mWindow.screenRotationDeg()) + "}");
        return;
    }
    if (m == "device.showToast") {
        std::string text = jsonExtractFieldStr(rpc.argsJson, "text");
        int dur = std::clamp(jsonExtractFieldInt(rpc.argsJson, "durationMs", 2200), 500, 10000);
        if (!text.empty()) mWindow.showToast(text, dur);
        sub->sendChannelRpcResp(rpc.reqId, true, "{\"ok\":true}");
        return;
    }
    if (m == "audio.getVolume" || m == "audio.setVolume") {
        auto &hal = openfalcon::DeviceHalHub::instance();
        if (m == "audio.getVolume") {
            int pct = hal.getVolumePercent();
            char buf[96];
            std::snprintf(buf, sizeof(buf), "{\"percent\":%d,\"level\":%.4f}",
                          pct, static_cast<double>(pct) / 100.0);
            sub->sendChannelRpcResp(rpc.reqId, true, buf);
            return;
        }
        int pct = jsonExtractFieldInt(rpc.argsJson, "percent", -1);
        if (pct < 0) {
            std::string err;
            JQuick::Json parsed = JQuick::Json::parse(rpc.argsJson, err);
            if (err.empty() && parsed.is_object() && parsed["level"].is_number()) {
                pct = static_cast<int>(std::lround(parsed["level"].number_value() * 100.0));
            }
        }
        if (pct < 0) pct = hal.getVolumePercent();
        bool okSet = hal.setVolumePercent(pct);
        int actualPct = hal.getVolumePercent();
        char buf[112];
        std::snprintf(buf, sizeof(buf), "{\"ok\":%s,\"percent\":%d,\"level\":%.4f}",
                      okSet ? "true" : "false", actualPct, static_cast<double>(actualPct) / 100.0);
        sub->sendChannelRpcResp(rpc.reqId, true, buf);
        return;
    }
    if (m == "audio.getRoute") {
        const auto rt = openfalcon::DeviceHalHub::instance().currentAudioRoute();
        char buf[512];
        std::snprintf(buf, sizeof(buf),
                      "{\"kind\":\"%s\",\"deviceName\":\"%s\",\"btMac\":\"%s\","
                      "\"btConnected\":%s,\"manualSpeakerOverride\":%s}",
                      openfalcon::audioOutputKindToString(rt.kind),
                      jsonEscapeStr(rt.deviceName).c_str(),
                      jsonEscapeStr(rt.btMac).c_str(),
                      rt.btConnected ? "true" : "false",
                      rt.manualSpeakerOverride ? "true" : "false");
        sub->sendChannelRpcResp(rpc.reqId, true, buf);
        return;
    }
    if (m == "audio.setManualSpeaker") {
        std::string err;
        JQuick::Json parsed = JQuick::Json::parse(rpc.argsJson, err);
        bool force = (err.empty() && parsed.is_object() && parsed["force"].is_bool())
                         ? parsed["force"].bool_value()
                         : false;
        bool ok = openfalcon::DeviceHalHub::instance().setManualSpeakerOverride(force);
        sub->sendChannelRpcResp(rpc.reqId, true, std::string("{\"ok\":") + (ok ? "true" : "false") + "}");
        return;
    }
    if (m == "media.updateSession") {
        if (!mCurrentAppId.empty()) {
            std::string err;
            JQuick::Json p = JQuick::Json::parse(rpc.argsJson, err);
            if (err.empty() && p.is_object()) {
                openfalcon::MediaSessionUpdate upd;
                if (p["title"].is_string()) { upd.hasTitle = true; upd.title = p["title"].string_value(); }
                if (p["artist"].is_string()) { upd.hasArtist = true; upd.artist = p["artist"].string_value(); }
                if (p["coverUri"].is_string()) { upd.hasCoverUri = true; upd.coverUri = p["coverUri"].string_value(); }
                if (p["durationMs"].is_number()) { upd.hasDurationMs = true; upd.durationMs = static_cast<int64_t>(p["durationMs"].number_value()); }
                if (p["positionMs"].is_number()) { upd.hasPositionMs = true; upd.positionMs = static_cast<int64_t>(p["positionMs"].number_value()); }
                if (p["rate"].is_number()) { upd.hasRate = true; upd.rate = p["rate"].number_value(); }
                if (p["playing"].is_bool()) { upd.hasPlaying = true; upd.playing = p["playing"].bool_value(); }
                if (p["paused"].is_bool()) { upd.hasPaused = true; upd.paused = p["paused"].bool_value(); }
                if (p["capabilitiesMask"].is_number()) {
                    upd.hasCapabilitiesMask = true;
                    upd.capabilitiesMask = static_cast<uint32_t>(p["capabilitiesMask"].int_value());
                }
                openfalcon::MediaSessionManager::instance().updateExplicitSession(mCurrentAppId, upd);
            }
        }
        sub->sendChannelRpcResp(rpc.reqId, true, "{\"ok\":true}");
        return;
    }
    if (m == "media.clearSession") {
        if (!mCurrentAppId.empty()) {
            openfalcon::MediaSessionManager::instance().clearSession(mCurrentAppId);
        }
        sub->sendChannelRpcResp(rpc.reqId, true, "{\"ok\":true}");
        return;
    }
    if (m == "notification.post") {
        std::string err;
        JQuick::Json p = JQuick::Json::parse(rpc.argsJson, err);
        uint64_t id = 0;
        if (err.empty() && p.is_object()) {
            openfalcon::NotificationPostOptions opts;
            opts.appId = mCurrentAppId;
            if (p["appName"].is_string()) opts.appName = p["appName"].string_value();
            if (p["tag"].is_string()) opts.tag = p["tag"].string_value();
            if (p["title"].is_string()) opts.title = p["title"].string_value();
            if (p["body"].is_string()) opts.body = p["body"].string_value();
            if (p["actionUrl"].is_string()) opts.actionUrl = p["actionUrl"].string_value();
            if (p["ongoing"].is_bool()) opts.ongoing = p["ongoing"].bool_value();
            if (p["headsUp"].is_bool()) opts.headsUp = p["headsUp"].bool_value();
            if (p["priority"].is_number()) {
                int pv = p["priority"].int_value();
                opts.priority = (pv <= 0) ? openfalcon::NotificationPriority::Low
                              : (pv >= 2) ? openfalcon::NotificationPriority::High
                                          : openfalcon::NotificationPriority::Default;
            }
            id = openfalcon::NotificationCenter::instance().post(opts);
        }
        sub->sendChannelRpcResp(rpc.reqId, true, std::string("{\"id\":") + std::to_string(id) + "}");
        return;
    }
    if (m == "notification.dismiss") {
        std::string err;
        JQuick::Json p = JQuick::Json::parse(rpc.argsJson, err);
        uint64_t id = (err.empty() && p.is_object() && p["id"].is_number())
                          ? static_cast<uint64_t>(p["id"].number_value())
                          : 0ULL;
        if (!mCurrentAppId.empty()) {
            bool ownedByCaller = false;
            for (const auto &it : openfalcon::NotificationCenter::instance().list()) {
                if (it.id == id) {
                    ownedByCaller = (it.appId == mCurrentAppId);
                    break;
                }
            }
            if (!ownedByCaller &&
                !checkCallerShellPermission(mCurrentAppId, "shell.sysui|shell.settings", m)) {
                sub->sendChannelRpcResp(rpc.reqId, true, "{\"ok\":false}");
                return;
            }
        }
        bool ok = openfalcon::NotificationCenter::instance().dismiss(id);
        sub->sendChannelRpcResp(rpc.reqId, true, std::string("{\"ok\":") + (ok ? "true" : "false") + "}");
        return;
    }
    if (m == "app.finish") {
        sub->sendChannelRpcResp(rpc.reqId, true, "{\"ok\":true}");
        std::string target = popPreviousAppOrHome();
        launchApp(target, "index", /*forceCloseCurrent=*/true, /*recordBackStack=*/false);
        return;
    }
    if (m == "app.launch") {
        std::string target = jsonExtractFieldStr(rpc.argsJson, "appId");
        std::string page = jsonExtractFieldStr(rpc.argsJson, "page");
        if (page.empty()) page = "index";
        if (target.empty()) {
            sub->sendChannelRpcResp(rpc.reqId, false, "\"missing appId\"");
            return;
        }
        sub->sendChannelRpcResp(rpc.reqId, true, "{\"ok\":true}");
        launchApp(target, page, /*forceCloseCurrent=*/false, /*recordBackStack=*/true);
        return;
    }
    if (m == "system.getSnapshot") {
        sub->sendChannelRpcResp(rpc.reqId, true, buildUnifiedSystemSnapshotJson());
        return;
    }
    if (m == "shell.getConfig") {
        const auto sc = buildShellConfigSnapshot();
        auto emitProviders = [&](const std::vector<openfalcon::ShellProviderInfo> &list) -> std::string {
            std::string arr = "[";
            for (size_t i = 0; i < list.size(); ++i) {
                const auto &p = list[i];
                if (i > 0) arr += ",";
                arr += "{\"appid\":\"" + jsonEscapeStr(p.appid) +
                       "\",\"appName\":\"" + jsonEscapeStr(p.appName) +
                       "\",\"version\":\"" + jsonEscapeStr(p.version) +
                       "\",\"icon\":\"" + jsonEscapeStr(p.iconPath) +
                       "\",\"role\":\"" + jsonEscapeStr(p.role) +
                       "\",\"runtime\":\"" + jsonEscapeStr(p.runtime) +
                       "\",\"isBuiltin\":" + (p.isBuiltin ? "true" : "false") +
                       ",\"sysui\":{";
                if (p.role == "sysui") {
                    arr += "\"shade\":\"" + jsonEscapeStr(p.shadePage) +
                           "\",\"tasks\":\"" + jsonEscapeStr(p.tasksPage) +
                           "\",\"settings\":\"" + jsonEscapeStr(p.settingsPage) + "\"";
                }
                arr += "}}";
            }
            arr += "]";
            return arr;
        };
        std::string json = "{";
        json += "\"shellMode\":\"" + jsonEscapeStr(sc.shellMode) + "\"";
        json += ",\"stockShellAvailable\":" + std::string(sc.stockShellAvailable ? "true" : "false");
        json += ",\"activeHomeAppId\":\"" + jsonEscapeStr(sc.activeHomeAppId) + "\"";
        json += ",\"selectedHomeAppId\":\"" + jsonEscapeStr(sc.selectedHomeAppId) + "\"";
        json += ",\"selectedHomeAppName\":\"" + jsonEscapeStr(sc.selectedHomeAppName) + "\"";
        json += ",\"activeSysUiAppId\":\"" + jsonEscapeStr(sc.activeSysUiAppId) + "\"";
        json += ",\"selectedSysUiAppId\":\"" + jsonEscapeStr(sc.selectedSysUiAppId) + "\"";
        json += ",\"selectedSysUiAppName\":\"" + jsonEscapeStr(sc.selectedSysUiAppName) + "\"";
        json += ",\"stockHomeAppId\":\"" + jsonEscapeStr(sc.stockHomeAppId) + "\"";
        json += ",\"launchers\":" + emitProviders(sc.launchers);
        json += ",\"sysuis\":" + emitProviders(sc.sysuis);
        json += "}";
        sub->sendChannelRpcResp(rpc.reqId, true, json);
        return;
    }
    if (m == "shell.switchDesktop" || m == "shell.setMode") {
        if (!checkCallerShellPermission(mCurrentAppId, "shell.launcher|shell.sysui", m)) {
            sub->sendChannelRpcResp(rpc.reqId, true, "{\"ok\":false}");
            return;
        }
        std::string mode = jsonExtractFieldStr(rpc.argsJson, "mode");
        if (mode.empty()) mode = "toggle";
        sub->sendChannelRpcResp(rpc.reqId, true, "{\"ok\":true}");
        postMainCallback([this, mode]() { setShellModeOnMain(mode); });
        return;
    }
    if (m == "shell.selectHome") {
        if (!checkCallerShellPermission(mCurrentAppId, "shell.settings", m)) {
            sub->sendChannelRpcResp(rpc.reqId, true, "{\"ok\":false}");
            return;
        }
        std::string appId = jsonExtractFieldStr(rpc.argsJson, "appId");
        if (appId.empty()) appId = jsonExtractFieldStr(rpc.argsJson, "appid");
        bool activateNow = true;
        std::string err;
        JQuick::Json p = JQuick::Json::parse(rpc.argsJson, err);
        if (err.empty() && p.is_object() && p["activateNow"].is_bool()) {
            activateNow = p["activateNow"].bool_value();
        }
        bool ok = selectHomeAppOnMain(appId, activateNow);
        sub->sendChannelRpcResp(rpc.reqId, true, std::string("{\"ok\":") + (ok ? "true" : "false") + "}");
        return;
    }
    if (m == "shell.selectSysUi") {
        if (!checkCallerShellPermission(mCurrentAppId, "shell.settings", m)) {
            sub->sendChannelRpcResp(rpc.reqId, true, "{\"ok\":false}");
            return;
        }
        std::string appId = jsonExtractFieldStr(rpc.argsJson, "appId");
        if (appId.empty()) appId = jsonExtractFieldStr(rpc.argsJson, "appid");
        bool ok = selectSysUiAppOnMain(appId);
        sub->sendChannelRpcResp(rpc.reqId, true, std::string("{\"ok\":") + (ok ? "true" : "false") + "}");
        return;
    }
    if (m == "shell.goHome") {
        sub->sendChannelRpcResp(rpc.reqId, true, "{\"ok\":true}");
        postMainCallback([this]() {
            std::string homeTarget = currentHomeAppId();
            if (homeTarget.empty()) homeTarget = openfalcon::loadShellPrefs(mProfile).selectedHomeAppId;
            if (homeTarget.empty()) homeTarget = "openpen-home";
            launchApp(homeTarget, "index", false, false);
        });
        return;
    }
    if (m == "shell.openControlShade") {
        std::string sysUiId, shadePage;
        bool ok = resolveSysUiTarget("shade", false, sysUiId, shadePage);
        sub->sendChannelRpcResp(rpc.reqId, true, std::string("{\"ok\":") + (ok ? "true" : "false") + "}");
        if (ok && mCurrentAppId != sysUiId) {
            postMainCallback([this, sysUiId, shadePage]() { launchApp(sysUiId, shadePage, false, true); });
        }
        return;
    }
    if (m == "shell.closeControlShade") {
        bool ok = !mProfile.topPanelAppId.empty();
        sub->sendChannelRpcResp(rpc.reqId, true, std::string("{\"ok\":") + (ok ? "true" : "false") + "}");
        if (ok) postMainCallback([this]() { startAutoCloseTopPanel(); });
        return;
    }
    if (m == "shell.openMultitasking") {
        std::string sysUiId, tasksPage;
        bool ok = resolveSysUiTarget("tasks", false, sysUiId, tasksPage);
        sub->sendChannelRpcResp(rpc.reqId, true, std::string("{\"ok\":") + (ok ? "true" : "false") + "}");
        if (ok) postMainCallback([this, sysUiId, tasksPage]() { launchApp(sysUiId, tasksPage, false, true); });
        return;
    }
    if (m == "shell.openSystemSettings") {
        std::string tab = jsonExtractFieldStr(rpc.argsJson, "tab");
        bool forceBuiltin = false;
        std::string err;
        JQuick::Json p = JQuick::Json::parse(rpc.argsJson, err);
        if (err.empty() && p.is_object() && p["forceBuiltin"].is_bool()) {
            forceBuiltin = p["forceBuiltin"].bool_value();
        }
        std::string sysUiId, settingsPage;
        bool ok = resolveSysUiTarget("settings", forceBuiltin, sysUiId, settingsPage);
        sub->sendChannelRpcResp(rpc.reqId, true, std::string("{\"ok\":") + (ok ? "true" : "false") + "}");
        if (ok) {
            std::string page = tab.empty() ? settingsPage : (settingsPage + "?tab=" + tab);
            postMainCallback([this, sysUiId, page]() { launchApp(sysUiId, page, false, true); });
        }
        return;
    }
    if (m == "shell.openStockSettings") {
        std::string page = openfalcon::normalizeStockSettingsPage(jsonExtractFieldStr(rpc.argsJson, "page"));
        std::string sid = resolveStockSettingsAppId();
        bool ok = !sid.empty();
        sub->sendChannelRpcResp(rpc.reqId, true, std::string("{\"ok\":") + (ok ? "true" : "false") + "}");
        if (ok) postMainCallback([this, sid, page]() { launchApp(sid, page, false, true); });
        return;
    }
    if (m == "asr.start" || m == "asr.stop" || m == "asr.toggle" || m == "asr.cancel") {
        uint32_t act = (m == "asr.start") ? 1u : (m == "asr.stop") ? 2u : (m == "asr.cancel") ? 3u : 0u;
        const char *path = (m == "asr.start") ? "/asr/start"
                         : (m == "asr.stop") ? "/asr/stop"
                         : (m == "asr.cancel") ? "/asr/cancel"
                                               : "/asr/toggle";
        std::string resp;
        bool ok = false;
        if (::access(openfalcon::AidClient::socketPath().c_str(), F_OK) == 0) {
            ok = openfalcon::AidClient::request("POST", path, "{}", resp, 8000);
        } else {
            ok = controlStockVoiceFromHost(act, resp);
        }
        sub->sendChannelRpcResp(rpc.reqId, ok, resp.empty() ? std::string("{\"ok\":false}") : resp);
        return;
    }
    if (m == "ai.getStatus") {
        std::string resp;
        bool ok = false;
        if (::access(openfalcon::AidClient::socketPath().c_str(), F_OK) == 0) {
            ok = openfalcon::AidClient::request("GET", "/status", "", resp, 4000);
        } else {
            ok = queryStockAiStatusFromHost(resp);
        }
        sub->sendChannelRpcResp(rpc.reqId, ok, resp.empty() ? std::string("{\"ok\":false}") : resp);
        return;
    }
    if (m == "shell.switchToStockRuntime") {
        if (!checkCallerShellPermission(mCurrentAppId, "shell.settings", m)) {
            sub->sendChannelRpcResp(rpc.reqId, true, "{\"ok\":false}");
            return;
        }
        const char *sockEnv = std::getenv("OPENFALCON_AGENT_SOCKET");
        const char *sockPath = (sockEnv && sockEnv[0]) ? sockEnv : "/tmp/of-agent.sock";
        int fd = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
        bool sent = false;
        if (fd >= 0) {
            struct sockaddr_un addr{};
            addr.sun_family = AF_UNIX;
            std::snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", sockPath);
            if (::connect(fd, reinterpret_cast<struct sockaddr *>(&addr), sizeof(addr)) == 0) {
                const char *cmd = "{\"cmd\":\"restore_stock\"}\n";
                if (::write(fd, cmd, std::strlen(cmd)) > 0) sent = true;
            }
            ::close(fd);
        }
        sub->sendChannelRpcResp(rpc.reqId, true, std::string("{\"ok\":") + (sent ? "true" : "false") + "}");
        return;
    }
    if (m == "pm.listAppsWithVisibility") {
        TempJsParser parser;
        const auto list = mPkgMgr.listAppsWithVisibility(parser.ctx);
        const bool sidecarAvail = !mIsSubEngine && mProfile.quirks.useStockFalconSidecar;
        std::string json = "[";
        for (size_t i = 0; i < list.size(); ++i) {
            const auto &a = list[i];
            const auto ov = openfalcon::getAppRuntimePolicyOverride(a.appid);
            const bool onlyArm32Hint =
                !a.pkgDir.empty() &&
                ((::access((a.pkgDir + "/libs/armeabi-v7a").c_str(), F_OK) == 0 ||
                  ::access((a.pkgDir + "/libs/armeabi").c_str(), F_OK) == 0) &&
                 ::access((a.pkgDir + "/libs/arm64-v8a").c_str(), F_OK) != 0);
            const auto effEng = openfalcon::resolveEffectiveEngine(
                a.appid, a.isSystemPreset, a.isOpenFalconExclusive, onlyArm32Hint, sidecarAvail);
            const auto effGuard = openfalcon::resolveEffectiveGuardrailMode(a.appid);
            std::string iconUri = a.iconPath;
            if (!iconUri.empty() && iconUri[0] == '/') iconUri = "file://" + iconUri;
            if (i > 0) json += ",";
            json += "{\"appid\":\"" + jsonEscapeStr(a.appid) +
                    "\",\"appName\":\"" + jsonEscapeStr(a.appName) +
                    "\",\"version\":\"" + jsonEscapeStr(a.version) +
                    "\",\"icon\":\"" + jsonEscapeStr(iconUri) +
                    "\",\"runtime\":\"" + jsonEscapeStr(a.runtime) +
                    "\",\"isOpenFalconExclusive\":" + (a.isOpenFalconExclusive ? "true" : "false") +
                    ",\"isSystemPreset\":" + (a.isSystemPreset ? "true" : "false") +
                    ",\"canToggleOpenFalcon\":" + (a.canToggleOpenFalcon ? "true" : "false") +
                    ",\"canToggleStock\":" + (a.canToggleStock ? "true" : "false") +
                    ",\"lockedOnStock\":" + (a.lockedOnStock ? "true" : "false") +
                    ",\"showOnOpenFalcon\":" + (a.showOnOpenFalcon ? "true" : "false") +
                    ",\"showOnStock\":" + (a.showOnStock ? "true" : "false") +
                    ",\"enginePolicy\":\"" + jsonEscapeStr(openfalcon::appEngineChoiceName(ov.engine)) +
                    "\",\"effectiveEngine\":\"" + jsonEscapeStr(openfalcon::appEngineChoiceName(effEng)) +
                    "\",\"guardrailPolicy\":\"" + jsonEscapeStr(openfalcon::appGuardrailChoiceName(ov.guardrail)) +
                    "\",\"effectiveGuardrail\":\"" + jsonEscapeStr(openfalcon::guardrailModeName(effGuard)) +
                    "\",\"stockSidecarAvailable\":" + (sidecarAvail ? "true" : "false") + "}";
        }
        json += "]";
        sub->sendChannelRpcResp(rpc.reqId, true, json);
        return;
    }
    if (m == "pm.setAppVisibility") {
        if (!checkCallerShellPermission(mCurrentAppId, "shell.settings", m)) {
            sub->sendChannelRpcResp(rpc.reqId, true, "{\"ok\":false}");
            return;
        }
        std::string err;
        JQuick::Json p = JQuick::Json::parse(rpc.argsJson, err);
        bool ok = false;
        if (err.empty() && p.is_object()) {
            std::string appId = p["appId"].is_string() ? p["appId"].string_value()
                              : (p["appid"].is_string() ? p["appid"].string_value() : std::string());
            bool hasOf = p["showOnOpenFalcon"].is_bool();
            bool showOf = hasOf ? p["showOnOpenFalcon"].bool_value() : true;
            bool hasStock = p["showOnStock"].is_bool();
            bool showStock = hasStock ? p["showOnStock"].bool_value() : true;
            TempJsParser parser;
            ok = mPkgMgr.setAppVisibility(parser.ctx, appId, hasOf, showOf, hasStock, showStock);
            if (ok) postMainCallback([this]() { syncPackagesAndNotifyHome(); });
        }
        sub->sendChannelRpcResp(rpc.reqId, true, std::string("{\"ok\":") + (ok ? "true" : "false") + "}");
        return;
    }
    if (m == "pm.hideOpenFalconOnlyOnStock") {
        if (!checkCallerShellPermission(mCurrentAppId, "shell.settings", m)) {
            sub->sendChannelRpcResp(rpc.reqId, true, "{\"ok\":false}");
            return;
        }
        TempJsParser parser;
        bool ok = mPkgMgr.hideOpenFalconExclusiveOnStock(parser.ctx);
        if (ok) postMainCallback([this]() { syncPackagesAndNotifyHome(); });
        sub->sendChannelRpcResp(rpc.reqId, true, std::string("{\"ok\":") + (ok ? "true" : "false") + "}");
        return;
    }
    if (m == "pm.getRunningApps") {
        std::vector<openfalcon::RunningAppStatus> running;
        if (mSession && !mSession->appId.empty() && !isShellOrOverlayApp(mSession->appId)) {
            running.push_back({mSession->appId, true, isAppPlayingAudio(mSession->appId)});
        }
        for (auto it = mBackgroundSessions.rbegin(); it != mBackgroundSessions.rend(); ++it) {
            const auto &bg = *it;
            if (!bg || bg->appId.empty() || isShellOrOverlayApp(bg->appId)) continue;
            if (!bg->domBridge || !bg->domBridge->activeRoot()) continue;
            running.push_back({bg->appId, false, isAppPlayingAudio(bg->appId)});
        }
        std::string json = "[";
        for (size_t i = 0; i < running.size(); ++i) {
            if (i > 0) json += ",";
            json += "{\"appid\":\"" + jsonEscapeStr(running[i].appId) +
                    "\",\"foreground\":" + (running[i].foreground ? "true" : "false") +
                    ",\"playingAudio\":" + (running[i].playingAudio ? "true" : "false") + "}";
        }
        json += "]";
        sub->sendChannelRpcResp(rpc.reqId, true, json);
        return;
    }
    if (m == "pm.stopApp") {
        std::string target = jsonExtractFieldStr(rpc.argsJson, "appId");
        if (target.empty()) target = jsonExtractFieldStr(rpc.argsJson, "appid");
        if (!target.empty() && target != mCurrentAppId &&
            !checkCallerShellPermission(mCurrentAppId, "shell.launcher|shell.sysui", m)) {
            sub->sendChannelRpcResp(rpc.reqId, true, "{\"ok\":false}");
            return;
        }
        if (mBackend) mBackend->stopAudioForApp(target);
        openfalcon::AudioPlayerEngine::instance().stopForApp(target);
        openfalcon::MediaSessionManager::instance().clearSession(target);
        bool ok = stopAppById(target);
        sub->sendChannelRpcResp(rpc.reqId, true, std::string("{\"ok\":") + (ok ? "true" : "false") + "}");
        return;
    }
    if (m == "pm.uninstallApp") {
        if (!checkCallerShellPermission(mCurrentAppId, "shell.settings", m)) {
            sub->sendChannelRpcResp(rpc.reqId, true, "{\"ok\":false}");
            return;
        }
        std::string target = jsonExtractFieldStr(rpc.argsJson, "appId");
        if (target.empty()) target = jsonExtractFieldStr(rpc.argsJson, "appid");
        bool ok = false;
        std::string err;
        int stockCode = 0;
        if (!target.empty()) {
            TempJsParser parser;
            if (!mPkgMgr.canUninstallApp(parser.ctx, target, &err, &stockCode)) {
                ok = false;
            } else {
                if (mBackend) mBackend->stopAudioForApp(target);
                stopAppById(target);
                ok = mPkgMgr.uninstallApp(parser.ctx, target, err, &stockCode);
                if (ok) {
                    std::string dummyErr;
                    if (isUserKeepAlivePinned(target)) (void)setUserKeepAlivePinned(target, false, dummyErr);
                    postMainCallback([this]() { syncPackagesAndNotifyHome(); });
                }
            }
        }
        std::string resp = std::string("{\"ok\":") + (ok ? "true" : "false");
        if (!err.empty()) {
            resp += ",\"message\":\"" + jsonEscapeStr(err) + "\"";
        }
        if (stockCode != 0) {
            resp += ",\"code\":" + std::to_string(stockCode);
        }
        resp += "}";
        sub->sendChannelRpcResp(rpc.reqId, true, resp);
        return;
    }
    if (m == "device.setBrightnessPercent") {
        int pct = jsonExtractFieldInt(rpc.argsJson, "percent", -1);
        if (pct < 0) pct = jsonExtractFieldInt(rpc.argsJson, "value", 80);
        pct = std::clamp(pct, 1, 100);
        auto &hal = openfalcon::DeviceHalHub::instance();
        bool ok = hal.setBrightnessPercent(pct);
        sub->sendChannelRpcResp(rpc.reqId, true,
                                std::string("{\"ok\":") + (ok ? "true" : "false") +
                                    ",\"brightness\":" + std::to_string(hal.getBrightnessPercent()) + "}");
        return;
    }
    if (m == "device.setWifiEnabled") {
        if (!checkCallerShellPermission(mCurrentAppId, "shell.sysui|shell.settings", m)) {
            sub->sendChannelRpcResp(rpc.reqId, true, "{\"ok\":false}");
            return;
        }
        std::string err;
        JQuick::Json p = JQuick::Json::parse(rpc.argsJson, err);
        bool en = (err.empty() && p.is_object() && p["enabled"].is_bool()) ? p["enabled"].bool_value() : true;
        bool ok = openfalcon::DeviceHalHub::instance().setWifiEnabled(en);
        sub->sendChannelRpcResp(rpc.reqId, true, std::string("{\"ok\":") + (ok ? "true" : "false") + "}");
        return;
    }
    if (m == "device.setBluetoothEnabled") {
        if (!checkCallerShellPermission(mCurrentAppId, "shell.sysui|shell.settings", m)) {
            sub->sendChannelRpcResp(rpc.reqId, true, "{\"ok\":false}");
            return;
        }
        std::string err;
        JQuick::Json p = JQuick::Json::parse(rpc.argsJson, err);
        bool en = (err.empty() && p.is_object() && p["enabled"].is_bool()) ? p["enabled"].bool_value() : true;
        bool ok = openfalcon::DeviceHalHub::instance().setBluetoothEnabled(en);
        sub->sendChannelRpcResp(rpc.reqId, true, std::string("{\"ok\":") + (ok ? "true" : "false") + "}");
        return;
    }
    if (m == "notification.list") {
        const auto items = openfalcon::NotificationCenter::instance().list();
        std::string json = "[";
        for (size_t i = 0; i < items.size(); ++i) {
            const auto &n = items[i];
            if (i > 0) json += ",";
            json += "{\"id\":" + std::to_string(n.id) +
                    ",\"appId\":\"" + jsonEscapeStr(n.appId) +
                    "\",\"appName\":\"" + jsonEscapeStr(n.appName) +
                    "\",\"tag\":\"" + jsonEscapeStr(n.tag) +
                    "\",\"title\":\"" + jsonEscapeStr(n.title) +
                    "\",\"body\":\"" + jsonEscapeStr(n.body) +
                    "\",\"actionUrl\":\"" + jsonEscapeStr(n.actionUrl) +
                    "\",\"priority\":" + std::to_string(static_cast<int>(n.priority)) +
                    ",\"ongoing\":" + (n.ongoing ? "true" : "false") +
                    ",\"read\":" + (n.read ? "true" : "false") +
                    ",\"timestampMs\":" + std::to_string(n.timestampMs) + "}";
        }
        json += "]";
        sub->sendChannelRpcResp(rpc.reqId, true, json);
        return;
    }
    if (m == "notification.clear") {
        if (!checkCallerShellPermission(mCurrentAppId, "shell.sysui|shell.settings", m)) {
            sub->sendChannelRpcResp(rpc.reqId, true, "{\"ok\":false}");
            return;
        }
        std::string err;
        JQuick::Json p = JQuick::Json::parse(rpc.argsJson, err);
        bool inc = (err.empty() && p.is_object() && p["includeOngoing"].is_bool())
                       ? p["includeOngoing"].bool_value()
                       : false;
        openfalcon::NotificationCenter::instance().clearAll(inc);
        sub->sendChannelRpcResp(rpc.reqId, true, "{\"ok\":true}");
        return;
    }
    if (m == "notification.markRead") {
        if (!checkCallerShellPermission(mCurrentAppId, "shell.sysui|shell.settings", m)) {
            sub->sendChannelRpcResp(rpc.reqId, true, "{\"ok\":false}");
            return;
        }
        openfalcon::NotificationCenter::instance().markAllRead();
        sub->sendChannelRpcResp(rpc.reqId, true, "{\"ok\":true}");
        return;
    }
    if (m == "media.getSession") {
        const auto ms = openfalcon::MediaSessionManager::instance().currentSession();
        std::string json = "{\"active\":" + std::string(ms.active ? "true" : "false") +
                           ",\"playing\":" + (ms.playing ? "true" : "false") +
                           ",\"paused\":" + (ms.paused ? "true" : "false") +
                           ",\"appId\":\"" + jsonEscapeStr(ms.appId) + "\"" +
                           ",\"appName\":\"" + jsonEscapeStr(ms.appName) + "\"" +
                           ",\"title\":\"" + jsonEscapeStr(ms.title) + "\"" +
                           ",\"artist\":\"" + jsonEscapeStr(ms.artist) + "\"" +
                           ",\"coverUri\":\"" + jsonEscapeStr(ms.coverUri) + "\"" +
                           ",\"positionMs\":" + std::to_string(ms.estimatedPositionMs()) +
                           ",\"durationMs\":" + std::to_string(ms.durationMs) +
                           ",\"rate\":" + std::to_string(ms.rate) +
                           ",\"explicitSdk\":" + (ms.explicitSdk ? "true" : "false") +
                           ",\"capabilitiesMask\":" + std::to_string(ms.capabilitiesMask) + "}";
        sub->sendChannelRpcResp(rpc.reqId, true, json);
        return;
    }
    if (m == "media.dispatchControl") {
        const auto curMs = openfalcon::MediaSessionManager::instance().currentSession();
        if (!curMs.active) {
            sub->sendChannelRpcResp(rpc.reqId, true, "{\"ok\":false}");
            return;
        }
        const bool ownsSession = !mCurrentAppId.empty() && curMs.appId == mCurrentAppId;
        const bool hasShellPerm = ownsSession
            ? checkCallerShellPermission(mCurrentAppId, "shell.launcher|shell.sysui", "")
            : checkCallerShellPermission(mCurrentAppId, "shell.launcher|shell.sysui", m);
        if (!ownsSession && !hasShellPerm) {
            sub->sendChannelRpcResp(rpc.reqId, true, "{\"ok\":false}");
            return;
        }
        std::string actStr = jsonExtractFieldStr(rpc.argsJson, "action");
        int64_t seekMs = jsonExtractFieldInt(rpc.argsJson, "seekMs", 0);
        bool ok = openfalcon::MediaSessionManager::instance().dispatchControl(
            openfalcon::parseMediaControlAction(actStr),
            seekMs,
            hasShellPerm ? std::string() : mCurrentAppId);
        sub->sendChannelRpcResp(rpc.reqId, true, std::string("{\"ok\":") + (ok ? "true" : "false") + "}");
        return;
    }
    sub->sendChannelRpcResp(rpc.reqId, false, "\"unknown method: " + jsonEscapeStr(m) + "\"");
}

#endif
openfalcon::TouchProfileKind RuntimeHost::resolveEffectiveTouchProfile() const {
    if (mPanelSlide.active || mWindow.isImeActive() ||
        (!mProfile.topPanelAppId.empty() && mCurrentAppId == mProfile.topPanelAppId)) {
        return openfalcon::TouchProfileKind::Standard;
    }
    if (mTouchModePref == openfalcon::TouchModePref::Standard) {
        return openfalcon::TouchProfileKind::Standard;
    }
#if !defined(OF_DISPLAY_SHM_PROXY)
    if (mSession && mSession->subEngine) {
        const uint32_t req = mSession->subEngine->requestedTouchProfile();
        if (req == 1u) return openfalcon::TouchProfileKind::Standard;
        if (req == 2u) return openfalcon::TouchProfileKind::GameUi;
        if (req == 3u) return openfalcon::TouchProfileKind::GamePlay;
        if (mSession->subEngine->kind() == SubEngineKind::NativeGameV1) {
            return (mTouchModePref == openfalcon::TouchModePref::Game &&
                    mSession->subEngine->immersiveMode())
                       ? openfalcon::TouchProfileKind::GamePlay
                       : openfalcon::TouchProfileKind::GameUi;
        }
        if (mSession->subEngine->kind() == SubEngineKind::FlutterV1) {
            return (mTouchModePref == openfalcon::TouchModePref::Game)
                       ? openfalcon::TouchProfileKind::GameUi
                       : openfalcon::TouchProfileKind::Standard;
        }
    }
#endif
    if (openfalcon::DomBridge *d = activeDom()) {
        if (mTouchModePref == openfalcon::TouchModePref::Game || d->isImmersiveMode()) {
            return openfalcon::TouchProfileKind::GameUi;
        }
    }
    return openfalcon::TouchProfileKind::Standard;
}

void RuntimeHost::cancelActiveSubEngineTouches(int64_t nowMs) {
#if !defined(OF_DISPLAY_SHM_PROXY)
    mSubTouchPipe.cancelAll(nowMs, [this](openfalcon::TouchPhase ph, float x, float y, int64_t ts, uint32_t slot) {
        if (mSession && mSession->subEngine) {
            mSession->subEngine->sendTouch(ph, x, y, ts, slot);
        }
    });
#else
    (void)nowMs;
#endif
}

void RuntimeHost::setTouchModeOnMain(const std::string &mode) {
    mTouchModePref = openfalcon::parseTouchModePref(mode.c_str(), openfalcon::TouchModePref::Auto);
    const std::string canon = openfalcon::touchModePrefToString(mTouchModePref);
    (void)openfalcon::saveTouchModePref(canon, mProfile);
    if (mSession && mSession->domBridge) {
        mSession->domBridge->setTouchModePref(mTouchModePref);
    }
    for (const auto &bg : mBackgroundSessions) {
        if (bg && bg->domBridge) {
            bg->domBridge->setTouchModePref(mTouchModePref);
        }
    }
    mSubTouchPipe.setProfile(resolveEffectiveTouchProfile());
    mWindow.markDirty();
}


} // namespace openfalcon::runtime_internal
