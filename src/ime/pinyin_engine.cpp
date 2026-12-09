// SPDX-License-Identifier: MIT
#include "openfalcon/ime/pinyin_engine.h"

#include "pinyinime.h"
#include "spellingtrie.h"
#include "utf16char.h"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <sys/stat.h>
#include <unistd.h>
#include <unordered_set>

extern "C" {
extern const unsigned char of_pinyin_dict_aligned_start[];
extern const unsigned char of_pinyin_dict_aligned_end[];
}

namespace openfalcon {
namespace ime {

namespace {

std::string utf16ToUtf8(const ime_pinyin::char16 *buf, size_t maxLen) {
    std::string out;
    if (!buf) return out;
    for (size_t i = 0; i < maxLen && buf[i] != 0; ++i) {
        uint32_t cp = buf[i];
        // Handle surrogate pairs safely if present
        if (cp >= 0xD800 && cp <= 0xDBFF && (i + 1) < maxLen &&
            buf[i + 1] >= 0xDC00 && buf[i + 1] <= 0xDFFF) {
            uint32_t lo = buf[++i];
            cp = 0x10000 + (((cp - 0xD800) << 10) | (lo - 0xDC00));
        }
        if (cp < 0x80) {
            out.push_back(static_cast<char>(cp));
        } else if (cp < 0x800) {
            out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        } else if (cp < 0x10000) {
            out.push_back(static_cast<char>(0xE0 | (cp >> 12)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        } else {
            out.push_back(static_cast<char>(0xF0 | (cp >> 18)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        }
    }
    return out;
}

std::vector<ime_pinyin::char16> utf8ToUtf16(const std::string &s) {
    std::vector<ime_pinyin::char16> out;
    size_t i = 0;
    while (i < s.size()) {
        uint8_t c = static_cast<uint8_t>(s[i]);
        uint32_t cp = 0;
        size_t adv = 1;
        if (c < 0x80) {
            cp = c;
        } else if ((c & 0xE0) == 0xC0 && i + 1 < s.size()) {
            cp = ((c & 0x1F) << 6) | (static_cast<uint8_t>(s[i + 1]) & 0x3F);
            adv = 2;
        } else if ((c & 0xF0) == 0xE0 && i + 2 < s.size()) {
            cp = ((c & 0x0F) << 12) |
                 ((static_cast<uint8_t>(s[i + 1]) & 0x3F) << 6) |
                 (static_cast<uint8_t>(s[i + 2]) & 0x3F);
            adv = 3;
        } else if ((c & 0xF8) == 0xF0 && i + 3 < s.size()) {
            cp = ((c & 0x07) << 18) |
                 ((static_cast<uint8_t>(s[i + 1]) & 0x3F) << 12) |
                 ((static_cast<uint8_t>(s[i + 2]) & 0x3F) << 6) |
                 (static_cast<uint8_t>(s[i + 3]) & 0x3F);
            adv = 4;
        } else {
            cp = '?';
        }
        i += adv;
        if (cp <= 0xFFFF) {
            out.push_back(static_cast<ime_pinyin::char16>(cp));
        } else {
            cp -= 0x10000;
            out.push_back(static_cast<ime_pinyin::char16>(0xD800 + (cp >> 10)));
            out.push_back(static_cast<ime_pinyin::char16>(0xDC00 + (cp & 0x3FF)));
        }
    }
    out.push_back(0);
    return out;
}

std::string utf8SliceCodepoints(const std::string &s, size_t startCp, size_t countCp) {
    size_t i = 0;
    size_t cp = 0;
    size_t startByte = s.size();
    size_t endByte = s.size();
    while (i <= s.size()) {
        if (cp == startCp && startByte == s.size()) startByte = i;
        if (cp == startCp + countCp) {
            endByte = i;
            break;
        }
        if (i >= s.size()) break;
        unsigned char c = static_cast<unsigned char>(s[i]);
        if (c < 0x80) i += 1;
        else if ((c & 0xE0) == 0xC0) i += 2;
        else if ((c & 0xF0) == 0xE0) i += 3;
        else if ((c & 0xF8) == 0xF0) i += 4;
        else i += 1;
        ++cp;
    }
    if (startByte >= s.size()) return {};
    return s.substr(startByte, std::min(endByte, s.size()) - startByte);
}

size_t utf8CodepointCount(const std::string &s) {
    size_t cnt = 0;
    for (unsigned char c : s) {
        if ((c & 0xC0) != 0x80) ++cnt;
    }
    return cnt;
}

bool isCjkCodepoint(uint32_t cp) {
    return (cp >= 0x4E00 && cp <= 0x9FFF) ||
           (cp >= 0x3400 && cp <= 0x4DBF);
}

void ensureParentDirExists(const std::string &filePath) {
    size_t slash = filePath.rfind('/');
    if (slash == std::string::npos || slash == 0) return;
    std::string dir = filePath.substr(0, slash);
    std::string cur;
    size_t pos = 0;
    if (dir[0] == '/') {
        cur = "/";
        pos = 1;
    }
    while (pos <= dir.size()) {
        size_t next = dir.find('/', pos);
        std::string part = (next == std::string::npos) ? dir.substr(pos) : dir.substr(pos, next - pos);
        if (!part.empty()) {
            if (cur.size() > 1 || cur != "/") cur += "/";
            cur += part;
            mkdir(cur.c_str(), 0755);
        }
        if (next == std::string::npos) break;
        pos = next + 1;
    }
}

std::string buildSegmentedDisplay(const char *pys, size_t decodedLen,
                                  const ime_pinyin::uint16 *splStart, size_t splCount,
                                  size_t fixedSplCount) {
    if (!pys || decodedLen == 0) return {};
    if (!splStart || splCount == 0) {
        return std::string(pys, decodedLen);
    }
    std::string out;
    size_t startSpl = std::min(fixedSplCount, splCount);
    for (size_t i = startSpl; i < splCount; ++i) {
        size_t b = splStart[i];
        size_t e = splStart[i + 1];
        if (b >= decodedLen) break;
        e = std::min(e, decodedLen);
        if (e <= b) continue;
        std::string seg;
        for (size_t k = b; k < e; ++k) {
            if (pys[k] != '\'') seg.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(pys[k]))));
        }
        if (!seg.empty()) {
            if (!out.empty()) out.push_back('\'');
            out += seg;
        }
    }
    size_t tailStart = std::min(static_cast<size_t>(splStart[splCount]), decodedLen);
    if (tailStart < decodedLen) {
        std::string tail;
        for (size_t k = tailStart; k < decodedLen; ++k) {
            if (pys[k] != '\'') tail.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(pys[k]))));
        }
        if (!tail.empty()) {
            if (!out.empty()) out.push_back('\'');
            out += tail;
        }
    }
    return out;
}

} // namespace

