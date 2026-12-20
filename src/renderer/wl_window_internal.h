// SPDX-License-Identifier: MIT
// Internal helpers shared across wl_cairo_window.cpp, window_image_cache.cpp, and window_overlays.cpp.
#pragma once

#include "openfalcon/renderer.h"

#include <cairo/cairo.h>
#include <cstddef>
#include <cstdint>
#include <string>

namespace openfalcon::window_internal {

int64_t windowMonotonicMs();
size_t windowNextUtf8(const std::string &s, size_t pos);
void windowPopLastUtf8(std::string &s);
void windowRoundedRectPath(cairo_t *cr, double x, double y, double w, double h, double r);
void windowRoundedRectPath4(cairo_t *cr, double x, double y, double w, double h,
                            double tl, double tr, double br, double bl);
void windowNodeRoundedRectPath(cairo_t *cr, double x, double y, double w, double h,
                               const ComputedStyle &st, double inset = 0.0);

} // namespace openfalcon::window_internal
