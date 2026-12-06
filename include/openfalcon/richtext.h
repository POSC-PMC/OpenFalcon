// SPDX-License-Identifier: MIT
#pragma once

#include "openfalcon/dom_node.h"

#include <cairo/cairo.h>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace openfalcon {

struct RichTextStyle {
    ColorRGBA color{0.96f, 0.96f, 0.97f, 1.0f};
    ColorRGBA backgroundColor{0.0f, 0.0f, 0.0f, 0.0f};
    float fontSize = 24.0f;
    int fontWeight = 400;
    bool fontItalic = false;
    TextDecoration textDecoration = TextDecoration::None;
    float baselineShift = 0.0f; // negative = up (sup), positive = down (sub)
    float marginLeft = 0.0f;
    float marginRight = 0.0f;
    float paddingLeft = 0.0f;
    float paddingRight = 0.0f;
};

struct RichTextFragment {
    float x = 0.0f;
    float y = 0.0f;
    float w = 0.0f;
    float h = 0.0f;
    float baselineY = 0.0f;
    bool isImage = false;
    std::string text;
    std::string imgSrc;
    RichTextStyle style;
    std::string pseudoRef;
    int sourceNodeId = 0;
};

struct RichTextLayout {
    float width = 0.0f;
    float height = 0.0f;
    std::vector<RichTextFragment> fragments;
};

using RichTextImageResolver = std::function<cairo_surface_t *(const std::string &src, DomNode *ownerNode)>;

// Compute inline-flowed layout for a <richtext> node within maxWidth (NAN = unconstrained).
// If outInlineImageSrcs is non-null, appends unique image src strings referenced by inline <img>/<image> items.
RichTextLayout computeRichTextLayout(DomNode *node,
                                     float maxWidth,
                                     float vw,
                                     float vh,
                                     float pxScale,
                                     cairo_t *cr,
                                     std::vector<std::string> *outInlineImageSrcs = nullptr);

// Paint a computed RichTextLayout at (originX, originY) on a Cairo context.
void paintRichTextLayout(cairo_t *cr,
                         const RichTextLayout &rtl,
                         DomNode *ownerNode,
                         float originX,
                         float originY,
                         float opacity,
                         const RichTextImageResolver &imgResolver);

// Hit-test a local point (localX, localY) inside a computed RichTextLayout.
// Returns true if a fragment was hit (within small padding tolerance).
bool hitTestRichText(const RichTextLayout &rtl,
                     float localX,
                     float localY,
                     std::string &outPseudoRef,
                     int &outSourceNodeId);

// Compute a content + style + layout hash for caching rasterized <richtext> surfaces.
uint64_t hashRichTextNode(DomNode *node,
                          int texW,
                          int texH,
                          float availW,
                          float vw,
                          float vh,
                          float pxScale);

// Compute optical baseline Y inside a single line box [lineTop, lineTop + lineH] for Noto Sans SC / Latin.
double computeOpticalBaselineY(double lineTop, double lineH, double fontSize,
                               double ascent, double descent);

// Pure-Cairo text measurement & drawing with automatic glyph fallback for IPA / symbols / CJK.
double measureCairoTextWithFallback(cairo_t *cr, const char *utf8,
                                    float fontSize, int fontWeight, bool fontItalic);
void drawCairoTextWithFallback(cairo_t *cr, double x, double y, const char *utf8,
                               float fontSize, int fontWeight, bool fontItalic);

} // namespace openfalcon
