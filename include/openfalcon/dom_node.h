// SPDX-License-Identifier: MIT
#pragma once

#include <algorithm>
#include <cairo/cairo.h>
#include <cmath>
#include <cstdint>
#include <map>
#include <memory>
#include <string>
#include <unistd.h>
#include <unordered_map>
#include <vector>

namespace openfalcon {

enum class UnitType : uint8_t {
    Auto = 0,
    Px,
    Percent,
    Vw,
    Vh,
    Rpx,
    Spx
};

struct CssLength {
    UnitType unit = UnitType::Auto;
    float value = 0.0f;

    bool isAuto() const { return unit == UnitType::Auto; }
    float resolve(float parent_px, float vw_px, float vh_px) const {
        switch (unit) {
            case UnitType::Px: return value;
            case UnitType::Percent: return parent_px * (value * 0.01f);
            case UnitType::Vw: return vw_px * (value * 0.01f);
            case UnitType::Vh: return vh_px * (value * 0.01f);
            case UnitType::Rpx: return vw_px * (value / 750.0f);
            case UnitType::Spx: return vh_px * (value / 240.0f);
            case UnitType::Auto:
            default: return NAN;
        }
    }
};

enum class FlexDir : uint8_t { Column = 0, Row = 1 };
enum class Justify : uint8_t { FlexStart = 0, Center, FlexEnd, SpaceBetween, SpaceAround, SpaceEvenly };
enum class Align : uint8_t { Auto = 0, Stretch, FlexStart, Center, FlexEnd };
enum class PositionType : uint8_t { Relative = 0, Absolute = 1, Fixed = 2 };
enum class TextAlign : uint8_t { Left = 0, Center = 1, Right = 2 };
enum class TextDecoration : uint8_t { None = 0, Underline = 1, LineThrough = 2 };
enum class ObjectFit : uint8_t { Unset = 0, Fill, Contain, Cover };

struct ColorRGBA {
    float r = 0.0f, g = 0.0f, b = 0.0f, a = 0.0f;
    bool isVisible() const { return a > 0.002f; }
};

struct GradientStop {
    float offset = 0.0f;
    ColorRGBA color{0, 0, 0, 0};
};

struct LinearGradient {
    bool active = false;
    float angleDeg = 180.0f;
    std::vector<GradientStop> stops;
};

struct ComputedStyle {
    bool displayNone = false;
    PositionType position = PositionType::Relative;
    FlexDir flexDirection = FlexDir::Column; // nvue default is column!
    bool flexWrap = false;
    float flexGrow = 0.0f;
    float flexShrink = 1.0f;
    bool flexShrinkExplicit = false;
    bool flexBasisFromFlexShorthand = false;
    CssLength flexBasis;

    Justify justifyContent = Justify::FlexStart;
    Align alignItems = Align::Stretch;
    Align alignSelf = Align::Auto;

    CssLength width, height;
    CssLength minWidth, minHeight;
    CssLength maxWidth, maxHeight;

    CssLength left, top, right, bottom;

    CssLength paddingTop{UnitType::Px, 0}, paddingRight{UnitType::Px, 0},
              paddingBottom{UnitType::Px, 0}, paddingLeft{UnitType::Px, 0};
    CssLength marginTop{UnitType::Px, 0}, marginRight{UnitType::Px, 0},
              marginBottom{UnitType::Px, 0}, marginLeft{UnitType::Px, 0};
    CssLength rowGap{UnitType::Px, 0}, columnGap{UnitType::Px, 0};

    float borderTopWidth = 0, borderRightWidth = 0, borderBottomWidth = 0, borderLeftWidth = 0;
    ColorRGBA borderColor{0, 0, 0, 0};
    float borderRadius = 0.0f;
    float borderRadiusTL = 0.0f;
    float borderRadiusTR = 0.0f;
    float borderRadiusBR = 0.0f;
    float borderRadiusBL = 0.0f;
    bool hasPerCornerRadius = false;

    ColorRGBA backgroundColor{0, 0, 0, 0};
    std::string backgroundImage;
    LinearGradient bgGradient;
    ColorRGBA color{0.96f, 0.96f, 0.97f, 1.0f}; // high-contrast light text default on pure-black UI
    bool hasExplicitColor = false;
    float opacity = 1.0f;
    int zIndex = 0;
    bool pointerEventsNone = false;
    bool visibilityHidden = false;
    bool overflowHidden = true;
    bool overflowExplicit = false;
    ObjectFit objectFit = ObjectFit::Unset;

