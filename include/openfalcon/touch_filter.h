// SPDX-License-Identifier: MIT
// Small-screen / Wearable Touch Processing Algorithms for OpenFalcon:
//   1. Continuous Defuzz Hysteresis (libinput tp_hysteresis model)
//   2. 1€ Filter (Casiez, Roussel & Vogel, CHI 2012) for zero-lag drag smoothing
//   3. Pre-Lift Centroid Stabilizer & Monotonic Trajectory Analyzer (WearOS / libinput)
//   4. Impulse Velocity Tracker (AOSP frameworks/native/libs/input/VelocityTracker.cpp)
//   5. Physical Spline OverScroller (Android / greenui SplineOverScroller curve)
#pragma once

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>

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

enum class TouchProfileKind : uint8_t {
    Standard = 0,
    GameUi = 1,
    GamePlay = 2
};

enum class TouchModePref : uint8_t {
    Auto = 0,
    Standard = 1,
    Game = 2
};

inline const char *touchProfileKindToString(TouchProfileKind kind) {
    switch (kind) {
        case TouchProfileKind::GameUi: return "game_ui";
        case TouchProfileKind::GamePlay: return "game_play";
        default: return "standard";
    }
}

inline const char *touchModePrefToString(TouchModePref pref) {
    switch (pref) {
        case TouchModePref::Standard: return "standard";
        case TouchModePref::Game: return "game";
        default: return "auto";
    }
}

inline TouchModePref parseTouchModePref(const char *s, TouchModePref fallback = TouchModePref::Auto) {
    if (!s || !s[0]) return fallback;
    if (std::strcmp(s, "standard") == 0 || std::strcmp(s, "std") == 0 || std::strcmp(s, "normal") == 0) {
        return TouchModePref::Standard;
    }
    if (std::strcmp(s, "game") == 0 || std::strcmp(s, "sensitive") == 0 || std::strcmp(s, "fast") == 0) {
        return TouchModePref::Game;
    }
    if (std::strcmp(s, "auto") == 0) {
        return TouchModePref::Auto;
    }
    return fallback;
}

class Hysteresis2D {
public:
    explicit Hysteresis2D(float marginX = 2.0f, float marginY = 2.0f)
        : mMarginX(marginX), mMarginY(marginY) {}

    void setMargins(float mx, float my) {
        mMarginX = std::max(0.0f, mx);
        mMarginY = std::max(0.0f, my);
    }

    void reset(float x, float y) {
        mAnchorX = x;
        mAnchorY = y;
        mInitialized = true;
    }

    void filter(float rawX, float rawY, float &outX, float &outY) {
        if (!mInitialized) {
            reset(rawX, rawY);
        } else {
            mAnchorX = stepAxis(rawX, mAnchorX, mMarginX);
            mAnchorY = stepAxis(rawY, mAnchorY, mMarginY);
        }
        outX = mAnchorX;
        outY = mAnchorY;
    }

private:
    static float stepAxis(float in, float anchor, float margin) {
        float diff = in - anchor;
        if (std::fabs(diff) <= margin) return anchor;
        return (diff > 0.0f) ? (in - margin) : (in + margin);
    }

    float mMarginX = 2.0f;
    float mMarginY = 2.0f;
    float mAnchorX = 0.0f;
    float mAnchorY = 0.0f;
    bool mInitialized = false;
};

class OneEuroFilter1D {
public:
    OneEuroFilter1D(double minCutoff = 1.6, double beta = 0.14, double dCutoff = 4.0)
        : mMinCutoff(minCutoff), mBeta(beta), mDCutoff(dCutoff) {}

    void configure(double minCutoff, double beta, double dCutoff = 1.0) {
        mMinCutoff = std::max(0.1, minCutoff);
        mBeta = std::max(0.0, beta);
        mDCutoff = std::max(0.1, dCutoff);
    }

    void reset() {
        mInitialized = false;
        mPrevRaw = 0.0;
        mHatX = 0.0;
        mHatDX = 0.0;
        mLastTimeMs = -1;
    }

    void reset(double initialValue, int64_t tMs) {
        mInitialized = true;
        mPrevRaw = initialValue;
        mHatX = initialValue;
        mHatDX = 0.0;
        mLastTimeMs = tMs;
    }

    double filter(double x, int64_t tMs) {
        if (!mInitialized) {
            reset(x, tMs);
            return x;
        }
        double dt = 1.0 / 60.0;
        if (tMs > 0 && mLastTimeMs > 0 && tMs > mLastTimeMs) {
            dt = std::clamp(static_cast<double>(tMs - mLastTimeMs) * 0.001, 0.002, 0.100);
        }
        mLastTimeMs = tMs;

        double dx = (x - mPrevRaw) / dt;
        mPrevRaw = x;

        double aD = smoothingAlpha(mDCutoff, dt);
        mHatDX = aD * dx + (1.0 - aD) * mHatDX;

        double cutoff = mMinCutoff + mBeta * std::fabs(mHatDX);
        double aX = smoothingAlpha(cutoff, dt);
        mHatX = aX * x + (1.0 - aX) * mHatX;
        return mHatX;
    }

private:
    static double smoothingAlpha(double cutoffHz, double dtSec) {
        constexpr double kTwoPi = 6.28318530717958647692;
        double tau = 1.0 / (kTwoPi * cutoffHz);
        return 1.0 / (1.0 + tau / dtSec);
    }

    double mMinCutoff = 1.6;
    double mBeta = 0.14;
    double mDCutoff = 4.0;
    bool mInitialized = false;
    double mPrevRaw = 0.0;
    double mHatX = 0.0;
    double mHatDX = 0.0;
    int64_t mLastTimeMs = -1;
};

class OneEuroFilter2D {
public:
    OneEuroFilter2D(double minCutoff = 1.6, double beta = 0.14, double dCutoff = 4.0)
        : mFilterX(minCutoff, beta, dCutoff), mFilterY(minCutoff, beta, dCutoff) {}

    void configure(double minCutoff, double beta, double dCutoff = 4.0) {
        mFilterX.configure(minCutoff, beta, dCutoff);
        mFilterY.configure(minCutoff, beta, dCutoff);
    }

    void reset() {
        mFilterX.reset();
        mFilterY.reset();
    }

    void reset(float x, float y, int64_t tMs) {
        mFilterX.reset(x, tMs);
        mFilterY.reset(y, tMs);
    }

    void filter(float inX, float inY, int64_t tMs, float &outX, float &outY) {
        outX = static_cast<float>(mFilterX.filter(inX, tMs));
        outY = static_cast<float>(mFilterY.filter(inY, tMs));
    }

private:
    OneEuroFilter1D mFilterX;
    OneEuroFilter1D mFilterY;
};

class WearableTouchConditioner {
public:
    struct Sample {
        float rawX = 0.0f;
        float rawY = 0.0f;
        float filtX = 0.0f;
        float filtY = 0.0f;
        int64_t tMs = 0;
    };

    void setResponsiveCanvasMode(bool enabled) {
        if (mResponsiveCanvas == enabled) return;
        mResponsiveCanvas = enabled;
        mHysteresis.setMargins(enabled ? 0.8f : 2.0f, enabled ? 0.8f : 2.0f);
        mOneEuro.configure(enabled ? 3.2 : 1.6, enabled ? 0.35 : 0.14, 4.0);
    }

