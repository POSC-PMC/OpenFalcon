// SPDX-License-Identifier: MIT
#include "dom_internal.h"

#include "openfalcon/font_manager.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <string>
#include <string_view>
#include <vector>

namespace openfalcon::dom_internal {

namespace {

constexpr uint64_t opFnv1a(std::string_view sv) {
    uint64_t h = 14695981039346656037ULL;
    for (char c : sv) {
        h ^= static_cast<unsigned char>(c);
        h *= 1099511628211ULL;
    }
    return h;
}

void ensureCanvasSurfaceAllocated(DomBridge *bridge, DomNode *n, int cw, int ch) {
    DomBridge::CanvasDrawState &st = bridge->canvasState(n->id);
    if (!n->canvasSurface ||
        cairo_image_surface_get_width(n->canvasSurface) != cw ||
        cairo_image_surface_get_height(n->canvasSurface) != ch) {
        if (st.cr) {
            cairo_destroy(st.cr);
            st.cr = nullptr;
        }
        if (n->canvasSurface) cairo_surface_destroy(n->canvasSurface);
        n->canvasSurface = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, cw, ch);
        st.cr = cairo_create(n->canvasSurface);
        n->markCanvasFullDirty();
    }
}

void bumpCanvasUserRectDirty(DomNode *n, cairo_t *cr,
                             double x0, double y0, double x1, double y1,
                             double padPx = 2.0) {
    if (!n || !n->canvasSurface || !cr) {
        if (n) {
            n->markCanvasFullDirty();
            ++n->canvasGen;
        }
        return;
    }
    if (n->canvasDirtyFull) {
        ++n->canvasGen;
        return;
    }
    if (!std::isfinite(x0) || !std::isfinite(y0) || !std::isfinite(x1) || !std::isfinite(y1)) {
        n->markCanvasFullDirty();
        ++n->canvasGen;
        return;
    }
    double xs[4] = {x0, x1, x1, x0};
    double ys[4] = {y0, y0, y1, y1};
    double dminX = 1e30, dminY = 1e30, dmaxX = -1e30, dmaxY = -1e30;
    for (int i = 0; i < 4; ++i) {
        double dx = xs[i], dy = ys[i];
        cairo_user_to_device(cr, &dx, &dy);
        if (!std::isfinite(dx) || !std::isfinite(dy)) {
            n->markCanvasFullDirty();
            ++n->canvasGen;
            return;
        }
        dminX = std::min(dminX, dx);
        dminY = std::min(dminY, dy);
        dmaxX = std::max(dmaxX, dx);
        dmaxY = std::max(dmaxY, dy);
    }
    const int cw = cairo_image_surface_get_width(n->canvasSurface);
    const int ch = cairo_image_surface_get_height(n->canvasSurface);
    const int ix0 = static_cast<int>(std::floor(dminX - padPx));
    const int iy0 = static_cast<int>(std::floor(dminY - padPx));
    const int ix1 = static_cast<int>(std::ceil(dmaxX + padPx));
    const int iy1 = static_cast<int>(std::ceil(dmaxY + padPx));
    n->bumpCanvasGenWithSubRect(ix0, iy0, ix1, iy1, cw, ch);
}

JSValue execCanvasOp(DomBridge *bridge, JSContext *ctx, int32_t id, int opArgc, JSValueConst *opArgv) {
    if (!bridge || opArgc < 1) return JS_UNDEFINED;
    const char *opCstr = JS_ToCString(ctx, opArgv[0]);
    if (!opCstr) return JS_UNDEFINED;
    std::string opStr(opCstr);
    JS_FreeCString(ctx, opCstr);

    const uint64_t opHash = opFnv1a(opStr);

    // Extract all JS arguments before fetching DomNode * / CanvasDrawState & so
    // getter/GC re-entrancy cannot invalidate the node pointer mid-call.
    double dArgs[12] = {0.0};
    for (int i = 1; i < opArgc && i < 12; ++i) {
        if (JS_IsNumber(opArgv[i]) || JS_IsBool(opArgv[i]) || JS_IsString(opArgv[i])) {
            JS_ToFloat64(ctx, &dArgs[i], opArgv[i]);
        }
    }
    bool arcNeg = (opStr == "arc" && opArgc > 6 && JS_ToBool(ctx, opArgv[6]) > 0);
    bool smoothVal = (opStr == "imageSmoothing" && opArgc > 1 && JS_ToBool(ctx, opArgv[1]) > 0);
    std::string fsStr, ssStr, fntStr, taStr, txtStr, imgSrcStr;
    bool hasFs = false, hasSs = false, hasFnt = false, hasTa = false, hasTxt = false, hasImgSrc = false;
    int32_t imgSrcNodeId = 0;
    if (opStr == "state" && opArgc >= 7) {
        const char *fs = JS_ToCString(ctx, opArgv[1]);
        const char *ss = JS_ToCString(ctx, opArgv[2]);
        const char *fnt = JS_ToCString(ctx, opArgv[4]);
        const char *ta = JS_ToCString(ctx, opArgv[5]);
        if (fs) { fsStr = fs; hasFs = true; JS_FreeCString(ctx, fs); }
        if (ss) { ssStr = ss; hasSs = true; JS_FreeCString(ctx, ss); }
        if (fnt) { fntStr = fnt; hasFnt = true; JS_FreeCString(ctx, fnt); }
        if (ta) { taStr = ta; hasTa = true; JS_FreeCString(ctx, ta); }
    } else if ((opStr == "fillText" && opArgc >= 4) || (opStr == "measureText" && opArgc >= 2)) {
        const char *txt = JS_ToCString(ctx, opArgv[1]);
        if (txt) { txtStr = txt; hasTxt = true; JS_FreeCString(ctx, txt); }
    } else if (opStr == "drawImage" && opArgc >= 4) {
        if (JS_IsNumber(opArgv[1])) {
            JS_ToInt32(ctx, &imgSrcNodeId, opArgv[1]);
        } else if (JS_IsString(opArgv[1])) {
            const char *src = JS_ToCString(ctx, opArgv[1]);
            if (src) { imgSrcStr = src; hasImgSrc = true; JS_FreeCString(ctx, src); }
        }
    }

    DomNode *n = bridge->getNode(id);
    if (!n) return (opStr == "measureText") ? JS_NewFloat64(ctx, 0.0) : JS_UNDEFINED;

    int cw = n->attrs.count("width") ? std::max(1, std::atoi(n->attrs["width"].c_str()))
                                     : std::max(1, static_cast<int>(n->layout.w > 0 ? n->layout.w : 300));
    int ch = n->attrs.count("height") ? std::max(1, std::atoi(n->attrs["height"].c_str()))
                                      : std::max(1, static_cast<int>(n->layout.h > 0 ? n->layout.h : 150));
    ensureCanvasSurfaceAllocated(bridge, n, cw, ch);
    DomBridge::CanvasDrawState &st = bridge->canvasState(id);
    cairo_t *cr = st.cr;
    auto argD = [&](int idx) -> double {
        return (idx >= 0 && idx < 12) ? dArgs[idx] : 0.0;
    };

    switch (opHash) {
        case opFnv1a("state"):
            if (opStr == "state" && opArgc >= 7) {
                if (hasFs) st.fill = parseCssColor(fsStr);
                if (hasSs) st.stroke = parseCssColor(ssStr);
                st.lineWidth = argD(3);
                if (hasTa) {
                    if (taStr == "center") st.textAlign = 1;
                    else if (taStr == "right" || taStr == "end") st.textAlign = 2;
                    else st.textAlign = 0;
                }
                if (hasFnt) {
                    std::string fsLower = fntStr;
                    for (char &c : fsLower) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
                    st.fontBold = (fsLower.find("bold") != std::string::npos ||
                                   fsLower.find("600") != std::string::npos ||
                                   fsLower.find("700") != std::string::npos ||
                                   fsLower.find("800") != std::string::npos);
                    st.fontItalic = (fsLower.find("italic") != std::string::npos ||
                                     fsLower.find("oblique") != std::string::npos);
                    double parsedPx = 0.0;
                    for (size_t i = 0; i < fsLower.size(); ++i) {
                        if ((std::isdigit(static_cast<unsigned char>(fsLower[i])) || fsLower[i] == '.') &&
                            (i == 0 || std::isspace(static_cast<unsigned char>(fsLower[i - 1])))) {
                            char *endp = nullptr;
                            double cand = std::strtod(fsLower.c_str() + i, &endp);
                            if (endp && endp > fsLower.c_str() + i) {
                                while (*endp == ' ') ++endp;
                                if (strncmp(endp, "px", 2) == 0 && cand > 1.0) {
                                    parsedPx = cand;
                                    break;
                                }
                            }
                        }
                    }
                    if (parsedPx <= 1.0) {
                        double cand = std::strtod(fntStr.c_str(), nullptr);
                        if (cand > 1.0) parsedPx = cand;
                    }
                    if (parsedPx > 1.0) st.fontSize = parsedPx;
                }
                st.alpha = std::clamp(argD(6), 0.0, 1.0);
            }
            break;
        case opFnv1a("imageSmoothing"):
            if (opStr == "imageSmoothing") st.imageSmoothing = smoothVal;
            break;
        case opFnv1a("save"):
            if (opStr == "save") cairo_save(cr);
            break;
        case opFnv1a("restore"):
            if (opStr == "restore") cairo_restore(cr);
            break;
        case opFnv1a("scale"):
            if (opStr == "scale") cairo_scale(cr, argD(1), argD(2));
            break;
        case opFnv1a("translate"):
            if (opStr == "translate") cairo_translate(cr, argD(1), argD(2));
            break;
        case opFnv1a("rotate"):
            if (opStr == "rotate") cairo_rotate(cr, argD(1));
            break;
        case opFnv1a("transform"):
            if (opStr == "transform" && opArgc >= 7) {
                cairo_matrix_t m;
                cairo_matrix_init(&m, argD(1), argD(2), argD(3), argD(4), argD(5), argD(6));
                cairo_transform(cr, &m);
            }
            break;
        case opFnv1a("setTransform"):
            if (opStr == "setTransform" && opArgc >= 7) {
                cairo_matrix_t m;
                cairo_matrix_init(&m, argD(1), argD(2), argD(3), argD(4), argD(5), argD(6));
                cairo_set_matrix(cr, &m);
            }
            break;
        case opFnv1a("resetTransform"):
            if (opStr == "resetTransform") cairo_identity_matrix(cr);
            break;
        case opFnv1a("clearRect"):
            if (opStr == "clearRect") {
                const double x = argD(1), y = argD(2), w = argD(3), h = argD(4);
                cairo_save(cr);
                cairo_set_operator(cr, CAIRO_OPERATOR_CLEAR);
                cairo_rectangle(cr, x, y, w, h);
                cairo_fill(cr);
                cairo_restore(cr);
                bumpCanvasUserRectDirty(n, cr, std::min(x, x + w), std::min(y, y + h),
                                        std::max(x, x + w), std::max(y, y + h), 2.0);
                bridge->markWindowDirty();
            }
            break;
        case opFnv1a("fillRect"):
            if (opStr == "fillRect") {
                const double x = argD(1), y = argD(2), w = argD(3), h = argD(4);
                cairo_set_source_rgba(cr, st.fill.r, st.fill.g, st.fill.b, st.fill.a * st.alpha);
                cairo_rectangle(cr, x, y, w, h);
                cairo_fill(cr);
                bumpCanvasUserRectDirty(n, cr, std::min(x, x + w), std::min(y, y + h),
                                        std::max(x, x + w), std::max(y, y + h), 2.0);
                bridge->markWindowDirty();
            }
            break;
        case opFnv1a("strokeRect"):
            if (opStr == "strokeRect") {
                const double x = argD(1), y = argD(2), w = argD(3), h = argD(4);
                cairo_set_source_rgba(cr, st.stroke.r, st.stroke.g, st.stroke.b, st.stroke.a * st.alpha);
                cairo_set_line_width(cr, st.lineWidth);
                cairo_rectangle(cr, x, y, w, h);
                cairo_stroke(cr);
                const double pad = std::max(0.0, st.lineWidth) * 0.5 + 2.0;
                bumpCanvasUserRectDirty(n, cr, std::min(x, x + w) - pad, std::min(y, y + h) - pad,
                                        std::max(x, x + w) + pad, std::max(y, y + h) + pad, 2.0);
                bridge->markWindowDirty();
            }
            break;
        case opFnv1a("beginPath"):
            if (opStr == "beginPath") cairo_new_path(cr);
            break;
        case opFnv1a("closePath"):
            if (opStr == "closePath") cairo_close_path(cr);
            break;
        case opFnv1a("moveTo"):
            if (opStr == "moveTo") cairo_move_to(cr, argD(1), argD(2));
            break;
        case opFnv1a("lineTo"):
            if (opStr == "lineTo") cairo_line_to(cr, argD(1), argD(2));
            break;
        case opFnv1a("arc"):
            if (opStr == "arc") {
                if (arcNeg)
                    cairo_arc_negative(cr, argD(1), argD(2), argD(3), argD(4), argD(5));
                else
                    cairo_arc(cr, argD(1), argD(2), argD(3), argD(4), argD(5));
            }
            break;
        case opFnv1a("fill"):
            if (opStr == "fill") {
                double x1 = 0, y1 = 0, x2 = 0, y2 = 0;
                cairo_fill_extents(cr, &x1, &y1, &x2, &y2);
                cairo_set_source_rgba(cr, st.fill.r, st.fill.g, st.fill.b, st.fill.a * st.alpha);
                cairo_fill(cr);
                if (x2 > x1 && y2 > y1) {
                    bumpCanvasUserRectDirty(n, cr, x1, y1, x2, y2, 2.0);
                } else {
                    n->markCanvasFullDirty();
                    ++n->canvasGen;
                }
                bridge->markWindowDirty();
            }
            break;
        case opFnv1a("stroke"):
            if (opStr == "stroke") {
                cairo_set_source_rgba(cr, st.stroke.r, st.stroke.g, st.stroke.b, st.stroke.a * st.alpha);
                cairo_set_line_width(cr, st.lineWidth);
                double x1 = 0, y1 = 0, x2 = 0, y2 = 0;
                cairo_stroke_extents(cr, &x1, &y1, &x2, &y2);
                cairo_stroke(cr);
                if (x2 > x1 && y2 > y1) {
                    bumpCanvasUserRectDirty(n, cr, x1, y1, x2, y2, 2.0);
                } else {
                    n->markCanvasFullDirty();
                    ++n->canvasGen;
                }
                bridge->markWindowDirty();
            }
            break;
        case opFnv1a("fillText"):
            if (opStr == "fillText" && opArgc >= 4 && hasTxt) {
                selectUiFontFace(cr, defaultUiFontFamily(),
                                 st.fontItalic ? CAIRO_FONT_SLANT_ITALIC : CAIRO_FONT_SLANT_NORMAL,
                                 st.fontBold ? CAIRO_FONT_WEIGHT_BOLD : CAIRO_FONT_WEIGHT_NORMAL);
                cairo_set_font_size(cr, st.fontSize);
                cairo_set_source_rgba(cr, st.fill.r, st.fill.g, st.fill.b, st.fill.a * st.alpha);
                double tx = argD(2);
                double ty = argD(3);
                cairo_text_extents_t ext{};
                cairo_text_extents(cr, txtStr.c_str(), &ext);
                cairo_font_extents_t fext{};
                cairo_font_extents(cr, &fext);
                double adv = ext.x_advance > 0.0 ? ext.x_advance : ext.width;
                if (st.textAlign == 1) tx -= adv * 0.5;
                else if (st.textAlign == 2) tx -= adv;
                cairo_move_to(cr, tx, ty);
                cairo_show_text(cr, txtStr.c_str());
                double bx0 = tx + std::min(0.0, ext.x_bearing);
                double bx1 = tx + std::max(adv, ext.x_bearing + ext.width);
                double by0 = ty - std::max(fext.ascent, -ext.y_bearing);
                double by1 = ty + std::max(fext.descent, ext.y_bearing + ext.height);
                bumpCanvasUserRectDirty(n, cr, bx0, by0, bx1, by1, 3.0);
                bridge->markWindowDirty();
            }
            break;
        case opFnv1a("measureText"):
            if (opStr == "measureText" && opArgc >= 2) {
                double w = 0.0;
                if (hasTxt) {
                    selectUiFontFace(cr, defaultUiFontFamily(),
                                     st.fontItalic ? CAIRO_FONT_SLANT_ITALIC : CAIRO_FONT_SLANT_NORMAL,
                                     st.fontBold ? CAIRO_FONT_WEIGHT_BOLD : CAIRO_FONT_WEIGHT_NORMAL);
                    cairo_set_font_size(cr, st.fontSize);
                    cairo_text_extents_t ext{};
                    cairo_text_extents(cr, txtStr.c_str(), &ext);
                    w = ext.x_advance > 0.0 ? ext.x_advance : ext.width;
                }
                return JS_NewFloat64(ctx, w);
            }
            break;
        case opFnv1a("drawImage"):
            if (opStr == "drawImage" && opArgc >= 4) {
                cairo_surface_t *srcSurf = nullptr;
                if (imgSrcNodeId > 0) {
                    DomNode *srcNode = bridge->getNode(imgSrcNodeId);
                    if (srcNode && srcNode->canvasSurface) {
                        cairo_surface_flush(srcNode->canvasSurface);
                        srcSurf = srcNode->canvasSurface;
                    } else if (srcNode && bridge->window()) {
                        auto itSrc = srcNode->attrs.find("src");
                        if (itSrc != srcNode->attrs.end() && !itSrc->second.empty()) {
                            srcSurf = bridge->window()->resolveCanvasImageSurface(itSrc->second);
                        }
                    }
                } else if (hasImgSrc && !imgSrcStr.empty() && bridge->window()) {
                    srcSurf = bridge->window()->resolveCanvasImageSurface(imgSrcStr);
                }
                if (srcSurf) {
                    const int iw = cairo_image_surface_get_width(srcSurf);
                    const int ih = cairo_image_surface_get_height(srcSurf);
                    if (iw > 0 && ih > 0) {
                        double sx = 0.0, sy = 0.0, sw = static_cast<double>(iw), sh = static_cast<double>(ih);
                        double dx = 0.0, dy = 0.0, dw = sw, dh = sh;
                        if (opArgc >= 10) {
                            sx = argD(2); sy = argD(3); sw = argD(4); sh = argD(5);
                            dx = argD(6); dy = argD(7); dw = argD(8); dh = argD(9);
                        } else if (opArgc >= 6) {
                            dx = argD(2); dy = argD(3); dw = argD(4); dh = argD(5);
                        } else {
                            dx = argD(2); dy = argD(3);
                        }
                        if (sw > 0.0 && sh > 0.0 && dw > 0.0 && dh > 0.0) {
                            cairo_save(cr);
                            cairo_rectangle(cr, dx, dy, dw, dh);
                            cairo_clip(cr);
                            cairo_translate(cr, dx, dy);
                            cairo_scale(cr, dw / sw, dh / sh);
                            cairo_set_source_surface(cr, srcSurf, -sx, -sy);
                            if (cairo_pattern_t *pat = cairo_get_source(cr)) {
                                cairo_pattern_set_filter(pat, st.imageSmoothing ? CAIRO_FILTER_BILINEAR : CAIRO_FILTER_NEAREST);
                            }
                            cairo_paint_with_alpha(cr, st.alpha);
                            cairo_restore(cr);
                            bumpCanvasUserRectDirty(n, cr, dx, dy, dx + dw, dy + dh, 2.0);
                            bridge->markWindowDirty();
                        }
                    }
                }
            }
            break;
        default:
            break;
    }
    return JS_UNDEFINED;
}

} // namespace