    // :active pseudo-class overrides (Weex/Falcon compiled '<prop>:active' style entries)
    bool hasActiveStyle = false;
    bool hasActiveOpacity = false;
    bool hasActiveBgColor = false;
    bool hasActiveBorderColor = false;
    bool hasActiveColor = false;
    float activeOpacity = 1.0f;
    ColorRGBA activeBgColor{0, 0, 0, 0};
    ColorRGBA activeBorderColor{0, 0, 0, 0};
    ColorRGBA activeColor{0, 0, 0, 0};
    std::string activeBgImage;
    bool hasActiveScale = false;
    float activeScaleX = 1.0f;
    float activeScaleY = 1.0f;
    int transitionDurationMs = 0;

    float fontSize = 24.0f;
    int fontWeight = 400;
    bool fontItalic = false;
    TextAlign textAlign = TextAlign::Left;
    TextDecoration textDecoration = TextDecoration::None;
    bool hasExplicitFontSize = false;
    bool hasExplicitFontWeight = false;
    bool hasExplicitFontItalic = false;
    bool hasExplicitTextDecoration = false;
    bool textOverflowEllipsis = false;
    int maxLines = 0; // 0 = unlimited
    float lineHeight = 0.0f;
    float letterSpacing = 0.0f;

    CssLength translateX{UnitType::Px, 0.0f};
    CssLength translateY{UnitType::Px, 0.0f};
    float scaleX = 1.0f;
    float scaleY = 1.0f;
    float rotateDeg = 0.0f;
    CssLength transformOriginX{UnitType::Percent, 50.0f};
    CssLength transformOriginY{UnitType::Percent, 50.0f};
};

struct LayoutBox {
    float x = 0.0f;
    float y = 0.0f;
    float w = 0.0f;
    float h = 0.0f;
    float contentW = 0.0f;
    float contentH = 0.0f;
};

struct IntrinsicCacheSlot {
    bool valid = false;
    float availWKey = -99999.0f;
    float outW = 0.0f;
    float outH = 0.0f;
};

struct DomNode {
    int id = 0;
    std::string tag;
    std::string text; // for #text or <text>
    std::unordered_map<std::string, std::string> attrs;
    std::unordered_map<std::string, std::string> rawStyle;
    ComputedStyle style;
    LayoutBox layout;

    DomNode *parent = nullptr;
    std::vector<DomNode *> children;

    // Incremental layout & subtree visual bounds cache
    bool intrinsicDirty = true;
    bool subtreeLayoutDirty = true;
    bool layoutValid = false;
    bool textCacheValid = false;
    bool wsOnlyCacheValid = false;
    bool wsOnlyCached = true;
    bool hasFixedDescendant = false;
    bool hasImageDescendant = false;
    bool hasOverflowingChild = false;
    bool hasAnimatedPosition = false;
    float activeBlend = 0.0f;
    int minSubtreeZ = 0;
    int maxSubtreeZ = 0;
    IntrinsicCacheSlot intrinsicCache[2];
    float lastLayoutW = -1.0f;
    float lastLayoutH = -1.0f;
    float lastLayoutVw = -1.0f;
    float lastLayoutVh = -1.0f;
    float visualMinX = 0.0f;
    float visualMinY = 0.0f;
    float visualMaxX = 0.0f;
    float visualMaxY = 0.0f;
    mutable std::string cachedResolvedText;

    // Scroll state for <scroller> / <list> / <slider>
    float scrollX = 0.0f;
    float scrollY = 0.0f;
    int pendingSliderIndex = -1;
    float lastEmittedScrollX = -99999.0f;
    float lastEmittedScrollY = -99999.0f;
    bool hasEventClick = false;
    bool hasEventItemClick = false;
    bool hasEventLongPress = false;
    bool hasEventScroll = false;
    bool hasEventScrollStart = false;
    bool hasEventScrollEnd = false;
    bool hasEventScrollToLower = false;
    bool hasEventTouch = false;
    bool hasEventInput = false;
    bool hasEventChanging = false;
    bool hasEventDismiss = false;
    bool hasEventAppear = false;
    bool hasEventDisappear = false;
    bool hasEventLoad = false;
    bool hasEventError = false;
    bool hasEventLoadmore = false;
    bool isAppeared = false;
    float lastLoadmoreContentH = -1.0f;

    uint64_t notifiedImgHash = 0;
    int8_t notifiedImgState = 0; // 0 = none, 1 = load, -1 = error