    void onDown(float rawX, float rawY, int64_t tMs) {
        const float hyst = mResponsiveCanvas ? 0.8f : 2.0f;
        mHysteresis.setMargins(hyst, hyst);
        mHysteresis.reset(rawX, rawY);
        mOneEuro.configure(mResponsiveCanvas ? 3.2 : 1.6, mResponsiveCanvas ? 0.35 : 0.14, 4.0);
        mOneEuro.reset(rawX, rawY, tMs);

        mDownX = mLastHystX = rawX;
        mDownY = mLastHystY = rawY;
        mDownTimeMs = tMs;
        mLastTimeMs = tMs;

        mPathLenX = 0.0f;
        mPathLenY = 0.0f;
        mConsistentStepsX = 0;
        mConsistentStepsY = 0;
        mDirSignX = 0;
        mDirSignY = 0;
        mMovePackets = 0;
        mHistoryHead = 0;
        mHistoryCount = 0;
        pushSample(rawX, rawY, rawX, rawY, tMs);
    }

    // Processes an incoming Move sample: applies continuous hysteresis before drag lock,
    // and smoothly blends in the 1€ filter once dragging is active.
    void onMove(float rawX, float rawY, int64_t &ioTimeMs, bool draggingActive,
                float &outX, float &outY) {
        if (ioTimeMs <= mLastTimeMs) {
            ioTimeMs = mLastTimeMs + 1;
        }
        mLastTimeMs = ioTimeMs;
        ++mMovePackets;

        float hx = rawX, hy = rawY;
        mHysteresis.filter(rawX, rawY, hx, hy);

        float stepDx = hx - mLastHystX;
        float stepDy = hy - mLastHystY;
        mPathLenX += std::fabs(stepDx);
        mPathLenY += std::fabs(stepDy);

        updateAxisConsistency(stepDx, mDirSignX, mConsistentStepsX);
        updateAxisConsistency(stepDy, mDirSignY, mConsistentStepsY);

        mLastHystX = hx;
        mLastHystY = hy;

        if (draggingActive) {
            mOneEuro.filter(hx, hy, ioTimeMs, outX, outY);
        } else {
            // Prime 1€ filter on hysteresis trajectory so transition into drag is seamless
            float dummyX = hx, dummyY = hy;
            mOneEuro.filter(hx, hy, ioTimeMs, dummyX, dummyY);
            outX = hx;
            outY = hy;
        }
        pushSample(rawX, rawY, outX, outY, ioTimeMs);
    }

    void primeDragAnchor(float x, float y, int64_t tMs) {
        mOneEuro.reset(x, y, tMs);
    }

    // Detects single-frame capacitive peel-off jump right before finger release:
    // If the touch stayed stationary within <= 9.5px of Down up until 28ms prior to Up,
    // and only jumped in the final <= 28ms (<= 2 packets) during lift-off, returns the
    // stabilized pre-lift coordinate so the intended tap is not corrupted.
    void stabilizeRelease(float rawUpX, float rawUpY, int64_t &ioUpTimeMs,
                          float &outX, float &outY, bool &outWasPeelJump) {
        outWasPeelJump = false;
        if (ioUpTimeMs < mLastTimeMs) {
            ioUpTimeMs = mLastTimeMs;
        }
        float hx = rawUpX, hy = rawUpY;
        mHysteresis.filter(rawUpX, rawUpY, hx, hy);
        outX = hx;
        outY = hy;

        if (mHistoryCount == 0) return;

        float curDist = std::hypot(hx - mDownX, hy - mDownY);
        if (curDist <= 7.5f || curDist > 26.0f) {
            return;
        }

        // Inspect trajectory prior to the final 28ms lift-off peel window.
        // Note: sample i == 0 is onDown() itself (dFromDown == 0 trivially), so i == 0 alone
        // must not qualify a 30-50ms quick flick (where Move breaks >9px within ~12-25ms) as a stationary hold.
        const int64_t peelWindowMs = 28;
        bool hadPostDownPreLiftAnchor = false;
        bool preLiftAllStationary = true;
        int tailSpikePackets = 0;
        int64_t firstSpikeTimeMs = ioUpTimeMs;
        float anchorX = mDownX;
        float anchorY = mDownY;

        for (size_t i = 0; i < mHistoryCount; ++i) {
            // Iterate chronologically from oldest to newest
            size_t oldestIdx = (mHistoryHead + kMaxHistory - mHistoryCount) % kMaxHistory;
            const Sample &s = mHistory[(oldestIdx + i) % kMaxHistory];
            int64_t timeBeforeUp = ioUpTimeMs - s.tMs;
            float dFromDown = std::hypot(s.filtX - mDownX, s.filtY - mDownY);
            if (dFromDown > 9.0f && s.tMs < firstSpikeTimeMs) {
                firstSpikeTimeMs = s.tMs;
            }
            if (timeBeforeUp > peelWindowMs) {
                if (dFromDown > 9.0f) {
                    preLiftAllStationary = false;
                    break;
                }
                if (i > 0) {
                    hadPostDownPreLiftAnchor = true;
                }
                anchorX = s.filtX;
                anchorY = s.filtY;
            } else {
                if (dFromDown > 9.0f) {
                    ++tailSpikePackets;
                }
            }
        }

        if (!preLiftAllStationary) return;
        const int64_t stationaryDwellMs = firstSpikeTimeMs - mDownTimeMs;
        const bool confirmedStationaryHold =
            (hadPostDownPreLiftAnchor && stationaryDwellMs >= 45 && tailSpikePackets <= 2) ||
            (!hadPostDownPreLiftAnchor && stationaryDwellMs >= 55 && tailSpikePackets <= 2 && curDist <= 16.0f) ||
            (mMovePackets == 0 && (ioUpTimeMs - mDownTimeMs) <= 45 && curDist <= 14.0f);
        if (confirmedStationaryHold) {
            outWasPeelJump = true;
            outX = anchorX;
            outY = anchorY;
        }
    }

