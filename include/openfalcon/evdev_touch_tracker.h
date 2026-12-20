// SPDX-License-Identifier: MIT
// Shared 5-slot Linux evdev multi-touch (MT Protocol B + single-touch BTN_TOUCH fallback)
// state machine with coordinate scaling/rotation, yd_hal_tap synthetic keep-awake filtering,
// and per-drain Move coalescing. Used identically by Wayland evdev fallback and KMS/FBDEV.
#pragma once

#include <algorithm>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <linux/input.h>
#include <sys/ioctl.h>
#include <unistd.h>

namespace openfalcon {

#ifndef OPENFALCON_TOUCH_PHASE_DEFINED
#define OPENFALCON_TOUCH_PHASE_DEFINED
enum class TouchPhase : uint8_t {
    Down = 0,
    Move = 1,
    Up = 2,
    Cancel = 3
};
#endif

constexpr uint32_t kEvdevMaxTouchSlots = 5;

struct EvdevTouchConfig {
    // Target coordinate bounds (surface pixels for Wayland evdev, logical pixels for KMS)
    int targetWidth = 800;
    int targetHeight = 254;
    // Content dimensions inside a strip viewport
    int contentWidth = 800;
    int contentHeight = 254;
    int stripOffsetY = 0;
    // Sensor span dimensions used for ABS scaling (typically bufW/bufH for Wayland, logicalW/logicalH for KMS)
    int spanWidth = 800;
    int spanHeight = 254;
    // Raw sensor orientation & bezel offsets
    int tpDirection = 0; // normalized to 0, 90, 180, 270
    int tpXOffset = 0;
    int tpYOffset = 0;
    // Filter out-of-bounds synthetic keep-awake taps injected by stock yd_hal_tap()
    bool filterSyntheticTap = false;
};

class EvdevTouchTracker {
public:
    using RawEmitFn = std::function<void(TouchPhase phase, int rawX, int rawY, int64_t eventTimeMs, uint32_t slot)>;
    using SynthDropFn = std::function<void(TouchPhase inferredPhase, int rawX, int rawY, int64_t eventTimeMs, uint32_t slot)>;

    struct SlotState {
        bool down = false;
        bool hasCoords = false;
        bool syntheticFrame = false;
        bool rawXIsSynthetic = false;
        bool rawYIsSynthetic = false;
        bool hasExplicitMt = false;
        int lastRawX = 0;
        int lastRawY = 0;
        int64_t synthHoldUntilMs = 0;
    };

    void reset() {
        for (uint32_t s = 0; s < kEvdevMaxTouchSlots; ++s) {
            mSlots[s] = SlotState{};
        }
        mMinX = mMaxX = mMinY = mMaxY = 0;
        mSlot = 0;
        mLastRawX = mLastRawY = 0;
        mHasMtAxes = false;
        mAnyDown = false;
    }

    void configure(const EvdevTouchConfig &cfg) {
        mCfg = cfg;
        mCfg.tpDirection = ((mCfg.tpDirection % 360) + 360) % 360;
    }

    const EvdevTouchConfig &config() const { return mCfg; }

    static int scaleAxis(int val, int minV, int maxV, int span, int tpOffset) {
        if (maxV <= minV || span <= 1) return val;
        if (minV == 0 && (maxV == span || maxV + 1 == span)) return val;
        // Uncropped 1:1 touch sensor over an offset strip viewport (e.g. X7/X5 480px sensor over 254/266px strip, tpXOffset=113)
        if (minV == 0 && tpOffset > 0 && (maxV + 1 >= span + tpOffset) &&
            (maxV + 1 <= span + tpOffset * 2 + 32)) {
            return val;
        }
        double norm = static_cast<double>(val - minV) / static_cast<double>(maxV - minV);
        return static_cast<int>(norm * static_cast<double>(span - 1) + 0.5);
    }

