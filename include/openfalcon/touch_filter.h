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

namespace openfalcon {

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

    void onDown(float rawX, float rawY, int64_t tMs) {
        mHysteresis.setMargins(2.0f, 2.0f);
        mHysteresis.reset(rawX, rawY);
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

} // namespace openfalcon