    // Stabilizes the release coordinate of an active horizontal drag (e.g. seekbar):
    // guards against hold-then-lift peel jumps and thumb-roll reversals in the final <= 28ms,
    // while preserving the leading edge of clean forward fast flicks into touchUp.
    void stabilizeDragRelease(float rawUpX, float rawUpY, int64_t &ioUpTimeMs,
                              float fallbackFiltX, float fallbackFiltY,
                              float &outX, float &outY) {
        if (ioUpTimeMs < mLastTimeMs) {
            ioUpTimeMs = mLastTimeMs;
        }
        float hx = rawUpX, hy = rawUpY;
        mHysteresis.filter(rawUpX, rawUpY, hx, hy);
        outX = fallbackFiltX;
        outY = fallbackFiltY;

        if (mHistoryCount == 0) {
            outX = hx;
            outY = hy;
            return;
        }

        const int64_t kPeelWindowMs = 28;
        bool hasAnchor = false;
        Sample sAnchor{};
        bool hasPrev = false;
        Sample sPrev{};

        size_t oldestIdx = (mHistoryHead + kMaxHistory - mHistoryCount) % kMaxHistory;
        for (size_t i = 0; i < mHistoryCount; ++i) {
            const Sample &s = mHistory[(oldestIdx + i) % kMaxHistory];
            int64_t timeBeforeUp = ioUpTimeMs - s.tMs;
            if (timeBeforeUp >= kPeelWindowMs) {
                hasAnchor = true;
                sAnchor = s;
            }
        }

        if (hasAnchor) {
            for (size_t i = 0; i < mHistoryCount; ++i) {
                const Sample &s = mHistory[(oldestIdx + i) % kMaxHistory];
                if (sAnchor.tMs - s.tMs >= 22) {
                    hasPrev = true;
                    sPrev = s;
                }
            }
        }

        // Case 1: Short fast flick (< 28ms total duration) where no pre-window anchor exists after Down
        if (!hasAnchor || sAnchor.tMs == mDownTimeMs) {
            float netRawDx = hx - mDownX;
            const Sample &lastMove = mHistory[(oldestIdx + mHistoryCount - 1) % kMaxHistory];
            float lastMoveRawDx = lastMove.rawX - mDownX;
            if (std::fabs(lastMoveRawDx) >= 4.0f && (hx - lastMove.rawX) * lastMoveRawDx < -2.5f) {
                // Final packet reversed against the flick direction on lift
                outX = fallbackFiltX;
                outY = fallbackFiltY;
            } else if (std::fabs(netRawDx) >= std::fabs(fallbackFiltX - mDownX)) {
                // Fast forward flick continued cleanly into touchUp: avoid trailing lag
                outX = hx;
                outY = hy;
            }
            return;
        }

        if ((ioUpTimeMs - sAnchor.tMs) <= 140 && hasPrev) {
            float dtSec = std::max(0.008f, static_cast<float>(sAnchor.tMs - sPrev.tMs) * 0.001f);
            float preDx = sAnchor.filtX - sPrev.filtX;
            float preVx = preDx / dtSec;
            float tailRawDx = hx - sAnchor.rawX;
            float absTailDx = std::fabs(tailRawDx);

            // Hold-then-lift peel: user paused before lifting, then capacitive centroid jumped in final <= 28ms
            if (std::fabs(preVx) <= 75.0f && std::fabs(preDx) <= 3.5f) {
                if (absTailDx >= 3.5f && absTailDx <= 45.0f) {
                    outX = sAnchor.filtX;
                    outY = sAnchor.filtY;
                }
                return;
            }

            // Active swipe with established direction prior to the 28ms lift window
            if (std::fabs(preDx) >= 3.0f) {
                int dir = (preDx > 0.0f) ? 1 : -1;
                // Find peak position reached in swipe direction from sAnchor through final Move samples
                float peakRawX = sAnchor.rawX;
                float peakFiltX = sAnchor.filtX;
                float peakFiltY = sAnchor.filtY;
                for (size_t i = 0; i < mHistoryCount; ++i) {
                    const Sample &s = mHistory[(oldestIdx + i) % kMaxHistory];
                    if (s.tMs >= sAnchor.tMs && (s.rawX - peakRawX) * dir > 0.0f) {
                        peakRawX = s.rawX;
                        peakFiltX = s.filtX;
                        peakFiltY = s.filtY;
                    }
                }

                float revFromPeak = (hx - peakRawX) * dir;
                if (revFromPeak <= -2.5f && std::fabs(revFromPeak) <= 45.0f) {
                    // Thumb-roll opposite-direction peel in final <= 28ms: hold peak reached
                    outX = peakFiltX;
                    outY = peakFiltY;
                    return;
                }
                if ((hx - peakRawX) * dir > 0.0f) {
                    // Clean forward continuation right into touchUp (including coalesced motion+up): zero trailing lag
                    outX = hx;
                    outY = hy;
                    return;
                }
                outX = (dir > 0) ? std::max(peakFiltX, fallbackFiltX) : std::min(peakFiltX, fallbackFiltX);
                outY = peakFiltY;
                return;
            }
        }
    }

    int movePackets() const { return mMovePackets; }
    int consistentSteps(bool horiz) const { return horiz ? mConsistentStepsX : mConsistentStepsY; }
    float pathLength(bool horiz) const { return horiz ? mPathLenX : mPathLenY; }

    float axisStraightness(bool horiz, float netDelta) const {
        float plen = horiz ? mPathLenX : mPathLenY;
        if (plen < 1.0f) return 1.0f;
        return std::clamp(std::fabs(netDelta) / plen, 0.0f, 1.0f);
    }

    // Distinguishes a real multi-sample swipe/flick from a 1-packet capacitive jump
    bool isSwipeConfirmed(bool horiz, float netDelta, float axisSpeedPxPerSec) const {
        float absDelta = std::fabs(netDelta);
        if (absDelta >= 22.0f) return true; // Large excursion is unambiguously a drag
        int steps = horiz ? mConsistentStepsX : mConsistentStepsY;
        float straight = axisStraightness(horiz, netDelta);
        if (steps >= 2 && straight >= 0.72f) return true;
        if (mMovePackets >= 3 && straight >= 0.65f) return true;
        if (steps >= 2 && std::fabs(axisSpeedPxPerSec) >= 160.0f) return true;
        return false;
    }

private:
    static constexpr size_t kMaxHistory = 16;

    static void updateAxisConsistency(float step, int &ioSign, int &ioCount) {
        if (std::fabs(step) < 0.8f) return;
        int sign = (step > 0.0f) ? 1 : -1;
        if (sign == ioSign) {
            ++ioCount;
        } else if (std::fabs(step) >= 1.6f || ioSign == 0) {
            ioSign = sign;
            ioCount = 1;
        }
    }

    void pushSample(float rx, float ry, float fx, float fy, int64_t tMs) {
        mHistory[mHistoryHead] = Sample{rx, ry, fx, fy, tMs};
        mHistoryHead = (mHistoryHead + 1) % kMaxHistory;
        if (mHistoryCount < kMaxHistory) ++mHistoryCount;
    }

    Hysteresis2D mHysteresis{2.0f, 2.0f};
    OneEuroFilter2D mOneEuro{1.6, 0.14, 4.0};
    Sample mHistory[kMaxHistory]{};
    size_t mHistoryHead = 0;
    size_t mHistoryCount = 0;

    float mDownX = 0.0f;
    float mDownY = 0.0f;
    float mLastHystX = 0.0f;
    float mLastHystY = 0.0f;
    int64_t mDownTimeMs = 0;
    int64_t mLastTimeMs = 0;
    float mPathLenX = 0.0f;
    float mPathLenY = 0.0f;
    int mConsistentStepsX = 0;
    int mConsistentStepsY = 0;
    int mDirSignX = 0;
    int mDirSignY = 0;
    int mMovePackets = 0;
    bool mResponsiveCanvas = false;
};

// AOSP ImpulseVelocityTrackerStrategy (ported from Android frameworks/native/libs/input/VelocityTracker.cpp)
class ImpulseVelocityTracker2D {
public:
    struct Sample {
        float x = 0.0f;
        float y = 0.0f;
        int64_t tMs = 0;
    };

    void reset() {
        mHead = 0;
        mCount = 0;
        mLastMoveTimeMs = -1;
    }

    void addSample(float x, float y, int64_t tMs, bool isMoveEvent = true) {
        if (mCount > 0) {
            size_t lastIdx = (mHead + kCapacity - 1) % kCapacity;
            if (tMs <= mSamples[lastIdx].tMs) {
                // Coalesce same-millisecond updates without losing monotonic ordering
                float moved = std::hypot(x - mSamples[lastIdx].x, y - mSamples[lastIdx].y);
                mSamples[lastIdx].x = x;
                mSamples[lastIdx].y = y;
                if (isMoveEvent && moved >= 0.5f) {
                    mLastMoveTimeMs = mSamples[lastIdx].tMs;
                }
                return;
            }
            if (isMoveEvent && std::hypot(x - mSamples[lastIdx].x, y - mSamples[lastIdx].y) >= 0.5f) {
                mLastMoveTimeMs = tMs;
            }
        } else if (isMoveEvent) {
            mLastMoveTimeMs = tMs;
        }

        mSamples[mHead] = Sample{x, y, tMs};
        mHead = (mHead + 1) % kCapacity;
        if (mCount < kCapacity) ++mCount;
    }