PinyinEngine &PinyinEngine::instance() {
    static PinyinEngine inst;
    return inst;
}

PinyinEngine::~PinyinEngine() {
    if (mInitialized) {
        ime_pinyin::im_close_decoder();
        mInitialized = false;
    }
}

char PinyinEngine::letterToT9Digit(char ch) {
    char c = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    if (c >= 'a' && c <= 'c') return '2';
    if (c >= 'd' && c <= 'f') return '3';
    if (c >= 'g' && c <= 'i') return '4';
    if (c >= 'j' && c <= 'l') return '5';
    if (c >= 'm' && c <= 'o') return '6';
    if (c >= 'p' && c <= 's') return '7';
    if (c >= 't' && c <= 'v') return '8';
    if (c >= 'w' && c <= 'z') return '9';
    return '\0';
}

std::string PinyinEngine::stringToT9Digits(const std::string &s) {
    std::string out;
    out.reserve(s.size());
    for (char ch : s) {
        char d = letterToT9Digit(ch);
        if (d) out.push_back(d);
    }
    return out;
}

bool PinyinEngine::ensureInitialized() {
    if (mInitialized) return true;
    if (mInitAttempted) return false;
    mInitAttempted = true;

    bool ok = false;
    for (const char *extPath : {
             "/userdisk/openfalcon/dict_pinyin.dat",
             "/etc/openfalcon/dict_pinyin.dat"}) {
        if (access(extPath, R_OK) == 0) {
            if (ime_pinyin::im_open_decoder(extPath, "")) {
                ok = true;
                break;
            }
        }
    }
    if (!ok) {
        const size_t blobLen = static_cast<size_t>(of_pinyin_dict_aligned_end - of_pinyin_dict_aligned_start);
        ok = ime_pinyin::im_open_decoder_rodata(of_pinyin_dict_aligned_start, blobLen, "");
    }
    if (!ok) {
        fprintf(stderr, "[OpenFalcon IME] Failed to initialize googlepinyin decoder\n");
        return false;
    }

    ime_pinyin::im_enable_shm_as_szm(true);
    ime_pinyin::im_enable_ym_as_szm(true);
    ime_pinyin::im_set_max_lens(36, 24);

    buildSyllableTables();
    loadUserBoostFile();
    mInitialized = true;
    return true;
}

void PinyinEngine::buildSyllableTables() {
    mSyllables.clear();
    mSyllableSet.clear();
    mT9ExactMap.clear();
    mT9PrefixMap.clear();

    ime_pinyin::SpellingTrie &trie = ime_pinyin::SpellingTrie::get_instance();
    const size_t splNum = trie.get_spelling_num();
    mSyllables.reserve(splNum);

    for (size_t i = 0; i < splNum; ++i) {
        const ime_pinyin::uint16 splid = static_cast<ime_pinyin::uint16>(ime_pinyin::kFullSplIdStart + i);
        const char *raw = trie.get_spelling_str(splid);
        if (!raw || !raw[0]) continue;
        std::string lower;
        for (const char *p = raw; *p; ++p) {
            lower.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(*p))));
        }
        SyllableEntry e;
        e.text = lower;
        e.digits = stringToT9Digits(lower);
        e.score = trie.get_spelling_score(splid);
        if (e.digits.empty()) continue;

        size_t idx = mSyllables.size();
        mSyllables.push_back(e);
        mSyllableSet.insert(lower);
        mT9ExactMap[e.digits].push_back(idx);
        for (size_t len = 1; len <= e.digits.size(); ++len) {
            mT9PrefixMap[e.digits.substr(0, len)].push_back(idx);
        }
    }

    auto cmpIdx = [&](size_t a, size_t b) {
        if (mSyllables[a].score != mSyllables[b].score) {
            return mSyllables[a].score < mSyllables[b].score;
        }
        if (mSyllables[a].text.size() != mSyllables[b].text.size()) {
            return mSyllables[a].text.size() < mSyllables[b].text.size();
        }
        return mSyllables[a].text < mSyllables[b].text;
    };
    for (auto &kv : mT9ExactMap) {
        std::sort(kv.second.begin(), kv.second.end(), cmpIdx);
    }
    for (auto &kv : mT9PrefixMap) {
        std::sort(kv.second.begin(), kv.second.end(), cmpIdx);
    }
}

bool PinyinEngine::isValidSyllable(const std::string &lowerSyl) const {
    return mSyllableSet.find(lowerSyl) != mSyllableSet.end();
}

