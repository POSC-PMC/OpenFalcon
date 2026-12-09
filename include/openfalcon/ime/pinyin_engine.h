// SPDX-License-Identifier: MIT
#pragma once

#include <cstdint>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace openfalcon {
namespace ime {

struct PinyinCandidate {
    std::string text;          // UTF-8 candidate word/phrase
    std::string matchedPinyin; // Optional matched pinyin hint
    int engineIndex = -1;      // Index in MatrixSearch (for 26-key choose)
    int consumedDigits = 0;    // Number of T9 digits consumed (for 9-key segmented commit)
    bool isFullMatch = false;  // Matches entire input
};

struct T9SyllableFilter {
    std::string syllable; // Lowercase pinyin syllable (e.g. "zhong", "chong")
    std::string digits;   // Corresponding T9 digit sequence
    int score = 255;      // Lower = higher prior frequency
    bool exactPrefix = false;
};

struct Search26Result {
    std::string fixedPrefix;   // Already-chosen prefix Hanzi (if partially chosen)
    std::string displayPinyin; // Segmented display string (e.g. "ni'hao")
    std::vector<PinyinCandidate> candidates;
    size_t splCount = 0;
    size_t fixedSplCount = 0;
};

struct SearchT9Result {
    std::string displayPinyin; // Best segmented pinyin preview
    std::vector<T9SyllableFilter> syllableFilters;
    std::vector<PinyinCandidate> candidates;
};

class PinyinEngine {
public:
    static PinyinEngine &instance();

    bool ensureInitialized();
    bool isInitialized() const { return mInitialized; }

    // 26-key full/abbreviated/Xiaohe-shuangpin search
    Search26Result search26(const std::string &rawInput, bool shuangpin,
                            size_t maxCandidates = 64);
    // Commit or advance a 26-key candidate; returns true if entire input finished
    bool choose26(size_t candEngineIndex, const std::string &chosenText,
                  const std::string &boostKey, bool shuangpin,
                  std::string &outCommittedUtf8, Search26Result &outRemaining);
    // Undo last partial selection in 26-key mode
    bool cancelLastChoice26(std::string &outRemainingDisplay, Search26Result &outResult,
                            size_t maxCandidates = 64);
    void reset26();

    // Expand Xiaohe Shuangpin raw keys (a-z and ') to full Quanpin with ' separators
    std::string expandXiaoheShuangpin(const std::string &rawInput) const;

    // 26-bit mask (bit 0 = 'a' .. bit 25 = 'z') of valid next letters given current input
    uint32_t validNextLettersMask(const std::string &rawInput, bool shuangpin) const;

    // 9-key T9 search (digits in '2'..'9', optional '\'' separator)
    SearchT9Result searchT9(const std::string &digits,
                            const std::string &lockedFirstSyllable = "",
                            size_t maxCandidates = 48);

    // Next-word predictions from preceding UTF-8 context
    std::vector<std::string> predictNext(const std::string &precedingUtf8,
                                         size_t maxPredictions = 12);

    // Record user choice for lightweight frequency boosting
    void recordUserChoice(const std::string &key, const std::string &chosenUtf8);

    // Syllable helpers
    bool isValidSyllable(const std::string &lowerSyl) const;
    static char letterToT9Digit(char ch);
    static std::string stringToT9Digits(const std::string &s);

private:
    PinyinEngine() = default;
    ~PinyinEngine();

    struct SyllableEntry {
        std::string text;   // Lowercase syllable, e.g. "zhong"
        std::string digits; // T9 digits, e.g. "94664"
        uint8_t score = 255;
    };

    struct BoostEntry {
        uint32_t count = 0;
        uint64_t seq = 0;
    };

    void buildSyllableTables();
    void loadUserBoostFile();
    void saveUserBoostFile();
    void applyUserBoost(const std::string &boostKey,
                        std::vector<PinyinCandidate> &cands,
                        bool preserveSlotZeroSentence = false) const;

    static std::string normalizeBoostKey(const std::string &key);
    static std::string resolveUserBoostPath();

    bool mInitialized = false;
    bool mInitAttempted = false;
    std::vector<SyllableEntry> mSyllables;
    std::unordered_set<std::string> mSyllableSet;
    std::unordered_map<std::string, std::vector<size_t>> mT9ExactMap;
    std::unordered_map<std::string, std::vector<size_t>> mT9PrefixMap;

    uint64_t mBoostSeq = 1;
    std::unordered_map<std::string, std::unordered_map<std::string, BoostEntry>> mUserBoost;
    std::string mBoostFilePath;
    bool mBoostLoaded = false;
};

} // namespace ime
} // namespace openfalcon
