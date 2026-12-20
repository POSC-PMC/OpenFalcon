// SPDX-License-Identifier: MIT
#include "dom_internal.h"
#include "openfalcon/dom_style_fastpath.h"
#include "openfalcon/platform_config.h"
#include "openfalcon/richtext.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <string>
#include <unordered_set>
#include <vector>

namespace openfalcon {

using dom_internal::bridgeMonotonicMs;
using dom_internal::drainPendingMicrotasks;
using dom_internal::computeNodeScreenRect;

namespace {

struct HitStackingLayer {
    DomNode *node;
    float px;
    float py;
    float parentOffX;
    float parentOffY;
    int order;
};

void collectHitStackingLayers(DomNode *container,
                              float px,
                              float py,
                              float childOffX,
                              float childOffY,
                              float vw,
                              float vh,
                              bool onlyFixed,
                              int &orderCounter,
                              std::vector<HitStackingLayer> &posLayers,
                              std::vector<HitStackingLayer> &negLayers) {
    for (DomNode *ch : container->children) {
        if (!ch || ch->style.displayNone || ch->style.pointerEventsNone ||
            ch->tag == "#comment" || ch->tag == "#text") {
            continue;
        }
        if (ch->style.opacity <= 0.002f && !ch->hasEventClick && !ch->hasEventTouch) {
            continue;
        }
        const bool chViewportFixed = isViewportFixedNode(ch);
        if (ch->style.zIndex != 0) {
            if (onlyFixed && !chViewportFixed && !ch->hasFixedDescendant) {
                continue;
            }
            HitStackingLayer item{ch, px, py, childOffX, childOffY, orderCounter++};
            if (ch->style.zIndex > 0) posLayers.push_back(item);
            else negLayers.push_back(item);
            continue; // Nested stacking context handles its own descendants
        }
        if (ch->minSubtreeZ == 0 && ch->maxSubtreeZ == 0) {
            continue;
        }
        float cnx = chViewportFixed ? ch->layout.x : (childOffX + ch->layout.x);
        float cny = chViewportFixed ? ch->layout.y : (childOffY + ch->layout.y);
        bool nextOnlyFixed = chViewportFixed ? false : onlyFixed;
        float chPx = px;
        float chPy = py;
        if (!nextOnlyFixed && styleHas2DTransform(ch->style)) {
            float pivX = 0.0f, pivY = 0.0f;
            resolveTransformOrigin(ch->style, ch->layout.w, ch->layout.h, vw, vh, pivX, pivY);
            float lx = 0.0f, ly = 0.0f;
            inverseParentToLocal2D(px, py, cnx, cny, pivX, pivY,
                                   ch->style.rotateDeg, ch->style.scaleX, ch->style.scaleY,
                                   lx, ly);
            chPx = cnx + lx;
            chPy = cny + ly;
        }
        const bool chZero = (ch->layout.w <= 0.1f || ch->layout.h <= 0.1f);
        const bool chClips = ch->isScrollable() ||
                             (ch->style.overflowHidden && (!chZero || ch->style.overflowExplicit));
        if (chClips) {
            bool insideCh = (chPx >= cnx && chPx <= cnx + ch->layout.w &&
                             chPy >= cny && chPy <= cny + ch->layout.h);
            if (!insideCh) {
                if (!ch->hasFixedDescendant) continue;
                nextOnlyFixed = true;
            }
        }
        float subOffX = cnx - (ch->isScrollable() ? ch->scrollX : 0.0f);
        float subOffY = cny - (ch->isScrollable() ? ch->scrollY : 0.0f);
        collectHitStackingLayers(ch, chPx, chPy, subOffX, subOffY, vw, vh, nextOnlyFixed,
                                 orderCounter, posLayers, negLayers);
    }
}

bool isSeekbarDisabled(const DomNode *sb) {
    if (!sb) return true;
    auto it = sb->attrs.find("disabled");
    return it != sb->attrs.end() && (it->second == "true" || it->second == "1");
}

bool isScrollableEnabled(const DomNode *cur) {
    if (!cur || !cur->isScrollable()) return false;
    if (auto it = cur->attrs.find("scrollable"); it != cur->attrs.end() &&
        (it->second == "false" || it->second == "0")) {
        return false;
    }
    if (auto it = cur->attrs.find("scrollDirection"); it != cur->attrs.end() && it->second == "none") {
        return false;
    }
    if (auto it = cur->attrs.find("scroll-direction"); it != cur->attrs.end() && it->second == "none") {
        return false;
    }
    return true;
}

bool isScrollerAxisMatch(const DomNode *cur, bool horiz) {
    if (!isScrollableEnabled(cur)) return false;
    if (!cur->isSliderCarousel()) {
        auto itDir = cur->attrs.find("scrollDirection");
        if (itDir == cur->attrs.end()) itDir = cur->attrs.find("scroll-direction");
        if (itDir != cur->attrs.end() && itDir->second == "both") {
            return true;
        }
    }
    return horiz == cur->isHorizontalScroller();
}

bool isScrollableDirectionEnabled(const DomNode *cur, bool horiz) {
    if (!isScrollerAxisMatch(cur, horiz)) return false;
    return horiz ? (cur->layout.contentW > cur->layout.w + 1.0f)
                 : (cur->layout.contentH > cur->layout.h + 1.0f);
}

bool canScrollInDelta(const DomNode *cur, bool horiz, float totalDelta) {
    if (!isScrollableDirectionEnabled(cur, horiz)) return false;
    float curPos = horiz ? cur->scrollX : cur->scrollY;
    float maxPos = horiz
        ? std::max(0.0f, cur->layout.contentW - cur->layout.w)
        : std::max(0.0f, cur->layout.contentH - cur->layout.h);
    if (totalDelta < 0.0f) {
        return curPos < maxPos - 1.0f;
    }
    if (totalDelta > 0.0f) {
        return curPos > 1.0f;
    }
    return false;
}

bool isNodeActionableTarget(const DomNode *node) {
    if (!node) return false;
    if (node->tag == "seekbar") return !isSeekbarDisabled(node);
    if (node->tag == "input" || node->tag == "textarea" || node->tag == "modal") return true;
    if (node->hasEventClick || node->hasEventItemClick || node->hasEventLongPress || node->hasEventTouch) return true;
    return false;
}

bool isBlockingOverlayContainer(const DomNode *node) {
    if (!node) return false;
    if (node->tag == "modal") return true;
    if (node->style.position == PositionType::Fixed &&
        (node->style.backgroundColor.a >= 0.15f || !node->style.backgroundImage.empty()) &&
        node->layout.w >= 40.0f && node->layout.h >= 24.0f) {
        return true;
    }
    return false;
}

bool isNodeTouchInteractive(const DomNode *node) {
    if (!node) return false;
    if (isNodeActionableTarget(node)) return true;
    if (isScrollableEnabled(node)) {
        return (node->layout.contentW > node->layout.w + 1.0f) ||
               (node->layout.contentH > node->layout.h + 1.0f);
    }
    return false;
}

DomNode *hitTestImpl(DomNode *node, float px, float py, float offsetX, float offsetY,
                     float vw, float vh, bool isStackingRoot, bool onlyFixed, bool requireInteractive) {
    if (!node || node->style.displayNone || node->style.pointerEventsNone ||
        node->tag == "#comment" || node->tag == "#text") {
        return nullptr;
    }
    if (node->style.opacity <= 0.002f && !node->hasEventClick && !node->hasEventLongPress &&
        !node->hasEventTouch && node->tag != "seekbar") {
        return nullptr;
    }
    const bool selfIsFixed = isViewportFixedNode(node);
    if (onlyFixed && !selfIsFixed && !node->hasFixedDescendant) {
        return nullptr;
    }
    if (selfIsFixed) {
        onlyFixed = false;
    }

    float nx = selfIsFixed ? node->layout.x : (offsetX + node->layout.x);
    float ny = selfIsFixed ? node->layout.y : (offsetY + node->layout.y);

    if (!onlyFixed && !node->hasFixedDescendant && node->layoutValid) {
        if (px < nx + node->visualMinX || px > nx + node->visualMaxX ||
            py < ny + node->visualMinY || py > ny + node->visualMaxY) {
            return nullptr;
        }
    }

    float testPx = px;
    float testPy = py;
    if (!onlyFixed && styleHas2DTransform(node->style)) {
        float pivX = 0.0f, pivY = 0.0f;
        resolveTransformOrigin(node->style, node->layout.w, node->layout.h, vw, vh, pivX, pivY);
        float lx = 0.0f, ly = 0.0f;
        inverseParentToLocal2D(px, py, nx, ny, pivX, pivY,
                               node->style.rotateDeg, node->style.scaleX, node->style.scaleY,
                               lx, ly);
        testPx = nx + lx;
        testPy = ny + ly;
    }

    float nw = node->layout.w;
    float nh = node->layout.h;
    bool insideSelf = !onlyFixed && (testPx >= nx && testPx <= nx + nw && testPy >= ny && testPy <= ny + nh);
    const bool selfZero = (nw <= 0.1f || nh <= 0.1f);
    const bool selfClips = node->isScrollable() ||
                           (node->style.overflowHidden && (!selfZero || node->style.overflowExplicit));
    if (selfClips && !insideSelf) {
        if (!node->hasFixedDescendant) {
            return nullptr;
        }
        onlyFixed = true;
    }

    if (node->tag == "richtext") {
        if (!insideSelf || node->style.visibilityHidden) return nullptr;
        return (!requireInteractive || isNodeTouchInteractive(node) || isBlockingOverlayContainer(node))
            ? node
            : nullptr;
    }

    float childOffX = nx - (node->isScrollable() ? node->scrollX : 0.0f);
    float childOffY = ny - (node->isScrollable() ? node->scrollY : 0.0f);

    if (isStackingRoot && (node->minSubtreeZ < 0 || node->maxSubtreeZ > 0)) {
        std::vector<HitStackingLayer> posLayers;
        std::vector<HitStackingLayer> negLayers;
        int orderCounter = 0;
        collectHitStackingLayers(node, testPx, testPy, childOffX, childOffY, vw, vh, onlyFixed,
                                 orderCounter, posLayers, negLayers);

        auto cmpLayer = [](const HitStackingLayer &a, const HitStackingLayer &b) {
            if (a.node->style.zIndex != b.node->style.zIndex) {
                return a.node->style.zIndex < b.node->style.zIndex;
            }
            return a.order < b.order;
        };

        if (!posLayers.empty()) {
            std::sort(posLayers.begin(), posLayers.end(), cmpLayer);
            for (auto it = posLayers.rbegin(); it != posLayers.rend(); ++it) {
                DomNode *hit = hitTestImpl(it->node, it->px, it->py, it->parentOffX, it->parentOffY,
                                           vw, vh, /*isStackingRoot=*/true, onlyFixed, requireInteractive);
                if (hit) return hit;
            }
        }

        for (auto it = node->children.rbegin(); it != node->children.rend(); ++it) {
            DomNode *ch = *it;
            if (!ch || ch->style.zIndex != 0) continue;
            DomNode *hit = hitTestImpl(ch, testPx, testPy, childOffX, childOffY,
                                       vw, vh, /*isStackingRoot=*/false, onlyFixed, requireInteractive);
            if (hit) return hit;
        }

        if (!negLayers.empty()) {
            std::sort(negLayers.begin(), negLayers.end(), cmpLayer);
            for (auto it = negLayers.rbegin(); it != negLayers.rend(); ++it) {
                DomNode *hit = hitTestImpl(it->node, it->px, it->py, it->parentOffX, it->parentOffY,
                                           vw, vh, /*isStackingRoot=*/true, onlyFixed, requireInteractive);
                if (hit) return hit;
            }
        }
        if (!insideSelf || node->style.visibilityHidden) return nullptr;
        return (!requireInteractive || isNodeTouchInteractive(node) || isBlockingOverlayContainer(node))
            ? node
            : nullptr;
    }

    for (auto it = node->children.rbegin(); it != node->children.rend(); ++it) {
        DomNode *ch = *it;
        if (!ch || (!isStackingRoot && ch->style.zIndex != 0)) continue;
        DomNode *hit = hitTestImpl(ch, testPx, testPy, childOffX, childOffY,
                                   vw, vh, /*isStackingRoot=*/false, onlyFixed, requireInteractive);
        if (hit) return hit;
    }
    if (!insideSelf || node->style.visibilityHidden) return nullptr;
    return (!requireInteractive || isNodeTouchInteractive(node) || isBlockingOverlayContainer(node))
        ? node
        : nullptr;
}

bool hasActionableAncestorInScope(const DomNode *node, const DomNode *scopeRoot) {
    for (const DomNode *cur = node; cur; cur = cur->parent) {
        if (isNodeActionableTarget(cur)) return true;
        if (cur == scopeRoot) break;
    }
    return false;
}

bool isDescendantOfNode(const DomNode *node, const DomNode *ancestor) {
    for (const DomNode *cur = node; cur; cur = cur->parent) {
        if (cur == ancestor) return true;
    }
    return false;
}

struct FatFingerCandidate {
    DomNode *node = nullptr;
    float score = 1e9f;
    int paintOrder = 0;
};

void collectFatFingerCandidates(DomNode *node, float px, float py, float radius,
                                float offsetX, float offsetY,
                                float clipX0, float clipY0, float clipX1, float clipY1,
                                float vw, float vh,
                                float maxAreaFilter, int &ioOrder,
                                FatFingerCandidate &best) {
    if (!node || node->style.displayNone || node->style.pointerEventsNone ||
        node->tag == "#comment" || node->tag == "#text") {
        return;
    }
    if (node->style.opacity <= 0.002f && !node->hasEventClick && !node->hasEventLongPress &&
        !node->hasEventTouch && node->tag != "seekbar") {
        return;
    }

    const bool selfIsFixed = isViewportFixedNode(node);
    float nx = selfIsFixed ? node->layout.x : (offsetX + node->layout.x);
    float ny = selfIsFixed ? node->layout.y : (offsetY + node->layout.y);
    float nw = node->layout.w;
    float nh = node->layout.h;

    float testPx = px;
    float testPy = py;
    bool didTransform = false;
    if (styleHas2DTransform(node->style)) {
        float pivX = 0.0f, pivY = 0.0f;
        resolveTransformOrigin(node->style, nw, nh, vw, vh, pivX, pivY);
        float lx = 0.0f, ly = 0.0f;
        inverseParentToLocal2D(px, py, nx, ny, pivX, pivY,
                               node->style.rotateDeg, node->style.scaleX, node->style.scaleY,
                               lx, ly);
        testPx = nx + lx;
        testPy = ny + ly;
        didTransform = true;
    }

    float curClipX0 = (selfIsFixed || didTransform) ? -1e5f : clipX0;
    float curClipY0 = (selfIsFixed || didTransform) ? -1e5f : clipY0;
    float curClipX1 = (selfIsFixed || didTransform) ? 1e5f : clipX1;
    float curClipY1 = (selfIsFixed || didTransform) ? 1e5f : clipY1;

    float vx0 = std::max(nx, curClipX0);
    float vy0 = std::max(ny, curClipY0);
    float vx1 = std::min(nx + nw, curClipX1);
    float vy1 = std::min(ny + nh, curClipY1);

    int myOrder = ++ioOrder;
    if (vx1 > vx0 + 0.5f && vy1 > vy0 + 0.5f && isNodeActionableTarget(node) && node->tag != "modal") {
        float area = (vx1 - vx0) * (vy1 - vy0);
        if (maxAreaFilter <= 0.0f || area <= maxAreaFilter) {
            float clx = std::clamp(testPx, vx0, vx1);
            float cly = std::clamp(testPy, vy0, vy1);
            float dx = testPx - clx;
            float dy = testPy - cly;
            float distSq = dx * dx + dy * dy;
            if (distSq <= radius * radius) {
                // Chromium TouchAdjustment-inspired metric: prioritize proximity, break ties toward compact controls
                float score = distSq + 0.032f * std::min(area, 3600.0f);
                if (score < best.score - 0.05f ||
                    (std::fabs(score - best.score) <= 0.05f && myOrder > best.paintOrder)) {
                    best.node = node;
                    best.score = score;
                    best.paintOrder = myOrder;
                }
            }
        }
    }

    float childClipX0 = curClipX0, childClipY0 = curClipY0;
    float childClipX1 = curClipX1, childClipY1 = curClipY1;
    const bool zeroBox = (nw <= 0.1f || nh <= 0.1f);
    if (node->isScrollable() || (node->style.overflowHidden && (!zeroBox || node->style.overflowExplicit))) {
        childClipX0 = std::max(childClipX0, nx);
        childClipY0 = std::max(childClipY0, ny);
        childClipX1 = std::min(childClipX1, nx + nw);
        childClipY1 = std::min(childClipY1, ny + nh);
        if (!node->hasFixedDescendant &&
            (testPx < childClipX0 - radius || testPx > childClipX1 + radius ||
             testPy < childClipY0 - radius || testPy > childClipY1 + radius)) {
            return;
        }
    }

    if (node->tag == "richtext") {
        return;
    }

    float childOffX = nx - (node->isScrollable() ? node->scrollX : 0.0f);
    float childOffY = ny - (node->isScrollable() ? node->scrollY : 0.0f);
    for (DomNode *ch : node->children) {
        collectFatFingerCandidates(ch, testPx, testPy, radius, childOffX, childOffY,
                                   childClipX0, childClipY0, childClipX1, childClipY1,
                                   vw, vh, maxAreaFilter, ioOrder, best);
    }
}

void mapScreenPointToNodeLocal(DomNode *node, float screenX, float screenY, float vw, float vh,
                               float &outLx, float &outLy) {
    if (!node) {
        outLx = screenX;
        outLy = screenY;
        return;
    }
    std::vector<DomNode *> chain;
    chain.reserve(16);
    for (DomNode *cur = node; cur; cur = cur->parent) {
        chain.push_back(cur);
        if (isViewportFixedNode(cur)) break;
    }
    float px = screenX, py = screenY;
    float offX = 0.0f, offY = 0.0f;
    for (size_t i = chain.size(); i-- > 0;) {
        DomNode *n = chain[i];
        float nx = isViewportFixedNode(n) ? n->layout.x : (offX + n->layout.x);
        float ny = isViewportFixedNode(n) ? n->layout.y : (offY + n->layout.y);
        float lx = px - nx;
        float ly = py - ny;
        if (styleHas2DTransform(n->style)) {
            float pivX = 0.0f, pivY = 0.0f;
            resolveTransformOrigin(n->style, n->layout.w, n->layout.h, vw, vh, pivX, pivY);
            inverseParentToLocal2D(px, py, nx, ny, pivX, pivY,
                                   n->style.rotateDeg, n->style.scaleX, n->style.scaleY,
                                   lx, ly);
        }
        if (i == 0) {
            outLx = lx;
            outLy = ly;
            return;
        }
        px = lx + (n->isScrollable() ? n->scrollX : 0.0f);
        py = ly + (n->isScrollable() ? n->scrollY : 0.0f);
        offX = 0.0f;
        offY = 0.0f;
    }
}

float computeNodeNetRotationDeg(const DomNode *node) {
    float deg = 0.0f;
    for (const DomNode *cur = node; cur; cur = cur->parent) {
        deg += cur->style.rotateDeg;
        if (isViewportFixedNode(cur)) break;
    }
    return deg;
}

void rotateVectorToNodeLocal(const DomNode *node, float vx, float vy, float &outLx, float &outLy) {
    float deg = computeNodeNetRotationDeg(node);
    if (std::fabs(deg) <= 0.1f) {
        outLx = vx;
        outLy = vy;
        return;
    }
    float rad = deg * kOfDegToRad;
    float c = std::cos(rad);
    float s = std::sin(rad);
    outLx = vx * c + vy * s;
    outLy = -vx * s + vy * c;
}

} // namespace

namespace dom_internal {

bool computeNodeScreenRect(DomNode *node, float vw, float vh,
                           float &outX, float &outY, float &outW, float &outH) {
    if (!node) return false;
    float xs[4] = {0.0f, node->layout.w, node->layout.w, 0.0f};
    float ys[4] = {0.0f, 0.0f, node->layout.h, node->layout.h};
    for (DomNode *cur = node; cur; cur = cur->parent) {
        float nx = cur->layout.x;
        float ny = cur->layout.y;
        const bool selfViewportFixed = isViewportFixedNode(cur);
        if (!selfViewportFixed && cur->parent && cur->parent->isScrollable()) {
            nx -= cur->parent->scrollX;
            ny -= cur->parent->scrollY;
        }
        if (styleHas2DTransform(cur->style)) {
            float pivX = 0.0f, pivY = 0.0f;
            resolveTransformOrigin(cur->style, cur->layout.w, cur->layout.h, vw, vh, pivX, pivY);
            for (int k = 0; k < 4; ++k) {
                transformLocalToParent2D(xs[k], ys[k], nx, ny, pivX, pivY,
                                         cur->style.rotateDeg, cur->style.scaleX, cur->style.scaleY,
                                         xs[k], ys[k]);
            }
        } else {
            for (int k = 0; k < 4; ++k) {
                xs[k] += nx;
                ys[k] += ny;
            }
        }
        if (selfViewportFixed) break;
    }
    float minX = xs[0], maxX = xs[0], minY = ys[0], maxY = ys[0];
    for (int k = 1; k < 4; ++k) {
        minX = std::min(minX, xs[k]);
        maxX = std::max(maxX, xs[k]);
        minY = std::min(minY, ys[k]);
        maxY = std::max(maxY, ys[k]);
    }
    outX = minX;
    outY = minY;
    outW = maxX - minX;
    outH = maxY - minY;
    return true;
}

} // namespace dom_internal

DomNode *DomBridge::hitTest(DomNode *node, float px, float py, float offsetX, float offsetY) {
    const auto &prof = activeDeviceProfile();
    float vw = mWindow ? static_cast<float>(mWindow->logicalWidth()) : static_cast<float>(prof.screenWidth);
    float vh = mWindow ? static_cast<float>(mWindow->logicalHeight()) : static_cast<float>(prof.screenHeight);
    return hitTestImpl(node, px, py, offsetX, offsetY, vw, vh,
                       /*isStackingRoot=*/true, /*onlyFixed=*/false, /*requireInteractive=*/false);
}

DomNode *DomBridge::hitTestInteractive(DomNode *node, float px, float py, float offsetX, float offsetY) {
    const auto &prof = activeDeviceProfile();
    float vw = mWindow ? static_cast<float>(mWindow->logicalWidth()) : static_cast<float>(prof.screenWidth);
    float vh = mWindow ? static_cast<float>(mWindow->logicalHeight()) : static_cast<float>(prof.screenHeight);
    return hitTestImpl(node, px, py, offsetX, offsetY, vw, vh,
                       /*isStackingRoot=*/true, /*onlyFixed=*/false, /*requireInteractive=*/true);
}

DomNode *DomBridge::hitTestTouchAdjusted(float px, float py, DomNode *&outRawHit) {
    outRawHit = nullptr;
    if (!mActiveRoot) return nullptr;

    DomNode *exactInteractive = hitTestInteractive(mActiveRoot, px, py, 0.0f, 0.0f);
    outRawHit = exactInteractive ? exactInteractive : hitTest(mActiveRoot, px, py, 0.0f, 0.0f);

    const auto &prof = activeDeviceProfile();
    const float vpW = mWindow ? static_cast<float>(mWindow->logicalWidth()) : static_cast<float>(prof.screenWidth);
    const float vpH = mWindow ? static_cast<float>(mWindow->logicalHeight()) : static_cast<float>(prof.screenHeight);

    // Determine whether touch landed on an opaque fixed overlay so fat-finger search stays inside that layer
    DomNode *blockingOverlay = nullptr;
    for (DomNode *cur = exactInteractive; cur; cur = cur->parent) {
        if (isBlockingOverlayContainer(cur)) {
            blockingOverlay = cur;
            break;
        }
    }

    if (exactInteractive && hasActionableAncestorInScope(exactInteractive, blockingOverlay)) {
        // Rescue compact child controls (checkboxes, +/- icons, small action pills) inside large clickable cards
        for (DomNode *cur = exactInteractive; cur; cur = cur->parent) {
            if (isNodeActionableTarget(cur)) {
                float parentArea = cur->layout.w * cur->layout.h;
                if (parentArea >= 9000.0f && !cur->children.empty()) {
                    float childPtX = 0.0f, childPtY = 0.0f;
                    mapScreenPointToNodeLocal(cur, px, py, vpW, vpH, childPtX, childPtY);
                    FatFingerCandidate childBest{};
                    int order = 0;
                    float childOffX = -(cur->isScrollable() ? cur->scrollX : 0.0f);
                    float childOffY = -(cur->isScrollable() ? cur->scrollY : 0.0f);
                    float maxChildArea = std::min(4200.0f, parentArea * 0.30f);
                    for (DomNode *ch : cur->children) {
                        collectFatFingerCandidates(ch, childPtX, childPtY, /*radius=*/7.0f,
                                                   childOffX, childOffY,
                                                   0.0f, 0.0f, cur->layout.w, cur->layout.h,
                                                   vpW, vpH, maxChildArea, order, childBest);
                    }
                    if (childBest.node) {
                        return childBest.node;
                    }
                }
                break;
            }
        }
        return exactInteractive;
    }

    // Exact point missed actionable controls: search finger-pad contact halo (~1.0mm = 13px)
    DomNode *scopeRoot = blockingOverlay ? blockingOverlay : mActiveRoot;
    float scopePtX = px, scopePtY = py;
    float scopeOffX = 0.0f, scopeOffY = 0.0f;
    if (scopeRoot != mActiveRoot) {
        if (scopeRoot->parent) {
            mapScreenPointToNodeLocal(scopeRoot->parent, px, py, vpW, vpH, scopePtX, scopePtY);
            if (!isViewportFixedNode(scopeRoot)) {
                scopeOffX = -(scopeRoot->parent->isScrollable() ? scopeRoot->parent->scrollX : 0.0f);
                scopeOffY = -(scopeRoot->parent->isScrollable() ? scopeRoot->parent->scrollY : 0.0f);
            }
        }
    }

    FatFingerCandidate best{};
    int order = 0;
    const float kHaloRadius = 13.0f;
    collectFatFingerCandidates(scopeRoot, scopePtX, scopePtY, kHaloRadius, scopeOffX, scopeOffY,
                               0.0f, 0.0f, vpW, vpH, vpW, vpH, /*maxAreaFilter=*/0.0f, order, best);
    if (best.node) {
        if (!blockingOverlay) {
            // Verify candidate's closest point is not covered by a higher opaque fixed overlay
            float rx = 0.0f, ry = 0.0f, rw = 0.0f, rh = 0.0f;
            computeNodeScreenRect(best.node, vpW, vpH, rx, ry, rw, rh);
            float checkX = std::clamp(px, rx, rx + std::max(0.0f, rw));
            float checkY = std::clamp(py, ry, ry + std::max(0.0f, rh));
            DomNode *topAtCand = hitTestInteractive(mActiveRoot, checkX, checkY, 0.0f, 0.0f);
            for (DomNode *cur = topAtCand; cur; cur = cur->parent) {
                if (isBlockingOverlayContainer(cur) && !isDescendantOfNode(best.node, cur)) {
                    return exactInteractive ? exactInteractive : outRawHit;
                }
            }
        }
        return best.node;
    }

    return exactInteractive ? exactInteractive : outRawHit;
}

bool DomBridge::canHorizontalScrollRightAt(float lx, float ly) {
    if (!mActiveRoot) return false;
    ensureLayout();
    DomNode *hit = hitTestInteractive(mActiveRoot, lx, ly, 0.0f, 0.0f);
    if (!hit) hit = hitTest(mActiveRoot, lx, ly, 0.0f, 0.0f);
    for (DomNode *cur = hit; cur; cur = cur->parent) {
        if (canScrollInDelta(cur, /*horiz=*/true, /*totalDelta=*/10.0f)) {
            return true;
        }
    }
    return false;
}

DomNode *DomBridge::findScrollableAncestor(DomNode *node) {
    for (DomNode *cur = node; cur; cur = cur->parent) {
        if (isScrollableEnabled(cur) &&
            (cur->layout.contentH > cur->layout.h + 1.0f || cur->layout.contentW > cur->layout.w + 1.0f)) {
            return cur;
        }
    }
    return nullptr;
}

namespace {

bool evaluateNodeAppearVisibility(DomNode *target, DomNode *activeRoot, float vpW, float vpH) {
    if (!target || !activeRoot) return false;
    std::vector<DomNode *> chain;
    chain.reserve(16);
    for (DomNode *cur = target; cur; cur = cur->parent) {
        if (cur->style.displayNone || cur->tag == "#comment" || cur->tag == "#text") {
            return false;
        }
        chain.push_back(cur);
        if (cur == activeRoot) break;
    }
    if (chain.empty() || chain.back() != activeRoot) {
        return false;
    }

    if (hasTransformedAncestor(target) || styleHas2DTransform(target->style)) {
        float rx = 0.0f, ry = 0.0f, rw = 0.0f, rh = 0.0f;
        computeNodeScreenRect(target, vpW, vpH, rx, ry, rw, rh);
        const float kMargin = 48.0f;
        return (rw > 0.1f && rh > 0.1f &&
                rx + rw >= -kMargin && rx <= vpW + kMargin &&
                ry + rh >= -kMargin && ry <= vpH + kMargin);
    }

    float offsetX = 0.0f, offsetY = 0.0f;
    float clipX0 = 0.0f, clipY0 = 0.0f, clipX1 = vpW, clipY1 = vpH;
    float nx = 0.0f, ny = 0.0f;

    for (size_t i = chain.size(); i-- > 0;) {
        DomNode *n = chain[i];
        const bool nFixed = isViewportFixedNode(n);
        nx = nFixed ? n->layout.x : (offsetX + n->layout.x);
        ny = nFixed ? n->layout.y : (offsetY + n->layout.y);
        if (i > 0) {
            if (nFixed) {
                clipX0 = 0.0f;
                clipY0 = 0.0f;
                clipX1 = vpW;
                clipY1 = vpH;
            }
            const bool nZero = (n->layout.w <= 0.1f || n->layout.h <= 0.1f);
            if (n->isScrollable() || (n->style.overflowHidden && (!nZero || n->style.overflowExplicit))) {
                clipX0 = std::max(clipX0, nx);
                clipY0 = std::max(clipY0, ny);
                clipX1 = std::min(clipX1, nx + n->layout.w);
                clipY1 = std::min(clipY1, ny + n->layout.h);
            }
            offsetX = nx - (n->isScrollable() ? n->scrollX : 0.0f);
            offsetY = ny - (n->isScrollable() ? n->scrollY : 0.0f);
        }
    }

    const float nw = target->layout.w;
    const float nh = target->layout.h;
    const float kMargin = 48.0f;
    return (nw > 0.1f && nh > 0.1f &&
            nx + nw >= clipX0 - kMargin && nx <= clipX1 + kMargin &&
            ny + nh >= clipY0 - kMargin && ny <= clipY1 + kMargin);
}

bool hasTouchListenerInChain(DomNode *node) {
    for (DomNode *cur = node; cur; cur = cur->parent) {
        if (cur->hasEventTouch) return true;
    }
    return false;
}

} // namespace

void DomBridge::emitDomEvent(int nodeId, const char *type, float x, float y, bool bubble, JSValue extraObj) {
    if (!mCtx || nodeId <= 0) {
        if (mCtx && !JS_IsUndefined(extraObj)) JS_FreeValue(mCtx, extraObj);
        return;
    }
    JSValue global = JS_GetGlobalObject(mCtx);
    JSValue fn = JS_GetPropertyStr(mCtx, global, "__of_dispatch_dom_event");
    if (JS_IsFunction(mCtx, fn)) {
        JSValue extra = JS_IsUndefined(extraObj) ? JS_NewObject(mCtx) : extraObj;
        extraObj = JS_UNDEFINED;
        if (strcmp(type, "scroll") == 0) {
            if (DomNode *sc = getNode(nodeId)) {
                float scScale = pxScale();
                if (scScale <= 0.0f) scScale = 1.0f;
                JSValue co = JS_NewObject(mCtx);
                JS_SetPropertyStr(mCtx, co, "x", JS_NewFloat64(mCtx, -sc->scrollX / scScale));
                JS_SetPropertyStr(mCtx, co, "y", JS_NewFloat64(mCtx, -sc->scrollY / scScale));
                JS_SetPropertyStr(mCtx, extra, "contentOffset", co);
                JSValue cs = JS_NewObject(mCtx);
                JS_SetPropertyStr(mCtx, cs, "width", JS_NewFloat64(mCtx, sc->layout.contentW / scScale));
                JS_SetPropertyStr(mCtx, cs, "height", JS_NewFloat64(mCtx, sc->layout.contentH / scScale));
                JS_SetPropertyStr(mCtx, extra, "contentSize", cs);
                JSValue det = JS_NewObject(mCtx);
                JS_SetPropertyStr(mCtx, det, "scrollLeft", JS_NewFloat64(mCtx, sc->scrollX / scScale));
                JS_SetPropertyStr(mCtx, det, "scrollTop", JS_NewFloat64(mCtx, sc->scrollY / scScale));
                JS_SetPropertyStr(mCtx, det, "scrollWidth", JS_NewFloat64(mCtx, sc->layout.contentW / scScale));
                JS_SetPropertyStr(mCtx, det, "scrollHeight", JS_NewFloat64(mCtx, sc->layout.contentH / scScale));
                JS_SetPropertyStr(mCtx, extra, "detail", det);
            }
        }
        float evScale = pxScale();
        if (evScale <= 0.0f) evScale = 1.0f;
        float cssX = x / evScale;
        float cssY = y / evScale;
        JSValue args[6] = {
            JS_NewInt32(mCtx, nodeId),
            JS_NewString(mCtx, type),
            JS_NewFloat64(mCtx, cssX),
            JS_NewFloat64(mCtx, cssY),
            JS_NewBool(mCtx, bubble),
            extra
        };
        JSValue ret = JS_Call(mCtx, fn, global, 6, args);
        JS_FreeValue(mCtx, ret);
        for (int i = 0; i < 6; ++i) JS_FreeValue(mCtx, args[i]);
        drainPendingMicrotasks(mCtx);
    } else if (!JS_IsUndefined(extraObj)) {
        JS_FreeValue(mCtx, extraObj);
    }
    JS_FreeValue(mCtx, fn);
    JS_FreeValue(mCtx, global);
}

void DomBridge::flushPreRenderEvents(bool forceFinalScroll) {
    if (!mCtx || mPendingScrollNodeId <= 0) return;
    int scId = mPendingScrollNodeId;
    float lx = mPendingScrollLx;
    float ly = mPendingScrollLy;
    mPendingScrollNodeId = 0;

    ensureLayout();
    DomNode *sc = getNode(scId);
    if (!sc) return;

    float maxY = std::max(0.0f, sc->layout.contentH - sc->layout.h);
    float maxX = std::max(0.0f, sc->layout.contentW - sc->layout.w);

    if (sc->hasEventScroll) {
        float accuracy = 10.0f;
        auto itAcc = sc->attrs.find("offset-accuracy");
        if (itAcc == sc->attrs.end()) itAcc = sc->attrs.find("offsetAccuracy");
        if (itAcc != sc->attrs.end()) {
            accuracy = std::max(1.0f, std::strtof(itAcc->second.c_str(), nullptr));
        }
        bool atBoundary = (sc->scrollY <= 0.5f) || (maxY > 0.0f && sc->scrollY >= maxY - 0.5f) ||
                          (sc->scrollX <= 0.5f) || (maxX > 0.0f && sc->scrollX >= maxX - 0.5f);
        if (forceFinalScroll || atBoundary ||
            std::fabs(sc->scrollY - sc->lastEmittedScrollY) >= accuracy ||
            std::fabs(sc->scrollX - sc->lastEmittedScrollX) >= accuracy) {
            sc->lastEmittedScrollX = sc->scrollX;
            sc->lastEmittedScrollY = sc->scrollY;
            emitDomEvent(sc->id, "scroll", lx, ly, false);
            sc = getNode(scId);
        }
    }

    if (sc && (sc->hasEventLoadmore || sc->hasEventScrollToLower) && (maxY > 0.0f || maxX > 0.0f)) {
        float offset = 80.0f;
        auto itOff = sc->attrs.find("loadmoreoffset");
        if (itOff == sc->attrs.end()) itOff = sc->attrs.find("lower-threshold");
        if (itOff == sc->attrs.end()) itOff = sc->attrs.find("lowerThreshold");
        if (itOff != sc->attrs.end()) {
            offset = std::max(20.0f, std::strtof(itOff->second.c_str(), nullptr));
        }
        if (sc->isHorizontalScroller()) {
            if (maxX > 0.0f && sc->scrollX >= maxX - offset &&
                std::fabs(sc->layout.contentW - sc->lastLoadmoreContentH) > 1.0f) {
                sc->lastLoadmoreContentH = sc->layout.contentW;
                if (sc->hasEventLoadmore) {
                    emitDomEvent(sc->id, "loadmore", lx, ly, false);
                    sc = getNode(scId);
                }
                if (sc && sc->hasEventScrollToLower) emitDomEvent(sc->id, "scrolltolower", lx, ly, false);
            }
        } else {
            if (maxY > 0.0f && sc->scrollY >= maxY - offset &&
                std::fabs(sc->layout.contentH - sc->lastLoadmoreContentH) > 1.0f) {
                sc->lastLoadmoreContentH = sc->layout.contentH;
                if (sc->hasEventLoadmore) {
                    emitDomEvent(sc->id, "loadmore", lx, ly, false);
                    sc = getNode(scId);
                }
                if (sc && sc->hasEventScrollToLower) emitDomEvent(sc->id, "scrolltolower", lx, ly, false);
            }
        }
    }
}

void DomBridge::flushPostRenderEvents() {
    if (!mCtx || !mWindow || !mIsForeground) return;

    auto imgEvents = mWindow->takePendingImageEvents();
    for (const auto &ev : imgEvents) {
        if (!getNode(ev.nodeId)) continue;
        if (ev.success) {
            JSValue extra = JS_NewObject(mCtx);
            JS_SetPropertyStr(mCtx, extra, "success", JS_TRUE);
            JS_SetPropertyStr(mCtx, extra, "naturalWidth", JS_NewInt32(mCtx, ev.naturalW));
            JS_SetPropertyStr(mCtx, extra, "naturalHeight", JS_NewInt32(mCtx, ev.naturalH));
            JSValue sz = JS_NewObject(mCtx);
            JS_SetPropertyStr(mCtx, sz, "naturalWidth", JS_NewInt32(mCtx, ev.naturalW));
            JS_SetPropertyStr(mCtx, sz, "naturalHeight", JS_NewInt32(mCtx, ev.naturalH));
            JS_SetPropertyStr(mCtx, extra, "size", sz);
            emitDomEvent(ev.nodeId, "load", 0.0f, 0.0f, false, extra);
        } else {
            JSValue extra = JS_NewObject(mCtx);
            JS_SetPropertyStr(mCtx, extra, "success", JS_FALSE);
            emitDomEvent(ev.nodeId, "error", 0.0f, 0.0f, false, extra);
        }
    }

    if (mActiveRoot && !mAppearNodes.empty()) {
        ensureLayout();
        const float vpW = static_cast<float>(mWindow->logicalWidth());
        const float vpH = static_cast<float>(mWindow->logicalHeight());
        std::vector<std::pair<int, bool>> appearEvents;
        for (int nid : mAppearNodes) {
            DomNode *n = getNode(nid);
            if (!n) continue;
            bool visible = evaluateNodeAppearVisibility(n, mActiveRoot, vpW, vpH);
            if (visible && !n->isAppeared) {
                n->isAppeared = true;
                if (n->hasEventAppear) appearEvents.emplace_back(nid, true);
            } else if (!visible && n->isAppeared) {
                n->isAppeared = false;
                if (n->hasEventDisappear) appearEvents.emplace_back(nid, false);
            }
        }
        for (const auto &ap : appearEvents) {
            if (!getNode(ap.first)) continue;
            emitDomEvent(ap.first, ap.second ? "appear" : "disappear", 0.0f, 0.0f, false);
        }
    }
}

static DomNode *findSeekbarTarget(DomNode *hit) {
    int depth = 0;
    for (DomNode *cur = hit; cur && depth < 2; cur = cur->parent, ++depth) {
        if (cur->tag == "seekbar" && !isSeekbarDisabled(cur)) return cur;
    }
    return nullptr;
}

static bool isNodeAttachedToActiveRoot(const DomNode *node, const DomNode *activeRoot) {
    if (!node || !activeRoot) return false;
    for (const DomNode *cur = node; cur; cur = cur->parent) {
        if (cur->style.displayNone) return false;
        if (cur == activeRoot) return true;
    }
    return false;
}

static int findClickTargetIdInChain(DomNode *hit) {
    for (DomNode *cur = hit; cur; cur = cur->parent) {
        if (cur->hasEventClick || cur->hasEventItemClick || cur->tag == "input" || cur->tag == "textarea" || cur->tag == "modal") {
            return cur->id;
        }
    }
    return 0;
}

static int findLongPressTargetIdInChain(DomNode *hit) {
    for (DomNode *cur = hit; cur; cur = cur->parent) {
        if (cur->hasEventLongPress) {
            return cur->id;
        }
    }
    return 0;
}

static double updateSeekbarFromTouch(DomNode *sb, float sx, float sy, float vw, float vh) {
    if (!sb) return 0.0;
    float lx = 0.0f, ly = 0.0f;
    mapScreenPointToNodeLocal(sb, sx, sy, vw, vh, lx, ly);
    (void)ly;
    float padL = sb->style.paddingLeft.resolve(sb->layout.w, vw, vh);
    float padR = sb->style.paddingRight.resolve(sb->layout.w, vw, vh);
    if (std::isnan(padL)) padL = 0.0f;
    if (std::isnan(padR)) padR = 0.0f;

    float thumbR = std::clamp(sb->layout.h * 0.34f, 5.0f, 9.0f);
    auto itHs = sb->attrs.find("handleSize");
    if (itHs == sb->attrs.end()) itHs = sb->attrs.find("handle-size");
    if (itHs != sb->attrs.end() && !itHs->second.empty()) {
        float hs = std::strtof(itHs->second.c_str(), nullptr);
        thumbR = (hs <= 0.0f) ? 0.0f : std::clamp(hs * 0.5f, 2.0f, sb->layout.h * 0.5f);
    }

    float trackX = padL + thumbR;
    float trackW = std::max(1.0f, sb->layout.w - padL - padR - thumbR * 2.0f);
    double ratio = std::clamp(static_cast<double>((lx - trackX) / trackW), 0.0, 1.0);

    double minV = 0.0, maxV = 100.0, stepV = 1.0;
    auto itMin = sb->attrs.find("min");
    if (itMin != sb->attrs.end() && !itMin->second.empty()) minV = std::strtod(itMin->second.c_str(), nullptr);
    auto itMax = sb->attrs.find("max");
    if (itMax != sb->attrs.end() && !itMax->second.empty()) maxV = std::strtod(itMax->second.c_str(), nullptr);
    if (maxV <= minV) maxV = minV + 100.0;
    auto itStep = sb->attrs.find("step");
    if (itStep != sb->attrs.end() && !itStep->second.empty()) stepV = std::strtod(itStep->second.c_str(), nullptr);
    double val = minV + ratio * (maxV - minV);
    if (stepV > 0.0) {
        val = minV + std::round((val - minV) / stepV) * stepV;
    }
    val = std::clamp(val, minV, maxV);
    char buf[64];
    if (std::fabs(val - std::round(val)) < 1e-4) {
        snprintf(buf, sizeof(buf), "%.0f", std::round(val));
    } else {
        snprintf(buf, sizeof(buf), "%.4g", val);
    }
    sb->attrs["value"] = buf;
    return val;
}

static JSValue makeValueExtra(JSContext *ctx, double val) {
    JSValue extra = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, extra, "value", JS_NewFloat64(ctx, val));
    JS_SetPropertyStr(ctx, extra, "lvalue", JS_NewInt32(ctx, 0));
    JSValue det = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, det, "value", JS_NewFloat64(ctx, val));
    JS_SetPropertyStr(ctx, det, "lvalue", JS_NewInt32(ctx, 0));
    JS_SetPropertyStr(ctx, extra, "detail", det);
    return extra;
}