    void computeVelocity(int64_t queryTimeMs, float &outVx, float &outVy,
                         float maxVelocity = 6500.0f) const {
        outVx = 0.0f;
        outVy = 0.0f;
        if (mCount < 2) return;

        // If user paused finger still for > 48ms before release, suppress phantom fling
        if (mLastMoveTimeMs > 0 && queryTimeMs > mLastMoveTimeMs &&
            (queryTimeMs - mLastMoveTimeMs) > 48) {
            return;
        }

        size_t newestIdx = (mHead + kCapacity - 1) % kCapacity;
        const Sample &newest = mSamples[newestIdx];
        if (queryTimeMs - newest.tMs > 65) {
            return;
        }

        // Gather samples within the 100ms horizon in chronological order (pts[0] = oldest)
        Sample pts[kCapacity];
        size_t n = 0;
        for (size_t i = 0; i < mCount; ++i) {
            size_t idx = (newestIdx + kCapacity - i) % kCapacity;
            if (newest.tMs - mSamples[idx].tMs > 100) break;
            pts[n++] = mSamples[idx];
        }
        if (n < 2) return;
        std::reverse(pts, pts + n);

        // Trim noisy final release spike if the last <= 15ms packet reverses or spikes > 3.2x
        if (n >= 3) {
            int64_t dtLast = pts[n - 1].tMs - pts[n - 2].tMs;
            int64_t dtPrev = pts[n - 2].tMs - pts[n - 3].tMs;
            if (dtLast > 0 && dtLast <= 15 && dtPrev > 0) {
                float vxLast = (pts[n - 1].x - pts[n - 2].x) / static_cast<float>(dtLast);
                float vyLast = (pts[n - 1].y - pts[n - 2].y) / static_cast<float>(dtLast);
                float vxPrev = (pts[n - 2].x - pts[n - 3].x) / static_cast<float>(dtPrev);
                float vyPrev = (pts[n - 2].y - pts[n - 3].y) / static_cast<float>(dtPrev);
                float spLast = std::hypot(vxLast, vyLast);
                float spPrev = std::hypot(vxPrev, vyPrev);
                float dot = vxLast * vxPrev + vyLast * vyPrev;
                if (dot < 0.0f || (spPrev > 0.05f && spLast > spPrev * 3.2f)) {
                    --n;
                }
            }
        }

        int64_t spanMs = pts[n - 1].tMs - pts[0].tMs;
        float dist = std::hypot(pts[n - 1].x - pts[0].x, pts[n - 1].y - pts[0].y);
        if (spanMs < 8 || dist < 6.0f) return;

        float vx = computeAxisImpulse(pts, n, /*useX=*/true);
        float vy = computeAxisImpulse(pts, n, /*useX=*/false);
        outVx = std::clamp(vx, -maxVelocity, maxVelocity);
        outVy = std::clamp(vy, -maxVelocity, maxVelocity);
    }

private:
    static constexpr size_t kCapacity = 20;

    static float kineticEnergyToVelocity(float work) {
        constexpr float kSqrt2 = 1.41421356237f;
        return (work < 0.0f ? -1.0f : 1.0f) * std::sqrt(std::fabs(work)) * kSqrt2;
    }

    static float computeAxisImpulse(const Sample *pts, size_t n, bool useX) {
        float work = 0.0f;
        for (size_t i = 1; i < n; ++i) {
            int64_t dtMs = pts[i].tMs - pts[i - 1].tMs;
            if (dtMs <= 0) continue;
            float dtSec = static_cast<float>(dtMs) * 0.001f;
            float dPos = useX ? (pts[i].x - pts[i - 1].x) : (pts[i].y - pts[i - 1].y);
            float vCurr = dPos / dtSec;
            float vPrev = kineticEnergyToVelocity(work);
            float deltaWork = (vCurr - vPrev) * std::fabs(vCurr);
            if (i == 1) deltaWork *= 0.5f;
            work += deltaWork;
        }
        return kineticEnergyToVelocity(work);
    }

    Sample mSamples[kCapacity]{};
    size_t mHead = 0;
    size_t mCount = 0;
    int64_t mLastMoveTimeMs = -1;
};

// Android OverScroller$SplineOverScroller / greenui::SplineOverScroller physical deceleration curve
class SplineOverScroller1D {
public:
    void stop() {
        mActive = false;
        mCurrVelocity = 0.0f;
    }

    bool isActive() const { return mActive; }
    float currentVelocity() const { return mCurrVelocity; }
    float targetPos() const { return mFinalPos; }
    float remainingDistance(float curPos) const { return std::fabs(mFinalPos - curPos); }

    bool startFling(float startPos, float velocityPxPerSec, float minPos, float maxPos, int64_t nowMs) {
        stop();
        float absVel = std::fabs(velocityPxPerSec);
        if (absVel < 75.0f) return false;

        // Calibrated to greenui::SplineOverScroller (kPhysicalCoeff = 778.353f, INFLEXION = 0.35f)
        constexpr double kInflexion = 0.35;
        constexpr double kPhysicalCoeff = 778.353;
        constexpr double kDecelRate = 2.358201815; // ln(0.78) / ln(0.9)
        constexpr double kDecelMinusOne = kDecelRate - 1.0;

        double l = std::log(kInflexion * static_cast<double>(absVel) / kPhysicalCoeff);
        int64_t durMs = static_cast<int64_t>(std::clamp(1000.0 * std::exp(l / kDecelMinusOne), 90.0, 1800.0));
        float totalDist = static_cast<float>(kPhysicalCoeff * std::exp(l * (kDecelRate / kDecelMinusOne)));
        if (totalDist < 4.0f) return false;

        float sign = (velocityPxPerSec >= 0.0f) ? 1.0f : -1.0f;
        mStartPos = startPos;
        mMinPos = minPos;
        mMaxPos = maxPos;
        mSign = sign;
        mTotalDistance = totalDist;
        mFinalPos = std::clamp(startPos + sign * totalDist, minPos, maxPos);
        if (std::fabs(mFinalPos - startPos) < 1.0f) return false;

        mStartTimeMs = nowMs;
        mDurationMs = durMs;
        mCurrVelocity = velocityPxPerSec;
        mActive = true;
        return true;
    }