    // Sprite-sequence playback state for <image-frame>
    std::vector<std::string> imageFrames;
    size_t imageFrameIndex = 0;
    int imageFrameIntervalMs = 40;
    int imageFrameLoopCount = 1; // 0 = infinite loop
    int imageFrameCompletedLoops = 0;
    bool imageFrameAutoPlay = true;
    bool imageFramePlaying = false;
    bool imageFrameFinished = false;
    int64_t imageFrameLastTickMs = 0;
    bool hasEventEnd = false;
    bool hasEventFinish = false;

    static void parseImageFrameSrc(const std::string &raw, std::vector<std::string> &out) {
        out.clear();
        if (raw.empty()) return;
        size_t start = 0;
        while (start <= raw.size()) {
            size_t comma = raw.find(',', start);
            std::string item = (comma == std::string::npos) ? raw.substr(start) : raw.substr(start, comma - start);
            size_t a = 0;
            size_t b = item.size();
            while (a < b && (std::isspace(static_cast<unsigned char>(item[a])) || item[a] == '[' || item[a] == '"' || item[a] == '\'')) ++a;
            while (b > a && (std::isspace(static_cast<unsigned char>(item[b - 1])) || item[b - 1] == ']' || item[b - 1] == '"' || item[b - 1] == '\'')) --b;
            if (b > a) out.push_back(item.substr(a, b - a));
            if (comma == std::string::npos) break;
            start = comma + 1;
        }
    }

    // Transient per-node decoded surface for inline data:image/* streams (never globally cached)
    cairo_surface_t *inlineImgSurface = nullptr;
    uint64_t inlineImgHash = 0;
    int inlineImgOrigW = 0;
    int inlineImgOrigH = 0;

    // Optional canvas surface for <canvas> / <video> / SHM proxies
    cairo_surface_t *canvasSurface = nullptr;
    uint32_t canvasGen = 0;
    uint32_t canvasDirtyBaseGen = 0;
    uint32_t canvasDirtyTrackedGen = 0;
    bool canvasDirtyValid = false;
    bool canvasDirtyFull = true;
    int canvasDirtyX0 = 0;
    int canvasDirtyY0 = 0;
    int canvasDirtyX1 = 0;
    int canvasDirtyY1 = 0;

    void markCanvasFullDirty() {
        canvasDirtyFull = true;
        canvasDirtyValid = false;
        canvasDirtyX0 = canvasDirtyY0 = 0;
        canvasDirtyX1 = canvasDirtyY1 = 0;
    }

    // Atomically records a <canvas> 2D sub-rect mutation and bumps canvasGen.
    // Any raw `++canvasGen` elsewhere (e.g. <video>, SubEngine SHM, StockSidecar) leaves
    // `canvasDirtyTrackedGen != canvasGen`, automatically forcing a full texture upload.
    void bumpCanvasGenWithSubRect(int x0, int y0, int x1, int y1, int surfW, int surfH) {
        const bool contiguous = (!canvasDirtyFull && canvasDirtyTrackedGen == canvasGen &&
                                 surfW > 0 && surfH > 0);
        ++canvasGen;
        if (!contiguous) {
            markCanvasFullDirty();
            return;
        }
        canvasDirtyTrackedGen = canvasGen;
        x0 = std::clamp(x0, 0, surfW);
        y0 = std::clamp(y0, 0, surfH);
        x1 = std::clamp(x1, 0, surfW);
        y1 = std::clamp(y1, 0, surfH);
        if (x1 <= x0 || y1 <= y0) return;
        if (!canvasDirtyValid) {
            canvasDirtyX0 = x0;
            canvasDirtyY0 = y0;
            canvasDirtyX1 = x1;
            canvasDirtyY1 = y1;
            canvasDirtyValid = true;
        } else {
            canvasDirtyX0 = std::min(canvasDirtyX0, x0);
            canvasDirtyY0 = std::min(canvasDirtyY0, y0);
            canvasDirtyX1 = std::max(canvasDirtyX1, x1);
            canvasDirtyY1 = std::max(canvasDirtyY1, y1);
        }
    }

    bool canUseCanvasSubRectUpload(uint32_t uploadedTexGen) const {
        return !canvasDirtyFull &&
               uploadedTexGen == canvasDirtyBaseGen &&
               canvasDirtyTrackedGen == canvasGen;
    }

