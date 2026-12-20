// SPDX-License-Identifier: MIT
#include "openfalcon/compat_audit.h"
#include "openfalcon/dom_node.h"
#include "openfalcon/font_manager.h"
#include "openfalcon/platform_config.h"
#include "openfalcon/richtext.h"
#include "openfalcon/text_breaker.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <sstream>
#include <unistd.h>
#include <unordered_map>

namespace openfalcon {

namespace {

std::atomic<uint64_t> g_layoutFontEpoch{1};

struct TextMetrics {
    float width = 0.0f;
    float height = 0.0f;
};

TextMetrics measureTextBlock(const std::string &text, const ComputedStyle &st, float maxWidth, cairo_t *cr) {
    TextMetrics tm;
    if (text.empty()) {
        return tm;
    }
    const float lineH = st.lineHeight > 0.0f
                            ? (st.lineHeight <= 4.0f ? st.fontSize * st.lineHeight : st.lineHeight)
                            : std::round(st.fontSize * 1.32f);
    const bool constrained = !std::isnan(maxWidth) && maxWidth > 1.0f;
    if (cr) {
        selectUiFontFace(cr, defaultUiFontFamily(),
                         st.fontItalic ? CAIRO_FONT_SLANT_ITALIC : CAIRO_FONT_SLANT_NORMAL,
                         st.fontWeight >= 600 ? CAIRO_FONT_WEIGHT_BOLD : CAIRO_FONT_WEIGHT_NORMAL);
        cairo_set_font_size(cr, st.fontSize);
    }
    WrappedTextResult wrapped = wrapPlainText(
        cr, text, constrained ? maxWidth : NAN,
        st.fontSize, st.fontWeight, st.fontItalic,
        st.maxLines, /*addEllipsis=*/false);
    tm.width = std::ceil(wrapped.maxLineWidth);
    tm.height = std::ceil(static_cast<float>(std::max(1, wrapped.totalLines)) * lineH);
    return tm;
}


float resolveOrZero(const CssLength &len, float parentPx, float vw, float vh) {
    float v = len.resolve(parentPx, vw, vh);
    return std::isnan(v) ? 0.0f : v;
}

float clampDim(float v, const CssLength &minL, const CssLength &maxL, float parentPx, float vw, float vh) {
    float mn = minL.resolve(parentPx, vw, vh);
    float mx = maxL.resolve(parentPx, vw, vh);
    if (!std::isnan(mx)) v = std::min(v, mx);
    if (!std::isnan(mn)) v = std::max(v, mn);
    return std::max(0.0f, v);
}

void measureIntrinsic(DomNode *node, float availW, float vw, float vh, cairo_t *cr,
                      float &outW, float &outH) {
    const ComputedStyle &st = node->style;
    if (st.displayNone || node->tag == "#comment") {
        outW = outH = 0.0f;
        return;
    }

    const float keyW = std::isnan(availW) ? -1.0f : (std::round(availW * 4.0f) * 0.25f);
    if (node->intrinsicDirty) {
        node->intrinsicCache[0].valid = false;
        node->intrinsicCache[1].valid = false;
        node->intrinsicDirty = false;
    } else {
        for (int s = 0; s < 2; ++s) {
            const IntrinsicCacheSlot &slot = node->intrinsicCache[s];
            if (slot.valid && std::fabs(slot.availWKey - keyW) < 0.05f) {
                outW = slot.outW;
                outH = slot.outH;
                return;
            }
        }
    }

    auto commitCache = [&](float w, float h) {
        outW = w;
        outH = h;
        int targetSlot = (!node->intrinsicCache[0].valid) ? 0 : 1;
        node->intrinsicCache[targetSlot] = IntrinsicCacheSlot{true, keyW, w, h};
    };

    float padL = resolveOrZero(st.paddingLeft, availW, vw, vh) + st.borderLeftWidth;
    float padR = resolveOrZero(st.paddingRight, availW, vw, vh) + st.borderRightWidth;
    float padT = resolveOrZero(st.paddingTop, availW, vw, vh) + st.borderTopWidth;
    float padB = resolveOrZero(st.paddingBottom, availW, vw, vh) + st.borderBottomWidth;

    float explicitW = st.width.resolve(availW, vw, vh);
    float explicitH = st.height.resolve(vh, vw, vh);
    float maxW = st.maxWidth.resolve(availW, vw, vh);
    float minW = st.minWidth.resolve(availW, vw, vh);
    float boundW = !std::isnan(explicitW) ? explicitW : availW;
    if (!std::isnan(maxW)) boundW = std::isnan(boundW) ? maxW : std::min(boundW, maxW);
    if (!std::isnan(minW) && !std::isnan(boundW)) boundW = std::max(boundW, minW);

    if (!std::isnan(explicitW) && !std::isnan(explicitH)) {
        float w = clampDim(explicitW, st.minWidth, st.maxWidth, availW, vw, vh);
        float h = clampDim(explicitH, st.minHeight, st.maxHeight, vh, vw, vh);
        commitCache(w, h);
        return;
    }

    if (node->tag == "#text" || node->tag == "text") {
        const std::string &txt = node->resolvedText();
        float maxTextW = !std::isnan(boundW) ? std::max(0.0f, boundW - padL - padR) : NAN;
        TextMetrics tm = measureTextBlock(txt, st, maxTextW, cr);
        float w = !std::isnan(explicitW) ? explicitW : (tm.width + padL + padR);
        float h = !std::isnan(explicitH) ? explicitH : (tm.height + padT + padB);
        w = clampDim(w, st.minWidth, st.maxWidth, availW, vw, vh);
        h = clampDim(h, st.minHeight, st.maxHeight, vh, vw, vh);
        commitCache(w, h);
        return;
    }

    if (node->tag == "richtext") {
        float maxTextW = !std::isnan(boundW) ? std::max(0.0f, boundW - padL - padR) : NAN;
        RichTextLayout rtl = computeRichTextLayout(node, maxTextW, vw, vh, 1.0f, cr);
        float w = !std::isnan(explicitW) ? explicitW : (rtl.width + padL + padR);
        float h = !std::isnan(explicitH) ? explicitH : (rtl.height + padT + padB);
        w = clampDim(w, st.minWidth, st.maxWidth, availW, vw, vh);
        h = clampDim(h, st.minHeight, st.maxHeight, vh, vw, vh);
        commitCache(w, h);
        return;
    }

    if (node->tag == "input" || node->tag == "textarea") {
        auto itVal = node->attrs.find("value");
        const std::string *txtPtr = (itVal != node->attrs.end() && !itVal->second.empty()) ? &itVal->second : nullptr;
        if (!txtPtr) {
            auto itPh = node->attrs.find("placeholder");
            if (itPh != node->attrs.end() && !itPh->second.empty()) txtPtr = &itPh->second;
        }
        static const std::string kSpace(" ");
        TextMetrics tm = measureTextBlock(txtPtr ? *txtPtr : kSpace, st, NAN, cr);
        float defW = !std::isnan(availW) ? availW : 200.0f;
        float defH = (node->tag == "textarea" ? st.fontSize * 2.8f : tm.height) + padT + padB + 8.0f;
        float w = clampDim(!std::isnan(explicitW) ? explicitW : defW, st.minWidth, st.maxWidth, availW, vw, vh);
        float h = clampDim(!std::isnan(explicitH) ? explicitH : defH, st.minHeight, st.maxHeight, vh, vw, vh);
        commitCache(w, h);
        return;
    }

    if (node->tag == "seekbar") {
        float defW = !std::isnan(availW) ? availW : 240.0f;
        float defH = 28.0f + padT + padB;
        float w = clampDim(!std::isnan(explicitW) ? explicitW : defW, st.minWidth, st.maxWidth, availW, vw, vh);
        float h = clampDim(!std::isnan(explicitH) ? explicitH : defH, st.minHeight, st.maxHeight, vh, vw, vh);
        commitCache(w, h);
        return;
    }

    if (isImageTag(node->tag)) {
        float defImgSize = 48.0f;
        if (node->tag == "qrcode") {
            defImgSize = 180.0f;
            for (const char *k : {"backgroundSize", "size", "qrSize"}) {
                auto itSz = node->attrs.find(k);
                if (itSz != node->attrs.end() && !itSz->second.empty()) {
                    float parsedSz = parseCssLength(itSz->second).resolve(availW, vw, vh);
                    if (!std::isnan(parsedSz) && parsedSz > 4.0f) {
                        defImgSize = parsedSz;
                        break;
                    }
                }
            }
        }
        auto itW = node->attrs.find("__natW");
        auto itH = node->attrs.find("__natH");
        float natW = (node->tag != "qrcode" && itW != node->attrs.end())
                         ? std::strtof(itW->second.c_str(), nullptr)
                         : defImgSize;
        float natH = (node->tag != "qrcode" && itH != node->attrs.end())
                         ? std::strtof(itH->second.c_str(), nullptr)
                         : defImgSize;
        if (natW <= 0) natW = defImgSize;
        if (natH <= 0) natH = defImgSize;
        float w = 0.0f, h = 0.0f;
        if (!std::isnan(explicitW)) {
            w = explicitW;
            h = explicitW * (natH / natW);
        } else if (!std::isnan(explicitH)) {
            h = explicitH;
            w = explicitH * (natW / natH);
        } else {
            w = natW + padL + padR;
            h = natH + padT + padB;
        }
        w = clampDim(w, st.minWidth, st.maxWidth, availW, vw, vh);
        h = clampDim(h, st.minHeight, st.maxHeight, vh, vw, vh);
        commitCache(w, h);
        return;
    }

    // Generic flex container intrinsic measurement
    float innerAvailW = !std::isnan(boundW) ? std::max(0.0f, boundW - padL - padR) : NAN;
    float cGap = std::max(0.0f, resolveOrZero(st.columnGap, innerAvailW, vw, vh));
    float rGap = std::max(0.0f, resolveOrZero(st.rowGap, vh, vw, vh));
    float sumMain = 0.0f;
    float maxCross = 0.0f;
    int colItemCount = 0;
    bool isRow = (st.flexDirection == FlexDir::Row) || node->isHorizontalScroller();

    struct RowMeasItem {
        DomNode *ch;
        float cw;
        float chH;
        float mh;
        float mv;
    };
    std::vector<RowMeasItem> rowItems;
    if (isRow) rowItems.reserve(node->children.size());

    for (DomNode *ch : node->children) {
        if (ch->style.displayNone || ch->tag == "#comment") continue;
        if (ch->style.position == PositionType::Absolute || ch->style.position == PositionType::Fixed) continue;
        if (ch->tag == "#text" && ch->isWhitespaceOnlyText()) continue;

        float ml = resolveOrZero(ch->style.marginLeft, innerAvailW, vw, vh);
        float mr = resolveOrZero(ch->style.marginRight, innerAvailW, vw, vh);
        float mt = resolveOrZero(ch->style.marginTop, innerAvailW, vw, vh);
        float mb = resolveOrZero(ch->style.marginBottom, innerAvailW, vw, vh);
        float childHintW = NAN;
        if (!isRow || st.flexWrap) {
            if (!std::isnan(innerAvailW)) {
                childHintW = clampDim(std::max(0.0f, innerAvailW - ml - mr),
                                      ch->style.minWidth, ch->style.maxWidth, innerAvailW, vw, vh);
            } else {
                childHintW = ch->style.maxWidth.resolve(innerAvailW, vw, vh);
            }
        } else {
            childHintW = ch->style.width.resolve(innerAvailW, vw, vh);
            if (std::isnan(childHintW)) {
                childHintW = ch->style.maxWidth.resolve(innerAvailW, vw, vh);
            } else {
                childHintW = clampDim(childHintW, ch->style.minWidth, ch->style.maxWidth, innerAvailW, vw, vh);
            }
        }

        float cw = 0.0f, chH = 0.0f;
        measureIntrinsic(ch, childHintW, vw, vh, cr, cw, chH);
        if (isRow) {
            sumMain += cw + ml + mr;
            maxCross = std::max(maxCross, chH + mt + mb);
            rowItems.push_back(RowMeasItem{ch, cw, chH, ml + mr, mt + mb});
        } else {
            sumMain += chH + mt + mb;
            ++colItemCount;
            maxCross = std::max(maxCross, cw + ml + mr);
        }
    }

    if (isRow && !st.flexWrap && rowItems.size() > 1) {
        sumMain += static_cast<float>(rowItems.size() - 1) * cGap;
    } else if (!isRow && colItemCount > 1) {
        sumMain += static_cast<float>(colItemCount - 1) * rGap;
    }

    // If a row container wraps across multiple lines, compute wrapped multi-line width & height!
    if (isRow && st.flexWrap && !std::isnan(innerAvailW) && !rowItems.empty()) {
        float maxLineMain = 0.0f;
        float totalCross = 0.0f;
        float curLineMain = 0.0f;
        float curLineCross = 0.0f;
        bool firstInLine = true;
        int lineCount = 1;
        for (const auto &ri : rowItems) {
            float itemMain = ri.cw + ri.mh;
            float itemCross = ri.chH + ri.mv;
            float gapNeed = firstInLine ? 0.0f : cGap;
            if (!firstInLine && curLineMain + gapNeed + itemMain > innerAvailW + 0.5f) {
                maxLineMain = std::max(maxLineMain, curLineMain);
                totalCross += curLineCross;
                ++lineCount;
                curLineMain = itemMain;
                curLineCross = itemCross;
                firstInLine = false;
            } else {
                curLineMain += gapNeed + itemMain;
                curLineCross = std::max(curLineCross, itemCross);
                firstInLine = false;
            }
        }
        maxLineMain = std::max(maxLineMain, curLineMain);
        totalCross += curLineCross + (lineCount > 1 ? static_cast<float>(lineCount - 1) * rGap : 0.0f);
        sumMain = maxLineMain;
        maxCross = totalCross;
    }

    // If a non-scrolling single-line row overflows innerAvailW, flexShrink narrows children and wraps text taller!
    if (isRow && !st.flexWrap && !node->isHorizontalScroller() &&
        !std::isnan(innerAvailW) && sumMain > innerAvailW + 0.5f) {
        float freeMain = innerAvailW - sumMain;
        float sumWeightedShrink = 0.0f;
        for (const auto &ri : rowItems) {
            sumWeightedShrink += ri.ch->style.flexShrink * std::max(1.0f, ri.cw);
        }
        if (sumWeightedShrink > 0.0f) {
            maxCross = 0.0f;
            float newSumMain = (rowItems.size() > 1) ? static_cast<float>(rowItems.size() - 1) * cGap : 0.0f;
            for (auto &ri : rowItems) {
                if (ri.ch->style.flexShrink > 0.0f) {
                    float ratio = (ri.ch->style.flexShrink * std::max(1.0f, ri.cw)) / sumWeightedShrink;
                    float shrunkW = std::max(0.0f, ri.cw + freeMain * ratio);
                    shrunkW = clampDim(shrunkW, ri.ch->style.minWidth, ri.ch->style.maxWidth, innerAvailW, vw, vh);
                    if (ri.ch->style.height.isAuto() && std::fabs(shrunkW - ri.cw) > 0.5f) {
                        float dummyW = 0.0f, newH = 0.0f;
                        measureIntrinsic(ri.ch, shrunkW, vw, vh, cr, dummyW, newH);
                        ri.chH = clampDim(newH, ri.ch->style.minHeight, ri.ch->style.maxHeight, vh, vw, vh);
                    }
                    ri.cw = shrunkW;
                }
                newSumMain += ri.cw + ri.mh;
                maxCross = std::max(maxCross, ri.chH + ri.mv);
            }
            sumMain = newSumMain;
        }
    }

    float autoW = (isRow ? sumMain : maxCross) + padL + padR;
    float autoH = (isRow ? maxCross : sumMain) + padT + padB;
    float w = !std::isnan(explicitW) ? explicitW : autoW;
    float h = !std::isnan(explicitH) ? explicitH : autoH;
    w = clampDim(w, st.minWidth, st.maxWidth, availW, vw, vh);
    h = clampDim(h, st.minHeight, st.maxHeight, vh, vw, vh);
    commitCache(w, h);
}

struct FlexItem {
    DomNode *node = nullptr;
    float marginMainStart = 0.0f;
    float marginMainEnd = 0.0f;
    float marginCrossStart = 0.0f;
    float marginCrossEnd = 0.0f;
    float baseMain = 0.0f;
    float finalMain = 0.0f;
    float autoCross = 0.0f;
    float finalCross = 0.0f;
    bool crossIsAuto = false;
};

struct FlexLine {
    std::vector<FlexItem> items;
    float sumOuterBaseMain = 0.0f;
    float crossSize = 0.0f;
};

bool hasScrollableDescendantOrSelf(const DomNode *n) {
    if (!n || n->style.displayNone || n->tag == "#comment" || n->tag == "#text") return false;
    if (n->isScrollable() && !n->isSliderCarousel()) return true;
    for (const DomNode *ch : n->children) {
        if (ch && ch->style.position == PositionType::Relative && hasScrollableDescendantOrSelf(ch)) {
            return true;
        }
    }
    return false;
}

void layoutSubtree(DomNode *node, float x, float y, float w, float h,
                   float vw, float vh, cairo_t *cr) {
    const ComputedStyle &st = node->style;
    const float resolvedW = std::max(0.0f, w);
    const float resolvedH = std::max(0.0f, h);
    const float tx = resolveOrZero(st.translateX, resolvedW, vw, vh);
    const float ty = resolveOrZero(st.translateY, resolvedH, vw, vh);
    if (!node->subtreeLayoutDirty &&
        node->layoutValid &&
        std::fabs(w - node->lastLayoutW) < 0.05f &&
        std::fabs(h - node->lastLayoutH) < 0.05f &&
        std::fabs(vw - node->lastLayoutVw) < 0.05f &&
        std::fabs(vh - node->lastLayoutVh) < 0.05f) {
        node->layout.x = x + tx;
        node->layout.y = y + ty;
        return;
    }

    if (std::fabs(w - node->lastLayoutW) >= 0.5f || std::fabs(h - node->lastLayoutH) >= 0.5f) {
        node->hasAnimatedPosition = false;
    }

    node->layout.x = x + tx;
    node->layout.y = y + ty;
    node->layout.w = resolvedW;
    node->layout.h = resolvedH;

    if (st.displayNone || node->tag == "#comment") {
        node->layout.w = 0.0f;
        node->layout.h = 0.0f;
        node->layout.contentW = 0.0f;
        node->layout.contentH = 0.0f;
        node->hasFixedDescendant = false;
        node->hasImageDescendant = false;
        node->minSubtreeZ = node->maxSubtreeZ = 0;
        node->visualMinX = node->visualMinY = node->visualMaxX = node->visualMaxY = 0.0f;
        node->lastLayoutW = w;
        node->lastLayoutH = h;
        node->lastLayoutVw = vw;
        node->lastLayoutVh = vh;
        node->layoutValid = true;
        node->subtreeLayoutDirty = false;
        return;
    }

    float padL = resolveOrZero(st.paddingLeft, w, vw, vh) + st.borderLeftWidth;
    float padR = resolveOrZero(st.paddingRight, w, vw, vh) + st.borderRightWidth;
    float padT = resolveOrZero(st.paddingTop, w, vw, vh) + st.borderTopWidth;
    float padB = resolveOrZero(st.paddingBottom, w, vw, vh) + st.borderBottomWidth;

    float innerW = std::max(0.0f, w - padL - padR);
    float innerH = std::max(0.0f, h - padT - padB);

    bool isRow = (st.flexDirection == FlexDir::Row) || node->isHorizontalScroller();
    float containerMain = isRow ? innerW : innerH;
    float containerCross = isRow ? innerH : innerW;
    // Scrollable containers allow unbounded main-axis accumulation along scroll axis!
    bool unboundedMain = node->isScrollable();

    std::vector<FlexItem> allItems;
    std::vector<DomNode *> absChildren;
    bool richTextHasImg = false;

    if (node->tag == "richtext") {
        auto markRichTextChildrenClean = [&](auto &self, DomNode *cur) -> void {
            for (DomNode *ch : cur->children) {
                if (!ch) continue;
                if (isImageTag(ch->tag)) richTextHasImg = true;
                ch->layout = LayoutBox{};
                ch->hasFixedDescendant = false;
                ch->hasImageDescendant = isImageTag(ch->tag);
                ch->minSubtreeZ = ch->maxSubtreeZ = 0;
                ch->visualMinX = ch->visualMinY = ch->visualMaxX = ch->visualMaxY = 0.0f;
                ch->subtreeLayoutDirty = false;
                self(self, ch);
            }
        };
        markRichTextChildrenClean(markRichTextChildrenClean, node);
    } else {
        allItems.reserve(node->children.size());

        for (DomNode *ch : node->children) {
        if (ch->style.displayNone || ch->tag == "#comment") {
            ch->layout = LayoutBox{};
            ch->hasFixedDescendant = false;
            ch->hasImageDescendant = false;
            ch->minSubtreeZ = ch->maxSubtreeZ = 0;
            ch->visualMinX = ch->visualMinY = ch->visualMaxX = ch->visualMaxY = 0.0f;
            ch->subtreeLayoutDirty = false;
            continue;
        }
        if (ch->tag == "#text" && ch->isWhitespaceOnlyText()) {
            ch->layout = LayoutBox{};
            ch->hasFixedDescendant = false;
            ch->hasImageDescendant = false;
            ch->minSubtreeZ = ch->maxSubtreeZ = 0;
            ch->visualMinX = ch->visualMinY = ch->visualMaxX = ch->visualMaxY = 0.0f;
            ch->subtreeLayoutDirty = false;
            continue;
        }
        if (ch->style.position == PositionType::Absolute || ch->style.position == PositionType::Fixed ||
            ch->tag == "indicator") {
            absChildren.push_back(ch);
            continue;
        }

        const ComputedStyle &cs = ch->style;
        FlexItem item;
        item.node = ch;
        float ml = resolveOrZero(cs.marginLeft, innerW, vw, vh);
        float mr = resolveOrZero(cs.marginRight, innerW, vw, vh);
        float mt = resolveOrZero(cs.marginTop, innerW, vw, vh);
        float mb = resolveOrZero(cs.marginBottom, innerW, vw, vh);

        item.marginMainStart = isRow ? ml : mt;
        item.marginMainEnd = isRow ? mr : mb;
        item.marginCrossStart = isRow ? mt : ml;
        item.marginCrossEnd = isRow ? mb : mr;

        float cw = cs.width.resolve(innerW, vw, vh);
        float chH = cs.height.resolve(innerH, vw, vh);
        float basis = (unboundedMain && cs.flexBasisFromFlexShorthand &&
                       (isRow ? cs.width.isAuto() : cs.height.isAuto()))
                          ? NAN
                          : cs.flexBasis.resolve(containerMain, vw, vh);

        // Measure intrinsic dimensions ONLY when main or cross axis actually needs auto measurement
        float intrW = 0.0f, intrH = 0.0f;
        bool needMainIntr = std::isnan(basis) && std::isnan(isRow ? cw : chH);
        bool needCrossIntr = std::isnan(isRow ? chH : cw);
        if (needMainIntr || needCrossIntr) {
            float hintW = !std::isnan(cw) ? cw
                        : (isRow
                           ? (st.flexWrap && !unboundedMain ? innerW : NAN)
                           : std::max(0.0f, innerW - ml - mr));
            if (!std::isnan(hintW)) {
                hintW = clampDim(hintW, cs.minWidth, cs.maxWidth, innerW, vw, vh);
            } else {
                hintW = cs.maxWidth.resolve(innerW, vw, vh);
            }
            measureIntrinsic(ch, hintW, vw, vh, cr, intrW, intrH);
        }

        if (isRow) {
            float defMain = (node->isSliderCarousel() && innerW > 0.0f) ? innerW : intrW;
            item.baseMain = !std::isnan(basis) ? basis : (!std::isnan(cw) ? cw : defMain);
            item.baseMain = clampDim(item.baseMain, cs.minWidth, cs.maxWidth, innerW, vw, vh);
            item.crossIsAuto = std::isnan(chH);
            item.autoCross = !std::isnan(chH) ? chH : intrH;
            item.autoCross = clampDim(item.autoCross, cs.minHeight, cs.maxHeight, innerH, vw, vh);
        } else {
            float defMain = (node->isSliderCarousel() && innerH > 0.0f) ? innerH : intrH;
            item.baseMain = !std::isnan(basis) ? basis : (!std::isnan(chH) ? chH : defMain);
            item.baseMain = clampDim(item.baseMain, cs.minHeight, cs.maxHeight, innerH, vw, vh);
            item.crossIsAuto = std::isnan(cw);
            item.autoCross = !std::isnan(cw) ? cw : intrW;
            item.autoCross = clampDim(item.autoCross, cs.minWidth, cs.maxWidth, innerW, vw, vh);
        }
        item.finalMain = item.baseMain;
        item.finalCross = item.autoCross;
        allItems.push_back(item);
        }
    }

    // Page root container stretches single auto-sized root component to full viewport height (matches NWindow)
    if (node->parent == nullptr && !isRow && !unboundedMain && allItems.size() == 1 && innerH > 0.0f) {
        auto &only = allItems[0];
        const ComputedStyle &cs = only.node->style;
        if (cs.height.isAuto() && cs.flexBasis.isAuto() && cs.flexGrow == 0.0f) {
            float availFill = std::max(0.0f, innerH - only.marginMainStart - only.marginMainEnd);
            if (availFill > only.baseMain) {
                float stretched = clampDim(availFill, cs.minHeight, cs.maxHeight, innerH, vw, vh);
                only.baseMain = stretched;
                only.finalMain = stretched;
            }
        }
    }

    float cGapCss = std::max(0.0f, resolveOrZero(st.columnGap, innerW, vw, vh));
    float rGapCss = std::max(0.0f, resolveOrZero(st.rowGap, innerH, vw, vh));
    float mainGapCss = isRow ? cGapCss : rGapCss;
    float crossGapCss = isRow ? rGapCss : cGapCss;

    // Partition into flex lines
    std::vector<FlexLine> lines;
    if (!allItems.empty()) {
        lines.emplace_back();
        for (const auto &it : allItems) {
            float outer = it.baseMain + it.marginMainStart + it.marginMainEnd;
            float itemGap = lines.back().items.empty() ? 0.0f : mainGapCss;
            if (st.flexWrap && !lines.back().items.empty() &&
                (lines.back().sumOuterBaseMain + itemGap + outer > containerMain + 0.5f)) {
                lines.emplace_back();
                itemGap = 0.0f;
            }
            lines.back().items.push_back(it);
            lines.back().sumOuterBaseMain += itemGap + outer;
        }
    }

    // Resolve main-axis flexGrow / flexShrink and cross-axis line heights
    for (auto &line : lines) {
        float freeMain = containerMain - line.sumOuterBaseMain;
        if (!unboundedMain && freeMain > 0.01f) {
            float sumGrow = 0.0f;
            for (const auto &it : line.items) sumGrow += it.node->style.flexGrow;
            if (sumGrow > 0.0f) {
                for (auto &it : line.items) {
                    if (it.node->style.flexGrow > 0.0f) {
                        it.finalMain = it.baseMain + freeMain * (it.node->style.flexGrow / sumGrow);
                    }
                }
            }
        } else if (!unboundedMain && freeMain < -0.01f) {
            // Match Yoga defaults: in scrollers, or in column containers unless flexShrink/flexGrow is explicit
            // (or the item is / wraps a scrollable viewport that must shrink to its parent constraint),
            // do not shrink auto-sized text/rows vertically and clip lines.
            auto effShrink = [&](const FlexItem &it) -> float {
                const ComputedStyle &cs = it.node->style;
                if (node->isScrollable() && !cs.flexShrinkExplicit) return 0.0f;
                if (!isRow && !cs.flexShrinkExplicit && cs.flexGrow <= 0.0f &&
                    !hasScrollableDescendantOrSelf(it.node)) {
                    return 0.0f;
                }
                return cs.flexShrink;
            };
            float sumWeightedShrink = 0.0f;
            for (const auto &it : line.items) {
                sumWeightedShrink += effShrink(it) * std::max(1.0f, it.baseMain);
            }
            if (sumWeightedShrink > 0.0f) {
                for (auto &it : line.items) {
                    float sh = effShrink(it);
                    float ratio = (sh * std::max(1.0f, it.baseMain)) / sumWeightedShrink;
                    it.finalMain = std::max(0.0f, it.baseMain + freeMain * ratio);
                }
            }
        }

        // Re-clamp main dimensions & recompute cross size if row item width changed (e.g. text wrap!)
        float maxLineCross = 0.0f;
        for (auto &it : line.items) {
            const ComputedStyle &cs = it.node->style;
            if (isRow) {
                it.finalMain = clampDim(it.finalMain, cs.minWidth, cs.maxWidth, innerW, vw, vh);
                if (it.crossIsAuto && std::fabs(it.finalMain - it.baseMain) > 0.5f) {
                    float dummyW = 0.0f, newH = 0.0f;
                    measureIntrinsic(it.node, it.finalMain, vw, vh, cr, dummyW, newH);
                    it.autoCross = clampDim(newH, cs.minHeight, cs.maxHeight, innerH, vw, vh);
                }
            } else {
                it.finalMain = clampDim(it.finalMain, cs.minHeight, cs.maxHeight, innerH, vw, vh);
            }
            maxLineCross = std::max(maxLineCross, it.autoCross + it.marginCrossStart + it.marginCrossEnd);
        }
        line.crossSize = (lines.size() == 1 && containerCross > 0.0f) ? containerCross : maxLineCross;
    }

    // Place flex items and recurse
    float crossCursor = 0.0f;
    float maxRight = padL;
    float maxBottom = padT;

    for (size_t li = 0; li < lines.size(); ++li) {
        auto &line = lines[li];
        size_t n = line.items.size();
        float usedMain = (n > 1) ? static_cast<float>(n - 1) * mainGapCss : 0.0f;
        for (const auto &it : line.items) {
            usedMain += it.finalMain + it.marginMainStart + it.marginMainEnd;
        }
        float remMain = unboundedMain ? 0.0f : std::max(0.0f, containerMain - usedMain);
        float mainStart = 0.0f;
        float gapMain = 0.0f;

        switch (st.justifyContent) {
            case Justify::Center:
                mainStart = remMain * 0.5f;
                break;
            case Justify::FlexEnd:
                mainStart = remMain;
                break;
            case Justify::SpaceBetween:
                if (n > 1) gapMain = remMain / static_cast<float>(n - 1);
                break;
            case Justify::SpaceAround:
                if (n > 0) {
                    gapMain = remMain / static_cast<float>(n);
                    mainStart = gapMain * 0.5f;
                }
                break;
            case Justify::SpaceEvenly:
                if (n > 0) {
                    gapMain = remMain / static_cast<float>(n + 1);
                    mainStart = gapMain;
                }
                break;
            case Justify::FlexStart:
            default:
                break;
        }

        float mainCursor = mainStart;
        for (auto &it : line.items) {
            const ComputedStyle &cs = it.node->style;
            Align align = (cs.alignSelf != Align::Auto) ? cs.alignSelf : st.alignItems;

            float availItemCross = std::max(0.0f, line.crossSize - it.marginCrossStart - it.marginCrossEnd);
            if (align == Align::Stretch && it.crossIsAuto) {
                it.finalCross = isRow
                    ? clampDim(availItemCross, cs.minHeight, cs.maxHeight, innerH, vw, vh)
                    : clampDim(availItemCross, cs.minWidth, cs.maxWidth, innerW, vw, vh);
            } else {
                it.finalCross = it.autoCross;
            }

            float crossOffset = crossCursor + it.marginCrossStart;
            float extraCross = std::max(0.0f, availItemCross - it.finalCross);
            if (align == Align::Center) crossOffset += extraCross * 0.5f;
            else if (align == Align::FlexEnd) crossOffset += extraCross;

            float itemMainPos = mainCursor + it.marginMainStart;
            float childX = isRow ? (padL + itemMainPos) : (padL + crossOffset);
            float childY = isRow ? (padT + crossOffset) : (padT + itemMainPos);
            float childW = isRow ? it.finalMain : it.finalCross;
            float childH = isRow ? it.finalCross : it.finalMain;

            layoutSubtree(it.node, childX, childY, childW, childH, vw, vh, cr);

            const bool allowChildContentExpand =
                (!it.node->style.overflowHidden && !it.node->isScrollable()) ||
                (node->isScrollable() && !it.node->style.overflowExplicit && !it.node->isScrollable());
            float effChildW = allowChildContentExpand
                                  ? std::max(childW, it.node->layout.contentW)
                                  : childW;
            float effChildH = allowChildContentExpand
                                  ? std::max(childH, it.node->layout.contentH)
                                  : childH;
            maxRight = std::max(maxRight, childX + effChildW + (isRow ? it.marginMainEnd : it.marginCrossEnd));
            maxBottom = std::max(maxBottom, childY + effChildH + (isRow ? it.marginCrossEnd : it.marginMainEnd));

            mainCursor += it.marginMainStart + it.finalMain + it.marginMainEnd + gapMain + mainGapCss;
        }
        crossCursor += line.crossSize;
        if (li + 1 < lines.size()) crossCursor += crossGapCss;
    }

    // Place Absolute & Fixed children
    for (DomNode *ch : absChildren) {
        const ComputedStyle &cs = ch->style;
        bool isFixed = isViewportFixedNode(ch);
        float refW = isFixed ? vw : (w - st.borderLeftWidth - st.borderRightWidth);
        float refH = isFixed ? vh : (h - st.borderTopWidth - st.borderBottomWidth);
        float baseX = isFixed ? 0.0f : st.borderLeftWidth;
        float baseY = isFixed ? 0.0f : st.borderTopWidth;

        float l = cs.left.resolve(refW, vw, vh);
        float r = cs.right.resolve(refW, vw, vh);
        float t = cs.top.resolve(refH, vw, vh);
        float b = cs.bottom.resolve(refH, vw, vh);

        float cw = cs.width.resolve(refW, vw, vh);
        float chH = cs.height.resolve(refH, vw, vh);

        float intrW = 0.0f, intrH = 0.0f;
        bool needW = std::isnan(cw) && (std::isnan(l) || std::isnan(r));
        bool needH = std::isnan(chH) && (std::isnan(t) || std::isnan(b));
        if (needW || needH) {
            const bool unconstrainedAbsRow =
                std::isnan(cw) && (std::isnan(l) || std::isnan(r)) &&
                cs.maxWidth.isAuto() &&
                (cs.flexDirection == FlexDir::Row && !cs.flexWrap);
            float hintW = !std::isnan(cw) ? cw
                        : (!std::isnan(l) && !std::isnan(r) ? std::max(0.0f, refW - l - r)
                                                            : (unconstrainedAbsRow ? NAN : refW));
            measureIntrinsic(ch, hintW, vw, vh, cr, intrW, intrH);
        }

        if (std::isnan(cw)) {
            cw = (!std::isnan(l) && !std::isnan(r)) ? std::max(0.0f, refW - l - r) : intrW;
        }
        if (std::isnan(chH)) {
            chH = (!std::isnan(t) && !std::isnan(b)) ? std::max(0.0f, refH - t - b) : intrH;
        }
        cw = clampDim(cw, cs.minWidth, cs.maxWidth, refW, vw, vh);
        chH = clampDim(chH, cs.minHeight, cs.maxHeight, refH, vw, vh);

        float ml = resolveOrZero(cs.marginLeft, refW, vw, vh);
        float mr = resolveOrZero(cs.marginRight, refW, vw, vh);
        float mt = resolveOrZero(cs.marginTop, refH, vw, vh);
        float mb = resolveOrZero(cs.marginBottom, refH, vw, vh);

        // Yoga / CSS Flexbox §4.1 static position when both insets on an axis are 'auto':
        // align within the parent flex container's content box using justifyContent (main) and alignItems/alignSelf (cross).
        float staticX = baseX + (isFixed ? 0.0f : padL) + ml;
        float staticY = baseY + (isFixed ? 0.0f : padT) + mt;
        if (!isFixed) {
            const float availX = std::max(0.0f, innerW);
            const float availY = std::max(0.0f, innerH);
            const float outerW = cw + ml + mr;
            const float outerH = chH + mt + mb;
            const Align crossAlign = (cs.alignSelf != Align::Auto) ? cs.alignSelf : st.alignItems;

            auto justifyOffset = [&](float avail, float itemOuter) -> float {
                switch (st.justifyContent) {
                    case Justify::Center:
                    case Justify::SpaceAround:
                    case Justify::SpaceEvenly:
                        return (avail - itemOuter) * 0.5f;
                    case Justify::FlexEnd:
                        return avail - itemOuter;
                    case Justify::FlexStart:
                    case Justify::SpaceBetween:
                    default:
                        return 0.0f;
                }
            };
            auto alignOffset = [&](float avail, float itemOuter) -> float {
                switch (crossAlign) {
                    case Align::Center:
                        return (avail - itemOuter) * 0.5f;
                    case Align::FlexEnd:
                        return avail - itemOuter;
                    case Align::FlexStart:
                    case Align::Stretch:
                    case Align::Auto:
                    default:
                        return 0.0f;
                }
            };

            if (isRow) {
                staticX += justifyOffset(availX, outerW);
                staticY += alignOffset(availY, outerH);
            } else {
                staticX += alignOffset(availX, outerW);
                staticY += justifyOffset(availY, outerH);
            }
        }

        float cx = !std::isnan(l) ? (baseX + l + ml)
                 : (!std::isnan(r) ? (baseX + refW - r - mr - cw) : staticX);
        float cy = !std::isnan(t) ? (baseY + t + mt)
                 : (!std::isnan(b) ? (baseY + refH - b - mb - chH) : staticY);

        layoutSubtree(ch, cx, cy, cw, chH, vw, vh, cr);
    }

    node->layout.contentW = std::max(w, maxRight + padR);
    node->layout.contentH = std::max(h, maxBottom + padB);

    if (node->isSliderCarousel()) {
        if (node->isHorizontalScroller() && node->layout.w > 0.5f) {
            float maxX = std::max(0.0f, node->layout.contentW - node->layout.w);
            if (node->pendingSliderIndex >= 0) {
                node->scrollX = std::clamp(node->pendingSliderIndex * node->layout.w, 0.0f, maxX);
                node->pendingSliderIndex = -1;
            } else {
                node->scrollX = std::clamp(node->scrollX, 0.0f, maxX);
            }
            node->scrollY = 0.0f;
        } else if (!node->isHorizontalScroller() && node->layout.h > 0.5f) {
            float maxY = std::max(0.0f, node->layout.contentH - node->layout.h);
            if (node->pendingSliderIndex >= 0) {
                node->scrollY = std::clamp(node->pendingSliderIndex * node->layout.h, 0.0f, maxY);
                node->pendingSliderIndex = -1;
            } else {
                node->scrollY = std::clamp(node->scrollY, 0.0f, maxY);
            }
            node->scrollX = 0.0f;
        }
    }

    // Compute subtree visual bounding box (in node-local coords) & descendant flags for O(1) culling
    node->hasFixedDescendant = isViewportFixedNode(node);
    node->hasImageDescendant = (isImageTag(node->tag) || !st.backgroundImage.empty() || richTextHasImg);
    node->hasOverflowingChild = false;
    node->minSubtreeZ = 0;
    node->maxSubtreeZ = 0;
    float rawMinX = -2.0f;
    float rawMinY = -2.0f;
    float rawMaxX = node->layout.w + 2.0f;
    float rawMaxY = node->layout.h + 2.0f;
    const bool zeroAreaSelf = (node->layout.w <= 0.1f || node->layout.h <= 0.1f);
    const bool clipsChildren = node->isScrollable() ||
                               (st.overflowHidden && (!zeroAreaSelf || st.overflowExplicit));

    for (DomNode *ch : node->children) {
        if (ch->style.displayNone || ch->tag == "#comment") continue;
        if (ch->hasFixedDescendant) node->hasFixedDescendant = true;
        if (ch->hasImageDescendant) node->hasImageDescendant = true;
        if (ch->style.zIndex != 0) {
            node->minSubtreeZ = std::min(node->minSubtreeZ, ch->style.zIndex);
            node->maxSubtreeZ = std::max(node->maxSubtreeZ, ch->style.zIndex);
        } else {
            node->minSubtreeZ = std::min(node->minSubtreeZ, ch->minSubtreeZ);
            node->maxSubtreeZ = std::max(node->maxSubtreeZ, ch->maxSubtreeZ);
        }
        if (!isViewportFixedNode(ch) &&
            (ch->visualMaxX > ch->visualMinX) && (ch->visualMaxY > ch->visualMinY)) {
            const float cMinX = ch->layout.x + ch->visualMinX;
            const float cMinY = ch->layout.y + ch->visualMinY;
            const float cMaxX = ch->layout.x + ch->visualMaxX;
            const float cMaxY = ch->layout.y + ch->visualMaxY;
            if (!zeroAreaSelf &&
                (ch->layout.x < -0.5f || ch->layout.y < -0.5f ||
                 ch->layout.x + ch->layout.w > node->layout.w + 0.5f ||
                 ch->layout.y + ch->layout.h > node->layout.h + 0.5f ||
                 cMinX < -2.5f || cMinY < -2.5f ||
                 cMaxX > node->layout.w + 2.5f || cMaxY > node->layout.h + 2.5f)) {
                node->hasOverflowingChild = true;
            }
            if (!clipsChildren) {
                rawMinX = std::min(rawMinX, cMinX);
                rawMinY = std::min(rawMinY, cMinY);
                rawMaxX = std::max(rawMaxX, cMaxX);
                rawMaxY = std::max(rawMaxY, cMaxY);
            }
        }
    }

    float vMinX = rawMinX;
    float vMinY = rawMinY;
    float vMaxX = rawMaxX;
    float vMaxY = rawMaxY;
    if (styleHas2DTransform(st) && rawMaxX > rawMinX && rawMaxY > rawMinY) {
        float pivX = 0.0f, pivY = 0.0f;
        resolveTransformOrigin(st, node->layout.w, node->layout.h, vw, vh, pivX, pivY);
        const float cx[4] = {rawMinX, rawMaxX, rawMaxX, rawMinX};
        const float cy[4] = {rawMinY, rawMinY, rawMaxY, rawMaxY};
        float tMinX = 1e9f, tMinY = 1e9f, tMaxX = -1e9f, tMaxY = -1e9f;
        for (int k = 0; k < 4; ++k) {
            float tx = 0.0f, ty = 0.0f;
            transformLocalToParent2D(cx[k], cy[k], 0.0f, 0.0f, pivX, pivY,
                                     st.rotateDeg, st.scaleX, st.scaleY, tx, ty);
            tMinX = std::min(tMinX, tx);
            tMinY = std::min(tMinY, ty);
            tMaxX = std::max(tMaxX, tx);
            tMaxY = std::max(tMaxY, ty);
        }
        vMinX = tMinX - 1.0f;
        vMinY = tMinY - 1.0f;
        vMaxX = tMaxX + 1.0f;
        vMaxY = tMaxY + 1.0f;
    }

    node->visualMinX = vMinX;
    node->visualMinY = vMinY;
    node->visualMaxX = vMaxX;
    node->visualMaxY = vMaxY;
    node->lastLayoutW = w;
    node->lastLayoutH = h;
    node->lastLayoutVw = vw;
    node->lastLayoutVh = vh;
    node->layoutValid = true;
    node->subtreeLayoutDirty = false;
}

} // namespace

uint64_t layoutFontEpoch() {
    return g_layoutFontEpoch.load(std::memory_order_acquire);
}

void clearLayoutFontCaches() {
    g_layoutFontEpoch.fetch_add(1, std::memory_order_acq_rel);
}

const char *defaultUiFontFamily() {
    static std::mutex sFamMtx;
    static std::vector<std::unique_ptr<std::string>> sInterned;
    static uint64_t sCachedEpoch = 0;
    static const char *sCachedPtr = nullptr;

    const uint64_t curEpoch = g_layoutFontEpoch.load(std::memory_order_acquire);
    std::lock_guard<std::mutex> lk(sFamMtx);
    if (sCachedPtr && sCachedEpoch == curEpoch) {
        return sCachedPtr;
    }

    auto resolveNow = []() -> std::string {
        if (const char *env = std::getenv("OPENFALCON_FONT_FAMILY")) {
            if (*env) return env;
        }
        const std::string profFam = activeDeviceProfile().defaultFontFamily;
#if defined(OF_USE_FREETYPE_FONTS)
        if (!profFam.empty()) return profFam;
#else
        if (!profFam.empty() && profFam != "WenQuanYi Micro Hei") {
            return profFam;
        }
        struct FontCandidate {
            const char *path;
            const char *family;
        };
        static const FontCandidate kCandidates[] = {
            {"/usr/share/fonts/youdao/NotoSansSC-Regular.otf", "Noto Sans SC"},
            {"/usr/share/fonts/youdao/OPPOSans-R.ttf", "OPPOSans"},
            {"/usr/share/fonts/truetype/wqy/wqy-microhei.ttc", "WenQuanYi Micro Hei"},
            {"/usr/share/fonts/wenquanyi/wqy-microhei/wqy-microhei.ttc", "WenQuanYi Micro Hei"},
            {"/usr/share/fonts/wqy-microhei/wqy-microhei.ttc", "WenQuanYi Micro Hei"},
            {"/usr/share/fonts/opentype/noto/NotoSansCJK-Regular.ttc", "Noto Sans CJK SC"},
            {"/usr/share/fonts/noto-cjk/NotoSansCJK-Regular.ttc", "Noto Sans CJK SC"},
        };
        for (const auto &c : kCandidates) {
            if (access(c.path, R_OK) == 0) {
                return c.family;
            }
        }
        if (!profFam.empty()) return profFam;
#endif
        return "WenQuanYi Micro Hei";
    };

    std::string chosen = resolveNow();
    const char *interned = nullptr;
    for (const auto &p : sInterned) {
        if (*p == chosen) {
            interned = p->c_str();
            break;
        }
    }
    if (!interned) {
        sInterned.push_back(std::make_unique<std::string>(std::move(chosen)));
        interned = sInterned.back()->c_str();
    }
    sCachedPtr = interned;
    sCachedEpoch = curEpoch;
    return sCachedPtr;
}

void computeFlexLayout(DomNode *root, float viewportW, float viewportH, cairo_t *measureCr) {
    if (!root) return;
    layoutSubtree(root, 0.0f, 0.0f, viewportW, viewportH, viewportW, viewportH, measureCr);
}

} // namespace openfalcon