static int findActiveStyledAncestorId(DomNode *hit) {
    for (DomNode *cur = hit; cur; cur = cur->parent) {
        if (cur->style.hasActiveStyle) return cur->id;
    }
    return 0;
}

static void collectActivatedSubtreeNodes(DomNode *node, bool isRoot, std::vector<int> &outIds, int &maxTransMs) {
    if (!node || node->style.displayNone || node->tag == "#comment" || node->tag == "#text") return;
    if (!isRoot && (node->hasEventClick || node->hasEventItemClick || node->hasEventLongPress)) {
        // Matches stock greenui::View::setActivated(child, true, /*fromParent=*/true):
        // stop propagating activation into nested independently clickable controls.
        return;
    }
    if (node->style.hasActiveStyle) {
        outIds.push_back(node->id);
        if (node->style.transitionDurationMs > maxTransMs) {
            maxTransMs = node->style.transitionDurationMs;
        }
    }
    for (DomNode *ch : node->children) {
        collectActivatedSubtreeNodes(ch, false, outIds, maxTransMs);
    }
}

void DomBridge::clearActivePressImmediate() {
    if (!mActivePress.active && mActivePress.nodeIds.empty()) return;
    bool changed = false;
    for (int nid : mActivePress.nodeIds) {
        if (DomNode *n = getNode(nid)) {
            if (n->activeBlend > 0.0f) {
                n->activeBlend = 0.0f;
                changed = true;
            }
        }
    }
    mActivePress.active = false;
    mActivePress.releasing = false;
    mActivePress.unrenderedDown = false;
    mActivePress.rootNodeId = 0;
    mActivePress.nodeIds.clear();
    if (changed) markWindowDirty();
}