std::string PinyinEngine::expandXiaoheShuangpin(const std::string &rawInput) const {
    std::string out;
    std::string clean;
    for (char ch : rawInput) {
        char c = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
        if ((c >= 'a' && c <= 'z') || c == '\'') clean.push_back(c);
    }

    auto resolveInitial = [](char c) -> std::string {
        if (c == 'v') return "zh";
        if (c == 'i') return "ch";
        if (c == 'u') return "sh";
        return std::string(1, c);
    };

    auto resolveZeroInitialPair = [this](char a, char b) -> std::string {
        if (a == 'a') {
            if (b == 'a') return "a";
            if (b == 'i') return "ai";
            if (b == 'n') return "an";
            if (b == 'h') return "ang";
            if (b == 'o') return "ao";
        } else if (a == 'e') {
            if (b == 'e') return "e";
            if (b == 'i') return "ei";
            if (b == 'n') return "en";
            if (b == 'g') return "eng";
            if (b == 'r') return "er";
        } else if (a == 'o') {
            if (b == 'o') return "o";
            if (b == 'u') return "ou";
        }
        std::string direct;
        direct.push_back(a);
        direct.push_back(b);
        if (mSyllableSet.count(direct)) return direct;
        return {};
    };

    auto resolveFinalCandidates = [](char c) -> std::vector<const char *> {
        switch (c) {
            case 'a': return {"a"};
            case 'o': return {"uo", "o"};
            case 'e': return {"e"};
            case 'i': return {"i"};
            case 'u': return {"u"};
            case 'v': return {"ui", "v"};
            case 'q': return {"iu"};
            case 'w': return {"ei"};
            case 'r': return {"uan", "er"};
            case 't': return {"ue", "ve"};
            case 'y': return {"un"};
            case 'p': return {"ie"};
            case 's': return {"iong", "ong"};
            case 'd': return {"ai"};
            case 'f': return {"en"};
            case 'g': return {"eng"};
            case 'h': return {"ang"};
            case 'j': return {"an"};
            case 'k': return {"uai", "ing"};
            case 'l': return {"iang", "uang"};
            case 'z': return {"ou"};
            case 'x': return {"ia", "ua"};
            case 'c': return {"ao"};
            case 'b': return {"in"};
            case 'n': return {"iao"};
            case 'm': return {"ian"};
            default: return {};
        }
    };

    size_t i = 0;
    while (i < clean.size()) {
        char c1 = clean[i];
        if (c1 == '\'') {
            ++i;
            continue;
        }
        if (i + 1 >= clean.size() || clean[i + 1] == '\'') {
            if (!out.empty()) out.push_back('\'');
            out += resolveInitial(c1);
            ++i;
            continue;
        }
        char c2 = clean[i + 1];
        std::string syl;
        if (c1 == 'a' || c1 == 'e' || c1 == 'o') {
            syl = resolveZeroInitialPair(c1, c2);
        } else {
            std::string init = resolveInitial(c1);
            for (const char *fin : resolveFinalCandidates(c2)) {
                std::string cand = init + fin;
                if (mSyllableSet.count(cand)) {
                    syl = cand;
                    break;
                }
            }
        }
        if (syl.empty()) {
            // Fallback: keep raw characters so user sees something rather than silent drop
            syl.push_back(c1);
            syl.push_back(c2);
        }
        if (!out.empty()) out.push_back('\'');
        out += syl;
        i += 2;
    }
    return out;
}

uint32_t PinyinEngine::validNextLettersMask(const std::string &rawInput, bool shuangpin) const {
    if (!mInitialized) return 0x03FFFFFFu;
    if (shuangpin) {
        // In Xiaohe Shuangpin, at pair start almost all keys are valid initials;
        // at 2nd key, highlight valid finals for current initial.
        size_t cnt = 0;
        char lastC = 0;
        for (char ch : rawInput) {
            char c = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
            if (c == '\'') {
                cnt = 0;
                lastC = 0;
            } else if (c >= 'a' && c <= 'z') {
                ++cnt;
                lastC = c;
            }
        }
        if ((cnt & 1u) == 0 || lastC == 0) {
            return 0x03FFFFFFu;
        }
        uint32_t mask = 0;
        for (char c2 = 'a'; c2 <= 'z'; ++c2) {
            std::string pair;
            pair.push_back(lastC);
            pair.push_back(c2);
            std::string exp = expandXiaoheShuangpin(pair);
            if (mSyllableSet.count(exp)) {
                mask |= (1u << (c2 - 'a'));
            }
        }
        return mask ? mask : 0x03FFFFFFu;
    }

    // Extract trailing active segment after last separator or match tail
    std::string clean;
    for (char ch : rawInput) {
        char c = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
        if ((c >= 'a' && c <= 'z') || c == '\'') clean.push_back(c);
    }
    if (clean.empty() || clean.back() == '\'') {
        // Initial letters: everything except i, u, v (which don't start Quanpin syllables)
        uint32_t mask = 0x03FFFFFFu;
        mask &= ~(1u << ('i' - 'a'));
        mask &= ~(1u << ('u' - 'a'));
        mask &= ~(1u << ('v' - 'a'));
        return mask;
    }
    size_t lastSep = clean.rfind('\'');
    std::string seg = (lastSep == std::string::npos) ? clean : clean.substr(lastSep + 1);
    // Try suffixes of seg up to length 6
    uint32_t mask = 0;
    for (size_t start = seg.size() > 6 ? seg.size() - 6 : 0; start < seg.size(); ++start) {
        std::string sub = seg.substr(start);
        for (const auto &s : mSyllables) {
            if (s.text.size() > sub.size() && s.text.compare(0, sub.size(), sub) == 0) {
                char nextC = s.text[sub.size()];
                if (nextC >= 'a' && nextC <= 'z') {
                    mask |= (1u << (nextC - 'a'));
                }
            }
        }
    }
    // New syllable can also start right after a complete syllable
    for (size_t start = seg.size() > 6 ? seg.size() - 6 : 0; start < seg.size(); ++start) {
        if (mSyllableSet.count(seg.substr(start))) {
            uint32_t initMask = 0x03FFFFFFu;
            initMask &= ~(1u << ('i' - 'a'));
            initMask &= ~(1u << ('u' - 'a'));
            initMask &= ~(1u << ('v' - 'a'));
            mask |= initMask;
            break;
        }
    }
    return mask ? mask : 0x03FFFFFFu;
}

