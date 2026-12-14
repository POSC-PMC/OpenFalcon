// SPDX-License-Identifier: MIT
#include "openfalcon/ime/ime_painter.h"
#include "openfalcon/ime/ime_controller.h"
#include "openfalcon/font_manager.h"
#include "openfalcon/platform_config.h"

#include <algorithm>
#include <cmath>
#include <cstdio>

namespace openfalcon {
namespace ime {

namespace {

void roundedPath(cairo_t *cr, double x, double y, double w, double h, double r) {
    if (w <= 0.0 || h <= 0.0) return;
    r = std::clamp(r, 0.0, std::min(w, h) * 0.5);
    if (r <= 0.5) {
        cairo_rectangle(cr, x, y, w, h);
        return;
    }
    const double deg = 3.14159265358979323846 / 180.0;
    cairo_new_sub_path(cr);
    cairo_arc(cr, x + w - r, y + r, r, -90.0 * deg, 0.0 * deg);
    cairo_arc(cr, x + w - r, y + h - r, r, 0.0 * deg, 90.0 * deg);
    cairo_arc(cr, x + r, y + h - r, r, 90.0 * deg, 180.0 * deg);
    cairo_arc(cr, x + r, y + r, r, 180.0 * deg, 270.0 * deg);
    cairo_close_path(cr);
}

std::string uiFontFamily() {
    return openfalcon::activeDefaultFontFamily();
}

double textAdvance(cairo_t *cr, const std::string &s) {
    if (s.empty()) return 0.0;
    cairo_text_extents_t ext{};
    cairo_text_extents(cr, s.c_str(), &ext);
    return ext.x_advance > 0.0 ? ext.x_advance : ext.width;
}

std::string fitTextEllipsis(cairo_t *cr, const std::string &s, double maxW) {
    if (maxW <= 8.0 || s.empty()) return "";
    if (textAdvance(cr, s) <= maxW) return s;
    std::string cur = s;
    while (!cur.empty()) {
        size_t i = cur.size() - 1;
        while (i > 0 && (static_cast<unsigned char>(cur[i]) & 0xC0) == 0x80) --i;
        cur.erase(i);
        if (cur.empty()) break;
        std::string cand = cur + "…";
        if (textAdvance(cr, cand) <= maxW) return cand;
    }
    return "";
}

void drawScrollbarThumb(cairo_t *cr, float x, float y, float h, float scrollY, float maxScrollY) {
    if (maxScrollY <= 2.0f || h <= 16.0f) return;
    float totalH = h + maxScrollY;
    float thumbH = std::max(14.0f, h * (h / totalH));
    float thumbY = y + (scrollY / maxScrollY) * (h - thumbH);
    roundedPath(cr, x, thumbY, 2.5, thumbH, 1.25);
    cairo_set_source_rgba(cr, 0.56, 0.60, 0.68, 0.55);
    cairo_fill(cr);
}

void drawBackspaceVectorIcon(cairo_t *cr, double cx, double cy, double sz) {
    double hw = sz * 0.62;
    double hh = sz * 0.42;
    double tip = sz * 0.26;
    cairo_save(cr);
    cairo_set_source_rgba(cr, 0.94, 0.95, 0.98, 1.0);
    cairo_set_line_width(cr, 1.45);
    cairo_set_line_join(cr, CAIRO_LINE_JOIN_ROUND);
    cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);

    cairo_move_to(cr, cx - hw, cy);
    cairo_line_to(cr, cx - hw + tip, cy - hh);
    cairo_line_to(cr, cx + hw, cy - hh);
    cairo_line_to(cr, cx + hw, cy + hh);
    cairo_line_to(cr, cx - hw + tip, cy + hh);
    cairo_close_path(cr);
    cairo_stroke(cr);