JSValue js_of_canvas_cmd(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    DomBridge *bridge = DomBridge::fromContext(ctx);
    if (!bridge || argc < 2) return JS_UNDEFINED;
    int32_t id = 0;
    JS_ToInt32(ctx, &id, argv[0]);
    return execCanvasOp(bridge, ctx, id, argc - 1, argv + 1);
}

JSValue js_of_canvas_batch(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    DomBridge *bridge = DomBridge::fromContext(ctx);
    if (!bridge || argc < 2 || !JS_IsArray(ctx, argv[1])) return JS_UNDEFINED;
    int32_t id = 0;
    JS_ToInt32(ctx, &id, argv[0]);
    JSValue lenVal = JS_GetPropertyStr(ctx, argv[1], "length");
    uint32_t batchLen = 0;
    JS_ToUint32(ctx, &batchLen, lenVal);
    JS_FreeValue(ctx, lenVal);

    for (uint32_t i = 0; i < batchLen; ++i) {
        JSValue cmdArr = JS_GetPropertyUint32(ctx, argv[1], i);
        if (JS_IsArray(ctx, cmdArr)) {
            JSValue cLenVal = JS_GetPropertyStr(ctx, cmdArr, "length");
            uint32_t cLen = 0;
            JS_ToUint32(ctx, &cLen, cLenVal);
            JS_FreeValue(ctx, cLenVal);
            if (cLen > 0) {
                uint32_t clamped = std::min<uint32_t>(cLen, 12u);
                JSValue opArgs[12];
                for (uint32_t k = 0; k < clamped; ++k) {
                    opArgs[k] = JS_GetPropertyUint32(ctx, cmdArr, k);
                }
                JSValue r = execCanvasOp(bridge, ctx, id, static_cast<int>(clamped), opArgs);
                JS_FreeValue(ctx, r);
                for (uint32_t k = 0; k < clamped; ++k) {
                    JS_FreeValue(ctx, opArgs[k]);
                }
            }
        }
        JS_FreeValue(ctx, cmdArr);
    }
    return JS_UNDEFINED;
}