Search26Result PinyinEngine::search26(const std::string &rawInput, bool shuangpin,
                                      size_t maxCandidates) {
    Search26Result res;
    if (!ensureInitialized() || rawInput.empty()) return res;

    std::string query = shuangpin ? expandXiaoheShuangpin(rawInput) : rawInput;
    // Sanitize: googlepinyin accepts A-Z / a-z and '\''
    std::string sanitized;
    sanitized.reserve(query.size());
    for (char ch : query) {
        char c = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
        if (c >= 'a' && c <= 'z') {
            sanitized.push_back(c);
        } else if (c == '\'' && !sanitized.empty() && sanitized.back() != '\'') {
            sanitized.push_back('\'');
        }
    }
    if (!shuangpin) {
        // Normalize nve/lve -> nue/lue to match AOSP dict_pinyin.dat spelling table
        for (size_t i = 0; i + 2 < sanitized.size(); ++i) {
            if ((sanitized[i] == 'n' || sanitized[i] == 'l') &&
                sanitized[i + 1] == 'v' && sanitized[i + 2] == 'e') {
                sanitized[i + 1] = 'u';
            }
        }
    }
    if (sanitized.empty()) return res;

    ime_pinyin::im_reset_search();
    size_t candNum = ime_pinyin::im_search(sanitized.c_str(), sanitized.size());

    size_t decodedLen = 0;
    const char *pys = ime_pinyin::im_get_sps_str(&decodedLen);
    const ime_pinyin::uint16 *splStart = nullptr;
    size_t splCount = ime_pinyin::im_get_spl_start_pos(splStart);
    size_t fixedSpls = ime_pinyin::im_get_fixed_len();

    res.splCount = splCount;
    res.fixedSplCount = fixedSpls;
    res.displayPinyin = buildSegmentedDisplay(pys, decodedLen, splStart, splCount, fixedSpls);
    if (res.displayPinyin.empty()) {
        res.displayPinyin = sanitized;
    }

    ime_pinyin::char16 buf[64];
    std::unordered_set<std::string> seen;
    size_t limit = std::min<size_t>(candNum, std::max<size_t>(maxCandidates, 1));
    for (size_t i = 0; i < limit; ++i) {
        if (!ime_pinyin::im_get_candidate(i, buf, 63)) continue;
        std::string utf8 = utf16ToUtf8(buf, 63);
        if (utf8.empty()) continue;
        if (i == 0 && fixedSpls > 0) {
            res.fixedPrefix = utf8SliceCodepoints(utf8, 0, fixedSpls);
            std::string tailUtf8 = utf8SliceCodepoints(utf8, fixedSpls, utf8CodepointCount(utf8));
            if (!tailUtf8.empty() && seen.insert(tailUtf8).second) {
                PinyinCandidate c;
                c.text = tailUtf8;
                c.engineIndex = 0;
                c.isFullMatch = true;
                res.candidates.push_back(std::move(c));
            }
            continue;
        }
        if (seen.insert(utf8).second) {
            PinyinCandidate c;
            c.text = utf8;
            c.engineIndex = static_cast<int>(i);
            c.isFullMatch = (i == 0);
            res.candidates.push_back(std::move(c));
        }
    }

    std::string boostKey = shuangpin ? res.displayPinyin : sanitized;
    applyUserBoost(boostKey, res.candidates, /*preserveSlotZeroSentence=*/(splCount > 1));
    return res;
}

bool PinyinEngine::choose26(size_t candEngineIndex, const std::string &chosenText,
                            const std::string &boostKey, bool shuangpin,
                            std::string &outCommittedUtf8, Search26Result &outRemaining) {
    outCommittedUtf8.clear();
    outRemaining = Search26Result{};
    if (!ensureInitialized()) return true;

    size_t candNum = ime_pinyin::im_choose(candEngineIndex);
    size_t decodedLen = 0;
    const char *pys = ime_pinyin::im_get_sps_str(&decodedLen);
    const ime_pinyin::uint16 *splStart = nullptr;
    size_t splCount = ime_pinyin::im_get_spl_start_pos(splStart);
    size_t fixedSpls = ime_pinyin::im_get_fixed_len();

    ime_pinyin::char16 buf[64];
    std::string cand0Utf8;
    if (candNum > 0 && ime_pinyin::im_get_candidate(0, buf, 63)) {
        cand0Utf8 = utf16ToUtf8(buf, 63);
    }

    if (!chosenText.empty() && !boostKey.empty()) {
        recordUserChoice(boostKey, chosenText);
    }

    // All syllables fixed (or no unfixed syllables left) -> commit whole sentence
    if (splCount == 0 || fixedSpls >= splCount) {
        outCommittedUtf8 = !cand0Utf8.empty() ? cand0Utf8 : chosenText;
        ime_pinyin::im_reset_search();
        return true;
    }

    // Partial selection: keep remaining unfixed candidates
    outRemaining.splCount = splCount;
    outRemaining.fixedSplCount = fixedSpls;
    outRemaining.fixedPrefix = utf8SliceCodepoints(cand0Utf8, 0, fixedSpls);
    outRemaining.displayPinyin = buildSegmentedDisplay(pys, decodedLen, splStart, splCount, fixedSpls);

    std::unordered_set<std::string> seen;
    size_t limit = std::min<size_t>(candNum, 64);
    for (size_t i = 0; i < limit; ++i) {
        if (!ime_pinyin::im_get_candidate(i, buf, 63)) continue;
        std::string utf8 = utf16ToUtf8(buf, 63);
        if (utf8.empty()) continue;
        if (i == 0) {
            std::string tail = utf8SliceCodepoints(utf8, fixedSpls, utf8CodepointCount(utf8));
            if (!tail.empty() && seen.insert(tail).second) {
                PinyinCandidate c;
                c.text = tail;
                c.engineIndex = 0;
                c.isFullMatch = true;
                outRemaining.candidates.push_back(std::move(c));
            }
        } else if (seen.insert(utf8).second) {
            PinyinCandidate c;
            c.text = utf8;
            c.engineIndex = static_cast<int>(i);
            c.isFullMatch = false;
            outRemaining.candidates.push_back(std::move(c));
        }
    }
    if (!shuangpin && !outRemaining.displayPinyin.empty()) {
        applyUserBoost(outRemaining.displayPinyin, outRemaining.candidates,
                       /*preserveSlotZeroSentence=*/(splCount - fixedSpls > 1));
    }
    return false;
}