    // Advances fling to nowMs. Returns true if still moving, false once finished or clamped at boundary.
    bool update(int64_t nowMs, float &outPos, float &outVelocity) {
        if (!mActive) {
            outVelocity = 0.0f;
            return false;
        }
        int64_t elapsed = std::max<int64_t>(0, nowMs - mStartTimeMs);
        if (elapsed >= mDurationMs || mDurationMs <= 0) {
            outPos = mFinalPos;
            mActive = false;
            mCurrVelocity = 0.0f;
            outVelocity = 0.0f;
            return false;
        }

        const auto &lut = splineLut();
        float t = static_cast<float>(elapsed) / static_cast<float>(mDurationMs);
        int idx = std::clamp(static_cast<int>(t * static_cast<float>(kNumSamples)), 0, kNumSamples - 1);
        float tInf = static_cast<float>(idx) / static_cast<float>(kNumSamples);
        float tSup = static_cast<float>(idx + 1) / static_cast<float>(kNumSamples);
        float dInf = lut.pos[idx];
        float dSup = lut.pos[idx + 1];
        float velCoef = (dSup - dInf) / (tSup - tInf);
        float distCoef = dInf + (t - tInf) * velCoef;

        float rawPos = mStartPos + mSign * distCoef * mTotalDistance;
        float clampedPos = std::clamp(rawPos, mMinPos, mMaxPos);
        float currVel = mSign * velCoef * mTotalDistance / (static_cast<float>(mDurationMs) * 0.001f);

        bool hitEdge = (clampedPos <= mMinPos + 0.05f && mSign < 0.0f) ||
                       (clampedPos >= mMaxPos - 0.05f && mSign > 0.0f);
        outPos = clampedPos;
        if (hitEdge || (std::fabs(currVel) < 32.0f && std::fabs(mFinalPos - clampedPos) < 1.0f)) {
            mActive = false;
            mCurrVelocity = 0.0f;
            outVelocity = 0.0f;
            return false;
        }
        mCurrVelocity = currVel;
        outVelocity = currVel;
        return true;
    }

private:
    static constexpr int kNumSamples = 100;

    struct Lut {
        float pos[kNumSamples + 1]{};
        Lut() {
            constexpr float kStartTension = 0.5f;
            constexpr float kEndTension = 1.0f;
            constexpr float kP1 = kStartTension * 0.35f;
            constexpr float kP2 = 1.0f - kEndTension * (1.0f - 0.35f);
            float xMin = 0.0f;
            for (int i = 0; i < kNumSamples; ++i) {
                float alpha = static_cast<float>(i) / static_cast<float>(kNumSamples);
                float xMax = 1.0f;
                float x = 0.0f, coef = 0.0f;
                for (int iter = 0; iter < 24; ++iter) {
                    x = xMin + (xMax - xMin) * 0.5f;
                    coef = 3.0f * x * (1.0f - x);
                    float tx = coef * ((1.0f - x) * kP1 + x * kP2) + x * x * x;
                    if (std::fabs(tx - alpha) < 1e-5f) break;
                    if (tx > alpha) xMax = x;
                    else xMin = x;
                }
                pos[i] = coef * ((1.0f - x) * 0.5f + x) + x * x * x;
            }
            pos[kNumSamples] = 1.0f;
        }
    };

    static const Lut &splineLut() {
        static const Lut sLut{};
        return sLut;
    }

    bool mActive = false;
    float mStartPos = 0.0f;
    float mFinalPos = 0.0f;
    float mMinPos = 0.0f;
    float mMaxPos = 0.0f;
    float mSign = 1.0f;
    float mTotalDistance = 0.0f;
    float mCurrVelocity = 0.0f;
    int64_t mStartTimeMs = 0;
    int64_t mDurationMs = 0;
};

// Multi-slot game/UI touch conditioning pipeline supporting hot-swappable profiles
// (Standard, GameUi, GamePlay) without interrupting active touches.
class MultiSlotTouchPipeline {
public:
    static constexpr uint32_t kMaxSlots = 5;

    MultiSlotTouchPipeline() {
        for (uint32_t i = 0; i < kMaxSlots; ++i) {
            mHwToLogical[i] = -1;
        }
    }

    void setViewport(int logicalW, int logicalH) {
        if (logicalW > 0) mViewportW = static_cast<float>(logicalW);
        if (logicalH > 0) mViewportH = static_cast<float>(logicalH);
    }

    TouchProfileKind profile() const { return mProfile; }

    void setProfile(TouchProfileKind kind) {
        if (mProfile == kind) return;
        mProfile = kind;
        const ProfileParams p = paramsFor(kind);
        for (uint32_t i = 0; i < kMaxSlots; ++i) {
            Slot &s = mSlots[i];
            if (!s.emittedDown && !s.palmProbation) continue;
            float hyY = s.horizLocked ? 7.5f : p.hystPx;
            s.hyst.setMargins(p.hystPx, hyY);
            s.oneEuro.configure(p.minCutoff, p.beta, p.dCutoff);
        }
    }

    int64_t nextDeadlineMs(int64_t nowMs) const {
        int64_t best = -1;
        for (uint32_t i = 0; i < kMaxSlots; ++i) {
            const Slot &s = mSlots[i];
            if (!s.pendingRelease) continue;
            int64_t rem = (s.releaseDueMs > nowMs) ? (s.releaseDueMs - nowMs) : 0;
            if (best < 0 || rem < best) best = rem;
        }
        return best;
    }

    template <typename EmitFn>
    void flushDue(int64_t nowMs, EmitFn &&emit) {
        for (uint32_t i = 0; i < kMaxSlots; ++i) {
            Slot &s = mSlots[i];
            if (s.pendingRelease && nowMs >= s.releaseDueMs) {
                float ux = s.pendingUpX;
                float uy = s.pendingUpY;
                int64_t ums = s.pendingUpMs;
                s.reset();
                emit(TouchPhase::Up, ux, uy, ums, i);
            }
        }
    }

    template <typename EmitFn>
    void cancelAll(int64_t nowMs, EmitFn &&emit) {
        for (uint32_t i = 0; i < kMaxSlots; ++i) {
            mHwToLogical[i] = -1;
        }
        for (uint32_t i = 0; i < kMaxSlots; ++i) {
            Slot &s = mSlots[i];
            bool wasDown = s.emittedDown;
            float ox = s.outX;
            float oy = s.outY;
            s.reset();
            if (wasDown) {
                emit(TouchPhase::Cancel, ox, oy, nowMs, i);
            }
        }
    }

    template <typename EmitFn>
    void process(TouchPhase phase, float rawX, float rawY, int64_t eventTimeMs, uint32_t hwSlot, EmitFn &&emit) {
        if (hwSlot >= kMaxSlots) return;
        int64_t tMs = (eventTimeMs > 0) ? eventTimeMs : (mLastGlobalTimeMs + 1);
        if (tMs < mLastGlobalTimeMs) tMs = mLastGlobalTimeMs;
        mLastGlobalTimeMs = tMs;

        if (phase == TouchPhase::Down) {
            handleDown(rawX, rawY, tMs, hwSlot, emit);
            return;
        }

        int ls = mHwToLogical[hwSlot];
        if (ls < 0 || ls >= static_cast<int>(kMaxSlots)) return;
        uint32_t uls = static_cast<uint32_t>(ls);

        if (phase == TouchPhase::Move) {
            handleMove(uls, rawX, rawY, tMs, emit);
        } else if (phase == TouchPhase::Up) {
            mHwToLogical[hwSlot] = -1;
            handleUp(uls, rawX, rawY, tMs, emit);
        } else if (phase == TouchPhase::Cancel) {
            mHwToLogical[hwSlot] = -1;
            handleCancel(uls, tMs, emit);
        }
    }

private:
    static constexpr size_t kMaxHistory = 16;

    struct ProfileParams {
        float tapHoldRadius;
        float hystPx;
        double minCutoff;
        double beta;
        double dCutoff;
        int64_t peelMinDwellMs;
        int64_t peelWindowMs;
        int64_t dropoutBridgeMs;
        bool orthoSliderDamp;
        float palmEdgeTopBottom;
        float palmEdgeSide;
    };