    void resetCanvasDirtyAfterUpload(uint32_t uploadedGen) {
        canvasDirtyBaseGen = uploadedGen;
        canvasDirtyTrackedGen = uploadedGen;
        canvasDirtyValid = false;
        canvasDirtyFull = false;
        canvasDirtyX0 = canvasDirtyY0 = 0;
        canvasDirtyX1 = canvasDirtyY1 = 0;
    }

    // Optional zero-copy external GL/DMA-BUF frame reference (e.g. Flutter SubEngine)
    uint64_t externalGlRingId = 0;
    uint32_t externalGlSlot = 0;
    int externalGlW = 0;
    int externalGlH = 0;
    bool externalGlYInverted = true;
    int externalGlFenceFd = -1;

    void resetExternalGlFrame() {
        externalGlRingId = 0;
        externalGlSlot = 0;
        externalGlW = 0;
        externalGlH = 0;
        externalGlYInverted = true;
        if (externalGlFenceFd >= 0) {
            ::close(externalGlFenceFd);
            externalGlFenceFd = -1;
        }
    }

    void clearInlineImage() {
        if (inlineImgSurface) {
            cairo_surface_destroy(inlineImgSurface);
            inlineImgSurface = nullptr;
        }
        inlineImgHash = 0;
        inlineImgOrigW = 0;
        inlineImgOrigH = 0;
    }

    ~DomNode() {
        clearInlineImage();
        resetExternalGlFrame();
        if (canvasSurface) {
            cairo_surface_destroy(canvasSurface);
            canvasSurface = nullptr;
        }
    }

    void markLayoutDirty() {
        for (DomNode *cur = this; cur; cur = cur->parent) {
            cur->intrinsicDirty = true;
            cur->subtreeLayoutDirty = true;
        }
    }

    void invalidateTextCache() {
        textCacheValid = false;
        wsOnlyCacheValid = false;
        if (parent) {
            parent->textCacheValid = false;
        }
    }

    bool isWhitespaceOnlyText() {
        if (!wsOnlyCacheValid) {
            bool ws = true;
            for (unsigned char c : text) {
                if (c > 0x20) {
                    ws = false;
                    break;
                }
            }
            wsOnlyCached = ws;
            wsOnlyCacheValid = true;
        }
        return wsOnlyCached;
    }

    const std::string &resolvedText() {
        if (!textCacheValid) {
            if (!text.empty()) {
                cachedResolvedText = text;
            } else {
                auto it = attrs.find("value");
                if (it != attrs.end() && tag == "text") {
                    cachedResolvedText = it->second;
                } else {
                    cachedResolvedText.clear();
                    for (const auto *ch : children) {
                        if (ch->tag == "#text") cachedResolvedText += ch->text;
                    }
                }
            }
            textCacheValid = true;
        }
        return cachedResolvedText;
    }

    std::string collectText() const {
        if (textCacheValid) return cachedResolvedText;
        if (!text.empty()) return text;
        auto it = attrs.find("value");
        if (it != attrs.end() && tag == "text") return it->second;
        std::string res;
        for (const auto *ch : children) {
            if (ch->tag == "#text") res += ch->text;
        }
        return res;
    }

    bool isSliderCarousel() const {
        return tag == "slider";
    }

    bool isScrollable() const {
        return tag == "scroller" || tag == "list" || tag == "waterfall" || isSliderCarousel();
    }

    bool isHorizontalScroller() const {
        if (!isScrollable()) return false;
        if (isSliderCarousel()) {
            auto itV = attrs.find("vertical");
            if (itV != attrs.end() && (itV->second == "true" || itV->second == "1")) {
                return false;
            }
            return true;
        }
        auto it = attrs.find("scrollDirection");
        if (it != attrs.end()) {
            if (it->second == "horizontal") return true;
            if (it->second == "vertical") return false;
        }
        auto it2 = attrs.find("scroll-direction");
        if (it2 != attrs.end()) {
            if (it2->second == "horizontal") return true;
            if (it2->second == "vertical") return false;
        }
        return style.flexDirection == FlexDir::Row;
    }

