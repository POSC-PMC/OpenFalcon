// SPDX-License-Identifier: MIT
#pragma once

#include <cairo/cairo.h>
#include <cstdint>
#include <string>
#include <vector>

namespace openfalcon {

void selectUiFontFace(cairo_t *cr,
                      const char *family,
                      cairo_font_slant_t slant,
                      cairo_font_weight_t weight);

std::vector<std::string> listRegisteredFontFamilies(
    cairo_font_slant_t slant = CAIRO_FONT_SLANT_NORMAL,
    cairo_font_weight_t weight = CAIRO_FONT_WEIGHT_NORMAL);

uint64_t fontManagerEpoch();
void reloadFontManager();
void shutdownFontManager();
std::string exportFontManagerStatsJson();
std::string exportFontFallbackDiagJson();

} // namespace openfalcon