void DomBridge::activatePressForTarget(int rootNodeId, int64_t nowMs) {
    clearActivePressImmediate();
    if (rootNodeId <= 0) return;
    DomNode *root = getNode(rootNodeId);
    if (!root) return;

    std::vector<int> ids;
    int maxTransMs = 0;
    collectActivatedSubtreeNodes(root, true, ids, maxTransMs);
    if (ids.empty()) {
        // Check if an ancestor wrapper holds the ':active' style for this hit target
        for (DomNode *anc = root->parent; anc; anc = anc->parent) {
            if (anc->style.hasActiveStyle) {
                ids.push_back(anc->id);
                maxTransMs = anc->style.transitionDurationMs;
                break;
            }
            if (anc->hasEventClick || anc->hasEventItemClick || anc->hasEventLongPress) break;
        }
    }
    if (ids.empty()) return;

    for (int nid : ids) {
        if (DomNode *n = getNode(nid)) {
            n->activeBlend = 1.0f;
        }
    }
    mActivePress.active = true;
    mActivePress.releasing = false;
    mActivePress.unrenderedDown = true;
    mActivePress.rootNodeId = rootNodeId;
    mActivePress.nodeIds = std::move(ids);
    mActivePress.downMs = nowMs;
    mActivePress.fadeStartMs = 0;
    mActivePress.fadeDurationMs = (maxTransMs > 0) ? std::clamp<int64_t>(maxTransMs, 70, 220) : 110;
    markWindowDirty();
}