bool PinyinEngine::cancelLastChoice26(std::string &outRemainingDisplay, Search26Result &outResult,
                                      size_t maxCandidates) {
    outRemainingDisplay.clear();
    outResult = Search26Result{};
    if (!ensureInitialized()) return false;

    size_t prevFixed = ime_pinyin::im_get_fixed_len();
    if (prevFixed == 0) return false;

    size_t candNum = ime_pinyin::im_cancel_last_choice();
    size_t decodedLen = 0;
    const char *pys = ime_pinyin::im_get_sps_str(&decodedLen);
    const ime_pinyin::uint16 *splStart = nullptr;
    size_t splCount = ime_pinyin::im_get_spl_start_pos(splStart);
    size_t fixedSpls = ime_pinyin::im_get_fixed_len();

    outResult.splCount = splCount;
    outResult.fixedSplCount = fixedSpls;
    outResult.displayPinyin = buildSegmentedDisplay(pys, decodedLen, splStart, splCount, fixedSpls);
    outRemainingDisplay = outResult.displayPinyin;

    ime_pinyin::char16 buf[64];
    std::unordered_set<std::string> seen;
    size_t limit = std::min<size_t>(candNum, std::max<size_t>(maxCandidates, 1));
    for (size_t i = 0; i < limit; ++i) {
        if (!ime_pinyin::im_get_candidate(i, buf, 63)) continue;
        std::string utf8 = utf16ToUtf8(buf, 63);
        if (utf8.empty()) continue;
        if (i == 0 && fixedSpls > 0) {
            outResult.fixedPrefix = utf8SliceCodepoints(utf8, 0, fixedSpls);
            std::string tail = utf8SliceCodepoints(utf8, fixedSpls, utf8CodepointCount(utf8));
            if (!tail.empty() && seen.insert(tail).second) {
                PinyinCandidate c;
                c.text = tail;
                c.engineIndex = 0;
                c.isFullMatch = true;
                outResult.candidates.push_back(std::move(c));
            }
        } else if (seen.insert(utf8).second) {
            PinyinCandidate c;
            c.text = utf8;
            c.engineIndex = static_cast<int>(i);
            c.isFullMatch = (i == 0);
            outResult.candidates.push_back(std::move(c));
        }
    }
    return true;
}

void PinyinEngine::reset26() {
    if (mInitialized) {
        ime_pinyin::im_reset_search();
    }
}