    static void mapRawToTarget(const EvdevTouchConfig &cfg, int rawX, int rawY, double &outSx, double &outSy) {
        const int x = rawX - cfg.tpXOffset;
        const int y = rawY - cfg.tpYOffset;
        const int contentW = (cfg.contentWidth > 0) ? cfg.contentWidth : cfg.targetWidth;
        const int contentH = (cfg.contentHeight > 0) ? cfg.contentHeight : cfg.targetHeight;
        const int dir = ((cfg.tpDirection % 360) + 360) % 360;
        double sx = 0.0;
        double sy = 0.0;
        switch (dir) {
            case 90:
                sx = static_cast<double>(y);
                sy = static_cast<double>(cfg.stripOffsetY + (contentH - 1 - x));
                break;
            case 180:
                sx = static_cast<double>(contentW - 1 - x);
                sy = static_cast<double>(cfg.stripOffsetY + (contentH - 1 - y));
                break;
            case 270:
                sx = static_cast<double>(cfg.targetWidth - 1 - y);
                sy = static_cast<double>(cfg.stripOffsetY + x);
                break;
            default: // 0
                sx = static_cast<double>(x);
                sy = static_cast<double>(cfg.stripOffsetY + y);
                break;
        }
        outSx = std::clamp(sx, 0.0, static_cast<double>(std::max(1, cfg.targetWidth) - 1));
        outSy = std::clamp(sy, 0.0, static_cast<double>(std::max(1, cfg.targetHeight) - 1));
    }

    void initFromFd(int fd) {
        reset();
        if (fd < 0) return;
        const int xSpan = targetSpanX();
        const int ySpan = targetSpanY();

        struct input_absinfo absSlot{};
        if (ioctl(fd, EVIOCGABS(ABS_MT_SLOT), &absSlot) == 0 && absSlot.value >= 0) {
            mSlot = absSlot.value;
        }

        struct input_absinfo absX{}, absY{};
        if (ioctl(fd, EVIOCGABS(ABS_MT_POSITION_X), &absX) == 0 &&
            ioctl(fd, EVIOCGABS(ABS_MT_POSITION_Y), &absY) == 0 &&
            absX.maximum > absX.minimum && absY.maximum > absY.minimum) {
            mHasMtAxes = true;
            seedInitialAxes(absX.minimum, absX.maximum, absX.value, absY.minimum, absY.maximum, absY.value, xSpan, ySpan);
        } else if (ioctl(fd, EVIOCGABS(ABS_X), &absX) == 0 &&
                   ioctl(fd, EVIOCGABS(ABS_Y), &absY) == 0 &&
                   absX.maximum > absX.minimum && absY.maximum > absY.minimum) {
            mHasMtAxes = false;
            seedInitialAxes(absX.minimum, absX.maximum, absX.value, absY.minimum, absY.maximum, absY.value, xSpan, ySpan);
        }
    }

    void setAbsRangesForTest(int minX, int maxX, int minY, int maxY,
                             bool hasMtAxes = true, int initSlot = 0,
                             int initX = 0, int initY = 0) {
        reset();
        mHasMtAxes = hasMtAxes;
        mSlot = initSlot;
        seedInitialAxes(minX, maxX, initX, minY, maxY, initY, targetSpanX(), targetSpanY());
    }