    ColorRGBA resolvedColor() const {
        for (const DomNode *cur = this; cur; cur = cur->parent) {
            if (cur->activeBlend > 0.005f && cur->style.hasActiveColor) {
                ColorRGBA base = cur->style.hasExplicitColor ? cur->style.color : style.color;
                float t = cur->activeBlend;
                return ColorRGBA{
                    base.r + (cur->style.activeColor.r - base.r) * t,
                    base.g + (cur->style.activeColor.g - base.g) * t,
                    base.b + (cur->style.activeColor.b - base.b) * t,
                    base.a + (cur->style.activeColor.a - base.a) * t
                };
            }
            if (cur->style.hasExplicitColor) {
                return cur->style.color;
            }
        }
        for (const DomNode *cur = this; cur; cur = cur->parent) {
            const ColorRGBA &bg = cur->style.backgroundColor;
            if (bg.a >= 0.25f) {
                float lum = 0.299f * bg.r + 0.587f * bg.g + 0.114f * bg.b;
                if (lum > 0.55f) {
                    return ColorRGBA{0.09f, 0.10f, 0.13f, 1.0f};
                }
                return style.color;
            }
        }
        return style.color;
    }
};

inline constexpr float kOfDegToRad = 3.14159265358979323846f / 180.0f;

inline bool styleHas2DTransform(const ComputedStyle &st, float effSx, float effSy) {
    return std::fabs(st.rotateDeg) > 0.1f ||
           std::fabs(effSx - 1.0f) > 0.001f ||
           std::fabs(effSy - 1.0f) > 0.001f;
}

inline bool styleHas2DTransform(const ComputedStyle &st) {
    return styleHas2DTransform(st, st.scaleX, st.scaleY);
}

inline void resolveTransformOrigin(const ComputedStyle &st, float boxW, float boxH, float vw, float vh,
                                   float &outPivX, float &outPivY) {
    float px = st.transformOriginX.resolve(boxW, vw, vh);
    float py = st.transformOriginY.resolve(boxH, vw, vh);
    outPivX = std::isnan(px) ? (boxW * 0.5f) : px;
    outPivY = std::isnan(py) ? (boxH * 0.5f) : py;
}

inline void transformLocalToParent2D(float lx, float ly,
                                     float nx, float ny,
                                     float pivX, float pivY,
                                     float rotateDeg, float scaleX, float scaleY,
                                     float &outPx, float &outPy) {
    float dx = (lx - pivX) * scaleX;
    float dy = (ly - pivY) * scaleY;
    if (std::fabs(rotateDeg) > 0.1f) {
        float rad = rotateDeg * kOfDegToRad;
        float c = std::cos(rad);
        float s = std::sin(rad);
        float rx = dx * c - dy * s;
        float ry = dx * s + dy * c;
        dx = rx;
        dy = ry;
    }
    outPx = nx + pivX + dx;
    outPy = ny + pivY + dy;
}

inline void inverseParentToLocal2D(float px, float py,
                                   float nx, float ny,
                                   float pivX, float pivY,
                                   float rotateDeg, float scaleX, float scaleY,
                                   float &outLx, float &outLy) {
    float dx = px - (nx + pivX);
    float dy = py - (ny + pivY);
    if (std::fabs(rotateDeg) > 0.1f) {
        float rad = rotateDeg * kOfDegToRad;
        float c = std::cos(rad);
        float s = std::sin(rad);
        float rx = dx * c + dy * s;
        float ry = -dx * s + dy * c;
        dx = rx;
        dy = ry;
    }
    float sx = (std::fabs(scaleX) > 1e-4f) ? scaleX : 1.0f;
    float sy = (std::fabs(scaleY) > 1e-4f) ? scaleY : 1.0f;
    outLx = pivX + dx / sx;
    outLy = pivY + dy / sy;
}

inline bool hasTransformedAncestor(const DomNode *n) {
    if (!n) return false;
    for (const DomNode *p = n->parent; p; p = p->parent) {
        if (styleHas2DTransform(p->style)) return true;
    }
    return false;
}

inline bool isViewportFixedNode(const DomNode *n) {
    return n && n->style.position == PositionType::Fixed && !hasTransformedAncestor(n);
}

const char *defaultUiFontFamily();
uint64_t layoutFontEpoch();
void clearLayoutFontCaches();

inline bool isImageTag(const std::string &tag) {
    return tag == "image" || tag == "img" || tag == "image-frame" || tag == "qrcode";
}

std::string resolveNodeImageSrc(const DomNode *node);

CssLength parseCssLength(const std::string &str);
ColorRGBA parseCssColor(const std::string &str);
void applyStyleProp(ComputedStyle &st, const std::string &key, const std::string &val,
                    float vw, float vh, float pxScale = 1.0f, float designHeight = 240.0f);

void computeFlexLayout(DomNode *root, float viewportW, float viewportH, cairo_t *measureCr);

} // namespace openfalcon