    static ProfileParams paramsFor(TouchProfileKind kind) {
        switch (kind) {
            case TouchProfileKind::GameUi:
                return ProfileParams{5.5f, 1.0f, 2.4, 0.25, 4.0, 14, 26, 24, true, 10.0f, 12.0f};
            case TouchProfileKind::GamePlay:
                return ProfileParams{1.5f, 0.5f, 3.8, 0.45, 4.0, 14, 24, 24, false, 4.0f, 0.0f};
            default:
                return ProfileParams{7.5f, 2.0f, 1.6, 0.14, 4.0, 40, 28, 0, false, 10.0f, 12.0f};
        }
    }

    struct Sample {
        float rawX = 0.0f;
        float rawY = 0.0f;
        float filtX = 0.0f;
        float filtY = 0.0f;
        int64_t tMs = 0;
    };

    struct Slot {
        bool physDown = false;
        bool emittedDown = false;
        bool palmProbation = false;
        bool brokeTapHold = false;
        bool pendingRelease = false;
        bool horizLocked = false;
        bool horizUnlocked = false;

        float downRawX = 0.0f;
        float downRawY = 0.0f;
        float lastRawX = 0.0f;
        float lastRawY = 0.0f;
        float outX = 0.0f;
        float outY = 0.0f;
        float maxDispFromDown = 0.0f;
        float horizLockY = 0.0f;
        float pendingUpX = 0.0f;
        float pendingUpY = 0.0f;

        int64_t downTimeMs = 0;
        int64_t lastRawTimeMs = 0;
        int64_t pendingUpMs = 0;
        int64_t releaseDueMs = 0;
        int rawMoveCount = 0;
        int spikeFrames = 0;

        Hysteresis2D hyst{2.0f, 2.0f};
        OneEuroFilter2D oneEuro{1.6, 0.14, 4.0};
        Sample history[kMaxHistory]{};
        size_t histHead = 0;
        size_t histCount = 0;

        void reset() {
            physDown = false;
            emittedDown = false;
            palmProbation = false;
            brokeTapHold = false;
            pendingRelease = false;
            horizLocked = false;
            horizUnlocked = false;
            downRawX = downRawY = 0.0f;
            lastRawX = lastRawY = 0.0f;
            outX = outY = 0.0f;
            maxDispFromDown = 0.0f;
            horizLockY = 0.0f;
            pendingUpX = pendingUpY = 0.0f;
            downTimeMs = lastRawTimeMs = pendingUpMs = releaseDueMs = 0;
            rawMoveCount = 0;
            spikeFrames = 0;
            histHead = 0;
            histCount = 0;
            oneEuro.reset();
        }

        void pushSample(float rx, float ry, float fx, float fy, int64_t tMs) {
            history[histHead] = Sample{rx, ry, fx, fy, tMs};
            histHead = (histHead + 1) % kMaxHistory;
            if (histCount < kMaxHistory) ++histCount;
        }
    };

    bool isLogicalBoundByOtherHw(uint32_t ls, uint32_t selfHw) const {
        for (uint32_t h = 0; h < kMaxSlots; ++h) {
            if (h != selfHw && mHwToLogical[h] == static_cast<int>(ls)) return true;
        }
        return false;
    }

    int countActivePhysical() const {
        int c = 0;
        for (uint32_t i = 0; i < kMaxSlots; ++i) {
            if (mSlots[i].physDown) ++c;
        }
        return c;
    }

    void initSlotActive(Slot &s, float rawX, float rawY, int64_t tMs, const ProfileParams &p) {
        s.physDown = true;
        s.emittedDown = true;
        s.palmProbation = false;
        s.brokeTapHold = false;
        s.pendingRelease = false;
        s.horizLocked = false;
        s.horizUnlocked = false;
        s.downRawX = s.lastRawX = s.outX = rawX;
        s.downRawY = s.lastRawY = s.outY = rawY;
        s.maxDispFromDown = 0.0f;
        s.downTimeMs = s.lastRawTimeMs = tMs;
        s.rawMoveCount = 0;
        s.spikeFrames = 0;
        s.histHead = 0;
        s.histCount = 0;
        s.hyst.setMargins(p.hystPx, p.hystPx);
        s.hyst.reset(rawX, rawY);
        s.oneEuro.configure(p.minCutoff, p.beta, p.dCutoff);
        s.oneEuro.reset(rawX, rawY, tMs);
        s.pushSample(rawX, rawY, rawX, rawY, tMs);
    }

    template <typename EmitFn>
    void handleDown(float rawX, float rawY, int64_t tMs, uint32_t hwSlot, EmitFn &&emit) {
        const ProfileParams p = paramsFor(mProfile);
        mLastTransitionMs = tMs;

        // Clean up any stale binding on this hardware slot
        if (mHwToLogical[hwSlot] >= 0) {
            uint32_t prevLs = static_cast<uint32_t>(mHwToLogical[hwSlot]);
            mHwToLogical[hwSlot] = -1;
            Slot &prev = mSlots[prevLs];
            bool wasDown = prev.emittedDown;
            float ox = prev.outX, oy = prev.outY;
            prev.reset();
            if (wasDown) emit(TouchPhase::Cancel, ox, oy, tMs, prevLs);
        }

        // 1. Check Dropout-Bridge stitching against any slot in pendingRelease
        if (p.dropoutBridgeMs > 0) {
            int bestBridge = -1;
            float bestDist = 22.0f + 0.01f;
            for (uint32_t i = 0; i < kMaxSlots; ++i) {
                Slot &cand = mSlots[i];
                if (!cand.pendingRelease || tMs > cand.releaseDueMs) continue;
                if (i != hwSlot && (cand.physDown || isLogicalBoundByOtherHw(i, hwSlot))) continue;
                float d = std::hypot(rawX - cand.pendingUpX, rawY - cand.pendingUpY);
                if (d <= 22.0f && d < bestDist) {
                    bestDist = d;
                    bestBridge = static_cast<int>(i);
                }
            }
            if (bestBridge >= 0) {
                uint32_t uls = static_cast<uint32_t>(bestBridge);
                Slot &s = mSlots[uls];
                s.pendingRelease = false;
                s.physDown = true;
                mHwToLogical[hwSlot] = bestBridge;
                handleMove(uls, rawX, rawY, tMs, emit);
                return;
            }
        }

        // Flush any non-stitched pendingRelease on hwSlot before reusing
        if (mSlots[hwSlot].pendingRelease) {
            Slot &s = mSlots[hwSlot];
            float ux = s.pendingUpX, uy = s.pendingUpY;
            int64_t ums = s.pendingUpMs;
            s.reset();
            emit(TouchPhase::Up, ux, uy, ums, hwSlot);
        }

        // Allocate logical slot (prefer hwSlot if idle)
        int chosen = -1;
        if (!mSlots[hwSlot].emittedDown && !mSlots[hwSlot].palmProbation &&
            !mSlots[hwSlot].pendingRelease && !isLogicalBoundByOtherHw(hwSlot, hwSlot)) {
            chosen = static_cast<int>(hwSlot);
        } else {
            for (uint32_t i = 0; i < kMaxSlots; ++i) {
                if (!mSlots[i].emittedDown && !mSlots[i].palmProbation &&
                    !mSlots[i].pendingRelease && !isLogicalBoundByOtherHw(i, hwSlot)) {
                    chosen = static_cast<int>(i);
                    break;
                }
            }
        }
        if (chosen < 0) return;

        uint32_t uls = static_cast<uint32_t>(chosen);
        mHwToLogical[hwSlot] = chosen;
        Slot &s = mSlots[uls];

        // 2. Narrow-bezel palm/grip probation for secondary touches (slot > 0) while primary is active
        if (uls > 0 && mSlots[0].emittedDown) {
            const bool inTopBottomEdge = (rawY <= p.palmEdgeTopBottom) || (rawY >= mViewportH - p.palmEdgeTopBottom);
            const bool inSideEdge = (p.palmEdgeSide > 0.0f) &&
                                    ((rawX <= p.palmEdgeSide) || (rawX >= mViewportW - p.palmEdgeSide));
            if (inTopBottomEdge || inSideEdge) {
                s.reset();
                s.physDown = true;
                s.palmProbation = true;
                s.downRawX = s.lastRawX = s.outX = rawX;
                s.downRawY = s.lastRawY = s.outY = rawY;
                s.downTimeMs = s.lastRawTimeMs = tMs;
                return;
            }
        }

        initSlotActive(s, rawX, rawY, tMs, p);
        emit(TouchPhase::Down, rawX, rawY, tMs, uls);
    }

