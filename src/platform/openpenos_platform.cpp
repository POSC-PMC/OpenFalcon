// SPDX-License-Identifier: MIT
#include "openfalcon/platform_backend.h"
#include "openfalcon/aid_client.h"
#include "openfalcon/audio_player.h"
#include "openfalcon/media_session.h"
#include "openfalcon/power_manager.h"
#include "openfalcon/sfx_mixer.h"

#include <memory>
#include <string>

namespace openfalcon {

namespace {

std::string jsonEscapeLocal(const std::string &s) {
    std::string out;
    for (unsigned char c : s) {
        if (c == '"') out += "\\\"";
        else if (c == '\\') out += "\\\\";
        else if (c == '\n') out += "\\n";
        else out.push_back(static_cast<char>(c));
    }
    return out;
}

std::string extractJsonErrorField(const std::string &json) {
    const std::string needle = "\"error\"";
    size_t pos = json.find(needle);
    if (pos == std::string::npos) return {};
    size_t col = json.find(':', pos + needle.size());
    if (col == std::string::npos) return {};
    size_t q = col + 1;
    while (q < json.size() && (json[q] == ' ' || json[q] == '\t')) ++q;
    if (q >= json.size() || json[q] != '"') return {};
    ++q;
    std::string out;
    while (q < json.size()) {
        char c = json[q++];
        if (c == '\\' && q < json.size()) {
            char n = json[q++];
            if (n == 'n') out.push_back('\n');
            else if (n == 'r') out.push_back('\r');
            else if (n == 't') out.push_back('\t');
            else out.push_back(n);
        } else if (c == '"') {
            break;
        } else {
            out.push_back(c);
        }
    }
    return out;
}

class OpenPenOsBackend final : public IPlatformBackend {
public:
    bool init(const RuntimePlatformProfile &profile,
              WlCairoWindow *window,
              PackageManager * /*pkgMgr*/,
              const PlatformHostCallbacks &hostCbs) override {
        mProfile = profile;
        mWindow = window;
        mHostCbs = hostCbs;

#if !defined(OF_DISPLAY_SHM_PROXY)
        mPowerMgr = std::make_unique<PowerManager>(window, nullptr);
        mPowerMgr->init();

        mPowerMgr->setGoHomeCallback([this]() {
            if (mHostCbs.goHome) mHostCbs.goHome();
        });
        mPowerMgr->setRawKeyCallback([this](const std::string &keyName, bool down, uint32_t rawCode) {
            if (mHostCbs.onRawKey) mHostCbs.onRawKey(keyName, down, rawCode);
        });

        auto triggerVoiceToggle = [this](const std::string &src) {
            std::string body = "{\"source\":\"" + jsonEscapeLocal(src) + "\",\"wait\":false}";
            AidClient::requestAsync("POST", "/asr/toggle", body, 4000,
                [this](bool ok, const std::string &resp) {
                    if (!ok && mHostCbs.enqueueAidEvent) {
                        std::string err = extractJsonErrorField(resp);
                        mHostCbs.enqueueAidEvent(
                            "__toast__",
                            err.empty() ? "语音服务 openpen-aid 未就绪" : ("语音不可用: " + err));
                    }
                });
        };

        mPowerMgr->setVoiceCallbacks(
            triggerVoiceToggle,
            [this]() {
                return mAidClient.isVoiceRecording() ||
                       (mWindow && mWindow->isImeVoiceRecording());
            });

        if (mWindow) {
            mWindow->setImeVoiceCallback([triggerVoiceToggle](bool cancelOnly) {
                if (cancelOnly) {
                    AidClient::requestAsync("POST", "/asr/cancel", "{}", 2000);
                } else {
                    triggerVoiceToggle("ime");
                }
            });

            mWindow->setPreTouchCallback([this](TouchPhase phase) {
                if (!mPowerMgr) return true;
                if (mPowerMgr->isScreenOff()) {
                    if (phase == TouchPhase::Up) {
                        mPowerMgr->setScreenOff(false);
                    }
                    return false;
                }
                mPowerMgr->notifyUserActivity();
                return true;
            });
        }

        mAidClient.start([this](const std::string &evType, const std::string &rawJson) {
            if (mHostCbs.enqueueAidEvent) {
                mHostCbs.enqueueAidEvent(evType, rawJson);
            }
        });
#endif

        return true;
    }

