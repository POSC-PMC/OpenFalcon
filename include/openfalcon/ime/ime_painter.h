// SPDX-License-Identifier: MIT
#pragma once

#include <cairo/cairo.h>

namespace openfalcon {
namespace ime {

class ImeController;

class ImePainter {
public:
    static void paint(ImeController &ctrl, cairo_t *cr, int logicalW, int logicalH);

private:
    static void drawInputBox(ImeController &ctrl, cairo_t *cr, float x, float y, float w, float h,
                             bool compact, bool allowIdlePreds);
    static void paint26KeyLayout(ImeController &ctrl, cairo_t *cr, float W, float H, bool compact);
    static void paint9KeySplitLayout(ImeController &ctrl, cairo_t *cr, float W, float H, bool compact);
    static void paintRemoteConfirmOverlay(ImeController &ctrl, cairo_t *cr, float W, float H, bool compact);
    static void paintKeyPopup(const ImeController &ctrl, cairo_t *cr, float W, float H, bool compact);
};

} // namespace ime
} // namespace openfalcon
