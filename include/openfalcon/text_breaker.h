// SPDX-License-Identifier: MIT
#pragma once

#include <cairo/cairo.h>

#include <string>
#include <string_view>
#include <vector>

namespace openfalcon {

struct WrappedTextLine {
    std::string text;
    float width = 0.0f;
};

struct WrappedTextResult {
    std::vector<WrappedTextLine> lines;
    float maxLineWidth = 0.0f;
    int totalLines = 0;
    bool truncated = false;
};

// Cached advance width measurement using font-fallback measurement (or heuristic when cr == nullptr).
// Short tokens (<= 24 bytes) are memoized in a bounded cache keyed by font epoch/family/style.
double measureCachedTextAdvance(cairo_t *cr,
                                std::string_view utf8,
                                float fontSize,
                                int fontWeight,
                                bool fontItalic);

// Unified O(N) UAX #14 line wrapper backed by libunibreak + bounded token/block caches.
// Handles English word boundaries, CJK kinsoku punctuation rules, emergency codepoint breaking
// for oversized unbroken tokens (e.g. URLs), explicit '\n' paragraphs, maxLines, and ellipsis.
WrappedTextResult wrapPlainText(cairo_t *cr,
                                std::string_view utf8,
                                float maxWidth,
                                float fontSize,
                                int fontWeight,
                                bool fontItalic,
                                int maxLines = 0,
                                bool addEllipsis = false);

// Breaks a single paragraph (no '\n') into UAX #14 atomic units as byte end-offsets.
// Exposed for richtext layout and unit testing.
std::vector<size_t> computeUax14BreakOffsets(std::string_view para,
                                             std::vector<char> *outBrks = nullptr);

} // namespace openfalcon
