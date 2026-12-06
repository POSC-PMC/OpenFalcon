// SPDX-License-Identifier: MIT
#pragma once

#include <cairo/cairo.h>

namespace openfalcon {

void selectUiFontFace(cairo_t *cr,
                      const char *family,
                      cairo_font_slant_t slant,
                      cairo_font_weight_t weight);

void reloadFontManager();
void shutdownFontManager();

} // namespace openfalcon