JSValue js_of_image_probe(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    DomBridge *bridge = DomBridge::fromContext(ctx);
    JSValue res = JS_NewObject(ctx);
    int w = 0, h = 0;
    bool ok = false;
    if (bridge && bridge->window() && argc >= 1 && JS_IsString(argv[0])) {
        const char *src = JS_ToCString(ctx, argv[0]);
        if (src) {
            if (bridge->window()->resolveCanvasImageSurface(src, &w, &h) != nullptr && w > 0 && h > 0) {
                ok = true;
            }
            JS_FreeCString(ctx, src);
        }
    }
    JS_SetPropertyStr(ctx, res, "ok", JS_NewBool(ctx, ok));
    JS_SetPropertyStr(ctx, res, "width", JS_NewInt32(ctx, w));
    JS_SetPropertyStr(ctx, res, "height", JS_NewInt32(ctx, h));
    return res;
}

JSValue js_of_canvas_get_image_data(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    DomBridge *bridge = DomBridge::fromContext(ctx);
    if (!bridge || argc < 5) return JS_NULL;
    int32_t id = 0, sx = 0, sy = 0, sw = 0, sh = 0;
    JS_ToInt32(ctx, &id, argv[0]);
    JS_ToInt32(ctx, &sx, argv[1]);
    JS_ToInt32(ctx, &sy, argv[2]);
    JS_ToInt32(ctx, &sw, argv[3]);
    JS_ToInt32(ctx, &sh, argv[4]);
    if (sw <= 0 || sh <= 0 || sw > 4096 || sh > 4096) return JS_NULL;

    const size_t outBytes = static_cast<size_t>(sw) * static_cast<size_t>(sh) * 4ULL;
    std::vector<uint8_t> rgba(outBytes, 0);

    DomNode *n = bridge->getNode(id);
    if (n && n->canvasSurface) {
        cairo_surface_flush(n->canvasSurface);
        const int cw = cairo_image_surface_get_width(n->canvasSurface);
        const int ch = cairo_image_surface_get_height(n->canvasSurface);
        const int stride = cairo_image_surface_get_stride(n->canvasSurface);
        const uint8_t *srcData = cairo_image_surface_get_data(n->canvasSurface);
        if (srcData && cw > 0 && ch > 0) {
            for (int row = 0; row < sh; ++row) {
                int srcY = sy + row;
                if (srcY < 0 || srcY >= ch) continue;
                const uint8_t *srcRow = srcData + static_cast<size_t>(srcY) * static_cast<size_t>(stride);
                uint8_t *dstRow = rgba.data() + static_cast<size_t>(row) * static_cast<size_t>(sw) * 4ULL;
                for (int col = 0; col < sw; ++col) {
                    int srcX = sx + col;
                    if (srcX < 0 || srcX >= cw) continue;
                    const uint8_t *sp = srcRow + static_cast<size_t>(srcX) * 4ULL;
                    uint8_t b = sp[0], g = sp[1], r = sp[2], a = sp[3];
                    if (a > 0 && a < 255) {
                        r = static_cast<uint8_t>(std::min(255, (static_cast<int>(r) * 255) / a));
                        g = static_cast<uint8_t>(std::min(255, (static_cast<int>(g) * 255) / a));
                        b = static_cast<uint8_t>(std::min(255, (static_cast<int>(b) * 255) / a));
                    }
                    uint8_t *dp = dstRow + static_cast<size_t>(col) * 4ULL;
                    dp[0] = r;
                    dp[1] = g;
                    dp[2] = b;
                    dp[3] = a;
                }
            }
        }
    }
    return JS_NewArrayBufferCopy(ctx, rgba.data(), rgba.size());
}