    void feedEvents(const struct input_event *evs, size_t count, int64_t nowMs,
                    const RawEmitFn &emitFn, const SynthDropFn &dropFn = nullptr) {
        if (!evs || count == 0) return;

        const int xSpan = targetSpanX();
        const int ySpan = targetSpanY();

        bool syncPendingDown[kEvdevMaxTouchSlots]{};
        bool explicitBtnTouchDown[kEvdevMaxTouchSlots]{};
        bool syncPendingUp[kEvdevMaxTouchSlots]{};
        bool frameHasSyntheticCoord[kEvdevMaxTouchSlots]{};
        bool havePendingMove[kEvdevMaxTouchSlots]{};
        int pendingMoveX[kEvdevMaxTouchSlots]{};
        int pendingMoveY[kEvdevMaxTouchSlots]{};
        int64_t pendingMoveMs[kEvdevMaxTouchSlots]{};

        for (uint32_t s = 0; s < kEvdevMaxTouchSlots; ++s) {
            if (s == 0 && !mSlots[0].hasExplicitMt) {
                mSlots[0].lastRawX = mLastRawX;
                mSlots[0].lastRawY = mLastRawY;
            }
            pendingMoveX[s] = mSlots[s].lastRawX;
            pendingMoveY[s] = mSlots[s].lastRawY;
        }

        for (size_t i = 0; i < count; ++i) {
            const auto &e = evs[i];
            if (e.type == EV_ABS) {
                if (e.code == ABS_MT_SLOT) {
                    mSlot = e.value;
                } else if (mSlot >= 0 && mSlot < static_cast<int>(kEvdevMaxTouchSlots)) {
                    const uint32_t s = static_cast<uint32_t>(mSlot);
                    SlotState &st = mSlots[s];
                    if (e.code == ABS_MT_POSITION_X || (s == 0 && e.code == ABS_X)) {
                        if (isSyntheticTapCoord(e.value, mMaxX, xSpan)) {
                            frameHasSyntheticCoord[s] = true;
                            st.syntheticFrame = true;
                            st.rawXIsSynthetic = true;
                        } else {
                            st.rawXIsSynthetic = false;
                            st.lastRawX = scaleAxis(e.value, mMinX, mMaxX, xSpan, mCfg.tpXOffset);
                            st.hasCoords = true;
                            if (s == 0) mLastRawX = st.lastRawX;
                        }
                    } else if (e.code == ABS_MT_POSITION_Y || (s == 0 && e.code == ABS_Y)) {
                        if (isSyntheticTapCoord(e.value, mMaxY, ySpan)) {
                            frameHasSyntheticCoord[s] = true;
                            st.syntheticFrame = true;
                            st.rawYIsSynthetic = true;
                        } else {
                            st.rawYIsSynthetic = false;
                            st.lastRawY = scaleAxis(e.value, mMinY, mMaxY, ySpan, mCfg.tpYOffset);
                            st.hasCoords = true;
                            if (s == 0) mLastRawY = st.lastRawY;
                        }
                    } else if (e.code == ABS_MT_TRACKING_ID) {
                        mHasMtAxes = true;
                        st.hasExplicitMt = true;
                        if (e.value >= 0) syncPendingDown[s] = true;
                        else syncPendingUp[s] = true;
                    }
                }
            } else if (e.type == EV_KEY && e.code == BTN_TOUCH) {
                if (e.value != 0) {
                    if (!mSlots[0].hasExplicitMt) {
                        syncPendingDown[0] = true;
                        explicitBtnTouchDown[0] = true;
                    }
                } else {
                    for (uint32_t s = 0; s < kEvdevMaxTouchSlots; ++s) {
                        if (mSlots[s].down) syncPendingUp[s] = true;
                    }
                }
            } else if (e.type == EV_SYN && e.code == SYN_REPORT) {
                for (uint32_t s = 0; s < kEvdevMaxTouchSlots; ++s) {
                    SlotState &st = mSlots[s];
                    if (!frameHasSyntheticCoord[s] && st.hasCoords && !st.rawXIsSynthetic && !st.rawYIsSynthetic) {
                        st.syntheticFrame = false;
                    }
                    // Linux evdev deduplicates unchanged ABS_MT_POSITION_{X,Y} across consecutive yd_hal_tap()
                    // calls; keep per-axis raw{X,Y}IsSynthetic sticky until in-bounds coords arrive.
                    const bool isSynthSlot = st.syntheticFrame || st.rawXIsSynthetic || st.rawYIsSynthetic;
                    if (isSynthSlot) {
                        if (dropFn) {
                            TouchPhase inferred = syncPendingDown[s]
                                                      ? TouchPhase::Down
                                                      : (syncPendingUp[s] ? TouchPhase::Up : TouchPhase::Move);
                            dropFn(inferred, st.lastRawX, st.lastRawY, nowMs, s);
                        }
                        if (st.down) {
                            // Keep active real finger alive across stock keep-awake synthetic taps
                            st.synthHoldUntilMs = nowMs + 180;
                            havePendingMove[s] = false;
                        }
                        if (syncPendingUp[s] && !st.down) st.syntheticFrame = false;
                        else if (!syncPendingDown[s]) st.syntheticFrame = false;
                        frameHasSyntheticCoord[s] = false;
                        st.hasCoords = false;
                        syncPendingDown[s] = false;
                        explicitBtnTouchDown[s] = false;
                        syncPendingUp[s] = false;
                        continue;
                    }
                    if (st.down && st.synthHoldUntilMs > 0) {
                        st.synthHoldUntilMs = 0;
                        if (syncPendingDown[s]) {
                            syncPendingDown[s] = false;
                            explicitBtnTouchDown[s] = false;
                            if (st.hasCoords && !syncPendingUp[s]) {
                                havePendingMove[s] = true;
                                pendingMoveX[s] = st.lastRawX;
                                pendingMoveY[s] = st.lastRawY;
                                pendingMoveMs[s] = nowMs;
                            }
                        }
                    }
                    if (syncPendingDown[s] && st.down && (explicitBtnTouchDown[s] || !syncPendingUp[s])) {
                        st.down = false;
                        st.synthHoldUntilMs = 0;
                        havePendingMove[s] = false;
                        if (emitFn) emitFn(TouchPhase::Cancel, st.lastRawX, st.lastRawY, nowMs, s);
                    }
                    bool didDown = false;
                    if (syncPendingDown[s] && !st.down) {
                        st.down = true;
                        didDown = true;
                        st.synthHoldUntilMs = 0;
                        syncPendingDown[s] = false;
                        havePendingMove[s] = false;
                        if (emitFn) emitFn(TouchPhase::Down, st.lastRawX, st.lastRawY, nowMs, s);
                    }
                    if (syncPendingUp[s] && st.down) {
                        if (havePendingMove[s]) {
                            if (emitFn) emitFn(TouchPhase::Move, pendingMoveX[s], pendingMoveY[s], pendingMoveMs[s], s);
                            havePendingMove[s] = false;
                        }
                        st.down = false;
                        st.synthHoldUntilMs = 0;
                        syncPendingUp[s] = false;
                        if (emitFn) emitFn(TouchPhase::Up, st.lastRawX, st.lastRawY, nowMs, s);
                    } else if (!didDown && !syncPendingDown[s] && !syncPendingUp[s] && st.down && st.hasCoords) {
                        havePendingMove[s] = true;
                        pendingMoveX[s] = st.lastRawX;
                        pendingMoveY[s] = st.lastRawY;
                        pendingMoveMs[s] = nowMs;
                    }
                    frameHasSyntheticCoord[s] = false;
                    st.hasCoords = false;
                    syncPendingDown[s] = false;
                    explicitBtnTouchDown[s] = false;
                    syncPendingUp[s] = false;
                }
                refreshAnyDown();
            }
        }

        for (uint32_t s = 0; s < kEvdevMaxTouchSlots; ++s) {
            if (havePendingMove[s] && mSlots[s].down) {
                if (emitFn) emitFn(TouchPhase::Move, pendingMoveX[s], pendingMoveY[s], pendingMoveMs[s], s);
            }
        }
    }

