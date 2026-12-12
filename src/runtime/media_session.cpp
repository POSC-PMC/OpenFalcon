// SPDX-License-Identifier: MIT
#include "openfalcon/media_session.h"

#include <algorithm>
#include <chrono>
#include <cmath>

namespace openfalcon {

namespace {

int64_t mediaNowMs() {
    using namespace std::chrono;
    return duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
}

} // namespace

const char *mediaControlActionToString(MediaControlAction action) {
    switch (action) {
        case MediaControlAction::Play:     return "play";
        case MediaControlAction::Pause:    return "pause";
        case MediaControlAction::Toggle:   return "toggle";
        case MediaControlAction::Next:     return "next";
        case MediaControlAction::Previous: return "prev";
        case MediaControlAction::Stop:     return "stop";
        case MediaControlAction::Seek:     return "seek";
        default:                           return "toggle";
    }
}

MediaControlAction parseMediaControlAction(const std::string &s) {
    if (s == "play" || s == "resume") return MediaControlAction::Play;
    if (s == "pause") return MediaControlAction::Pause;
    if (s == "next") return MediaControlAction::Next;
    if (s == "prev" || s == "previous") return MediaControlAction::Previous;
    if (s == "stop") return MediaControlAction::Stop;
    if (s == "seek") return MediaControlAction::Seek;
    return MediaControlAction::Toggle;
}

int64_t MediaSessionRecord::estimatedPositionMs(int64_t nowMs) const {
    if (!active) return 0;
    if (!playing || paused || updatedAtMs <= 0) {
        return std::max<int64_t>(0, positionMs);
    }
    int64_t ref = (nowMs > 0) ? nowMs : mediaNowMs();
    int64_t dt = std::max<int64_t>(0, ref - updatedAtMs);
    int64_t est = positionMs + static_cast<int64_t>(std::llround(static_cast<double>(dt) * rate));
    if (durationMs > 0 && est > durationMs) est = durationMs;
    return std::max<int64_t>(0, est);
}

MediaSessionManager &MediaSessionManager::instance() {
    static MediaSessionManager sInst;
    return sInst;
}

void MediaSessionManager::setMetadataResolver(MetadataResolver fn) {
    std::lock_guard<std::mutex> lk(mMutex);
    mMetaResolver = std::move(fn);
}

void MediaSessionManager::setActionDispatcher(ActionDispatcher fn) {
    std::lock_guard<std::mutex> lk(mMutex);
    mActionDispatcher = std::move(fn);
}

void MediaSessionManager::setChangeCallback(ChangeCallback cb) {
    std::lock_guard<std::mutex> lk(mMutex);
    mChangeCb = std::move(cb);
}

void MediaSessionManager::resolveAppMeta(const std::string &appId,
                                         std::string &outName,
                                         std::string &outIcon) const {
    MetadataResolver resolver;
    {
        // Note: called under mMutex only if resolver is copied; avoid deadlock by assuming fast lookup or copy
        resolver = mMetaResolver;
    }
    if (resolver) {
        resolver(appId, outName, outIcon);
    }
    if (outName.empty()) outName = appId;
}

MediaSessionRecord &MediaSessionManager::ensureRecordLocked(const std::string &appId) {
    for (auto &s : mSessions) {
        if (s.appId == appId) {
            return s;
        }
    }
    MediaSessionRecord rec;
    rec.active = true;
    rec.appId = appId;
    rec.updatedAtMs = mediaNowMs();
    if (mMetaResolver) {
        mMetaResolver(appId, rec.appName, rec.iconPath);
    }
    if (rec.appName.empty()) rec.appName = appId;
    mSessions.push_back(std::move(rec));
    return mSessions.back();
}

void MediaSessionManager::updateExplicitSession(const std::string &appId,
                                                const MediaSessionUpdate &upd) {
    if (appId.empty()) return;
    ChangeCallback cb;
    {
        std::lock_guard<std::mutex> lk(mMutex);
        MediaSessionRecord &rec = ensureRecordLocked(appId);
        rec.active = true;
        rec.explicitSdk = true;
        rec.updatedAtMs = mediaNowMs();
        if (rec.appName.empty() || rec.appName == appId) {
            if (mMetaResolver) mMetaResolver(appId, rec.appName, rec.iconPath);
            if (rec.appName.empty()) rec.appName = appId;
        }
        if (upd.hasTitle) rec.title = upd.title;
        if (upd.hasArtist) rec.artist = upd.artist;
        if (upd.hasCoverUri) rec.coverUri = upd.coverUri;
        if (upd.hasDurationMs) rec.durationMs = std::max<int64_t>(0, upd.durationMs);
        if (upd.hasPositionMs) rec.positionMs = std::max<int64_t>(0, upd.positionMs);
        if (upd.hasRate && std::isfinite(upd.rate) && upd.rate > 0.05) rec.rate = upd.rate;
        if (upd.hasPlaying) rec.playing = upd.playing;
        if (upd.hasPaused) rec.paused = upd.paused;
        else if (upd.hasPlaying) rec.paused = !upd.playing;
        if (upd.hasCapabilitiesMask) rec.capabilitiesMask = upd.capabilitiesMask;
        cb = mChangeCb;
    }
    if (cb) cb();
}

void MediaSessionManager::reportImplicitActivity(const std::string &appId,
                                                 bool playing,
                                                 bool paused,
                                                 const std::string &titleHint,
                                                 int64_t posMs,
                                                 int64_t durMs,
                                                 double rate) {
    if (appId.empty()) return;
    ChangeCallback cb;
    bool notify = false;
    {
        std::lock_guard<std::mutex> lk(mMutex);
        MediaSessionRecord *found = nullptr;
        for (auto &s : mSessions) {
            if (s.appId == appId) {
                found = &s;
                break;
            }
        }
        if (!found && !playing && !paused) {
            return;
        }
        MediaSessionRecord &rec = found ? *found : ensureRecordLocked(appId);
        bool stateChanged = (rec.playing != playing || rec.paused != paused || !rec.active);
        rec.active = playing || paused || rec.explicitSdk;
        if (!rec.active) {
            for (auto it = mSessions.begin(); it != mSessions.end(); ++it) {
                if (it->appId == appId) {
                    mSessions.erase(it);
                    break;
                }
            }
            cb = mChangeCb;
            notify = true;
        } else {
            if (rec.title.empty() && !titleHint.empty()) rec.title = titleHint;
            if (rec.title.empty()) rec.title = rec.appName + " 正在播放";
            if (!rec.explicitSdk) {
                rec.playing = playing;
                rec.paused = paused;
            } else if (playing && !rec.playing) {
                rec.playing = true;
                rec.paused = false;
            }
            if (posMs >= 0) rec.positionMs = posMs;
            if (durMs >= 0) rec.durationMs = durMs;
            if (std::isfinite(rate) && rate > 0.05) rec.rate = rate;
            rec.updatedAtMs = mediaNowMs();
            if (stateChanged) {
                cb = mChangeCb;
                notify = true;
            }
        }
    }
    if (notify && cb) cb();
}

void MediaSessionManager::clearSession(const std::string &appId) {
    if (appId.empty()) return;
    ChangeCallback cb;
    bool erased = false;
    {
        std::lock_guard<std::mutex> lk(mMutex);
        for (auto it = mSessions.begin(); it != mSessions.end(); ) {
            if (it->appId == appId) {
                it = mSessions.erase(it);
                erased = true;
            } else {
                ++it;
            }
        }
        if (mPausedByTransientAppId == appId) mPausedByTransientAppId.clear();
        if (mTransientFocusOwner == appId) mTransientFocusOwner.clear();
        cb = mChangeCb;
    }
    if (erased && cb) cb();
}

MediaSessionRecord MediaSessionManager::currentSession() const {
    std::lock_guard<std::mutex> lk(mMutex);
    const MediaSessionRecord *best = nullptr;
    for (const auto &s : mSessions) {
        if (!s.active) continue;
        if (s.playing && !s.paused) {
            if (!best || !best->playing || s.updatedAtMs >= best->updatedAtMs) {
                best = &s;
            }
        }
    }
    if (!best) {
        for (const auto &s : mSessions) {
            if (!s.active) continue;
            if (!best || s.explicitSdk > best->explicitSdk || s.updatedAtMs >= best->updatedAtMs) {
                best = &s;
            }
        }
    }
    return best ? *best : MediaSessionRecord{};
}

bool MediaSessionManager::isAppPlaying(const std::string &appId) const {
    if (appId.empty()) return false;
    std::lock_guard<std::mutex> lk(mMutex);
    for (const auto &s : mSessions) {
        if (s.appId == appId && s.active && s.playing && !s.paused) {
            return true;
        }
    }
    return false;
}

bool MediaSessionManager::dispatchControl(MediaControlAction action,
                                          int64_t seekMs,
                                          const std::string &targetAppId) {
    std::string appId = targetAppId;
    ActionDispatcher dispatcher;
    MediaControlAction resolvedAction = action;
    {
        std::lock_guard<std::mutex> lk(mMutex);
        if (appId.empty()) {
            const MediaSessionRecord *best = nullptr;
            for (const auto &s : mSessions) {
                if (!s.active) continue;
                if (!best || (s.playing && !best->playing) || s.updatedAtMs >= best->updatedAtMs) {
                    best = &s;
                }
            }
            if (best) appId = best->appId;
        }
        if (appId.empty()) return false;
        if (resolvedAction == MediaControlAction::Toggle) {
            for (const auto &s : mSessions) {
                if (s.appId == appId) {
                    resolvedAction = (s.playing && !s.paused) ? MediaControlAction::Pause
                                                              : MediaControlAction::Play;
                    break;
                }
            }
        }
        dispatcher = mActionDispatcher;
    }
    if (!dispatcher) return false;
    dispatcher(appId, resolvedAction, seekMs);
    return true;
}

void MediaSessionManager::handleBecomingNoisy() {
    std::vector<std::string> playingApps;
    ActionDispatcher dispatcher;
    {
        std::lock_guard<std::mutex> lk(mMutex);
        for (const auto &s : mSessions) {
            if (s.active && s.playing && !s.paused) {
                playingApps.push_back(s.appId);
            }
        }
        dispatcher = mActionDispatcher;
    }
    if (!dispatcher) return;
    for (const auto &appId : playingApps) {
        dispatcher(appId, MediaControlAction::Pause, 0);
    }
}

void MediaSessionManager::requestAudioFocus(const std::string &appId, AudioFocusType type) {
    if (appId.empty()) return;
    std::vector<std::string> toPause;
    ActionDispatcher dispatcher;
    {
        std::lock_guard<std::mutex> lk(mMutex);
        dispatcher = mActionDispatcher;
        if (type == AudioFocusType::GainTransient) {
            mTransientFocusOwner = appId;
            for (const auto &s : mSessions) {
                if (s.active && s.playing && !s.paused && s.appId != appId) {
                    mPausedByTransientAppId = s.appId;
                    toPause.push_back(s.appId);
                }
            }
        } else if (type == AudioFocusType::Gain) {
            for (const auto &s : mSessions) {
                if (s.active && s.playing && !s.paused && s.appId != appId) {
                    toPause.push_back(s.appId);
                }
            }
        }
    }
    if (dispatcher) {
        for (const auto &target : toPause) {
            dispatcher(target, MediaControlAction::Pause, 0);
        }
    }
}

void MediaSessionManager::abandonAudioFocus(const std::string &appId) {
    if (appId.empty()) return;
    std::string toResume;
    ActionDispatcher dispatcher;
    {
        std::lock_guard<std::mutex> lk(mMutex);
        if (mTransientFocusOwner == appId) {
            mTransientFocusOwner.clear();
            toResume = mPausedByTransientAppId;
            mPausedByTransientAppId.clear();
        }
        dispatcher = mActionDispatcher;
    }
    if (!toResume.empty() && dispatcher) {
        dispatcher(toResume, MediaControlAction::Play, 0);
    }
}

} // namespace openfalcon