JSValue js_of_canvas_put_image_data(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    DomBridge *bridge = DomBridge::fromContext(ctx);
    if (!bridge || argc < 7) return JS_UNDEFINED;
    int32_t id = 0, byteOff = 0, iw = 0, ih = 0, dx = 0, dy = 0;
    JS_ToInt32(ctx, &id, argv[0]);
    JS_ToInt32(ctx, &byteOff, argv[2]);
    JS_ToInt32(ctx, &iw, argv[3]);
    JS_ToInt32(ctx, &ih, argv[4]);
    JS_ToInt32(ctx, &dx, argv[5]);
    JS_ToInt32(ctx, &dy, argv[6]);
    if (iw <= 0 || ih <= 0 || iw > 4096 || ih > 4096 || byteOff < 0) return JS_UNDEFINED;

    size_t bufLen = 0;
    uint8_t *bufPtr = JS_GetArrayBuffer(ctx, &bufLen, argv[1]);
    if (!bufPtr || static_cast<size_t>(byteOff) > bufLen) return JS_UNDEFINED;
    const size_t needBytes = static_cast<size_t>(iw) * static_cast<size_t>(ih) * 4ULL;
    if (bufLen - static_cast<size_t>(byteOff) < needBytes) return JS_UNDEFINED;
    const uint8_t *rgba = bufPtr + static_cast<size_t>(byteOff);

    DomNode *n = bridge->getNode(id);
    if (!n) return JS_UNDEFINED;

    int cw = n->attrs.count("width") ? std::max(1, std::atoi(n->attrs["width"].c_str()))
                                     : std::max(1, static_cast<int>(n->layout.w > 0 ? n->layout.w : iw));
    int ch = n->attrs.count("height") ? std::max(1, std::atoi(n->attrs["height"].c_str()))
                                      : std::max(1, static_cast<int>(n->layout.h > 0 ? n->layout.h : ih));
    ensureCanvasSurfaceAllocated(bridge, n, cw, ch);
    if (!n->canvasSurface) return JS_UNDEFINED;

    cairo_surface_flush(n->canvasSurface);
    uint8_t *dstData = cairo_image_surface_get_data(n->canvasSurface);
    const int dstStride = cairo_image_surface_get_stride(n->canvasSurface);
    if (dstData) {
        for (int row = 0; row < ih; ++row) {
            int dstY = dy + row;
            if (dstY < 0 || dstY >= ch) continue;
            uint8_t *dstRow = dstData + static_cast<size_t>(dstY) * static_cast<size_t>(dstStride);
            const uint8_t *srcRow = rgba + static_cast<size_t>(row) * static_cast<size_t>(iw) * 4ULL;
            for (int col = 0; col < iw; ++col) {
                int dstX = dx + col;
                if (dstX < 0 || dstX >= cw) continue;
                const uint8_t *sp = srcRow + static_cast<size_t>(col) * 4ULL;
                uint8_t r = sp[0], g = sp[1], b = sp[2], a = sp[3];
                if (a < 255) {
                    r = static_cast<uint8_t>((static_cast<unsigned>(r) * a + 127u) / 255u);
                    g = static_cast<uint8_t>((static_cast<unsigned>(g) * a + 127u) / 255u);
                    b = static_cast<uint8_t>((static_cast<unsigned>(b) * a + 127u) / 255u);
                }
                uint8_t *dp = dstRow + static_cast<size_t>(dstX) * 4ULL;
                dp[0] = b;
                dp[1] = g;
                dp[2] = r;
                dp[3] = a;
            }
        }
        const int x0 = std::clamp(dx, 0, cw);
        const int y0 = std::clamp(dy, 0, ch);
        const int x1 = std::clamp(dx + iw, 0, cw);
        const int y1 = std::clamp(dy + ih, 0, ch);
        if (x1 > x0 && y1 > y0) {
            cairo_surface_mark_dirty_rectangle(n->canvasSurface, x0, y0, x1 - x0, y1 - y0);
            n->bumpCanvasGenWithSubRect(x0, y0, x1, y1, cw, ch);
        } else {
            n->bumpCanvasGenWithSubRect(0, 0, 0, 0, cw, ch);
        }
        bridge->markWindowDirty();
    }
    return JS_UNDEFINED;
}

} // namespace openfalcon::dom_internal