    template <typename EmitFn>
    void handleMove(uint32_t ls, float rawX, float rawY, int64_t tMs, EmitFn &&emit) {
        Slot &s = mSlots[ls];
        if (!s.physDown) return;
        const ProfileParams p = paramsFor(mProfile);

        if (s.palmProbation) {
            float d = std::hypot(rawX - s.downRawX, rawY - s.downRawY);
            bool promote = !mSlots[0].emittedDown;
            if (!promote) {
                if (mProfile == TouchProfileKind::GamePlay) {
                    promote = (d > 5.0f);
                } else {
                    const bool outTopBottom = (rawY > p.palmEdgeTopBottom + 6.0f) &&
                                              (rawY < mViewportH - p.palmEdgeTopBottom - 6.0f);
                    promote = (outTopBottom && d > 14.0f);
                }
            }
            if (!promote) {
                s.lastRawX = rawX;
                s.lastRawY = rawY;
                s.lastRawTimeMs = tMs;
                return;
            }
            initSlotActive(s, rawX, rawY, tMs, p);
            emit(TouchPhase::Down, rawX, rawY, tMs, ls);
            return;
        }

        if (!s.emittedDown) return;
        if (tMs <= s.lastRawTimeMs) {
            tMs = s.lastRawTimeMs + 1;
        }
        const int64_t dt = tMs - s.lastRawTimeMs;
        ++s.rawMoveCount;

        // 3. First-frame stale-axis hardware glitch re-anchor
        if (s.rawMoveCount == 1 && (tMs - s.downTimeMs) <= 14 &&
            std::hypot(rawX - s.downRawX, rawY - s.downRawY) > 85.0f) {
            float oldX = s.outX, oldY = s.outY;
            emit(TouchPhase::Cancel, oldX, oldY, tMs, ls);
            initSlotActive(s, rawX, rawY, tMs, p);
            emit(TouchPhase::Down, rawX, rawY, tMs, ls);
            return;
        }

        // 4. 2-finger cross-talk / slot-swap single-frame spike gate
        if (s.rawMoveCount > 1 &&
            (countActivePhysical() >= 2 || (tMs - mLastTransitionMs) <= 24) &&
            dt <= 22 &&
            std::hypot(rawX - s.lastRawX, rawY - s.lastRawY) > 120.0f) {
            if (s.spikeFrames == 0) {
                s.spikeFrames = 1;
                return;
            }
        }
        s.spikeFrames = 0;
        s.lastRawX = rawX;
        s.lastRawY = rawY;
        s.lastRawTimeMs = tMs;

        const float dxDown = rawX - s.downRawX;
        const float dyDown = rawY - s.downRawY;
        const float distFromDown = std::hypot(dxDown, dyDown);
        if (distFromDown > s.maxDispFromDown) s.maxDispFromDown = distFromDown;

        // 5. Tap-hold deadzone: freeze emitted point at Down anchor until finger clearly moves
        if (!s.brokeTapHold) {
            if (distFromDown <= p.tapHoldRadius) {
                s.pushSample(rawX, rawY, s.outX, s.outY, tMs);
                return;
            }
            s.brokeTapHold = true;
            float invD = (distFromDown > 1e-4f) ? (1.0f / distFromDown) : 0.0f;
            float lead = std::max(0.0f, distFromDown - p.tapHoldRadius * 0.7f);
            float seedX = s.downRawX + dxDown * invD * lead;
            float seedY = s.downRawY + dyDown * invD * lead;
            s.hyst.setMargins(p.hystPx, p.hystPx);
            s.hyst.reset(seedX, seedY);
            s.oneEuro.configure(p.minCutoff, p.beta, p.dCutoff);
            s.oneEuro.reset(seedX, seedY, tMs);
            s.outX = seedX;
            s.outY = seedY;
            s.pushSample(rawX, rawY, seedX, seedY, tMs);
            emit(TouchPhase::Move, seedX, seedY, tMs, ls);
            return;
        }

        // 6. Horizontal slider orthogonal Y-damping in GameUi
        if (p.orthoSliderDamp && !s.horizUnlocked) {
            float adx = std::fabs(dxDown);
            float ady = std::fabs(dyDown);
            if (!s.horizLocked) {
                if (adx >= 12.0f && adx > ady * 2.4f) {
                    s.horizLocked = true;
                    s.horizLockY = s.outY;
                    s.hyst.setMargins(p.hystPx, 7.5f);
                }
            } else if (std::fabs(rawY - s.horizLockY) > 16.0f) {
                s.horizLocked = false;
                s.horizUnlocked = true;
                s.hyst.setMargins(p.hystPx, p.hystPx);
            }
        }

        float hx = rawX, hy = rawY;
        s.hyst.filter(rawX, rawY, hx, hy);
        float fx = hx, fy = hy;
        s.oneEuro.filter(hx, hy, tMs, fx, fy);
        s.pushSample(rawX, rawY, fx, fy, tMs);

        if (std::hypot(fx - s.outX, fy - s.outY) >= 0.25f) {
            s.outX = fx;
            s.outY = fy;
            emit(TouchPhase::Move, fx, fy, tMs, ls);
        }
    }

    static bool isPeelJump(const Slot &s, float rawUpX, float rawUpY, int64_t upMs,
                           const ProfileParams &p, float &outAnchorX, float &outAnchorY) {
        float curDist = std::hypot(rawUpX - s.downRawX, rawUpY - s.downRawY);
        if (curDist <= 3.0f || curDist > 28.0f) return false;
        if (s.histCount == 0) return false;

        bool hadPostDownAnchor = false;
        bool preLiftStationary = true;
        int tailSpikes = 0;
        int64_t firstSpikeMs = upMs;
        float anchorX = s.downRawX;
        float anchorY = s.downRawY;

        size_t oldestIdx = (s.histHead + kMaxHistory - s.histCount) % kMaxHistory;
        for (size_t i = 0; i < s.histCount; ++i) {
            const Sample &samp = s.history[(oldestIdx + i) % kMaxHistory];
            int64_t beforeUp = upMs - samp.tMs;
            float d = std::hypot(samp.rawX - s.downRawX, samp.rawY - s.downRawY);
            if (d > 7.5f && samp.tMs < firstSpikeMs) {
                firstSpikeMs = samp.tMs;
            }
            if (beforeUp > p.peelWindowMs) {
                if (d > 7.5f) {
                    preLiftStationary = false;
                    break;
                }
                if (i > 0) hadPostDownAnchor = true;
                anchorX = samp.filtX;
                anchorY = samp.filtY;
            } else if (d > 7.5f) {
                ++tailSpikes;
            }
        }
        if (!preLiftStationary) return false;
        const int64_t dwellMs = firstSpikeMs - s.downTimeMs;
        if ((hadPostDownAnchor && dwellMs >= p.peelMinDwellMs && tailSpikes <= 2) ||
            (!hadPostDownAnchor && dwellMs >= p.peelMinDwellMs && tailSpikes <= 2 && curDist <= 16.0f) ||
            (s.rawMoveCount == 0 && (upMs - s.downTimeMs) <= 45 && curDist <= 14.0f)) {
            outAnchorX = anchorX;
            outAnchorY = anchorY;
            return true;
        }
        return false;
    }