void DomBridge::releaseActivePress(int64_t nowMs) {
    if (!mActivePress.active) return;
    if (mActivePress.releasing) return;
    constexpr int64_t kMinHoldMs = 85;
    mActivePress.releasing = true;
    mActivePress.fadeStartMs = std::max(nowMs, mActivePress.downMs + kMinHoldMs);
    markWindowDirty();
}

void DomBridge::cancelScrollAnimation() {
    mScrollAnim.active = false;
    mScrollAnim.nodeId = 0;
    mScrollAnim.velocity = 0.0f;
    mFlingScroller.stop();
}

int64_t DomBridge::tickAnimations(int64_t nowMs) {
    if (!mIsForeground || !mActiveRoot) return -1;
    int64_t nextWakeMs = -1;
    auto mergeWake = [&](int64_t w) {
        if (w < 0) return;
        if (nextWakeMs < 0 || w < nextWakeMs) nextWakeMs = w;
    };

    if (mActivePress.active && mActivePress.releasing) {
        if (nowMs < mActivePress.fadeStartMs) {
            mergeWake(std::min<int64_t>(16, mActivePress.fadeStartMs - nowMs));
        } else {
            float dur = static_cast<float>(std::max<int64_t>(1, mActivePress.fadeDurationMs));
            float t = std::clamp(static_cast<float>(nowMs - mActivePress.fadeStartMs) / dur, 0.0f, 1.0f);
            float blend = 1.0f - (t * (2.0f - t)); // smooth quad ease-out fade
            if (t >= 1.0f || blend <= 0.005f) {
                clearActivePressImmediate();
            } else {
                bool anyLive = false;
                for (int nid : mActivePress.nodeIds) {
                    if (DomNode *n = getNode(nid)) {
                        n->activeBlend = blend;
                        anyLive = true;
                    }
                }
                if (!anyLive) {
                    clearActivePressImmediate();
                } else {
                    markWindowDirty();
                    mergeWake(16);
                }
            }
        }
    }

    if (mPointerDown && !mDragging && !mLongPressFired && mLongPressNodeId > 0) {
        int64_t elapsed = nowMs - mDownTimeMs;
        if (elapsed >= 800) {
            mLongPressFired = true;
            mClickValid = false;
            int lpId = mLongPressNodeId;
            mLongPressNodeId = 0;
            if (DomNode *lpNode = getNode(lpId)) {
                (void)lpNode;
                emitDomEvent(lpId, "longpress", mLastX, mLastY, true);
                markWindowDirty();
            }
        } else {
            mergeWake(800 - elapsed);
        }
    }

    if (mScrollAnim.active) {
        DomNode *sc = getNode(mScrollAnim.nodeId);
        if (!sc) {
            cancelScrollAnimation();
            if (!mImageFrameNodes.empty()) {
        std::vector<int> frameIds(mImageFrameNodes.begin(), mImageFrameNodes.end());
        for (int fid : frameIds) {
            DomNode *fn = getNode(fid);
            if (!fn || !fn->imageFramePlaying || fn->imageFrames.empty()) continue;
            bool inActiveTree = false;
            for (DomNode *cur = fn; cur; cur = cur->parent) {
                if (cur == mActiveRoot) {
                    inActiveTree = true;
                    break;
                }
            }
            if (!inActiveTree) continue;

            const int64_t interval = std::max(16, fn->imageFrameIntervalMs);
            if (fn->imageFrameLastTickMs <= 0) {
                fn->imageFrameLastTickMs = nowMs;
                mergeWake(interval);
                continue;
            }
            const int64_t elapsed = nowMs - fn->imageFrameLastTickMs;
            if (elapsed < interval) {
                mergeWake(interval - elapsed);
                continue;
            }

            const size_t steps = static_cast<size_t>(elapsed / interval);
            fn->imageFrameLastTickMs += static_cast<int64_t>(steps) * interval;
            const size_t count = fn->imageFrames.size();
            const size_t totalPos = fn->imageFrameIndex + steps;

            if (fn->imageFrameLoopCount <= 0) {
                const size_t nextIdx = totalPos % count;
                if (nextIdx != fn->imageFrameIndex) {
                    fn->imageFrameIndex = nextIdx;
                    markWindowDirty();
                }
                mergeWake(std::max<int64_t>(1, interval - (nowMs - fn->imageFrameLastTickMs)));
            } else {
                const size_t completedCycles = totalPos / count;
                const int nextCompletedLoops = fn->imageFrameCompletedLoops + static_cast<int>(completedCycles);
                if (nextCompletedLoops >= fn->imageFrameLoopCount) {
                    fn->imageFrameIndex = count - 1;
                    fn->imageFrameCompletedLoops = fn->imageFrameLoopCount;
                    fn->imageFramePlaying = false;
                    fn->imageFrameFinished = true;
                    const int nid = fn->id;
                    const bool doEnd = fn->hasEventEnd;
                    const bool doFinish = fn->hasEventFinish;
                    markWindowDirty();
                    if (doEnd) emitDomEvent(nid, "end", 0.0f, 0.0f, false);
                    if (doFinish && getNode(nid)) emitDomEvent(nid, "finish", 0.0f, 0.0f, false);
                } else {
                    const size_t nextIdx = totalPos % count;
                    fn->imageFrameCompletedLoops = nextCompletedLoops;
                    if (nextIdx != fn->imageFrameIndex) {
                        fn->imageFrameIndex = nextIdx;
                        markWindowDirty();
                    }
                    mergeWake(std::max<int64_t>(1, interval - (nowMs - fn->imageFrameLastTickMs)));
                }
            }
        }
    }

    return nextWakeMs;
        }
        if (mScrollAnim.isSlider) {
            float dur = static_cast<float>(std::max<int64_t>(1, mScrollAnim.durationMs));
            float t = std::clamp(static_cast<float>(nowMs - mScrollAnim.startMs) / dur, 0.0f, 1.0f);
            float inv = 1.0f - t;
            float ease = 1.0f - inv * inv * inv;
            float pos = mScrollAnim.startPos + (mScrollAnim.targetPos - mScrollAnim.startPos) * ease;
            if (mScrollAnim.horizontal) {
                sc->scrollX = pos;
                sc->scrollY = 0.0f;
            } else {
                sc->scrollY = pos;
                sc->scrollX = 0.0f;
            }
            markWindowDirty();
            if (t >= 1.0f) {
                int sid = sc->id;
                cancelScrollAnimation();
                if (DomNode *scDone = getNode(sid); scDone && scDone->hasEventScrollEnd) {
                    emitDomEvent(sid, "scrollend", mLastX, mLastY, false);
                }
            } else {
                mergeWake(16);
            }
        } else {
            mScrollAnim.lastTickMs = nowMs;
            float curPos = mScrollAnim.horizontal ? sc->scrollX : sc->scrollY;
            float nextPos = curPos;
            float nextVel = 0.0f;
            bool stillRunning = mFlingScroller.update(nowMs, nextPos, nextVel);
            mScrollAnim.velocity = nextVel;

            float maxPos = mScrollAnim.horizontal
                ? std::max(0.0f, sc->layout.contentW - sc->layout.w)
                : std::max(0.0f, sc->layout.contentH - sc->layout.h);
            nextPos = std::clamp(nextPos, 0.0f, maxPos);

            if (mScrollAnim.horizontal) sc->scrollX = nextPos;
            else sc->scrollY = nextPos;

            if (std::fabs(nextPos - curPos) > 0.01f) {
                markWindowDirty();
                if (sc->hasEventScroll || sc->hasEventLoadmore || sc->hasEventScrollToLower) {
                    mPendingScrollNodeId = sc->id;
                    mPendingScrollLx = mLastX;
                    mPendingScrollLy = mLastY;
                }
            }

            if (!stillRunning) {
                int sid = sc->id;
                cancelScrollAnimation();
                flushPreRenderEvents(true);
                if (DomNode *scDone = getNode(sid); scDone && scDone->hasEventScrollEnd) {
                    emitDomEvent(sid, "scrollend", mLastX, mLastY, false);
                }
            } else {
                mergeWake(16);
            }
        }
    }

    if (!mImageFrameNodes.empty()) {
        std::vector<int> frameIds(mImageFrameNodes.begin(), mImageFrameNodes.end());
        for (int fid : frameIds) {
            DomNode *fn = getNode(fid);
            if (!fn || !fn->imageFramePlaying || fn->imageFrames.empty()) continue;
            bool inActiveTree = false;
            for (DomNode *cur = fn; cur; cur = cur->parent) {
                if (cur == mActiveRoot) {
                    inActiveTree = true;
                    break;
                }
            }
            if (!inActiveTree) continue;

            const int64_t interval = std::max(16, fn->imageFrameIntervalMs);
            if (fn->imageFrameLastTickMs <= 0) {
                fn->imageFrameLastTickMs = nowMs;
                mergeWake(interval);
                continue;
            }
            const int64_t elapsed = nowMs - fn->imageFrameLastTickMs;
            if (elapsed < interval) {
                mergeWake(interval - elapsed);
                continue;
            }

            const size_t steps = static_cast<size_t>(elapsed / interval);
            fn->imageFrameLastTickMs += static_cast<int64_t>(steps) * interval;
            const size_t count = fn->imageFrames.size();
            const size_t totalPos = fn->imageFrameIndex + steps;

            if (fn->imageFrameLoopCount <= 0) {
                const size_t nextIdx = totalPos % count;
                if (nextIdx != fn->imageFrameIndex) {
                    fn->imageFrameIndex = nextIdx;
                    markWindowDirty();
                }
                mergeWake(std::max<int64_t>(1, interval - (nowMs - fn->imageFrameLastTickMs)));
            } else {
                const size_t completedCycles = totalPos / count;
                const int nextCompletedLoops = fn->imageFrameCompletedLoops + static_cast<int>(completedCycles);
                if (nextCompletedLoops >= fn->imageFrameLoopCount) {
                    fn->imageFrameIndex = count - 1;
                    fn->imageFrameCompletedLoops = fn->imageFrameLoopCount;
                    fn->imageFramePlaying = false;
                    fn->imageFrameFinished = true;
                    const int nid = fn->id;
                    const bool doEnd = fn->hasEventEnd;
                    const bool doFinish = fn->hasEventFinish;
                    markWindowDirty();
                    if (doEnd) emitDomEvent(nid, "end", 0.0f, 0.0f, false);
                    if (doFinish && getNode(nid)) emitDomEvent(nid, "finish", 0.0f, 0.0f, false);
                } else {
                    const size_t nextIdx = totalPos % count;
                    fn->imageFrameCompletedLoops = nextCompletedLoops;
                    if (nextIdx != fn->imageFrameIndex) {
                        fn->imageFrameIndex = nextIdx;
                        markWindowDirty();
                    }
                    mergeWake(std::max<int64_t>(1, interval - (nowMs - fn->imageFrameLastTickMs)));
                }
            }
        }
    }

    return nextWakeMs;
}

