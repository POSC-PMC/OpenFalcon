// SPDX-License-Identifier: MIT
#include "openfalcon/display_list.h"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <initializer_list>

namespace openfalcon {

DisplayRadii4 normalizeDisplayRadii4(DisplayRadii4 r, float w, float h) {
    r.tl = std::max(0.0f, r.tl);
    r.tr = std::max(0.0f, r.tr);
    r.br = std::max(0.0f, r.br);
    r.bl = std::max(0.0f, r.bl);
    float f = 1.0f;
    auto checkPair = [&](float sum, float lim) {
        if (sum > lim && sum > 0.001f) {
            f = std::min(f, lim / sum);
        }
    };
    checkPair(r.tl + r.tr, w);
    checkPair(r.bl + r.br, w);
    checkPair(r.tl + r.bl, h);
    checkPair(r.tr + r.br, h);
    if (f < 1.0f) {
        r.tl *= f;
        r.tr *= f;
        r.br *= f;
        r.bl *= f;
    }
    return r;
}

DisplayRadii4 resolveNodeRadii4(const ComputedStyle &st, float w, float h) {
    if (st.hasPerCornerRadius) {
        return normalizeDisplayRadii4({st.borderRadiusTL, st.borderRadiusTR, st.borderRadiusBR, st.borderRadiusBL}, w, h);
    }
    float rr = std::max(0.0f, st.borderRadius);
    return normalizeDisplayRadii4({rr, rr, rr, rr}, w, h);
}

namespace {

bool cornerClipsPoint(float dxInward, float dyInward, float rad) {
    if (rad <= 0.5f || dxInward >= rad || dyInward >= rad) {
        return false;
    }
    const float safeR = rad - 1.5f;
    if (safeR <= 0.0f) {
        return true;
    }
    const float ox = rad - dxInward;
    const float oy = rad - dyInward;
    return (ox * ox + oy * oy) > (safeR * safeR);
}

bool isPaintlessFlexWrapper(const DomNode *n) {
    if (!n) return false;
    const ComputedStyle &st = n->style;
    if (st.backgroundColor.isVisible() || st.hasActiveBgColor) return false;
    if (st.bgGradient.active && st.bgGradient.stops.size() >= 2) return false;
    if (!st.backgroundImage.empty() || !st.activeBgImage.empty()) return false;
    if (st.borderColor.isVisible()) {
        const float maxBw = std::max({st.borderTopWidth, st.borderRightWidth,
                                      st.borderBottomWidth, st.borderLeftWidth});
        if (maxBw > 0.1f) return false;
    }
    if (n->isScrollable() || styleHas2DTransform(st)) return false;
    const std::string &t = n->tag;
    if (isImageTag(t) || t == "hole" || t == "canvas" || t == "video" ||
        t == "seekbar" || t == "richtext" || t == "text" || t == "#text" ||
        t == "input" || t == "textarea") {
        return false;
    }
    return true;
}

struct ClipRect {
    float x0 = 0.0f;
    float y0 = 0.0f;
    float x1 = 0.0f;
    float y1 = 0.0f;
};

struct StackingLayer {
    DomNode *node = nullptr;
    float parentX = 0.0f;
    float parentY = 0.0f;
    float parentOpacity = 1.0f;
    ClipRect clip{};
    bool hasAncestorClip = false;
    bool inMovingSubtree = false;
    int order = 0;
};

void collectStackingLayers(DomNode *container,
                           float childX,
                           float childY,
                           float effOpacity,
                           float fixedOriginY,
                           const ClipRect &curClip,
                           bool hasAncestorClip,
                           bool inMovingSubtree,
                           int &orderCounter,
                           std::vector<StackingLayer> &negLayers,
                           std::vector<StackingLayer> &posLayers) {
    for (DomNode *ch : container->children) {
        if (!ch || ch->style.displayNone || ch->tag == "#comment" || ch->style.opacity <= 0.002f) {
            continue;
        }
        const bool chMoving = inMovingSubtree || ch->hasAnimatedPosition ||
                              (!ch->style.translateX.isAuto() && std::fabs(ch->style.translateX.value) > 0.01f) ||
                              (!ch->style.translateY.isAuto() && std::fabs(ch->style.translateY.value) > 0.01f);
        if (ch->style.zIndex != 0) {
            StackingLayer item{
                ch, childX, childY, effOpacity,
                curClip, hasAncestorClip, chMoving,
                orderCounter++
            };
            if (ch->style.zIndex < 0) negLayers.push_back(item);
            else posLayers.push_back(item);
            continue;
        }
        if (ch->minSubtreeZ == 0 && ch->maxSubtreeZ == 0) {
            continue;
        }
        const bool chFixed = isViewportFixedNode(ch);
        float cnx = chFixed ? ch->layout.x : (childX + ch->layout.x);
        float cny = chFixed ? (fixedOriginY + ch->layout.y) : (childY + ch->layout.y);
        ClipRect nextClip = chFixed ? ClipRect{} : curClip;
        bool nextHasClip = chFixed ? false : hasAncestorClip;
        const bool chZero = (ch->layout.w <= 0.1f || ch->layout.h <= 0.1f);
        bool chClips = ch->isScrollable() ||
                       (!chZero && !ch->children.empty() &&
                        roundedContainerNeedsChildClip(ch, resolveNodeRadii4(ch->style, ch->layout.w, ch->layout.h)));
        if (chClips) {
            if (nextHasClip) {
                nextClip.x0 = std::max(nextClip.x0, cnx);
                nextClip.y0 = std::max(nextClip.y0, cny);
                nextClip.x1 = std::min(nextClip.x1, cnx + ch->layout.w);
                nextClip.y1 = std::min(nextClip.y1, cny + ch->layout.h);
            } else {
                nextClip = ClipRect{cnx, cny, cnx + ch->layout.w, cny + ch->layout.h};
                nextHasClip = true;
            }
            if ((nextClip.x1 <= nextClip.x0 || nextClip.y1 <= nextClip.y0) && !ch->hasFixedDescendant) {
                continue;
            }
        }
        float subX = ch->isScrollable() ? (cnx - ch->scrollX) : cnx;
        float subY = ch->isScrollable() ? (cny - ch->scrollY) : cny;
        collectStackingLayers(ch, subX, subY, effOpacity * ch->style.opacity, fixedOriginY,
                              nextClip, nextHasClip, chMoving,
                              orderCounter, negLayers, posLayers);
    }
}

void prefetchSubtree(DomNode *node,
                     float baseX,
                     float baseY,
                     float fixedOriginY,
                     const ClipRect *clip,
                     DisplayList &out) {
    if (!node || node->style.displayNone || !node->hasImageDescendant) return;
    const LayoutBox &box = node->layout;
    const ComputedStyle &st = node->style;
    const bool isFixed = isViewportFixedNode(node);
    const float nx = isFixed ? box.x : (baseX + box.x);
    const float ny = isFixed ? (fixedOriginY + box.y) : (baseY + box.y);

    if (!node->hasFixedDescendant && clip) {
        constexpr float kPrefetchMargin = 140.0f;
        if (nx + node->visualMaxX < clip->x0 - kPrefetchMargin ||
            nx + node->visualMinX > clip->x1 + kPrefetchMargin ||
            ny + node->visualMaxY < clip->y0 - kPrefetchMargin ||
            ny + node->visualMinY > clip->y1 + kPrefetchMargin) {
            return;
        }
    }

    if (!st.backgroundImage.empty()) {
        DisplayCommand pc{};
        pc.kind = DisplayCmdKind::PrefetchImage;
        pc.node = nullptr;
        pc.strIdx = out.internString(st.backgroundImage);
        out.commands.push_back(pc);
    }
    if (isImageTag(node->tag)) {
        std::string src = resolveNodeImageSrc(node);
        if (!src.empty()) {
            DisplayCommand pc{};
            pc.kind = DisplayCmdKind::PrefetchImage;
            pc.node = node;
            pc.strIdx = out.internString(src);
            out.commands.push_back(pc);
        }
        return;
    }

    const float childX = node->isScrollable() ? (nx - node->scrollX) : nx;
    const float childY = node->isScrollable() ? (ny - node->scrollY) : ny;
    for (DomNode *ch : node->children) {
        if (ch && ch->hasImageDescendant) {
            prefetchSubtree(ch, childX, childY, fixedOriginY, clip, out);
        }
    }
}

void recordNode(DomNode *node,
                float baseX,
                float baseY,
                float ctmX,
                float ctmY,
                float baseOpacity,
                const DisplayListRecordParams &params,
                std::vector<ClipRect> &clipStack,
                bool isStackingRoot,
                bool inMovingSubtree,
                DisplayList &out) {
    if (!node || node->style.displayNone || node->tag == "#comment") return;
    const LayoutBox &box = node->layout;
    const ComputedStyle &st = node->style;

    const bool selfMoving = inMovingSubtree || node->hasAnimatedPosition ||
                            (!st.translateX.isAuto() && std::fabs(st.translateX.value) > 0.01f) ||
                            (!st.translateY.isAuto() && std::fabs(st.translateY.value) > 0.01f);
    const bool useSubpixelText = params.forceSubpixelText || (!params.disableSubpixelText && selfMoving);

    const float actT = (st.hasActiveStyle && node->activeBlend > 0.005f) ? node->activeBlend : 0.0f;
    const float nodeOpacity = (actT > 0.0f && st.hasActiveOpacity)
                                  ? (st.opacity + (st.activeOpacity - st.opacity) * actT)
                                  : st.opacity;
    if (nodeOpacity <= 0.002f) {
        return;
    }

    const bool selfIsFixed = isViewportFixedNode(node);
    const float nx = selfIsFixed ? box.x : (baseX + box.x);
    const float ny = selfIsFixed ? (params.fixedOriginY + box.y) : (baseY + box.y);

    std::vector<ClipRect> savedClips;
    bool pushedFixedVp = false;
    if (selfIsFixed) {
        DisplayCommand fc{};
        fc.kind = DisplayCmdKind::PushFixedViewport;
        out.commands.push_back(fc);
        pushedFixedVp = true;
        if (clipStack.size() > 1) {
            savedClips.assign(clipStack.begin() + 1, clipStack.end());
            clipStack.resize(1);
        }
    }
    struct FixedGuard {
        bool active;
        std::vector<ClipRect> &clipStack;
        std::vector<ClipRect> &savedClips;
        DisplayList &out;
        ~FixedGuard() {
            if (active) {
                if (!savedClips.empty()) {
                    clipStack.insert(clipStack.end(), savedClips.begin(), savedClips.end());
                }
                DisplayCommand pc{};
                pc.kind = DisplayCmdKind::PopFixedViewport;
                out.commands.push_back(pc);
            }
        }
    } fixedGuard{pushedFixedVp, clipStack, savedClips, out};

    // O(1) subtree culling against active clip rect
    if (!node->hasFixedDescendant && !selfIsFixed && !clipStack.empty()) {
        const ClipRect &cs = clipStack.back();
        if (nx + node->visualMaxX < cs.x0 || nx + node->visualMinX > cs.x1 ||
            ny + node->visualMaxY < cs.y0 || ny + node->visualMinY > cs.y1) {
            if (params.emitImagePrefetch && node->hasImageDescendant) {
                constexpr float kPrefetchMargin = 140.0f;
                if (nx + node->visualMaxX >= cs.x0 - kPrefetchMargin &&
                    nx + node->visualMinX <= cs.x1 + kPrefetchMargin &&
                    ny + node->visualMaxY >= cs.y0 - kPrefetchMargin &&
                    ny + node->visualMinY <= cs.y1 + kPrefetchMargin) {
                    prefetchSubtree(node, baseX, baseY, params.fixedOriginY, &cs, out);
                }
            }
            return;
        }
    }

    const bool zeroBox = (box.w <= 0.1f || box.h <= 0.1f);
    if (zeroBox) {
        if (isImageTag(node->tag)) {
            const bool explicitZeroSize =
                (st.width.unit != UnitType::Auto && st.width.value <= 0.1f) ||
                (st.height.unit != UnitType::Auto && st.height.value <= 0.1f);
            const bool parentCollapsed =
                node->parent && node->parent->layout.w <= 0.1f && node->parent->layout.h <= 0.1f;
            if (!explicitZeroSize && !parentCollapsed) {
                std::string src = resolveNodeImageSrc(node);
                if (!src.empty()) {
                    DisplayCommand pc{};
                    pc.kind = DisplayCmdKind::PrefetchImage;
                    pc.node = node;
                    pc.strIdx = out.internString(src);
                    out.commands.push_back(pc);
                }
            }
        }
        if (node->children.empty() || node->tag == "text" || node->tag == "richtext" ||
            (((st.overflowHidden && st.overflowExplicit) || node->isScrollable()) && !node->hasFixedDescendant)) {
            return;
        }
    }

    const float effOpacity = baseOpacity * nodeOpacity;
    const float effScaleX = st.scaleX * ((actT > 0.0f && st.hasActiveScale)
                                             ? (1.0f + (st.activeScaleX - 1.0f) * actT)
                                             : 1.0f);
    const float effScaleY = st.scaleY * ((actT > 0.0f && st.hasActiveScale)
                                             ? (1.0f + (st.activeScaleY - 1.0f) * actT)
                                             : 1.0f);
    const bool hasScale = (!zeroBox && (std::fabs(effScaleX - 1.0f) > 0.001f || std::fabs(effScaleY - 1.0f) > 0.001f));
    const bool hasRotate = (!zeroBox && std::fabs(st.rotateDeg) > 0.1f);
    float originPivX = 0.0f;
    float originPivY = 0.0f;
    if (!zeroBox && (hasScale || hasRotate || isImageTag(node->tag) || node->tag == "canvas" || node->tag == "video")) {
        resolveTransformOrigin(st, box.w, box.h,
                               static_cast<float>(params.logicalW), static_cast<float>(params.logicalH),
                               originPivX, originPivY);
    }

    // GLES2 delegates rotated container subtrees to an offscreen Cairo surface
    if (params.delegateRotatedContainerSubtree && hasRotate && !node->children.empty()) {
        DisplayCommand rc{};
        rc.kind = DisplayCmdKind::RotatedSubtreeFallback;
        rc.node = node;
        rc.x = nx;
        rc.y = ny;
        rc.w = box.w;
        rc.h = box.h;
        rc.scaleX = effScaleX;
        rc.scaleY = effScaleY;
        rc.rotateDeg = st.rotateDeg;
        rc.pivX = originPivX;
        rc.pivY = originPivY;
        rc.effOpacity = baseOpacity;
        out.commands.push_back(rc);
        return;
    }

    const float baseCtmX = selfIsFixed ? 0.0f : ctmX;
    const float baseCtmY = selfIsFixed ? params.fixedOriginY : ctmY;
    const float tcLx = std::round(nx - baseCtmX);
    const float tcLy = std::round(ny - baseCtmY);
    const float nodeCtmX = baseCtmX + tcLx;
    const float nodeCtmY = baseCtmY + tcLy;
    {
        DisplayCommand tc{};
        tc.kind = DisplayCmdKind::PushTransform;
        tc.node = node;
        tc.x = nx;
        tc.y = ny;
        tc.w = box.w;
        tc.h = box.h;
        tc.lx = tcLx;
        tc.ly = tcLy;
        tc.scaleX = effScaleX;
        tc.scaleY = effScaleY;
        tc.rotateDeg = st.rotateDeg;
        tc.pivX = originPivX;
        tc.pivY = originPivY;
        if (hasScale) tc.flags |= kDisplayFlagHasScale;
        if (hasRotate) tc.flags |= kDisplayFlagHasRotate;
        out.commands.push_back(tc);
    }

    const bool useGroupOpacity = (!zeroBox && nodeOpacity < 0.995f);
    if (useGroupOpacity) {
        DisplayCommand gc{};
        gc.kind = DisplayCmdKind::PushGroupOpacity;
        gc.effOpacity = nodeOpacity;
        out.commands.push_back(gc);
    }

    const bool hideSelf = st.visibilityHidden;
    ColorRGBA bgCol = st.backgroundColor;
    if (actT > 0.0f && st.hasActiveBgColor) {
        bgCol.r += (st.activeBgColor.r - bgCol.r) * actT;
        bgCol.g += (st.activeBgColor.g - bgCol.g) * actT;
        bgCol.b += (st.activeBgColor.b - bgCol.b) * actT;
        bgCol.a += (st.activeBgColor.a - bgCol.a) * actT;
    }
    const std::string &bgImgSrc = (actT >= 0.5f && !st.activeBgImage.empty()) ? st.activeBgImage : st.backgroundImage;
    const DisplayRadii4 radii4 = resolveNodeRadii4(st, box.w, box.h);

    if (!zeroBox && !hideSelf) {
        if (bgCol.isVisible()) {
            DisplayCommand bc{};
            bc.kind = DisplayCmdKind::SolidRoundedRect;
            bc.node = node;
            bc.x = nx;
            bc.y = ny;
            bc.w = box.w;
            bc.h = box.h;
            bc.lx = 0.0f;
            bc.ly = 0.0f;
            bc.color = bgCol;
            bc.effOpacity = effOpacity;
            bc.radii = radii4;
            out.commands.push_back(bc);
        }
        if (st.bgGradient.active && st.bgGradient.stops.size() >= 2) {
            DisplayCommand gc{};
            gc.kind = DisplayCmdKind::LinearGradientRect;
            gc.node = node;
            gc.x = nx;
            gc.y = ny;
            gc.w = box.w;
            gc.h = box.h;
            gc.lx = 0.0f;
            gc.ly = 0.0f;
            gc.effOpacity = effOpacity;
            gc.radii = radii4;
            out.commands.push_back(gc);
        }
        if (!bgImgSrc.empty()) {
            DisplayCommand ic{};
            ic.kind = DisplayCmdKind::ImageQuad;
            ic.flags = kDisplayFlagBgImage;
            ic.node = node;
            ic.strIdx = out.internString(bgImgSrc);
            ic.x = nx;
            ic.y = ny;
            ic.w = box.w;
            ic.h = box.h;
            ic.lx = 0.0f;
            ic.ly = 0.0f;
            ic.effOpacity = effOpacity;
            ic.radii = radii4;
            out.commands.push_back(ic);
        }
    }

    const bool leafImageTag = isImageTag(node->tag) && node->children.empty();
    const bool doClip = !zeroBox
                            ? (node->isScrollable() ||
                               (!node->children.empty() && roundedContainerNeedsChildClip(node, radii4)))
                            : node->isScrollable();
    if (doClip) {
        DisplayCommand cc{};
        cc.kind = DisplayCmdKind::PushClip;
        cc.node = node;
        cc.x = nx;
        cc.y = ny;
        cc.w = std::max(0.0f, box.w);
        cc.h = std::max(0.0f, box.h);
        cc.lx = 0.0f;
        cc.ly = 0.0f;
        cc.radii = zeroBox ? DisplayRadii4{} : radii4;
        if (st.borderRadius <= 0.5f || !cc.radii.hasAny(0.5f)) {
            cc.flags |= kDisplayFlagRectOnlyClip;
        }
        out.commands.push_back(cc);

        ClipRect nextClip{nx, ny, nx + cc.w, ny + cc.h};
        if (!clipStack.empty()) {
            const ClipRect &prev = clipStack.back();
            nextClip.x0 = std::max(nextClip.x0, prev.x0);
            nextClip.y0 = std::max(nextClip.y0, prev.y0);
            nextClip.x1 = std::min(nextClip.x1, prev.x1);
            nextClip.y1 = std::min(nextClip.y1, prev.y1);
        }
        clipStack.push_back(nextClip);
    }

    // Self content
    if (zeroBox || hideSelf) {
        // Skip self content on 0-area or visibility:hidden containers while traversing children
    } else if (isImageTag(node->tag)) {
        std::string src = resolveNodeImageSrc(node);
        DisplayCommand ic{};
        ic.kind = DisplayCmdKind::ImageQuad;
        ic.node = node;
        ic.strIdx = out.internString(src);
        ic.x = nx;
        ic.y = ny;
        ic.w = box.w;
        ic.h = box.h;
        ic.lx = 0.0f;
        ic.ly = 0.0f;
        ic.effOpacity = effOpacity;
        ic.radii = radii4;
        ic.rotateDeg = st.rotateDeg;
        ic.pivX = nx + originPivX;
        ic.pivY = ny + originPivY;
        ic.fitMode = static_cast<uint8_t>(resolveNodeImageFitMode(node));
        if (leafImageTag) ic.flags |= kDisplayFlagLeafImage;
        if (doClip) ic.flags |= kDisplayFlagParentClipped;
        if (st.hasPerCornerRadius || (node->tag == "image-frame" && node->imageFrames.size() > 4)) {
            ic.flags |= kDisplayFlagSkipScaledCache;
        }
        out.commands.push_back(ic);
    } else if (node->tag == "hole") {
        DisplayCommand hc{};
        hc.kind = DisplayCmdKind::HoleUnderlay;
        hc.node = node;
        hc.x = nx;
        hc.y = ny;
        hc.w = box.w;
        hc.h = box.h;
        hc.lx = 0.0f;
        hc.ly = 0.0f;
        hc.effOpacity = effOpacity;
        hc.radii = radii4;
        out.commands.push_back(hc);
    } else if (node->tag == "canvas" || node->tag == "video") {
        DisplayCommand vc{};
        vc.kind = DisplayCmdKind::CanvasOrVideo;
        vc.node = node;
        vc.x = nx;
        vc.y = ny;
        vc.w = box.w;
        vc.h = box.h;
        vc.lx = 0.0f;
        vc.ly = 0.0f;
        vc.effOpacity = effOpacity;
        vc.radii = radii4;
        vc.rotateDeg = st.rotateDeg;
        vc.pivX = nx + originPivX;
        vc.pivY = ny + originPivY;
        if (node->tag == "video") {
            if (auto it = node->attrs.find("poster"); it != node->attrs.end() && !it->second.empty()) {
                vc.strIdx = out.internString(it->second);
            }
        }
        out.commands.push_back(vc);
    } else if (node->tag == "seekbar") {
        double minV = 0.0, maxV = 100.0, curV = 0.0;
        if (auto it = node->attrs.find("min"); it != node->attrs.end() && !it->second.empty()) minV = std::strtod(it->second.c_str(), nullptr);
        if (auto it = node->attrs.find("max"); it != node->attrs.end() && !it->second.empty()) maxV = std::strtod(it->second.c_str(), nullptr);
        if (maxV <= minV) maxV = minV + 100.0;
        if (auto it = node->attrs.find("value"); it != node->attrs.end() && !it->second.empty()) curV = std::strtod(it->second.c_str(), nullptr);
        double ratio = std::clamp((curV - minV) / (maxV - minV), 0.0, 1.0);

        const float vw = static_cast<float>(params.logicalW);
        const float vh = static_cast<float>(params.logicalH);
        float padL = st.paddingLeft.resolve(box.w, vw, vh);
        float padR = st.paddingRight.resolve(box.w, vw, vh);
        if (std::isnan(padL)) padL = 0.0f;
        if (std::isnan(padR)) padR = 0.0f;

        auto findAttr = [&](std::initializer_list<const char *> keys) -> const std::string * {
            for (const char *k : keys) {
                if (auto it = node->attrs.find(k); it != node->attrs.end() && !it->second.empty()) {
                    return &it->second;
                }
            }
            return nullptr;
        };
        auto pickAttrColor = [&](std::initializer_list<const char *> keys, ColorRGBA defCol) {
            if (const std::string *v = findAttr(keys)) return parseCssColor(*v);
            return defCol;
        };

        float thumbR = std::clamp(box.h * 0.34f, 5.0f, 9.0f);
        if (const std::string *hs = findAttr({"handleSize", "handle-size"})) {
            float v = std::strtof(hs->c_str(), nullptr);
            thumbR = (v <= 0.0f) ? 0.0f : std::clamp(v * 0.5f, 2.0f, box.h * 0.5f);
        }
        float trackH = std::clamp(box.h * 0.22f, 4.0f, 8.0f);
        if (const std::string *ts = findAttr({"trackSize", "track-size"})) {
            float v = std::strtof(ts->c_str(), nullptr);
            if (v > 0.0f) trackH = std::clamp(v, 2.0f, box.h);
        }

        const float ltx = padL + thumbR;
        const float tw = std::max(4.0f, box.w - padL - padR - thumbR * 2.0f);
        const float lty = (box.h - trackH) * 0.5f;
        const float lknobX = ltx + static_cast<float>(ratio) * tw;

        ColorRGBA trackCol = pickAttrColor({"backgroundColor", "background-color", "track-color", "trackColor"},
                                           ColorRGBA{1.0f, 1.0f, 1.0f, 0.25f});
        ColorRGBA activeCol = pickAttrColor({"activeColor", "active-color", "progress-color"},
                                            st.color.isVisible() ? st.color : ColorRGBA{0.93f, 0.22f, 0.24f, 1.0f});
        if (const std::string *dis = findAttr({"disabled"}); dis && (*dis == "true" || *dis == "1")) {
            activeCol = pickAttrColor({"disabledColor", "disabled-color"}, activeCol);
        }
        ColorRGBA thumbCol = pickAttrColor({"handleColor", "handle-color", "block-color", "thumb-color"},
                                           ColorRGBA{1.0f, 1.0f, 1.0f, 1.0f});

        const float trackRad = std::min(trackH * 0.5f, st.borderRadius > 0.0f ? st.borderRadius : trackH * 0.5f);
        const DisplayRadii4 trkRadii{trackRad, trackRad, trackRad, trackRad};
        if (trackCol.a > 0.002f) {
            DisplayCommand sc{};
            sc.kind = DisplayCmdKind::SolidRoundedRect;
            sc.x = nx + ltx;
            sc.y = ny + lty;
            sc.lx = ltx;
            sc.ly = lty;
            sc.w = tw;
            sc.h = trackH;
            sc.color = trackCol;
            sc.effOpacity = effOpacity;
            sc.radii = trkRadii;
            out.commands.push_back(sc);
        }
        const float fillW = std::max(0.0f, lknobX - ltx);
        if (fillW > 0.5f && activeCol.a > 0.002f) {
            DisplayCommand sc{};
            sc.kind = DisplayCmdKind::SolidRoundedRect;
            sc.x = nx + ltx;
            sc.y = ny + lty;
            sc.lx = ltx;
            sc.ly = lty;
            sc.w = fillW;
            sc.h = trackH;
            sc.color = activeCol;
            sc.effOpacity = effOpacity;
            sc.radii = trkRadii;
            out.commands.push_back(sc);
        }
        if (thumbR > 0.5f && thumbCol.a > 0.002f) {
            DisplayCommand sc{};
            sc.kind = DisplayCmdKind::SolidRoundedRect;
            sc.x = nx + lknobX - thumbR;
            sc.y = ny + box.h * 0.5f - thumbR;
            sc.lx = lknobX - thumbR;
            sc.ly = box.h * 0.5f - thumbR;
            sc.w = thumbR * 2.0f;
            sc.h = thumbR * 2.0f;
            sc.color = thumbCol;
            sc.effOpacity = effOpacity;
            sc.radii = DisplayRadii4{thumbR, thumbR, thumbR, thumbR};
            out.commands.push_back(sc);
        }
    } else if (node->tag == "richtext") {
        bool visible = true;
        if (!clipStack.empty()) {
            const ClipRect &cs = clipStack.back();
            if (nx + box.w < cs.x0 || nx > cs.x1 || ny + box.h < cs.y0 || ny > cs.y1) {
                visible = false;
            }
        }
        if (visible) {
            DisplayCommand rc{};
            rc.kind = DisplayCmdKind::RichText;
            rc.flags = useSubpixelText ? kDisplayFlagSubpixelText : 0;
            rc.node = node;
            rc.x = nx;
            rc.y = ny;
            rc.w = box.w;
            rc.h = box.h;
            rc.lx = 0.0f;
            rc.ly = 0.0f;
            rc.effOpacity = effOpacity;
            out.commands.push_back(rc);
        }
    } else if (node->tag == "#text" || node->tag == "text" ||
               node->tag == "input" || node->tag == "textarea") {
        const std::string *txtPtr = nullptr;
        ColorRGBA col = node->resolvedColor();
        if (node->tag == "input" || node->tag == "textarea") {
            auto itVal = node->attrs.find("value");
            if (itVal != node->attrs.end() && !itVal->second.empty()) {
                txtPtr = &itVal->second;
            } else {
                auto itPh = node->attrs.find("placeholder");
                if (itPh != node->attrs.end() && !itPh->second.empty()) {
                    txtPtr = &itPh->second;
                    col = ColorRGBA{0.52f, 0.53f, 0.56f, 1.0f};
                }
            }
        } else {
            const std::string &rt = node->resolvedText();
            if (!rt.empty()) txtPtr = &rt;
        }
        if (txtPtr && !txtPtr->empty()) {
            bool visible = true;
            if (!clipStack.empty()) {
                const ClipRect &cs = clipStack.back();
                if (nx + box.w < cs.x0 || nx > cs.x1 || ny + box.h < cs.y0 || ny > cs.y1) {
                    visible = false;
                }
            }
            if (visible) {
                DisplayCommand tc{};
                tc.kind = DisplayCmdKind::Text;
                tc.flags = useSubpixelText ? kDisplayFlagSubpixelText : 0;
                tc.node = node;
                tc.textPtr = txtPtr;
                tc.color = col;
                tc.x = nx;
                tc.y = ny;
                tc.w = box.w;
                tc.h = box.h;
                tc.lx = 0.0f;
                tc.ly = 0.0f;
                tc.effOpacity = effOpacity;
                out.commands.push_back(tc);
            }
        }
    }

    // Children
    if (node->tag != "text" && node->tag != "richtext") {
        const bool scrollable = node->isScrollable();
        const float childX = scrollable ? (nx - node->scrollX) : nx;
        const float childY = scrollable ? (ny - node->scrollY) : ny;

        const float scrollLx = scrollable ? std::round(-node->scrollX) : 0.0f;
        const float scrollLy = scrollable ? std::round(-node->scrollY) : 0.0f;
        const float childCtmX = nodeCtmX + scrollLx;
        const float childCtmY = nodeCtmY + scrollLy;

        if (scrollable) {
            DisplayCommand sc{};
            sc.kind = DisplayCmdKind::PushTransform;
            sc.lx = scrollLx;
            sc.ly = scrollLy;
            out.commands.push_back(sc);
        }

        if (isStackingRoot && (node->minSubtreeZ < 0 || node->maxSubtreeZ > 0)) {
            std::vector<StackingLayer> negLayers;
            std::vector<StackingLayer> posLayers;
            int orderCounter = 0;
            collectStackingLayers(node, childX, childY, effOpacity, params.fixedOriginY,
                                  ClipRect{}, false, selfMoving,
                                  orderCounter, negLayers, posLayers);

            auto cmpLayer = [](const StackingLayer &a, const StackingLayer &b) {
                if (a.node->style.zIndex != b.node->style.zIndex) {
                    return a.node->style.zIndex < b.node->style.zIndex;
                }
                return a.order < b.order;
            };

            auto paintLayers = [&](std::vector<StackingLayer> &layers) {
                if (layers.empty()) return;
                std::sort(layers.begin(), layers.end(), cmpLayer);
                for (const auto &ly : layers) {
                    bool pushedExtraClip = false;
                    if (ly.hasAncestorClip && !isViewportFixedNode(ly.node)) {
                        DisplayCommand ec{};
                        ec.kind = DisplayCmdKind::PushClip;
                        ec.flags = kDisplayFlagRectOnlyClip;
                        ec.x = ly.clip.x0;
                        ec.y = ly.clip.y0;
                        ec.w = std::max(0.0f, ly.clip.x1 - ly.clip.x0);
                        ec.h = std::max(0.0f, ly.clip.y1 - ly.clip.y0);
                        ec.lx = ec.x - childCtmX;
                        ec.ly = ec.y - childCtmY;
                        out.commands.push_back(ec);
                        clipStack.push_back(ly.clip);
                        pushedExtraClip = true;
                    }
                    recordNode(ly.node, ly.parentX, ly.parentY, childCtmX, childCtmY, ly.parentOpacity,
                               params, clipStack, /*isStackingRoot=*/true, ly.inMovingSubtree, out);
                    if (pushedExtraClip) {
                        clipStack.pop_back();
                        DisplayCommand pc{};
                        pc.kind = DisplayCmdKind::PopClip;
                        out.commands.push_back(pc);
                    }
                }
            };

            paintLayers(negLayers);
            for (DomNode *ch : node->children) {
                if (!ch || ch->style.zIndex != 0) continue;
                if (ch->tag == "#text" && node->children.size() > 1 && ch->isWhitespaceOnlyText()) {
                    continue;
                }
                recordNode(ch, childX, childY, childCtmX, childCtmY, effOpacity, params, clipStack,
                           /*isStackingRoot=*/false, selfMoving, out);
            }
            paintLayers(posLayers);
        } else {
            for (DomNode *ch : node->children) {
                if (!ch || (!isStackingRoot && ch->style.zIndex != 0)) continue;
                if (ch->tag == "#text" && node->children.size() > 1 && ch->isWhitespaceOnlyText()) {
                    continue;
                }
                recordNode(ch, childX, childY, childCtmX, childCtmY, effOpacity, params, clipStack,
                           /*isStackingRoot=*/false, selfMoving, out);
            }
        }

        if (scrollable) {
            DisplayCommand sc{};
            sc.kind = DisplayCmdKind::PopTransform;
            out.commands.push_back(sc);
        }

        // Scrollbar thumb for vertical & horizontal scrollers
        if (!zeroBox && scrollable && !node->isSliderCarousel()) {
            auto itSb = node->attrs.find("show-scrollbar");
            if (itSb == node->attrs.end()) itSb = node->attrs.find("showScrollbar");
            const bool showBar = (itSb == node->attrs.end() || itSb->second != "false");
            if (showBar && node->isHorizontalScroller() && node->layout.contentW > box.w + 4.0f) {
                const float ratio = box.w / node->layout.contentW;
                const float thumbW = std::max(28.0f, box.w * ratio);
                const float maxScroll = node->layout.contentW - box.w;
                const float thumbX = (maxScroll > 0.0f) ? (node->scrollX / maxScroll) * (box.w - thumbW) : 0.0f;
                DisplayCommand sb{};
                sb.kind = DisplayCmdKind::SolidRoundedRect;
                sb.x = nx + thumbX + 6.0f;
                sb.y = ny + box.h - 5.0f;
                sb.lx = thumbX + 6.0f;
                sb.ly = box.h - 5.0f;
                sb.w = std::max(12.0f, thumbW - 12.0f);
                sb.h = 3.0f;
                sb.radii = DisplayRadii4{1.5f, 1.5f, 1.5f, 1.5f};
                sb.color = ColorRGBA{0.58f, 0.60f, 0.65f, 0.50f};
                sb.effOpacity = effOpacity;
                out.commands.push_back(sb);
            } else if (showBar && !node->isHorizontalScroller() && node->layout.contentH > box.h + 4.0f) {
                const float ratio = box.h / node->layout.contentH;
                const float thumbH = std::max(18.0f, box.h * ratio);
                const float maxScroll = node->layout.contentH - box.h;
                const float thumbY = (maxScroll > 0.0f) ? (node->scrollY / maxScroll) * (box.h - thumbH) : 0.0f;
                DisplayCommand sb{};
                sb.kind = DisplayCmdKind::SolidRoundedRect;
                sb.x = nx + box.w - 4.0f;
                sb.y = ny + thumbY + 2.0f;
                sb.lx = box.w - 4.0f;
                sb.ly = thumbY + 2.0f;
                sb.w = 2.5f;
                sb.h = std::max(8.0f, thumbH - 4.0f);
                sb.radii = DisplayRadii4{1.25f, 1.25f, 1.25f, 1.25f};
                sb.color = ColorRGBA{0.55f, 0.56f, 0.60f, 0.45f};
                sb.effOpacity = effOpacity;
                out.commands.push_back(sb);
            }
        }
    }

    if (doClip) {
        clipStack.pop_back();
        DisplayCommand pc{};
        pc.kind = DisplayCmdKind::PopClip;
        out.commands.push_back(pc);
    }

    // Borders
    ColorRGBA borderCol = st.borderColor;
    if (actT > 0.0f && st.hasActiveBorderColor) {
        borderCol.r += (st.activeBorderColor.r - borderCol.r) * actT;
        borderCol.g += (st.activeBorderColor.g - borderCol.g) * actT;
        borderCol.b += (st.activeBorderColor.b - borderCol.b) * actT;
        borderCol.a += (st.activeBorderColor.a - borderCol.a) * actT;
    }
    if (!zeroBox && !hideSelf && borderCol.isVisible()) {
        const float bw = std::max({st.borderTopWidth, st.borderRightWidth, st.borderBottomWidth, st.borderLeftWidth});
        if (bw > 0.1f) {
            DisplayCommand bdc{};
            bdc.kind = DisplayCmdKind::BorderBox;
            bdc.node = node;
            bdc.x = nx;
            bdc.y = ny;
            bdc.w = box.w;
            bdc.h = box.h;
            bdc.lx = 0.0f;
            bdc.ly = 0.0f;
            bdc.radii = radii4;
            bdc.color = borderCol;
            bdc.effOpacity = effOpacity;
            out.commands.push_back(bdc);
        }
    }

    if (useGroupOpacity) {
        DisplayCommand gc{};
        gc.kind = DisplayCmdKind::PopGroupOpacity;
        gc.effOpacity = nodeOpacity;
        out.commands.push_back(gc);
    }

    {
        DisplayCommand tc{};
        tc.kind = DisplayCmdKind::PopTransform;
        out.commands.push_back(tc);
    }
}

} // namespace

bool roundedContainerNeedsChildClip(DomNode *node, const DisplayRadii4 &r) {
    if (!node) return false;
    const float maxR = r.maxRadius();
    if (node->hasOverflowingChild) {
        return node->style.overflowHidden || maxR > 0.5f;
    }
    if (maxR <= 0.5f) {
        return false;
    }

    const float W = node->layout.w;
    const float H = node->layout.h;
    int budget = 24;

    auto checkChildren = [&](auto &self, DomNode *parent, float offX, float offY, int depth) -> bool {
        for (DomNode *cur : parent->children) {
            if (!cur || cur->style.displayNone || cur->tag == "#comment" || cur->style.opacity <= 0.002f) {
                continue;
            }
            if (isViewportFixedNode(cur)) {
                continue;
            }
            if (cur->tag == "#text" && cur->isWhitespaceOnlyText()) {
                continue;
            }
            if (--budget < 0 || styleHas2DTransform(cur->style)) {
                return true;
            }
            if (depth < 3 && isPaintlessFlexWrapper(cur) && !cur->hasOverflowingChild) {
                if (self(self, cur, offX + cur->layout.x, offY + cur->layout.y, depth + 1)) {
                    return true;
                }
                continue;
            }
            if (cur->layout.w <= 0.05f && cur->layout.h <= 0.05f && cur->children.empty()) {
                continue;
            }
            const float x0 = offX + cur->layout.x + std::min(0.0f, cur->visualMinX + 2.0f);
            const float y0 = offY + cur->layout.y + std::min(0.0f, cur->visualMinY + 2.0f);
            const float x1 = offX + cur->layout.x + std::max(cur->layout.w, cur->visualMaxX - 2.0f);
            const float y1 = offY + cur->layout.y + std::max(cur->layout.h, cur->visualMaxY - 2.0f);
            if (x0 < -0.05f || y0 < -0.05f || x1 > W + 0.05f || y1 > H + 0.05f) {
                return true;
            }
            if (cornerClipsPoint(x0, y0, r.tl) ||
                cornerClipsPoint(W - x1, y0, r.tr) ||
                cornerClipsPoint(W - x1, H - y1, r.br) ||
                cornerClipsPoint(x0, H - y1, r.bl)) {
                return true;
            }
        }
        return false;
    };

    return checkChildren(checkChildren, node, 0.0f, 0.0f, 0);
}

ImageFitMode resolveNodeImageFitMode(const DomNode *node, std::string *outLegacyResizeKey) {
    if (!node) {
        if (outLegacyResizeKey) *outLegacyResizeKey = "contain";
        return ImageFitMode::Contain;
    }
    const std::string *resizePtr = nullptr;
    if (auto it = node->attrs.find("resize"); it != node->attrs.end() && !it->second.empty()) {
        resizePtr = &it->second;
    } else if (auto it2 = node->attrs.find("mode"); it2 != node->attrs.end() && !it2->second.empty()) {
        resizePtr = &it2->second;
    }
    if (resizePtr) {
        if (outLegacyResizeKey) *outLegacyResizeKey = *resizePtr;
        if (*resizePtr == "cover" || *resizePtr == "aspectFill") return ImageFitMode::Cover;
        if (*resizePtr == "stretch" || *resizePtr == "scaleToFill") return ImageFitMode::Fill;
        return ImageFitMode::Contain;
    }
    if (node->style.objectFit == ObjectFit::Cover) {
        if (outLegacyResizeKey) *outLegacyResizeKey = "cover";
        return ImageFitMode::Cover;
    }
    if (node->style.objectFit == ObjectFit::Fill) {
        if (outLegacyResizeKey) *outLegacyResizeKey = "stretch";
        return ImageFitMode::Fill;
    }
    if (outLegacyResizeKey) *outLegacyResizeKey = "contain";
    return ImageFitMode::Contain;
}

void computeImageFitRect(ImageFitMode mode,
                         float boxW,
                         float boxH,
                         int imgW,
                         int imgH,
                         float &outDx,
                         float &outDy,
                         float &outDw,
                         float &outDh) {
    if (imgW <= 0 || imgH <= 0) {
        outDx = outDy = outDw = outDh = 0.0f;
        return;
    }
    float sx = boxW / static_cast<float>(imgW);
    float sy = boxH / static_cast<float>(imgH);
    outDx = 0.0f;
    outDy = 0.0f;
    if (mode == ImageFitMode::Cover) {
        float sc = std::max(sx, sy);
        outDw = static_cast<float>(imgW) * sc;
        outDh = static_cast<float>(imgH) * sc;
        outDx = (boxW - outDw) * 0.5f;
        outDy = (boxH - outDh) * 0.5f;
    } else if (mode == ImageFitMode::Contain) {
        float sc = std::min(sx, sy);
        outDw = static_cast<float>(imgW) * sc;
        outDh = static_cast<float>(imgH) * sc;
        outDx = (boxW - outDw) * 0.5f;
        outDy = (boxH - outDh) * 0.5f;
    } else {
        outDw = boxW;
        outDh = boxH;
    }
}

void recordDomDisplayList(DomNode *root, const DisplayListRecordParams &params, DisplayList &outList) {
    outList.clear();
    if (!root) return;
    std::vector<ClipRect> clipStack;
    if (params.hasRootClip) {
        clipStack.push_back(ClipRect{params.rootClipX0, params.rootClipY0, params.rootClipX1, params.rootClipY1});
    }
    recordNode(root, params.originX, params.originY, params.originX, params.originY, 1.0f, params, clipStack,
               /*isStackingRoot=*/true, /*inMovingSubtree=*/false, outList);
}

} // namespace openfalcon