    void drainFd(int fd, int64_t nowMs, const RawEmitFn &emitFn,
                 const SynthDropFn &dropFn = nullptr, bool *outDisconnected = nullptr) {
        if (outDisconnected) *outDisconnected = false;
        if (fd < 0) return;

        struct input_event batch[64];
        // Coalesce moves across multiple read() calls by buffering up to one full drain wave per pass.
        // In practice evdev nonblock returns <= 64 events almost always, and preserving exact per-read
        // SYN_REPORT semantics keeps behavior identical to the original loops.
        for (;;) {
            ssize_t n = ::read(fd, batch, sizeof(batch));
            if (n < 0) {
                if (errno == ENODEV && outDisconnected) {
                    *outDisconnected = true;
                }
                break;
            }
            if (n == 0) break;
            const size_t count = static_cast<size_t>(n) / sizeof(struct input_event);
            if (count > 0) {
                feedEvents(batch, count, nowMs, emitFn, dropFn);
            }
        }
    }

    int64_t checkTimers(int64_t nowMs, const RawEmitFn &emitFn) {
        int64_t best = -1;
        for (uint32_t s = 0; s < kEvdevMaxTouchSlots; ++s) {
            SlotState &st = mSlots[s];
            if (st.down && st.synthHoldUntilMs > 0) {
                if (nowMs >= st.synthHoldUntilMs) {
                    st.down = false;
                    st.synthHoldUntilMs = 0;
                    st.hasCoords = false;
                    st.syntheticFrame = false;
                    if (emitFn) emitFn(TouchPhase::Up, st.lastRawX, st.lastRawY, nowMs, s);
                } else {
                    int64_t rem = st.synthHoldUntilMs - nowMs;
                    if (best < 0 || rem < best) best = rem;
                }
            }
        }
        refreshAnyDown();
        return best;
    }

