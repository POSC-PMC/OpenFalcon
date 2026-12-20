// SPDX-License-Identifier: MIT
#include "openfalcon/compat_audit.h"
#include "openfalcon/dom_node.h"
#include "openfalcon/font_manager.h"
#include "openfalcon/platform_config.h"
#include "openfalcon/richtext.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <sstream>
#include <unistd.h>
#include <unordered_map>

namespace openfalcon {

namespace {

std::atomic<uint64_t> g_layoutFontEpoch{1};

std::string trimStr(const std::string &s) {
    size_t b = 0, e = s.size();
    while (b < e && std::isspace(static_cast<unsigned char>(s[b]))) ++b;
    while (e > b && std::isspace(static_cast<unsigned char>(s[e - 1]))) --e;
    return s.substr(b, e - b);
}

std::string toLowerCopy(const std::string &s) {
    std::string out = s;
    for (char &c : out) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return out;
}

std::string kebabToCamel(const std::string &s) {
    std::string out;
    out.reserve(s.size());
    bool upperNext = false;
    for (size_t i = 0; i < s.size(); ++i) {
        char c = s[i];
        if (c == '-') {
            if (!out.empty()) upperNext = true;
        } else if (upperNext) {
            out.push_back(static_cast<char>(std::toupper(static_cast<unsigned char>(c))));
            upperNext = false;
        } else {
            out.push_back(c);
        }
    }
    return out;
}

std::vector<std::string> splitWs(const std::string &s) {
    std::vector<std::string> parts;
    const size_t n = s.size();
    size_t i = 0;
    while (i < n) {
        while (i < n && std::isspace(static_cast<unsigned char>(s[i]))) ++i;
        if (i >= n) break;
        size_t start = i;
        while (i < n && !std::isspace(static_cast<unsigned char>(s[i]))) ++i;
        parts.emplace_back(s, start, i - start);
    }
    return parts;
}

int hexVal(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return 0;
}

// Step one UTF-8 codepoint forward
size_t nextUtf8Char(const std::string &s, size_t pos) {
    if (pos >= s.size()) return s.size();
    unsigned char c = static_cast<unsigned char>(s[pos]);
    if (c < 0x80) return pos + 1;
    if ((c & 0xE0) == 0xC0) return std::min(s.size(), pos + 2);
    if ((c & 0xF0) == 0xE0) return std::min(s.size(), pos + 3);
    if ((c & 0xF8) == 0xF0) return std::min(s.size(), pos + 4);
    return pos + 1;
}

struct TextMetrics {
    float width = 0.0f;
    float height = 0.0f;
};

struct LayoutHash64 {
    uint64_t h = 14695981039346656037ULL;
    void addBytes(const void *p, size_t n) {
        const auto *b = static_cast<const uint8_t *>(p);
        for (size_t i = 0; i < n; ++i) {
            h ^= b[i];
            h *= 1099511628211ULL;
        }
    }
    void addInt(int32_t v) { addBytes(&v, sizeof(v)); }
    void addStr(const std::string &s) {
        int32_t len = static_cast<int32_t>(s.size());
        addInt(len);
        if (!s.empty()) addBytes(s.data(), s.size());
    }
};

TextMetrics measureTextBlock(const std::string &text, const ComputedStyle &st, float maxWidth, cairo_t *cr) {
    TextMetrics tm;
    float lineH = st.lineHeight > 0.0f
                      ? (st.lineHeight <= 4.0f ? st.fontSize * st.lineHeight : st.lineHeight)
                      : std::round(st.fontSize * 1.32f);
    if (text.empty()) {
        return tm;
    }

    const char *uiFam = defaultUiFontFamily();
    bool constrained = !std::isnan(maxWidth) && maxWidth > 1.0f;
    LayoutHash64 key;
    key.addStr(text);
    key.addStr(uiFam ? uiFam : "");
    key.addInt(constrained ? static_cast<int32_t>(std::round(maxWidth * 4.0f)) : -1);
    key.addInt(static_cast<int32_t>(std::round(st.fontSize * 4.0f)));
    key.addInt(st.fontWeight >= 600 ? 1 : 0);
    key.addInt(static_cast<int32_t>(std::round(lineH * 4.0f)));
    key.addInt(st.maxLines);
    key.addInt(cr ? 1 : 0);

    static std::unordered_map<uint64_t, TextMetrics> sMetricsCache;
    static uint64_t sMetricsEpoch = 0;
    const uint64_t curEpoch = g_layoutFontEpoch.load(std::memory_order_acquire);
    if (sMetricsEpoch != curEpoch) {
        sMetricsCache.clear();
        sMetricsEpoch = curEpoch;
    }
    auto cacheIt = sMetricsCache.find(key.h);
    if (cacheIt != sMetricsCache.end()) {
        return cacheIt->second;
    }
    if (sMetricsCache.size() >= 4096) {
        // Evict roughly half instead of cold-clearing all cached text metrics
        for (auto it = sMetricsCache.begin(); it != sMetricsCache.end(); ) {
            if ((it->first & 1ULL) == 0ULL) it = sMetricsCache.erase(it);
            else ++it;
        }
    }

    if (cr) {
        selectUiFontFace(cr, defaultUiFontFamily(), CAIRO_FONT_SLANT_NORMAL,
                         st.fontWeight >= 600 ? CAIRO_FONT_WEIGHT_BOLD : CAIRO_FONT_WEIGHT_NORMAL);
        cairo_set_font_size(cr, st.fontSize);
    }

    std::string scratchSub;
    auto measureRange = [&](const std::string &src, size_t start, size_t len) -> float {
        if (len == 0) return 0.0f;
        if (!cr) {
            float w = 0.0f;
            size_t end = start + len;
            for (size_t i = start; i < end;) {
                size_t nxt = nextUtf8Char(src, i);
                w += (nxt - i > 1) ? st.fontSize : (st.fontSize * 0.56f);
                i = nxt;
            }
            return w;
        }
        scratchSub.assign(src, start, len);
        return static_cast<float>(measureCairoTextWithFallback(
            cr, scratchSub.c_str(), st.fontSize, st.fontWeight, st.fontItalic));
    };

    int totalLines = 0;
    float widestLine = 0.0f;
    std::vector<size_t> cpOffsets;

    size_t lineStart = 0;
    while (lineStart <= text.size()) {
        size_t nl = text.find('\n', lineStart);
        size_t paraLen = (nl == std::string::npos) ? (text.size() - lineStart) : (nl - lineStart);

        float fullParaW = (paraLen > 0) ? measureRange(text, lineStart, paraLen) : 0.0f;
        if (!constrained || paraLen == 0 || fullParaW <= maxWidth) {
            widestLine = std::max(widestLine, fullParaW);
            totalLines += 1;
        } else {
            // Precompute UTF-8 codepoint boundaries once per paragraph, then binary search per line
            cpOffsets.clear();
            cpOffsets.push_back(lineStart);
            for (size_t p = lineStart; p < lineStart + paraLen;) {
                p = nextUtf8Char(text, p);
                cpOffsets.push_back(p);
            }
            size_t idx = 0;
            const size_t nCp = cpOffsets.size() - 1;
            while (idx < nCp) {
                size_t lo = idx + 1;
                size_t hi = nCp;
                size_t bestIdx = idx + 1;
                float bestW = 0.0f;
                while (lo <= hi) {
                    size_t mid = lo + (hi - lo) / 2;
                    float cw = measureRange(text, cpOffsets[idx], cpOffsets[mid] - cpOffsets[idx]);
                    if (cw <= maxWidth || mid == idx + 1) {
                        bestIdx = mid;
                        bestW = cw;
                        lo = mid + 1;
                    } else {
                        hi = mid - 1;
                    }
                }
                if (bestW <= 0.0f) {
                    bestW = measureRange(text, cpOffsets[idx], cpOffsets[bestIdx] - cpOffsets[idx]);
                }
                widestLine = std::max(widestLine, std::min(bestW, maxWidth));
                totalLines += 1;
                idx = bestIdx;
                if (st.maxLines > 0 && totalLines >= st.maxLines) break;
            }
        }

        if (st.maxLines > 0 && totalLines >= st.maxLines) {
            totalLines = st.maxLines;
            break;
        }
        if (nl == std::string::npos) break;
        lineStart = nl + 1;
    }

    tm.width = std::ceil(widestLine);
    tm.height = std::ceil(static_cast<float>(std::max(1, totalLines)) * lineH);
    sMetricsCache.emplace(key.h, tm);
    return tm;
}

} // namespace

CssLength parseCssLength(const std::string &raw) {
    std::string s = trimStr(raw);
    if (s.empty() || s == "auto" || s == "none" || s == "initial") {
        return CssLength{UnitType::Auto, 0.0f};
    }
    char *endp = nullptr;
    float val = std::strtof(s.c_str(), &endp);
    if (endp == s.c_str()) {
        return CssLength{UnitType::Auto, 0.0f};
    }
    std::string unit = toLowerCopy(trimStr(std::string(endp)));
    if (unit.empty() || unit == "px" || unit == "wx") {
        return CssLength{UnitType::Px, val};
    }
    if (unit == "%") {
        return CssLength{UnitType::Percent, val};
    }
    if (unit == "vw") {
        return CssLength{UnitType::Vw, val};
    }
    if (unit == "vh") {
        return CssLength{UnitType::Vh, val};
    }
    if (unit == "rpx" || unit == "upx") {
        return CssLength{UnitType::Rpx, val};
    }
    if (unit == "spx") {
        return CssLength{UnitType::Spx, val};
    }
    if (isCompatAuditEnabled()) {
        recordCompatIssue("unhandled_css_unit", unit, raw);
    }
    return CssLength{UnitType::Px, val};
}

static CssLength parseCssLengthScaled(const std::string &raw, float pxScale, float designHeight = 240.0f) {
    CssLength len = parseCssLength(raw);
    if (len.unit == UnitType::Px) {
        len.value *= pxScale;
    } else if (len.unit == UnitType::Spx && designHeight > 1.0f && std::fabs(designHeight - 240.0f) > 0.01f) {
        len.value *= (240.0f / designHeight);
    }
    return len;
}

ColorRGBA parseCssColor(const std::string &raw) {
    std::string s = toLowerCopy(trimStr(raw));
    if (s.empty() || s == "transparent" || s == "none") {
        return ColorRGBA{0, 0, 0, 0};
    }
    // If linear-gradient(...), pick first embedded #hex or rgb/rgba color so buttons/cards stay visible
    if (s.find("gradient(") != std::string::npos) {
        size_t hashPos = s.find('#');
        if (hashPos != std::string::npos) {
            size_t endPos = hashPos + 1;
            while (endPos < s.size() && std::isxdigit(static_cast<unsigned char>(s[endPos]))) ++endPos;
            return parseCssColor(s.substr(hashPos, endPos - hashPos));
        }
        size_t rgbPos = s.find("rgb");
        if (rgbPos != std::string::npos) {
            size_t closeParen = s.find(')', rgbPos);
            if (closeParen != std::string::npos) {
                return parseCssColor(s.substr(rgbPos, closeParen - rgbPos + 1));
            }
        }
    }
    if (s[0] == '#') {
        if (s.size() == 4) {
            int r = hexVal(s[1]) * 17;
            int g = hexVal(s[2]) * 17;
            int b = hexVal(s[3]) * 17;
            return ColorRGBA{r / 255.0f, g / 255.0f, b / 255.0f, 1.0f};
        }
        if (s.size() == 5) {
            int r = hexVal(s[1]) * 17;
            int g = hexVal(s[2]) * 17;
            int b = hexVal(s[3]) * 17;
            int a = hexVal(s[4]) * 17;
            return ColorRGBA{r / 255.0f, g / 255.0f, b / 255.0f, a / 255.0f};
        }
        if (s.size() == 7) {
            int r = hexVal(s[1]) * 16 + hexVal(s[2]);
            int g = hexVal(s[3]) * 16 + hexVal(s[4]);
            int b = hexVal(s[5]) * 16 + hexVal(s[6]);
            return ColorRGBA{r / 255.0f, g / 255.0f, b / 255.0f, 1.0f};
        }
        if (s.size() == 9) {
            int r = hexVal(s[1]) * 16 + hexVal(s[2]);
            int g = hexVal(s[3]) * 16 + hexVal(s[4]);
            int b = hexVal(s[5]) * 16 + hexVal(s[6]);
            int a = hexVal(s[7]) * 16 + hexVal(s[8]);
            return ColorRGBA{r / 255.0f, g / 255.0f, b / 255.0f, a / 255.0f};
        }
    }
    if (s.rfind("rgb", 0) == 0) {
        size_t lp = s.find('(');
        size_t rp = s.rfind(')');
        if (lp != std::string::npos && rp != std::string::npos && rp > lp) {
            std::string inner = s.substr(lp + 1, rp - lp - 1);
            for (char &c : inner) {
                if (c == ',') c = ' ';
            }
            auto nums = splitWs(inner);
            if (nums.size() >= 3) {
                float r = std::clamp(std::strtof(nums[0].c_str(), nullptr), 0.0f, 255.0f) / 255.0f;
                float g = std::clamp(std::strtof(nums[1].c_str(), nullptr), 0.0f, 255.0f) / 255.0f;
                float b = std::clamp(std::strtof(nums[2].c_str(), nullptr), 0.0f, 255.0f) / 255.0f;
                float a = nums.size() >= 4 ? std::clamp(std::strtof(nums[3].c_str(), nullptr), 0.0f, 1.0f) : 1.0f;
                return ColorRGBA{r, g, b, a};
            }
        }
    }
    if (s == "black") return ColorRGBA{0.0f, 0.0f, 0.0f, 1.0f};
    if (s == "white") return ColorRGBA{1.0f, 1.0f, 1.0f, 1.0f};
    if (s == "gray" || s == "grey") return ColorRGBA{0.5f, 0.5f, 0.5f, 1.0f};
    if (s == "red") return ColorRGBA{0.94f, 0.27f, 0.27f, 1.0f};
    if (s == "green") return ColorRGBA{0.13f, 0.77f, 0.37f, 1.0f};
    if (s == "blue") return ColorRGBA{0.23f, 0.51f, 0.96f, 1.0f};
    if (s == "yellow") return ColorRGBA{0.98f, 0.80f, 0.08f, 1.0f};
    if (s == "orange") return ColorRGBA{0.98f, 0.45f, 0.09f, 1.0f};
    if (s == "cyan") return ColorRGBA{0.02f, 0.71f, 0.83f, 1.0f};
    if (isCompatAuditEnabled()) {
        recordCompatIssue("unhandled_css_color", s, raw);
    }
    return ColorRGBA{0, 0, 0, 0};
}

static Align parseAlign(const std::string &v) {
    std::string s = toLowerCopy(trimStr(v));
    if (s == "center") return Align::Center;
    if (s == "flex-end" || s == "end") return Align::FlexEnd;
    if (s == "flex-start" || s == "start" || s == "baseline") return Align::FlexStart;
    if (s == "stretch") return Align::Stretch;
    return Align::Auto;
}

static bool parseAngleDeg(const std::string &tok, float &outDeg) {
    std::string s = toLowerCopy(trimStr(tok));
    if (s.empty()) return false;
    char *endp = nullptr;
    float v = std::strtof(s.c_str(), &endp);
    if (endp == s.c_str()) return false;
    std::string u = trimStr(std::string(endp));
    if (u == "deg" || u.empty()) {
        outDeg = v;
        return true;
    }
    if (u == "rad") {
        outDeg = v * (180.0f / static_cast<float>(M_PI));
        return true;
    }
    if (u == "turn") {
        outDeg = v * 360.0f;
        return true;
    }
    if (u == "grad") {
        outDeg = v * 0.9f;
        return true;
    }
    return false;
}

static bool parseLinearGradient(const std::string &raw, LinearGradient &out) {
    out = LinearGradient{};
    std::string lower = toLowerCopy(raw);
    size_t gPos = lower.find("linear-gradient(");
    if (gPos == std::string::npos) return false;
    size_t openParen = gPos + 15;
    int depth = 0;
    size_t closeParen = std::string::npos;
    for (size_t i = openParen; i < raw.size(); ++i) {
        if (raw[i] == '(') ++depth;
        else if (raw[i] == ')') {
            --depth;
            if (depth == 0) {
                closeParen = i;
                break;
            }
        }
    }
    if (closeParen == std::string::npos || closeParen <= openParen + 1) return false;
    std::string inner = raw.substr(openParen + 1, closeParen - openParen - 1);

    std::vector<std::string> args;
    depth = 0;
    size_t start = 0;
    for (size_t i = 0; i <= inner.size(); ++i) {
        if (i == inner.size() || (inner[i] == ',' && depth == 0)) {
            std::string part = trimStr(inner.substr(start, i - start));
            if (!part.empty()) args.push_back(std::move(part));
            start = i + 1;
        } else if (inner[i] == '(') {
            ++depth;
        } else if (inner[i] == ')' && depth > 0) {
            --depth;
        }
    }
    if (args.empty()) return false;

    float angleDeg = 180.0f;
    size_t stopStart = 0;
    {
        std::string firstLow = toLowerCopy(args[0]);
        float parsedAng = 0.0f;
        if (parseAngleDeg(firstLow, parsedAng)) {
            angleDeg = parsedAng;
            stopStart = 1;
        } else if (firstLow.rfind("to ", 0) == 0) {
            auto dirs = splitWs(firstLow.substr(3));
            bool hasT = false, hasR = false, hasB = false, hasL = false;
            for (const auto &d : dirs) {
                if (d == "top") hasT = true;
                else if (d == "right") hasR = true;
                else if (d == "bottom") hasB = true;
                else if (d == "left") hasL = true;
            }
            if (hasT && hasR) angleDeg = 45.0f;
            else if (hasB && hasR) angleDeg = 135.0f;
            else if (hasB && hasL) angleDeg = 225.0f;
            else if (hasT && hasL) angleDeg = 315.0f;
            else if (hasT) angleDeg = 0.0f;
            else if (hasR) angleDeg = 90.0f;
            else if (hasB) angleDeg = 180.0f;
            else if (hasL) angleDeg = 270.0f;
            stopStart = 1;
        }
    }

    std::vector<GradientStop> stops;
    std::vector<bool> hasOffset;
    for (size_t i = stopStart; i < args.size(); ++i) {
        std::string tok = trimStr(args[i]);
        if (tok.empty()) continue;

        // Split `<color> [pct%]` respecting parentheses inside rgb(...) / rgba(...)
        size_t colorEnd = tok.size();
        std::string tailPos;
        size_t rp = tok.rfind(')');
        size_t sp = std::string::npos;
        if (rp != std::string::npos) {
            sp = tok.find_first_of(" \t\r\n", rp + 1);
        } else {
            sp = tok.find_first_of(" \t\r\n");
        }
        if (sp != std::string::npos) {
            std::string candidateTail = trimStr(tok.substr(sp + 1));
            if (!candidateTail.empty()) {
                colorEnd = sp;
                tailPos = candidateTail;
            }
        }
        ColorRGBA col = parseCssColor(trimStr(tok.substr(0, colorEnd)));
        float off = -1.0f;
        bool offOk = false;
        if (!tailPos.empty()) {
            char *endp = nullptr;
            float pv = std::strtof(tailPos.c_str(), &endp);
            if (endp != tailPos.c_str()) {
                std::string u = toLowerCopy(trimStr(std::string(endp)));
                if (u == "%") {
                    off = pv / 100.0f;
                    offOk = true;
                } else if (u.empty()) {
                    off = pv;
                    offOk = true;
                }
            }
        }
        stops.push_back(GradientStop{off, col});
        hasOffset.push_back(offOk);
    }

    if (stops.size() < 2) return false;
    if (!hasOffset.front()) {
        stops.front().offset = 0.0f;
        hasOffset.front() = true;
    }
    if (!hasOffset.back()) {
        stops.back().offset = 1.0f;
        hasOffset.back() = true;
    }
    size_t prevIdx = 0;
    for (size_t i = 1; i < stops.size(); ++i) {
        if (hasOffset[i]) {
            if (i > prevIdx + 1) {
                float a = stops[prevIdx].offset;
                float b = stops[i].offset;
                float span = static_cast<float>(i - prevIdx);
                for (size_t j = prevIdx + 1; j < i; ++j) {
                    stops[j].offset = a + (b - a) * (static_cast<float>(j - prevIdx) / span);
                }
            }
            prevIdx = i;
        }
    }

    out.active = true;
    out.angleDeg = angleDeg;
    out.stops = std::move(stops);
    return true;
}

static bool parseCssTransformScale(const std::string &val, float &outSx, float &outSy) {
    bool parsed = false;
    size_t sc = val.find("scale(");
    if (sc != std::string::npos) {
        size_t end = val.find(')', sc + 6);
        if (end != std::string::npos) {
            std::string inner = val.substr(sc + 6, end - (sc + 6));
            size_t comma = inner.find(',');
            if (comma != std::string::npos) {
                char *e1 = nullptr, *e2 = nullptr;
                std::string p1 = trimStr(inner.substr(0, comma));
                std::string p2 = trimStr(inner.substr(comma + 1));
                float sx = std::strtof(p1.c_str(), &e1);
                float sy = std::strtof(p2.c_str(), &e2);
                if (e1 != p1.c_str() && e2 != p2.c_str()) {
                    outSx = std::clamp(sx, 0.05f, 4.0f);
                    outSy = std::clamp(sy, 0.05f, 4.0f);
                    parsed = true;
                }
            } else {
                char *e1 = nullptr;
                std::string p1 = trimStr(inner);
                float s = std::strtof(p1.c_str(), &e1);
                if (e1 != p1.c_str()) {
                    outSx = outSy = std::clamp(s, 0.05f, 4.0f);
                    parsed = true;
                }
            }
        }
    }
    size_t sxPos = val.find("scaleX(");
    if (sxPos != std::string::npos) {
        size_t end = val.find(')', sxPos + 7);
        if (end != std::string::npos) {
            std::string p1 = trimStr(val.substr(sxPos + 7, end - (sxPos + 7)));
            char *e1 = nullptr;
            float sx = std::strtof(p1.c_str(), &e1);
            if (e1 != p1.c_str()) {
                outSx = std::clamp(sx, 0.05f, 4.0f);
                parsed = true;
            }
        }
    }
    size_t syPos = val.find("scaleY(");
    if (syPos != std::string::npos) {
        size_t end = val.find(')', syPos + 7);
        if (end != std::string::npos) {
            std::string p1 = trimStr(val.substr(syPos + 7, end - (syPos + 7)));
            char *e1 = nullptr;
            float sy = std::strtof(p1.c_str(), &e1);
            if (e1 != p1.c_str()) {
                outSy = std::clamp(sy, 0.05f, 4.0f);
                parsed = true;
            }
        }
    }
    return parsed;
}

void applyStyleProp(ComputedStyle &st, const std::string &rawKey, const std::string &rawVal,
                    float vw, float vh, float pxScale, float designHeight) {
    std::string key = kebabToCamel(trimStr(rawKey));
    std::string val = trimStr(rawVal);
    if (key.empty()) return;
    if (pxScale <= 0.0f) pxScale = 1.0f;
    if (designHeight <= 1.0f) designHeight = 240.0f;
    auto parseLen = [&](const std::string &s) -> CssLength {
        return parseCssLengthScaled(s, pxScale, designHeight);
    };

    // Handle Weex/Falcon ':active' pseudo-class style keys (e.g. opacity:active, backgroundColor:active)
    if (key.size() > 7 && key.compare(key.size() - 7, 7, ":active") == 0) {
        std::string baseKey = key.substr(0, key.size() - 7);
        if (baseKey == "opacity") {
            st.activeOpacity = std::clamp(std::strtof(val.c_str(), nullptr), 0.0f, 1.0f);
            st.hasActiveOpacity = true;
            st.hasActiveStyle = true;
            return;
        }
        if (baseKey == "backgroundColor" || baseKey == "background" || baseKey == "backgroundImage") {
            std::string lv = toLowerCopy(val);
            size_t urlPos = lv.find("url(");
            if (urlPos != std::string::npos) {
                size_t start = urlPos + 4;
                size_t end = val.find(')', start);
                std::string u = (end != std::string::npos) ? val.substr(start, end - start) : val.substr(start);
                u = trimStr(u);
                if (u.size() >= 2 &&
                    ((u.front() == '"' && u.back() == '"') || (u.front() == '\'' && u.back() == '\''))) {
                    u = trimStr(u.substr(1, u.size() - 2));
                }
                st.activeBgImage = u;
                st.hasActiveStyle = true;
            } else {
                ColorRGBA c = parseCssColor(val);
                if (c.isVisible() || lv == "transparent") {
                    st.activeBgColor = c;
                    st.hasActiveBgColor = true;
                    st.hasActiveStyle = true;
                }
            }
            return;
        }
        if (baseKey == "borderColor" || baseKey == "borderTopColor" || baseKey == "borderBottomColor" ||
            baseKey == "borderLeftColor" || baseKey == "borderRightColor") {
            st.activeBorderColor = parseCssColor(val);
            st.hasActiveBorderColor = true;
            st.hasActiveStyle = true;
            return;
        }
        if (baseKey == "color") {
            ColorRGBA c = parseCssColor(val);
            if (c.isVisible()) {
                st.activeColor = c;
                st.hasActiveColor = true;
                st.hasActiveStyle = true;
            }
            return;
        }
        if (baseKey == "transform") {
            float sx = 1.0f, sy = 1.0f;
            if (parseCssTransformScale(val, sx, sy)) {
                st.activeScaleX = sx;
                st.activeScaleY = sy;
                st.hasActiveScale = true;
                st.hasActiveStyle = true;
            }
            return;
        }
        return;
    }

    if (key == "display") {
        st.displayNone = (toLowerCopy(val) == "none");
    } else if (key == "position") {
        std::string lv = toLowerCopy(val);
        if (lv == "absolute") st.position = PositionType::Absolute;
        else if (lv == "fixed") st.position = PositionType::Fixed;
        else st.position = PositionType::Relative;
    } else if (key == "flexDirection") {
        std::string lv = toLowerCopy(val);
        st.flexDirection = (lv.find("row") == 0) ? FlexDir::Row : FlexDir::Column;
    } else if (key == "flexWrap") {
        std::string lv = toLowerCopy(val);
        st.flexWrap = (lv == "wrap" || lv == "wrap-reverse");
    } else if (key == "flex") {
        auto parts = splitWs(val);
        if (parts.size() == 1) {
            if (parts[0] == "none") {
                st.flexGrow = 0.0f;
                st.flexShrink = 0.0f;
                st.flexShrinkExplicit = true;
                st.flexBasisFromFlexShorthand = false;
                st.flexBasis = CssLength{UnitType::Auto, 0.0f};
            } else {
                float fg = std::strtof(parts[0].c_str(), nullptr);
                st.flexGrow = fg;
                if (fg > 0.0f) {
                    st.flexShrink = 1.0f;
                    st.flexBasis = CssLength{UnitType::Px, 0.0f};
                    st.flexBasisFromFlexShorthand = true;
                } else {
                    st.flexBasisFromFlexShorthand = false;
                }
            }
        } else if (parts.size() >= 2) {
            st.flexGrow = std::strtof(parts[0].c_str(), nullptr);
            st.flexShrink = std::strtof(parts[1].c_str(), nullptr);
            st.flexShrinkExplicit = true;
            if (parts.size() >= 3) {
                st.flexBasis = parseLen(parts[2]);
                st.flexBasisFromFlexShorthand = false;
            } else if (st.flexGrow > 0.0f) {
                st.flexBasis = CssLength{UnitType::Px, 0.0f};
                st.flexBasisFromFlexShorthand = true;
            } else {
                st.flexBasisFromFlexShorthand = false;
            }
        }
    } else if (key == "flexGrow") {
        st.flexGrow = std::max(0.0f, std::strtof(val.c_str(), nullptr));
    } else if (key == "flexShrink") {
        st.flexShrink = std::max(0.0f, std::strtof(val.c_str(), nullptr));
        st.flexShrinkExplicit = true;
    } else if (key == "flexBasis") {
        st.flexBasis = parseLen(val);
        st.flexBasisFromFlexShorthand = false;
    } else if (key == "justifyContent") {
        std::string lv = toLowerCopy(val);
        if (lv == "center") st.justifyContent = Justify::Center;
        else if (lv == "flex-end" || lv == "end") st.justifyContent = Justify::FlexEnd;
        else if (lv == "space-between") st.justifyContent = Justify::SpaceBetween;
        else if (lv == "space-around") st.justifyContent = Justify::SpaceAround;
        else if (lv == "space-evenly") st.justifyContent = Justify::SpaceEvenly;
        else st.justifyContent = Justify::FlexStart;
    } else if (key == "alignItems") {
        Align a = parseAlign(val);
        st.alignItems = (a == Align::Auto) ? Align::Stretch : a;
    } else if (key == "alignSelf") {
        st.alignSelf = parseAlign(val);
    } else if (key == "width") {
        st.width = parseLen(val);
    } else if (key == "height") {
        st.height = parseLen(val);
    } else if (key == "minWidth") {
        st.minWidth = parseLen(val);
    } else if (key == "minHeight") {
        st.minHeight = parseLen(val);
    } else if (key == "maxWidth") {
        st.maxWidth = parseLen(val);
    } else if (key == "maxHeight") {
        st.maxHeight = parseLen(val);
    } else if (key == "left") {
        st.left = parseLen(val);
    } else if (key == "top") {
        st.top = parseLen(val);
    } else if (key == "right") {
        st.right = parseLen(val);
    } else if (key == "bottom") {
        st.bottom = parseLen(val);
    } else if (key == "padding") {
        auto setPad = [&](const std::string &s, CssLength &dst) {
            CssLength l = parseLen(s);
            if (l.unit != UnitType::Auto && l.value < 0.0f) return;
            dst = l;
        };
        auto p = splitWs(val);
        if (p.size() == 1) {
            setPad(p[0], st.paddingTop);
            setPad(p[0], st.paddingRight);
            setPad(p[0], st.paddingBottom);
            setPad(p[0], st.paddingLeft);
        } else if (p.size() == 2) {
            setPad(p[0], st.paddingTop);
            setPad(p[0], st.paddingBottom);
            setPad(p[1], st.paddingRight);
            setPad(p[1], st.paddingLeft);
        } else if (p.size() == 3) {
            setPad(p[0], st.paddingTop);
            setPad(p[1], st.paddingRight);
            setPad(p[1], st.paddingLeft);
            setPad(p[2], st.paddingBottom);
        } else if (p.size() >= 4) {
            setPad(p[0], st.paddingTop);
            setPad(p[1], st.paddingRight);
            setPad(p[2], st.paddingBottom);
            setPad(p[3], st.paddingLeft);
        }
    } else if (key == "paddingTop") {
        CssLength l = parseLen(val);
        if (l.unit == UnitType::Auto || l.value >= 0.0f) st.paddingTop = l;
    } else if (key == "paddingRight") {
        CssLength l = parseLen(val);
        if (l.unit == UnitType::Auto || l.value >= 0.0f) st.paddingRight = l;
    } else if (key == "paddingBottom") {
        CssLength l = parseLen(val);
        if (l.unit == UnitType::Auto || l.value >= 0.0f) st.paddingBottom = l;
    } else if (key == "paddingLeft") {
        CssLength l = parseLen(val);
        if (l.unit == UnitType::Auto || l.value >= 0.0f) st.paddingLeft = l;
    } else if (key == "paddingHorizontal") {
        CssLength l = parseLen(val);
        if (l.unit == UnitType::Auto || l.value >= 0.0f) st.paddingLeft = st.paddingRight = l;
    } else if (key == "paddingVertical") {
        CssLength l = parseLen(val);
        if (l.unit == UnitType::Auto || l.value >= 0.0f) st.paddingTop = st.paddingBottom = l;
    } else if (key == "margin") {
        auto m = splitWs(val);
        if (m.size() == 1) {
            st.marginTop = st.marginRight = st.marginBottom = st.marginLeft = parseLen(m[0]);
        } else if (m.size() == 2) {
            st.marginTop = st.marginBottom = parseLen(m[0]);
            st.marginRight = st.marginLeft = parseLen(m[1]);
        } else if (m.size() == 3) {
            st.marginTop = parseLen(m[0]);
            st.marginRight = st.marginLeft = parseLen(m[1]);
            st.marginBottom = parseLen(m[2]);
        } else if (m.size() >= 4) {
            st.marginTop = parseLen(m[0]);
            st.marginRight = parseLen(m[1]);
            st.marginBottom = parseLen(m[2]);
            st.marginLeft = parseLen(m[3]);
        }
    } else if (key == "marginTop") {
        st.marginTop = parseLen(val);
    } else if (key == "marginRight") {
        st.marginRight = parseLen(val);
    } else if (key == "marginBottom") {
        st.marginBottom = parseLen(val);
    } else if (key == "marginLeft") {
        st.marginLeft = parseLen(val);
    } else if (key == "marginHorizontal") {
        st.marginLeft = st.marginRight = parseLen(val);
    } else if (key == "marginVertical") {
        st.marginTop = st.marginBottom = parseLen(val);
    } else if (key == "rowGap" || key == "row-gap") {
        st.rowGap = parseLen(val);
    } else if (key == "columnGap" || key == "column-gap") {
        st.columnGap = parseLen(val);
    } else if (key == "gap") {
        std::string a, b;
        size_t i = 0;
        while (i < val.size() && (val[i] == ' ' || val[i] == '\t')) ++i;
        while (i < val.size() && val[i] != ' ' && val[i] != '\t') a.push_back(val[i++]);
        while (i < val.size() && (val[i] == ' ' || val[i] == '\t')) ++i;
        while (i < val.size() && val[i] != ' ' && val[i] != '\t') b.push_back(val[i++]);
        if (!a.empty()) {
            st.rowGap = parseLen(a);
            st.columnGap = !b.empty() ? parseLen(b) : st.rowGap;
        }
    } else if (key == "borderWidth") {
        float bw = std::max(0.0f, parseLen(val).resolve(0, vw, vh));
        if (std::isnan(bw)) bw = 0.0f;
        st.borderTopWidth = st.borderRightWidth = st.borderBottomWidth = st.borderLeftWidth = bw;
    } else if (key == "borderTopWidth") {
        float bw = parseLen(val).resolve(0, vw, vh);
        st.borderTopWidth = std::isnan(bw) ? 0.0f : std::max(0.0f, bw);
    } else if (key == "borderRightWidth") {
        float bw = parseLen(val).resolve(0, vw, vh);
        st.borderRightWidth = std::isnan(bw) ? 0.0f : std::max(0.0f, bw);
    } else if (key == "borderBottomWidth") {
        float bw = parseLen(val).resolve(0, vw, vh);
        st.borderBottomWidth = std::isnan(bw) ? 0.0f : std::max(0.0f, bw);
    } else if (key == "borderLeftWidth") {
        float bw = parseLen(val).resolve(0, vw, vh);
        st.borderLeftWidth = std::isnan(bw) ? 0.0f : std::max(0.0f, bw);
    } else if (key == "borderColor" || key == "borderTopColor" || key == "borderBottomColor" ||
               key == "borderLeftColor" || key == "borderRightColor") {
        st.borderColor = parseCssColor(val);
    } else if (key == "border") {
        auto parts = splitWs(val);
        for (const auto &tok : parts) {
            std::string lt = toLowerCopy(tok);
            if (lt == "solid" || lt == "dashed" || lt == "dotted") continue;
            if (lt == "none") {
                st.borderTopWidth = st.borderRightWidth = st.borderBottomWidth = st.borderLeftWidth = 0.0f;
            } else if (!lt.empty() && (std::isdigit(static_cast<unsigned char>(lt[0])) || lt[0] == '.')) {
                float bw = parseLen(tok).resolve(0, vw, vh);
                if (!std::isnan(bw)) {
                    st.borderTopWidth = st.borderRightWidth = st.borderBottomWidth = st.borderLeftWidth = bw;
                }
            } else {
                ColorRGBA c = parseCssColor(tok);
                if (c.isVisible()) st.borderColor = c;
            }
        }
    } else if (key == "borderRadius") {
        auto parts = splitWs(val);
        float vals[4] = {0.0f, 0.0f, 0.0f, 0.0f};
        int cnt = 0;
        for (const auto &tok : parts) {
            if (cnt >= 4) break;
            float br = parseLen(tok).resolve(0, vw, vh);
            if (!std::isnan(br)) {
                vals[cnt++] = std::max(0.0f, br);
            }
        }
        if (cnt > 0) {
            if (cnt == 1) {
                vals[1] = vals[2] = vals[3] = vals[0];
            } else if (cnt == 2) {
                vals[2] = vals[0];
                vals[3] = vals[1];
            } else if (cnt == 3) {
                vals[3] = vals[1];
            }
            st.borderRadiusTL = vals[0];
            st.borderRadiusTR = vals[1];
            st.borderRadiusBR = vals[2];
            st.borderRadiusBL = vals[3];
            st.hasPerCornerRadius = (std::fabs(vals[0] - vals[1]) > 0.1f ||
                                     std::fabs(vals[0] - vals[2]) > 0.1f ||
                                     std::fabs(vals[0] - vals[3]) > 0.1f);
            st.borderRadius = std::max({vals[0], vals[1], vals[2], vals[3]});
        }
    } else if (key == "borderTopLeftRadius") {
        float br = parseLen(val).resolve(0, vw, vh);
        if (!std::isnan(br)) {
            st.borderRadiusTL = std::max(0.0f, br);
            st.hasPerCornerRadius = true;
            st.borderRadius = std::max({st.borderRadiusTL, st.borderRadiusTR, st.borderRadiusBR, st.borderRadiusBL});
        }
    } else if (key == "borderTopRightRadius") {
        float br = parseLen(val).resolve(0, vw, vh);
        if (!std::isnan(br)) {
            st.borderRadiusTR = std::max(0.0f, br);
            st.hasPerCornerRadius = true;
            st.borderRadius = std::max({st.borderRadiusTL, st.borderRadiusTR, st.borderRadiusBR, st.borderRadiusBL});
        }
    } else if (key == "borderBottomRightRadius") {
        float br = parseLen(val).resolve(0, vw, vh);
        if (!std::isnan(br)) {
            st.borderRadiusBR = std::max(0.0f, br);
            st.hasPerCornerRadius = true;
            st.borderRadius = std::max({st.borderRadiusTL, st.borderRadiusTR, st.borderRadiusBR, st.borderRadiusBL});
        }
    } else if (key == "borderBottomLeftRadius") {
        float br = parseLen(val).resolve(0, vw, vh);
        if (!std::isnan(br)) {
            st.borderRadiusBL = std::max(0.0f, br);
            st.hasPerCornerRadius = true;
            st.borderRadius = std::max({st.borderRadiusTL, st.borderRadiusTR, st.borderRadiusBR, st.borderRadiusBL});
        }
    } else if (key == "backgroundColor" || key == "background" || key == "backgroundImage") {
        std::string lv = toLowerCopy(val);
        size_t gradPos = lv.find("linear-gradient(");
        size_t urlPos = lv.find("url(");
        if (gradPos != std::string::npos && parseLinearGradient(val, st.bgGradient)) {
            st.backgroundImage.clear();
            if (key == "background" || key == "backgroundColor") {
                st.backgroundColor = ColorRGBA{0, 0, 0, 0};
            }
        } else if (urlPos != std::string::npos) {
            size_t start = urlPos + 4;
            size_t end = val.find(')', start);
            std::string u = (end != std::string::npos) ? val.substr(start, end - start) : val.substr(start);
            u = trimStr(u);
            if (u.size() >= 2 &&
                ((u.front() == '"' && u.back() == '"') || (u.front() == '\'' && u.back() == '\''))) {
                u = trimStr(u.substr(1, u.size() - 2));
            }
            st.backgroundImage = u;
            st.bgGradient = LinearGradient{};
        } else if (key == "backgroundImage" && (lv == "none" || lv.empty())) {
            st.backgroundImage.clear();
            st.bgGradient = LinearGradient{};
        } else {
            ColorRGBA c = parseCssColor(val);
            if (c.isVisible() || lv == "transparent") {
                st.backgroundColor = c;
                if (key == "background") st.bgGradient = LinearGradient{};
            }
            if (key == "background" && (lv == "none" || lv == "transparent")) {
                st.backgroundImage.clear();
                st.bgGradient = LinearGradient{};
            }
        }
    } else if (key == "color") {
        ColorRGBA c = parseCssColor(val);
        if (c.isVisible()) {
            st.color = c;
            st.hasExplicitColor = true;
        }
    } else if (key == "opacity") {
        st.opacity = std::clamp(std::strtof(val.c_str(), nullptr), 0.0f, 1.0f);
    } else if (key == "zIndex") {
        st.zIndex = std::atoi(val.c_str());
    } else if (key == "pointerEvents") {
        st.pointerEventsNone = (toLowerCopy(val) == "none");
    } else if (key == "visibility") {
        st.visibilityHidden = (toLowerCopy(val) == "hidden");
    } else if (key == "overflow" || key == "overflowY" || key == "overflowX") {
        std::string lv = toLowerCopy(val);
        st.overflowHidden = (lv != "visible");
        st.overflowExplicit = true;
    } else if (key == "objectFit" || key == "object-fit") {
        std::string lv = toLowerCopy(val);
        if (lv == "cover" || lv == "aspectfill") {
            st.objectFit = ObjectFit::Cover;
        } else if (lv == "fill") {
            st.objectFit = ObjectFit::Fill;
        } else if (lv == "contain" || lv == "aspectfit" || lv == "scale-down") {
            st.objectFit = ObjectFit::Contain;
        }
    } else if (key == "fontSize") {
        float fs = parseLen(val).resolve(0, vw, vh);
        if (!std::isnan(fs) && fs > 1.0f) {
            st.fontSize = fs;
            st.hasExplicitFontSize = true;
        }
    } else if (key == "fontWeight") {
        std::string lv = toLowerCopy(val);
        if (lv == "bold" || lv == "semibold") {
            st.fontWeight = 700;
            st.hasExplicitFontWeight = true;
        } else if (lv == "normal" || lv == "regular") {
            st.fontWeight = 400;
            st.hasExplicitFontWeight = true;
        } else {
            int w = std::atoi(val.c_str());
            if (w >= 100) {
                st.fontWeight = w;
                st.hasExplicitFontWeight = true;
            }
        }
    } else if (key == "fontStyle") {
        std::string lv = toLowerCopy(val);
        if (lv == "italic" || lv == "oblique") {
            st.fontItalic = true;
            st.hasExplicitFontItalic = true;
        } else if (lv == "normal") {
            st.fontItalic = false;
            st.hasExplicitFontItalic = true;
        }
    } else if (key == "textDecoration") {
        std::string lv = toLowerCopy(val);
        if (lv.find("underline") != std::string::npos) {
            st.textDecoration = TextDecoration::Underline;
            st.hasExplicitTextDecoration = true;
        } else if (lv.find("line-through") != std::string::npos) {
            st.textDecoration = TextDecoration::LineThrough;
            st.hasExplicitTextDecoration = true;
        } else if (lv == "none") {
            st.textDecoration = TextDecoration::None;
            st.hasExplicitTextDecoration = true;
        }
    } else if (key == "textOverflow") {
        std::string lv = toLowerCopy(val);
        st.textOverflowEllipsis = (lv == "ellipsis");
    } else if (key == "textAlign") {
        std::string lv = toLowerCopy(val);
        if (lv == "center") st.textAlign = TextAlign::Center;
        else if (lv == "right" || lv == "end") st.textAlign = TextAlign::Right;
        else st.textAlign = TextAlign::Left;
    } else if (key == "lines" || key == "maxLines" || key == "webkitLineClamp") {
        st.maxLines = std::max(0, std::atoi(val.c_str()));
    } else if (key == "whiteSpace") {
        if (toLowerCopy(val) == "nowrap" && st.maxLines == 0) {
            st.maxLines = 1;
        }
    } else if (key == "transitionDuration") {
        std::string lv = toLowerCopy(trimStr(val));
        char *endp = nullptr;
        float dv = std::strtof(lv.c_str(), &endp);
        if (endp != lv.c_str() && dv >= 0.0f) {
            std::string u = trimStr(std::string(endp));
            int ms = (u == "s") ? static_cast<int>(std::lround(dv * 1000.0f))
                                : static_cast<int>(std::lround(dv));
            st.transitionDurationMs = std::clamp(ms, 0, 2000);
        }
    } else if (key == "lineHeight") {
        std::string s = trimStr(val);
        char *endp = nullptr;
        float num = std::strtof(s.c_str(), &endp);
        if (endp != s.c_str()) {
            std::string unit = toLowerCopy(trimStr(std::string(endp)));
            if (unit.empty() && num > 0.0f && num <= 4.0f) {
                st.lineHeight = num;
            } else {
                float lhPx = parseLen(val).resolve(st.fontSize, vw, vh);
                if (!std::isnan(lhPx) && lhPx > 0.0f) st.lineHeight = lhPx;
            }
        }
    } else if (key == "letterSpacing") {
        float ls = parseLen(val).resolve(0, vw, vh);
        if (!std::isnan(ls)) st.letterSpacing = ls;
    } else if (key == "transform") {
        st.translateX = CssLength{UnitType::Px, 0.0f};
        st.translateY = CssLength{UnitType::Px, 0.0f};
        st.scaleX = 1.0f;
        st.scaleY = 1.0f;
        st.rotateDeg = 0.0f;
        bool parsedAny = false;
        size_t pos = 0;
        while (pos < val.size()) {
            while (pos < val.size() && (std::isspace(static_cast<unsigned char>(val[pos])) || val[pos] == ',')) ++pos;
            if (pos >= val.size()) break;
            size_t lp = val.find('(', pos);
            if (lp == std::string::npos) break;
            size_t rp = val.find(')', lp + 1);
            if (rp == std::string::npos) break;
            std::string fnName = toLowerCopy(trimStr(val.substr(pos, lp - pos)));
            std::string argStr = val.substr(lp + 1, rp - lp - 1);
            pos = rp + 1;

            std::vector<std::string> fargs;
            size_t aStart = 0;
            while (aStart <= argStr.size()) {
                size_t cm = argStr.find(',', aStart);
                std::string tok = trimStr((cm == std::string::npos) ? argStr.substr(aStart) : argStr.substr(aStart, cm - aStart));
                if (!tok.empty()) fargs.push_back(std::move(tok));
                if (cm == std::string::npos) break;
                aStart = cm + 1;
            }
            if (fargs.empty()) continue;

            if (fnName == "translatex") {
                CssLength lx = parseLen(fargs[0]);
                if (!lx.isAuto()) {
                    st.translateX = lx;
                    parsedAny = true;
                }
            } else if (fnName == "translatey") {
                CssLength ly = parseLen(fargs[0]);
                if (!ly.isAuto()) {
                    st.translateY = ly;
                    parsedAny = true;
                }
            } else if (fnName == "translate" || fnName == "translate3d") {
                CssLength lx = parseLen(fargs[0]);
                if (!lx.isAuto()) {
                    st.translateX = lx;
                    parsedAny = true;
                }
                if (fargs.size() >= 2) {
                    CssLength ly = parseLen(fargs[1]);
                    if (!ly.isAuto()) {
                        st.translateY = ly;
                        parsedAny = true;
                    }
                }
            } else if (fnName == "rotate" || fnName == "rotatez") {
                float deg = 0.0f;
                if (parseAngleDeg(fargs[0], deg)) {
                    st.rotateDeg = deg;
                    parsedAny = true;
                }
            } else if (fnName == "scale") {
                char *e1 = nullptr;
                float sx = std::strtof(fargs[0].c_str(), &e1);
                if (e1 != fargs[0].c_str()) {
                    st.scaleX = std::clamp(sx, 0.05f, 4.0f);
                    st.scaleY = st.scaleX;
                    parsedAny = true;
                    if (fargs.size() >= 2) {
                        char *e2 = nullptr;
                        float sy = std::strtof(fargs[1].c_str(), &e2);
                        if (e2 != fargs[1].c_str()) {
                            st.scaleY = std::clamp(sy, 0.05f, 4.0f);
                        }
                    }
                }
            } else if (fnName == "scalex") {
                char *e1 = nullptr;
                float sx = std::strtof(fargs[0].c_str(), &e1);
                if (e1 != fargs[0].c_str()) {
                    st.scaleX = std::clamp(sx, 0.05f, 4.0f);
                    parsedAny = true;
                }
            } else if (fnName == "scaley") {
                char *e1 = nullptr;
                float sy = std::strtof(fargs[0].c_str(), &e1);
                if (e1 != fargs[0].c_str()) {
                    st.scaleY = std::clamp(sy, 0.05f, 4.0f);
                    parsedAny = true;
                }
            }
        }
        if (isCompatAuditEnabled() && !parsedAny && !val.empty() && toLowerCopy(val) != "none") {
            recordCompatIssue("unhandled_css_transform", val, rawKey);
        }
    } else if (key == "transformOrigin") {
        st.transformOriginX = CssLength{UnitType::Percent, 50.0f};
        st.transformOriginY = CssLength{UnitType::Percent, 50.0f};
        std::string spaced = val;
        for (char &c : spaced) {
            if (c == ',') c = ' ';
        }
        auto toks = splitWs(spaced);
        auto isXKw = [](const std::string &k) { return k == "left" || k == "right"; };
        auto isYKw = [](const std::string &k) { return k == "top" || k == "bottom"; };
        auto parseOriginX = [&](const std::string &tok) -> CssLength {
            std::string lk = toLowerCopy(tok);
            if (lk == "left") return CssLength{UnitType::Percent, 0.0f};
            if (lk == "center") return CssLength{UnitType::Percent, 50.0f};
            if (lk == "right") return CssLength{UnitType::Percent, 100.0f};
            return parseLen(tok);
        };
        auto parseOriginY = [&](const std::string &tok) -> CssLength {
            std::string lk = toLowerCopy(tok);
            if (lk == "top") return CssLength{UnitType::Percent, 0.0f};
            if (lk == "center") return CssLength{UnitType::Percent, 50.0f};
            if (lk == "bottom") return CssLength{UnitType::Percent, 100.0f};
            return parseLen(tok);
        };
        if (toks.size() == 1) {
            std::string lk = toLowerCopy(toks[0]);
            if (isYKw(lk)) {
                st.transformOriginY = parseOriginY(lk);
            } else {
                CssLength lx = parseOriginX(toks[0]);
                if (!lx.isAuto()) st.transformOriginX = lx;
            }
        } else if (toks.size() >= 2) {
            std::string t0 = toks[0];
            std::string t1 = toks[1];
            std::string l0 = toLowerCopy(t0);
            std::string l1 = toLowerCopy(t1);
            if (isYKw(l0) || isXKw(l1)) {
                std::swap(t0, t1);
            }
            CssLength lx = parseOriginX(t0);
            CssLength ly = parseOriginY(t1);
            if (!lx.isAuto()) st.transformOriginX = lx;
            if (!ly.isAuto()) st.transformOriginY = ly;
        }
    } else if (isCompatAuditEnabled()) {
        // Ignore benign defaults/hints that match OpenFalcon's layout, transition, or border model
        if (!((key == "boxSizing" && toLowerCopy(val) == "border-box") ||
              (key == "borderStyle" && toLowerCopy(val) == "solid") ||
              key == "fontFamily" || key == "alignContent" ||
              key == "transitionProperty" || key == "transitionTimingFunction" ||
              key == "transitionDelay" || key == "transition" ||
              key == "animationName" || key == "animationDuration" ||
              key == "animationTimingFunction" || key == "animationDelay" ||
              key == "animationIterationCount" || key == "animationDirection" ||
              key == "animationFillMode" || key == "animation" ||
              key == "backgroundRepeat" || key == "backgroundPosition" || key == "backgroundSize")) {
            recordCompatIssue("unhandled_css_prop", key, val);
        }
    }
}

namespace {

float resolveOrZero(const CssLength &len, float parentPx, float vw, float vh) {
    float v = len.resolve(parentPx, vw, vh);
    return std::isnan(v) ? 0.0f : v;
}

float clampDim(float v, const CssLength &minL, const CssLength &maxL, float parentPx, float vw, float vh) {
    float mn = minL.resolve(parentPx, vw, vh);
    float mx = maxL.resolve(parentPx, vw, vh);
    if (!std::isnan(mx)) v = std::min(v, mx);
    if (!std::isnan(mn)) v = std::max(v, mn);
    return std::max(0.0f, v);
}

void measureIntrinsic(DomNode *node, float availW, float vw, float vh, cairo_t *cr,
                      float &outW, float &outH) {
    const ComputedStyle &st = node->style;
    if (st.displayNone || node->tag == "#comment") {
        outW = outH = 0.0f;
        return;
    }

    const float keyW = std::isnan(availW) ? -1.0f : (std::round(availW * 4.0f) * 0.25f);
    if (node->intrinsicDirty) {
        node->intrinsicCache[0].valid = false;
        node->intrinsicCache[1].valid = false;
        node->intrinsicDirty = false;
    } else {
        for (int s = 0; s < 2; ++s) {
            const IntrinsicCacheSlot &slot = node->intrinsicCache[s];
            if (slot.valid && std::fabs(slot.availWKey - keyW) < 0.05f) {
                outW = slot.outW;
                outH = slot.outH;
                return;
            }
        }
    }

    auto commitCache = [&](float w, float h) {
        outW = w;
        outH = h;
        int targetSlot = (!node->intrinsicCache[0].valid) ? 0 : 1;
        node->intrinsicCache[targetSlot] = IntrinsicCacheSlot{true, keyW, w, h};
    };

    float padL = resolveOrZero(st.paddingLeft, availW, vw, vh) + st.borderLeftWidth;
    float padR = resolveOrZero(st.paddingRight, availW, vw, vh) + st.borderRightWidth;
    float padT = resolveOrZero(st.paddingTop, availW, vw, vh) + st.borderTopWidth;
    float padB = resolveOrZero(st.paddingBottom, availW, vw, vh) + st.borderBottomWidth;

    float explicitW = st.width.resolve(availW, vw, vh);
    float explicitH = st.height.resolve(vh, vw, vh);
    float maxW = st.maxWidth.resolve(availW, vw, vh);
    float minW = st.minWidth.resolve(availW, vw, vh);
    float boundW = !std::isnan(explicitW) ? explicitW : availW;
    if (!std::isnan(maxW)) boundW = std::isnan(boundW) ? maxW : std::min(boundW, maxW);
    if (!std::isnan(minW) && !std::isnan(boundW)) boundW = std::max(boundW, minW);

    if (!std::isnan(explicitW) && !std::isnan(explicitH)) {
        float w = clampDim(explicitW, st.minWidth, st.maxWidth, availW, vw, vh);
        float h = clampDim(explicitH, st.minHeight, st.maxHeight, vh, vw, vh);
        commitCache(w, h);
        return;
    }

    if (node->tag == "#text" || node->tag == "text") {
        const std::string &txt = node->resolvedText();
        float maxTextW = !std::isnan(boundW) ? std::max(0.0f, boundW - padL - padR) : NAN;
        TextMetrics tm = measureTextBlock(txt, st, maxTextW, cr);
        float w = !std::isnan(explicitW) ? explicitW : (tm.width + padL + padR);
        float h = !std::isnan(explicitH) ? explicitH : (tm.height + padT + padB);
        w = clampDim(w, st.minWidth, st.maxWidth, availW, vw, vh);
        h = clampDim(h, st.minHeight, st.maxHeight, vh, vw, vh);
        commitCache(w, h);
        return;
    }

    if (node->tag == "richtext") {
        float maxTextW = !std::isnan(boundW) ? std::max(0.0f, boundW - padL - padR) : NAN;
        RichTextLayout rtl = computeRichTextLayout(node, maxTextW, vw, vh, 1.0f, cr);
        float w = !std::isnan(explicitW) ? explicitW : (rtl.width + padL + padR);
        float h = !std::isnan(explicitH) ? explicitH : (rtl.height + padT + padB);
        w = clampDim(w, st.minWidth, st.maxWidth, availW, vw, vh);
        h = clampDim(h, st.minHeight, st.maxHeight, vh, vw, vh);
        commitCache(w, h);
        return;
    }

    if (node->tag == "input" || node->tag == "textarea") {
        auto itVal = node->attrs.find("value");
        const std::string *txtPtr = (itVal != node->attrs.end() && !itVal->second.empty()) ? &itVal->second : nullptr;
        if (!txtPtr) {
            auto itPh = node->attrs.find("placeholder");
            if (itPh != node->attrs.end() && !itPh->second.empty()) txtPtr = &itPh->second;
        }
        static const std::string kSpace(" ");
        TextMetrics tm = measureTextBlock(txtPtr ? *txtPtr : kSpace, st, NAN, cr);
        float defW = !std::isnan(availW) ? availW : 200.0f;
        float defH = (node->tag == "textarea" ? st.fontSize * 2.8f : tm.height) + padT + padB + 8.0f;
        float w = clampDim(!std::isnan(explicitW) ? explicitW : defW, st.minWidth, st.maxWidth, availW, vw, vh);
        float h = clampDim(!std::isnan(explicitH) ? explicitH : defH, st.minHeight, st.maxHeight, vh, vw, vh);
        commitCache(w, h);
        return;
    }

    if (node->tag == "seekbar") {
        float defW = !std::isnan(availW) ? availW : 240.0f;
        float defH = 28.0f + padT + padB;
        float w = clampDim(!std::isnan(explicitW) ? explicitW : defW, st.minWidth, st.maxWidth, availW, vw, vh);
        float h = clampDim(!std::isnan(explicitH) ? explicitH : defH, st.minHeight, st.maxHeight, vh, vw, vh);
        commitCache(w, h);
        return;
    }

    if (isImageTag(node->tag)) {
        float defImgSize = 48.0f;
        if (node->tag == "qrcode") {
            defImgSize = 180.0f;
            for (const char *k : {"backgroundSize", "size", "qrSize"}) {
                auto itSz = node->attrs.find(k);
                if (itSz != node->attrs.end() && !itSz->second.empty()) {
                    float parsedSz = parseCssLength(itSz->second).resolve(availW, vw, vh);
                    if (!std::isnan(parsedSz) && parsedSz > 4.0f) {
                        defImgSize = parsedSz;
                        break;
                    }
                }
            }
        }
        auto itW = node->attrs.find("__natW");
        auto itH = node->attrs.find("__natH");
        float natW = (node->tag != "qrcode" && itW != node->attrs.end())
                         ? std::strtof(itW->second.c_str(), nullptr)
                         : defImgSize;
        float natH = (node->tag != "qrcode" && itH != node->attrs.end())
                         ? std::strtof(itH->second.c_str(), nullptr)
                         : defImgSize;
        if (natW <= 0) natW = defImgSize;
        if (natH <= 0) natH = defImgSize;
        float w = 0.0f, h = 0.0f;
        if (!std::isnan(explicitW)) {
            w = explicitW;
            h = explicitW * (natH / natW);
        } else if (!std::isnan(explicitH)) {
            h = explicitH;
            w = explicitH * (natW / natH);
        } else {
            w = natW + padL + padR;
            h = natH + padT + padB;
        }
        w = clampDim(w, st.minWidth, st.maxWidth, availW, vw, vh);
        h = clampDim(h, st.minHeight, st.maxHeight, vh, vw, vh);
        commitCache(w, h);
        return;
    }

    // Generic flex container intrinsic measurement
    float innerAvailW = !std::isnan(boundW) ? std::max(0.0f, boundW - padL - padR) : NAN;
    float cGap = std::max(0.0f, resolveOrZero(st.columnGap, innerAvailW, vw, vh));
    float rGap = std::max(0.0f, resolveOrZero(st.rowGap, vh, vw, vh));
    float sumMain = 0.0f;
    float maxCross = 0.0f;
    int colItemCount = 0;
    bool isRow = (st.flexDirection == FlexDir::Row) || node->isHorizontalScroller();

    struct RowMeasItem {
        DomNode *ch;
        float cw;
        float chH;
        float mh;
        float mv;
    };
    std::vector<RowMeasItem> rowItems;
    if (isRow) rowItems.reserve(node->children.size());

    for (DomNode *ch : node->children) {
        if (ch->style.displayNone || ch->tag == "#comment") continue;
        if (ch->style.position == PositionType::Absolute || ch->style.position == PositionType::Fixed) continue;
        if (ch->tag == "#text" && ch->isWhitespaceOnlyText()) continue;

        float ml = resolveOrZero(ch->style.marginLeft, innerAvailW, vw, vh);
        float mr = resolveOrZero(ch->style.marginRight, innerAvailW, vw, vh);
        float mt = resolveOrZero(ch->style.marginTop, innerAvailW, vw, vh);
        float mb = resolveOrZero(ch->style.marginBottom, innerAvailW, vw, vh);
        float childHintW = NAN;
        if (!isRow || st.flexWrap) {
            if (!std::isnan(innerAvailW)) {
                childHintW = clampDim(std::max(0.0f, innerAvailW - ml - mr),
                                      ch->style.minWidth, ch->style.maxWidth, innerAvailW, vw, vh);
            } else {
                childHintW = ch->style.maxWidth.resolve(innerAvailW, vw, vh);
            }
        } else {
            childHintW = ch->style.width.resolve(innerAvailW, vw, vh);
            if (std::isnan(childHintW)) {
                childHintW = ch->style.maxWidth.resolve(innerAvailW, vw, vh);
            } else {
                childHintW = clampDim(childHintW, ch->style.minWidth, ch->style.maxWidth, innerAvailW, vw, vh);
            }
        }

        float cw = 0.0f, chH = 0.0f;
        measureIntrinsic(ch, childHintW, vw, vh, cr, cw, chH);
        if (isRow) {
            sumMain += cw + ml + mr;
            maxCross = std::max(maxCross, chH + mt + mb);
            rowItems.push_back(RowMeasItem{ch, cw, chH, ml + mr, mt + mb});
        } else {
            sumMain += chH + mt + mb;
            ++colItemCount;
            maxCross = std::max(maxCross, cw + ml + mr);
        }
    }

    if (isRow && !st.flexWrap && rowItems.size() > 1) {
        sumMain += static_cast<float>(rowItems.size() - 1) * cGap;
    } else if (!isRow && colItemCount > 1) {
        sumMain += static_cast<float>(colItemCount - 1) * rGap;
    }

    // If a row container wraps across multiple lines, compute wrapped multi-line width & height!
    if (isRow && st.flexWrap && !std::isnan(innerAvailW) && !rowItems.empty()) {
        float maxLineMain = 0.0f;
        float totalCross = 0.0f;
        float curLineMain = 0.0f;
        float curLineCross = 0.0f;
        bool firstInLine = true;
        int lineCount = 1;
        for (const auto &ri : rowItems) {
            float itemMain = ri.cw + ri.mh;
            float itemCross = ri.chH + ri.mv;
            float gapNeed = firstInLine ? 0.0f : cGap;
            if (!firstInLine && curLineMain + gapNeed + itemMain > innerAvailW + 0.5f) {
                maxLineMain = std::max(maxLineMain, curLineMain);
                totalCross += curLineCross;
                ++lineCount;
                curLineMain = itemMain;
                curLineCross = itemCross;
                firstInLine = false;
            } else {
                curLineMain += gapNeed + itemMain;
                curLineCross = std::max(curLineCross, itemCross);
                firstInLine = false;
            }
        }
        maxLineMain = std::max(maxLineMain, curLineMain);
        totalCross += curLineCross + (lineCount > 1 ? static_cast<float>(lineCount - 1) * rGap : 0.0f);
        sumMain = maxLineMain;
        maxCross = totalCross;
    }

    // If a non-scrolling single-line row overflows innerAvailW, flexShrink narrows children and wraps text taller!
    if (isRow && !st.flexWrap && !node->isHorizontalScroller() &&
        !std::isnan(innerAvailW) && sumMain > innerAvailW + 0.5f) {
        float freeMain = innerAvailW - sumMain;
        float sumWeightedShrink = 0.0f;
        for (const auto &ri : rowItems) {
            sumWeightedShrink += ri.ch->style.flexShrink * std::max(1.0f, ri.cw);
        }
        if (sumWeightedShrink > 0.0f) {
            maxCross = 0.0f;
            float newSumMain = (rowItems.size() > 1) ? static_cast<float>(rowItems.size() - 1) * cGap : 0.0f;
            for (auto &ri : rowItems) {
                if (ri.ch->style.flexShrink > 0.0f) {
                    float ratio = (ri.ch->style.flexShrink * std::max(1.0f, ri.cw)) / sumWeightedShrink;
                    float shrunkW = std::max(0.0f, ri.cw + freeMain * ratio);
                    shrunkW = clampDim(shrunkW, ri.ch->style.minWidth, ri.ch->style.maxWidth, innerAvailW, vw, vh);
                    if (ri.ch->style.height.isAuto() && std::fabs(shrunkW - ri.cw) > 0.5f) {
                        float dummyW = 0.0f, newH = 0.0f;
                        measureIntrinsic(ri.ch, shrunkW, vw, vh, cr, dummyW, newH);
                        ri.chH = clampDim(newH, ri.ch->style.minHeight, ri.ch->style.maxHeight, vh, vw, vh);
                    }
                    ri.cw = shrunkW;
                }
                newSumMain += ri.cw + ri.mh;
                maxCross = std::max(maxCross, ri.chH + ri.mv);
            }
            sumMain = newSumMain;
        }
    }

    float autoW = (isRow ? sumMain : maxCross) + padL + padR;
    float autoH = (isRow ? maxCross : sumMain) + padT + padB;
    float w = !std::isnan(explicitW) ? explicitW : autoW;
    float h = !std::isnan(explicitH) ? explicitH : autoH;
    w = clampDim(w, st.minWidth, st.maxWidth, availW, vw, vh);
    h = clampDim(h, st.minHeight, st.maxHeight, vh, vw, vh);
    commitCache(w, h);
}

struct FlexItem {
    DomNode *node = nullptr;
    float marginMainStart = 0.0f;
    float marginMainEnd = 0.0f;
    float marginCrossStart = 0.0f;
    float marginCrossEnd = 0.0f;
    float baseMain = 0.0f;
    float finalMain = 0.0f;
    float autoCross = 0.0f;
    float finalCross = 0.0f;
    bool crossIsAuto = false;
};

struct FlexLine {
    std::vector<FlexItem> items;
    float sumOuterBaseMain = 0.0f;
    float crossSize = 0.0f;
};

bool hasScrollableDescendantOrSelf(const DomNode *n) {
    if (!n || n->style.displayNone || n->tag == "#comment" || n->tag == "#text") return false;
    if (n->isScrollable() && !n->isSliderCarousel()) return true;
    for (const DomNode *ch : n->children) {
        if (ch && ch->style.position == PositionType::Relative && hasScrollableDescendantOrSelf(ch)) {
            return true;
        }
    }
    return false;
}

void layoutSubtree(DomNode *node, float x, float y, float w, float h,
                   float vw, float vh, cairo_t *cr) {
    const ComputedStyle &st = node->style;
    const float resolvedW = std::max(0.0f, w);
    const float resolvedH = std::max(0.0f, h);
    const float tx = resolveOrZero(st.translateX, resolvedW, vw, vh);
    const float ty = resolveOrZero(st.translateY, resolvedH, vw, vh);
    if (!node->subtreeLayoutDirty &&
        node->layoutValid &&
        std::fabs(w - node->lastLayoutW) < 0.05f &&
        std::fabs(h - node->lastLayoutH) < 0.05f &&
        std::fabs(vw - node->lastLayoutVw) < 0.05f &&
        std::fabs(vh - node->lastLayoutVh) < 0.05f) {
        node->layout.x = x + tx;
        node->layout.y = y + ty;
        return;
    }

    if (std::fabs(w - node->lastLayoutW) >= 0.5f || std::fabs(h - node->lastLayoutH) >= 0.5f) {
        node->hasAnimatedPosition = false;
    }

    node->layout.x = x + tx;
    node->layout.y = y + ty;
    node->layout.w = resolvedW;
    node->layout.h = resolvedH;

    if (st.displayNone || node->tag == "#comment") {
        node->layout.w = 0.0f;
        node->layout.h = 0.0f;
        node->layout.contentW = 0.0f;
        node->layout.contentH = 0.0f;
        node->hasFixedDescendant = false;
        node->hasImageDescendant = false;
        node->minSubtreeZ = node->maxSubtreeZ = 0;
        node->visualMinX = node->visualMinY = node->visualMaxX = node->visualMaxY = 0.0f;
        node->lastLayoutW = w;
        node->lastLayoutH = h;
        node->lastLayoutVw = vw;
        node->lastLayoutVh = vh;
        node->layoutValid = true;
        node->subtreeLayoutDirty = false;
        return;
    }

    float padL = resolveOrZero(st.paddingLeft, w, vw, vh) + st.borderLeftWidth;
    float padR = resolveOrZero(st.paddingRight, w, vw, vh) + st.borderRightWidth;
    float padT = resolveOrZero(st.paddingTop, w, vw, vh) + st.borderTopWidth;
    float padB = resolveOrZero(st.paddingBottom, w, vw, vh) + st.borderBottomWidth;

    float innerW = std::max(0.0f, w - padL - padR);
    float innerH = std::max(0.0f, h - padT - padB);

    bool isRow = (st.flexDirection == FlexDir::Row) || node->isHorizontalScroller();
    float containerMain = isRow ? innerW : innerH;
    float containerCross = isRow ? innerH : innerW;
    // Scrollable containers allow unbounded main-axis accumulation along scroll axis!
    bool unboundedMain = node->isScrollable();

    std::vector<FlexItem> allItems;
    std::vector<DomNode *> absChildren;
    bool richTextHasImg = false;

    if (node->tag == "richtext") {
        auto markRichTextChildrenClean = [&](auto &self, DomNode *cur) -> void {
            for (DomNode *ch : cur->children) {
                if (!ch) continue;
                if (isImageTag(ch->tag)) richTextHasImg = true;
                ch->layout = LayoutBox{};
                ch->hasFixedDescendant = false;
                ch->hasImageDescendant = isImageTag(ch->tag);
                ch->minSubtreeZ = ch->maxSubtreeZ = 0;
                ch->visualMinX = ch->visualMinY = ch->visualMaxX = ch->visualMaxY = 0.0f;
                ch->subtreeLayoutDirty = false;
                self(self, ch);
            }
        };
        markRichTextChildrenClean(markRichTextChildrenClean, node);
    } else {
        allItems.reserve(node->children.size());

        for (DomNode *ch : node->children) {
        if (ch->style.displayNone || ch->tag == "#comment") {
            ch->layout = LayoutBox{};
            ch->hasFixedDescendant = false;
            ch->hasImageDescendant = false;
            ch->minSubtreeZ = ch->maxSubtreeZ = 0;
            ch->visualMinX = ch->visualMinY = ch->visualMaxX = ch->visualMaxY = 0.0f;
            ch->subtreeLayoutDirty = false;
            continue;
        }
        if (ch->tag == "#text" && ch->isWhitespaceOnlyText()) {
            ch->layout = LayoutBox{};
            ch->hasFixedDescendant = false;
            ch->hasImageDescendant = false;
            ch->minSubtreeZ = ch->maxSubtreeZ = 0;
            ch->visualMinX = ch->visualMinY = ch->visualMaxX = ch->visualMaxY = 0.0f;
            ch->subtreeLayoutDirty = false;
            continue;
        }
        if (ch->style.position == PositionType::Absolute || ch->style.position == PositionType::Fixed ||
            ch->tag == "indicator") {
            absChildren.push_back(ch);
            continue;
        }

        const ComputedStyle &cs = ch->style;
        FlexItem item;
        item.node = ch;
        float ml = resolveOrZero(cs.marginLeft, innerW, vw, vh);
        float mr = resolveOrZero(cs.marginRight, innerW, vw, vh);
        float mt = resolveOrZero(cs.marginTop, innerW, vw, vh);
        float mb = resolveOrZero(cs.marginBottom, innerW, vw, vh);

        item.marginMainStart = isRow ? ml : mt;
        item.marginMainEnd = isRow ? mr : mb;
        item.marginCrossStart = isRow ? mt : ml;
        item.marginCrossEnd = isRow ? mb : mr;

        float cw = cs.width.resolve(innerW, vw, vh);
        float chH = cs.height.resolve(innerH, vw, vh);
        float basis = (unboundedMain && cs.flexBasisFromFlexShorthand &&
                       (isRow ? cs.width.isAuto() : cs.height.isAuto()))
                          ? NAN
                          : cs.flexBasis.resolve(containerMain, vw, vh);

        // Measure intrinsic dimensions ONLY when main or cross axis actually needs auto measurement
        float intrW = 0.0f, intrH = 0.0f;
        bool needMainIntr = std::isnan(basis) && std::isnan(isRow ? cw : chH);
        bool needCrossIntr = std::isnan(isRow ? chH : cw);
        if (needMainIntr || needCrossIntr) {
            float hintW = !std::isnan(cw) ? cw
                        : (isRow
                           ? (st.flexWrap && !unboundedMain ? innerW : NAN)
                           : std::max(0.0f, innerW - ml - mr));
            if (!std::isnan(hintW)) {
                hintW = clampDim(hintW, cs.minWidth, cs.maxWidth, innerW, vw, vh);
            } else {
                hintW = cs.maxWidth.resolve(innerW, vw, vh);
            }
            measureIntrinsic(ch, hintW, vw, vh, cr, intrW, intrH);
        }

        if (isRow) {
            float defMain = (node->isSliderCarousel() && innerW > 0.0f) ? innerW : intrW;
            item.baseMain = !std::isnan(basis) ? basis : (!std::isnan(cw) ? cw : defMain);
            item.baseMain = clampDim(item.baseMain, cs.minWidth, cs.maxWidth, innerW, vw, vh);
            item.crossIsAuto = std::isnan(chH);
            item.autoCross = !std::isnan(chH) ? chH : intrH;
            item.autoCross = clampDim(item.autoCross, cs.minHeight, cs.maxHeight, innerH, vw, vh);
        } else {
            float defMain = (node->isSliderCarousel() && innerH > 0.0f) ? innerH : intrH;
            item.baseMain = !std::isnan(basis) ? basis : (!std::isnan(chH) ? chH : defMain);
            item.baseMain = clampDim(item.baseMain, cs.minHeight, cs.maxHeight, innerH, vw, vh);
            item.crossIsAuto = std::isnan(cw);
            item.autoCross = !std::isnan(cw) ? cw : intrW;
            item.autoCross = clampDim(item.autoCross, cs.minWidth, cs.maxWidth, innerW, vw, vh);
        }
        item.finalMain = item.baseMain;
        item.finalCross = item.autoCross;
        allItems.push_back(item);
        }
    }

    // Page root container stretches single auto-sized root component to full viewport height (matches NWindow)
    if (node->parent == nullptr && !isRow && !unboundedMain && allItems.size() == 1 && innerH > 0.0f) {
        auto &only = allItems[0];
        const ComputedStyle &cs = only.node->style;
        if (cs.height.isAuto() && cs.flexBasis.isAuto() && cs.flexGrow == 0.0f) {
            float availFill = std::max(0.0f, innerH - only.marginMainStart - only.marginMainEnd);
            if (availFill > only.baseMain) {
                float stretched = clampDim(availFill, cs.minHeight, cs.maxHeight, innerH, vw, vh);
                only.baseMain = stretched;
                only.finalMain = stretched;
            }
        }
    }

    float cGapCss = std::max(0.0f, resolveOrZero(st.columnGap, innerW, vw, vh));
    float rGapCss = std::max(0.0f, resolveOrZero(st.rowGap, innerH, vw, vh));
    float mainGapCss = isRow ? cGapCss : rGapCss;
    float crossGapCss = isRow ? rGapCss : cGapCss;

    // Partition into flex lines
    std::vector<FlexLine> lines;
    if (!allItems.empty()) {
        lines.emplace_back();
        for (const auto &it : allItems) {
            float outer = it.baseMain + it.marginMainStart + it.marginMainEnd;
            float itemGap = lines.back().items.empty() ? 0.0f : mainGapCss;
            if (st.flexWrap && !lines.back().items.empty() &&
                (lines.back().sumOuterBaseMain + itemGap + outer > containerMain + 0.5f)) {
                lines.emplace_back();
                itemGap = 0.0f;
            }
            lines.back().items.push_back(it);
            lines.back().sumOuterBaseMain += itemGap + outer;
        }
    }

    // Resolve main-axis flexGrow / flexShrink and cross-axis line heights
    for (auto &line : lines) {
        float freeMain = containerMain - line.sumOuterBaseMain;
        if (!unboundedMain && freeMain > 0.01f) {
            float sumGrow = 0.0f;
            for (const auto &it : line.items) sumGrow += it.node->style.flexGrow;
            if (sumGrow > 0.0f) {
                for (auto &it : line.items) {
                    if (it.node->style.flexGrow > 0.0f) {
                        it.finalMain = it.baseMain + freeMain * (it.node->style.flexGrow / sumGrow);
                    }
                }
            }
        } else if (!unboundedMain && freeMain < -0.01f) {
            // Match Yoga defaults: in scrollers, or in column containers unless flexShrink/flexGrow is explicit
            // (or the item is / wraps a scrollable viewport that must shrink to its parent constraint),
            // do not shrink auto-sized text/rows vertically and clip lines.
            auto effShrink = [&](const FlexItem &it) -> float {
                const ComputedStyle &cs = it.node->style;
                if (node->isScrollable() && !cs.flexShrinkExplicit) return 0.0f;
                if (!isRow && !cs.flexShrinkExplicit && cs.flexGrow <= 0.0f &&
                    !hasScrollableDescendantOrSelf(it.node)) {
                    return 0.0f;
                }
                return cs.flexShrink;
            };
            float sumWeightedShrink = 0.0f;
            for (const auto &it : line.items) {
                sumWeightedShrink += effShrink(it) * std::max(1.0f, it.baseMain);
            }
            if (sumWeightedShrink > 0.0f) {
                for (auto &it : line.items) {
                    float sh = effShrink(it);
                    float ratio = (sh * std::max(1.0f, it.baseMain)) / sumWeightedShrink;
                    it.finalMain = std::max(0.0f, it.baseMain + freeMain * ratio);
                }
            }
        }

        // Re-clamp main dimensions & recompute cross size if row item width changed (e.g. text wrap!)
        float maxLineCross = 0.0f;
        for (auto &it : line.items) {
            const ComputedStyle &cs = it.node->style;
            if (isRow) {
                it.finalMain = clampDim(it.finalMain, cs.minWidth, cs.maxWidth, innerW, vw, vh);
                if (it.crossIsAuto && std::fabs(it.finalMain - it.baseMain) > 0.5f) {
                    float dummyW = 0.0f, newH = 0.0f;
                    measureIntrinsic(it.node, it.finalMain, vw, vh, cr, dummyW, newH);
                    it.autoCross = clampDim(newH, cs.minHeight, cs.maxHeight, innerH, vw, vh);
                }
            } else {
                it.finalMain = clampDim(it.finalMain, cs.minHeight, cs.maxHeight, innerH, vw, vh);
            }
            maxLineCross = std::max(maxLineCross, it.autoCross + it.marginCrossStart + it.marginCrossEnd);
        }
        line.crossSize = (lines.size() == 1 && containerCross > 0.0f) ? containerCross : maxLineCross;
    }

    // Place flex items and recurse
    float crossCursor = 0.0f;
    float maxRight = padL;
    float maxBottom = padT;

    for (size_t li = 0; li < lines.size(); ++li) {
        auto &line = lines[li];
        size_t n = line.items.size();
        float usedMain = (n > 1) ? static_cast<float>(n - 1) * mainGapCss : 0.0f;
        for (const auto &it : line.items) {
            usedMain += it.finalMain + it.marginMainStart + it.marginMainEnd;
        }
        float remMain = unboundedMain ? 0.0f : std::max(0.0f, containerMain - usedMain);
        float mainStart = 0.0f;
        float gapMain = 0.0f;

        switch (st.justifyContent) {
            case Justify::Center:
                mainStart = remMain * 0.5f;
                break;
            case Justify::FlexEnd:
                mainStart = remMain;
                break;
            case Justify::SpaceBetween:
                if (n > 1) gapMain = remMain / static_cast<float>(n - 1);
                break;
            case Justify::SpaceAround:
                if (n > 0) {
                    gapMain = remMain / static_cast<float>(n);
                    mainStart = gapMain * 0.5f;
                }
                break;
            case Justify::SpaceEvenly:
                if (n > 0) {
                    gapMain = remMain / static_cast<float>(n + 1);
                    mainStart = gapMain;
                }
                break;
            case Justify::FlexStart:
            default:
                break;
        }

        float mainCursor = mainStart;
        for (auto &it : line.items) {
            const ComputedStyle &cs = it.node->style;
            Align align = (cs.alignSelf != Align::Auto) ? cs.alignSelf : st.alignItems;

            float availItemCross = std::max(0.0f, line.crossSize - it.marginCrossStart - it.marginCrossEnd);
            if (align == Align::Stretch && it.crossIsAuto) {
                it.finalCross = isRow
                    ? clampDim(availItemCross, cs.minHeight, cs.maxHeight, innerH, vw, vh)
                    : clampDim(availItemCross, cs.minWidth, cs.maxWidth, innerW, vw, vh);
            } else {
                it.finalCross = it.autoCross;
            }

            float crossOffset = crossCursor + it.marginCrossStart;
            float extraCross = std::max(0.0f, availItemCross - it.finalCross);
            if (align == Align::Center) crossOffset += extraCross * 0.5f;
            else if (align == Align::FlexEnd) crossOffset += extraCross;

            float itemMainPos = mainCursor + it.marginMainStart;
            float childX = isRow ? (padL + itemMainPos) : (padL + crossOffset);
            float childY = isRow ? (padT + crossOffset) : (padT + itemMainPos);
            float childW = isRow ? it.finalMain : it.finalCross;
            float childH = isRow ? it.finalCross : it.finalMain;

            layoutSubtree(it.node, childX, childY, childW, childH, vw, vh, cr);

            const bool allowChildContentExpand =
                (!it.node->style.overflowHidden && !it.node->isScrollable()) ||
                (node->isScrollable() && !it.node->style.overflowExplicit && !it.node->isScrollable());
            float effChildW = allowChildContentExpand
                                  ? std::max(childW, it.node->layout.contentW)
                                  : childW;
            float effChildH = allowChildContentExpand
                                  ? std::max(childH, it.node->layout.contentH)
                                  : childH;
            maxRight = std::max(maxRight, childX + effChildW + (isRow ? it.marginMainEnd : it.marginCrossEnd));
            maxBottom = std::max(maxBottom, childY + effChildH + (isRow ? it.marginCrossEnd : it.marginMainEnd));

            mainCursor += it.marginMainStart + it.finalMain + it.marginMainEnd + gapMain + mainGapCss;
        }
        crossCursor += line.crossSize;
        if (li + 1 < lines.size()) crossCursor += crossGapCss;
    }

    // Place Absolute & Fixed children
    for (DomNode *ch : absChildren) {
        const ComputedStyle &cs = ch->style;
        bool isFixed = isViewportFixedNode(ch);
        float refW = isFixed ? vw : (w - st.borderLeftWidth - st.borderRightWidth);
        float refH = isFixed ? vh : (h - st.borderTopWidth - st.borderBottomWidth);
        float baseX = isFixed ? 0.0f : st.borderLeftWidth;
        float baseY = isFixed ? 0.0f : st.borderTopWidth;

        float l = cs.left.resolve(refW, vw, vh);
        float r = cs.right.resolve(refW, vw, vh);
        float t = cs.top.resolve(refH, vw, vh);
        float b = cs.bottom.resolve(refH, vw, vh);

        float cw = cs.width.resolve(refW, vw, vh);
        float chH = cs.height.resolve(refH, vw, vh);

        float intrW = 0.0f, intrH = 0.0f;
        bool needW = std::isnan(cw) && (std::isnan(l) || std::isnan(r));
        bool needH = std::isnan(chH) && (std::isnan(t) || std::isnan(b));
        if (needW || needH) {
            const bool unconstrainedAbsRow =
                std::isnan(cw) && (std::isnan(l) || std::isnan(r)) &&
                cs.maxWidth.isAuto() &&
                (cs.flexDirection == FlexDir::Row && !cs.flexWrap);
            float hintW = !std::isnan(cw) ? cw
                        : (!std::isnan(l) && !std::isnan(r) ? std::max(0.0f, refW - l - r)
                                                            : (unconstrainedAbsRow ? NAN : refW));
            measureIntrinsic(ch, hintW, vw, vh, cr, intrW, intrH);
        }

        if (std::isnan(cw)) {
            cw = (!std::isnan(l) && !std::isnan(r)) ? std::max(0.0f, refW - l - r) : intrW;
        }
        if (std::isnan(chH)) {
            chH = (!std::isnan(t) && !std::isnan(b)) ? std::max(0.0f, refH - t - b) : intrH;
        }
        cw = clampDim(cw, cs.minWidth, cs.maxWidth, refW, vw, vh);
        chH = clampDim(chH, cs.minHeight, cs.maxHeight, refH, vw, vh);

        float ml = resolveOrZero(cs.marginLeft, refW, vw, vh);
        float mr = resolveOrZero(cs.marginRight, refW, vw, vh);
        float mt = resolveOrZero(cs.marginTop, refH, vw, vh);
        float mb = resolveOrZero(cs.marginBottom, refH, vw, vh);

        // Yoga / CSS Flexbox §4.1 static position when both insets on an axis are 'auto':
        // align within the parent flex container's content box using justifyContent (main) and alignItems/alignSelf (cross).
        float staticX = baseX + (isFixed ? 0.0f : padL) + ml;
        float staticY = baseY + (isFixed ? 0.0f : padT) + mt;
        if (!isFixed) {
            const float availX = std::max(0.0f, innerW);
            const float availY = std::max(0.0f, innerH);
            const float outerW = cw + ml + mr;
            const float outerH = chH + mt + mb;
            const Align crossAlign = (cs.alignSelf != Align::Auto) ? cs.alignSelf : st.alignItems;

            auto justifyOffset = [&](float avail, float itemOuter) -> float {
                switch (st.justifyContent) {
                    case Justify::Center:
                    case Justify::SpaceAround:
                    case Justify::SpaceEvenly:
                        return (avail - itemOuter) * 0.5f;
                    case Justify::FlexEnd:
                        return avail - itemOuter;
                    case Justify::FlexStart:
                    case Justify::SpaceBetween:
                    default:
                        return 0.0f;
                }
            };
            auto alignOffset = [&](float avail, float itemOuter) -> float {
                switch (crossAlign) {
                    case Align::Center:
                        return (avail - itemOuter) * 0.5f;
                    case Align::FlexEnd:
                        return avail - itemOuter;
                    case Align::FlexStart:
                    case Align::Stretch:
                    case Align::Auto:
                    default:
                        return 0.0f;
                }
            };

            if (isRow) {
                staticX += justifyOffset(availX, outerW);
                staticY += alignOffset(availY, outerH);
            } else {
                staticX += alignOffset(availX, outerW);
                staticY += justifyOffset(availY, outerH);
            }
        }

        float cx = !std::isnan(l) ? (baseX + l + ml)
                 : (!std::isnan(r) ? (baseX + refW - r - mr - cw) : staticX);
        float cy = !std::isnan(t) ? (baseY + t + mt)
                 : (!std::isnan(b) ? (baseY + refH - b - mb - chH) : staticY);

        layoutSubtree(ch, cx, cy, cw, chH, vw, vh, cr);
    }

    node->layout.contentW = std::max(w, maxRight + padR);
    node->layout.contentH = std::max(h, maxBottom + padB);

    if (node->isSliderCarousel()) {
        if (node->isHorizontalScroller() && node->layout.w > 0.5f) {
            float maxX = std::max(0.0f, node->layout.contentW - node->layout.w);
            if (node->pendingSliderIndex >= 0) {
                node->scrollX = std::clamp(node->pendingSliderIndex * node->layout.w, 0.0f, maxX);
                node->pendingSliderIndex = -1;
            } else {
                node->scrollX = std::clamp(node->scrollX, 0.0f, maxX);
            }
            node->scrollY = 0.0f;
        } else if (!node->isHorizontalScroller() && node->layout.h > 0.5f) {
            float maxY = std::max(0.0f, node->layout.contentH - node->layout.h);
            if (node->pendingSliderIndex >= 0) {
                node->scrollY = std::clamp(node->pendingSliderIndex * node->layout.h, 0.0f, maxY);
                node->pendingSliderIndex = -1;
            } else {
                node->scrollY = std::clamp(node->scrollY, 0.0f, maxY);
            }
            node->scrollX = 0.0f;
        }
    }

    // Compute subtree visual bounding box (in node-local coords) & descendant flags for O(1) culling
    node->hasFixedDescendant = isViewportFixedNode(node);
    node->hasImageDescendant = (isImageTag(node->tag) || !st.backgroundImage.empty() || richTextHasImg);
    node->hasOverflowingChild = false;
    node->minSubtreeZ = 0;
    node->maxSubtreeZ = 0;
    float rawMinX = -2.0f;
    float rawMinY = -2.0f;
    float rawMaxX = node->layout.w + 2.0f;
    float rawMaxY = node->layout.h + 2.0f;
    const bool zeroAreaSelf = (node->layout.w <= 0.1f || node->layout.h <= 0.1f);
    const bool clipsChildren = node->isScrollable() ||
                               (st.overflowHidden && (!zeroAreaSelf || st.overflowExplicit));

    for (DomNode *ch : node->children) {
        if (ch->style.displayNone || ch->tag == "#comment") continue;
        if (ch->hasFixedDescendant) node->hasFixedDescendant = true;
        if (ch->hasImageDescendant) node->hasImageDescendant = true;
        if (ch->style.zIndex != 0) {
            node->minSubtreeZ = std::min(node->minSubtreeZ, ch->style.zIndex);
            node->maxSubtreeZ = std::max(node->maxSubtreeZ, ch->style.zIndex);
        } else {
            node->minSubtreeZ = std::min(node->minSubtreeZ, ch->minSubtreeZ);
            node->maxSubtreeZ = std::max(node->maxSubtreeZ, ch->maxSubtreeZ);
        }
        if (!isViewportFixedNode(ch) &&
            (ch->visualMaxX > ch->visualMinX) && (ch->visualMaxY > ch->visualMinY)) {
            const float cMinX = ch->layout.x + ch->visualMinX;
            const float cMinY = ch->layout.y + ch->visualMinY;
            const float cMaxX = ch->layout.x + ch->visualMaxX;
            const float cMaxY = ch->layout.y + ch->visualMaxY;
            if (!zeroAreaSelf &&
                (ch->layout.x < -0.5f || ch->layout.y < -0.5f ||
                 ch->layout.x + ch->layout.w > node->layout.w + 0.5f ||
                 ch->layout.y + ch->layout.h > node->layout.h + 0.5f ||
                 cMinX < -2.5f || cMinY < -2.5f ||
                 cMaxX > node->layout.w + 2.5f || cMaxY > node->layout.h + 2.5f)) {
                node->hasOverflowingChild = true;
            }
            if (!clipsChildren) {
                rawMinX = std::min(rawMinX, cMinX);
                rawMinY = std::min(rawMinY, cMinY);
                rawMaxX = std::max(rawMaxX, cMaxX);
                rawMaxY = std::max(rawMaxY, cMaxY);
            }
        }
    }

    float vMinX = rawMinX;
    float vMinY = rawMinY;
    float vMaxX = rawMaxX;
    float vMaxY = rawMaxY;
    if (styleHas2DTransform(st) && rawMaxX > rawMinX && rawMaxY > rawMinY) {
        float pivX = 0.0f, pivY = 0.0f;
        resolveTransformOrigin(st, node->layout.w, node->layout.h, vw, vh, pivX, pivY);
        const float cx[4] = {rawMinX, rawMaxX, rawMaxX, rawMinX};
        const float cy[4] = {rawMinY, rawMinY, rawMaxY, rawMaxY};
        float tMinX = 1e9f, tMinY = 1e9f, tMaxX = -1e9f, tMaxY = -1e9f;
        for (int k = 0; k < 4; ++k) {
            float tx = 0.0f, ty = 0.0f;
            transformLocalToParent2D(cx[k], cy[k], 0.0f, 0.0f, pivX, pivY,
                                     st.rotateDeg, st.scaleX, st.scaleY, tx, ty);
            tMinX = std::min(tMinX, tx);
            tMinY = std::min(tMinY, ty);
            tMaxX = std::max(tMaxX, tx);
            tMaxY = std::max(tMaxY, ty);
        }
        vMinX = tMinX - 1.0f;
        vMinY = tMinY - 1.0f;
        vMaxX = tMaxX + 1.0f;
        vMaxY = tMaxY + 1.0f;
    }

    node->visualMinX = vMinX;
    node->visualMinY = vMinY;
    node->visualMaxX = vMaxX;
    node->visualMaxY = vMaxY;
    node->lastLayoutW = w;
    node->lastLayoutH = h;
    node->lastLayoutVw = vw;
    node->lastLayoutVh = vh;
    node->layoutValid = true;
    node->subtreeLayoutDirty = false;
}

} // namespace

uint64_t layoutFontEpoch() {
    return g_layoutFontEpoch.load(std::memory_order_acquire);
}

void clearLayoutFontCaches() {
    g_layoutFontEpoch.fetch_add(1, std::memory_order_acq_rel);
}

const char *defaultUiFontFamily() {
    static std::mutex sFamMtx;
    static std::vector<std::unique_ptr<std::string>> sInterned;
    static uint64_t sCachedEpoch = 0;
    static const char *sCachedPtr = nullptr;

    const uint64_t curEpoch = g_layoutFontEpoch.load(std::memory_order_acquire);
    std::lock_guard<std::mutex> lk(sFamMtx);
    if (sCachedPtr && sCachedEpoch == curEpoch) {
        return sCachedPtr;
    }

    auto resolveNow = []() -> std::string {
        if (const char *env = std::getenv("OPENFALCON_FONT_FAMILY")) {
            if (*env) return env;
        }
        const std::string profFam = activeDeviceProfile().defaultFontFamily;
#if defined(OF_USE_FREETYPE_FONTS)
        if (!profFam.empty()) return profFam;
#else
        if (!profFam.empty() && profFam != "WenQuanYi Micro Hei") {
            return profFam;
        }
        struct FontCandidate {
            const char *path;
            const char *family;
        };
        static const FontCandidate kCandidates[] = {
            {"/usr/share/fonts/youdao/NotoSansSC-Regular.otf", "Noto Sans SC"},
            {"/usr/share/fonts/youdao/OPPOSans-R.ttf", "OPPOSans"},
            {"/usr/share/fonts/truetype/wqy/wqy-microhei.ttc", "WenQuanYi Micro Hei"},
            {"/usr/share/fonts/wenquanyi/wqy-microhei/wqy-microhei.ttc", "WenQuanYi Micro Hei"},
            {"/usr/share/fonts/wqy-microhei/wqy-microhei.ttc", "WenQuanYi Micro Hei"},
            {"/usr/share/fonts/opentype/noto/NotoSansCJK-Regular.ttc", "Noto Sans CJK SC"},
            {"/usr/share/fonts/noto-cjk/NotoSansCJK-Regular.ttc", "Noto Sans CJK SC"},
        };
        for (const auto &c : kCandidates) {
            if (access(c.path, R_OK) == 0) {
                return c.family;
            }
        }
        if (!profFam.empty()) return profFam;
#endif
        return "WenQuanYi Micro Hei";
    };

    std::string chosen = resolveNow();
    const char *interned = nullptr;
    for (const auto &p : sInterned) {
        if (*p == chosen) {
            interned = p->c_str();
            break;
        }
    }
    if (!interned) {
        sInterned.push_back(std::make_unique<std::string>(std::move(chosen)));
        interned = sInterned.back()->c_str();
    }
    sCachedPtr = interned;
    sCachedEpoch = curEpoch;
    return sCachedPtr;
}

void computeFlexLayout(DomNode *root, float viewportW, float viewportH, cairo_t *measureCr) {
    if (!root) return;
    layoutSubtree(root, 0.0f, 0.0f, viewportW, viewportH, viewportW, viewportH, measureCr);
}

} // namespace openfalcon
