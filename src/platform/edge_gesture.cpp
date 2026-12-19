// SPDX-License-Identifier: MIT
#include "openfalcon/platform_backend.h"
#include "openfalcon/platform_config.h"
#include "openfalcon/renderer.h"

#include <cmath>
#include <string>

namespace openfalcon {

bool EdgeGestureRecognizer::onTouch(const RuntimePlatformProfile &profile,
                                    WlCairoWindow *window,
                                    TouchPhase phase,
                                    float lx,
                                    float ly,
                                    int64_t eventTimeMs,
                                    const std::string &currentAppId,
                                    const std::string &homeAppId,
                                    DomBridge *dom,
                                    const PlatformHostCallbacks &hostCbs,
                                    bool allowLeftSwipeBack,
                                    bool immersiveMode) {
    if ((!profile.quirks.enableStockEdgeGestures && profile.topPanelAppId.empty()) || !window) return false;
    const std::string &panelId = profile.topPanelAppId;
    const bool effectiveImmersive = immersiveMode || (dom && dom->isImmersiveMode());

    if (phase == TouchPhase::Down) {
        mKind = Kind::None;
        mConsumed = false;
        mDownX = mLastX = lx;
        mDownY = mLastY = ly;
        mVelY = 0.0f;
        mDownMs = mLastSampleMs = eventTimeMs;

        const float vw = static_cast<float>(window->logicalWidth());
        const float vh = static_cast<float>(window->logicalHeight());
        const float xCornerMargin = std::max(44.0f, vw * 0.05f);

        const bool onTopPanelOverlay =
            !panelId.empty() && currentAppId == panelId &&
            (!dom || dom->activePageName().empty() ||
             (dom->activePageName() != "tasks" && dom->activePageName() != "settings"));

        if (onTopPanelOverlay && ly >= vh - 30.0f &&
            lx >= xCornerMargin && lx <= vw - xCornerMargin) {
            mKind = Kind::BottomClosePanel;
        } else if (!panelId.empty() && currentAppId != panelId) {
            const float topBandH = effectiveImmersive ? 9.0f : 26.0f;
            const float topMinX = effectiveImmersive ? (vw * 0.38f) : xCornerMargin;
            const float topMaxX = effectiveImmersive ? (vw * 0.62f) : (vw - xCornerMargin);
            if (ly <= topBandH && lx >= topMinX && lx <= topMaxX) {
                mKind = Kind::TopOpenPanel;
            } else if (!effectiveImmersive && allowLeftSwipeBack && lx <= 22.0f && currentAppId != homeAppId &&
                       !onTopPanelOverlay &&
                       (!dom || !dom->canHorizontalScrollRightAt(lx, ly))) {
                mKind = Kind::LeftSwipeBack;
            }
        } else if (!effectiveImmersive && allowLeftSwipeBack && lx <= 22.0f && currentAppId != homeAppId &&
                   !onTopPanelOverlay &&
                   (!dom || !dom->canHorizontalScrollRightAt(lx, ly))) {
            mKind = Kind::LeftSwipeBack;
        }
        return false; // Never block TouchPhase::Down so edge buttons remain 1-tap clickable
    }

    if (eventTimeMs > mLastSampleMs) {
        const float dtSec = static_cast<float>(eventTimeMs - mLastSampleMs) * 0.001f;
        if (dtSec >= 0.002f && dtSec <= 0.25f) {
            const float instVy = std::clamp((ly - mLastY) / dtSec, -6000.0f, 6000.0f);
            mVelY = (std::fabs(mVelY) < 1.0f) ? instVy : (mVelY * 0.45f + instVy * 0.55f);
        }
        mLastSampleMs = eventTimeMs;
    }

    if (phase == TouchPhase::Cancel || phase == TouchPhase::Up) {
        bool wasConsumed = mConsumed;
        Kind prevKind = mKind;
        mKind = Kind::None;
        mConsumed = false;
        if (wasConsumed && (prevKind == Kind::TopOpenPanel || prevKind == Kind::BottomClosePanel)) {
            if (hostCbs.onPanelPullRelease) {
                hostCbs.onPanelPullRelease(prevKind == Kind::TopOpenPanel, ly, mVelY,
                                           phase == TouchPhase::Cancel, eventTimeMs);
            }
        }
        mVelY = 0.0f;
        return wasConsumed;
    }

    if (mConsumed) {
        mLastX = lx;
        mLastY = ly;
        if ((mKind == Kind::TopOpenPanel || mKind == Kind::BottomClosePanel) && hostCbs.onPanelPullMove) {
            hostCbs.onPanelPullMove(mKind == Kind::TopOpenPanel, ly, eventTimeMs);
        }
        return true;
    }
    if (mKind == Kind::None) return false;
    if (eventTimeMs - mDownMs > 1200 || (dom && dom->isDraggingSeekbar())) {
        mKind = Kind::None;
        return false;
    }

    const float dx = lx - mDownX;
    const float dy = ly - mDownY;
    const float adx = std::fabs(dx);
    const float ady = std::fabs(dy);

    if (mKind == Kind::LeftSwipeBack) {
        if (lx < mLastX - 3.5f || (ady > 18.0f && ady > adx)) {
            mKind = Kind::None;
            return false;
        }
        if (dx >= 40.0f && dx > ady * 1.7f && (!dom || !dom->isDraggingHorizontalScroller())) {
            mConsumed = true;
            if (dom) dom->onTouch(TouchPhase::Cancel, lx, ly, eventTimeMs);
            if (hostCbs.navigateBack) hostCbs.navigateBack();
            return true;
        }
    } else if (mKind == Kind::TopOpenPanel) {
        if (ly < mLastY - 3.5f || (adx > 18.0f && adx > ady)) {
            mKind = Kind::None;
            return false;
        }
        const float topPullThresh = effectiveImmersive ? 36.0f : 12.0f;
        const float topSlopeRatio = effectiveImmersive ? 1.6f : 1.25f;
        if (dy >= topPullThresh && dy > adx * topSlopeRatio && !panelId.empty()) {
            mConsumed = true;
            mLastX = lx;
            mLastY = ly;
            if (dom) dom->onTouch(TouchPhase::Cancel, lx, ly, eventTimeMs);
            if (hostCbs.onPanelPullMove) {
                hostCbs.onPanelPullMove(/*pullingToShow=*/true, ly, eventTimeMs);
            } else if (hostCbs.launchApp) {
                hostCbs.launchApp(panelId, "index");
            }
            return true;
        }
    } else if (mKind == Kind::BottomClosePanel) {
        if (ly > mLastY + 3.5f || (adx > 20.0f && adx > ady)) {
            mKind = Kind::None;
            return false;
        }
        if (-dy >= 14.0f && -dy > adx * 1.25f) {
            mConsumed = true;
            mLastX = lx;
            mLastY = ly;
            if (dom) dom->onTouch(TouchPhase::Cancel, lx, ly, eventTimeMs);
            if (hostCbs.onPanelPullMove) {
                hostCbs.onPanelPullMove(/*pullingToShow=*/false, ly, eventTimeMs);
            } else if (hostCbs.navigateBack) {
                hostCbs.navigateBack();
            }
            return true;
        }
    }

    mLastX = lx;
    mLastY = ly;
    return false;
}

} // namespace openfalcon