    void cancelAll(int64_t nowMs, const RawEmitFn &emitFn) {
        for (uint32_t s = 0; s < kEvdevMaxTouchSlots; ++s) {
            SlotState &st = mSlots[s];
            if (st.down) {
                st.down = false;
                st.synthHoldUntilMs = 0;
                st.hasCoords = false;
                st.syntheticFrame = false;
                if (emitFn) emitFn(TouchPhase::Cancel, st.lastRawX, st.lastRawY, nowMs, s);
            }
        }
        mAnyDown = false;
    }

    int minX() const { return mMinX; }
    int maxX() const { return mMaxX; }
    int minY() const { return mMinY; }
    int maxY() const { return mMaxY; }
    int lastRawX() const { return mLastRawX; }
    int lastRawY() const { return mLastRawY; }
    bool hasMtAxes() const { return mHasMtAxes; }
    bool anyDown() const { return mAnyDown; }

private:
    int targetSpanX() const {
        const int w = (mCfg.spanWidth > 0) ? mCfg.spanWidth : mCfg.targetWidth;
        const int h = (mCfg.spanHeight > 0) ? mCfg.spanHeight : mCfg.targetHeight;
        return (mCfg.tpDirection == 90 || mCfg.tpDirection == 270) ? h : w;
    }

    int targetSpanY() const {
        const int w = (mCfg.spanWidth > 0) ? mCfg.spanWidth : mCfg.targetWidth;
        const int h = (mCfg.spanHeight > 0) ? mCfg.spanHeight : mCfg.targetHeight;
        return (mCfg.tpDirection == 90 || mCfg.tpDirection == 270) ? w : h;
    }

    bool isSyntheticTapCoord(int rawVal, int maxV, int span) const {
        if (!mCfg.filterSyntheticTap) return false;
        int limit = (maxV > 0) ? maxV : span;
        return limit > 0 && (rawVal > limit + 16 || (limit < 1000 && rawVal >= 1000));
    }

    void seedInitialAxes(int minX, int maxX, int valX, int minY, int maxY, int valY, int xSpan, int ySpan) {
        mMinX = minX;
        mMaxX = maxX;
        mMinY = minY;
        mMaxY = maxY;
        mSlots[0].rawXIsSynthetic = isSyntheticTapCoord(valX, mMaxX, xSpan);
        mSlots[0].rawYIsSynthetic = isSyntheticTapCoord(valY, mMaxY, ySpan);
        if (!mSlots[0].rawXIsSynthetic) {
            mLastRawX = scaleAxis(valX, mMinX, mMaxX, xSpan, mCfg.tpXOffset);
            mSlots[0].lastRawX = mLastRawX;
        }
        if (!mSlots[0].rawYIsSynthetic) {
            mLastRawY = scaleAxis(valY, mMinY, mMaxY, ySpan, mCfg.tpYOffset);
            mSlots[0].lastRawY = mLastRawY;
        }
    }

    void refreshAnyDown() {
        bool any = false;
        for (uint32_t s = 0; s < kEvdevMaxTouchSlots; ++s) {
            if (mSlots[s].down) {
                any = true;
                break;
            }
        }
        mAnyDown = any;
    }

    EvdevTouchConfig mCfg{};
    SlotState mSlots[kEvdevMaxTouchSlots]{};
    int mMinX = 0;
    int mMaxX = 0;
    int mMinY = 0;
    int mMaxY = 0;
    int mSlot = 0;
    int mLastRawX = 0;
    int mLastRawY = 0;
    bool mHasMtAxes = false;
    bool mAnyDown = false;
};

} // namespace openfalcon