void DomBridge::emitTouchSlotEvent(uint32_t slot, int nodeId, const char *type, float x, float y, bool bubble) {
    if (!mCtx || nodeId <= 0) return;
    float evScale = pxScale();
    if (evScale <= 0.0f) evScale = 1.0f;

    JSValue extra = JS_NewObject(mCtx);
    JS_SetPropertyStr(mCtx, extra, "pointerId", JS_NewUint32(mCtx, slot));

    JSValue touchesArr = JS_NewArray(mCtx);
    uint32_t arrIdx = 0;
    for (uint32_t s = 0; s < kOfMaxTouchSlots; ++s) {
        if (!mTouchSlots[s].active) continue;
        float sx = mTouchSlots[s].lx / evScale;
        float sy = mTouchSlots[s].ly / evScale;
        JSValue pt = JS_NewObject(mCtx);
        JS_SetPropertyStr(mCtx, pt, "identifier", JS_NewUint32(mCtx, s));
        JS_SetPropertyStr(mCtx, pt, "clientX", JS_NewFloat64(mCtx, sx));
        JS_SetPropertyStr(mCtx, pt, "clientY", JS_NewFloat64(mCtx, sy));
        JS_SetPropertyStr(mCtx, pt, "pageX", JS_NewFloat64(mCtx, sx));
        JS_SetPropertyStr(mCtx, pt, "pageY", JS_NewFloat64(mCtx, sy));
        JS_SetPropertyStr(mCtx, pt, "screenX", JS_NewFloat64(mCtx, sx));
        JS_SetPropertyStr(mCtx, pt, "screenY", JS_NewFloat64(mCtx, sy));
        JS_SetPropertyUint32(mCtx, touchesArr, arrIdx++, pt);
    }
    JS_SetPropertyStr(mCtx, extra, "touches", touchesArr);
    emitDomEvent(nodeId, type, x, y, bubble, extra);
}

