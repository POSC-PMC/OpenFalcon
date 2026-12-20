// SPDX-License-Identifier: MIT
#pragma once

#include "openfalcon/dom_node.h"

#include <algorithm>
#include <cmath>

namespace openfalcon {

inline bool sameCssLen(const CssLength &a, const CssLength &b) {
    return a.unit == b.unit && (a.isAuto() || std::fabs(a.value - b.value) < 1e-4f);
}

inline bool sameFloat(float a, float b) {
    return std::fabs(a - b) < 1e-4f;
}

inline bool sameLayoutStyleIgnoringAbsLeftTop(const ComputedStyle &a, const ComputedStyle &b) {
    return a.displayNone == b.displayNone &&
           a.position == b.position &&
           a.flexDirection == b.flexDirection &&
           a.flexWrap == b.flexWrap &&
           sameFloat(a.flexGrow, b.flexGrow) &&
           sameFloat(a.flexShrink, b.flexShrink) &&
           a.flexShrinkExplicit == b.flexShrinkExplicit &&
           a.flexBasisFromFlexShorthand == b.flexBasisFromFlexShorthand &&
           sameCssLen(a.flexBasis, b.flexBasis) &&
           a.justifyContent == b.justifyContent &&
           a.alignItems == b.alignItems &&
           a.alignSelf == b.alignSelf &&
           sameCssLen(a.width, b.width) &&
           sameCssLen(a.height, b.height) &&
           sameCssLen(a.minWidth, b.minWidth) &&
           sameCssLen(a.minHeight, b.minHeight) &&
           sameCssLen(a.maxWidth, b.maxWidth) &&
           sameCssLen(a.maxHeight, b.maxHeight) &&
           sameCssLen(a.right, b.right) &&
           sameCssLen(a.bottom, b.bottom) &&
           sameCssLen(a.paddingTop, b.paddingTop) &&
           sameCssLen(a.paddingRight, b.paddingRight) &&
           sameCssLen(a.paddingBottom, b.paddingBottom) &&
           sameCssLen(a.paddingLeft, b.paddingLeft) &&
           sameCssLen(a.marginTop, b.marginTop) &&
           sameCssLen(a.marginRight, b.marginRight) &&
           sameCssLen(a.marginBottom, b.marginBottom) &&
           sameCssLen(a.marginLeft, b.marginLeft) &&
           sameCssLen(a.rowGap, b.rowGap) &&
           sameCssLen(a.columnGap, b.columnGap) &&
           sameFloat(a.borderTopWidth, b.borderTopWidth) &&
           sameFloat(a.borderRightWidth, b.borderRightWidth) &&
           sameFloat(a.borderBottomWidth, b.borderBottomWidth) &&
           sameFloat(a.borderLeftWidth, b.borderLeftWidth) &&
           a.zIndex == b.zIndex &&
           a.overflowHidden == b.overflowHidden &&
           a.overflowExplicit == b.overflowExplicit &&
           a.objectFit == b.objectFit &&
           (a.backgroundImage.empty() == b.backgroundImage.empty()) &&
           sameFloat(a.fontSize, b.fontSize) &&
           a.fontWeight == b.fontWeight &&
           a.fontItalic == b.fontItalic &&
           a.textAlign == b.textAlign &&
           a.textDecoration == b.textDecoration &&
           a.hasExplicitFontSize == b.hasExplicitFontSize &&
           a.hasExplicitFontWeight == b.hasExplicitFontWeight &&
           a.hasExplicitFontItalic == b.hasExplicitFontItalic &&
           a.hasExplicitTextDecoration == b.hasExplicitTextDecoration &&
           a.textOverflowEllipsis == b.textOverflowEllipsis &&
           a.maxLines == b.maxLines &&
           sameFloat(a.lineHeight, b.lineHeight) &&
           sameFloat(a.letterSpacing, b.letterSpacing) &&
           sameFloat(a.scaleX, b.scaleX) &&
           sameFloat(a.scaleY, b.scaleY) &&
           sameFloat(a.rotateDeg, b.rotateDeg) &&
           sameCssLen(a.transformOriginX, b.transformOriginX) &&
           sameCssLen(a.transformOriginY, b.transformOriginY);
}

inline bool sameLayoutStyle(const ComputedStyle &a, const ComputedStyle &b) {
    return sameLayoutStyleIgnoringAbsLeftTop(a, b) &&
           sameCssLen(a.left, b.left) &&
           sameCssLen(a.top, b.top);
}

inline float resolveTranslateOrZero(const CssLength &len, float refPx, float vw, float vh) {
    if (len.isAuto()) return 0.0f;
    float v = len.resolve(refPx, vw, vh);
    return std::isfinite(v) ? v : 0.0f;
}

inline void updateAncestorVisualBoundsAfterChildShift(DomNode *n, float vw, float vh) {
    if (!n || isViewportFixedNode(n)) return;
    DomNode *ch = n;
    DomNode *p = ch->parent;
    while (p) {
        const bool zeroAreaSelf = (p->layout.w <= 0.1f || p->layout.h <= 0.1f);
        const bool hasValidVisual = (ch->visualMaxX > ch->visualMinX) && (ch->visualMaxY > ch->visualMinY);
        if (hasValidVisual) {
            const float cMinX = ch->layout.x + ch->visualMinX;
            const float cMinY = ch->layout.y + ch->visualMinY;
            const float cMaxX = ch->layout.x + ch->visualMaxX;
            const float cMaxY = ch->layout.y + ch->visualMaxY;
            if (!zeroAreaSelf &&
                (ch->layout.x < -0.5f || ch->layout.y < -0.5f ||
                 ch->layout.x + ch->layout.w > p->layout.w + 0.5f ||
                 ch->layout.y + ch->layout.h > p->layout.h + 0.5f ||
                 cMinX < -2.5f || cMinY < -2.5f ||
                 cMaxX > p->layout.w + 2.5f || cMaxY > p->layout.h + 2.5f)) {
                p->hasOverflowingChild = true;
            }
            const bool clipsChildren = p->isScrollable() ||
                                       (p->style.overflowHidden && (!zeroAreaSelf || p->style.overflowExplicit));
            if (clipsChildren) {
                break;
            }
            float rawMinX = cMinX;
            float rawMinY = cMinY;
            float rawMaxX = cMaxX;
            float rawMaxY = cMaxY;
            if (styleHas2DTransform(p->style)) {
                float pivX = 0.0f, pivY = 0.0f;
                resolveTransformOrigin(p->style, p->layout.w, p->layout.h, vw, vh, pivX, pivY);
                const float cx[4] = {rawMinX, rawMaxX, rawMaxX, rawMinX};
                const float cy[4] = {rawMinY, rawMinY, rawMaxY, rawMaxY};
                float tMinX = 1e9f, tMinY = 1e9f, tMaxX = -1e9f, tMaxY = -1e9f;
                for (int k = 0; k < 4; ++k) {
                    float tx = 0.0f, ty = 0.0f;
                    transformLocalToParent2D(cx[k], cy[k], 0.0f, 0.0f, pivX, pivY,
                                             p->style.rotateDeg, p->style.scaleX, p->style.scaleY, tx, ty);
                    tMinX = std::min(tMinX, tx);
                    tMinY = std::min(tMinY, ty);
                    tMaxX = std::max(tMaxX, tx);
                    tMaxY = std::max(tMaxY, ty);
                }
                rawMinX = tMinX - 1.0f;
                rawMinY = tMinY - 1.0f;
                rawMaxX = tMaxX + 1.0f;
                rawMaxY = tMaxY + 1.0f;
            }
            const bool changed = (rawMinX < p->visualMinX || rawMinY < p->visualMinY ||
                                  rawMaxX > p->visualMaxX || rawMaxY > p->visualMaxY);
            if (!changed) {
                break;
            }
            p->visualMinX = std::min(p->visualMinX, rawMinX);
            p->visualMinY = std::min(p->visualMinY, rawMinY);
            p->visualMaxX = std::max(p->visualMaxX, rawMaxX);
            p->visualMaxY = std::max(p->visualMaxY, rawMaxY);
        } else {
            break;
        }
        ch = p;
        p = p->parent;
    }
}

inline bool tryApplyAnimatedStyleFastPath(DomNode *n, const ComputedStyle &fresh, float vw, float vh) {
    if (!n || !n->layoutValid || n->subtreeLayoutDirty) {
        return false;
    }

    float dx = 0.0f;
    float dy = 0.0f;
    if (sameLayoutStyle(n->style, fresh)) {
        const float oldTx = resolveTranslateOrZero(n->style.translateX, n->layout.w, vw, vh);
        const float newTx = resolveTranslateOrZero(fresh.translateX, n->layout.w, vw, vh);
        const float oldTy = resolveTranslateOrZero(n->style.translateY, n->layout.h, vw, vh);
        const float newTy = resolveTranslateOrZero(fresh.translateY, n->layout.h, vw, vh);
        dx = newTx - oldTx;
        dy = newTy - oldTy;
    } else if (sameLayoutStyleIgnoringAbsLeftTop(n->style, fresh) &&
               (fresh.position == PositionType::Absolute || fresh.position == PositionType::Fixed)) {
        const bool isFixed = isViewportFixedNode(n);
        if (!isFixed && (!n->parent || !n->parent->layoutValid || n->parent->subtreeLayoutDirty)) {
            return false;
        }
        const bool leftChanged = !sameCssLen(n->style.left, fresh.left);
        const bool topChanged = !sameCssLen(n->style.top, fresh.top);
        if (leftChanged && (n->style.left.isAuto() || fresh.left.isAuto() || !fresh.right.isAuto())) {
            return false;
        }
        if (topChanged && (n->style.top.isAuto() || fresh.top.isAuto() || !fresh.bottom.isAuto())) {
            return false;
        }
        const float refW = isFixed
                               ? vw
                               : std::max(0.0f, n->parent->lastLayoutW -
                                                    n->parent->style.borderLeftWidth -
                                                    n->parent->style.borderRightWidth);
        const float refH = isFixed
                               ? vh
                               : std::max(0.0f, n->parent->lastLayoutH -
                                                    n->parent->style.borderTopWidth -
                                                    n->parent->style.borderBottomWidth);
        const float dLeft = leftChanged
                                ? (fresh.left.resolve(refW, vw, vh) - n->style.left.resolve(refW, vw, vh))
                                : 0.0f;
        const float dTop = topChanged
                               ? (fresh.top.resolve(refH, vw, vh) - n->style.top.resolve(refH, vw, vh))
                               : 0.0f;
        if (!std::isfinite(dLeft) || !std::isfinite(dTop)) {
            return false;
        }
        const float dTx = resolveTranslateOrZero(fresh.translateX, n->layout.w, vw, vh) -
                          resolveTranslateOrZero(n->style.translateX, n->layout.w, vw, vh);
        const float dTy = resolveTranslateOrZero(fresh.translateY, n->layout.h, vw, vh) -
                          resolveTranslateOrZero(n->style.translateY, n->layout.h, vw, vh);
        dx = dLeft + dTx;
        dy = dTop + dTy;
    } else {
        return false;
    }

    n->style = fresh;
    if (std::fabs(dx) > 1e-4f || std::fabs(dy) > 1e-4f) {
        n->layout.x += dx;
        n->layout.y += dy;
        n->hasAnimatedPosition = true;
        updateAncestorVisualBoundsAfterChildShift(n, vw, vh);
    }
    return true;
}

} // namespace openfalcon
