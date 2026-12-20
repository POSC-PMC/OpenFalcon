// SPDX-License-Identifier: MIT
// Unified, backend-agnostic DisplayList recording layer shared by Cairo (SHM/KMS/FBDEV)
// and GLES2 (Wayland GPU). Eliminates duplicated DOM traversal, active-state blending,
// z-index stacking, rounded-corner clip elision, <seekbar> and <scroller> scrollbar logic.
#pragma once

#include "openfalcon/dom_node.h"

#include <cstdint>
#include <string>
#include <vector>

namespace openfalcon {

struct DisplayRadii4 {
    float tl = 0.0f;
    float tr = 0.0f;
    float br = 0.0f;
    float bl = 0.0f;

    float maxRadius() const {
        float m = tl;
        if (tr > m) m = tr;
        if (br > m) m = br;
        if (bl > m) m = bl;
        return m;
    }

    bool hasAny(float eps = 0.25f) const {
        return maxRadius() > eps;
    }
};

DisplayRadii4 normalizeDisplayRadii4(DisplayRadii4 r, float w, float h);
DisplayRadii4 resolveNodeRadii4(const ComputedStyle &st, float boxW, float boxH);
bool roundedContainerNeedsChildClip(DomNode *node, const DisplayRadii4 &r);

enum class ImageFitMode : uint8_t {
    Contain = 0,
    Cover = 1,
    Fill = 2
};

ImageFitMode resolveNodeImageFitMode(const DomNode *node, std::string *outLegacyResizeKey = nullptr);
void computeImageFitRect(ImageFitMode mode,
                         float boxW,
                         float boxH,
                         int imgW,
                         int imgH,
                         float &outDx,
                         float &outDy,
                         float &outDw,
                         float &outDh);

enum class DisplayCmdKind : uint8_t {
    PushFixedViewport = 0,
    PopFixedViewport,
    PushTransform,
    PopTransform,
    PushGroupOpacity,
    PopGroupOpacity,
    PushClip,
    PopClip,
    RotatedSubtreeFallback,
    PrefetchImage,
    SolidRoundedRect,
    LinearGradientRect,
    ImageQuad,
    HoleUnderlay,
    CanvasOrVideo,
    RichText,
    Text,
    BorderBox
};

struct DisplayCommand {
    DisplayCmdKind kind = DisplayCmdKind::SolidRoundedRect;
    uint8_t flags = 0; // bit0: subpixelText, bit1: isBackgroundImage, bit2: isLeafImage, bit3: parentClipped
    uint8_t fitMode = static_cast<uint8_t>(ImageFitMode::Contain);
    uint8_t reserved = 0;

    DomNode *node = nullptr;
    const std::string *textPtr = nullptr;
    uint32_t strIdx = 0; // index into DisplayList::strings (0 = empty)

    // World-space rect (GLES2 uses directly) + local node-space origin (Cairo CTM uses lx/ly)
    float x = 0.0f;
    float y = 0.0f;
    float w = 0.0f;
    float h = 0.0f;
    float lx = 0.0f;
    float ly = 0.0f;

    // Transform / pivot parameters
    float scaleX = 1.0f;
    float scaleY = 1.0f;
    float rotateDeg = 0.0f;
    float pivX = 0.0f; // world-space pivot for GLES2; local pivot for PushTransform/RotatedSubtreeFallback
    float pivY = 0.0f;

    // Appearance (color has active-state interpolated, effOpacity NOT pre-multiplied)
    ColorRGBA color{};
    float effOpacity = 1.0f;
    DisplayRadii4 radii{};
};

constexpr uint8_t kDisplayFlagSubpixelText = 1u << 0;
constexpr uint8_t kDisplayFlagBgImage = 1u << 1;
constexpr uint8_t kDisplayFlagLeafImage = 1u << 2;
constexpr uint8_t kDisplayFlagParentClipped = 1u << 3;
constexpr uint8_t kDisplayFlagRectOnlyClip = 1u << 4;
constexpr uint8_t kDisplayFlagHasScale = 1u << 5;
constexpr uint8_t kDisplayFlagHasRotate = 1u << 6;
constexpr uint8_t kDisplayFlagSkipScaledCache = 1u << 7;

struct DisplayList {
    std::vector<DisplayCommand> commands;
    std::vector<std::string> strings;

    void clear() {
        commands.clear();
        strings.clear();
        strings.emplace_back(); // slot 0 = empty string
    }

    uint32_t internString(const std::string &s) {
        if (s.empty()) return 0;
        const uint32_t idx = static_cast<uint32_t>(strings.size());
        strings.push_back(s);
        return idx;
    }

    const std::string &getString(uint32_t idx) const {
        static const std::string kEmpty;
        return (idx < strings.size()) ? strings[idx] : kEmpty;
    }
};

struct DisplayListRecordParams {
    float originX = 0.0f;
    float originY = 0.0f;
    float fixedOriginY = 0.0f;
    int logicalW = 800;
    int logicalH = 254;
    float rootClipX0 = 0.0f;
    float rootClipY0 = 0.0f;
    float rootClipX1 = 800.0f;
    float rootClipY1 = 254.0f;
    bool hasRootClip = false;
    bool delegateRotatedContainerSubtree = false;
    bool emitImagePrefetch = false;
    bool forceSubpixelText = false;
    bool disableSubpixelText = false;
};

void recordDomDisplayList(DomNode *root, const DisplayListRecordParams &params, DisplayList &outList);

} // namespace openfalcon