void DomBridge::onTouch(TouchPhase phase, float lx, float ly, int64_t eventTimeMs, uint32_t pointerSlot) {
    if (!mActiveRoot || pointerSlot >= kOfMaxTouchSlots) return;
    if (pointerSlot > 0) {
        auto &slot = mTouchSlots[pointerSlot];
        if (phase == TouchPhase::Down) {
            ensureLayout();
            DomNode *rawHit = nullptr;
            DomNode *hit = hitTestTouchAdjusted(lx, ly, rawHit);
            slot.active = true;
            slot.targetNodeId = hit ? hit->id : 0;
            slot.clickTargetId = findClickTargetIdInChain(hit);
            slot.hasTouchListener = hasTouchListenerInChain(hit);
            slot.clickValid = true;
            slot.downX = slot.lx = lx;
            slot.downY = slot.ly = ly;
            if (slot.targetNodeId > 0 && slot.hasTouchListener) {
                emitTouchSlotEvent(pointerSlot, slot.targetNodeId, "touchstart", lx, ly, true);
            }
        } else if (phase == TouchPhase::Move) {
            if (!slot.active) return;
            slot.lx = lx;
            slot.ly = ly;
            if (std::hypot(lx - slot.downX, ly - slot.downY) > 24.0f) {
                slot.clickValid = false;
            }
            if (slot.targetNodeId > 0 && slot.hasTouchListener) {
                emitTouchSlotEvent(pointerSlot, slot.targetNodeId, "touchmove", lx, ly, true);
            }
        } else if (phase == TouchPhase::Up) {
            if (!slot.active) return;
            slot.lx = lx;
            slot.ly = ly;
            int targetId = slot.targetNodeId;
            bool hasTouch = slot.hasTouchListener;
            slot = TouchSlotState{};
            if (targetId > 0 && hasTouch) {
                emitTouchSlotEvent(pointerSlot, targetId, "touchend", lx, ly, true);
            }
        } else if (phase == TouchPhase::Cancel) {
            if (!slot.active) return;
            slot.lx = lx;
            slot.ly = ly;
            int targetId = slot.targetNodeId;
            bool hasTouch = slot.hasTouchListener;
            slot = TouchSlotState{};
            if (targetId > 0 && hasTouch) {
                emitTouchSlotEvent(pointerSlot, targetId, "touchcancel", lx, ly, true);
            }
        }
        return;
    }
    const auto &prof = activeDeviceProfile();
    const float vw = mWindow ? static_cast<float>(mWindow->logicalWidth()) : static_cast<float>(prof.screenWidth);
    const float vh = mWindow ? static_cast<float>(mWindow->logicalHeight()) : static_cast<float>(prof.screenHeight);
    const float baseSlopX = std::clamp(vw * 0.016f, 13.0f, 15.5f);
    const float baseSlopY = std::clamp(vh * 0.048f, 12.0f, 13.5f);
    const float fastSlopX = 9.5f;
    const float fastSlopY = 7.5f;
    const bool fastCanvas = (mTouchModePref == TouchModePref::Game) ||
                            (mTouchModePref == TouchModePref::Auto && mImmersiveMode);
    mTouchCond.setResponsiveCanvasMode(fastCanvas);
    int64_t nowMs = (eventTimeMs > 0) ? eventTimeMs : bridgeMonotonicMs();

    auto resetGestureState = [&]() {
        mSeenMove = false;
        mDownNodeId = 0;
        mRawDownNodeId = 0;
        mScrollNodeId = 0;
        mSeekbarNodeId = 0;
        mSeekbarDragging = false;
        mClickTargetId = 0;
        mLongPressNodeId = 0;
        mClickValid = false;
        mAbsorbedFlingTap = false;
        mLongPressFired = false;
        mTouchCancelledToChild = false;
        mDownHasTouchListener = false;
        mDragging = false;
        mScrollStartedEmitted = false;
    };

    if (phase == TouchPhase::Down) {
        ensureLayout();
        mPointerDown = true;
        resetGestureState();
        mDownTimeMs = nowMs;
        mDownX = mLastX = mLastRawX = lx;
        mDownY = mLastY = mLastRawY = ly;
        mTouchCond.onDown(lx, ly, nowMs);
        mVelTracker.reset();
        mVelTracker.addSample(lx, ly, nowMs, /*isMoveEvent=*/false);

        DomNode *rawHit = nullptr;
        DomNode *hit = hitTestTouchAdjusted(lx, ly, rawHit);
        mDownNodeId = hit ? hit->id : 0;
        mRawDownNodeId = rawHit ? rawHit->id : mDownNodeId;
        mDownHasTouchListener = hasTouchListenerInChain(hit);

        // If user taps while a scroll/slider animation is active on an ancestor, brake cleanly
        if (mScrollAnim.active) {
            int animNodeId = mScrollAnim.nodeId;
            bool animHoriz = mScrollAnim.horizontal;
            bool animIsSlider = mScrollAnim.isSlider;
            float animTarget = mScrollAnim.targetPos;
            float animVel = animIsSlider ? 0.0f : mFlingScroller.currentVelocity();
            float animRem = 0.0f;
            bool isAncestor = false;
            for (DomNode *cur = hit ? hit : rawHit; cur; cur = cur->parent) {
                if (cur->id == animNodeId) {
                    isAncestor = true;
                    break;
                }
            }
            if (!isAncestor) {
                if (DomNode *animNode = getNode(animNodeId)) {
                    float rx = 0, ry = 0, rw = 0, rh = 0;
                    if (computeNodeScreenRect(animNode, vw, vh, rx, ry, rw, rh) &&
                        lx >= rx && lx <= rx + rw && ly >= ry && ly <= ry + rh) {
                        isAncestor = true;
                    }
                }
            }
            if (isAncestor) {
                if (DomNode *animNode = getNode(animNodeId)) {
                    float curPos = animHoriz ? animNode->scrollX : animNode->scrollY;
                    if (animIsSlider) {
                        if (std::fabs(animTarget - curPos) >= 18.0f) {
                            mAbsorbedFlingTap = true;
                            mClickValid = false;
                            mLongPressNodeId = 0;
                            return;
                        }
                        if (animHoriz) { animNode->scrollX = animTarget; animNode->scrollY = 0.0f; }
                        else { animNode->scrollY = animTarget; animNode->scrollX = 0.0f; }
                        cancelScrollAnimation();
                        markWindowDirty();
                        if (animNode->hasEventScrollEnd) {
                            emitDomEvent(animNodeId, "scrollend", lx, ly, false);
                        }
                        ensureLayout();
                        hit = hitTestTouchAdjusted(lx, ly, rawHit);
                        mDownNodeId = hit ? hit->id : 0;
                        mRawDownNodeId = rawHit ? rawHit->id : mDownNodeId;
                        mDownHasTouchListener = hasTouchListenerInChain(hit);
                    } else {
                        animRem = mFlingScroller.remainingDistance(curPos);
                        // Only swallow tap as a brake if list is actively coasting; allow direct tap when nearly settled
                        bool fastFling = (std::fabs(animVel) >= 110.0f && animRem >= 8.0f);
                        cancelScrollAnimation();
                        markWindowDirty();
                        if (animNode->hasEventScrollEnd) {
                            emitDomEvent(animNodeId, "scrollend", lx, ly, false);
                        }
                        ensureLayout();
                        hit = hitTestTouchAdjusted(lx, ly, rawHit);
                        mDownNodeId = hit ? hit->id : 0;
                        mRawDownNodeId = rawHit ? rawHit->id : mDownNodeId;
                        mDownHasTouchListener = hasTouchListenerInChain(hit);
                        if (fastFling) {
                            mAbsorbedFlingTap = true;
                            mClickValid = false;
                            mLongPressNodeId = 0;
                            return;
                        }
                    }
                } else {
                    cancelScrollAnimation();
                }
            } else {
                if (!animIsSlider) cancelScrollAnimation();
            }
        }

        if (DomNode *sb = findSeekbarTarget(hit)) {
            mSeekbarNodeId = sb->id;
            mSeekbarDragging = false;
            mLastSeekbarEmitMs = 0;
            mLastSeekbarVal = -1e9;
            if (auto itVal = sb->attrs.find("value"); itVal != sb->attrs.end() && !itVal->second.empty()) {
                mLastSeekbarVal = std::strtod(itVal->second.c_str(), nullptr);
            }
            return;
        }

        mClickTargetId = findClickTargetIdInChain(hit);
        mLongPressNodeId = findLongPressTargetIdInChain(hit);
        mClickValid = true;
        int pressRootId = (mClickTargetId > 0) ? mClickTargetId
                        : ((mLongPressNodeId > 0) ? mLongPressNodeId : findActiveStyledAncestorId(hit));
        activatePressForTarget(pressRootId, nowMs);

        mTouchSlots[0].active = true;
        mTouchSlots[0].downX = mTouchSlots[0].lx = lx;
        mTouchSlots[0].downY = mTouchSlots[0].ly = ly;
        mTouchSlots[0].targetNodeId = mDownNodeId;
        mTouchSlots[0].hasTouchListener = mDownHasTouchListener;

        if (mDownNodeId > 0 && mDownHasTouchListener) {
            emitTouchSlotEvent(0, mDownNodeId, "touchstart", lx, ly, true);
        }
    } else if (phase == TouchPhase::Move) {
        if (!mPointerDown) return;
        bool firstMove = !mSeenMove;
        mSeenMove = true;
        mLastRawX = lx;
        mLastRawY = ly;

        if (firstMove && !mDragging && !mSeekbarDragging &&
            (nowMs - mDownTimeMs) <= 10 &&
            std::hypot(lx - mDownX, ly - mDownY) > (mSeekbarNodeId == 0 ? 95.0f : 110.0f)) {
            // Re-anchor touch-down if the controller emitted a stale slot position just before the real coordinate
            if (mDownNodeId > 0 && mDownHasTouchListener && !mTouchCancelledToChild) {
                mTouchSlots[0].active = false;
                emitTouchSlotEvent(0, mDownNodeId, "touchcancel", lx, ly, true);
            }
            resetGestureState();
            mPointerDown = true;
            mSeenMove = true;
            mDownTimeMs = nowMs;
            mDownX = mLastX = mLastRawX = lx;
            mDownY = mLastY = mLastRawY = ly;
            mTouchCond.onDown(lx, ly, nowMs);
            mVelTracker.reset();
            mVelTracker.addSample(lx, ly, nowMs, /*isMoveEvent=*/false);
            ensureLayout();
            DomNode *rawReHit = nullptr;
            DomNode *reHit = hitTestTouchAdjusted(lx, ly, rawReHit);
            mDownNodeId = reHit ? reHit->id : 0;
            mRawDownNodeId = rawReHit ? rawReHit->id : mDownNodeId;
            mDownHasTouchListener = hasTouchListenerInChain(reHit);
            if (DomNode *sb = findSeekbarTarget(reHit)) {
                mSeekbarNodeId = sb->id;
                mSeekbarDragging = false;
                mLastSeekbarEmitMs = 0;
                mLastSeekbarVal = -1e9;
                if (auto itVal = sb->attrs.find("value"); itVal != sb->attrs.end() && !itVal->second.empty()) {
                    mLastSeekbarVal = std::strtod(itVal->second.c_str(), nullptr);
                }
                return;
            }
            mClickTargetId = findClickTargetIdInChain(reHit);
            mLongPressNodeId = findLongPressTargetIdInChain(reHit);
            mClickValid = true;
            int pressRootId = (mClickTargetId > 0) ? mClickTargetId
                            : ((mLongPressNodeId > 0) ? mLongPressNodeId : findActiveStyledAncestorId(reHit));
            activatePressForTarget(pressRootId, nowMs);
            if (mDownNodeId > 0 && mDownHasTouchListener) {
                emitDomEvent(mDownNodeId, "touchstart", lx, ly, true);
            }
            return;
        }

        float fx = lx, fy = ly;
        mTouchCond.onMove(lx, ly, nowMs, mDragging || mSeekbarDragging, fx, fy);
        mVelTracker.addSample(fx, fy, nowMs, /*isMoveEvent=*/true);

        if (mSeekbarNodeId > 0) {
            DomNode *sb = getNode(mSeekbarNodeId);
            if (!sb) {
                mSeekbarNodeId = 0;
                return;
            }
            if (!mSeekbarDragging) {
                float adx = std::fabs(fx - mDownX);
                float ady = std::fabs(fy - mDownY);
                if (ady > 14.0f && ady > adx * 1.45f) {
                    // Yield vertical gesture back to parent scroller
                    mSeekbarNodeId = 0;
                } else if (adx >= 4.5f) {
                    mSeekbarDragging = true;
                    mTouchCond.primeDragAnchor(fx, fy, nowMs);
                } else {
                    return;
                }
            }
            if (mSeekbarNodeId > 0) {
                mLastX = fx;
                mLastY = fy;
                double val = updateSeekbarFromTouch(sb, fx, fy, vw, vh);
                markWindowDirty();
                if (sb->hasEventChanging) {
                    int64_t intervalMs = 100;
                    if (auto itInt = sb->attrs.find("changingInterval"); itInt != sb->attrs.end() && !itInt->second.empty()) {
                        intervalMs = std::max<int64_t>(16, std::strtoll(itInt->second.c_str(), nullptr, 10));
                    }
                    if (std::fabs(val - mLastSeekbarVal) > 1e-4 &&
                        (mLastSeekbarEmitMs == 0 || nowMs - mLastSeekbarEmitMs >= intervalMs)) {
                        mLastSeekbarVal = val;
                        mLastSeekbarEmitMs = nowMs;
                        emitDomEvent(sb->id, "changing", fx, fy, false, makeValueExtra(mCtx, val));
                    }
                }
                return;
            }
        }

        float dx = fx - mLastX;
        float dy = fy - mLastY;
        float totalDx = fx - mDownX;
        float totalDy = fy - mDownY;
        mLastX = fx;
        mLastY = fy;

        if (!mDragging) {
            float liveVx = 0.0f, liveVy = 0.0f;
            mVelTracker.computeVelocity(nowMs, liveVx, liveVy);

            auto effectiveAxisSlop = [&](bool horiz, float totalDelta, float axisVel) -> float {
                float baseSlop = horiz ? baseSlopX : baseSlopY;
                float fastSlop = horiz ? fastSlopX : fastSlopY;
                if (mTouchCond.consistentSteps(horiz) >= 2 &&
                    mTouchCond.axisStraightness(horiz, totalDelta) >= 0.78f) {
                    float speedFactor = std::clamp((std::fabs(axisVel) - 120.0f) / 260.0f, 0.0f, 1.0f);
                    return baseSlop - (baseSlop - fastSlop) * speedFactor;
                }
                return baseSlop;
            };

            const float effSlopX = effectiveAxisSlop(true, totalDx, liveVx);
            const float effSlopY = effectiveAxisSlop(false, totalDy, liveVy);
            const float adx = std::fabs(totalDx);
            const float ady = std::fabs(totalDy);

            if (adx > effSlopX || ady > effSlopY) {
                ensureLayout();
                const bool horizPrimary = (adx / effSlopX) >= (ady / effSlopY);
                const bool horizSec = !horizPrimary;
                const float priAbs = horizPrimary ? adx : ady;
                const float secAbs = horizPrimary ? ady : adx;
                const float priSlop = horizPrimary ? effSlopX : effSlopY;
                const float secSlop = horizSec ? effSlopX : effSlopY;
                const float priVel = horizPrimary ? liveVx : liveVy;
                const float secVel = horizSec ? liveVx : liveVy;

                DomNode *startHit = getNode(mDownNodeId);
                DomNode *rawStartHit = getNode(mRawDownNodeId);

                auto findScroller = [&](bool checkHoriz, bool requireCanScroll, bool &outLocalHoriz) -> DomNode * {
                    for (DomNode *rootCand : {startHit, rawStartHit}) {
                        for (DomNode *cur = rootCand; cur; cur = cur->parent) {
                            float locDx = 0.0f, locDy = 0.0f;
                            rotateVectorToNodeLocal(cur, totalDx, totalDy, locDx, locDy);
                            float locUX = 0.0f, locUY = 0.0f;
                            rotateVectorToNodeLocal(cur, checkHoriz ? 1.0f : 0.0f, checkHoriz ? 0.0f : 1.0f,
                                                    locUX, locUY);
                            bool locHoriz = (std::fabs(locUX) >= std::fabs(locUY));
                            float locDelta = locHoriz ? locDx : locDy;
                            if (requireCanScroll ? canScrollInDelta(cur, locHoriz, locDelta)
                                                 : isScrollableDirectionEnabled(cur, locHoriz)) {
                                outLocalHoriz = locHoriz;
                                return cur;
                            }
                        }
                    }
                    return nullptr;
                };

                DomNode *dirSc = nullptr;
                bool horizGesture = horizPrimary;
                bool localHorizChosen = horizPrimary;
                float chosenSlop = priSlop;

                if (priAbs > priSlop &&
                    mTouchCond.isSwipeConfirmed(horizPrimary, horizPrimary ? totalDx : totalDy, priVel)) {
                    dirSc = findScroller(horizPrimary, /*requireCanScroll=*/true, localHorizChosen);
                    if (dirSc) {
                        horizGesture = horizPrimary;
                        chosenSlop = priSlop;
                    }
                }
                if (!dirSc && secAbs > secSlop && priAbs <= secAbs * 2.1f &&
                    mTouchCond.isSwipeConfirmed(horizSec, horizSec ? totalDx : totalDy, secVel)) {
                    dirSc = findScroller(horizSec, /*requireCanScroll=*/true, localHorizChosen);
                    if (dirSc) {
                        horizGesture = horizSec;
                        chosenSlop = secSlop;
                    }
                }

                if (dirSc) {
                    if (mScrollAnim.active && mScrollAnim.isSlider) {
                        if (DomNode *an = getNode(mScrollAnim.nodeId); an && an->id != dirSc->id) {
                            if (mScrollAnim.horizontal) {
                                an->scrollX = mScrollAnim.targetPos;
                                an->scrollY = 0.0f;
                            } else {
                                an->scrollY = mScrollAnim.targetPos;
                                an->scrollX = 0.0f;
                            }
                        }
                    }
                    cancelScrollAnimation();
                    clearActivePressImmediate();
                    mDragging = true;
                    mClickValid = false;
                    mLongPressNodeId = 0;
                    mScrollNodeId = dirSc->id;
                    mScrollAxisHorizontal = localHorizChosen;
                    mScrollStartOffset = localHorizChosen ? dirSc->scrollX : dirSc->scrollY;

                    // Smooth slop subtraction (greenui / LVGL): avoid both 20px initial jump and 0px dead frame
                    float gestureTotal = horizGesture ? totalDx : totalDy;
                    float overSlop = std::max(0.0f, std::fabs(gestureTotal) - chosenSlop);
                    float initStep = std::copysign(std::min(overSlop, 6.0f), gestureTotal);
                    dx = horizGesture ? initStep : 0.0f;
                    dy = horizGesture ? 0.0f : initStep;

                    mTouchCond.primeDragAnchor(fx, fy, nowMs);
                    mVelTracker.reset();
                    mVelTracker.addSample(fx, fy, nowMs, /*isMoveEvent=*/true);
                    if (mDownNodeId > 0 && mDownHasTouchListener && !mTouchCancelledToChild) {
                        mTouchCancelledToChild = true;
                        emitDomEvent(mDownNodeId, "touchcancel", fx, fy, true);
                    }
                } else {
                    // Check if user is pulling against a hard boundary of an overflowable scroller
                    DomNode *boundarySc = nullptr;
                    bool dummyHoriz = false;
                    bool boundaryConfirmed = false;
                    if (priAbs > 17.5f ||
                        (priAbs > 12.0f && mTouchCond.consistentSteps(horizPrimary) >= 2 && std::fabs(priVel) >= 220.0f)) {
                        boundarySc = findScroller(horizPrimary, /*requireCanScroll=*/false, dummyHoriz);
                        boundaryConfirmed = (boundarySc != nullptr);
                    }
                    if (!boundaryConfirmed &&
                        (secAbs > 17.5f ||
                         (secAbs > 12.0f && mTouchCond.consistentSteps(horizSec) >= 2 && std::fabs(secVel) >= 220.0f)) &&
                        priAbs <= secAbs * 1.8f) {
                        boundarySc = findScroller(horizSec, /*requireCanScroll=*/false, dummyHoriz);
                        boundaryConfirmed = (boundarySc != nullptr);
                    }

                    if (boundaryConfirmed || std::hypot(totalDx, totalDy) > 16.0f) {
                        clearActivePressImmediate();
                        mClickValid = false;
                        mLongPressNodeId = 0;
                        if (boundaryConfirmed && mDownNodeId > 0 && mDownHasTouchListener && !mTouchCancelledToChild) {
                            mTouchCancelledToChild = true;
                            emitDomEvent(mDownNodeId, "touchcancel", fx, fy, true);
                        }
                    }
                }
            }
        }

        if (!mDragging && mClickValid && mClickTargetId > 0) {
            ensureLayout();
            float rx = 0, ry = 0, rw = 0, rh = 0;
            if (DomNode *ct = getNode(mClickTargetId);
                ct && computeNodeScreenRect(ct, vw, vh, rx, ry, rw, rh) && rw > 0.5f && rh > 0.5f) {
                const float kOutSlop = 20.0f;
                if (fx < rx - kOutSlop || fx > rx + rw + kOutSlop ||
                    fy < ry - kOutSlop || fy > ry + rh + kOutSlop) {
                    clearActivePressImmediate();
                    mClickValid = false;
                    mLongPressNodeId = 0;
                }
            }
        }

        if (mDragging && mScrollNodeId > 0) {
            ensureLayout();
            if (DomNode *sc = getNode(mScrollNodeId)) {
                float locDx = dx, locDy = dy;
                rotateVectorToNodeLocal(sc, dx, dy, locDx, locDy);
                float maxY = std::max(0.0f, sc->layout.contentH - sc->layout.h);
                float maxX = std::max(0.0f, sc->layout.contentW - sc->layout.w);
                float nextX = mScrollAxisHorizontal ? std::clamp(sc->scrollX - locDx, 0.0f, maxX) : sc->scrollX;
                float nextY = mScrollAxisHorizontal ? sc->scrollY : std::clamp(sc->scrollY - locDy, 0.0f, maxY);
                if (sc->isSliderCarousel()) {
                    if (sc->isHorizontalScroller()) nextY = 0.0f;
                    else nextX = 0.0f;
                }
                if (std::fabs(nextY - sc->scrollY) > 0.01f || std::fabs(nextX - sc->scrollX) > 0.01f) {
                    if (!mScrollStartedEmitted && sc->hasEventScrollStart) {
                        mScrollStartedEmitted = true;
                        int sid = sc->id;
                        emitDomEvent(sid, "scrollstart", fx, fy, false);
                        sc = getNode(sid);
                        if (!sc) return;
                    } else if (!mScrollStartedEmitted) {
                        mScrollStartedEmitted = true;
                    }
                    sc->scrollY = nextY;
                    sc->scrollX = nextX;
                    markWindowDirty();
                    if (sc->hasEventScroll || sc->hasEventLoadmore || sc->hasEventScrollToLower) {
                        mPendingScrollNodeId = sc->id;
                        mPendingScrollLx = fx;
                        mPendingScrollLy = fy;
                    }
                }
            }
        }
        mTouchSlots[0].lx = fx;
        mTouchSlots[0].ly = fy;
        if (mDownNodeId > 0 && mDownHasTouchListener && !mTouchCancelledToChild) {
            emitTouchSlotEvent(0, mDownNodeId, "touchmove", fx, fy, true);
        }
    } else if (phase == TouchPhase::Up) {
        if (!mPointerDown) return;
        mPointerDown = false;

        bool wasPeelJump = false;
        float ux = lx, uy = ly;
        mTouchCond.stabilizeRelease(lx, ly, nowMs, ux, uy, wasPeelJump);
        if (!wasPeelJump && std::hypot(lx - mLastRawX, ly - mLastRawY) >= 1.0f) {
            mVelTracker.addSample(ux, uy, nowMs, /*isMoveEvent=*/true);
        }
        if (!mDragging && !wasPeelJump && std::hypot(lx - mDownX, ly - mDownY) > 16.0f) {
            mClickValid = false;
            mLongPressNodeId = 0;
        }

        if (mSeekbarNodeId > 0) {
            int sbId = mSeekbarNodeId;
            float sbX = ux;
            float sbY = uy;
            if (mSeekbarDragging) {
                mTouchCond.stabilizeDragRelease(lx, ly, nowMs, mLastX, mLastY, sbX, sbY);
            }
            if (DomNode *sb = getNode(sbId)) {
                double val = updateSeekbarFromTouch(sb, sbX, sbY, vw, vh);
                markWindowDirty();
                if (sb->hasEventInput) {
                    mLastSeekbarVal = val;
                    emitDomEvent(sb->id, "change", sbX, sbY, false, makeValueExtra(mCtx, val));
                } else if (sb->hasEventChanging && std::fabs(val - mLastSeekbarVal) > 1e-4) {
                    mLastSeekbarVal = val;
                    emitDomEvent(sb->id, "changing", sbX, sbY, false, makeValueExtra(mCtx, val));
                }
            }
            resetGestureState();
            return;
        }

        flushPreRenderEvents(true);
        float vx = 0.0f, vy = 0.0f;
        mVelTracker.computeVelocity(nowMs, vx, vy);

        bool startedAnim = false;
        if (mDragging && mScrollNodeId > 0) {
            if (DomNode *sc = getNode(mScrollNodeId)) {
                float locVx = vx, locVy = vy;
                rotateVectorToNodeLocal(sc, vx, vy, locVx, locVy);
                if (sc->isSliderCarousel()) {
                    bool horiz = sc->isHorizontalScroller();
                    float pageSize = horiz ? sc->layout.w : sc->layout.h;
                    float contentSize = horiz ? sc->layout.contentW : sc->layout.contentH;
                    if (pageSize > 1.0f) {
                        int pageCount = std::max(1, static_cast<int>(std::round(contentSize / pageSize)));
                        int prevIdx = std::clamp(static_cast<int>(std::round(mScrollStartOffset / pageSize)),
                                                 0, pageCount - 1);
                        float curPos = horiz ? sc->scrollX : sc->scrollY;
                        float delta = curPos - mScrollStartOffset;
                        float vAxis = horiz ? -locVx : -locVy;
                        int targetIdx = prevIdx;
                        if (std::fabs(vAxis) >= 165.0f) {
                            targetIdx = std::clamp(prevIdx + (vAxis > 0.0f ? 1 : -1), 0, pageCount - 1);
                        } else if (std::fabs(delta) > pageSize * 0.18f) {
                            targetIdx = std::clamp(prevIdx + (delta > 0.0f ? 1 : -1), 0, pageCount - 1);
                        } else {
                            targetIdx = std::clamp(static_cast<int>(std::round(curPos / pageSize)),
                                                   0, pageCount - 1);
                        }
                        float maxPos = std::max(0.0f, contentSize - pageSize);
                        float targetPos = std::clamp(targetIdx * pageSize, 0.0f, maxPos);
                        if (std::fabs(targetPos - curPos) > 0.5f) {
                            mScrollAnim.active = true;
                            mScrollAnim.nodeId = sc->id;
                            mScrollAnim.isSlider = true;
                            mScrollAnim.horizontal = horiz;
                            mScrollAnim.startPos = curPos;
                            mScrollAnim.targetPos = targetPos;
                            mScrollAnim.velocity = 0.0f;
                            mScrollAnim.startMs = nowMs;
                            mScrollAnim.durationMs = 220;
                            mScrollAnim.lastTickMs = nowMs;
                            startedAnim = true;
                        } else {
                            if (horiz) {
                                sc->scrollX = targetPos;
                                sc->scrollY = 0.0f;
                            } else {
                                sc->scrollY = targetPos;
                                sc->scrollX = 0.0f;
                            }
                        }
                        sc->attrs["index"] = std::to_string(targetIdx);
                        markWindowDirty();
                        if (targetIdx != prevIdx && sc->hasEventInput) {
                            int sid = sc->id;
                            JSValue extra = JS_NewObject(mCtx);
                            JS_SetPropertyStr(mCtx, extra, "index", JS_NewInt32(mCtx, targetIdx));
                            JSValue det = JS_NewObject(mCtx);
                            JS_SetPropertyStr(mCtx, det, "index", JS_NewInt32(mCtx, targetIdx));
                            JS_SetPropertyStr(mCtx, extra, "detail", det);
                            emitDomEvent(sid, "change", ux, uy, false, extra);
                        }
                    }
                } else {
                    float vAxis = mScrollAxisHorizontal ? -locVx : -locVy;
                    float curPos = mScrollAxisHorizontal ? sc->scrollX : sc->scrollY;
                    float maxPos = mScrollAxisHorizontal
                        ? std::max(0.0f, sc->layout.contentW - sc->layout.w)
                        : std::max(0.0f, sc->layout.contentH - sc->layout.h);
                    bool atEdge = (curPos <= 0.5f && vAxis < 0.0f) || (curPos >= maxPos - 0.5f && vAxis > 0.0f);
                    if (!atEdge && mFlingScroller.startFling(curPos, vAxis, 0.0f, maxPos, nowMs)) {
                        mScrollAnim.active = true;
                        mScrollAnim.nodeId = sc->id;
                        mScrollAnim.isSlider = false;
                        mScrollAnim.horizontal = mScrollAxisHorizontal;
                        mScrollAnim.startPos = curPos;
                        mScrollAnim.targetPos = mFlingScroller.targetPos();
                        mScrollAnim.velocity = vAxis;
                        mScrollAnim.startMs = nowMs;
                        mScrollAnim.durationMs = 0;
                        mScrollAnim.lastTickMs = nowMs;
                        startedAnim = true;
                        markWindowDirty();
                    }
                }
            }
        } else if (!mDragging && !wasPeelJump && !mAbsorbedFlingTap && !mSeekbarDragging) {
            const float upTotalDx = lx - mDownX;
            const float upTotalDy = ly - mDownY;
            const float upDist = std::hypot(upTotalDx, upTotalDy);
            if (upDist > 16.0f && (std::fabs(vx) >= 180.0f || std::fabs(vy) >= 180.0f)) {
                ensureLayout();
                const bool horizPri = std::fabs(upTotalDx) >= std::fabs(upTotalDy);
                DomNode *sHit = getNode(mDownNodeId);
                DomNode *rsHit = getNode(mRawDownNodeId);
                for (bool checkH : {horizPri, !horizPri}) {
                    DomNode *foundSc = nullptr;
                    bool foundLocH = checkH;
                    for (DomNode *cand : {sHit, rsHit}) {
                        for (DomNode *cur = cand; cur; cur = cur->parent) {
                            float ldx = 0.0f, ldy = 0.0f;
                            rotateVectorToNodeLocal(cur, upTotalDx, upTotalDy, ldx, ldy);
                            float lux = 0.0f, luy = 0.0f;
                            rotateVectorToNodeLocal(cur, checkH ? 1.0f : 0.0f, checkH ? 0.0f : 1.0f, lux, luy);
                            bool locH = (std::fabs(lux) >= std::fabs(luy));
                            float locDelta = locH ? ldx : ldy;
                            if (canScrollInDelta(cur, locH, locDelta)) {
                                foundSc = cur;
                                foundLocH = locH;
                                break;
                            }
                        }
                        if (foundSc) break;
                    }
                    if (foundSc && !foundSc->isSliderCarousel()) {
                        float locVx = vx, locVy = vy;
                        rotateVectorToNodeLocal(foundSc, vx, vy, locVx, locVy);
                        float vAxis = foundLocH ? -locVx : -locVy;
                        float curPos = foundLocH ? foundSc->scrollX : foundSc->scrollY;
                        float maxPos = foundLocH
                            ? std::max(0.0f, foundSc->layout.contentW - foundSc->layout.w)
                            : std::max(0.0f, foundSc->layout.contentH - foundSc->layout.h);
                        bool atEdge = (curPos <= 0.5f && vAxis < 0.0f) || (curPos >= maxPos - 0.5f && vAxis > 0.0f);
                        if (!atEdge && std::fabs(vAxis) >= 180.0f &&
                            mFlingScroller.startFling(curPos, vAxis, 0.0f, maxPos, nowMs)) {
                            cancelScrollAnimation();
                            mScrollAnim.active = true;
                            mScrollAnim.nodeId = foundSc->id;
                            mScrollAnim.isSlider = false;
                            mScrollAnim.horizontal = foundLocH;
                            mScrollAnim.startPos = curPos;
                            mScrollAnim.targetPos = mFlingScroller.targetPos();
                            mScrollAnim.velocity = vAxis;
                            mScrollAnim.startMs = nowMs;
                            mScrollAnim.durationMs = 0;
                            mScrollAnim.lastTickMs = nowMs;
                            startedAnim = true;
                            markWindowDirty();
                            break;
                        }
                    }
                }
            }
        }
        if (!startedAnim && mScrollStartedEmitted && mScrollNodeId > 0) {
            if (DomNode *sc = getNode(mScrollNodeId)) {
                if (sc->hasEventScrollEnd) {
                    emitDomEvent(sc->id, "scrollend", ux, uy, false);
                }
            }
        }
        mTouchSlots[0] = TouchSlotState{};
        if (mDownNodeId > 0 && mDownHasTouchListener && !mTouchCancelledToChild) {
            emitTouchSlotEvent(0, mDownNodeId, "touchend", ux, uy, true);
        }
        if (!mDragging && mClickValid && !mLongPressFired && !mAbsorbedFlingTap) {
            ensureLayout();
            DomNode *stickyNode = (mClickTargetId > 0) ? getNode(mClickTargetId) : getNode(mDownNodeId);
            if (stickyNode && stickyNode->tag == "modal") {
                auto itCan = stickyNode->attrs.find("cancelable");
                if (itCan == stickyNode->attrs.end() || (itCan->second != "false" && itCan->second != "0")) {
                    if (stickyNode->hasEventDismiss) {
                        int mid = stickyNode->id;
                        emitDomEvent(mid, "dismiss", ux, uy, false);
                    }
                }
            }
            bool inBounds = true;
            DomNode *liveClickNode = nullptr;
            if (mClickTargetId > 0) {
                if (DomNode *ct = getNode(mClickTargetId);
                    ct && isNodeAttachedToActiveRoot(ct, mActiveRoot) &&
                    (ct->hasEventClick || ct->hasEventItemClick || ct->tag == "input" || ct->tag == "textarea" || ct->tag == "modal")) {
                    liveClickNode = ct;
                    float rx = 0, ry = 0, rw = 0, rh = 0;
                    if (computeNodeScreenRect(ct, vw, vh, rx, ry, rw, rh) && rw > 0.5f && rh > 0.5f) {
                        const float kOutSlop = 20.0f;
                        if (ux < rx - kOutSlop || ux > rx + rw + kOutSlop ||
                            uy < ry - kOutSlop || uy > ry + rh + kOutSlop) {
                            inBounds = false;
                        }
                    }
                }
            }
            if (inBounds) {
                int clickTarget = 0;
                if (liveClickNode) {
                    clickTarget = liveClickNode->id;
                } else {
                    DomNode *rawUp = nullptr;
                    DomNode *upHit = hitTestTouchAdjusted(ux, uy, rawUp);
                    int upClickId = findClickTargetIdInChain(upHit);
                    if (upClickId > 0) {
                        clickTarget = upClickId;
                    } else if (mDownNodeId > 0) {
                        if (DomNode *dn = getNode(mDownNodeId); dn && isNodeAttachedToActiveRoot(dn, mActiveRoot)) {
                            clickTarget = dn->id;
                        }
                    }
                    if (clickTarget == 0 && upHit) {
                        clickTarget = upHit->id;
                    }
                }
                if (clickTarget > 0) {
                    DomNode *clickNode = getNode(clickTarget);
                    if (clickNode && clickNode->tag == "richtext") {
                        float locUx = 0, locUy = 0;
                        bool hitFrag = false;
                        std::string pseudoRef;
                        int srcNodeId = 0;
                        float rw = clickNode->layout.w;
                        float rh = clickNode->layout.h;
                        if (rw > 0.1f && rh > 0.1f) {
                            mapScreenPointToNodeLocal(clickNode, ux, uy, vw, vh, locUx, locUy);
                            const ComputedStyle &st = clickNode->style;
                            float padL = st.paddingLeft.resolve(rw, vw, vh);
                            float padR = st.paddingRight.resolve(rw, vw, vh);
                            float padT = st.paddingTop.resolve(rw, vw, vh);
                            float padB = st.paddingBottom.resolve(rw, vw, vh);
                            if (std::isnan(padL)) padL = 0;
                            if (std::isnan(padR)) padR = 0;
                            if (std::isnan(padT)) padT = 0;
                            if (std::isnan(padB)) padB = 0;
                            padL += st.borderLeftWidth;
                            padR += st.borderRightWidth;
                            padT += st.borderTopWidth;
                            padB += st.borderBottomWidth;
                            float availW = std::max(1.0f, rw - padL - padR);
                            cairo_t *mcr = mWindow ? mWindow->getMeasureContext() : nullptr;
                            RichTextLayout rtl = computeRichTextLayout(clickNode, availW, vw, vh, 1.0f, mcr);
                            float baseLineH = st.lineHeight > 0.0f
                                                  ? (st.lineHeight <= 4.0f ? st.fontSize * st.lineHeight : st.lineHeight)
                                                  : std::round(st.fontSize * 1.32f);
                            float baseTop = padT;
                            if (rtl.height > 0.5f && rh > rtl.height + padT + padB && rtl.height <= baseLineH * 1.25f) {
                                baseTop = std::max(padT, (rh - rtl.height) * 0.5f);
                            }
                            hitFrag = hitTestRichText(rtl, locUx - padL, locUy - baseTop, pseudoRef, srcNodeId);
                        }
                        if (hitFrag && clickNode->hasEventItemClick && (!pseudoRef.empty() || srcNodeId > 0)) {
                            JSValue extra = JS_NewObject(mCtx);
                            if (!pseudoRef.empty()) {
                                JS_SetPropertyStr(mCtx, extra, "pseudoRef", JS_NewString(mCtx, pseudoRef.c_str()));
                            }
                            if (srcNodeId > 0) {
                                JS_SetPropertyStr(mCtx, extra, "sourceNodeId", JS_NewInt32(mCtx, srcNodeId));
                            }
                            JSValue det = JS_NewObject(mCtx);
                            if (!pseudoRef.empty()) {
                                JS_SetPropertyStr(mCtx, det, "pseudoRef", JS_NewString(mCtx, pseudoRef.c_str()));
                            }
                            JS_SetPropertyStr(mCtx, extra, "detail", det);
                            emitDomEvent(clickTarget, "itemclick", ux, uy, true, extra);
                        }
                        if (hitFrag && srcNodeId > 0 && srcNodeId != clickTarget) {
                            if (DomNode *sn = getNode(srcNodeId); sn && sn->hasEventClick) {
                                emitDomEvent(srcNodeId, "click", ux, uy, true);
                            } else if (DomNode *cn = getNode(clickTarget); cn && cn->hasEventClick) {
                                emitDomEvent(clickTarget, "click", ux, uy, true);
                            }
                        } else if (DomNode *cn = getNode(clickTarget); cn && cn->hasEventClick) {
                            emitDomEvent(clickTarget, "click", ux, uy, true);
                        }
                    } else {
                        emitDomEvent(clickTarget, "click", ux, uy, true);
                    }
                }
            }
        }
        if (mDragging || !mClickValid) {
            clearActivePressImmediate();
        } else {
            releaseActivePress(nowMs);
        }
        resetGestureState();
    } else if (phase == TouchPhase::Cancel) {
        clearActivePressImmediate();
        if (!mPointerDown) return;
        mPointerDown = false;
        if (mSeekbarNodeId > 0) {
            if (mSeekbarDragging) {
                if (DomNode *sb = getNode(mSeekbarNodeId)) {
                    double val = updateSeekbarFromTouch(sb, mLastX, mLastY, vw, vh);
                    markWindowDirty();
                    if (sb->hasEventInput) {
                        mLastSeekbarVal = val;
                        emitDomEvent(sb->id, "change", mLastX, mLastY, false, makeValueExtra(mCtx, val));
                    } else if (sb->hasEventChanging && std::fabs(val - mLastSeekbarVal) > 1e-4) {
                        mLastSeekbarVal = val;
                        emitDomEvent(sb->id, "changing", mLastX, mLastY, false, makeValueExtra(mCtx, val));
                    }
                }
            }
            resetGestureState();
            return;
        }
        if (mDragging && mScrollNodeId > 0) {
            if (DomNode *sc = getNode(mScrollNodeId); sc && sc->isSliderCarousel()) {
                bool horiz = sc->isHorizontalScroller();
                float pageSize = horiz ? sc->layout.w : sc->layout.h;
                float contentSize = horiz ? sc->layout.contentW : sc->layout.contentH;
                if (pageSize > 1.0f) {
                    int pageCount = std::max(1, static_cast<int>(std::round(contentSize / pageSize)));
                    int targetIdx = std::clamp(static_cast<int>(std::round((horiz ? sc->scrollX : sc->scrollY) / pageSize)),
                                               0, pageCount - 1);
                    float maxPos = std::max(0.0f, contentSize - pageSize);
                    float targetPos = std::clamp(targetIdx * pageSize, 0.0f, maxPos);
                    if (horiz) { sc->scrollX = targetPos; sc->scrollY = 0.0f; }
                    else { sc->scrollY = targetPos; sc->scrollX = 0.0f; }
                    markWindowDirty();
                }
            }
            if (mScrollStartedEmitted) {
                if (DomNode *sc = getNode(mScrollNodeId); sc && sc->hasEventScrollEnd) {
                    emitDomEvent(sc->id, "scrollend", lx, ly, false);
                }
            }
        }
        mTouchSlots[0] = TouchSlotState{};
        if (mDownNodeId > 0 && mDownHasTouchListener && !mTouchCancelledToChild) {
            emitTouchSlotEvent(0, mDownNodeId, "touchcancel", lx, ly, true);
        }
        resetGestureState();
    }
}

