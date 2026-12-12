// SPDX-License-Identifier: MIT
#pragma once

#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <vector>

namespace openfalcon {

enum class NotificationPriority : uint8_t {
    Low = 0,
    Default = 1,
    High = 2,
};

struct NotificationItem {
    uint64_t id = 0;
    std::string appId;
    std::string appName;
    std::string tag;
    std::string title;
    std::string body;
    std::string actionUrl;
    NotificationPriority priority = NotificationPriority::Default;
    bool ongoing = false;
    bool read = false;
    int64_t timestampMs = 0;
};

struct NotificationPostOptions {
    std::string appId;
    std::string appName;
    std::string tag;
    std::string title;
    std::string body;
    std::string actionUrl;
    NotificationPriority priority = NotificationPriority::Default;
    bool ongoing = false;
    bool headsUp = true;
};

class NotificationCenter {
public:
    using HeadsUpCallback = std::function<void(const NotificationItem &item)>;
    using ChangeCallback = std::function<void()>;

    static constexpr size_t kMaxNotifications = 32;

    static NotificationCenter &instance();

    void setHeadsUpCallback(HeadsUpCallback cb);
    void setChangeCallback(ChangeCallback cb);

    uint64_t post(const NotificationPostOptions &opts);
    bool dismiss(uint64_t id);
    bool dismissByTag(const std::string &appId, const std::string &tag);
    void clearAll(bool includeOngoing = false);
    void markAllRead();

    std::vector<NotificationItem> list() const;
    size_t unreadCount() const;

private:
    NotificationCenter() = default;
    ~NotificationCenter() = default;
    NotificationCenter(const NotificationCenter &) = delete;
    NotificationCenter &operator=(const NotificationCenter &) = delete;

    mutable std::mutex mMutex;
    std::vector<NotificationItem> mItems;
    uint64_t mNextId = 1;
    HeadsUpCallback mHeadsUpCb;
    ChangeCallback mChangeCb;
};

} // namespace openfalcon
