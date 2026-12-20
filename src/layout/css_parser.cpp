// SPDX-License-Identifier: MIT
#include "openfalcon/compat_audit.h"
#include "openfalcon/dom_node.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <string>
#include <string_view>
#include <vector>

namespace openfalcon {

namespace {

constexpr bool isAsciiSpace(char c) {
    return c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == '\v' || c == '\f';
}

constexpr char toLowerAscii(char c) {
    return (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c;
}

constexpr char toUpperAscii(char c) {
    return (c >= 'a' && c <= 'z') ? static_cast<char>(c - 'a' + 'A') : c;
}

constexpr std::string_view trimSv(std::string_view sv) {
    while (!sv.empty() && isAsciiSpace(sv.front())) sv.remove_prefix(1);
    while (!sv.empty() && isAsciiSpace(sv.back())) sv.remove_suffix(1);
    return sv;
}

constexpr bool eqIgnoreCaseSv(std::string_view a, std::string_view b) {
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); ++i) {
        if (toLowerAscii(a[i]) != toLowerAscii(b[i])) return false;
    }
    return true;
}

constexpr uint64_t cssFnv1a(std::string_view sv) {
    uint64_t h = 14695981039346656037ULL;
    for (size_t i = 0; i < sv.size(); ++i) {
        h ^= static_cast<unsigned char>(sv[i]);
        h *= 1099511628211ULL;
    }
    return h;
}

constexpr const char *kKnownCssPropKeys[] = {
    "display",
    "position",
    "flexDirection",
    "flexWrap",
    "flex",
    "flexGrow",
    "flexShrink",
    "flexBasis",
    "justifyContent",
    "alignItems",
    "alignSelf",
    "width",
    "height",
    "minWidth",
    "minHeight",
    "maxWidth",
    "maxHeight",
    "left",
    "top",
    "right",
    "bottom",
    "padding",
    "paddingTop",
    "paddingRight",
    "paddingBottom",
    "paddingLeft",
    "paddingHorizontal",
    "paddingVertical",
    "margin",
    "marginTop",
    "marginRight",
    "marginBottom",
    "marginLeft",
    "marginHorizontal",
    "marginVertical",
    "rowGap",
    "columnGap",
    "gap",
    "borderWidth",
    "borderTopWidth",
    "borderRightWidth",
    "borderBottomWidth",
    "borderLeftWidth",
    "borderColor",
    "borderTopColor",
    "borderBottomColor",
    "borderLeftColor",
    "borderRightColor",
    "border",
    "borderRadius",
    "borderTopLeftRadius",
    "borderTopRightRadius",
    "borderBottomRightRadius",
    "borderBottomLeftRadius",
    "backgroundColor",
    "background",
    "backgroundImage",
    "color",
    "opacity",
    "zIndex",
    "pointerEvents",
    "visibility",
    "overflow",
    "overflowY",
    "overflowX",
    "objectFit",
    "fontSize",
    "fontWeight",
    "fontStyle",
    "textDecoration",
    "textOverflow",
    "textAlign",
    "lines",
    "maxLines",
    "webkitLineClamp",
    "whiteSpace",
    "transitionDuration",
    "lineHeight",
    "letterSpacing",
    "transform",
    "transformOrigin",
};

constexpr uint64_t cssFnv1aCstr(const char *s) {
    uint64_t h = 14695981039346656037ULL;
    for (size_t i = 0; s[i] != '\0'; ++i) {
        h ^= static_cast<unsigned char>(s[i]);
        h *= 1099511628211ULL;
    }
    return h;
}

constexpr bool allCssPropHashesUnique() {
    constexpr size_t N = sizeof(kKnownCssPropKeys) / sizeof(kKnownCssPropKeys[0]);
    for (size_t i = 0; i < N; ++i) {
        const uint64_t hi = cssFnv1aCstr(kKnownCssPropKeys[i]);
        for (size_t j = i + 1; j < N; ++j) {
            if (hi == cssFnv1aCstr(kKnownCssPropKeys[j])) return false;
        }
    }
    return true;
}

static_assert(allCssPropHashesUnique(), "CSS property FNV-1a hash collision detected");

// Zero-allocation stack normalization: trims, detects ':active' suffix, converts kebab-case to camelCase.
// Falls back to outHeap only when the raw key exceeds 63 bytes.
std::string_view normalizeCssPropKey(std::string_view rawKey,
                                     char (&outBuf)[64],
                                     bool &outIsActive,
                                     std::string &outHeap) {
    rawKey = trimSv(rawKey);
    outIsActive = false;
    if (rawKey.size() > 7 && rawKey.compare(rawKey.size() - 7, 7, ":active") == 0) {
        outIsActive = true;
        rawKey.remove_suffix(7);
    }
    if (rawKey.empty()) return {};
    if (rawKey.size() <= 63) {
        size_t len = 0;
        bool upperNext = false;
        for (char c : rawKey) {
            if (c == '-') {
                if (len > 0) upperNext = true;
            } else if (upperNext) {
                outBuf[len++] = toUpperAscii(c);
                upperNext = false;
            } else {
                outBuf[len++] = c;
            }
        }
        return std::string_view(outBuf, len);
    }
    outHeap.clear();
    outHeap.reserve(rawKey.size());
    bool upperNext = false;
    for (char c : rawKey) {
        if (c == '-') {
            if (!outHeap.empty()) upperNext = true;
        } else if (upperNext) {
            outHeap.push_back(toUpperAscii(c));
            upperNext = false;
        } else {
            outHeap.push_back(c);
        }
    }
    return outHeap;
}

std::string trimStr(const std::string &s) {
    std::string_view sv = trimSv(s);
    return std::string(sv.data(), sv.size());
}

std::string toLowerCopy(std::string_view s) {
    std::string out(s);
    for (char &c : out) c = toLowerAscii(c);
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

CssLength parseCssLengthScaled(const std::string &raw, float pxScale, float designHeight = 240.0f) {
    CssLength len = parseCssLength(raw);
    if (len.unit == UnitType::Px) {
        len.value *= pxScale;
    } else if (len.unit == UnitType::Spx && designHeight > 1.0f && std::fabs(designHeight - 240.0f) > 0.01f) {
        len.value *= (240.0f / designHeight);
    }
    return len;
}

Align parseAlign(std::string_view v) {
    std::string_view s = trimSv(v);
    if (eqIgnoreCaseSv(s, "center")) return Align::Center;
    if (eqIgnoreCaseSv(s, "flex-end") || eqIgnoreCaseSv(s, "end")) return Align::FlexEnd;
    if (eqIgnoreCaseSv(s, "flex-start") || eqIgnoreCaseSv(s, "start") || eqIgnoreCaseSv(s, "baseline")) {
        return Align::FlexStart;
    }
    if (eqIgnoreCaseSv(s, "stretch")) return Align::Stretch;
    return Align::Auto;
}

bool parseAngleDeg(const std::string &tok, float &outDeg) {
    std::string s = toLowerCopy(trimSv(tok));
    if (s.empty()) return false;
    char *endp = nullptr;
    float v = std::strtof(s.c_str(), &endp);
    if (endp == s.c_str()) return false;
    std::string_view u = trimSv(endp);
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

bool parseLinearGradient(const std::string &raw, LinearGradient &out) {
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

        size_t colorEnd = tok.size();
        std::string tailPos;
        size_t rp = tok.rfind(')');
        size_t sp = (rp != std::string::npos)
                        ? tok.find_first_of(" \t\r\n", rp + 1)
                        : tok.find_first_of(" \t\r\n");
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
                std::string_view u = trimSv(endp);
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

bool parseCssTransformScale(const std::string &val, float &outSx, float &outSy) {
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

bool isBenignIgnoredCssProp(std::string_view key, std::string_view val) {
    if (key == "boxSizing" && eqIgnoreCaseSv(val, "border-box")) return true;
    if (key == "borderStyle" && eqIgnoreCaseSv(val, "solid")) return true;
    switch (cssFnv1a(key)) {
        case cssFnv1a("fontFamily"): return key == "fontFamily";
        case cssFnv1a("alignContent"): return key == "alignContent";
        case cssFnv1a("transitionProperty"): return key == "transitionProperty";
        case cssFnv1a("transitionTimingFunction"): return key == "transitionTimingFunction";
        case cssFnv1a("transitionDelay"): return key == "transitionDelay";
        case cssFnv1a("transition"): return key == "transition";
        case cssFnv1a("animationName"): return key == "animationName";
        case cssFnv1a("animationDuration"): return key == "animationDuration";
        case cssFnv1a("animationTimingFunction"): return key == "animationTimingFunction";
        case cssFnv1a("animationDelay"): return key == "animationDelay";
        case cssFnv1a("animationIterationCount"): return key == "animationIterationCount";
        case cssFnv1a("animationDirection"): return key == "animationDirection";
        case cssFnv1a("animationFillMode"): return key == "animationFillMode";
        case cssFnv1a("animation"): return key == "animation";
        case cssFnv1a("backgroundRepeat"): return key == "backgroundRepeat";
        case cssFnv1a("backgroundPosition"): return key == "backgroundPosition";
        case cssFnv1a("backgroundSize"): return key == "backgroundSize";
        default: return false;
    }
}

void applyActiveStyleProp(ComputedStyle &st, std::string_view baseKey, const std::string &val) {
    switch (cssFnv1a(baseKey)) {
        case cssFnv1a("opacity"):
            if (baseKey == "opacity") {
                st.activeOpacity = std::clamp(std::strtof(val.c_str(), nullptr), 0.0f, 1.0f);
                st.hasActiveOpacity = true;
                st.hasActiveStyle = true;
            }
            return;
        case cssFnv1a("backgroundColor"):
        case cssFnv1a("background"):
        case cssFnv1a("backgroundImage"):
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
            }
            return;
        case cssFnv1a("borderColor"):
        case cssFnv1a("borderTopColor"):
        case cssFnv1a("borderBottomColor"):
        case cssFnv1a("borderLeftColor"):
        case cssFnv1a("borderRightColor"):
            if (baseKey == "borderColor" || baseKey == "borderTopColor" || baseKey == "borderBottomColor" ||
                baseKey == "borderLeftColor" || baseKey == "borderRightColor") {
                st.activeBorderColor = parseCssColor(val);
                st.hasActiveBorderColor = true;
                st.hasActiveStyle = true;
            }
            return;
        case cssFnv1a("color"):
            if (baseKey == "color") {
                ColorRGBA c = parseCssColor(val);
                if (c.isVisible()) {
                    st.activeColor = c;
                    st.hasActiveColor = true;
                    st.hasActiveStyle = true;
                }
            }
            return;
        case cssFnv1a("transform"):
            if (baseKey == "transform") {
                float sx = 1.0f, sy = 1.0f;
                if (parseCssTransformScale(val, sx, sy)) {
                    st.activeScaleX = sx;
                    st.activeScaleY = sy;
                    st.hasActiveScale = true;
                    st.hasActiveStyle = true;
                }
            }
            return;
        default:
            return;
    }
}

} // namespace

CssLength parseCssLength(const std::string &raw) {
    std::string s = trimStr(raw);
    if (s.empty() || eqIgnoreCaseSv(s, "auto") || eqIgnoreCaseSv(s, "none") || eqIgnoreCaseSv(s, "initial")) {
        return CssLength{UnitType::Auto, 0.0f};
    }
    char *endp = nullptr;
    float val = std::strtof(s.c_str(), &endp);
    if (endp == s.c_str()) {
        return CssLength{UnitType::Auto, 0.0f};
    }
    std::string_view unit = trimSv(endp);
    if (unit.empty() || eqIgnoreCaseSv(unit, "px") || eqIgnoreCaseSv(unit, "wx")) {
        return CssLength{UnitType::Px, val};
    }
    if (unit == "%") return CssLength{UnitType::Percent, val};
    if (eqIgnoreCaseSv(unit, "vw")) return CssLength{UnitType::Vw, val};
    if (eqIgnoreCaseSv(unit, "vh")) return CssLength{UnitType::Vh, val};
    if (eqIgnoreCaseSv(unit, "rpx") || eqIgnoreCaseSv(unit, "upx")) return CssLength{UnitType::Rpx, val};
    if (eqIgnoreCaseSv(unit, "spx")) return CssLength{UnitType::Spx, val};
    if (isCompatAuditEnabled()) {
        recordCompatIssue("unhandled_css_unit", std::string(unit), raw);
    }
    return CssLength{UnitType::Px, val};
}

ColorRGBA parseCssColor(const std::string &raw) {
    std::string s = toLowerCopy(trimSv(raw));
    if (s.empty() || s == "transparent" || s == "none") {
        return ColorRGBA{0, 0, 0, 0};
    }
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
            return ColorRGBA{(hexVal(s[1]) * 17) / 255.0f, (hexVal(s[2]) * 17) / 255.0f,
                             (hexVal(s[3]) * 17) / 255.0f, 1.0f};
        }
        if (s.size() == 5) {
            return ColorRGBA{(hexVal(s[1]) * 17) / 255.0f, (hexVal(s[2]) * 17) / 255.0f,
                             (hexVal(s[3]) * 17) / 255.0f, (hexVal(s[4]) * 17) / 255.0f};
        }
        if (s.size() == 7) {
            return ColorRGBA{(hexVal(s[1]) * 16 + hexVal(s[2])) / 255.0f,
                             (hexVal(s[3]) * 16 + hexVal(s[4])) / 255.0f,
                             (hexVal(s[5]) * 16 + hexVal(s[6])) / 255.0f, 1.0f};
        }
        if (s.size() == 9) {
            return ColorRGBA{(hexVal(s[1]) * 16 + hexVal(s[2])) / 255.0f,
                             (hexVal(s[3]) * 16 + hexVal(s[4])) / 255.0f,
                             (hexVal(s[5]) * 16 + hexVal(s[6])) / 255.0f,
                             (hexVal(s[7]) * 16 + hexVal(s[8])) / 255.0f};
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
    switch (cssFnv1a(s)) {
        case cssFnv1a("black"):  if (s == "black")  return ColorRGBA{0.0f, 0.0f, 0.0f, 1.0f}; break;
        case cssFnv1a("white"):  if (s == "white")  return ColorRGBA{1.0f, 1.0f, 1.0f, 1.0f}; break;
        case cssFnv1a("gray"):
        case cssFnv1a("grey"):   if (s == "gray" || s == "grey") return ColorRGBA{0.5f, 0.5f, 0.5f, 1.0f}; break;
        case cssFnv1a("red"):    if (s == "red")    return ColorRGBA{0.94f, 0.27f, 0.27f, 1.0f}; break;
        case cssFnv1a("green"):  if (s == "green")  return ColorRGBA{0.13f, 0.77f, 0.37f, 1.0f}; break;
        case cssFnv1a("blue"):   if (s == "blue")   return ColorRGBA{0.23f, 0.51f, 0.96f, 1.0f}; break;
        case cssFnv1a("yellow"): if (s == "yellow") return ColorRGBA{0.98f, 0.80f, 0.08f, 1.0f}; break;
        case cssFnv1a("orange"): if (s == "orange") return ColorRGBA{0.98f, 0.45f, 0.09f, 1.0f}; break;
        case cssFnv1a("cyan"):   if (s == "cyan")   return ColorRGBA{0.02f, 0.71f, 0.83f, 1.0f}; break;
        default: break;
    }
    if (isCompatAuditEnabled()) {
        recordCompatIssue("unhandled_css_color", s, raw);
    }
    return ColorRGBA{0, 0, 0, 0};
}

void applyStyleProp(ComputedStyle &st, const std::string &rawKey, const std::string &rawVal,
                    float vw, float vh, float pxScale, float designHeight) {
    char keyBuf[64];
    std::string keyHeap;
    bool isActive = false;
    const std::string_view key = normalizeCssPropKey(rawKey, keyBuf, isActive, keyHeap);
    if (key.empty()) return;

    const std::string_view valSv = trimSv(rawVal);
    std::string val(valSv.data(), valSv.size());
    if (pxScale <= 0.0f) pxScale = 1.0f;
    if (designHeight <= 1.0f) designHeight = 240.0f;
    auto parseLen = [&](const std::string &s) -> CssLength {
        return parseCssLengthScaled(s, pxScale, designHeight);
    };

    if (isActive) {
        applyActiveStyleProp(st, key, val);
        return;
    }

    switch (cssFnv1a(key)) {
        case cssFnv1a("display"):
            if (key != "display") break;
            st.displayNone = eqIgnoreCaseSv(valSv, "none");
            return;
        case cssFnv1a("position"):
            if (key != "position") break;
            if (eqIgnoreCaseSv(valSv, "absolute")) st.position = PositionType::Absolute;
            else if (eqIgnoreCaseSv(valSv, "fixed")) st.position = PositionType::Fixed;
            else st.position = PositionType::Relative;
            return;
        case cssFnv1a("flexDirection"):
            if (key != "flexDirection") break;
            st.flexDirection = (valSv.size() >= 3 && eqIgnoreCaseSv(valSv.substr(0, 3), "row"))
                                   ? FlexDir::Row : FlexDir::Column;
            return;
        case cssFnv1a("flexWrap"):
            if (key != "flexWrap") break;
            st.flexWrap = eqIgnoreCaseSv(valSv, "wrap") || eqIgnoreCaseSv(valSv, "wrap-reverse");
            return;
        case cssFnv1a("flex"): {
            if (key != "flex") break;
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
            return;
        }
        case cssFnv1a("flexGrow"):
            if (key != "flexGrow") break;
            st.flexGrow = std::max(0.0f, std::strtof(val.c_str(), nullptr));
            return;
        case cssFnv1a("flexShrink"):
            if (key != "flexShrink") break;
            st.flexShrink = std::max(0.0f, std::strtof(val.c_str(), nullptr));
            st.flexShrinkExplicit = true;
            return;
        case cssFnv1a("flexBasis"):
            if (key != "flexBasis") break;
            st.flexBasis = parseLen(val);
            st.flexBasisFromFlexShorthand = false;
            return;
        case cssFnv1a("justifyContent"):
            if (key != "justifyContent") break;
            if (eqIgnoreCaseSv(valSv, "center")) st.justifyContent = Justify::Center;
            else if (eqIgnoreCaseSv(valSv, "flex-end") || eqIgnoreCaseSv(valSv, "end")) st.justifyContent = Justify::FlexEnd;
            else if (eqIgnoreCaseSv(valSv, "space-between")) st.justifyContent = Justify::SpaceBetween;
            else if (eqIgnoreCaseSv(valSv, "space-around")) st.justifyContent = Justify::SpaceAround;
            else if (eqIgnoreCaseSv(valSv, "space-evenly")) st.justifyContent = Justify::SpaceEvenly;
            else st.justifyContent = Justify::FlexStart;
            return;
        case cssFnv1a("alignItems"): {
            if (key != "alignItems") break;
            Align a = parseAlign(valSv);
            st.alignItems = (a == Align::Auto) ? Align::Stretch : a;
            return;
        }
        case cssFnv1a("alignSelf"):
            if (key != "alignSelf") break;
            st.alignSelf = parseAlign(valSv);
            return;
        case cssFnv1a("width"):     if (key != "width") break;     st.width = parseLen(val); return;
        case cssFnv1a("height"):    if (key != "height") break;    st.height = parseLen(val); return;
        case cssFnv1a("minWidth"):  if (key != "minWidth") break;  st.minWidth = parseLen(val); return;
        case cssFnv1a("minHeight"): if (key != "minHeight") break; st.minHeight = parseLen(val); return;
        case cssFnv1a("maxWidth"):  if (key != "maxWidth") break;  st.maxWidth = parseLen(val); return;
        case cssFnv1a("maxHeight"): if (key != "maxHeight") break; st.maxHeight = parseLen(val); return;
        case cssFnv1a("left"):      if (key != "left") break;      st.left = parseLen(val); return;
        case cssFnv1a("top"):       if (key != "top") break;       st.top = parseLen(val); return;
        case cssFnv1a("right"):     if (key != "right") break;     st.right = parseLen(val); return;
        case cssFnv1a("bottom"):    if (key != "bottom") break;    st.bottom = parseLen(val); return;
        case cssFnv1a("padding"): {
            if (key != "padding") break;
            auto setPad = [&](const std::string &s, CssLength &dst) {
                CssLength l = parseLen(s);
                if (l.unit != UnitType::Auto && l.value < 0.0f) return;
                dst = l;
            };
            auto p = splitWs(val);
            if (p.size() == 1) {
                setPad(p[0], st.paddingTop); setPad(p[0], st.paddingRight);
                setPad(p[0], st.paddingBottom); setPad(p[0], st.paddingLeft);
            } else if (p.size() == 2) {
                setPad(p[0], st.paddingTop); setPad(p[0], st.paddingBottom);
                setPad(p[1], st.paddingRight); setPad(p[1], st.paddingLeft);
            } else if (p.size() == 3) {
                setPad(p[0], st.paddingTop); setPad(p[1], st.paddingRight);
                setPad(p[1], st.paddingLeft); setPad(p[2], st.paddingBottom);
            } else if (p.size() >= 4) {
                setPad(p[0], st.paddingTop); setPad(p[1], st.paddingRight);
                setPad(p[2], st.paddingBottom); setPad(p[3], st.paddingLeft);
            }
            return;
        }
        case cssFnv1a("paddingTop"): {
            if (key != "paddingTop") break;
            CssLength l = parseLen(val);
            if (l.unit == UnitType::Auto || l.value >= 0.0f) st.paddingTop = l;
            return;
        }
        case cssFnv1a("paddingRight"): {
            if (key != "paddingRight") break;
            CssLength l = parseLen(val);
            if (l.unit == UnitType::Auto || l.value >= 0.0f) st.paddingRight = l;
            return;
        }
        case cssFnv1a("paddingBottom"): {
            if (key != "paddingBottom") break;
            CssLength l = parseLen(val);
            if (l.unit == UnitType::Auto || l.value >= 0.0f) st.paddingBottom = l;
            return;
        }
        case cssFnv1a("paddingLeft"): {
            if (key != "paddingLeft") break;
            CssLength l = parseLen(val);
            if (l.unit == UnitType::Auto || l.value >= 0.0f) st.paddingLeft = l;
            return;
        }
        case cssFnv1a("paddingHorizontal"): {
            if (key != "paddingHorizontal") break;
            CssLength l = parseLen(val);
            if (l.unit == UnitType::Auto || l.value >= 0.0f) st.paddingLeft = st.paddingRight = l;
            return;
        }
        case cssFnv1a("paddingVertical"): {
            if (key != "paddingVertical") break;
            CssLength l = parseLen(val);
            if (l.unit == UnitType::Auto || l.value >= 0.0f) st.paddingTop = st.paddingBottom = l;
            return;
        }
        case cssFnv1a("margin"): {
            if (key != "margin") break;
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
            return;
        }
        case cssFnv1a("marginTop"):        if (key != "marginTop") break;        st.marginTop = parseLen(val); return;
        case cssFnv1a("marginRight"):      if (key != "marginRight") break;      st.marginRight = parseLen(val); return;
        case cssFnv1a("marginBottom"):     if (key != "marginBottom") break;     st.marginBottom = parseLen(val); return;
        case cssFnv1a("marginLeft"):       if (key != "marginLeft") break;       st.marginLeft = parseLen(val); return;
        case cssFnv1a("marginHorizontal"): if (key != "marginHorizontal") break; st.marginLeft = st.marginRight = parseLen(val); return;
        case cssFnv1a("marginVertical"):   if (key != "marginVertical") break;   st.marginTop = st.marginBottom = parseLen(val); return;
        case cssFnv1a("rowGap"):           if (key != "rowGap") break;           st.rowGap = parseLen(val); return;
        case cssFnv1a("columnGap"):        if (key != "columnGap") break;        st.columnGap = parseLen(val); return;
        case cssFnv1a("gap"): {
            if (key != "gap") break;
            auto parts = splitWs(val);
            if (!parts.empty()) {
                st.rowGap = parseLen(parts[0]);
                st.columnGap = (parts.size() >= 2) ? parseLen(parts[1]) : st.rowGap;
            }
            return;
        }
        case cssFnv1a("borderWidth"): {
            if (key != "borderWidth") break;
            float bw = parseLen(val).resolve(0, vw, vh);
            bw = std::isnan(bw) ? 0.0f : std::max(0.0f, bw);
            st.borderTopWidth = st.borderRightWidth = st.borderBottomWidth = st.borderLeftWidth = bw;
            return;
        }
        case cssFnv1a("borderTopWidth"): {
            if (key != "borderTopWidth") break;
            float bw = parseLen(val).resolve(0, vw, vh);
            st.borderTopWidth = std::isnan(bw) ? 0.0f : std::max(0.0f, bw);
            return;
        }
        case cssFnv1a("borderRightWidth"): {
            if (key != "borderRightWidth") break;
            float bw = parseLen(val).resolve(0, vw, vh);
            st.borderRightWidth = std::isnan(bw) ? 0.0f : std::max(0.0f, bw);
            return;
        }
        case cssFnv1a("borderBottomWidth"): {
            if (key != "borderBottomWidth") break;
            float bw = parseLen(val).resolve(0, vw, vh);
            st.borderBottomWidth = std::isnan(bw) ? 0.0f : std::max(0.0f, bw);
            return;
        }
        case cssFnv1a("borderLeftWidth"): {
            if (key != "borderLeftWidth") break;
            float bw = parseLen(val).resolve(0, vw, vh);
            st.borderLeftWidth = std::isnan(bw) ? 0.0f : std::max(0.0f, bw);
            return;
        }
        case cssFnv1a("borderColor"):
        case cssFnv1a("borderTopColor"):
        case cssFnv1a("borderBottomColor"):
        case cssFnv1a("borderLeftColor"):
        case cssFnv1a("borderRightColor"):
            if (key != "borderColor" && key != "borderTopColor" && key != "borderBottomColor" &&
                key != "borderLeftColor" && key != "borderRightColor") break;
            st.borderColor = parseCssColor(val);
            return;
        case cssFnv1a("border"): {
            if (key != "border") break;
            auto parts = splitWs(val);
            for (const auto &tok : parts) {
                if (eqIgnoreCaseSv(tok, "solid") || eqIgnoreCaseSv(tok, "dashed") || eqIgnoreCaseSv(tok, "dotted")) {
                    continue;
                }
                if (eqIgnoreCaseSv(tok, "none")) {
                    st.borderTopWidth = st.borderRightWidth = st.borderBottomWidth = st.borderLeftWidth = 0.0f;
                } else if (!tok.empty() && (std::isdigit(static_cast<unsigned char>(tok[0])) || tok[0] == '.')) {
                    float bw = parseLen(tok).resolve(0, vw, vh);
                    if (!std::isnan(bw)) {
                        st.borderTopWidth = st.borderRightWidth = st.borderBottomWidth = st.borderLeftWidth = bw;
                    }
                } else {
                    ColorRGBA c = parseCssColor(tok);
                    if (c.isVisible()) st.borderColor = c;
                }
            }
            return;
        }
        case cssFnv1a("borderRadius"): {
            if (key != "borderRadius") break;
            auto parts = splitWs(val);
            float vals[4] = {0.0f, 0.0f, 0.0f, 0.0f};
            int cnt = 0;
            for (const auto &tok : parts) {
                if (cnt >= 4) break;
                float br = parseLen(tok).resolve(0, vw, vh);
                if (!std::isnan(br)) vals[cnt++] = std::max(0.0f, br);
            }
            if (cnt > 0) {
                if (cnt == 1) vals[1] = vals[2] = vals[3] = vals[0];
                else if (cnt == 2) { vals[2] = vals[0]; vals[3] = vals[1]; }
                else if (cnt == 3) { vals[3] = vals[1]; }
                st.borderRadiusTL = vals[0];
                st.borderRadiusTR = vals[1];
                st.borderRadiusBR = vals[2];
                st.borderRadiusBL = vals[3];
                st.hasPerCornerRadius = (std::fabs(vals[0] - vals[1]) > 0.1f ||
                                         std::fabs(vals[0] - vals[2]) > 0.1f ||
                                         std::fabs(vals[0] - vals[3]) > 0.1f);
                st.borderRadius = std::max({vals[0], vals[1], vals[2], vals[3]});
            }
            return;
        }
        case cssFnv1a("borderTopLeftRadius"): {
            if (key != "borderTopLeftRadius") break;
            float br = parseLen(val).resolve(0, vw, vh);
            if (!std::isnan(br)) {
                st.borderRadiusTL = std::max(0.0f, br);
                st.hasPerCornerRadius = true;
                st.borderRadius = std::max({st.borderRadiusTL, st.borderRadiusTR, st.borderRadiusBR, st.borderRadiusBL});
            }
            return;
        }
        case cssFnv1a("borderTopRightRadius"): {
            if (key != "borderTopRightRadius") break;
            float br = parseLen(val).resolve(0, vw, vh);
            if (!std::isnan(br)) {
                st.borderRadiusTR = std::max(0.0f, br);
                st.hasPerCornerRadius = true;
                st.borderRadius = std::max({st.borderRadiusTL, st.borderRadiusTR, st.borderRadiusBR, st.borderRadiusBL});
            }
            return;
        }
        case cssFnv1a("borderBottomRightRadius"): {
            if (key != "borderBottomRightRadius") break;
            float br = parseLen(val).resolve(0, vw, vh);
            if (!std::isnan(br)) {
                st.borderRadiusBR = std::max(0.0f, br);
                st.hasPerCornerRadius = true;
                st.borderRadius = std::max({st.borderRadiusTL, st.borderRadiusTR, st.borderRadiusBR, st.borderRadiusBL});
            }
            return;
        }
        case cssFnv1a("borderBottomLeftRadius"): {
            if (key != "borderBottomLeftRadius") break;
            float br = parseLen(val).resolve(0, vw, vh);
            if (!std::isnan(br)) {
                st.borderRadiusBL = std::max(0.0f, br);
                st.hasPerCornerRadius = true;
                st.borderRadius = std::max({st.borderRadiusTL, st.borderRadiusTR, st.borderRadiusBR, st.borderRadiusBL});
            }
            return;
        }
        case cssFnv1a("backgroundColor"):
        case cssFnv1a("background"):
        case cssFnv1a("backgroundImage"): {
            if (key != "backgroundColor" && key != "background" && key != "backgroundImage") break;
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
            return;
        }
        case cssFnv1a("color"): {
            if (key != "color") break;
            ColorRGBA c = parseCssColor(val);
            if (c.isVisible()) {
                st.color = c;
                st.hasExplicitColor = true;
            }
            return;
        }
        case cssFnv1a("opacity"):
            if (key != "opacity") break;
            st.opacity = std::clamp(std::strtof(val.c_str(), nullptr), 0.0f, 1.0f);
            return;
        case cssFnv1a("zIndex"):
            if (key != "zIndex") break;
            st.zIndex = std::atoi(val.c_str());
            return;
        case cssFnv1a("pointerEvents"):
            if (key != "pointerEvents") break;
            st.pointerEventsNone = eqIgnoreCaseSv(valSv, "none");
            return;
        case cssFnv1a("visibility"):
            if (key != "visibility") break;
            st.visibilityHidden = eqIgnoreCaseSv(valSv, "hidden");
            return;
        case cssFnv1a("overflow"):
        case cssFnv1a("overflowY"):
        case cssFnv1a("overflowX"):
            if (key != "overflow" && key != "overflowY" && key != "overflowX") break;
            st.overflowHidden = !eqIgnoreCaseSv(valSv, "visible");
            st.overflowExplicit = true;
            return;
        case cssFnv1a("objectFit"):
            if (key != "objectFit") break;
            if (eqIgnoreCaseSv(valSv, "cover") || eqIgnoreCaseSv(valSv, "aspectfill")) {
                st.objectFit = ObjectFit::Cover;
            } else if (eqIgnoreCaseSv(valSv, "fill")) {
                st.objectFit = ObjectFit::Fill;
            } else if (eqIgnoreCaseSv(valSv, "contain") || eqIgnoreCaseSv(valSv, "aspectfit") ||
                       eqIgnoreCaseSv(valSv, "scale-down")) {
                st.objectFit = ObjectFit::Contain;
            }
            return;
        case cssFnv1a("fontSize"): {
            if (key != "fontSize") break;
            float fs = parseLen(val).resolve(0, vw, vh);
            if (!std::isnan(fs) && fs > 1.0f) {
                st.fontSize = fs;
                st.hasExplicitFontSize = true;
            }
            return;
        }
        case cssFnv1a("fontWeight"):
            if (key != "fontWeight") break;
            if (eqIgnoreCaseSv(valSv, "bold") || eqIgnoreCaseSv(valSv, "semibold")) {
                st.fontWeight = 700;
                st.hasExplicitFontWeight = true;
            } else if (eqIgnoreCaseSv(valSv, "normal") || eqIgnoreCaseSv(valSv, "regular")) {
                st.fontWeight = 400;
                st.hasExplicitFontWeight = true;
            } else {
                int w = std::atoi(val.c_str());
                if (w >= 100) {
                    st.fontWeight = w;
                    st.hasExplicitFontWeight = true;
                }
            }
            return;
        case cssFnv1a("fontStyle"):
            if (key != "fontStyle") break;
            if (eqIgnoreCaseSv(valSv, "italic") || eqIgnoreCaseSv(valSv, "oblique")) {
                st.fontItalic = true;
                st.hasExplicitFontItalic = true;
            } else if (eqIgnoreCaseSv(valSv, "normal")) {
                st.fontItalic = false;
                st.hasExplicitFontItalic = true;
            }
            return;
        case cssFnv1a("textDecoration"): {
            if (key != "textDecoration") break;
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
            return;
        }
        case cssFnv1a("textOverflow"):
            if (key != "textOverflow") break;
            st.textOverflowEllipsis = eqIgnoreCaseSv(valSv, "ellipsis");
            return;
        case cssFnv1a("textAlign"):
            if (key != "textAlign") break;
            if (eqIgnoreCaseSv(valSv, "center")) st.textAlign = TextAlign::Center;
            else if (eqIgnoreCaseSv(valSv, "right") || eqIgnoreCaseSv(valSv, "end")) st.textAlign = TextAlign::Right;
            else st.textAlign = TextAlign::Left;
            return;
        case cssFnv1a("lines"):
        case cssFnv1a("maxLines"):
        case cssFnv1a("webkitLineClamp"):
            if (key != "lines" && key != "maxLines" && key != "webkitLineClamp") break;
            st.maxLines = std::max(0, std::atoi(val.c_str()));
            return;
        case cssFnv1a("whiteSpace"):
            if (key != "whiteSpace") break;
            if (eqIgnoreCaseSv(valSv, "nowrap") && st.maxLines == 0) st.maxLines = 1;
            return;
        case cssFnv1a("transitionDuration"): {
            if (key != "transitionDuration") break;
            std::string lv = toLowerCopy(valSv);
            char *endp = nullptr;
            float dv = std::strtof(lv.c_str(), &endp);
            if (endp != lv.c_str() && dv >= 0.0f) {
                std::string_view u = trimSv(endp);
                int ms = (u == "s") ? static_cast<int>(std::lround(dv * 1000.0f))
                                    : static_cast<int>(std::lround(dv));
                st.transitionDurationMs = std::clamp(ms, 0, 2000);
            }
            return;
        }
        case cssFnv1a("lineHeight"): {
            if (key != "lineHeight") break;
            char *endp = nullptr;
            float num = std::strtof(val.c_str(), &endp);
            if (endp != val.c_str()) {
                std::string_view unit = trimSv(endp);
                if (unit.empty() && num > 0.0f && num <= 4.0f) {
                    st.lineHeight = num;
                } else {
                    float lhPx = parseLen(val).resolve(st.fontSize, vw, vh);
                    if (!std::isnan(lhPx) && lhPx > 0.0f) st.lineHeight = lhPx;
                }
            }
            return;
        }
        case cssFnv1a("letterSpacing"): {
            if (key != "letterSpacing") break;
            float ls = parseLen(val).resolve(0, vw, vh);
            if (!std::isnan(ls)) st.letterSpacing = ls;
            return;
        }
        case cssFnv1a("transform"): {
            if (key != "transform") break;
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
                std::string fnName = toLowerCopy(trimSv(std::string_view(val).substr(pos, lp - pos)));
                std::string argStr = val.substr(lp + 1, rp - lp - 1);
                pos = rp + 1;

                std::vector<std::string> fargs;
                size_t aStart = 0;
                while (aStart <= argStr.size()) {
                    size_t cm = argStr.find(',', aStart);
                    std::string tok = trimStr((cm == std::string::npos)
                                                  ? argStr.substr(aStart)
                                                  : argStr.substr(aStart, cm - aStart));
                    if (!tok.empty()) fargs.push_back(std::move(tok));
                    if (cm == std::string::npos) break;
                    aStart = cm + 1;
                }
                if (fargs.empty()) continue;

                if (fnName == "translatex") {
                    CssLength lx = parseLen(fargs[0]);
                    if (!lx.isAuto()) { st.translateX = lx; parsedAny = true; }
                } else if (fnName == "translatey") {
                    CssLength ly = parseLen(fargs[0]);
                    if (!ly.isAuto()) { st.translateY = ly; parsedAny = true; }
                } else if (fnName == "translate" || fnName == "translate3d") {
                    CssLength lx = parseLen(fargs[0]);
                    if (!lx.isAuto()) { st.translateX = lx; parsedAny = true; }
                    if (fargs.size() >= 2) {
                        CssLength ly = parseLen(fargs[1]);
                        if (!ly.isAuto()) { st.translateY = ly; parsedAny = true; }
                    }
                } else if (fnName == "rotate" || fnName == "rotatez") {
                    float deg = 0.0f;
                    if (parseAngleDeg(fargs[0], deg)) { st.rotateDeg = deg; parsedAny = true; }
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
                            if (e2 != fargs[1].c_str()) st.scaleY = std::clamp(sy, 0.05f, 4.0f);
                        }
                    }
                } else if (fnName == "scalex") {
                    char *e1 = nullptr;
                    float sx = std::strtof(fargs[0].c_str(), &e1);
                    if (e1 != fargs[0].c_str()) { st.scaleX = std::clamp(sx, 0.05f, 4.0f); parsedAny = true; }
                } else if (fnName == "scaley") {
                    char *e1 = nullptr;
                    float sy = std::strtof(fargs[0].c_str(), &e1);
                    if (e1 != fargs[0].c_str()) { st.scaleY = std::clamp(sy, 0.05f, 4.0f); parsedAny = true; }
                }
            }
            if (isCompatAuditEnabled() && !parsedAny && !val.empty() && !eqIgnoreCaseSv(valSv, "none")) {
                recordCompatIssue("unhandled_css_transform", val, rawKey);
            }
            return;
        }
        case cssFnv1a("transformOrigin"): {
            if (key != "transformOrigin") break;
            st.transformOriginX = CssLength{UnitType::Percent, 50.0f};
            st.transformOriginY = CssLength{UnitType::Percent, 50.0f};
            std::string spaced = val;
            for (char &c : spaced) {
                if (c == ',') c = ' ';
            }
            auto toks = splitWs(spaced);
            auto isXKw = [](std::string_view k) { return eqIgnoreCaseSv(k, "left") || eqIgnoreCaseSv(k, "right"); };
            auto isYKw = [](std::string_view k) { return eqIgnoreCaseSv(k, "top") || eqIgnoreCaseSv(k, "bottom"); };
            auto parseOriginX = [&](const std::string &tok) -> CssLength {
                if (eqIgnoreCaseSv(tok, "left")) return CssLength{UnitType::Percent, 0.0f};
                if (eqIgnoreCaseSv(tok, "center")) return CssLength{UnitType::Percent, 50.0f};
                if (eqIgnoreCaseSv(tok, "right")) return CssLength{UnitType::Percent, 100.0f};
                return parseLen(tok);
            };
            auto parseOriginY = [&](const std::string &tok) -> CssLength {
                if (eqIgnoreCaseSv(tok, "top")) return CssLength{UnitType::Percent, 0.0f};
                if (eqIgnoreCaseSv(tok, "center")) return CssLength{UnitType::Percent, 50.0f};
                if (eqIgnoreCaseSv(tok, "bottom")) return CssLength{UnitType::Percent, 100.0f};
                return parseLen(tok);
            };
            if (toks.size() == 1) {
                if (isYKw(toks[0])) {
                    st.transformOriginY = parseOriginY(toks[0]);
                } else {
                    CssLength lx = parseOriginX(toks[0]);
                    if (!lx.isAuto()) st.transformOriginX = lx;
                }
            } else if (toks.size() >= 2) {
                std::string t0 = toks[0];
                std::string t1 = toks[1];
                if (isYKw(t0) || isXKw(t1)) std::swap(t0, t1);
                CssLength lx = parseOriginX(t0);
                CssLength ly = parseOriginY(t1);
                if (!lx.isAuto()) st.transformOriginX = lx;
                if (!ly.isAuto()) st.transformOriginY = ly;
            }
            return;
        }
        default:
            break;
    }

    if (isCompatAuditEnabled() && !isBenignIgnoredCssProp(key, valSv)) {
        recordCompatIssue("unhandled_css_prop", std::string(key), val);
    }
}

} // namespace openfalcon
