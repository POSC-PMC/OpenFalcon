// SPDX-License-Identifier: MIT
#include "openfalcon/notification_center.h"

#include <chrono>

namespace openfalcon {

namespace {

int64_t nowMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

int64_t wallNowMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
}

} // namespace

NotificationCenter &NotificationCenter::instance() {
    static NotificationCenter sInst;
    return sInst;
}

void NotificationCenter::setHeadsUpCallback(HeadsUpCallback cb) {
    std::lock_guard<std::mutex> lk(mMutex);
    mHeadsUpCb = std::move(cb);
}

void NotificationCenter::setChangeCallback(ChangeCallback cb) {
    std::lock_guard<std::mutex> lk(mMutex);
    mChangeCb = std::move(cb);
}

uint64_t NotificationCenter::post(const NotificationPostOptions &opts) {
    if (opts.title.empty() && opts.body.empty()) return 0;

    NotificationItem item;
    HeadsUpCallback headsUpCb;
    ChangeCallback changeCb;
    {
        std::lock_guard<std::mutex> lk(mMutex);
        int64_t ts = wallNowMs();
        if (ts <= 0) ts = nowMs();

        // Update existing item in-place if (appId, tag) matches
        if (!opts.tag.empty()) {
            for (auto it = mItems.begin(); it != mItems.end(); ++it) {
                if (it->appId == opts.appId && it->tag == opts.tag) {
                    NotificationItem updated = *it;
                    updated.appName = opts.appName.empty() ? it->appName : opts.appName;
                    updated.title = opts.title;
                    updated.body = opts.body;
                    updated.actionUrl = opts.actionUrl.empty()
                                            ? (!opts.appId.empty() ? ("falcon://" + opts.appId + "/index") : it->actionUrl)
                                            : opts.actionUrl;
                    updated.priority = opts.priority;
                    updated.ongoing = opts.ongoing;
                    updated.read = false;
                    updated.timestampMs = ts;
                    mItems.erase(it);
                    mItems.insert(mItems.begin(), updated);
                    item = updated;
                    headsUpCb = mHeadsUpCb;
                    changeCb = mChangeCb;
                    break;
                }
            }
        }

        if (item.id == 0) {
            item.id = mNextId++;
            item.appId = opts.appId;
            item.appName = opts.appName;
            item.tag = opts.tag;
            item.title = opts.title;
            item.body = opts.body;
            item.actionUrl = !opts.actionUrl.empty()
                                 ? opts.actionUrl
                                 : (!opts.appId.empty() ? ("falcon://" + opts.appId + "/index") : std::string());
            item.priority = opts.priority;
            item.ongoing = opts.ongoing;
            item.read = false;
            item.timestampMs = ts;
            mItems.insert(mItems.begin(), item);
            if (mItems.size() > kMaxNotifications) {
                // Evict oldest non-ongoing item from the back first
                bool erased = false;
                for (size_t i = mItems.size(); i > 0; --i) {
                    if (!mItems[i - 1].ongoing) {
                        mItems.erase(mItems.begin() + static_cast<ptrdiff_t>(i - 1));
                        erased = true;
                        break;
                    }
                }
                if (!erased) {
                    mItems.pop_back();
                }
            }
            headsUpCb = mHeadsUpCb;
            changeCb = mChangeCb;
        }
    }

    if (changeCb) changeCb();
    if (headsUpCb && opts.headsUp && opts.priority != NotificationPriority::Low) {
        headsUpCb(item);
    }
    return item.id;
}

bool NotificationCenter::dismiss(uint64_t id) {
    if (id == 0) return false;
    ChangeCallback changeCb;
    bool removed = false;
    {
        std::lock_guard<std::mutex> lk(mMutex);
        for (auto it = mItems.begin(); it != mItems.end(); ++it) {
            if (it->id == id) {
                mItems.erase(it);
                removed = true;
                changeCb = mChangeCb;
                break;
            }
        }
    }
    if (removed && changeCb) changeCb();
    return removed;
}

bool NotificationCenter::dismissByTag(const std::string &appId, const std::string &tag) {
    if (tag.empty()) return false;
    ChangeCallback changeCb;
    bool removed = false;
    {
        std::lock_guard<std::mutex> lk(mMutex);
        for (auto it = mItems.begin(); it != mItems.end(); ) {
            if (it->appId == appId && it->tag == tag) {
                it = mItems.erase(it);
                removed = true;
            } else {
                ++it;
            }
        }
        if (removed) changeCb = mChangeCb;
    }
    if (removed && changeCb) changeCb();
    return removed;
}

void NotificationCenter::clearAll(bool includeOngoing) {
    ChangeCallback changeCb;
    bool changed = false;
    {
        std::lock_guard<std::mutex> lk(mMutex);
        if (includeOngoing) {
            changed = !mItems.empty();
            mItems.clear();
        } else {
            for (auto it = mItems.begin(); it != mItems.end(); ) {
                if (!it->ongoing) {
                    it = mItems.erase(it);
                    changed = true;
                } else {
                    ++it;
                }
            }
        }
        if (changed) changeCb = mChangeCb;
    }
    if (changed && changeCb) changeCb();
}

void NotificationCenter::markAllRead() {
    ChangeCallback changeCb;
    bool changed = false;
    {
        std::lock_guard<std::mutex> lk(mMutex);
        for (auto &it : mItems) {
            if (!it.read) {
                it.read = true;
                changed = true;
            }
        }
        if (changed) changeCb = mChangeCb;
    }
    if (changed && changeCb) changeCb();
}

std::vector<NotificationItem> NotificationCenter::list() const {
    std::lock_guard<std::mutex> lk(mMutex);
    return mItems;
}

size_t NotificationCenter::unreadCount() const {
    std::lock_guard<std::mutex> lk(mMutex);
    size_t n = 0;
    for (const auto &it : mItems) {
        if (!it.read) ++n;
    }
    return n;
}

} // namespace openfalcon