SearchT9Result PinyinEngine::searchT9(const std::string &rawDigits,
                                      const std::string &lockedFirstSyllable,
                                      size_t maxCandidates) {
    SearchT9Result res;
    if (!ensureInitialized() || rawDigits.empty()) return res;

    // Strip non-T9 digits except explicit '\'' separators
    std::string digits;
    std::vector<int> segGroups; // digit counts between '\'' separators, or continuous
    digits.reserve(rawDigits.size());
    for (char ch : rawDigits) {
        if (ch >= '2' && ch <= '9') {
            digits.push_back(ch);
        } else if (ch == '\'' && !digits.empty()) {
            segGroups.push_back(static_cast<int>(digits.size()));
        }
    }
    if (digits.empty()) return res;

    std::string lockedLower;
    for (char ch : lockedFirstSyllable) {
        char c = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
        if (c >= 'a' && c <= 'z') lockedLower.push_back(c);
    }
    if (!lockedLower.empty() && !mSyllableSet.count(lockedLower)) {
        lockedLower.clear();
    }

    // Check locked prefix compatibility with digits
    std::string lockedDigits = stringToT9Digits(lockedLower);
    if (!lockedLower.empty() &&
        (digits.size() < lockedDigits.size() ||
         digits.compare(0, lockedDigits.size(), lockedDigits) != 0)) {
        lockedLower.clear();
        lockedDigits.clear();
    }

    // 1. Build syllable filters for the left column (from start of digits)
    {
        std::unordered_set<std::string> addedFilter;
        // Exact prefix syllables (length 1..min(6, digits.size())), longer first then frequency
        for (size_t len = std::min<size_t>(6, digits.size()); len >= 1; --len) {
            std::string sub = digits.substr(0, len);
            auto it = mT9ExactMap.find(sub);
            if (it == mT9ExactMap.end()) continue;
            for (size_t idx : it->second) {
                const auto &e = mSyllables[idx];
                if (addedFilter.insert(e.text).second) {
                    res.syllableFilters.push_back(
                        T9SyllableFilter{e.text, e.digits, e.score, true});
                }
            }
        }
        // Prefix-extending syllables when input <= 5 digits
        if (digits.size() <= 5) {
            auto pit = mT9PrefixMap.find(digits);
            if (pit != mT9PrefixMap.end()) {
                for (size_t idx : pit->second) {
                    if (res.syllableFilters.size() >= 18) break;
                    const auto &e = mSyllables[idx];
                    if (addedFilter.insert(e.text).second) {
                        res.syllableFilters.push_back(
                            T9SyllableFilter{e.text, e.digits, e.score, false});
                    }
                }
            }
        }
        std::sort(res.syllableFilters.begin(), res.syllableFilters.end(),
                  [&](const T9SyllableFilter &a, const T9SyllableFilter &b) {
                      if (!lockedLower.empty()) {
                          bool la = (a.syllable == lockedLower);
                          bool lb = (b.syllable == lockedLower);
                          if (la != lb) return la;
                      }
                      if (a.exactPrefix != b.exactPrefix) return a.exactPrefix;
                      // Prefer longer full syllable match, tempered by prior score
                      int sa = static_cast<int>(a.score) - static_cast<int>(a.digits.size()) * 14;
                      int sb = static_cast<int>(b.score) - static_cast<int>(b.digits.size()) * 14;
                      if (sa != sb) return sa < sb;
                      return a.syllable < b.syllable;
                  });
        if (res.syllableFilters.size() > 16) {
            res.syllableFilters.resize(16);
        }
    }

    // 2. Beam search segmentation of digits[startPos .. digits.size())
    struct BeamNode {
        size_t pos = 0;
        std::string query;
        std::vector<int> segDigitEnds; // cumulative digit count after each syllable
        float cost = 0.0f;
    };

    const size_t kBeamWidth = 6;
    std::vector<BeamNode> initialBeam;
    if (!lockedLower.empty()) {
        BeamNode root;
        root.pos = lockedDigits.size();
        root.query = lockedLower;
        root.segDigitEnds.push_back(static_cast<int>(lockedDigits.size()));
        root.cost = 0.0f;
        initialBeam.push_back(std::move(root));
    } else {
        initialBeam.push_back(BeamNode{});
    }

    const size_t N = digits.size();
    std::vector<std::vector<BeamNode>> dp(N + 1);
    if (!lockedLower.empty()) {
        dp[lockedDigits.size()] = std::move(initialBeam);
    } else {
        dp[0] = std::move(initialBeam);
    }

    std::unordered_set<int> barrierSet(segGroups.begin(), segGroups.end());
    auto crossesBarrier = [&](size_t fromPos, size_t toPos) {
        for (int b : barrierSet) {
            if (static_cast<size_t>(b) > fromPos && static_cast<size_t>(b) < toPos) return true;
        }
        return false;
    };

    std::vector<BeamNode> finishedPaths;
    const size_t startAt = lockedLower.empty() ? 0 : lockedDigits.size();
    for (size_t pos = startAt; pos < N; ++pos) {
        if (dp[pos].empty()) continue;
        std::sort(dp[pos].begin(), dp[pos].end(),
                  [](const BeamNode &a, const BeamNode &b) { return a.cost < b.cost; });
        if (dp[pos].size() > kBeamWidth) dp[pos].resize(kBeamWidth);

        bool matchedFullAtPos = false;
        size_t maxLen = std::min<size_t>(6, N - pos);
        for (size_t len = 1; len <= maxLen; ++len) {
            if (crossesBarrier(pos, pos + len)) break;
            std::string sub = digits.substr(pos, len);
            auto it = mT9ExactMap.find(sub);
            if (it != mT9ExactMap.end()) {
                matchedFullAtPos = true;
                size_t branchCap = std::min<size_t>(3, it->second.size());
                for (size_t bi = 0; bi < branchCap; ++bi) {
                    const auto &se = mSyllables[it->second[bi]];
                    for (const auto &bn : dp[pos]) {
                        BeamNode nxt = bn;
                        nxt.pos = pos + len;
                        if (!nxt.query.empty()) nxt.query.push_back('\'');
                        nxt.query += se.text;
                        nxt.segDigitEnds.push_back(static_cast<int>(nxt.pos));
                        // Reward longer exact syllables + high prior frequency
                        nxt.cost += static_cast<float>(se.score) * 0.08f -
                                    static_cast<float>(len) * 2.4f + 4.0f;
                        dp[pos + len].push_back(std::move(nxt));
                    }
                }
            }
        }

        // Handle incomplete trailing syllable prefix (at end of input or before barrier)
        auto pit = mT9PrefixMap.find(digits.substr(pos, std::min<size_t>(5, N - pos)));
        if (pit != mT9PrefixMap.end() && !crossesBarrier(pos, N) && (N - pos) <= 5) {
            size_t branchCap = std::min<size_t>(2, pit->second.size());
            for (size_t bi = 0; bi < branchCap; ++bi) {
                const auto &se = mSyllables[pit->second[bi]];
                if (se.digits.size() == (N - pos)) continue; // already added as exact
                for (const auto &bn : dp[pos]) {
                    BeamNode nxt = bn;
                    nxt.pos = N;
                    if (!nxt.query.empty()) nxt.query.push_back('\'');
                    nxt.query += se.text.substr(0, N - pos);
                    nxt.segDigitEnds.push_back(static_cast<int>(N));
                    nxt.cost += static_cast<float>(se.score) * 0.10f + 9.0f;
                    finishedPaths.push_back(std::move(nxt));
                }
            }
        }

        // Single-digit initial letter fallback if nothing extended from pos
        if (!matchedFullAtPos && dp[pos + 1].empty()) {
            char d = digits[pos];
            // Pick most frequent single-letter initial for this digit
            const char *rep = "a";
            if (d == '2') rep = "b";
            else if (d == '3') rep = "d";
            else if (d == '4') rep = "g";
            else if (d == '5') rep = "j";
            else if (d == '6') rep = "m";
            else if (d == '7') rep = "s";
            else if (d == '8') rep = "t";
            else if (d == '9') rep = "z";
            for (const auto &bn : dp[pos]) {
                BeamNode nxt = bn;
                nxt.pos = pos + 1;
                if (!nxt.query.empty()) nxt.query.push_back('\'');
                nxt.query += rep;
                nxt.segDigitEnds.push_back(static_cast<int>(nxt.pos));
                nxt.cost += 18.0f;
                dp[pos + 1].push_back(std::move(nxt));
            }
        }
    }

    for (auto &bn : dp[N]) {
        finishedPaths.push_back(std::move(bn));
    }
    std::sort(finishedPaths.begin(), finishedPaths.end(),
              [](const BeamNode &a, const BeamNode &b) { return a.cost < b.cost; });

    // Deduplicate query paths and keep top K
    std::vector<BeamNode> uniquePaths;
    std::unordered_set<std::string> seenQueries;
    for (auto &bn : finishedPaths) {
        if (bn.query.empty()) continue;
        if (seenQueries.insert(bn.query).second) {
            uniquePaths.push_back(std::move(bn));
            if (uniquePaths.size() >= kBeamWidth) break;
        }
    }

    if (uniquePaths.empty()) {
        return res;
    }

    // Reorder syllableFilters so the top path's first syllable sits at the top if unmarked
    if (lockedLower.empty() && !uniquePaths.empty()) {
        size_t sep = uniquePaths[0].query.find('\'');
        std::string firstSyl = (sep == std::string::npos)
                                   ? uniquePaths[0].query
                                   : uniquePaths[0].query.substr(0, sep);
        for (size_t i = 1; i < res.syllableFilters.size(); ++i) {
            if (res.syllableFilters[i].syllable == firstSyl) {
                auto item = res.syllableFilters[i];
                res.syllableFilters.erase(res.syllableFilters.begin() + static_cast<std::ptrdiff_t>(i));
                res.syllableFilters.insert(res.syllableFilters.begin(), std::move(item));
                break;
            }
        }
    }

    res.displayPinyin = uniquePaths[0].query;

    // 3. Query googlepinyin across the top beam paths
    std::unordered_set<std::string> seenCands;
    ime_pinyin::char16 buf[64];

    for (size_t pi = 0; pi < uniquePaths.size(); ++pi) {
        const BeamNode &path = uniquePaths[pi];
        ime_pinyin::im_reset_search();
        size_t candNum = ime_pinyin::im_search(path.query.c_str(), path.query.size());
        if (candNum == 0) continue;

        size_t perPathCap = (pi == 0) ? 24 : (pi == 1 ? 12 : 8);
        size_t limit = std::min<size_t>(candNum, perPathCap);
        for (size_t ci = 0; ci < limit; ++ci) {
            if (!ime_pinyin::im_get_candidate(ci, buf, 63)) continue;
            std::string utf8 = utf16ToUtf8(buf, 63);
            if (utf8.empty()) continue;
            size_t cpLen = utf8CodepointCount(utf8);
            int consumed = static_cast<int>(N);
            if (cpLen > 0 && cpLen <= path.segDigitEnds.size()) {
                consumed = path.segDigitEnds[cpLen - 1];
            }
            if (seenCands.insert(utf8).second) {
                PinyinCandidate c;
                c.text = std::move(utf8);
                c.matchedPinyin = path.query;
                c.consumedDigits = consumed;
                c.isFullMatch = (consumed == static_cast<int>(N));
                res.candidates.push_back(std::move(c));
                if (res.candidates.size() >= maxCandidates) break;
            }
        }
        if (res.candidates.size() >= maxCandidates) break;
    }

    std::string boostKey = lockedLower.empty() ? ("t9:" + digits) : ("t9:" + lockedLower + ":" + digits);
    applyUserBoost(boostKey, res.candidates, /*preserveSlotZeroSentence=*/false);
    if (!lockedLower.empty() && !res.candidates.empty()) {
        // Also prioritize candidates matching locked syllable length or user boost
        applyUserBoost(lockedLower, res.candidates, false);
    }
    return res;
}