bool DomBridge::dispatchNavigateBack() {
    if (!mCtx) return false;
    JSValue global = JS_GetGlobalObject(mCtx);
    JSValue fn = JS_GetPropertyStr(mCtx, global, "__of_handle_back");
    bool handled = false;
    if (JS_IsFunction(mCtx, fn)) {
        JSValue ret = JS_Call(mCtx, fn, global, 0, nullptr);
        handled = JS_ToBool(mCtx, ret) > 0;
        JS_FreeValue(mCtx, ret);
        drainPendingMicrotasks(mCtx);
    }
    JS_FreeValue(mCtx, fn);
    JS_FreeValue(mCtx, global);
    return handled;
}

void DomBridge::dispatchHardwareKey(const std::string &keyName, int action) {
    if (!mCtx) return;
    JSValue global = JS_GetGlobalObject(mCtx);
    JSValue falcon = JS_GetPropertyStr(mCtx, global, "$falcon");
    if (JS_IsObject(falcon)) {
        JSValue trig = JS_GetPropertyStr(mCtx, falcon, "trigger");
        if (JS_IsFunction(mCtx, trig)) {
            JSValue payload = JS_NewObject(mCtx);
            JS_SetPropertyStr(mCtx, payload, "key", JS_NewString(mCtx, keyName.c_str()));
            JS_SetPropertyStr(mCtx, payload, "action", JS_NewInt32(mCtx, action));
            JSValue args[2] = { JS_NewString(mCtx, "buttonEvent"), payload };
            JSValue r = JS_Call(mCtx, trig, falcon, 2, args);
            JS_FreeValue(mCtx, r);
            JS_FreeValue(mCtx, args[0]);
            JS_FreeValue(mCtx, args[1]);
            drainPendingMicrotasks(mCtx);
        }
        JS_FreeValue(mCtx, trig);
    }
    JS_FreeValue(mCtx, falcon);
    JS_FreeValue(mCtx, global);
}

void DomBridge::dispatchLifecycleAppShow(bool visible) {
    if (!mCtx) return;
    JSValue global = JS_GetGlobalObject(mCtx);
    JSValue fn = JS_GetPropertyStr(mCtx, global, "__of_notify_visibility");
    if (JS_IsFunction(mCtx, fn)) {
        JSValue arg = JS_NewBool(mCtx, visible);
        JSValue r = JS_Call(mCtx, fn, global, 1, &arg);
        JS_FreeValue(mCtx, r);
        JS_FreeValue(mCtx, arg);
        drainPendingMicrotasks(mCtx);
    }
    JS_FreeValue(mCtx, fn);
    JS_FreeValue(mCtx, global);
}

} // namespace openfalcon