    static void stabilizeGameUiDragUp(Slot &s, float rawUpX, float rawUpY, int64_t upMs,
                                      float &outX, float &outY) {
        float hx = rawUpX, hy = rawUpY;
        s.hyst.filter(rawUpX, rawUpY, hx, hy);
        outX = s.outX;
        outY = s.outY;
        if (s.histCount == 0) {
            outX = hx;
            outY = hy;
            return;
        }

        const int64_t kPeelMs = 26;
        bool hasAnchor = false, hasPrev = false;
        Sample sAnchor{}, sPrev{};
        size_t oldestIdx = (s.histHead + kMaxHistory - s.histCount) % kMaxHistory;
        for (size_t i = 0; i < s.histCount; ++i) {
            const Sample &samp = s.history[(oldestIdx + i) % kMaxHistory];
            if ((upMs - samp.tMs) >= kPeelMs) {
                hasAnchor = true;
                sAnchor = samp;
            }
        }
        if (hasAnchor) {
            for (size_t i = 0; i < s.histCount; ++i) {
                const Sample &samp = s.history[(oldestIdx + i) % kMaxHistory];
                if ((sAnchor.tMs - samp.tMs) >= 20) {
                    hasPrev = true;
                    sPrev = samp;
                }
            }
        }
        if (!hasAnchor || !hasPrev || (upMs - sAnchor.tMs) > 140) {
            return;
        }

        float dtSec = std::max(0.008f, static_cast<float>(sAnchor.tMs - sPrev.tMs) * 0.001f);
        float preDx = sAnchor.filtX - sPrev.filtX;
        float preDy = sAnchor.filtY - sPrev.filtY;
        float preVx = preDx / dtSec;
        float preVy = preDy / dtSec;
        float tailX = std::fabs(hx - sAnchor.rawX);
        float tailY = std::fabs(hy - sAnchor.rawY);

        // Hold-then-lift peel guard
        if (std::fabs(preVx) <= 75.0f && std::fabs(preVy) <= 75.0f &&
            std::fabs(preDx) <= 3.5f && std::fabs(preDy) <= 3.5f) {
            if ((tailX >= 3.5f && tailX <= 45.0f) || (tailY >= 3.5f && tailY <= 45.0f)) {
                outX = sAnchor.filtX;
                outY = sAnchor.filtY;
            }
            return;
        }

        // Active horizontal drag thumb-roll peak preservation
        if (std::fabs(preDx) >= 3.0f && std::fabs(preDx) >= std::fabs(preDy)) {
            int dir = (preDx > 0.0f) ? 1 : -1;
            float peakRawX = sAnchor.rawX;
            float peakFiltX = sAnchor.filtX;
            float peakFiltY = sAnchor.filtY;
            for (size_t i = 0; i < s.histCount; ++i) {
                const Sample &samp = s.history[(oldestIdx + i) % kMaxHistory];
                if (samp.tMs >= sAnchor.tMs && (samp.rawX - peakRawX) * dir > 0.0f) {
                    peakRawX = samp.rawX;
                    peakFiltX = samp.filtX;
                    peakFiltY = samp.filtY;
                }
            }
            float rev = (hx - peakRawX) * dir;
            if (rev <= -2.5f && std::fabs(rev) <= 45.0f) {
                outX = peakFiltX;
                outY = s.horizLocked ? s.outY : peakFiltY;
            } else if ((hx - peakRawX) * dir > 0.0f) {
                outX = hx;
                outY = s.horizLocked ? s.outY : hy;
            } else {
                outX = (dir > 0) ? std::max(peakFiltX, s.outX) : std::min(peakFiltX, s.outX);
                outY = s.horizLocked ? s.outY : peakFiltY;
            }
        }
    }

    template <typename EmitFn>
    void handleUp(uint32_t ls, float rawX, float rawY, int64_t tMs, EmitFn &&emit) {
        Slot &s = mSlots[ls];
        mLastTransitionMs = tMs;
        if (s.palmProbation) {
            s.reset();
            return;
        }
        if (!s.emittedDown) {
            s.reset();
            return;
        }
        if (tMs < s.lastRawTimeMs) tMs = s.lastRawTimeMs;
        const ProfileParams p = paramsFor(mProfile);

        float upX = s.outX;
        float upY = s.outY;
        float anchorX = s.downRawX, anchorY = s.downRawY;
        if (!s.brokeTapHold) {
            upX = s.downRawX;
            upY = s.downRawY;
            if (std::hypot(rawX - s.downRawX, rawY - s.downRawY) > 28.0f) {
                upX = rawX;
                upY = rawY;
            }
        } else if (isPeelJump(s, rawX, rawY, tMs, p, anchorX, anchorY)) {
            upX = anchorX;
            upY = anchorY;
        } else if (mProfile == TouchProfileKind::GameUi) {
            stabilizeGameUiDragUp(s, rawX, rawY, tMs, upX, upY);
        } else {
            float hx = rawX, hy = rawY;
            s.hyst.filter(rawX, rawY, hx, hy);
            if (std::hypot(hx - s.outX, hy - s.outY) <= 18.0f) {
                upX = hx;
                upY = hy;
            }
        }

        const bool eligibleForBridge =
            (p.dropoutBridgeMs > 0) &&
            ((s.brokeTapHold && s.maxDispFromDown > 8.0f) || ((tMs - s.downTimeMs) >= 110));
        s.physDown = false;

        if (!eligibleForBridge) {
            s.reset();
            emit(TouchPhase::Up, upX, upY, tMs, ls);
            return;
        }

        if (std::hypot(upX - s.outX, upY - s.outY) >= 0.5f) {
            s.outX = upX;
            s.outY = upY;
            emit(TouchPhase::Move, upX, upY, tMs, ls);
        }
        s.pendingRelease = true;
        s.pendingUpX = upX;
        s.pendingUpY = upY;
        s.pendingUpMs = tMs;
        s.releaseDueMs = tMs + p.dropoutBridgeMs;
    }

    template <typename EmitFn>
    void handleCancel(uint32_t ls, int64_t tMs, EmitFn &&emit) {
        Slot &s = mSlots[ls];
        mLastTransitionMs = tMs;
        if (s.palmProbation || !s.emittedDown) {
            s.reset();
            return;
        }
        float ox = s.outX;
        float oy = s.outY;
        s.reset();
        emit(TouchPhase::Cancel, ox, oy, tMs, ls);
    }

    TouchProfileKind mProfile = TouchProfileKind::Standard;
    float mViewportW = 960.0f;
    float mViewportH = 266.0f;
    int64_t mLastGlobalTimeMs = 0;
    int64_t mLastTransitionMs = 0;
    int mHwToLogical[kMaxSlots]{};
    Slot mSlots[kMaxSlots]{};
};

} // namespace openfalcon
