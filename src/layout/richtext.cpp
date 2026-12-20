// SPDX-License-Identifier: MIT
#include "openfalcon/richtext.h"
#include "openfalcon/font_manager.h"
#include "openfalcon/text_breaker.h"
#include "jquick/jquick_json.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <vector>

namespace openfalcon {

namespace {

bool hasNonAsciiByte(const char *s, size_t len) {
    for (size_t i = 0; i < len; ++i) {
        if (static_cast<unsigned char>(s[i]) >= 0x80) return true;
    }
    return false;
}

bool scaledFontHasAllGlyphs(cairo_t *cr, const char *s, size_t len) {
    if (!cr || !s || len == 0) return true;
    cairo_scaled_font_t *sf = cairo_get_scaled_font(cr);
    if (!sf) return true;
    cairo_glyph_t *glyphs = nullptr;
    int numGlyphs = 0;
    cairo_status_t st = cairo_scaled_font_text_to_glyphs(
        sf, 0.0, 0.0, s, static_cast<int>(len), &glyphs, &numGlyphs, nullptr, nullptr, nullptr);
    bool ok = true;
    if (st == CAIRO_STATUS_SUCCESS && glyphs && numGlyphs > 0) {
        for (int i = 0; i < numGlyphs; ++i) {
            if (glyphs[i].index == 0) {
                ok = false;
                break;
            }
        }
    }
    if (glyphs) cairo_glyph_free(glyphs);
    return ok;
}

std::vector<const char *> registeredFallbackFamilies(cairo_font_slant_t slant,
                                                   cairo_font_weight_t weight) {
    const int idx = ((slant != CAIRO_FONT_SLANT_NORMAL) ? 2 : 0) +
                    ((weight == CAIRO_FONT_WEIGHT_BOLD) ? 1 : 0);
    static std::mutex sRegFamMtx;
    static std::vector<std::unique_ptr<std::string>> sPool;
    static std::vector<const char *> sLists[4];
    static uint64_t sEpochs[4] = {0, 0, 0, 0};

    std::lock_guard<std::mutex> lk(sRegFamMtx);
    const uint64_t ep = fontManagerEpoch();
    if (sEpochs[idx] != ep) {
        sLists[idx].clear();
        for (const std::string &fam : listRegisteredFontFamilies(slant, weight)) {
            const char *interned = nullptr;
            for (const auto &p : sPool) {
                if (*p == fam) {
                    interned = p->c_str();
                    break;
                }
            }
            if (!interned) {
                sPool.push_back(std::make_unique<std::string>(fam));
                interned = sPool.back()->c_str();
            }
            sLists[idx].push_back(interned);
        }
        sEpochs[idx] = ep;
    }
    return sLists[idx];
}

inline uint32_t decodeUtf8Codepoint(const char *s, size_t len) {
    if (!s || len == 0) return 0;
    const unsigned char b0 = static_cast<unsigned char>(s[0]);
    if (b0 < 0x80 || len == 1) return b0;
    if ((b0 & 0xE0) == 0xC0 && len >= 2) {
        return ((static_cast<uint32_t>(b0 & 0x1F) << 6) |
                static_cast<uint32_t>(static_cast<unsigned char>(s[1]) & 0x3F));
    }
    if ((b0 & 0xF0) == 0xE0 && len >= 3) {
        return ((static_cast<uint32_t>(b0 & 0x0F) << 12) |
                (static_cast<uint32_t>(static_cast<unsigned char>(s[1]) & 0x3F) << 6) |
                static_cast<uint32_t>(static_cast<unsigned char>(s[2]) & 0x3F));
    }
    if ((b0 & 0xF8) == 0xF0 && len >= 4) {
        return ((static_cast<uint32_t>(b0 & 0x07) << 18) |
                (static_cast<uint32_t>(static_cast<unsigned char>(s[1]) & 0x3F) << 12) |
                (static_cast<uint32_t>(static_cast<unsigned char>(s[2]) & 0x3F) << 6) |
                static_cast<uint32_t>(static_cast<unsigned char>(s[3]) & 0x3F));
    }
    return b0;
}

inline bool isIgnorableOrZeroWidthCodepoint(uint32_t cp) {
    return cp < 0x20 ||
           (cp >= 0x7F && cp <= 0x9F) ||
           cp == 0x00AD ||
           (cp >= 0x200B && cp <= 0x200F) ||
           (cp >= 0x2028 && cp <= 0x202F) ||
           (cp >= 0x2060 && cp <= 0x206F) ||
           (cp >= 0xFE00 && cp <= 0xFE0F) ||
           cp == 0xFEFF ||
           (cp >= 0xFFF9 && cp <= 0xFFFB);
}

inline bool isCjkIdeographCodepoint(uint32_t cp) {
    return (cp >= 0x3400 && cp <= 0x9FFF) ||
           (cp >= 0xF900 && cp <= 0xFAFF) ||
           (cp >= 0x20000 && cp <= 0x2FA1F);
}

const char *scriptSubstrForCodepoint(uint32_t cp) {
    if (cp >= 0x0530 && cp <= 0x058F) return "armenian";
    if (cp >= 0x0590 && cp <= 0x05FF) return "hebrew";
    if ((cp >= 0x0600 && cp <= 0x06FF) || (cp >= 0x0750 && cp <= 0x077F) ||
        (cp >= 0xFB50 && cp <= 0xFDFF) || (cp >= 0xFE70 && cp <= 0xFEFF)) return "arabic";
    if (cp >= 0x0900 && cp <= 0x097F) return "devanagari";
    if (cp >= 0x0980 && cp <= 0x09FF) return "bengali";
    if (cp >= 0x0A00 && cp <= 0x0A7F) return "gurmukhi";
    if (cp >= 0x0A80 && cp <= 0x0AFF) return "gujarati";
    if (cp >= 0x0B80 && cp <= 0x0BFF) return "tamil";
    if (cp >= 0x0C00 && cp <= 0x0C7F) return "telugu";
    if (cp >= 0x0C80 && cp <= 0x0CFF) return "kannada";
    if (cp >= 0x0D00 && cp <= 0x0D7F) return "malayalam";
    if (cp >= 0x0D80 && cp <= 0x0DFF) return "sinhala";
    if (cp >= 0x0E00 && cp <= 0x0E7F) return "thai";
    if (cp >= 0x0E80 && cp <= 0x0EFF) return "lao";
    if (cp >= 0x1000 && cp <= 0x109F) return "myanmar";
    if (cp >= 0x10A0 && cp <= 0x10FF) return "georgian";
    if (cp >= 0x1200 && cp <= 0x137F) return "ethiopic";
    if (cp >= 0x1780 && cp <= 0x17FF) return "khmer";
    if ((cp >= 0x3040 && cp <= 0x30FF) || (cp >= 0x31F0 && cp <= 0x31FF)) return "jp";
    if ((cp >= 0xAC00 && cp <= 0xD7AF) || (cp >= 0x1100 && cp <= 0x11FF) ||
        (cp >= 0x3130 && cp <= 0x318F)) return "kr";
    return nullptr;
}

inline uint32_t hashFamilyPtr(const char *s) {
    uint32_t h = 2166136261u;
    if (!s) return h;
    for (const unsigned char *p = reinterpret_cast<const unsigned char *>(s); *p; ++p) {
        h ^= *p;
        h *= 16777619u;
    }
    return h;
}

bool isRegionalScriptFontName(const char *fam) {
    if (!fam || !*fam) return false;
    for (const char *sub : {
             "arabic", "hebrew", "thai", "lao", "devanagari", "bengali",
             "gurmukhi", "gujarati", "tamil", "telugu", "kannada",
             "malayalam", "sinhala", "myanmar", "georgian", "armenian",
             "ethiopic", "khmer"}) {
        if (std::strstr(fam, sub) != nullptr) return true;
    }
    return false;
}

struct MissingGlyphEntry {
    uint32_t hits = 0;
    std::string primaryFamily;
};

struct FontFallbackDiagState {
    std::mutex mtx;
    std::vector<std::unique_ptr<std::string>> internPool;
    uint64_t cacheHits = 0;
    uint64_t cacheMisses = 0;
    uint64_t missingTotal = 0;
    std::unordered_map<uint32_t, MissingGlyphEntry> missingCodepoints;
};

FontFallbackDiagState &fallbackDiagState() {
    static FontFallbackDiagState st;
    return st;
}

const char *internFallbackFamilyLocked(const char *fam) {
    if (!fam || !*fam) return "";
    auto &pool = fallbackDiagState().internPool;
    for (const auto &p : pool) {
        if (*p == fam) return p->c_str();
    }
    pool.push_back(std::make_unique<std::string>(fam));
    return pool.back()->c_str();
}

const char *pickFallbackFamilyForCodepoint(cairo_t *cr,
                                           const char *cpStart,
                                           size_t cpLen,
                                           cairo_font_slant_t slant,
                                           cairo_font_weight_t weight,
                                           float fontSize,
                                           const char *primaryFamily,
                                           const std::vector<const char *> &regFams) {
    const uint32_t cp = decodeUtf8Codepoint(cpStart, cpLen);
    if (cp < 0x80 || isIgnorableOrZeroWidthCodepoint(cp)) {
        return primaryFamily;
    }

    struct CpFallbackCacheEntry {
        uint64_t epoch = 0;
        uint32_t cp = 0;
        uint32_t primHash = 0;
        uint8_t styleIdx = 0;
        const char *resolved = nullptr;
    };
    constexpr size_t kCacheSize = 512;
    static CpFallbackCacheEntry sCpCache[kCacheSize];

    const uint64_t ep = (fontManagerEpoch() << 32) ^ (layoutFontEpoch() & 0xFFFFFFFFULL);
    const uint8_t styleIdx = static_cast<uint8_t>(
        ((slant != CAIRO_FONT_SLANT_NORMAL) ? 2 : 0) +
        ((weight == CAIRO_FONT_WEIGHT_BOLD) ? 1 : 0));
    const uint32_t primHash = hashFamilyPtr(primaryFamily);
    const size_t slotIdx = (cp ^ (cp >> 9) ^ (primHash * 31u) ^ styleIdx) & (kCacheSize - 1);
    {
        std::lock_guard<std::mutex> lk(fallbackDiagState().mtx);
        CpFallbackCacheEntry &slot = sCpCache[slotIdx];
        if (slot.resolved && slot.epoch == ep && slot.cp == cp &&
            slot.primHash == primHash && slot.styleIdx == styleIdx) {
            ++fallbackDiagState().cacheHits;
            return slot.resolved;
        }
        ++fallbackDiagState().cacheMisses;
    }

    auto storeCache = [&](const char *res, bool foundGlyph) -> const char * {
        std::lock_guard<std::mutex> lk(fallbackDiagState().mtx);
        const char *interned = internFallbackFamilyLocked(res);
        CpFallbackCacheEntry &slot = sCpCache[slotIdx];
        slot.epoch = ep;
        slot.cp = cp;
        slot.primHash = primHash;
        slot.styleIdx = styleIdx;
        slot.resolved = interned;
        if (!foundGlyph) {
            ++fallbackDiagState().missingTotal;
            auto &mm = fallbackDiagState().missingCodepoints;
            if (mm.size() < 64 || mm.count(cp) > 0) {
                auto &ent = mm[cp];
                ++ent.hits;
                ent.primaryFamily = primaryFamily ? primaryFamily : "";
            }
        }
        return interned;
    };

    auto probeFamily = [&](const char *fb) -> bool {
        if (!fb || !*fb) return false;
        selectUiFontFace(cr, fb, slant, weight);
        cairo_set_font_size(cr, fontSize);
        return scaledFontHasAllGlyphs(cr, cpStart, cpLen);
    };

    if (probeFamily(primaryFamily)) {
        return storeCache(primaryFamily, true);
    }

    if (!regFams.empty()) {
        auto probeRegisteredExact = [&](const char *exactKey) -> const char * {
            for (const char *fb : regFams) {
                if (std::strcmp(fb, exactKey) == 0 && probeFamily(fb)) return fb;
            }
            return nullptr;
        };
        auto probeRegisteredMatch = [&](const char *sub) -> const char * {
            for (const char *fb : regFams) {
                if (std::strstr(fb, sub) != nullptr && probeFamily(fb)) return fb;
            }
            return nullptr;
        };

        if (cp >= 0xE000 && cp <= 0xF8FF) {
            if (const char *hit = probeRegisteredExact("falcon-icons")) return storeCache(hit, true);
        }
        if (const char *scriptSub = scriptSubstrForCodepoint(cp)) {
            if (const char *hit = probeRegisteredMatch(scriptSub)) return storeCache(hit, true);
        }
        static const char *const kCoreRegFams[] = {
            "harmonyos sans sc",
            "noto sans",
            "puhuiti",
            "noto sans sc",
            "falcon-icons",
        };
        for (const char *cf : kCoreRegFams) {
            if (const char *hit = probeRegisteredExact(cf)) return storeCache(hit, true);
        }
        if (isCjkIdeographCodepoint(cp)) {
            for (const char *cjkSub : {"stxihei", "gkai00m", "adobe", "jp", "kr"}) {
                if (const char *hit = probeRegisteredMatch(cjkSub)) return storeCache(hit, true);
            }
        }
        // Final fallback pass for IPA phonetics, math/symbols, and app-bundled icon fonts:
        // scan remaining non-regional fonts so glyphs never silently turn into tofu boxes.
        for (const char *fb : regFams) {
            if (isRegionalScriptFontName(fb)) continue;
            if (probeFamily(fb)) return storeCache(fb, true);
        }
        return storeCache(primaryFamily, false);
    }

    static const char *const kFallbackFamilies[] = {
        "Noto Sans",
        "HarmonyOS Sans SC",
        "PuHuiTi",
        "Noto Sans SC",
        "falcon-icons",
        "DejaVu Sans",
        "Noto Sans Math",
        "Noto Sans Symbols",
        "Noto Sans Symbols 2",
        "WenQuanYi Micro Hei",
    };
    for (const char *fb : kFallbackFamilies) {
        if (std::strcmp(fb, primaryFamily) == 0) continue;
        if (probeFamily(fb)) {
            return storeCache(fb, true);
        }
    }
    return storeCache(primaryFamily, false);
}

template <typename Callback>
void runWithCairoFontFallback(cairo_t *cr,
                              const char *utf8,
                              float fontSize,
                              int fontWeight,
                              bool fontItalic,
                              Callback &&cb) {
    if (!cr || !utf8 || !*utf8) return;
    const size_t totalLen = std::strlen(utf8);
    const char *primary = defaultUiFontFamily();
    const cairo_font_slant_t slant = fontItalic ? CAIRO_FONT_SLANT_ITALIC : CAIRO_FONT_SLANT_NORMAL;
    const cairo_font_weight_t weight = fontWeight >= 600 ? CAIRO_FONT_WEIGHT_BOLD : CAIRO_FONT_WEIGHT_NORMAL;

    selectUiFontFace(cr, primary, slant, weight);
    cairo_set_font_size(cr, fontSize);

    if (!hasNonAsciiByte(utf8, totalLen) || scaledFontHasAllGlyphs(cr, utf8, totalLen)) {
        cb(utf8, totalLen);
        return;
    }

    // Fallback path: split into runs by glyph coverage (e.g. IPA in Noto Sans vs CJK in Noto Sans SC)
    const std::vector<const char *> regFams = registeredFallbackFamilies(slant, weight);
    const char *runFam = nullptr;
    size_t runStart = 0;
    std::string runBuf;

    auto flushRun = [&](size_t runEnd) {
        if (runEnd <= runStart || !runFam) return;
        selectUiFontFace(cr, runFam, slant, weight);
        cairo_set_font_size(cr, fontSize);
        runBuf.assign(utf8 + runStart, runEnd - runStart);
        cb(runBuf.c_str(), runBuf.size());
    };

    for (size_t pos = 0; pos < totalLen;) {
        unsigned char uc = static_cast<unsigned char>(utf8[pos]);
        size_t nxt = pos + 1;
        if (uc >= 0x80) {
            if ((uc & 0xE0) == 0xC0) nxt = std::min(totalLen, pos + 2);
            else if ((uc & 0xF0) == 0xE0) nxt = std::min(totalLen, pos + 3);
            else if ((uc & 0xF8) == 0xF0) nxt = std::min(totalLen, pos + 4);
        }
        const char *fam = pickFallbackFamilyForCodepoint(
            cr, utf8 + pos, nxt - pos, slant, weight, fontSize, primary, regFams);
        if (!runFam) {
            runFam = fam;
            runStart = pos;
        } else if (fam != runFam && std::strcmp(fam, runFam) != 0) {
            flushRun(pos);
            runFam = fam;
            runStart = pos;
        }
        pos = nxt;
    }
    flushRun(totalLen);

    selectUiFontFace(cr, primary, slant, weight);
    cairo_set_font_size(cr, fontSize);
}

enum class RunKind : uint8_t {
    Text = 0,
    Image = 1,
    LineBreak = 2,
};

struct RichRun {
    RunKind kind = RunKind::Text;
    std::string text;
    std::string imgSrc;
    float imgW = 0.0f;
    float imgH = 0.0f;
    RichTextStyle style;
    std::string pseudoRef;
    int sourceNodeId = 0;
};

struct Hash64 {
    uint64_t h = 14695981039346656037ULL;
    void addBytes(const void *p, size_t n) {
        const auto *b = static_cast<const uint8_t *>(p);
        for (size_t i = 0; i < n; ++i) {
            h ^= b[i];
            h *= 1099511628211ULL;
        }
    }
    void addInt(int32_t v) { addBytes(&v, sizeof(v)); }
    void addFloat(float v) { addInt(static_cast<int32_t>(std::round(v * 16.0f))); }
    void addStr(const std::string &s) {
        addInt(static_cast<int32_t>(s.size()));
        if (!s.empty()) addBytes(s.data(), s.size());
    }
    void addColor(const ColorRGBA &c) {
        addInt(static_cast<int32_t>(std::round(c.r * 255.0f)));
        addInt(static_cast<int32_t>(std::round(c.g * 255.0f)));
        addInt(static_cast<int32_t>(std::round(c.b * 255.0f)));
        addInt(static_cast<int32_t>(std::round(c.a * 255.0f)));
    }
};

std::string toLowerCopy(const std::string &s) {
    std::string out = s;
    for (char &c : out) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return out;
}

size_t nextUtf8(const std::string &s, size_t pos) {
    if (pos >= s.size()) return s.size();
    unsigned char c = static_cast<unsigned char>(s[pos]);
    if (c < 0x80) return pos + 1;
    if ((c & 0xE0) == 0xC0) return std::min(s.size(), pos + 2);
    if ((c & 0xF0) == 0xE0) return std::min(s.size(), pos + 3);
    if ((c & 0xF8) == 0xF0) return std::min(s.size(), pos + 4);
    return pos + 1;
}

void popLastUtf8(std::string &s) {
    if (s.empty()) return;
    size_t pos = s.size() - 1;
    while (pos > 0 && (static_cast<unsigned char>(s[pos]) & 0xC0) == 0x80) {
        --pos;
    }
    s.resize(pos);
}

std::string normalizeDomRichText(const std::string &raw) {
    if (raw.find('\n') == std::string::npos && raw.find('\r') == std::string::npos) {
        return raw;
    }
    auto isHws = [](char c) { return c == ' ' || c == '\t'; };
    auto isAnyWs = [](char c) { return c == ' ' || c == '\t' || c == '\n' || c == '\r'; };

    // Strip leading [ \t]*[\r\n][ \t\r\n]*
    size_t start = 0;
    {
        size_t p = 0;
        while (p < raw.size() && isHws(raw[p])) ++p;
        if (p < raw.size() && (raw[p] == '\n' || raw[p] == '\r')) {
            while (p < raw.size() && isAnyWs(raw[p])) ++p;
            start = p;
        }
    }

    // Strip trailing [\r\n][ \t\r\n]* while preserving any intentional spaces immediately before the first trailing newline
    size_t end = raw.size();
    while (end > start) {
        size_t p = end;
        while (p > start && isHws(raw[p - 1])) --p;
        if (p > start && (raw[p - 1] == '\n' || raw[p - 1] == '\r')) {
            while (p > start && (raw[p - 1] == '\n' || raw[p - 1] == '\r')) --p;
            end = p;
        } else {
            break;
        }
    }
    if (start >= end) return {};

    // Collapse internal [ \t]*[\r\n][ \t\r\n]* runs into a single ASCII space ' '
    std::string out;
    out.reserve(end - start);
    for (size_t i = start; i < end;) {
        size_t j = i;
        while (j < end && isHws(raw[j])) ++j;
        if (j < end && (raw[j] == '\n' || raw[j] == '\r')) {
            while (j < end && isAnyWs(raw[j])) ++j;
            if (out.empty() || out.back() != ' ') out.push_back(' ');
            i = j;
        } else {
            out.append(raw, i, j - i);
            if (j < end) {
                out.push_back(raw[j]);
                i = j + 1;
            } else {
                i = j;
            }
        }
    }
    return out;
}

std::string decodeHtmlEntities(const std::string &src) {
    if (src.find('&') == std::string::npos) return src;
    std::string out;
    out.reserve(src.size());
    for (size_t i = 0; i < src.size(); ++i) {
        if (src[i] == '&') {
            if (src.compare(i, 6, "&nbsp;") == 0) { out.push_back(' '); i += 5; continue; }
            if (src.compare(i, 5, "&amp;") == 0) { out.push_back('&'); i += 4; continue; }
            if (src.compare(i, 4, "&lt;") == 0) { out.push_back('<'); i += 3; continue; }
            if (src.compare(i, 4, "&gt;") == 0) { out.push_back('>'); i += 3; continue; }
            if (src.compare(i, 6, "&quot;") == 0) { out.push_back('"'); i += 5; continue; }
            if (src.compare(i, 5, "&#39;") == 0) { out.push_back('\''); i += 4; continue; }
            if (src.compare(i, 6, "&apos;") == 0) { out.push_back('\''); i += 5; continue; }
        }
        out.push_back(src[i]);
    }
    return out;
}

float resolveOrZero(const CssLength &len, float parentPx, float vw, float vh) {
    float v = len.resolve(parentPx, vw, vh);
    return std::isnan(v) ? 0.0f : v;
}

const std::string *findPseudoRef(const std::unordered_map<std::string, std::string> &attrs) {
    if (auto it = attrs.find("pseudoRef"); it != attrs.end() && !it->second.empty()) return &it->second;
    if (auto it = attrs.find("pseudo-ref"); it != attrs.end() && !it->second.empty()) return &it->second;
    return nullptr;
}

void applyTagDefaults(const std::string &tag, RichTextStyle &st, float baseRootFontSize) {
    if (tag == "b" || tag == "strong") {
        st.fontWeight = 700;
    } else if (tag == "i" || tag == "em") {
        st.fontItalic = true;
    } else if (tag == "u") {
        st.textDecoration = TextDecoration::Underline;
    } else if (tag == "s" || tag == "del") {
        st.textDecoration = TextDecoration::LineThrough;
    } else if (tag == "small") {
        st.fontSize = std::max(8.0f, st.fontSize * 0.85f);
    } else if (tag == "sub") {
        float prevFs = st.fontSize;
        st.fontSize = std::max(8.0f, prevFs * 0.72f);
        st.baselineShift += prevFs * 0.18f;
    } else if (tag == "sup") {
        float prevFs = st.fontSize;
        st.fontSize = std::max(8.0f, prevFs * 0.72f);
        st.baselineShift -= prevFs * 0.28f;
    } else if (tag == "h1") {
        st.fontSize = baseRootFontSize * 1.35f;
        st.fontWeight = 700;
    } else if (tag == "h2") {
        st.fontSize = baseRootFontSize * 1.20f;
        st.fontWeight = 700;
    } else if (tag == "h3" || tag == "h4") {
        st.fontSize = baseRootFontSize * 1.10f;
        st.fontWeight = 700;
    } else if (tag == "a") {
        if (st.textDecoration == TextDecoration::None) {
            st.textDecoration = TextDecoration::Underline;
        }
    }
}

void appendBlockBreakIfNeeded(std::vector<RichRun> &runs, const RichTextStyle &st) {
    if (!runs.empty() && runs.back().kind != RunKind::LineBreak) {
        RichRun br;
        br.kind = RunKind::LineBreak;
        br.style = st;
        runs.push_back(std::move(br));
    }
}

void collectDomRuns(DomNode *node,
                    const RichTextStyle &inherited,
                    const std::string &inheritedPseudoRef,
                    float rootFontSize,
                    float vw,
                    float vh,
                    std::vector<RichRun> &runs,
                    std::vector<std::string> *outImgSrcs,
                    int depth = 0) {
    if (!node || depth > 64 || node->style.displayNone || node->tag == "#comment") return;

    const std::string tag = toLowerCopy(node->tag);
    if (tag == "#text") {
        std::string txt = normalizeDomRichText(decodeHtmlEntities(node->text));
        if (txt.empty()) return;
        RichRun r;
        r.kind = RunKind::Text;
        r.text = std::move(txt);
        r.style = inherited;
        r.pseudoRef = inheritedPseudoRef;
        r.sourceNodeId = node->id;
        runs.push_back(std::move(r));
        return;
    }

    RichTextStyle cur = inherited;
    cur.backgroundColor = ColorRGBA{0.0f, 0.0f, 0.0f, 0.0f};
    cur.marginLeft = 0.0f;
    cur.marginRight = 0.0f;
    cur.paddingLeft = 0.0f;
    cur.paddingRight = 0.0f;

    applyTagDefaults(tag, cur, rootFontSize);

    // Optional <font color="..." size="..."> HTML attrs
    if (tag == "font") {
        if (auto it = node->attrs.find("color"); it != node->attrs.end() && !it->second.empty()) {
            ColorRGBA fc = parseCssColor(it->second);
            if (fc.isVisible()) cur.color = fc;
        }
    }

    const ComputedStyle &cs = node->style;
    if (cs.hasExplicitColor) cur.color = cs.color;
    if (cs.backgroundColor.isVisible()) cur.backgroundColor = cs.backgroundColor;
    if (cs.hasExplicitFontSize) cur.fontSize = cs.fontSize;
    if (cs.hasExplicitFontWeight) cur.fontWeight = cs.fontWeight;
    if (cs.hasExplicitFontItalic) cur.fontItalic = cs.fontItalic;
    if (cs.hasExplicitTextDecoration) cur.textDecoration = cs.textDecoration;

    cur.marginLeft = resolveOrZero(cs.marginLeft, vw, vw, vh);
    cur.marginRight = resolveOrZero(cs.marginRight, vw, vw, vh);
    cur.paddingLeft = resolveOrZero(cs.paddingLeft, vw, vw, vh);
    cur.paddingRight = resolveOrZero(cs.paddingRight, vw, vw, vh);

    std::string curPseudo = inheritedPseudoRef;
    if (const std::string *pr = findPseudoRef(node->attrs)) {
        curPseudo = *pr;
    }

    if (tag == "br") {
        RichRun br;
        br.kind = RunKind::LineBreak;
        br.style = cur;
        br.pseudoRef = curPseudo;
        br.sourceNodeId = node->id;
        runs.push_back(std::move(br));
        return;
    }

    if (isImageTag(tag)) {
        std::string imgSrc = resolveNodeImageSrc(node);
        if (imgSrc.empty()) return;
        float w = cs.width.resolve(vw, vw, vh);
        float h = cs.height.resolve(vh, vw, vh);
        if (std::isnan(w) && node->attrs.count("width")) {
            float aw = std::strtof(node->attrs.at("width").c_str(), nullptr);
            if (aw > 0.5f) w = aw;
        }
        if (std::isnan(h) && node->attrs.count("height")) {
            float ah = std::strtof(node->attrs.at("height").c_str(), nullptr);
            if (ah > 0.5f) h = ah;
        }
        float natW = 0.0f, natH = 0.0f;
        if (auto itNw = node->attrs.find("__natW"); itNw != node->attrs.end()) {
            natW = std::strtof(itNw->second.c_str(), nullptr);
        }
        if (auto itNh = node->attrs.find("__natH"); itNh != node->attrs.end()) {
            natH = std::strtof(itNh->second.c_str(), nullptr);
        }
        if (std::isnan(w) && std::isnan(h)) {
            if (natW > 0.5f && natH > 0.5f) {
                h = cur.fontSize;
                w = h * (natW / natH);
            } else {
                w = cur.fontSize;
                h = cur.fontSize;
            }
        } else if (std::isnan(w)) {
            w = (natW > 0.5f && natH > 0.5f) ? h * (natW / natH) : h;
        } else if (std::isnan(h)) {
            h = (natW > 0.5f && natH > 0.5f) ? w * (natH / natW) : w;
        }
        RichRun r;
        r.kind = RunKind::Image;
        r.imgSrc = imgSrc;
        r.imgW = std::max(1.0f, w);
        r.imgH = std::max(1.0f, h);
        r.style = cur;
        r.pseudoRef = curPseudo;
        r.sourceNodeId = node->id;
        runs.push_back(std::move(r));
        if (outImgSrcs) {
            if (std::find(outImgSrcs->begin(), outImgSrcs->end(), imgSrc) == outImgSrcs->end()) {
                outImgSrcs->push_back(imgSrc);
            }
        }
        return;
    }

    bool isBlock = (tag == "p" || tag == "div" || tag == "h1" || tag == "h2" || tag == "h3" || tag == "h4");
    if (isBlock) {
        appendBlockBreakIfNeeded(runs, cur);
    }

    size_t beforeCount = runs.size();
    if (!node->children.empty()) {
        for (DomNode *ch : node->children) {
            collectDomRuns(ch, cur, curPseudo, rootFontSize, vw, vh, runs, outImgSrcs, depth + 1);
        }
    } else if (!node->text.empty()) {
        std::string txt = decodeHtmlEntities(node->text);
        if (!txt.empty()) {
            RichRun r;
            r.kind = RunKind::Text;
            r.text = std::move(txt);
            r.style = cur;
            r.pseudoRef = curPseudo;
            r.sourceNodeId = node->id;
            runs.push_back(std::move(r));
        }
    } else if (tag == "text") {
        if (auto itVal = node->attrs.find("value"); itVal != node->attrs.end() && !itVal->second.empty()) {
            RichRun r;
            r.kind = RunKind::Text;
            r.text = decodeHtmlEntities(itVal->second);
            r.style = cur;
            r.pseudoRef = curPseudo;
            r.sourceNodeId = node->id;
            runs.push_back(std::move(r));
        }
    }

    if (isBlock && runs.size() > beforeCount) {
        appendBlockBreakIfNeeded(runs, cur);
    }
}

void collectJsonRuns(const JQuick::Json &jnode,
                     const RichTextStyle &inherited,
                     const std::string &inheritedPseudoRef,
                     float rootFontSize,
                     float vw,
                     float vh,
                     float pxScale,
                     std::vector<RichRun> &runs,
                     std::vector<std::string> *outImgSrcs,
                     int depth = 0) {
    if (depth > 32) return;
    if (!jnode.is_object()) {
        if (jnode.is_string() && !jnode.string_value().empty()) {
            RichRun r;
            r.kind = RunKind::Text;
            r.text = decodeHtmlEntities(jnode.string_value());
            r.style = inherited;
            r.pseudoRef = inheritedPseudoRef;
            runs.push_back(std::move(r));
        }
        return;
    }

    std::string type = toLowerCopy(jnode["type"].string_value());
    RichTextStyle cur = inherited;
    cur.backgroundColor = ColorRGBA{0.0f, 0.0f, 0.0f, 0.0f};
    cur.marginLeft = 0.0f;
    cur.marginRight = 0.0f;
    cur.paddingLeft = 0.0f;
    cur.paddingRight = 0.0f;
    applyTagDefaults(type, cur, rootFontSize);

    ComputedStyle tmpCs;
    const JQuick::Json &jstyle = jnode["style"];
    if (jstyle.is_object()) {
        for (const auto &kv : jstyle.object_items()) {
            std::string vs = kv.second.is_string() ? kv.second.string_value()
                           : (kv.second.is_number() ? std::to_string(kv.second.number_value()) : "");
            if (!vs.empty()) {
                applyStyleProp(tmpCs, kv.first, vs, vw, vh, pxScale);
            }
        }
        if (tmpCs.displayNone) return;
        if (tmpCs.hasExplicitColor) cur.color = tmpCs.color;
        if (tmpCs.backgroundColor.isVisible()) cur.backgroundColor = tmpCs.backgroundColor;
        if (tmpCs.hasExplicitFontSize) cur.fontSize = tmpCs.fontSize;
        if (tmpCs.hasExplicitFontWeight) cur.fontWeight = tmpCs.fontWeight;
        if (tmpCs.hasExplicitFontItalic) cur.fontItalic = tmpCs.fontItalic;
        if (tmpCs.hasExplicitTextDecoration) cur.textDecoration = tmpCs.textDecoration;
        cur.marginLeft = resolveOrZero(tmpCs.marginLeft, vw, vw, vh);
        cur.marginRight = resolveOrZero(tmpCs.marginRight, vw, vw, vh);
        cur.paddingLeft = resolveOrZero(tmpCs.paddingLeft, vw, vw, vh);
        cur.paddingRight = resolveOrZero(tmpCs.paddingRight, vw, vw, vh);
    }

    std::string curPseudo = inheritedPseudoRef;
    const JQuick::Json &jattr = jnode["attr"];
    std::string attrVal;
    std::string attrSrc;
    if (jattr.is_object()) {
        if (jattr["pseudoRef"].is_string() && !jattr["pseudoRef"].string_value().empty()) {
            curPseudo = jattr["pseudoRef"].string_value();
        } else if (jattr["pseudo-ref"].is_string() && !jattr["pseudo-ref"].string_value().empty()) {
            curPseudo = jattr["pseudo-ref"].string_value();
        }
        if (jattr["value"].is_string()) attrVal = jattr["value"].string_value();
        if (jattr["src"].is_string()) attrSrc = jattr["src"].string_value();
    }

    if (type == "br") {
        RichRun br;
        br.kind = RunKind::LineBreak;
        br.style = cur;
        br.pseudoRef = curPseudo;
        runs.push_back(std::move(br));
        return;
    }

    if (type == "img" || type == "image") {
        if (attrSrc.empty()) return;
        float w = tmpCs.width.resolve(vw, vw, vh);
        float h = tmpCs.height.resolve(vh, vw, vh);
        if (std::isnan(w)) w = cur.fontSize;
        if (std::isnan(h)) h = cur.fontSize;
        RichRun r;
        r.kind = RunKind::Image;
        r.imgSrc = attrSrc;
        r.imgW = std::max(1.0f, w);
        r.imgH = std::max(1.0f, h);
        r.style = cur;
        r.pseudoRef = curPseudo;
        runs.push_back(std::move(r));
        if (outImgSrcs) {
            if (std::find(outImgSrcs->begin(), outImgSrcs->end(), attrSrc) == outImgSrcs->end()) {
                outImgSrcs->push_back(attrSrc);
            }
        }
        return;
    }

    bool isBlock = (type == "p" || type == "div" || type == "h1" || type == "h2" || type == "h3" || type == "h4");
    if (isBlock) {
        appendBlockBreakIfNeeded(runs, cur);
    }
    size_t beforeCount = runs.size();

    if (!attrVal.empty()) {
        RichRun r;
        r.kind = RunKind::Text;
        r.text = decodeHtmlEntities(attrVal);
        r.style = cur;
        r.pseudoRef = curPseudo;
        runs.push_back(std::move(r));
    }
    const JQuick::Json &jch = jnode["children"];
    if (jch.is_array()) {
        for (const auto &c : jch.array_items()) {
            collectJsonRuns(c, cur, curPseudo, rootFontSize, vw, vh, pxScale, runs, outImgSrcs, depth + 1);
        }
    }

    if (isBlock && runs.size() > beforeCount) {
        appendBlockBreakIfNeeded(runs, cur);
    }
}

void collectAllRuns(DomNode *root,
                    float vw,
                    float vh,
                    float pxScale,
                    std::vector<RichRun> &runs,
                    std::vector<std::string> *outImgSrcs) {
    if (!root) return;
    RichTextStyle rootStyle;
    rootStyle.color = root->resolvedColor();
    rootStyle.fontSize = root->style.fontSize;
    rootStyle.fontWeight = root->style.fontWeight;
    rootStyle.fontItalic = root->style.fontItalic;
    rootStyle.textDecoration = root->style.textDecoration;

    std::string rootPseudo;
    if (const std::string *pr = findPseudoRef(root->attrs)) {
        rootPseudo = *pr;
    }

    if (!root->children.empty()) {
        for (DomNode *ch : root->children) {
            collectDomRuns(ch, rootStyle, rootPseudo, rootStyle.fontSize, vw, vh, runs, outImgSrcs);
        }
    }

    if (runs.empty()) {
        auto itVal = root->attrs.find("value");
        if (itVal != root->attrs.end() && !itVal->second.empty()) {
            const std::string &v = itVal->second;
            size_t firstNonWs = 0;
            while (firstNonWs < v.size() && std::isspace(static_cast<unsigned char>(v[firstNonWs]))) {
                ++firstNonWs;
            }
            if (firstNonWs < v.size() && (v[firstNonWs] == '[' || v[firstNonWs] == '{')) {
                std::string err;
                JQuick::Json parsed = JQuick::Json::parse(v, err, JQuick::STANDARD);
                if (err.empty() && parsed.is_array()) {
                    for (const auto &item : parsed.array_items()) {
                        collectJsonRuns(item, rootStyle, rootPseudo, rootStyle.fontSize,
                                        vw, vh, pxScale, runs, outImgSrcs);
                    }
                } else if (err.empty() && parsed.is_object()) {
                    collectJsonRuns(parsed, rootStyle, rootPseudo, rootStyle.fontSize,
                                    vw, vh, pxScale, runs, outImgSrcs);
                }
            }
            if (runs.empty()) {
                RichRun r;
                r.kind = RunKind::Text;
                r.text = decodeHtmlEntities(v);
                r.style = rootStyle;
                r.pseudoRef = rootPseudo;
                r.sourceNodeId = root->id;
                runs.push_back(std::move(r));
            }
        } else if (!root->text.empty()) {
            RichRun r;
            r.kind = RunKind::Text;
            r.text = decodeHtmlEntities(root->text);
            r.style = rootStyle;
            r.pseudoRef = rootPseudo;
            r.sourceNodeId = root->id;
            runs.push_back(std::move(r));
        }
    }

    // Trim trailing block/line breaks generated by closing </p> or </div>
    while (!runs.empty() && runs.back().kind == RunKind::LineBreak && runs.back().sourceNodeId != 0) {
        // Keep explicit <br> only if it's not a trailing block break; sourceNodeId==0 means synthetic block break
        break;
    }
    while (!runs.empty() && runs.back().kind == RunKind::LineBreak && runs.back().sourceNodeId == 0) {
        runs.pop_back();
    }
}

double measureRichTextString(cairo_t *cr, const std::string &txt, const RichTextStyle &st) {
    if (txt.empty()) return 0.0;
    return measureCachedTextAdvance(cr, txt, st.fontSize, st.fontWeight, st.fontItalic);
}

void hashSubtree(DomNode *node, float vw, float vh, Hash64 &h, int depth = 0) {
    if (!node || depth > 64) return;
    h.addStr(node->tag);
    h.addInt(node->style.displayNone ? 1 : 0);
    if (node->style.displayNone || node->tag == "#comment") return;
    h.addStr(node->text);
    if (auto it = node->attrs.find("src"); it != node->attrs.end()) h.addStr(it->second);
    if (auto it = node->attrs.find("value"); it != node->attrs.end()) h.addStr(it->second);
    if (auto it = node->attrs.find("__natW"); it != node->attrs.end()) h.addStr(it->second);
    if (auto it = node->attrs.find("__natH"); it != node->attrs.end()) h.addStr(it->second);
    if (const std::string *pr = findPseudoRef(node->attrs)) h.addStr(*pr);
    const ComputedStyle &st = node->style;
    h.addInt(st.hasExplicitColor ? 1 : 0);
    h.addColor(st.color);
    h.addColor(st.backgroundColor);
    h.addFloat(st.fontSize);
    h.addInt(st.fontWeight);
    h.addInt(st.fontItalic ? 1 : 0);
    h.addInt(static_cast<int32_t>(st.textDecoration));
    h.addFloat(resolveOrZero(st.marginLeft, vw, vw, vh));
    h.addFloat(resolveOrZero(st.marginRight, vw, vw, vh));
    h.addFloat(resolveOrZero(st.paddingLeft, vw, vw, vh));
    h.addFloat(resolveOrZero(st.paddingRight, vw, vw, vh));
    h.addFloat(st.width.resolve(vw, vw, vh));
    h.addFloat(st.height.resolve(vh, vw, vh));
    h.addInt(static_cast<int32_t>(node->children.size()));
    for (DomNode *ch : node->children) {
        hashSubtree(ch, vw, vh, h, depth + 1);
    }
}

} // namespace

double measureCairoTextWithFallback(cairo_t *cr, const char *utf8,
                                    float fontSize, int fontWeight, bool fontItalic) {
    if (!cr || !utf8 || !*utf8) return 0.0;
    double totalW = 0.0;
    runWithCairoFontFallback(cr, utf8, fontSize, fontWeight, fontItalic,
                             [&](const char *seg, size_t /*len*/) {
        cairo_text_extents_t ext{};
        cairo_text_extents(cr, seg, &ext);
        totalW += (ext.x_advance > 0.0) ? ext.x_advance : ext.width;
    });
    return totalW;
}

void drawCairoTextWithFallback(cairo_t *cr, double x, double y, const char *utf8,
                               float fontSize, int fontWeight, bool fontItalic) {
    if (!cr || !utf8 || !*utf8) return;
    double curX = x;
    runWithCairoFontFallback(cr, utf8, fontSize, fontWeight, fontItalic,
                             [&](const char *seg, size_t /*len*/) {
        cairo_move_to(cr, curX, y);
        cairo_show_text(cr, seg);
        cairo_text_extents_t ext{};
        cairo_text_extents(cr, seg, &ext);
        curX += (ext.x_advance > 0.0) ? ext.x_advance : ext.width;
    });
}

double computeOpticalBaselineY(double lineTop, double lineH, double fontSize,
                               double ascent, double descent) {
    double halfSpan = std::min((ascent - descent) * 0.5, fontSize * 0.38);
    double ty = lineTop + (lineH * 0.5) + halfSpan;
    double minTy = lineTop + std::min(lineH * 0.85, fontSize * 0.84);
    double maxTy = lineTop + lineH - std::max(1.5, fontSize * 0.12);
    if (maxTy >= minTy) {
        ty = std::clamp(ty, minTy, maxTy);
    }
    return ty;
}

RichTextLayout computeRichTextLayout(DomNode *node,
                                     float maxWidth,
                                     float vw,
                                     float vh,
                                     float pxScale,
                                     cairo_t *cr,
                                     std::vector<std::string> *outInlineImageSrcs) {
    RichTextLayout out;
    if (!node) return out;

    std::vector<RichRun> runs;
    collectAllRuns(node, vw, vh, pxScale, runs, outInlineImageSrcs);
    if (runs.empty()) return out;

    const ComputedStyle &rootSt = node->style;
    float baseLineH = rootSt.lineHeight > 0.0f
                          ? (rootSt.lineHeight <= 4.0f ? rootSt.fontSize * rootSt.lineHeight : rootSt.lineHeight)
                          : std::round(rootSt.fontSize * 1.32f);
    bool constrained = !std::isnan(maxWidth) && maxWidth > 1.0f;
    float limitW = constrained ? maxWidth : 1e9f;
    int maxLines = rootSt.maxLines;

    struct LineBuf {
        std::vector<RichTextFragment> frags;
        float curX = 0.0f;
        float maxFont = 0.0f;
        float maxItemH = 0.0f;
    };

    std::vector<LineBuf> lines;
    lines.emplace_back();
    lines.back().maxFont = rootSt.fontSize;
    lines.back().maxItemH = baseLineH;

    bool truncated = false;
    auto canAddMoreLines = [&]() -> bool {
        return maxLines <= 0 || static_cast<int>(lines.size()) < maxLines;
    };
    auto startNewLine = [&]() -> bool {
        if (!canAddMoreLines()) {
            truncated = true;
            return false;
        }
        lines.emplace_back();
        lines.back().maxFont = rootSt.fontSize;
        lines.back().maxItemH = baseLineH;
        return true;
    };

    auto appendEllipsisToLastLine = [&]() {
        if (lines.empty()) return;
        for (auto it = lines.back().frags.rbegin(); it != lines.back().frags.rend(); ++it) {
            if (!it->isImage && !it->text.empty()) {
                popLastUtf8(it->text);
                it->text += "…";
                it->w = static_cast<float>(measureRichTextString(cr, it->text, it->style)) +
                        it->style.paddingLeft + it->style.paddingRight;
                return;
            }
        }
    };

    std::vector<size_t> cpOffsets;
    std::string subBuf;

    for (const RichRun &run : runs) {
        if (truncated) break;

        if (run.kind == RunKind::LineBreak) {
            if (!startNewLine()) break;
            continue;
        }

        if (run.kind == RunKind::Image) {
            float needW = run.style.marginLeft + run.imgW + run.style.marginRight;
            if (constrained && lines.back().curX > 0.5f && lines.back().curX + needW > limitW + 0.5f) {
                if (!startNewLine()) break;
            }
            LineBuf &ln = lines.back();
            RichTextFragment f;
            f.isImage = true;
            f.x = ln.curX + run.style.marginLeft;
            f.w = run.imgW;
            f.h = run.imgH;
            f.imgSrc = run.imgSrc;
            f.style = run.style;
            f.pseudoRef = run.pseudoRef;
            f.sourceNodeId = run.sourceNodeId;
            ln.curX = f.x + f.w + run.style.marginRight;
            ln.maxItemH = std::max(ln.maxItemH, run.imgH);
            ln.frags.push_back(std::move(f));
            continue;
        }

        // RunKind::Text — split by embedded '\n'
        size_t pStart = 0;
        while (pStart <= run.text.size()) {
            if (truncated) break;
            size_t nl = run.text.find('\n', pStart);
            std::string para = (nl == std::string::npos) ? run.text.substr(pStart)
                                                         : run.text.substr(pStart, nl - pStart);
            if (!para.empty()) {
                float padH = run.style.paddingLeft + run.style.paddingRight;
                float fontLineH = std::max(baseLineH, std::round(run.style.fontSize * 1.25f));
                double fullW = measureRichTextString(cr, para, run.style);
                float totalW = run.style.marginLeft + static_cast<float>(fullW) + padH + run.style.marginRight;

                if (!constrained || lines.back().curX + totalW <= limitW + 1.0f) {
                    LineBuf &ln = lines.back();
                    RichTextFragment f;
                    f.x = ln.curX + run.style.marginLeft;
                    f.w = static_cast<float>(fullW) + padH;
                    f.h = fontLineH;
                    f.text = std::move(para);
                    f.style = run.style;
                    f.pseudoRef = run.pseudoRef;
                    f.sourceNodeId = run.sourceNodeId;
                    ln.curX = f.x + f.w + run.style.marginRight;
                    ln.maxFont = std::max(ln.maxFont, run.style.fontSize);
                    ln.maxItemH = std::max(ln.maxItemH, fontLineH);
                    ln.frags.push_back(std::move(f));
                } else {
                    // Wrap paragraph across lines using UAX #14 break opportunities (libunibreak)
                    const std::vector<size_t> unitEnds = computeUax14BreakOffsets(para);
                    size_t unitIdx = 0;
                    size_t bytePos = 0;
                    bool firstSlice = true;

                    auto pushRichFrag = [&](std::string &&sliceText, double sliceW, bool isEndOfPara) {
                        float mL = firstSlice ? run.style.marginLeft : 0.0f;
                        LineBuf &ln = lines.back();
                        RichTextFragment f;
                        f.x = ln.curX + mL;
                        f.w = static_cast<float>(sliceW) + padH;
                        f.h = fontLineH;
                        f.text = std::move(sliceText);
                        f.style = run.style;
                        f.pseudoRef = run.pseudoRef;
                        f.sourceNodeId = run.sourceNodeId;
                        float mR = isEndOfPara ? run.style.marginRight : 0.0f;
                        ln.curX = f.x + f.w + mR;
                        ln.maxFont = std::max(ln.maxFont, run.style.fontSize);
                        ln.maxItemH = std::max(ln.maxItemH, fontLineH);
                        ln.frags.push_back(std::move(f));
                        firstSlice = false;
                    };

                    while (bytePos < para.size() && !truncated) {
                        float mL = firstSlice ? run.style.marginLeft : 0.0f;
                        float remW = limitW - lines.back().curX - mL - padH;

                        if (remW < run.style.fontSize * 0.4f && lines.back().curX > 0.5f) {
                            if (!startNewLine()) {
                                truncated = true;
                                break;
                            }
                            remW = limitW - mL - padH;
                        }

                        std::string curSlice;
                        double curW = 0.0;
                        bool wrappedLine = false;

                        while (unitIdx < unitEnds.size()) {
                            const size_t uEnd = unitEnds[unitIdx];
                            std::string_view unit(para.data() + bytePos, uEnd - bytePos);
                            std::string_view fitUnit = unit;
                            while (!fitUnit.empty() && (fitUnit.back() == ' ' || fitUnit.back() == '\t')) {
                                fitUnit.remove_suffix(1);
                            }
                            const double uFitW = measureCachedTextAdvance(
                                cr, fitUnit, run.style.fontSize, run.style.fontWeight, run.style.fontItalic);

                            if (!curSlice.empty() && curW + uFitW > remW + 1.0) {
                                wrappedLine = true;
                                break;
                            }

                            if (curSlice.empty() && uFitW > remW + 1.0) {
                                // If current line already has content and this unit fits on a fresh line, break first.
                                if (lines.back().curX > 0.5f && uFitW <= limitW + 1.0) {
                                    wrappedLine = true;
                                    break;
                                }
                                // Otherwise emergency-split oversized unit at UTF-8 codepoint boundaries
                                size_t p = bytePos;
                                while (p < uEnd) {
                                    size_t cpEnd = nextUtf8(para, p);
                                    std::string_view cp(para.data() + p, cpEnd - p);
                                    double cpW = measureCachedTextAdvance(
                                        cr, cp, run.style.fontSize, run.style.fontWeight, run.style.fontItalic);
                                    if (!curSlice.empty() && curW + cpW > remW + 1.0) {
                                        break;
                                    }
                                    curSlice.append(cp);
                                    curW += cpW;
                                    p = cpEnd;
                                }
                                bytePos = p;
                                if (bytePos == uEnd) ++unitIdx;
                                wrappedLine = (bytePos < para.size());
                                break;
                            }

                            curSlice.append(unit);
                            curW += measureCachedTextAdvance(
                                cr, unit, run.style.fontSize, run.style.fontWeight, run.style.fontItalic);
                            bytePos = uEnd;
                            ++unitIdx;
                        }

                        if (!curSlice.empty()) {
                            while (wrappedLine && !curSlice.empty() &&
                                   (curSlice.back() == ' ' || curSlice.back() == '\t')) {
                                curSlice.pop_back();
                            }
                            double finalW = curSlice.empty()
                                                ? 0.0
                                                : measureRichTextString(cr, curSlice, run.style);
                            pushRichFrag(std::move(curSlice), finalW, bytePos >= para.size());
                        } else if (wrappedLine && lines.back().curX > 0.5f) {
                            if (!startNewLine()) {
                                truncated = true;
                                break;
                            }
                            continue;
                        } else {
                            // Safety guard to guarantee forward progress
                            size_t cpEnd = nextUtf8(para, bytePos);
                            std::string single = para.substr(bytePos, cpEnd - bytePos);
                            double sw = measureRichTextString(cr, single, run.style);
                            bytePos = cpEnd;
                            while (unitIdx < unitEnds.size() && unitEnds[unitIdx] <= bytePos) ++unitIdx;
                            pushRichFrag(std::move(single), sw, bytePos >= para.size());
                        }

                        if (bytePos < para.size()) {
                            if (!startNewLine()) {
                                truncated = true;
                                break;
                            }
                        }
                    }
                }
            }
            if (nl == std::string::npos) break;
            if (!startNewLine()) break;
            pStart = nl + 1;
        }
    }

    if (truncated) {
        appendEllipsisToLastLine();
    }

    float widest = 0.0f;
    float yCursor = 0.0f;
    for (const auto &ln : lines) {
        widest = std::max(widest, ln.curX);
        yCursor += ln.maxItemH;
    }
    out.width = std::ceil(widest);
    out.height = std::ceil(yCursor);

    float alignRefW = constrained ? maxWidth : out.width;
    yCursor = 0.0f;
    for (auto &ln : lines) {
        float lineH = ln.maxItemH;
        double fAsc = ln.maxFont * 1.16;
        double fDesc = ln.maxFont * 0.28;
        if (cr) {
            selectUiFontFace(cr, defaultUiFontFamily(), CAIRO_FONT_SLANT_NORMAL, CAIRO_FONT_WEIGHT_NORMAL);
            cairo_set_font_size(cr, ln.maxFont);
            cairo_font_extents_t fext{};
            cairo_font_extents(cr, &fext);
            fAsc = fext.ascent;
            fDesc = fext.descent;
        }
        double lineBaseline = computeOpticalBaselineY(yCursor, lineH, ln.maxFont, fAsc, fDesc);

        float xShift = 0.0f;
        if (rootSt.textAlign == TextAlign::Center) {
            xShift = std::max(0.0f, (alignRefW - ln.curX) * 0.5f);
        } else if (rootSt.textAlign == TextAlign::Right) {
            xShift = std::max(0.0f, alignRefW - ln.curX);
        }

        for (auto &f : ln.frags) {
            f.x += xShift;
            if (f.isImage) {
                f.y = yCursor + std::max(0.0f, (lineH - f.h) * 0.5f);
                f.baselineY = static_cast<float>(lineBaseline);
            } else {
                f.y = yCursor;
                f.h = lineH;
                f.baselineY = static_cast<float>(lineBaseline) + f.style.baselineShift;
            }
            out.fragments.push_back(std::move(f));
        }
        yCursor += lineH;
    }

    return out;
}

void paintRichTextLayout(cairo_t *cr,
                         const RichTextLayout &rtl,
                         DomNode *ownerNode,
                         float originX,
                         float originY,
                         float opacity,
                         const RichTextImageResolver &imgResolver) {
    if (!cr || rtl.fragments.empty() || opacity <= 0.002f) return;

    for (const auto &f : rtl.fragments) {
        double fx = originX + f.x;
        double fy = originY + f.y;

        if (f.style.backgroundColor.isVisible()) {
            cairo_set_source_rgba(cr, f.style.backgroundColor.r, f.style.backgroundColor.g,
                                  f.style.backgroundColor.b, f.style.backgroundColor.a * opacity);
            cairo_rectangle(cr, fx, fy, f.w, f.h);
            cairo_fill(cr);
        }

        if (f.isImage) {
            if (imgResolver && !f.imgSrc.empty()) {
                cairo_surface_t *img = imgResolver(f.imgSrc, ownerNode);
                if (img) {
                    int iw = cairo_image_surface_get_width(img);
                    int ih = cairo_image_surface_get_height(img);
                    if (iw > 0 && ih > 0) {
                        cairo_save(cr);
                        cairo_translate(cr, fx, fy);
                        cairo_scale(cr, f.w / static_cast<double>(iw), f.h / static_cast<double>(ih));
                        cairo_set_source_surface(cr, img, 0.0, 0.0);
                        cairo_paint_with_alpha(cr, opacity);
                        cairo_restore(cr);
                    }
                }
            }
            continue;
        }

        if (f.text.empty()) continue;
        cairo_set_source_rgba(cr, f.style.color.r, f.style.color.g, f.style.color.b, f.style.color.a * opacity);

        double tx = fx + f.style.paddingLeft;
        double ty = originY + f.baselineY;
        drawCairoTextWithFallback(cr, tx, ty, f.text.c_str(),
                                  f.style.fontSize, f.style.fontWeight, f.style.fontItalic);

        if (f.style.textDecoration != TextDecoration::None) {
            double lineW = std::max(0.0, static_cast<double>(f.w) - f.style.paddingLeft - f.style.paddingRight);
            if (lineW > 0.5) {
                double lw = std::max(1.0, std::round(f.style.fontSize * 0.06));
                double decY = (f.style.textDecoration == TextDecoration::Underline)
                                  ? (ty + std::max(2.0, f.style.fontSize * 0.12))
                                  : (ty - f.style.fontSize * 0.30);
                cairo_set_line_width(cr, lw);
                cairo_move_to(cr, tx, decY);
                cairo_line_to(cr, tx + lineW, decY);
                cairo_stroke(cr);
            }
        }
    }
}

bool hitTestRichText(const RichTextLayout &rtl,
                     float localX,
                     float localY,
                     std::string &outPseudoRef,
                     int &outSourceNodeId) {
    outPseudoRef.clear();
    outSourceNodeId = 0;
    constexpr float kPad = 4.0f;
    for (const auto &f : rtl.fragments) {
        if (localX >= f.x - kPad && localX <= f.x + f.w + kPad &&
            localY >= f.y - kPad && localY <= f.y + f.h + kPad) {
            outPseudoRef = f.pseudoRef;
            outSourceNodeId = f.sourceNodeId;
            return true;
        }
    }
    return false;
}

uint64_t hashRichTextNode(DomNode *node,
                          int texW,
                          int texH,
                          float availW,
                          float vw,
                          float vh,
                          float pxScale) {
    Hash64 h;
    h.addInt(texW);
    h.addInt(texH);
    h.addFloat(availW);
    h.addFloat(pxScale);
    if (node) {
        h.addInt(static_cast<int32_t>(node->style.textAlign));
        h.addInt(node->style.maxLines);
        h.addFloat(node->style.lineHeight);
        h.addColor(node->resolvedColor());
        hashSubtree(node, vw, vh, h);
    }
    return h.h;
}

std::string resolveNodeImageSrc(const DomNode *node) {
    if (!node) return {};
    if (node->tag == "qrcode") {
        const std::string *txt = nullptr;
        for (const char *k : {"qrcodeText", "value", "text", "content"}) {
            auto it = node->attrs.find(k);
            if (it != node->attrs.end() && !it->second.empty()) {
                txt = &it->second;
                break;
            }
        }
        if (!txt) return {};
        std::string scaleStr = "0.9";
        auto itSc = node->attrs.find("qrScale");
        if (itSc != node->attrs.end() && !itSc->second.empty()) {
            scaleStr = itSc->second;
        }
        return "__qrcode__:" + scaleStr + "|" + *txt;
    }
    if (node->tag == "image-frame") {
        if (node->imageFrames.empty()) return {};
        size_t idx = node->imageFrameIndex;
        if (!node->imageFramePlaying && !node->imageFrameFinished) {
            if (auto itIdx = node->attrs.find("index"); itIdx != node->attrs.end() && !itIdx->second.empty()) {
                long v = std::strtol(itIdx->second.c_str(), nullptr, 10);
                if (v >= 0) idx = static_cast<size_t>(v);
            } else if (auto itFrm = node->attrs.find("frame"); itFrm != node->attrs.end() && !itFrm->second.empty()) {
                long v = std::strtol(itFrm->second.c_str(), nullptr, 10);
                if (v >= 0) idx = static_cast<size_t>(v);
            }
        }
        if (idx >= node->imageFrames.size()) idx = node->imageFrames.size() - 1;
        return node->imageFrames[idx];
    }
    auto it = node->attrs.find("src");
    if (it == node->attrs.end() || it->second.empty()) return {};
    return it->second;
}

std::string exportFontFallbackDiagJson() {
    std::string mgrStats = exportFontManagerStatsJson();
    auto &st = fallbackDiagState();
    std::lock_guard<std::mutex> lk(st.mtx);
    std::vector<std::pair<uint32_t, MissingGlyphEntry>> missing(
        st.missingCodepoints.begin(), st.missingCodepoints.end());
    std::sort(missing.begin(), missing.end(), [](const auto &a, const auto &b) {
        return a.second.hits > b.second.hits;
    });

    std::string out = "{\"fontManager\":" + mgrStats +
                      ",\"cacheHits\":" + std::to_string(st.cacheHits) +
                      ",\"cacheMisses\":" + std::to_string(st.cacheMisses) +
                      ",\"missingGlyphTotal\":" + std::to_string(st.missingTotal) +
                      ",\"missingCodepoints\":[";
    const size_t limit = std::min<size_t>(missing.size(), 16);
    for (size_t i = 0; i < limit; ++i) {
        if (i > 0) out += ",";
        char cpBuf[16];
        snprintf(cpBuf, sizeof(cpBuf), "U+%04X", missing[i].first);
        out += "{\"codepoint\":\"" + std::string(cpBuf) +
               "\",\"hits\":" + std::to_string(missing[i].second.hits) +
               ",\"primaryFamily\":\"" + missing[i].second.primaryFamily + "\"}";
    }
    out += "]}";
    return out;
}

} // namespace openfalcon