std::vector<std::string> PinyinEngine::predictNext(const std::string &precedingUtf8,
                                                   size_t maxPredictions) {
    std::vector<std::string> out;
    if (!ensureInitialized() || precedingUtf8.empty()) return out;

    // Take last up to 4 CJK characters before cursor
    std::vector<uint32_t> cps;
    size_t i = 0;
    while (i < precedingUtf8.size()) {
        uint8_t c = static_cast<uint8_t>(precedingUtf8[i]);
        uint32_t cp = 0;
        size_t adv = 1;
        if (c < 0x80) {
            cp = c;
        } else if ((c & 0xE0) == 0xC0 && i + 1 < precedingUtf8.size()) {
            cp = ((c & 0x1F) << 6) | (static_cast<uint8_t>(precedingUtf8[i + 1]) & 0x3F);
            adv = 2;
        } else if ((c & 0xF0) == 0xE0 && i + 2 < precedingUtf8.size()) {
            cp = ((c & 0x0F) << 12) |
                 ((static_cast<uint8_t>(precedingUtf8[i + 1]) & 0x3F) << 6) |
                 (static_cast<uint8_t>(precedingUtf8[i + 2]) & 0x3F);
            adv = 3;
        } else if ((c & 0xF8) == 0xF0 && i + 3 < precedingUtf8.size()) {
            cp = ((c & 0x07) << 18) |
                 ((static_cast<uint8_t>(precedingUtf8[i + 1]) & 0x3F) << 12) |
                 ((static_cast<uint8_t>(precedingUtf8[i + 2]) & 0x3F) << 6) |
                 (static_cast<uint8_t>(precedingUtf8[i + 3]) & 0x3F);
            adv = 4;
        }
        i += adv;
        cps.push_back(cp);
    }
    if (cps.empty() || !isCjkCodepoint(cps.back())) return out;

    size_t start = cps.size();
    while (start > 0 && (cps.size() - start) < 4 && isCjkCodepoint(cps[start - 1])) {
        --start;
    }
    std::vector<ime_pinyin::char16> his;
    for (size_t k = start; k < cps.size(); ++k) {
        if (cps[k] <= 0xFFFF) {
            his.push_back(static_cast<ime_pinyin::char16>(cps[k]));
        }
    }
    if (his.empty()) return out;
    his.push_back(0);

    ime_pinyin::char16 (*preBuf)[ime_pinyin::kMaxPredictSize + 1] = nullptr;
    size_t num = ime_pinyin::im_get_predicts(his.data(), preBuf);
    if (!preBuf || num == 0) return out;

    std::unordered_set<std::string> seen;
    size_t cap = std::min<size_t>(num, maxPredictions);
    for (size_t k = 0; k < num && out.size() < cap; ++k) {
        std::string u = utf16ToUtf8(preBuf[k], ime_pinyin::kMaxPredictSize);
        if (!u.empty() && seen.insert(u).second) {
            out.push_back(std::move(u));
        }
    }
    return out;
}

