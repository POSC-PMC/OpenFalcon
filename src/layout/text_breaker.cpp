// SPDX-License-Identifier: MIT
#include "openfalcon/text_breaker.h"

#include "openfalcon/dom_node.h"
#include "openfalcon/font_manager.h"
#include "openfalcon/richtext.h"

#include <linebreak.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <mutex>
#include <unordered_map>

namespace openfalcon {

namespace {

constexpr size_t kMaxTokenBytes = 24;
constexpr size_t kMaxTokenCacheEntries = 4096;
constexpr size_t kMaxBlockCacheEntries = 512;

std::once_flag g_unibreakInitFlag;
std::mutex g_textCacheMtx;
uint64_t g_cachedEpoch = 0;
std::string g_cachedFamily;
std::unordered_map<uint64_t, double> g_tokenAdvanceCache;
std::unordered_map<uint64_t, WrappedTextResult> g_wrappedBlockCache;

void ensureUnibreakInit() {
    std::call_once(g_unibreakInitFlag, []() { init_linebreak(); });
}

struct TextHash64 {
    uint64_t h = 14695981039346656037ULL;
    void addBytes(const void *p, size_t n) {
        const auto *b = static_cast<const uint8_t *>(p);
        for (size_t i = 0; i < n; ++i) {
            h ^= b[i];
            h *= 1099511628211ULL;
        }
    }
    void addInt(int32_t v) { addBytes(&v, sizeof(v)); }
    void addU64(uint64_t v) { addBytes(&v, sizeof(v)); }
    void addStr(std::string_view s) {
        int32_t len = static_cast<int32_t>(s.size());
        addInt(len);
        if (!s.empty()) addBytes(s.data(), s.size());
    }
};

uint64_t currentTextCacheEpoch() {
    return (fontManagerEpoch() << 32) ^ (layoutFontEpoch() & 0xFFFFFFFFULL);
}

void syncCacheEpochLocked(uint64_t curEpoch, std::string_view fam) {
    if (g_cachedEpoch != curEpoch || g_cachedFamily != fam) {
        g_tokenAdvanceCache.clear();
        g_wrappedBlockCache.clear();
        g_cachedEpoch = curEpoch;
        g_cachedFamily.assign(fam.data(), fam.size());
    }
}

size_t nextUtf8Step(std::string_view s, size_t pos) {
    if (pos >= s.size()) return s.size();
    unsigned char c = static_cast<unsigned char>(s[pos]);
    if (c < 0x80) return pos + 1;
    if ((c & 0xE0) == 0xC0) return std::min(s.size(), pos + 2);
    if ((c & 0xF0) == 0xE0) return std::min(s.size(), pos + 3);
    if ((c & 0xF8) == 0xF0) return std::min(s.size(), pos + 4);
    return pos + 1;
}

void popLastUtf8Char(std::string &s) {
    while (!s.empty() && (static_cast<unsigned char>(s.back()) & 0xC0) == 0x80) {
        s.pop_back();
    }
    if (!s.empty()) s.pop_back();
}

double heuristicTextWidth(std::string_view utf8, float fontSize) {
    double w = 0.0;
    for (size_t i = 0; i < utf8.size();) {
        size_t nxt = nextUtf8Step(utf8, i);
        w += (nxt - i > 1) ? static_cast<double>(fontSize) : (static_cast<double>(fontSize) * 0.56);
        i = nxt;
    }
    return w;
}

std::string_view trimTrailingAsciiSpaces(std::string_view sv) {
    while (!sv.empty() && (sv.back() == ' ' || sv.back() == '\t')) {
        sv.remove_suffix(1);
    }
    return sv;
}

std::string_view trimLeadingAsciiSpaces(std::string_view sv) {
    while (!sv.empty() && (sv.front() == ' ' || sv.front() == '\t')) {
        sv.remove_prefix(1);
    }
    return sv;
}

double measureUncached(cairo_t *cr, std::string_view utf8, float fontSize, int fontWeight, bool fontItalic) {
    if (utf8.empty()) return 0.0;
    if (!cr) return heuristicTextWidth(utf8, fontSize);
    std::string tmp(utf8);
    return measureCairoTextWithFallback(cr, tmp.c_str(), fontSize, fontWeight, fontItalic);
}

uint64_t makeTokenKey(std::string_view utf8, float fontSize, int fontWeight, bool fontItalic, bool hasCr) {
    TextHash64 kh;
    kh.addInt(static_cast<int32_t>(std::lround(fontSize * 4.0f)));
    kh.addInt(fontWeight >= 600 ? 1 : 0);
    kh.addInt(fontItalic ? 1 : 0);
    kh.addInt(hasCr ? 1 : 0);
    kh.addStr(utf8);
    return kh.h;
}

double measureTokenCached(cairo_t *cr, std::string_view utf8, float fontSize, int fontWeight, bool fontItalic,
                          uint64_t curEpoch, std::string_view fam) {
    if (utf8.empty()) return 0.0;
    if (!cr) return heuristicTextWidth(utf8, fontSize);
    if (utf8.size() > kMaxTokenBytes) {
        return measureUncached(cr, utf8, fontSize, fontWeight, fontItalic);
    }
    const uint64_t key = makeTokenKey(utf8, fontSize, fontWeight, fontItalic, true);
    {
        std::lock_guard<std::mutex> lk(g_textCacheMtx);
        syncCacheEpochLocked(curEpoch, fam);
        if (auto it = g_tokenAdvanceCache.find(key); it != g_tokenAdvanceCache.end()) {
            return it->second;
        }
    }
    const double adv = measureUncached(cr, utf8, fontSize, fontWeight, fontItalic);
    {
        std::lock_guard<std::mutex> lk(g_textCacheMtx);
        syncCacheEpochLocked(curEpoch, fam);
        if (g_tokenAdvanceCache.size() >= kMaxTokenCacheEntries) {
            for (auto it = g_tokenAdvanceCache.begin(); it != g_tokenAdvanceCache.end(); ) {
                if ((it->first & 1ULL) == 0ULL) it = g_tokenAdvanceCache.erase(it);
                else ++it;
            }
        }
        g_tokenAdvanceCache.emplace(key, adv);
    }
    return adv;
}

} // namespace

double measureCachedTextAdvance(cairo_t *cr,
                                std::string_view utf8,
                                float fontSize,
                                int fontWeight,
                                bool fontItalic) {
    if (utf8.empty()) return 0.0;
    if (!cr) return heuristicTextWidth(utf8, fontSize);
    const char *uiFam = defaultUiFontFamily();
    return measureTokenCached(cr, utf8, fontSize, fontWeight, fontItalic,
                              currentTextCacheEpoch(), uiFam ? uiFam : "");
}

std::vector<size_t> computeUax14BreakOffsets(std::string_view para,
                                             std::vector<char> *outBrks) {
    std::vector<size_t> ends;
    if (para.empty()) {
        if (outBrks) outBrks->clear();
        return ends;
    }
    ensureUnibreakInit();
    std::vector<char> localBrks;
    std::vector<char> &brks = outBrks ? *outBrks : localBrks;
    brks.assign(para.size(), LINEBREAK_NOBREAK);
    set_linebreaks_utf8(reinterpret_cast<const utf8_t *>(para.data()),
                        para.size(), "", brks.data());
    for (size_t i = 0; i < para.size(); ++i) {
        if (brks[i] == LINEBREAK_ALLOWBREAK || brks[i] == LINEBREAK_MUSTBREAK) {
            ends.push_back(i + 1);
        }
    }
    if (ends.empty() || ends.back() != para.size()) {
        ends.push_back(para.size());
    }
    return ends;
}

WrappedTextResult wrapPlainText(cairo_t *cr,
                                std::string_view utf8,
                                float maxWidth,
                                float fontSize,
                                int fontWeight,
                                bool fontItalic,
                                int maxLines,
                                bool addEllipsis) {
    WrappedTextResult out;
    if (utf8.empty()) {
        return out;
    }

    const bool constrained = !std::isnan(maxWidth) && maxWidth > 1.0f;
    const uint64_t curEpoch = currentTextCacheEpoch();
    const char *uiFamRaw = defaultUiFontFamily();
    const std::string_view fam(uiFamRaw ? uiFamRaw : "");

    TextHash64 bkh;
    bkh.addU64(curEpoch);
    bkh.addStr(fam);
    bkh.addInt(constrained ? static_cast<int32_t>(std::lround(maxWidth * 4.0f)) : -1);
    bkh.addInt(static_cast<int32_t>(std::lround(fontSize * 4.0f)));
    bkh.addInt(fontWeight >= 600 ? 1 : 0);
    bkh.addInt(fontItalic ? 1 : 0);
    bkh.addInt(maxLines);
    bkh.addInt(addEllipsis ? 1 : 0);
    bkh.addInt(cr ? 1 : 0);
    bkh.addStr(utf8);

    {
        std::lock_guard<std::mutex> lk(g_textCacheMtx);
        syncCacheEpochLocked(curEpoch, fam);
        if (auto it = g_wrappedBlockCache.find(bkh.h); it != g_wrappedBlockCache.end()) {
            return it->second;
        }
    }

    auto measurePart = [&](std::string_view sv) -> double {
        return measureTokenCached(cr, sv, fontSize, fontWeight, fontItalic, curEpoch, fam);
    };

    auto pushLine = [&](std::string &&lnText, float lnW) {
        out.maxLineWidth = std::max(out.maxLineWidth, lnW);
        out.lines.push_back(WrappedTextLine{std::move(lnText), lnW});
    };

    std::vector<char> brks;
    size_t lineStart = 0;
    while (lineStart <= utf8.size()) {
        size_t nl = utf8.find('\n', lineStart);
        std::string_view para = (nl == std::string_view::npos)
                                    ? utf8.substr(lineStart)
                                    : utf8.substr(lineStart, nl - lineStart);
        const bool hasMoreParas = (nl != std::string_view::npos);

        if (para.empty()) {
            pushLine(std::string(), 0.0f);
            if (maxLines > 0 && static_cast<int>(out.lines.size()) >= maxLines) {
                if (hasMoreParas) out.truncated = true;
                break;
            }
        } else if (!constrained) {
            float fullW = static_cast<float>(measurePart(para));
            pushLine(std::string(para), fullW);
            if (maxLines > 0 && static_cast<int>(out.lines.size()) >= maxLines) {
                if (hasMoreParas) out.truncated = true;
                break;
            }
        } else {
            double fullParaW = measurePart(para);
            if (fullParaW <= static_cast<double>(maxWidth) + 1.5) {
                pushLine(std::string(para), static_cast<float>(fullParaW));
                if (maxLines > 0 && static_cast<int>(out.lines.size()) >= maxLines) {
                    if (hasMoreParas) out.truncated = true;
                    break;
                }
            } else {
                const std::vector<size_t> unitEnds = computeUax14BreakOffsets(para, &brks);
                std::string curLine;
                double curLineW = 0.0;
                size_t unitStart = 0;
                bool paraTruncated = false;

                auto flushCurrentLine = [&](bool moreComing) -> bool {
                    // Trim trailing ASCII spaces from wrapped lines for clean alignment
                    while (!curLine.empty() && (curLine.back() == ' ' || curLine.back() == '\t')) {
                        curLine.pop_back();
                    }
                    float finalW = curLine.empty() ? 0.0f : static_cast<float>(measurePart(curLine));
                    pushLine(std::move(curLine), finalW);
                    curLine.clear();
                    curLineW = 0.0;
                    if (maxLines > 0 && static_cast<int>(out.lines.size()) >= maxLines) {
                        if (moreComing) {
                            paraTruncated = true;
                            out.truncated = true;
                        }
                        return false;
                    }
                    return true;
                };

                for (size_t u = 0; u < unitEnds.size() && !paraTruncated; ++u) {
                    const size_t unitEnd = unitEnds[u];
                    std::string_view unit = para.substr(unitStart, unitEnd - unitStart);
                    unitStart = unitEnd;
                    if (unit.empty()) continue;

                    const bool isLastUnit = (u + 1 == unitEnds.size());
                    const bool moreAfterUnit = !isLastUnit || hasMoreParas;

                    if (curLine.empty()) {
                        unit = trimLeadingAsciiSpaces(unit);
                        if (unit.empty()) continue;
                    }

                    const std::string_view fitUnit = trimTrailingAsciiSpaces(unit);
                    const double unitFitW = measurePart(fitUnit);
                    const double limitW = static_cast<double>(maxWidth) + 1.5;

                    if (!curLine.empty() && curLineW + unitFitW > limitW) {
                        if (!flushCurrentLine(true)) break;
                        unit = trimLeadingAsciiSpaces(unit);
                        if (unit.empty()) continue;
                    }

                    const std::string_view curFitUnit = trimTrailingAsciiSpaces(unit);
                    const double curUnitFitW = measurePart(curFitUnit);
                    if (curLine.empty() && curUnitFitW > limitW) {
                        // Emergency codepoint-level split for oversized unbroken token (e.g. URL)
                        size_t pos = 0;
                        while (pos < unit.size() && !paraTruncated) {
                            size_t cpEnd = nextUtf8Step(unit, pos);
                            std::string_view cp = unit.substr(pos, cpEnd - pos);
                            double cpW = measurePart(cp);
                            if (!curLine.empty() && curLineW + cpW > limitW) {
                                if (!flushCurrentLine(true)) break;
                                if (cp == " " || cp == "\t") {
                                    pos = cpEnd;
                                    continue;
                                }
                            }
                            curLine.append(cp);
                            curLineW += cpW;
                            pos = cpEnd;
                        }
                        if (!paraTruncated && !curLine.empty()) {
                            curLineW = measurePart(curLine);
                        }
                    } else {
                        curLine.append(unit);
                        // Recompute accurately once per appended unit only if it's small, else accumulate
                        if (curLine.size() <= kMaxTokenBytes) {
                            curLineW = measurePart(curLine);
                        } else {
                            curLineW += measurePart(unit);
                        }
                    }

                    if (!paraTruncated && isLastUnit && !curLine.empty()) {
                        if (!flushCurrentLine(moreAfterUnit)) break;
                    }
                }

                if (!paraTruncated && !curLine.empty()) {
                    flushCurrentLine(hasMoreParas);
                }
                if (paraTruncated) break;
            }
        }

        if (maxLines > 0 && static_cast<int>(out.lines.size()) >= maxLines) {
            if (hasMoreParas) out.truncated = true;
            break;
        }
        if (!hasMoreParas) break;
        lineStart = nl + 1;
    }

    if (out.truncated && addEllipsis && !out.lines.empty() && !out.lines.back().text.empty()) {
        std::string &last = out.lines.back().text;
        popLastUtf8Char(last);
        last += "…";
        float newW = static_cast<float>(measurePart(last));
        out.lines.back().width = newW;
        out.maxLineWidth = 0.0f;
        for (const auto &ln : out.lines) {
            out.maxLineWidth = std::max(out.maxLineWidth, ln.width);
        }
    }

    out.totalLines = static_cast<int>(out.lines.size());

    {
        std::lock_guard<std::mutex> lk(g_textCacheMtx);
        syncCacheEpochLocked(curEpoch, fam);
        if (g_wrappedBlockCache.size() >= kMaxBlockCacheEntries) {
            for (auto it = g_wrappedBlockCache.begin(); it != g_wrappedBlockCache.end(); ) {
                if ((it->first & 1ULL) == 0ULL) it = g_wrappedBlockCache.erase(it);
                else ++it;
            }
        }
        g_wrappedBlockCache.emplace(bkh.h, out);
    }

    return out;
}

} // namespace openfalcon
