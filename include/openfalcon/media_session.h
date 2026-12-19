// SPDX-License-Identifier: MIT
#pragma once

#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <vector>

namespace openfalcon {

enum class MediaControlAction : uint8_t {
    Play = 0,
    Pause = 1,
    Toggle = 2,
    Next = 3,
    Previous = 4,
    Stop = 5,
    Seek = 6,
};

const char *mediaControlActionToString(MediaControlAction action);
MediaControlAction parseMediaControlAction(const std::string &s);

enum class AudioFocusType : uint8_t {
    Gain = 0,
    GainTransient = 1,
    MayDuck = 2,
};

enum MediaCapabilityBits : uint32_t {
    kMediaCapPlay  = 1u << 0,
    kMediaCapPause = 1u << 1,
    kMediaCapNext  = 1u << 2,
    kMediaCapPrev  = 1u << 3,
    kMediaCapSeek  = 1u << 4,
    kMediaCapStop  = 1u << 5,
};

struct MediaSessionRecord {
    bool active = false;
    std::string appId;
    std::string appName;
    std::string iconPath;
    std::string title;
    std::string artist;
    std::string coverUri;
    std::string actionUrl;
    int64_t durationMs = 0;
    int64_t positionMs = 0;
    double rate = 1.0;
    int64_t updatedAtMs = 0;
    bool playing = false;
    bool paused = false;
    bool explicitSdk = false;
    uint32_t capabilitiesMask = kMediaCapPlay | kMediaCapPause | kMediaCapStop;

    int64_t estimatedPositionMs(int64_t nowMs = 0) const;
};

struct MediaSessionUpdate {
    bool hasTitle = false;
    std::string title;
    bool hasArtist = false;
    std::string artist;
    bool hasCoverUri = false;
    std::string coverUri;
    bool hasActionUrl = false;
    std::string actionUrl;
    bool hasDurationMs = false;
    int64_t durationMs = 0;
    bool hasPositionMs = false;
    int64_t positionMs = 0;
    bool hasRate = false;
    double rate = 1.0;
    bool hasPlaying = false;
    bool playing = false;
    bool hasPaused = false;
    bool paused = false;
    bool hasCapabilitiesMask = false;
    uint32_t capabilitiesMask = kMediaCapPlay | kMediaCapPause | kMediaCapNext | kMediaCapPrev | kMediaCapSeek | kMediaCapStop;
};

class MediaSessionManager {
public:
    using MetadataResolver = std::function<void(const std::string &appId, std::string &outName, std::string &outIcon)>;
    using ActionDispatcher = std::function<void(const std::string &appId, MediaControlAction action, int64_t seekMs)>;
    using ChangeCallback = std::function<void()>;

    static MediaSessionManager &instance();

    void setMetadataResolver(MetadataResolver fn);
    void setActionDispatcher(ActionDispatcher fn);
    void setChangeCallback(ChangeCallback cb);

    void updateExplicitSession(const std::string &appId, const MediaSessionUpdate &upd);
    void reportImplicitActivity(const std::string &appId,
                                bool playing,
                                bool paused = false,
                                const std::string &titleHint = "",
                                int64_t posMs = -1,
                                int64_t durMs = -1,
                                double rate = 1.0);
    void clearSession(const std::string &appId);

    MediaSessionRecord currentSession() const;
    bool isAppPlaying(const std::string &appId) const;
    bool dispatchControl(MediaControlAction action, int64_t seekMs = 0, const std::string &targetAppId = "");
    void handleBecomingNoisy();

    void requestAudioFocus(const std::string &appId, AudioFocusType type);
    void abandonAudioFocus(const std::string &appId);

private:
    MediaSessionManager() = default;
    ~MediaSessionManager() = default;
    MediaSessionManager(const MediaSessionManager &) = delete;
    MediaSessionManager &operator=(const MediaSessionManager &) = delete;

    MediaSessionRecord &ensureRecordLocked(const std::string &appId);
    void resolveAppMeta(const std::string &appId, std::string &outName, std::string &outIcon) const;

    mutable std::mutex mMutex;
    std::vector<MediaSessionRecord> mSessions;
    std::string mPausedByTransientAppId;
    std::string mTransientFocusOwner;
    MetadataResolver mMetaResolver;
    ActionDispatcher mActionDispatcher;
    ChangeCallback mChangeCb;
};

} // namespace openfalcon