std::string PinyinEngine::normalizeBoostKey(const std::string &key) {
    std::string out;
    for (char ch : key) {
        if (ch == '\t' || ch == '\n' || ch == '\r') continue;
        if (ch >= 'A' && ch <= 'Z') out.push_back(static_cast<char>(ch - 'A' + 'a'));
        else out.push_back(ch);
    }
    return out;
}

std::string PinyinEngine::resolveUserBoostPath() {
    if (access("/userdisk/openfalcon", W_OK) == 0 ||
        access("/userdisk", W_OK) == 0) {
        return "/userdisk/openfalcon/ime_user_boost.tsv";
    }
    if (const char *home = std::getenv("HOME")) {
        if (home[0]) {
            return std::string(home) + "/.cache/openfalcon/ime_user_boost.tsv";
        }
    }
    return "/tmp/openfalcon_ime_user_boost.tsv";
}

void PinyinEngine::loadUserBoostFile() {
    if (mBoostLoaded) return;
    mBoostLoaded = true;
    mBoostFilePath = resolveUserBoostPath();
    FILE *fp = std::fopen(mBoostFilePath.c_str(), "r");
    if (!fp) return;

    char line[512];
    while (std::fgets(line, sizeof(line), fp)) {
        size_t len = std::strlen(line);
        while (len > 0 && (line[len - 1] == '\n' || line[len - 1] == '\r')) {
            line[--len] = '\0';
        }
        char *t1 = std::strchr(line, '\t');
        if (!t1) continue;
        *t1 = '\0';
        char *t2 = std::strchr(t1 + 1, '\t');
        if (!t2) continue;
        *t2 = '\0';
        uint32_t cnt = static_cast<uint32_t>(std::strtoul(t2 + 1, nullptr, 10));
        if (line[0] && t1[1] && cnt > 0) {
            mUserBoost[line][t1 + 1] = BoostEntry{cnt, mBoostSeq++};
        }
    }
    std::fclose(fp);
}

void PinyinEngine::saveUserBoostFile() {
    if (mBoostFilePath.empty()) return;
    ensureParentDirExists(mBoostFilePath);
    std::string tmpPath = mBoostFilePath + ".tmp";
    FILE *fp = std::fopen(tmpPath.c_str(), "w");
    if (!fp) return;

    size_t written = 0;
    for (const auto &kv : mUserBoost) {
        for (const auto &wv : kv.second) {
            if (written++ > 2048) break;
            std::fprintf(fp, "%s\t%s\t%u\n", kv.first.c_str(), wv.first.c_str(), wv.second.count);
        }
        if (written > 2048) break;
    }
    std::fclose(fp);
    std::rename(tmpPath.c_str(), mBoostFilePath.c_str());
}

void PinyinEngine::recordUserChoice(const std::string &key, const std::string &chosenUtf8) {
    if (key.empty() || chosenUtf8.empty()) return;
    std::string nk = normalizeBoostKey(key);
    if (nk.empty()) return;
    auto &entry = mUserBoost[nk][chosenUtf8];
    entry.count = std::min<uint32_t>(entry.count + 1, 10000);
    entry.seq = mBoostSeq++;
    saveUserBoostFile();
}

void PinyinEngine::applyUserBoost(const std::string &boostKey,
                                  std::vector<PinyinCandidate> &cands,
                                  bool preserveSlotZeroSentence) const {
    if (cands.size() <= 1 || boostKey.empty()) return;
    auto it = mUserBoost.find(normalizeBoostKey(boostKey));
    if (it == mUserBoost.end() || it->second.empty()) return;

    size_t startIdx = preserveSlotZeroSentence ? 1 : 0;
    if (startIdx >= cands.size()) return;

    std::vector<std::pair<size_t, BoostEntry>> hits;
    for (size_t i = startIdx; i < cands.size(); ++i) {
        auto wit = it->second.find(cands[i].text);
        if (wit != it->second.end()) {
            hits.push_back({i, wit->second});
        }
    }
    if (hits.empty()) return;

    std::sort(hits.begin(), hits.end(),
              [](const auto &a, const auto &b) {
                  if (a.second.count != b.second.count) return a.second.count > b.second.count;
                  return a.second.seq > b.second.seq;
              });

    std::vector<PinyinCandidate> reordered;
    reordered.reserve(cands.size());
    for (size_t i = 0; i < startIdx; ++i) {
        reordered.push_back(cands[i]);
    }
    std::unordered_set<size_t> moved;
    for (const auto &h : hits) {
        reordered.push_back(cands[h.first]);
        moved.insert(h.first);
    }
    for (size_t i = startIdx; i < cands.size(); ++i) {
        if (!moved.count(i)) {
            reordered.push_back(cands[i]);
        }
    }
    cands.swap(reordered);
}

} // namespace ime
} // namespace openfalcon