    double xOff = cx + tip * 0.35;
    double xr = sz * 0.20;
    cairo_move_to(cr, xOff - xr, cy - xr);
    cairo_line_to(cr, xOff + xr, cy + xr);
    cairo_move_to(cr, xOff + xr, cy - xr);
    cairo_line_to(cr, xOff - xr, cy + xr);
    cairo_stroke(cr);
    cairo_restore(cr);
}

void drawChevronVectorIcon(cairo_t *cr, double cx, double cy, double sz, bool up) {
    cairo_save(cr);
    cairo_set_source_rgba(cr, 0.94, 0.95, 0.98, 1.0);
    cairo_set_line_width(cr, 1.8);
    cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
    cairo_set_line_join(cr, CAIRO_LINE_JOIN_ROUND);
    double dx = sz * 0.45;
    double dy = sz * 0.25 * (up ? 1.0 : -1.0);
    cairo_move_to(cr, cx - dx, cy + dy);
    cairo_line_to(cr, cx, cy - dy);
    cairo_line_to(cr, cx + dx, cy + dy);
    cairo_stroke(cr);
    cairo_restore(cr);
}

void drawCloseXVectorIcon(cairo_t *cr, double cx, double cy, double sz) {
    cairo_save(cr);
    cairo_set_source_rgba(cr, 0.94, 0.95, 0.98, 1.0);
    cairo_set_line_width(cr, 1.7);
    cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
    double r = sz * 0.36;
    cairo_move_to(cr, cx - r, cy - r);
    cairo_line_to(cr, cx + r, cy + r);
    cairo_move_to(cr, cx + r, cy - r);
    cairo_line_to(cr, cx - r, cy + r);
    cairo_stroke(cr);
    cairo_restore(cr);
}

void drawKeyRect(cairo_t *cr, const KeyRect &k, bool pressed, bool compact, bool is9KeyMain = false) {
    const double radius = compact ? 5.5 : 7.5;
    roundedPath(cr, k.x, k.y, k.w, k.h, radius);

    if (k.style == 3) {
        cairo_set_source_rgba(cr, pressed ? 0.62 : 0.78, pressed ? 0.12 : 0.16, pressed ? 0.12 : 0.16, 1.0);
    } else if (k.style == 2) {
        cairo_set_source_rgba(cr, pressed ? 0.02 : 0.04, pressed ? 0.40 : 0.52, pressed ? 0.82 : 1.0, 1.0);
    } else if (k.style == 4) {
        cairo_set_source_rgba(cr, pressed ? 0.08 : 0.05, pressed ? 0.24 : 0.17, pressed ? 0.44 : 0.32, 1.0);
    } else if (pressed) {
        cairo_set_source_rgba(cr, 0.22, 0.23, 0.27, 1.0);
    } else if (k.style == 1) {
        cairo_set_source_rgba(cr, 0.105, 0.108, 0.128, 1.0);
    } else {
        cairo_set_source_rgba(cr, 0.067, 0.068, 0.078, 1.0);
    }
    cairo_fill_preserve(cr);

    if (k.style == 3) {
        cairo_set_source_rgba(cr, 0.96, 0.34, 0.34, 1.0);
    } else if (k.style == 4 || k.style == 2) {
        cairo_set_source_rgba(cr, 0.18, 0.58, 1.0, 0.95);
    } else if (pressed) {
        cairo_set_source_rgba(cr, 0.38, 0.40, 0.46, 1.0);
    } else {
        cairo_set_source_rgba(cr, 0.17, 0.175, 0.20, 1.0);
    }
    cairo_set_line_width(cr, (k.style == 4) ? 1.2 : 1.0);
    cairo_stroke(cr);

    // Optional top-right altUp hint (suppressed when is9KeyMain already shows subLabel digit)
    if (!k.altUpLabel.empty() && !(is9KeyMain && !k.subLabel.empty()) &&
        k.w >= 26.0f && k.h >= 24.0f) {
        openfalcon::selectUiFontFace(cr, uiFontFamily().c_str(), CAIRO_FONT_SLANT_NORMAL, CAIRO_FONT_WEIGHT_NORMAL);
        cairo_set_font_size(cr, compact ? 9.5 : 10.5);
        cairo_set_source_rgba(cr, 0.48, 0.50, 0.55, 0.92);
        double aw = textAdvance(cr, k.altUpLabel);
        cairo_move_to(cr, k.x + k.w - aw - 4.0, k.y + (compact ? 10.5 : 12.0));
        cairo_show_text(cr, k.altUpLabel.c_str());
    }

    // Vector icons for special actions so no tofu glyph can appear on any font
    if (k.action == "__EXPAND_CANDS__" && (k.label == "__ICON_DOWN__" || k.label == "__ICON_UP__")) {
        drawChevronVectorIcon(cr, k.x + k.w * 0.5, k.y + k.h * 0.5,
                              compact ? 11.0 : 13.0, k.label == "__ICON_UP__");
        return;
    }
    if (k.action == "__CLEAR_PREEDIT__" && k.label == "__ICON_CLOSE__") {
        drawCloseXVectorIcon(cr, k.x + k.w * 0.5, k.y + k.h * 0.5, compact ? 11.0 : 13.0);
        return;
    }
    if (k.action == "__BACKSPACE__" && k.label == "__ICON_BS__") {
        drawBackspaceVectorIcon(cr, k.x + k.w * 0.5, k.y + k.h * 0.5, compact ? 13.0 : 16.0);
        return;
    }

    if (is9KeyMain && !k.subLabel.empty()) {
        // 9-key: big center/top letters + bottom small digit
        openfalcon::selectUiFontFace(cr, uiFontFamily().c_str(), CAIRO_FONT_SLANT_NORMAL, CAIRO_FONT_WEIGHT_BOLD);
        double mainSz = compact ? (k.label.size() > 3 ? 12.5 : 14.5) : (k.label.size() > 3 ? 15.0 : 17.5);
        cairo_set_font_size(cr, mainSz);
        cairo_font_extents_t fext{};
        cairo_font_extents(cr, &fext);
        cairo_text_extents_t mext{};
        cairo_text_extents(cr, k.label.c_str(), &mext);
        bool isCjkPunctMain = (k.action == "__T9_PUNCT_1__");
        double mx = isCjkPunctMain
                        ? (k.x + k.w * 0.5 - (mext.x_bearing + mext.width * 0.5))
                        : (k.x + (k.w - (mext.x_advance > 0 ? mext.x_advance : mext.width)) * 0.5);
        cairo_set_source_rgba(cr, 0.96, 0.97, 0.99, 1.0);
        cairo_move_to(cr, mx, k.y + k.h * 0.44 + (fext.ascent - fext.descent) * 0.38);
        cairo_show_text(cr, k.label.c_str());

        openfalcon::selectUiFontFace(cr, uiFontFamily().c_str(), CAIRO_FONT_SLANT_NORMAL, CAIRO_FONT_WEIGHT_NORMAL);
        cairo_set_font_size(cr, compact ? 10.5 : 11.5);
        double sw = textAdvance(cr, k.subLabel);
        cairo_set_source_rgba(cr, 0.55, 0.58, 0.65, 1.0);
        cairo_move_to(cr, k.x + (k.w - sw) * 0.5, k.y + k.h - (compact ? 4.0 : 5.5));
        cairo_show_text(cr, k.subLabel.c_str());
        return;
    }

    openfalcon::selectUiFontFace(cr, uiFontFamily().c_str(), CAIRO_FONT_SLANT_NORMAL,
                                 (k.style == 2 || k.style == 4) ? CAIRO_FONT_WEIGHT_BOLD : CAIRO_FONT_WEIGHT_NORMAL);
    size_t len = k.label.size();
    double fontSz = compact ? (len > 5 ? 12.0 : (len > 2 ? 13.5 : 16.5))
                            : (len > 5 ? 13.5 : (len > 2 ? 15.5 : 19.5));
    if (k.w < 68.0f && len > 4) fontSz = std::min(fontSz, compact ? 11.5 : 12.5);
    cairo_set_font_size(cr, fontSz);

    std::string disp = fitTextEllipsis(cr, k.label, k.w - 6.0);
    cairo_font_extents_t fext{};
    cairo_font_extents(cr, &fext);
    cairo_text_extents_t ext{};
    cairo_text_extents(cr, disp.c_str(), &ext);

    bool useInkCenter = false;
    if (!disp.empty() && static_cast<unsigned char>(disp[0]) >= 0x80 && disp.size() <= 4 &&
        (disp == "，" || disp == "。" || disp == "、" || disp == "？" || disp == "！" ||
         disp == "：" || disp == "；" || disp == "“" || disp == "”" || disp == "（" ||
         disp == "）" || disp == "《" || disp == "》")) {
        useInkCenter = true;
    }
    double tw = ext.x_advance > 0 ? ext.x_advance : ext.width;
    double tx = useInkCenter
                    ? (k.x + k.w * 0.5 - (ext.x_bearing + ext.width * 0.5))
                    : (k.x + (k.w - tw) * 0.5);
    double ty = k.y + (k.h + fext.ascent - fext.descent) * 0.5;
    if (!k.altUpLabel.empty() && !compact) ty += 2.0;

    cairo_set_source_rgba(cr, 0.96, 0.96, 0.98, 1.0);
    cairo_move_to(cr, tx, ty);
    cairo_show_text(cr, disp.c_str());
}

} // namespace

void ImePainter::drawInputBox(ImeController &ctrl, cairo_t *cr, float x, float y, float w, float h,
                              bool compact, bool allowIdlePreds) {
    ctrl.mInputBoxRect = RectF{x, y, w, h};
    ctrl.mInputGlyphBounds.clear();
    ctrl.mPredStripRect = RectF{};
    ctrl.mPredItems.clear();

    roundedPath(cr, x, y, w, h, compact ? 6.0 : 8.0);
    cairo_set_source_rgba(cr, 0.05, 0.05, 0.06, 1.0);
    cairo_fill_preserve(cr);
    if (ctrl.mVoiceRecording) {
        cairo_set_source_rgba(cr, 0.95, 0.26, 0.26, 0.95);
    } else if (ctrl.mScanning) {
        cairo_set_source_rgba(cr, 0.06, 0.78, 0.52, 0.95);
    } else {
        cairo_set_source_rgba(cr, 0.04, 0.52, 1.0, 0.85);
    }
    cairo_set_line_width(cr, (ctrl.mVoiceRecording || ctrl.mScanning) ? 1.6 : 1.2);
    cairo_stroke(cr);

    std::string statusBadge;
    if (ctrl.mVoiceRecording) statusBadge = "● 正在聆听 · 再按结束";
    else if (ctrl.mVoiceTranscribing) statusBadge = "正在识别语音…";
    else if (ctrl.mScanning) statusBadge = "正在提笔扫入…";

    std::string localSendBadge;
    double localSendBadgeW = 0.0;
    if (statusBadge.empty() && ctrl.mText.empty() && !ctrl.mLocalSendAddr.empty() && w >= 240.0f) {
        localSendBadge = (w >= 380.0f) ? ("LocalSend · " + ctrl.mLocalSendAddr)
                                       : ("快传 " + ctrl.mLocalSendAddr);
        cairo_save(cr);
        openfalcon::selectUiFontFace(cr, uiFontFamily().c_str(), CAIRO_FONT_SLANT_NORMAL, CAIRO_FONT_WEIGHT_NORMAL);
        cairo_set_font_size(cr, compact ? 11.5 : 13.0);
        localSendBadgeW = textAdvance(cr, localSendBadge);
        cairo_restore(cr);
    }

    double reservedRightW = 0.0;
    if (!statusBadge.empty()) {
        reservedRightW = compact ? 156.0 : 182.0;
    } else if (!localSendBadge.empty()) {
        reservedRightW = std::min<double>(w * 0.48, localSendBadgeW + 16.0);
    } else if (allowIdlePreds && !ctrl.mPredictions.empty() && w >= 280.0f) {
        reservedRightW = std::min<double>(w * 0.42, 240.0);
    }

    double textClipW = std::max(36.0, static_cast<double>(w) - 16.0 - reservedRightW);
    cairo_save(cr);
    cairo_rectangle(cr, x + 7.0, y + 2.0, textClipW, h - 4.0);
    cairo_clip(cr);

    openfalcon::selectUiFontFace(cr, uiFontFamily().c_str(), CAIRO_FONT_SLANT_NORMAL, CAIRO_FONT_WEIGHT_NORMAL);
    cairo_set_font_size(cr, compact ? 15.5 : 18.5);
    cairo_font_extents_t fext{};
    cairo_font_extents(cr, &fext);
    double baseY = y + (h + fext.ascent - fext.descent) * 0.5;
    double curY = y + (compact ? 5.0 : 7.0);
    double curH = h - (compact ? 10.0 : 14.0);

    if (ctrl.mText.empty()) {
        cairo_set_source_rgba(cr, 0.45, 0.46, 0.50, 1.0);
        cairo_move_to(cr, x + 11.0, baseY);
        cairo_show_text(cr, ctrl.mPlaceholder.c_str());
        cairo_set_source_rgba(cr, 0.04, 0.52, 1.0, 1.0);
        cairo_rectangle(cr, x + 9.0, curY, 2.0, curH);
        cairo_fill(cr);
        ctrl.mInputGlyphBounds.push_back(GlyphBound{0, x + 10.0f});
    } else {
        // 1:1 byte-length display copy replacing control bytes with spaces to avoid tofu glyphs
        std::string dispText = ctrl.mText;
        for (char &ch : dispText) {
            if (ch == '\n' || ch == '\r' || ch == '\t') ch = ' ';
        }
        // Compute UTF-8 prefix advance up to every boundary so cursor stays visible
        std::vector<size_t> boundaries;
        std::vector<double> advances;
        boundaries.push_back(0);
        advances.push_back(0.0);
        size_t pos = 0;
        while (pos < dispText.size()) {
            unsigned char c = static_cast<unsigned char>(dispText[pos]);
            size_t adv = 1;
            if (c < 0x80) adv = 1;
            else if ((c & 0xE0) == 0xC0) adv = 2;
            else if ((c & 0xF0) == 0xE0) adv = 3;
            else if ((c & 0xF8) == 0xF0) adv = 4;
            pos = std::min(dispText.size(), pos + adv);
            boundaries.push_back(pos);
            advances.push_back(textAdvance(cr, dispText.substr(0, pos)));
        }

        size_t curSnap = ctrl.snapToUtf8Boundary(ctrl.mCursorBytePos);
        double curAdv = advances.back();
        for (size_t i = 0; i < boundaries.size(); ++i) {
            if (boundaries[i] >= curSnap) {
                curAdv = advances[i];
                break;
            }
        }

        double totalW = advances.back();
        double availSpan = std::max(28.0, textClipW - 14.0);
        double scrollX = 0.0;
        if (totalW > availSpan) {
            if (curAdv > availSpan * 0.85) {
                scrollX = std::min(totalW - availSpan, curAdv - availSpan * 0.72);
            }
        }
        double startX = x + 10.0 - scrollX;

        cairo_set_source_rgba(cr, 0.97, 0.97, 0.99, 1.0);
        cairo_move_to(cr, startX, baseY);
        cairo_show_text(cr, dispText.c_str());

        double curX = startX + curAdv;
        cairo_set_source_rgba(cr, 0.04, 0.52, 1.0, 1.0);
        cairo_rectangle(cr, curX, curY, 2.0, curH);
        cairo_fill(cr);

        for (size_t i = 0; i < boundaries.size(); ++i) {
            ctrl.mInputGlyphBounds.push_back(GlyphBound{
                boundaries[i], static_cast<float>(startX + advances[i])
            });
        }
    }
    cairo_restore(cr);

    if (!statusBadge.empty()) {
        cairo_save(cr);
        openfalcon::selectUiFontFace(cr, uiFontFamily().c_str(), CAIRO_FONT_SLANT_NORMAL, CAIRO_FONT_WEIGHT_NORMAL);
        cairo_set_font_size(cr, compact ? 12.5 : 14.0);
        double bw = textAdvance(cr, statusBadge);
        if (ctrl.mVoiceRecording) cairo_set_source_rgba(cr, 0.98, 0.42, 0.42, 1.0);
        else if (ctrl.mScanning) cairo_set_source_rgba(cr, 0.20, 0.90, 0.65, 1.0);
        else cairo_set_source_rgba(cr, 0.45, 0.72, 1.0, 1.0);
        cairo_move_to(cr, (x + w - 8.0) - bw, baseY - 1.0);
        cairo_show_text(cr, statusBadge.c_str());
        cairo_restore(cr);
    } else if (!localSendBadge.empty()) {
        cairo_save(cr);
        openfalcon::selectUiFontFace(cr, uiFontFamily().c_str(), CAIRO_FONT_SLANT_NORMAL, CAIRO_FONT_WEIGHT_NORMAL);
        cairo_set_font_size(cr, compact ? 11.5 : 13.0);
        double bw = textAdvance(cr, localSendBadge);
        if (bw <= reservedRightW - 6.0) {
            cairo_set_source_rgba(cr, 0.36, 0.74, 0.98, 0.86);
            cairo_move_to(cr, (x + w - 8.0) - bw, baseY - 0.5);
            cairo_show_text(cr, localSendBadge.c_str());
        }
        cairo_restore(cr);
    } else if (allowIdlePreds && !ctrl.mPredictions.empty() && reservedRightW > 40.0) {
        float px = static_cast<float>(x + w - reservedRightW);
        float pw = static_cast<float>(reservedRightW - 4.0);
        ctrl.mPredStripRect = RectF{px, y + 2.0f, pw, h - 4.0f};

        cairo_set_source_rgba(cr, 0.20, 0.21, 0.25, 1.0);
        cairo_set_line_width(cr, 1.0);
        cairo_move_to(cr, px - 2.0, y + 6.0);
        cairo_line_to(cr, px - 2.0, y + h - 6.0);
        cairo_stroke(cr);

        cairo_save(cr);
        cairo_rectangle(cr, px, y + 2.0, pw, h - 4.0);
        cairo_clip(cr);
        openfalcon::selectUiFontFace(cr, uiFontFamily().c_str(), CAIRO_FONT_SLANT_NORMAL, CAIRO_FONT_WEIGHT_NORMAL);
        cairo_set_font_size(cr, compact ? 13.5 : 15.0);
        cairo_font_extents_t pfext{};
        cairo_font_extents(cr, &pfext);
        float curPx = px + 3.0f;
        for (size_t i = 0; i < ctrl.mPredictions.size() && i < 5; ++i) {
            const std::string &pred = ctrl.mPredictions[i];
            double tw = textAdvance(cr, pred);
            float pillW = static_cast<float>(tw) + 14.0f;
            if (curPx + pillW > px + pw) break;
            RectF pr{curPx, y + 4.0f, pillW, h - 8.0f};
            roundedPath(cr, pr.x, pr.y, pr.w, pr.h, 5.0);
            cairo_set_source_rgba(cr, 0.11, 0.12, 0.15, 1.0);
            cairo_fill_preserve(cr);
            cairo_set_source_rgba(cr, 0.22, 0.24, 0.28, 1.0);
            cairo_set_line_width(cr, 1.0);
            cairo_stroke(cr);

            cairo_set_source_rgba(cr, 0.88, 0.90, 0.95, 1.0);
            cairo_move_to(cr, pr.x + 7.0, pr.y + (pr.h + pfext.ascent - pfext.descent) * 0.5);
            cairo_show_text(cr, pred.c_str());
            ctrl.mPredItems.push_back(HitItem{pr, static_cast<int>(i), pred});
            curPx += pillW + 4.0f;
        }
        cairo_restore(cr);
    }
}

void ImePainter::paint26KeyLayout(ImeController &ctrl, cairo_t *cr, float W, float H, bool compact) {
    auto addKey = [&](float x, float y, float w, float h, const std::string &lbl,
                      const std::string &act, uint8_t style = 0,
                      const std::string &altLbl = "", const std::string &altAct = "",
                      char letterCh = '\0') {
        KeyRect kr;
        kr.x = x; kr.y = y; kr.w = w; kr.h = h;
        kr.label = lbl;
        kr.action = act;
        kr.altUpLabel = altLbl;
        kr.altUpAction = altAct;
        kr.style = style;
        kr.letterChar = letterCh;
        bool pressed = (ctrl.mTouchDown && ctrl.mPressedAction == act && !ctrl.mSpaceSlideActive);
        drawKeyRect(cr, kr, pressed, compact, false);
        ctrl.mKeys.push_back(std::move(kr));
    };

    const float topY = compact ? 2.0f : 4.0f;
    const float topH = compact ? 32.0f : 40.0f;
    const bool composing = (ctrl.mMode == KeyboardMode::Pinyin26 && !ctrl.mPreedit.empty());

    if (!composing) {
        const float btnW = compact ? 64.0f : 74.0f;
        const float boxX = 6.0f + btnW + 6.0f;
        const float boxW = std::max(120.0f, W - 2.0f * (btnW + 12.0f));
        addKey(6.0f, topY, btnW, topH, "取消", "__CANCEL__", 1);
        drawInputBox(ctrl, cr, boxX, topY, boxW, topH, compact, true);
        addKey(W - 6.0f - btnW, topY, btnW, topH, "确定", "__CONFIRM__", 2);
    } else {
        // In-place top bar morph: [pinyin capsule] [scrollable candidate strip] [▾] [✕] [确定]
        std::string capText = ctrl.mFixedPrefix +
                              (ctrl.mDisplayPinyin.empty() ? ctrl.mPreedit : ctrl.mDisplayPinyin);
        openfalcon::selectUiFontFace(cr, uiFontFamily().c_str(), CAIRO_FONT_SLANT_NORMAL, CAIRO_FONT_WEIGHT_BOLD);
        cairo_set_font_size(cr, compact ? 13.5 : 15.0);
        float capW = std::clamp(static_cast<float>(textAdvance(cr, capText)) + 18.0f,
                                compact ? 64.0f : 74.0f,
                                std::min(190.0f, W * 0.24f));
        addKey(6.0f, topY, capW, topH, capText, "__COMMIT_RAW_PREEDIT__", 4);

        const float confirmW = compact ? 60.0f : 68.0f;
        const float clearPyW = compact ? 30.0f : 34.0f;
        const float expandW = compact ? 32.0f : 36.0f;
        const float rightAreaW = confirmW + clearPyW + expandW + 12.0f;
        float stripX = 6.0f + capW + 6.0f;
        float stripW = std::max(80.0f, W - stripX - rightAreaW - 6.0f);

        ctrl.mCandStripRect = RectF{stripX, topY, stripW, topH};
        roundedPath(cr, stripX, topY, stripW, topH, compact ? 6.0 : 8.0);
        cairo_set_source_rgba(cr, 0.045, 0.048, 0.058, 1.0);
        cairo_fill_preserve(cr);
        cairo_set_source_rgba(cr, 0.16, 0.17, 0.20, 1.0);
        cairo_set_line_width(cr, 1.0);
        cairo_stroke(cr);

        cairo_save(cr);
        cairo_rectangle(cr, stripX + 3.0, topY + 2.0, stripW - 6.0, topH - 4.0);
        cairo_clip(cr);
        openfalcon::selectUiFontFace(cr, uiFontFamily().c_str(), CAIRO_FONT_SLANT_NORMAL, CAIRO_FONT_WEIGHT_NORMAL);
        cairo_set_font_size(cr, compact ? 15.5 : 18.0);
        cairo_font_extents_t fext{};
        cairo_font_extents(cr, &fext);

        float curX = stripX + 6.0f - ctrl.mCandScrollX;
        float totalContentW = 8.0f;
        for (size_t i = 0; i < ctrl.mCandidates.size(); ++i) {
            const auto &cand = ctrl.mCandidates[i];
            double tw = textAdvance(cr, cand.text);
            float pillW = static_cast<float>(tw) + (compact ? 16.0f : 20.0f);
            RectF pr{curX, topY + 3.0f, pillW, topH - 6.0f};
            if (pr.x + pr.w >= stripX && pr.x <= stripX + stripW) {
                roundedPath(cr, pr.x, pr.y, pr.w, pr.h, compact ? 5.0 : 6.5);
                if (i == 0) {
                    cairo_set_source_rgba(cr, 0.06, 0.24, 0.48, 1.0);
                    cairo_fill_preserve(cr);
                    cairo_set_source_rgba(cr, 0.16, 0.56, 1.0, 0.95);
                } else {
                    cairo_set_source_rgba(cr, 0.09, 0.095, 0.11, 1.0);
                    cairo_fill_preserve(cr);
                    cairo_set_source_rgba(cr, 0.19, 0.20, 0.23, 1.0);
                }
                cairo_set_line_width(cr, 1.0);
                cairo_stroke(cr);

                cairo_set_source_rgba(cr, i == 0 ? 1.0 : 0.94, i == 0 ? 1.0 : 0.94, i == 0 ? 1.0 : 0.96, 1.0);
                cairo_move_to(cr, pr.x + (pillW - tw) * 0.5,
                              pr.y + (pr.h + fext.ascent - fext.descent) * 0.5);
                cairo_show_text(cr, cand.text.c_str());
                ctrl.mCandStripItems.push_back(HitItem{pr, static_cast<int>(i), cand.text});
            }
            curX += pillW + 5.0f;
            totalContentW += pillW + 5.0f;
        }
        ctrl.mCandMaxScrollX = std::max(0.0f, totalContentW - stripW);
        if (ctrl.mCandScrollX > ctrl.mCandMaxScrollX) ctrl.mCandScrollX = ctrl.mCandMaxScrollX;
        cairo_restore(cr);

        float rx = stripX + stripW + 5.0f;
        addKey(rx, topY, expandW, topH, ctrl.mCandExpanded ? "__ICON_UP__" : "__ICON_DOWN__", "__EXPAND_CANDS__", 1);
        rx += expandW + 4.0f;
        addKey(rx, topY, clearPyW, topH, "__ICON_CLOSE__", "__CLEAR_PREEDIT__", 1);
        rx += clearPyW + 4.0f;
        addKey(rx, topY, confirmW, topH, "确定", "__CONFIRM__", 2);
    }

    const float usableW = W - 12.0f;
    const float gapX = 4.0f;
    const float gapY = compact ? 3.0f : 4.0f;
    const float y0 = topY + topH + (compact ? 4.0f : 6.0f);
    const float bottomPad = compact ? 2.0f : 4.0f;
    const float kh = std::clamp((H - y0 - bottomPad - 3.0f * gapY) / 4.0f,
                                compact ? 24.0f : 36.0f, 54.0f);

    // Expanded candidate grid replaces keyboard area temporarily
    if (composing && ctrl.mCandExpanded) {
        const float ctrlColW = compact ? 64.0f : 74.0f;
        const float gridX = 6.0f;
        const float gridW = usableW - ctrlColW - 6.0f;
        const float gridH = H - y0 - bottomPad;
        ctrl.mCandGridRect = RectF{gridX, y0, gridW, gridH};

        roundedPath(cr, gridX, y0, gridW, gridH, 7.0);
        cairo_set_source_rgba(cr, 0.045, 0.048, 0.056, 1.0);
        cairo_fill_preserve(cr);
        cairo_set_source_rgba(cr, 0.16, 0.17, 0.20, 1.0);
        cairo_set_line_width(cr, 1.0);
        cairo_stroke(cr);

        cairo_save(cr);
        cairo_rectangle(cr, gridX + 3.0, y0 + 3.0, gridW - 6.0, gridH - 6.0);
        cairo_clip(cr);

        openfalcon::selectUiFontFace(cr, uiFontFamily().c_str(), CAIRO_FONT_SLANT_NORMAL, CAIRO_FONT_WEIGHT_NORMAL);
        cairo_set_font_size(cr, compact ? 15.5 : 18.0);
        cairo_font_extents_t fext{};
        cairo_font_extents(cr, &fext);

        const float cellH = compact ? 32.0f : 40.0f;
        const float cellGap = 5.0f;
        float cx = gridX + 6.0f;
        float cy = y0 + 6.0f - ctrl.mCandGridScrollY;
        float totalH = cellH + 12.0f;

        for (size_t i = 0; i < ctrl.mCandidates.size(); ++i) {
            const auto &cand = ctrl.mCandidates[i];
            double tw = textAdvance(cr, cand.text);
            float cw = std::clamp(static_cast<float>(tw) + 26.0f, 56.0f, gridW - 14.0f);
            if (cx + cw > gridX + gridW - 6.0f && cx > gridX + 8.0f) {
                cx = gridX + 6.0f;
                cy += cellH + cellGap;
                totalH += cellH + cellGap;
            }
            RectF crct{cx, cy, cw, cellH};
            if (crct.y + crct.h >= y0 && crct.y <= y0 + gridH) {
                roundedPath(cr, crct.x, crct.y, crct.w, crct.h, 6.0);
                if (i == 0) {
                    cairo_set_source_rgba(cr, 0.06, 0.24, 0.48, 1.0);
                    cairo_fill_preserve(cr);
                    cairo_set_source_rgba(cr, 0.16, 0.56, 1.0, 0.95);
                } else {
                    cairo_set_source_rgba(cr, 0.085, 0.088, 0.102, 1.0);
                    cairo_fill_preserve(cr);
                    cairo_set_source_rgba(cr, 0.18, 0.19, 0.22, 1.0);
                }
                cairo_set_line_width(cr, 1.0);
                cairo_stroke(cr);

                cairo_set_source_rgba(cr, 0.96, 0.97, 0.99, 1.0);
                std::string label = (tw > cw - 12.0) ? fitTextEllipsis(cr, cand.text, cw - 12.0) : cand.text;
                double drawTw = (label.size() == cand.text.size()) ? tw : textAdvance(cr, label);
                cairo_move_to(cr, crct.x + std::max(6.0, (cw - drawTw) * 0.5),
                              crct.y + (cellH + fext.ascent - fext.descent) * 0.5);
                cairo_show_text(cr, label.c_str());
                ctrl.mCandGridItems.push_back(HitItem{crct, static_cast<int>(i), cand.text});
            }
            cx += cw + cellGap;
        }
        ctrl.mCandGridMaxScrollY = std::max(0.0f, totalH - gridH);
        if (ctrl.mCandGridScrollY > ctrl.mCandGridMaxScrollY) ctrl.mCandGridScrollY = ctrl.mCandGridMaxScrollY;
        drawScrollbarThumb(cr, gridX + gridW - 4.5f, y0 + 4.0f, gridH - 8.0f,
                           ctrl.mCandGridScrollY, ctrl.mCandGridMaxScrollY);
        cairo_restore(cr);

        const float rx = gridX + gridW + 6.0f;
        const float bH = (gridH - 3.0f * gapY) / 4.0f;
        addKey(rx, y0, ctrlColW, bH, "退格", "__BACKSPACE__", 1);
        addKey(rx, y0 + bH + gapY, ctrlColW, bH, "上页", "__GRID_PAGE_UP__", 1);
        addKey(rx, y0 + 2.0f * (bH + gapY), ctrlColW, bH, "下页", "__GRID_PAGE_DOWN__", 1);
        addKey(rx, y0 + 3.0f * (bH + gapY), ctrlColW, bH, "返回", "__EXPAND_CANDS__", 2);
        return;
    }

    const float kw = (usableW - 9.0f * gapX) / 10.0f;
    const float sideW = std::round(W * 0.128f);

    if (ctrl.mMode == KeyboardMode::SymNum) {
        static const char *kNumRow[10] = {"1","2","3","4","5","6","7","8","9","0"};
        static const char *kSymP0R1[10] = {"，","。","？","！","、","：","；","“","”","（"};
        static const char *kSymP0R2[8]  = {"）","《","》","…","—","~","@","#"};
        static const char *kSymP1R1[10] = {"-","_","/","\\","|","+","=","*","&","^"};
        static const char *kSymP1R2[8]  = {"[","]","{","}","<",">","$","%"};

        const char *const *r1 = (ctrl.mSymPage == 0) ? kSymP0R1 : kSymP1R1;
        const char *const *r2 = (ctrl.mSymPage == 0) ? kSymP0R2 : kSymP1R2;

        for (int i = 0; i < 10; ++i) {
            addKey(6.0f + i * (kw + gapX), y0, kw, kh, kNumRow[i], std::string("INS:") + kNumRow[i]);
        }
        float y1 = y0 + kh + gapY;
        for (int i = 0; i < 10; ++i) {
            addKey(6.0f + i * (kw + gapX), y1, kw, kh, r1[i], std::string("INS:") + r1[i]);
        }
        float y2 = y1 + kh + gapY;
        float r2Span = usableW - (sideW + 6.0f);
        float kw2 = (r2Span - 7.0f * gapX) / 8.0f;
        for (int i = 0; i < 8; ++i) {
            addKey(6.0f + i * (kw2 + gapX), y2, kw2, kh, r2[i], std::string("INS:") + r2[i]);
        }
        addKey(W - 6.0f - sideW, y2, sideW, kh, "退格", "__BACKSPACE__", 1);

        float y3 = y0 + 3.0f * (kh + gapY);
        float retW = std::round(W * 0.135f);
        float pageW = std::round(W * 0.125f);
        float voiceW = std::round(W * 0.130f);
        float clearW = std::round(W * 0.145f);
        float spW = std::max(80.0f, usableW - 4.0f * gapX - retW - pageW - voiceW - clearW);
        float cx = 6.0f;
        addKey(cx, y3, retW, kh, "返回", "__MODE_SYM__", 2); cx += retW + gapX;
        addKey(cx, y3, pageW, kh, ctrl.mSymPage == 0 ? "1/2 页" : "2/2 页", "__SYM_PAGE__", 1); cx += pageW + gapX;
        std::string vLbl = ctrl.mVoiceRecording ? "● 结束" : (ctrl.mVoiceTranscribing ? "识别中" : "语音");
        addKey(cx, y3, voiceW, kh, vLbl, "__VOICE_TOGGLE__", ctrl.mVoiceRecording ? 3 : 1); cx += voiceW + gapX;
        addKey(cx, y3, spW, kh, "空格", "__SPACE__", 0); cx += spW + gapX;
        addKey(cx, y3, clearW, kh, ctrl.mHasUndo ? "撤销" : "清空",
               ctrl.mHasUndo ? "__UNDO_CLEAR__" : "__CLEAR__", ctrl.mHasUndo ? 4 : 1);
        return;
    }

    // Pinyin26 or English26
    static const char *kRow0[10] = {"q","w","e","r","t","y","u","i","o","p"};
    static const char *kRow0Up[10] = {"Q","W","E","R","T","Y","U","I","O","P"};
    static const char *kRow0Alt[10] = {"1","2","3","4","5","6","7","8","9","0"};

    static const char *kRow1[9] = {"a","s","d","f","g","h","j","k","l"};
    static const char *kRow1Up[9] = {"A","S","D","F","G","H","J","K","L"};
    static const char *kRow1Alt[9] = {"-","/",":",";","(",")","@","\"","?"};

    static const char *kRow2[7] = {"z","x","c","v","b","n","m"};
    static const char *kRow2Up[7] = {"Z","X","C","V","B","N","M"};
    static const char *kRow2Alt[7] = {"~","!","&","*","+","=","#"};

    const bool isPinyin = (ctrl.mMode == KeyboardMode::Pinyin26);
    const bool upper = (!isPinyin && ctrl.mShiftState != ShiftState::Lower);

    for (int i = 0; i < 10; ++i) {
        std::string lbl = upper ? kRow0Up[i] : kRow0[i];
        std::string act = isPinyin ? (std::string("PY26:") + kRow0[i]) : (std::string("INS:") + kRow0[i]);
        addKey(6.0f + i * (kw + gapX), y0, kw, kh, lbl, act, 0,
               kRow0Alt[i], std::string("INS:") + kRow0Alt[i], kRow0[i][0]);
    }
    float y1 = y0 + kh + gapY;
    float r1Start = 6.0f + (kw + gapX) * 0.5f;
    for (int i = 0; i < 9; ++i) {
        std::string lbl = upper ? kRow1Up[i] : kRow1[i];
        std::string act = isPinyin ? (std::string("PY26:") + kRow1[i]) : (std::string("INS:") + kRow1[i]);
        addKey(r1Start + i * (kw + gapX), y1, kw, kh, lbl, act, 0,
               kRow1Alt[i], std::string("INS:") + kRow1Alt[i], kRow1[i][0]);
    }
    float y2 = y1 + kh + gapY;
    if (isPinyin) {
        if (composing) {
            addKey(6.0f, y2, sideW, kh, "' 分词", "__APOSTROPHE__", 1);
        } else {
            addKey(6.0f, y2, sideW, kh, ctrl.mShuangpin ? "双拼·鹤" : "全拼", "__TOGGLE_SHUANGPIN__",
                   ctrl.mShuangpin ? 4 : 1);
        }
    } else {
        const char *shLbl = (ctrl.mShiftState == ShiftState::CapsLock) ? "锁定"
                          : (ctrl.mShiftState == ShiftState::UpperOnce ? "大写" : "小写");
        addKey(6.0f, y2, sideW, kh, shLbl, "__SHIFT__",
               ctrl.mShiftState != ShiftState::Lower ? 4 : 1);
    }

    float r2Start = 6.0f + sideW + 6.0f;
    float r2Span = usableW - 2.0f * (sideW + 6.0f);
    float kw2 = (r2Span - 6.0f * gapX) / 7.0f;
    for (int i = 0; i < 7; ++i) {
        std::string lbl = upper ? kRow2Up[i] : kRow2[i];
        std::string act = isPinyin ? (std::string("PY26:") + kRow2[i]) : (std::string("INS:") + kRow2[i]);
        addKey(r2Start + i * (kw2 + gapX), y2, kw2, kh, lbl, act, 0,
               kRow2Alt[i], std::string("INS:") + kRow2Alt[i], kRow2[i][0]);
    }
    addKey(W - 6.0f - sideW, y2, sideW, kh, "退格", "__BACKSPACE__", 1);

    // Row 3
    float y3 = y0 + 3.0f * (kh + gapY);
    std::string voiceLabel = ctrl.mVoiceRecording ? "● 结束"
                           : (ctrl.mVoiceTranscribing ? "识别中" : "语音");
    float langW = std::round(W * 0.105f);
    float symW = std::round(W * 0.095f);
    float layoutW = std::round(W * 0.092f);
    float voiceW = std::round(W * 0.105f);
    float punctW = std::round(W * 0.068f);
    float clearW = std::round(W * 0.108f);
    float spaceW = std::max(80.0f, usableW - 7.0f * gapX - langW - symW - layoutW - voiceW - 2.0f * punctW - clearW);

    float cx = 6.0f;
    addKey(cx, y3, langW, kh, isPinyin ? "中/英" : "英/中", "__LANG_TOGGLE__", 1);
    cx += langW + gapX;
    addKey(cx, y3, symW, kh, "123符", "__MODE_SYM__", 1);
    cx += symW + gapX;
    addKey(cx, y3, layoutW, kh, "9键", "__SWITCH_LAYOUT__", 1);
    cx += layoutW + gapX;
    addKey(cx, y3, voiceW, kh, voiceLabel, "__VOICE_TOGGLE__", ctrl.mVoiceRecording ? 3 : 1);
    cx += voiceW + gapX;
    addKey(cx, y3, punctW, kh, isPinyin ? "，" : ",", isPinyin ? "INS:，" : "INS:,", 0,
           isPinyin ? "、" : "_", isPinyin ? "INS:、" : "INS:_");
    cx += punctW + gapX;
    std::string spLbl = ctrl.mSpaceSlideActive ? "< 光标 >"
                      : (composing ? "空格 · 选词" : (isPinyin ? "空格 · 滑移光标" : "Space"));
    addKey(cx, y3, spaceW, kh, spLbl, "__SPACE__", ctrl.mSpaceSlideActive ? 4 : 0);
    cx += spaceW + gapX;
    addKey(cx, y3, punctW, kh, isPinyin ? "。" : ".", isPinyin ? "INS:。" : "INS:.", 0,
           isPinyin ? "？" : "/", isPinyin ? "INS:？" : "INS:/");
    cx += punctW + gapX;
    addKey(cx, y3, clearW, kh, ctrl.mHasUndo ? "撤销" : "清空",
           ctrl.mHasUndo ? "__UNDO_CLEAR__" : "__CLEAR__", ctrl.mHasUndo ? 4 : 1);
}

void ImePainter::paint9KeySplitLayout(ImeController &ctrl, cairo_t *cr, float W, float H, bool compact) {
    auto addKey = [&](float x, float y, float w, float h, const std::string &lbl,
                      const std::string &act, uint8_t style = 0,
                      const std::string &subLbl = "",
                      const std::string &altLbl = "", const std::string &altAct = "",
                      bool is9Main = false) {
        KeyRect kr;
        kr.x = x; kr.y = y; kr.w = w; kr.h = h;
        kr.label = lbl;
        kr.subLabel = subLbl;
        kr.action = act;
        kr.altUpLabel = altLbl;
        kr.altUpAction = altAct;
        kr.style = style;
        bool pressed = (ctrl.mTouchDown && ctrl.mPressedAction == act && !ctrl.mSpaceSlideActive);
        drawKeyRect(cr, kr, pressed, compact, is9Main);
        ctrl.mKeys.push_back(std::move(kr));
    };

    const float pad = 6.0f;
    const float splitGap = 8.0f;
    const float usableW = W - 2.0f * pad - splitGap;
    const float wsW = std::round(usableW * 0.46f);
    const float kpW = usableW - wsW;

    const float wsX = ctrl.mHandMirrored ? (pad + kpW + splitGap) : pad;
    const float kpX = ctrl.mHandMirrored ? pad : (pad + wsW + splitGap);

    const float topY = compact ? 2.0f : 4.0f;
    const float botPad = compact ? 2.0f : 4.0f;
    const float topH = compact ? 30.0f : 38.0f;
    const float botH = compact ? 28.0f : 34.0f;
    const float botY = H - botPad - botH;

    // 1. Workspace half: top bar [取消] [InputBox]
    const float cancelW = compact ? 48.0f : 56.0f;
    addKey(wsX, topY, cancelW, topH, "取消", "__CANCEL__", 1);
    drawInputBox(ctrl, cr, wsX + cancelW + 5.0f, topY, wsW - cancelW - 5.0f, topH, compact, false);

    // 2. Workspace middle area
    const float midY = topY + topH + (compact ? 4.0f : 5.0f);
    const float midH = std::max(44.0f, botY - midY - (compact ? 4.0f : 5.0f));
    const bool isNum9 = (ctrl.mMode == KeyboardMode::NumPad9);
    const bool composing = (!isNum9 && !ctrl.mPreedit.empty());

    if (composing) {
        // Left T9 syllable filter column + Right multi-row candidate grid
        float filterW = std::clamp(std::round(wsW * 0.27f), 68.0f, 104.0f);
        float cGridX = wsX + filterW + 5.0f;
        float cGridW = std::max(80.0f, wsW - filterW - 5.0f);

        // Filter column
        ctrl.mFilterColRect = RectF{wsX, midY, filterW, midH};
        roundedPath(cr, wsX, midY, filterW, midH, 6.0);
        cairo_set_source_rgba(cr, 0.045, 0.048, 0.058, 1.0);
        cairo_fill_preserve(cr);
        cairo_set_source_rgba(cr, 0.16, 0.17, 0.20, 1.0);
        cairo_set_line_width(cr, 1.0);
        cairo_stroke(cr);

        cairo_save(cr);
        cairo_rectangle(cr, wsX + 2.0, midY + 2.0, filterW - 4.0, midH - 4.0);
        cairo_clip(cr);
        openfalcon::selectUiFontFace(cr, uiFontFamily().c_str(), CAIRO_FONT_SLANT_NORMAL, CAIRO_FONT_WEIGHT_NORMAL);
        cairo_set_font_size(cr, compact ? 13.0 : 15.0);
        cairo_font_extents_t fext{};
        cairo_font_extents(cr, &fext);

        const float itemH = compact ? 25.0f : 30.0f;
        float fy = midY + 3.0f - ctrl.mFilterScrollY;
        float totalFilterH = 6.0f;
        for (size_t i = 0; i < ctrl.mSyllableFilters.size(); ++i) {
            const auto &sf = ctrl.mSyllableFilters[i];
            RectF fr{wsX + 3.0f, fy, filterW - 6.0f, itemH - 2.0f};
            bool isLocked = (!ctrl.mLockedT9Syllable.empty() && ctrl.mLockedT9Syllable == sf.syllable);
            if (fr.y + fr.h >= midY && fr.y <= midY + midH) {
                roundedPath(cr, fr.x, fr.y, fr.w, fr.h, 4.5);
                if (isLocked) {
                    cairo_set_source_rgba(cr, 0.06, 0.26, 0.52, 1.0);
                    cairo_fill_preserve(cr);
                    cairo_set_source_rgba(cr, 0.18, 0.58, 1.0, 0.95);
                } else {
                    cairo_set_source_rgba(cr, 0.085, 0.09, 0.105, 1.0);
                    cairo_fill_preserve(cr);
                    cairo_set_source_rgba(cr, 0.17, 0.18, 0.21, 1.0);
                }
                cairo_set_line_width(cr, 1.0);
                cairo_stroke(cr);

                double tw = textAdvance(cr, sf.syllable);
                cairo_set_source_rgba(cr, isLocked ? 1.0 : 0.90, isLocked ? 1.0 : 0.92, isLocked ? 1.0 : 0.96, 1.0);
                cairo_move_to(cr, fr.x + (fr.w - tw) * 0.5,
                              fr.y + (fr.h + fext.ascent - fext.descent) * 0.5);
                cairo_show_text(cr, sf.syllable.c_str());
                ctrl.mFilterItems.push_back(HitItem{fr, static_cast<int>(i), sf.syllable});
            }
            fy += itemH;
            totalFilterH += itemH;
        }
        ctrl.mFilterMaxScrollY = std::max(0.0f, totalFilterH - midH);
        if (ctrl.mFilterScrollY > ctrl.mFilterMaxScrollY) ctrl.mFilterScrollY = ctrl.mFilterMaxScrollY;
        drawScrollbarThumb(cr, wsX + filterW - 3.5f, midY + 3.0f, midH - 6.0f,
                           ctrl.mFilterScrollY, ctrl.mFilterMaxScrollY);
        cairo_restore(cr);

        // Right candidate multi-row grid + preview header
        ctrl.mCandGridRect = RectF{cGridX, midY, cGridW, midH};
        roundedPath(cr, cGridX, midY, cGridW, midH, 6.0);
        cairo_set_source_rgba(cr, 0.045, 0.048, 0.058, 1.0);
        cairo_fill_preserve(cr);
        cairo_set_source_rgba(cr, 0.16, 0.17, 0.20, 1.0);
        cairo_set_line_width(cr, 1.0);
        cairo_stroke(cr);

        cairo_save(cr);
        cairo_rectangle(cr, cGridX + 2.0, midY + 2.0, cGridW - 4.0, midH - 4.0);
        cairo_clip(cr);

        // Compact pinyin preview header inside candidate grid
        const float hdrH = compact ? 18.0f : 22.0f;
        openfalcon::selectUiFontFace(cr, uiFontFamily().c_str(), CAIRO_FONT_SLANT_NORMAL, CAIRO_FONT_WEIGHT_BOLD);
        cairo_set_font_size(cr, compact ? 11.5 : 13.0);
        cairo_set_source_rgba(cr, 0.36, 0.72, 1.0, 1.0);
        std::string pyPreview = fitTextEllipsis(cr, ctrl.mDisplayPinyin, cGridW - 14.0);
        cairo_move_to(cr, cGridX + 7.0, midY + hdrH - 4.0);
        cairo_show_text(cr, pyPreview.c_str());

        openfalcon::selectUiFontFace(cr, uiFontFamily().c_str(), CAIRO_FONT_SLANT_NORMAL, CAIRO_FONT_WEIGHT_NORMAL);
        cairo_set_font_size(cr, compact ? 14.5 : 17.0);
        cairo_font_extents_t cfext{};
        cairo_font_extents(cr, &cfext);

        const float cellH = compact ? 27.0f : 34.0f;
        const float cellGap = 4.0f;
        float gx = cGridX + 5.0f;
        float gy = midY + hdrH + 2.0f - ctrl.mCandGridScrollY;
        float totalCandH = hdrH + cellH + 8.0f;

        cairo_save(cr);
        cairo_rectangle(cr, cGridX + 2.0, midY + hdrH,
                        std::max(0.0f, cGridW - 4.0f),
                        std::max(0.0f, midH - hdrH - 2.0f));
        cairo_clip(cr);

        for (size_t i = 0; i < ctrl.mCandidates.size(); ++i) {
            const auto &cand = ctrl.mCandidates[i];
            double tw = textAdvance(cr, cand.text);
            float cw = std::clamp(static_cast<float>(tw) + 18.0f, 40.0f, cGridW - 12.0f);
            if (gx + cw > cGridX + cGridW - 5.0f && gx > cGridX + 7.0f) {
                gx = cGridX + 5.0f;
                gy += cellH + cellGap;
                totalCandH += cellH + cellGap;
            }
            RectF crct{gx, gy, cw, cellH};
            if (crct.y + crct.h > midY + hdrH && crct.y <= midY + midH) {
                roundedPath(cr, crct.x, crct.y, crct.w, crct.h, 5.0);
                if (i == 0) {
                    cairo_set_source_rgba(cr, 0.06, 0.24, 0.48, 1.0);
                    cairo_fill_preserve(cr);
                    cairo_set_source_rgba(cr, 0.16, 0.56, 1.0, 0.95);
                } else {
                    cairo_set_source_rgba(cr, 0.085, 0.09, 0.105, 1.0);
                    cairo_fill_preserve(cr);
                    cairo_set_source_rgba(cr, 0.18, 0.19, 0.22, 1.0);
                }
                cairo_set_line_width(cr, 1.0);
                cairo_stroke(cr);

                cairo_set_source_rgba(cr, 0.96, 0.97, 0.99, 1.0);
                std::string label = (tw > cw - 10.0) ? fitTextEllipsis(cr, cand.text, cw - 10.0) : cand.text;
                double drawTw = (label.size() == cand.text.size()) ? tw : textAdvance(cr, label);
                cairo_move_to(cr, crct.x + std::max(5.0, (cw - drawTw) * 0.5),
                              crct.y + (cellH + cfext.ascent - cfext.descent) * 0.5);
                cairo_show_text(cr, label.c_str());
                RectF hitRect = crct;
                if (hitRect.y < midY + hdrH) {
                    float trim = (midY + hdrH) - hitRect.y;
                    hitRect.y += trim;
                    hitRect.h = std::max(0.0f, hitRect.h - trim);
                }
                if (hitRect.h > 2.0f) {
                    ctrl.mCandGridItems.push_back(HitItem{hitRect, static_cast<int>(i), cand.text});
                }
            }
            gx += cw + cellGap;
        }
        cairo_restore(cr);
        ctrl.mCandGridMaxScrollY = std::max(0.0f, totalCandH - (midH - hdrH));
        if (ctrl.mCandGridScrollY > ctrl.mCandGridMaxScrollY) ctrl.mCandGridScrollY = ctrl.mCandGridMaxScrollY;
        drawScrollbarThumb(cr, cGridX + cGridW - 3.5f, midY + hdrH + 2.0f, midH - hdrH - 4.0f,
                           ctrl.mCandGridScrollY, ctrl.mCandGridMaxScrollY);
        cairo_restore(cr);
    } else {
        // Idle workspace middle: prediction strip (if available) + quick punctuation grid
        roundedPath(cr, wsX, midY, wsW, midH, 6.0);
        cairo_set_source_rgba(cr, 0.04, 0.042, 0.052, 1.0);
        cairo_fill_preserve(cr);
        cairo_set_source_rgba(cr, 0.14, 0.15, 0.18, 1.0);
        cairo_set_line_width(cr, 1.0);
        cairo_stroke(cr);

        float curY = midY + 4.0f;
        if (!isNum9 && !ctrl.mPredictions.empty() && midH >= 64.0f) {
            float prH = compact ? 24.0f : 30.0f;
            ctrl.mPredStripRect = RectF{wsX + 4.0f, curY, wsW - 8.0f, prH};
            openfalcon::selectUiFontFace(cr, uiFontFamily().c_str(), CAIRO_FONT_SLANT_NORMAL, CAIRO_FONT_WEIGHT_NORMAL);
            cairo_set_font_size(cr, compact ? 13.5 : 15.5);
            cairo_font_extents_t pfext{};
            cairo_font_extents(cr, &pfext);
            float px = wsX + 4.0f;
            for (size_t i = 0; i < ctrl.mPredictions.size() && i < 6; ++i) {
                const std::string &pred = ctrl.mPredictions[i];
                double tw = textAdvance(cr, pred);
                float pw = static_cast<float>(tw) + 14.0f;
                if (px + pw > wsX + wsW - 4.0f) break;
                RectF pr{px, curY, pw, prH};
                roundedPath(cr, pr.x, pr.y, pr.w, pr.h, 5.0);
                cairo_set_source_rgba(cr, 0.09, 0.11, 0.15, 1.0);
                cairo_fill_preserve(cr);
                cairo_set_source_rgba(cr, 0.22, 0.26, 0.34, 1.0);
                cairo_set_line_width(cr, 1.0);
                cairo_stroke(cr);
                cairo_set_source_rgba(cr, 0.92, 0.94, 0.98, 1.0);
                cairo_move_to(cr, pr.x + 7.0, pr.y + (pr.h + pfext.ascent - pfext.descent) * 0.5);
                cairo_show_text(cr, pred.c_str());
                ctrl.mPredItems.push_back(HitItem{pr, static_cast<int>(i), pred});
                px += pw + 4.0f;
            }
            curY += prH + 4.0f;
        }

        // Quick punctuation / operator buttons filling remaining midH
        static const char *kQuickZh[6] = {"，", "。", "？", "！", "、", "："};
        static const char *kQuickNum[6] = {"+", "-", "*", "/", ":", "@"};
        const char *const *qArr = isNum9 ? kQuickNum : kQuickZh;
        float remH = std::max(24.0f, midY + midH - 4.0f - curY);
        float qRowH = std::min(compact ? 32.0f : 40.0f, remH);
        float qW = (wsW - 8.0f - 5.0f * 4.0f) / 6.0f;
        for (int i = 0; i < 6; ++i) {
            addKey(wsX + 4.0f + i * (qW + 4.0f), curY + (remH - qRowH) * 0.5f,
                   qW, qRowH, qArr[i], std::string("INS:") + qArr[i], 0);
        }
    }

    // 3. Workspace bottom bar
    {
        const float bGap = 4.0f;
        const float k26W = std::round(wsW * 0.19f);
        const float symW = std::round(wsW * 0.14f);
        const float mirW = std::round(wsW * 0.16f);
        const float clrW = std::round(wsW * 0.21f);
        const float vW = std::max(44.0f, wsW - 4.0f * bGap - k26W - symW - mirW - clrW);
        float bx = wsX;
        addKey(bx, botY, k26W, botH, "26键", "__SWITCH_LAYOUT__", 1); bx += k26W + bGap;
        addKey(bx, botY, symW, botH, "符", "__MODE_SYM__", 1); bx += symW + bGap;
        std::string vLbl = ctrl.mVoiceRecording ? "● 结束" : (ctrl.mVoiceTranscribing ? "识别中" : "语音");
        addKey(bx, botY, vW, botH, vLbl, "__VOICE_TOGGLE__", ctrl.mVoiceRecording ? 3 : 1); bx += vW + bGap;
        addKey(bx, botY, mirW, botH, "换手", "__TOGGLE_MIRROR__", ctrl.mHandMirrored ? 4 : 1); bx += mirW + bGap;
        addKey(bx, botY, clrW, botH, ctrl.mHasUndo ? "撤销" : "清空",
               ctrl.mHasUndo ? "__UNDO_CLEAR__" : "__CLEAR__", ctrl.mHasUndo ? 4 : 1);
    }

    // 4. Right Keypad half: 4 columns x 4 rows big touch keys
    const float kGapX = 4.0f;
    const float kGapY = compact ? 3.0f : 4.0f;
    const float kRowH = std::max(24.0f, (H - topY - botPad - 3.0f * kGapY) / 4.0f);
    const float numColW = std::round((kpW - 3.0f * kGapX) * 0.252f);
    const float actColW = kpW - 3.0f * kGapX - 3.0f * numColW;

    if (isNum9) {
        static const char *kNumGrid[3][3] = {
            {"1", "2", "3"},
            {"4", "5", "6"},
            {"7", "8", "9"}
        };
        for (int r = 0; r < 3; ++r) {
            float ry = topY + r * (kRowH + kGapY);
            for (int c = 0; c < 3; ++c) {
                addKey(kpX + c * (numColW + kGapX), ry, numColW, kRowH,
                       kNumGrid[r][c], std::string("INS:") + kNumGrid[r][c], 0);
            }
        }
        float r3y = topY + 3.0f * (kRowH + kGapY);
        addKey(kpX, r3y, numColW, kRowH, ".", "INS:.", 0);
        addKey(kpX + numColW + kGapX, r3y, numColW, kRowH, "0", "INS:0", 0);
        addKey(kpX + 2.0f * (numColW + kGapX), r3y, numColW, kRowH, "-", "INS:-", 0);
    } else {
        struct T9Def { const char *letters; const char *digit; const char *act; };
        static const T9Def kT9Grid[3][3] = {
            {{"，。？", "1", "__T9_PUNCT_1__"}, {"ABC", "2", "T9:2"}, {"DEF", "3", "T9:3"}},
            {{"GHI",   "4", "T9:4"},           {"JKL", "5", "T9:5"}, {"MNO", "6", "T9:6"}},
            {{"PQRS",  "7", "T9:7"},           {"TUV", "8", "T9:8"}, {"WXYZ","9", "T9:9"}}
        };
        for (int r = 0; r < 3; ++r) {
            float ry = topY + r * (kRowH + kGapY);
            for (int c = 0; c < 3; ++c) {
                const auto &d = kT9Grid[r][c];
                addKey(kpX + c * (numColW + kGapX), ry, numColW, kRowH,
                       d.letters, d.act, 0, d.digit, d.digit, std::string("INS:") + d.digit, true);
            }
        }
        float r3y = topY + 3.0f * (kRowH + kGapY);
        addKey(kpX, r3y, numColW, kRowH, composing ? "' 分词" : "。", "__APOSTROPHE__", 1);
        addKey(kpX + numColW + kGapX, r3y, numColW, kRowH,
               ctrl.mSpaceSlideActive ? "< 光标 >" : (composing ? "选词" : "空格"),
               "__SPACE__", ctrl.mSpaceSlideActive ? 4 : 0, "0", "0", "INS:0", !ctrl.mSpaceSlideActive);
        addKey(kpX + 2.0f * (numColW + kGapX), r3y, numColW, kRowH, "123", "__MODE_NUM9__", 1);
    }

    // 4th column: Action stack
    const float actX = kpX + 3.0f * (numColW + kGapX);
    addKey(actX, topY, actColW, kRowH, "__ICON_BS__", "__BACKSPACE__", 1);
    addKey(actX, topY + kRowH + kGapY, actColW, kRowH, isNum9 ? "拼音" : "中/英", "__LANG_TOGGLE__", 1);
    if (composing) {
        addKey(actX, topY + 2.0f * (kRowH + kGapY), actColW, kRowH, "重拼", "__CLEAR_PREEDIT__", 1);
    } else {
        addKey(actX, topY + 2.0f * (kRowH + kGapY), actColW, kRowH, isNum9 ? "26键" : "123",
               isNum9 ? "__SWITCH_LAYOUT__" : "__MODE_NUM9__", 1);
    }
    addKey(actX, topY + 3.0f * (kRowH + kGapY), actColW, kRowH, "确定", "__CONFIRM__", 2);
}

void ImePainter::paintRemoteConfirmOverlay(ImeController &ctrl, cairo_t *cr, float W, float H, bool compact) {
    auto addKey = [&](float x, float y, float w, float h, const std::string &lbl,
                      const std::string &act, uint8_t style) {
        KeyRect kr;
        kr.x = x; kr.y = y; kr.w = w; kr.h = h;
        kr.label = lbl;
        kr.action = act;
        kr.style = style;
        bool pressed = (ctrl.mTouchDown && ctrl.mPressedAction == act);
        drawKeyRect(cr, kr, pressed, compact, false);
        ctrl.mKeys.push_back(std::move(kr));
    };

    const float padX = 8.0f;
    const float topY = compact ? 4.0f : 8.0f;
    const float hdrH = compact ? 24.0f : 32.0f;
    const float botPad = compact ? 4.0f : 8.0f;
    const float btnH = compact ? 34.0f : 44.0f;
    const float btnY = H - botPad - btnH;

    // 1. Header row: [Source pill] 来自「sender」   ...   <N> 字符 (· 多行)
    const std::string srcTag = ctrl.mPendingRemote.source.empty() ? "LocalSend" : ctrl.mPendingRemote.source;
    openfalcon::selectUiFontFace(cr, uiFontFamily().c_str(), CAIRO_FONT_SLANT_NORMAL, CAIRO_FONT_WEIGHT_BOLD);
    cairo_set_font_size(cr, compact ? 12.0 : 14.0);
    double srcTw = textAdvance(cr, srcTag);
    float pillW = static_cast<float>(srcTw) + (compact ? 14.0f : 18.0f);
    roundedPath(cr, padX, topY + 1.0f, pillW, hdrH - 2.0f, compact ? 5.0 : 6.5);
    cairo_set_source_rgba(cr, 0.06, 0.25, 0.50, 1.0);
    cairo_fill_preserve(cr);
    cairo_set_source_rgba(cr, 0.20, 0.62, 1.0, 0.95);
    cairo_set_line_width(cr, 1.0);
    cairo_stroke(cr);

    cairo_font_extents_t pfext{};
    cairo_font_extents(cr, &pfext);
    cairo_set_source_rgba(cr, 0.94, 0.97, 1.0, 1.0);
    cairo_move_to(cr, padX + (pillW - srcTw) * 0.5,
                  topY + 1.0f + ((hdrH - 2.0f) + pfext.ascent - pfext.descent) * 0.5);
    cairo_show_text(cr, srcTag.c_str());

    size_t cpCount = 0;
    for (size_t i = 0; i < ctrl.mPendingRemote.text.size(); ++i) {
        if ((static_cast<unsigned char>(ctrl.mPendingRemote.text[i]) & 0xC0) != 0x80) {
            ++cpCount;
        }
    }
    const bool multiLine = (ctrl.mPendingRemote.text.find('\n') != std::string::npos);
    std::string stats = std::to_string(cpCount) + " 字符" + (multiLine ? " · 多行" : "");

    openfalcon::selectUiFontFace(cr, uiFontFamily().c_str(), CAIRO_FONT_SLANT_NORMAL, CAIRO_FONT_WEIGHT_NORMAL);
    cairo_set_font_size(cr, compact ? 11.5 : 13.5);
    cairo_font_extents_t hfext{};
    cairo_font_extents(cr, &hfext);
    double statsW = textAdvance(cr, stats);
    cairo_set_source_rgba(cr, 0.62, 0.68, 0.78, 1.0);
    cairo_move_to(cr, W - padX - statsW, topY + (hdrH + hfext.ascent - hfext.descent) * 0.5);
    cairo_show_text(cr, stats.c_str());

    float senderX = padX + pillW + 8.0f;
    double senderMaxW = std::max(40.0, static_cast<double>(W - padX) - statsW - 10.0 - senderX);
    std::string senderStr = fitTextEllipsis(cr, "来自「" + ctrl.mPendingRemote.sender + "」", senderMaxW);
    cairo_set_source_rgba(cr, 0.92, 0.94, 0.98, 1.0);
    cairo_move_to(cr, senderX, topY + (hdrH + hfext.ascent - hfext.descent) * 0.5);
    cairo_show_text(cr, senderStr.c_str());

    // 2. Middle preview card
    const float cardY = topY + hdrH + (compact ? 4.0f : 6.0f);
    const float cardH = std::max(44.0f, btnY - cardY - (compact ? 5.0f : 8.0f));
    const float cardW = W - 2.0f * padX;

    roundedPath(cr, padX, cardY, cardW, cardH, compact ? 6.5 : 8.5);
    cairo_set_source_rgba(cr, 0.055, 0.062, 0.078, 1.0);
    cairo_fill_preserve(cr);
    cairo_set_source_rgba(cr, 0.16, 0.58, 1.0, 0.90);
    cairo_set_line_width(cr, 1.25);
    cairo_stroke(cr);

    std::string dispPreview;
    dispPreview.reserve(ctrl.mPendingRemote.text.size() + 16);
    for (char ch : ctrl.mPendingRemote.text) {
        if (ch == '\n') dispPreview += " ↵ ";
        else if (ch == '\r') {}
        else if (ch == '\t') dispPreview.push_back(' ');
        else dispPreview.push_back(ch);
    }

    cairo_save(cr);
    cairo_rectangle(cr, padX + 4.0, cardY + 3.0, cardW - 8.0, cardH - 6.0);
    cairo_clip(cr);

    openfalcon::selectUiFontFace(cr, uiFontFamily().c_str(), CAIRO_FONT_SLANT_NORMAL, CAIRO_FONT_WEIGHT_NORMAL);
    const double prevFontSz = compact ? 14.0 : 17.0;
    cairo_set_font_size(cr, prevFontSz);
    cairo_font_extents_t cfext{};
    cairo_font_extents(cr, &cfext);
    const double lineH = std::max(prevFontSz + 4.0, cfext.height + 2.0);
    const int maxLines = std::clamp<int>(static_cast<int>((cardH - 8.0f) / lineH), 2, 4);
    const double innerW = std::max(40.0, static_cast<double>(cardW) - 20.0);

    // Collect UTF-8 boundaries of dispPreview
    std::vector<size_t> bnd;
    bnd.push_back(0);
    for (size_t p = 0; p < dispPreview.size();) {
        unsigned char uc = static_cast<unsigned char>(dispPreview[p]);
        size_t adv = 1;
        if (uc < 0x80) adv = 1;
        else if ((uc & 0xE0) == 0xC0) adv = 2;
        else if ((uc & 0xF0) == 0xE0) adv = 3;
        else if ((uc & 0xF8) == 0xF0) adv = 4;
        p = std::min(dispPreview.size(), p + adv);
        bnd.push_back(p);
    }

    // Wrap into lines eagerly; track whether text overflows maxLines
    std::vector<std::string> lines;
    size_t curBndIdx = 0;
    bool overflowed = false;
    while (curBndIdx + 1 < bnd.size() && static_cast<int>(lines.size()) < maxLines) {
        size_t startOff = bnd[curBndIdx];
        size_t lo = curBndIdx + 1;
        size_t hi = bnd.size() - 1;
        size_t best = lo;
        while (lo <= hi) {
            size_t mid = lo + (hi - lo) / 2;
            std::string seg = dispPreview.substr(startOff, bnd[mid] - startOff);
            if (textAdvance(cr, seg) <= innerW) {
                best = mid;
                lo = mid + 1;
            } else {
                hi = mid - 1;
            }
        }
        lines.push_back(dispPreview.substr(startOff, bnd[best] - startOff));
        curBndIdx = best;
    }
    if (curBndIdx + 1 < bnd.size()) {
        overflowed = true;
    }

    if (overflowed && maxLines >= 2 && lines.size() == static_cast<size_t>(maxLines)) {
        // Recompute head boundaries only for lines[0 .. maxLines-2], then fill last line with "… " + tail
        size_t headEndOff = 0;
        for (int li = 0; li < maxLines - 1; ++li) {
            headEndOff += lines[static_cast<size_t>(li)].size();
        }
        std::string tailPool = dispPreview.substr(headEndOff);
        std::vector<size_t> tbnd;
        tbnd.push_back(0);
        for (size_t p = 0; p < tailPool.size();) {
            unsigned char uc = static_cast<unsigned char>(tailPool[p]);
            size_t adv = 1;
            if (uc < 0x80) adv = 1;
            else if ((uc & 0xE0) == 0xC0) adv = 2;
            else if ((uc & 0xF0) == 0xE0) adv = 3;
            else if ((uc & 0xF8) == 0xF0) adv = 4;
            p = std::min(tailPool.size(), p + adv);
            tbnd.push_back(p);
        }
        size_t lo = 0;
        size_t hi = (tbnd.size() > 1) ? (tbnd.size() - 2) : 0;
        size_t bestTailStart = hi;
        while (lo <= hi) {
            size_t mid = lo + (hi - lo) / 2;
            std::string cand = "… " + tailPool.substr(tbnd[mid]);
            if (textAdvance(cr, cand) <= innerW) {
                bestTailStart = mid;
                if (mid == 0) break;
                hi = mid - 1;
            } else {
                lo = mid + 1;
            }
        }
        lines.back() = "… " + tailPool.substr(tbnd[bestTailStart]);
    }

    double totalBlockH = static_cast<double>(lines.size()) * lineH;
    double firstLineBaselineY = cardY + std::max(4.0, (cardH - totalBlockH) * 0.5) + cfext.ascent + 1.0;
    cairo_set_source_rgba(cr, 0.96, 0.97, 0.99, 1.0);
    for (size_t i = 0; i < lines.size(); ++i) {
        cairo_move_to(cr, padX + 10.0, firstLineBaselineY + static_cast<double>(i) * lineH);
        cairo_show_text(cr, lines[i].c_str());
    }
    cairo_restore(cr);

    // 3. Bottom action bar
    const float btnGap = 8.0f;
    const float availBtnW = W - 2.0f * padX - 2.0f * btnGap;
    if (ctrl.mText.empty()) {
        float wRej = std::round(availBtnW * 0.22f);
        float wIns = std::round(availBtnW * 0.34f);
        float wSub = availBtnW - wRej - wIns;
        addKey(padX, btnY, wRej, btnH, "拒绝", "__REMOTE_REJECT__", 1);
        addKey(padX + wRej + btnGap, btnY, wIns, btnH, "填入", "__REMOTE_ACCEPT_INSERT__", 4);
        addKey(padX + wRej + wIns + 2.0f * btnGap, btnY, wSub, btnH, "填入并确定", "__REMOTE_ACCEPT_SUBMIT__", 2);
    } else {
        float wRej = std::round(availBtnW * 0.22f);
        float wIns = std::round(availBtnW * 0.39f);
        float wRep = availBtnW - wRej - wIns;
        addKey(padX, btnY, wRej, btnH, "拒绝", "__REMOTE_REJECT__", 1);
        addKey(padX + wRej + btnGap, btnY, wIns, btnH, "光标处插入", "__REMOTE_ACCEPT_INSERT__", 4);
        addKey(padX + wRej + wIns + 2.0f * btnGap, btnY, wRep, btnH, "覆盖全部", "__REMOTE_ACCEPT_REPLACE__", 2);
    }
}

void ImePainter::paintKeyPopup(const ImeController &ctrl, cairo_t *cr, float W, float H, bool compact) {
    if (!ctrl.mTouchDown || ctrl.mSpaceSlideActive ||
        ctrl.mPressedKeyIdx < 0 || static_cast<size_t>(ctrl.mPressedKeyIdx) >= ctrl.mKeys.size()) {
        return;
    }
    const KeyRect &k = ctrl.mKeys[static_cast<size_t>(ctrl.mPressedKeyIdx)];
    if (k.style != 0 || k.action.rfind("__", 0) == 0) {
        if (!(k.action == "__T9_PUNCT_1__" && ctrl.mSwipeUpTriggered)) {
            return;
        }
    }
    const std::string &popText = (ctrl.mSwipeUpTriggered && !k.altUpLabel.empty())
                                     ? k.altUpLabel
                                     : k.label;
    if (popText.empty()) return;

    float pw = std::max(k.w + 8.0f, compact ? 40.0f : 48.0f);
    float ph = compact ? 36.0f : 44.0f;
    float px = std::clamp(k.x + (k.w - pw) * 0.5f, 2.0f, W - pw - 2.0f);
    float py = std::max(2.0f, k.y - ph - 4.0f);
    if (py + ph > H - 2.0f) py = H - ph - 2.0f;

    roundedPath(cr, px, py, pw, ph, 8.0);
    if (ctrl.mSwipeUpTriggered) {
        cairo_set_source_rgba(cr, 0.05, 0.36, 0.78, 0.98);
        cairo_fill_preserve(cr);
        cairo_set_source_rgba(cr, 0.32, 0.70, 1.0, 1.0);
    } else {
        cairo_set_source_rgba(cr, 0.16, 0.17, 0.21, 0.98);
        cairo_fill_preserve(cr);
        cairo_set_source_rgba(cr, 0.42, 0.44, 0.52, 1.0);
    }
    cairo_set_line_width(cr, 1.4);
    cairo_stroke(cr);

    openfalcon::selectUiFontFace(cr, uiFontFamily().c_str(), CAIRO_FONT_SLANT_NORMAL, CAIRO_FONT_WEIGHT_BOLD);
    cairo_set_font_size(cr, compact ? (popText.size() > 2 ? 15.0 : 21.0)
                                    : (popText.size() > 2 ? 17.0 : 25.0));
    cairo_font_extents_t fext{};
    cairo_font_extents(cr, &fext);
    double tw = textAdvance(cr, popText);
    cairo_set_source_rgba(cr, 0.98, 0.98, 1.0, 1.0);
    cairo_move_to(cr, px + (pw - tw) * 0.5, py + (ph + fext.ascent - fext.descent) * 0.5);
    cairo_show_text(cr, popText.c_str());
}

void ImePainter::paint(ImeController &ctrl, cairo_t *cr, int logicalW, int logicalH) {
    ctrl.mKeys.clear();
    ctrl.mInputBoxRect = RectF{};
    ctrl.mInputGlyphBounds.clear();
    ctrl.mCandStripRect = RectF{};
    ctrl.mCandStripItems.clear();
    ctrl.mCandGridRect = RectF{};
    ctrl.mCandGridItems.clear();
    ctrl.mFilterColRect = RectF{};
    ctrl.mFilterItems.clear();
    ctrl.mPredStripRect = RectF{};
    ctrl.mPredItems.clear();

    const float W = static_cast<float>(std::max(320, logicalW));
    const float H = static_cast<float>(std::max(140, logicalH));
    const bool compact = (H < 210.0f);

    // Pure-black #000000 backdrop across entire logical viewport
    cairo_set_source_rgba(cr, 0.0, 0.0, 0.0, 1.0);
    cairo_rectangle(cr, 0.0, 0.0, W, H);
    cairo_fill(cr);

    if (ctrl.hasPendingRemoteText()) {
        paintRemoteConfirmOverlay(ctrl, cr, W, H, compact);
        return;
    }

    if (ctrl.mMode == KeyboardMode::Pinyin9 || ctrl.mMode == KeyboardMode::NumPad9) {
        paint9KeySplitLayout(ctrl, cr, W, H, compact);
    } else {
        paint26KeyLayout(ctrl, cr, W, H, compact);
    }

    paintKeyPopup(ctrl, cr, W, H, compact);
}

} // namespace ime
} // namespace openfalcon