    void shutdown() override {
        if (mWindow) {
            mWindow->setPreTouchCallback(nullptr);
            mWindow->setImeVoiceCallback(nullptr);
        }
        AudioPlayerEngine::instance().shutdown();
        mAidClient.stop();
        if (mPowerMgr) {
            mPowerMgr->shutdown();
            mPowerMgr.reset();
        }
        mWindow = nullptr;
    }

    void onActiveDomChanged(DomBridge *dom) override {
        if (mPowerMgr) {
            mPowerMgr->setDomBridge(dom);
        }
    }

    void onSessionClosing(DomBridge *dom, const std::string & /*appId*/) override {
        if (mPowerMgr && mPowerMgr->domBridge() == dom) {
            mPowerMgr->setDomBridge(nullptr);
        }
    }

    void registerSessionJsapis(WlCairoWindow *window,
                               PackageManager *pkgMgr,
                               const SystemSessionHooks &hooks) override {
        registerAllSystemJsapis(window, pkgMgr, mPowerMgr.get(), hooks);
    }

    bool onTouchIntercept(TouchPhase phase,
                          float lx,
                          float ly,
                          int64_t eventTimeMs,
                          const std::string &currentAppId,
                          const std::string &homeAppId,
                          DomBridge *dom,
                          bool allowLeftSwipeBack = true,
                          bool immersiveMode = false) override {
        return mEdgeGestures.onTouch(activeDeviceProfile(), mWindow, phase, lx, ly, eventTimeMs,
                                     currentAppId, homeAppId, dom, mHostCbs, allowLeftSwipeBack, immersiveMode);
    }

    bool isTrackingPanelGesture() const override {
        return mEdgeGestures.isTrackingPanelGesture();
    }

    int64_t checkTimers(int64_t nowMs) override {
        return mPowerMgr ? mPowerMgr->checkIdleAndHoldTimers(nowMs) : -1;
    }

    bool isScreenOff() const override {
        return mPowerMgr && mPowerMgr->isScreenOff();
    }

    void setScreenOff(bool off) override {
        if (mPowerMgr) mPowerMgr->setScreenOff(off);
    }

    void setAppKeepScreenOn(bool on) override {
#if !defined(OF_DISPLAY_SHM_PROXY)
        if (mPowerMgr) mPowerMgr->setAppKeepScreenOn(on);
#else
        (void)on;
#endif
    }

    void notifyUserActivity() override {
        if (mPowerMgr) mPowerMgr->notifyUserActivity();
    }

    void appendPollFds(std::vector<struct pollfd> &pfds) const override {
        if (mPowerMgr) mPowerMgr->appendPollFds(pfds);
    }

    void processPollEvents(const std::vector<struct pollfd> &pfds, size_t startIdx) override {
        if (mPowerMgr) mPowerMgr->processPollEvents(pfds, startIdx);
    }

    void stopAudioForApp(const std::string &appId) override {
        if (!appId.empty()) {
            AudioPlayerEngine::instance().stopForApp(appId);
            SfxMixer::instance().unloadAllForApp(appId);
            MediaSessionManager::instance().clearSession(appId);
        }
    }

    BackendAudioStatus queryAudioStatus() const override {
        auto ms = MediaSessionManager::instance().currentSession();
        if (ms.active) {
            BackendAudioStatus out;
            out.active = true;
            out.playing = ms.playing;
            out.paused = ms.paused;
            out.appId = ms.appId;
            out.positionMs = ms.estimatedPositionMs();
            out.rate = ms.rate;
            return out;
        }
        auto st = AudioPlayerEngine::instance().status();
        BackendAudioStatus out;
        out.active = st.active;
        out.playing = st.playing;
        out.paused = st.paused;
        out.appId = st.appId;
        out.uuid = st.uuid;
        out.positionMs = st.positionMs;
        out.rate = st.rate;
        return out;
    }

    int dispatchAidEvent(JSContext *ctx,
                         const std::string &evType,
                         const std::string &rawJson) override {
        return dispatchAidEventToJs(ctx, evType, rawJson);
    }

private:
    RuntimePlatformProfile mProfile;
    WlCairoWindow *mWindow = nullptr;
    PlatformHostCallbacks mHostCbs;
    std::unique_ptr<PowerManager> mPowerMgr;
    AidClient mAidClient;
    EdgeGestureRecognizer mEdgeGestures;
};

} // namespace

std::unique_ptr<IPlatformBackend> createPlatformBackend(const RuntimePlatformProfile & /*profile*/) {
    return std::make_unique<OpenPenOsBackend>();
}

} // namespace openfalcon
