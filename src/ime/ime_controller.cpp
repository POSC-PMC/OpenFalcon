// SPDX-License-Identifier: MIT
#include "openfalcon/ime/ime_controller.h"
#include "openfalcon/ime/ime_localsend.h"
#include "openfalcon/ime/ime_painter.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <sys/stat.h>
#include <unistd.h>

namespace openfalcon {
namespace ime {

namespace {

constexpr int64_t kBackspaceInitialDelayMs = 360;
constexpr int64_t kBackspaceRepeatIntervalMs = 55;
constexpr int64_t kPunctCycleWindowMs = 650;
constexpr float kSwipeUpMinDy = -14.0f;
constexpr float kSpaceSlideThresholdPx = 12.0f;
constexpr float kSpaceSlideStepPx = 14.0f;
constexpr float kScrollDragThresholdPx = 9.0f;

const char *kT9PunctCycle[] = {"，", "。", "？", "！", "、"};
constexpr size_t kT9PunctCycleCount = sizeof(kT9PunctCycle) / sizeof(kT9PunctCycle[0]);

void ensureParentDir(const std::string &filePath) {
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

bool isValidPreeditLetter(char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '\'';
}

std::string stripApostrophes(const std::string &s) {
    std::string out;
    out.reserve(s.size());
    for (char c : s) {
        if (c != '\'') out.push_back(c);
    }
    return out;
}

} // namespace

ImeController::ImeController() = default;

int64_t ImeController::currentNowMs() const {
    struct timespec ts{};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<int64_t>(ts.tv_sec) * 1000LL + ts.tv_nsec / 1000000LL;
}

void ImeController::bumpGeneration() {
    ++mGeneration;
}

void ImeController::setViewportHint(int logicalW, int logicalH) {
    mLogicalW = std::max(320, logicalW);
    mLogicalH = std::max(140, logicalH);
}

std::string ImeController::resolvePrefsPath() {
    if (access("/userdisk/openfalcon", W_OK) == 0 ||
        access("/userdisk", W_OK) == 0) {
        return "/userdisk/openfalcon/ime_prefs.conf";
    }
    if (const char *home = std::getenv("HOME")) {
        if (home[0]) {
            return std::string(home) + "/.cache/openfalcon/ime_prefs.conf";
        }
    }
    return "/tmp/openfalcon_ime_prefs.conf";
}

void ImeController::loadPreferences() {
    if (mPrefsLoaded) return;
    mPrefsLoaded = true;
    mPreferredTextMode = (mLogicalH < 200) ? KeyboardMode::Pinyin9 : KeyboardMode::Pinyin26;

    std::string path = resolvePrefsPath();
    FILE *fp = std::fopen(path.c_str(), "r");
    if (!fp) return;
    char line[128];
    while (std::fgets(line, sizeof(line), fp)) {
        size_t len = std::strlen(line);
        while (len > 0 && (line[len - 1] == '\n' || line[len - 1] == '\r')) line[--len] = '\0';
        if (std::strncmp(line, "mode=", 5) == 0) {
            const char *v = line + 5;
            if (std::strcmp(v, "pinyin9") == 0) mPreferredTextMode = KeyboardMode::Pinyin9;
            else if (std::strcmp(v, "english26") == 0) mPreferredTextMode = KeyboardMode::English26;
            else if (std::strcmp(v, "pinyin26") == 0) mPreferredTextMode = KeyboardMode::Pinyin26;
        } else if (std::strncmp(line, "shuangpin=", 10) == 0) {
            mShuangpin = (std::atoi(line + 10) != 0);
        } else if (std::strncmp(line, "mirrored=", 9) == 0) {
            mHandMirrored = (std::atoi(line + 9) != 0);
        }
    }
    std::fclose(fp);
}

void ImeController::savePreferences() {
    std::string path = resolvePrefsPath();
    ensureParentDir(path);
    std::string tmp = path + ".tmp";
    FILE *fp = std::fopen(tmp.c_str(), "w");
    if (!fp) return;
    const char *m = "pinyin26";
    if (mPreferredTextMode == KeyboardMode::Pinyin9) m = "pinyin9";
    else if (mPreferredTextMode == KeyboardMode::English26) m = "english26";
    std::fprintf(fp, "mode=%s\nshuangpin=%d\nmirrored=%d\n",
                 m, mShuangpin ? 1 : 0, mHandMirrored ? 1 : 0);
    std::fclose(fp);
    std::rename(tmp.c_str(), path.c_str());
}

size_t ImeController::snapToUtf8Boundary(size_t pos) const {
    if (pos >= mText.size()) return mText.size();
    while (pos > 0 && (static_cast<unsigned char>(mText[pos]) & 0xC0) == 0x80) {
        --pos;
    }
    return pos;
}

void ImeController::clearHitGeometry() {
    mKeys.clear();
    mInputBoxRect = RectF{};
    mInputGlyphBounds.clear();
    mCandStripRect = RectF{};
    mCandStripItems.clear();
    mCandGridRect = RectF{};
    mCandGridItems.clear();
    mFilterColRect = RectF{};
    mFilterItems.clear();
    mPredStripRect = RectF{};
    mPredItems.clear();
}

void ImeController::detachVoiceSpan() {
    mHasVoiceSpan = false;
    mVoiceSpanStart = 0;
    mVoiceSpanLen = 0;
}

void ImeController::open(const std::string &uuid, const std::string &initialText,
                         const std::string &placeholder, int maxLen, FinishCallback cb,
                         int initialPage) {
    const bool wasActive = mActive;
    if (mActive) {
        mSuppressActiveChangedNotify = true;
        close("", /*invokeCancel=*/true);
        mSuppressActiveChangedNotify = false;
    } else if (mPendingRemote.active) {
        auto rcb = std::move(mPendingRemote.cb);
        mPendingRemote = PendingRemoteText{};
        if (rcb) rcb(false);
    }
    loadPreferences();
    mActive = true;
    ++mOpenSeq;
    mScanning = false;
    mVoiceRecording = false;
    mVoiceTranscribing = false;
    detachVoiceSpan();
    clearHitGeometry();
    mUuid = uuid;
    mInitialText = initialText;
    mText = initialText;
    mCursorBytePos = mText.size();
    mPlaceholder = placeholder.empty() ? "输入或直接提笔扫入..." : placeholder;
    mMaxLen = maxLen;

    mHasUndo = false;
    mUndoText.clear();
    mUndoCursorPos = 0;

    mPreedit.clear();
    mDisplayPinyin.clear();
    mFixedPrefix.clear();
    mLockedT9Syllable.clear();
    mCandidates.clear();
    mSyllableFilters.clear();
    mPredictions.clear();
    mValidNextMask = 0x03FFFFFFu;
    mCandExpanded = false;
    mCandScrollX = 0.0f;
    mCandGridScrollY = 0.0f;
    mFilterScrollY = 0.0f;

    mTouchDown = false;
    mPressedAction.clear();
    mPressedKeyIdx = -1;
    mSwipeUpTriggered = false;
    mSpaceSlideActive = false;
    mScrollTarget = ScrollTarget::None;
    mBackspaceRepeatDueMs = -1;
    mBackspaceRepeatFired = false;
    mPunctLastTapMs = 0;
    mSymPage = 0;

    if (initialPage == 2) {
        mMode = KeyboardMode::NumPad9;
        mReturnFromSymMode = mPreferredTextMode;
        mShiftState = ShiftState::Lower;
    } else if (initialPage == 1) {
        mMode = KeyboardMode::English26;
        mReturnFromSymMode = KeyboardMode::English26;
        mShiftState = ShiftState::UpperOnce;
    } else if (initialPage == 3) {
        mMode = KeyboardMode::English26;
        mReturnFromSymMode = KeyboardMode::English26;
        mShiftState = ShiftState::Lower;
    } else if (initialPage == 4) {
        mMode = KeyboardMode::Pinyin9;
        mPreferredTextMode = KeyboardMode::Pinyin9;
        mReturnFromSymMode = KeyboardMode::Pinyin9;
        mShiftState = ShiftState::Lower;
    } else if (initialPage == 5) {
        mMode = KeyboardMode::Pinyin26;
        mPreferredTextMode = KeyboardMode::Pinyin26;
        mReturnFromSymMode = KeyboardMode::Pinyin26;
        mShiftState = ShiftState::Lower;
    } else {
        mMode = mPreferredTextMode;
        mReturnFromSymMode = mPreferredTextMode;
        mShiftState = ShiftState::Lower;
    }

    if (mMode == KeyboardMode::Pinyin26 || mMode == KeyboardMode::Pinyin9) {
        PinyinEngine::instance().ensureInitialized();
        refreshPredictions();
    }

    mFinishCb = std::move(cb);
    bumpGeneration();
    if (!wasActive && mActiveChangedCb) {
        mActiveChangedCb(true);
    }
}

void ImeController::close(const std::string &uuid, bool invokeCancel) {
    if (!mActive) return;
    if (!uuid.empty() && mUuid != uuid) return;
    if (mVoiceRecording && mVoiceCb) {
        mVoiceCb(/*cancelOnly=*/true);
    }
    if (mPendingRemote.active) {
        auto rcb = std::move(mPendingRemote.cb);
        mPendingRemote = PendingRemoteText{};
        if (rcb) rcb(false);
    }
    auto cb = std::move(mFinishCb);
    std::string id = mUuid;
    std::string initTxt = mInitialText;

    mActive = false;
    mScanning = false;
    mVoiceRecording = false;
    mVoiceTranscribing = false;
    detachVoiceSpan();
    mBackspaceRepeatDueMs = -1;
    mPressedAction.clear();
    clearHitGeometry();
    mPreedit.clear();
    mCandidates.clear();
    mSyllableFilters.clear();
    PinyinEngine::instance().reset26();
    bumpGeneration();

    if (invokeCancel && cb) {
        cb(id, initTxt, false);
    }
    if (!mSuppressActiveChangedNotify && mActiveChangedCb) {
        mActiveChangedCb(false);
    }
}

void ImeController::setScanState(bool scanning) {
    if (mScanning == scanning) return;
    mScanning = scanning;
    if (mActive) bumpGeneration();
}

void ImeController::setVoiceState(bool recording, bool transcribing) {
    if (mVoiceRecording == recording && mVoiceTranscribing == transcribing) return;
    mVoiceRecording = recording;
    mVoiceTranscribing = transcribing;
    if (mActive) bumpGeneration();
}

void ImeController::insertUtf8AtCursor(const std::string &utf8) {
    if (utf8.empty()) return;
    mHasUndo = false;
    std::string add = utf8;
    if (mMaxLen > 0) {
        int avail = mMaxLen - static_cast<int>(mText.size());
        if (avail <= 0) return;
        if (static_cast<int>(add.size()) > avail) {
            int cut = avail;
            while (cut > 0 && (static_cast<unsigned char>(add[cut]) & 0xC0) == 0x80) --cut;
            add.resize(static_cast<size_t>(cut));
        }
    }
    if (add.empty()) return;
    mCursorBytePos = snapToUtf8Boundary(mCursorBytePos);
    mText.insert(mCursorBytePos, add);
    mCursorBytePos += add.size();
}

void ImeController::eraseBeforeCursor() {
    if (mCursorBytePos == 0 || mText.empty()) return;
    mCursorBytePos = snapToUtf8Boundary(mCursorBytePos);
    if (mCursorBytePos == 0) return;
    size_t prev = mCursorBytePos - 1;
    while (prev > 0 && (static_cast<unsigned char>(mText[prev]) & 0xC0) == 0x80) {
        --prev;
    }
    mText.erase(prev, mCursorBytePos - prev);
    mCursorBytePos = prev;
}

void ImeController::moveCursorCodepoints(int delta) {
    if (delta == 0 || mText.empty()) return;
    detachVoiceSpan();
    mCursorBytePos = snapToUtf8Boundary(mCursorBytePos);
    if (delta < 0) {
        for (int s = 0; s < -delta && mCursorBytePos > 0; ++s) {
            --mCursorBytePos;
            while (mCursorBytePos > 0 && (static_cast<unsigned char>(mText[mCursorBytePos]) & 0xC0) == 0x80) {
                --mCursorBytePos;
            }
        }
    } else {
        for (int s = 0; s < delta && mCursorBytePos < mText.size(); ++s) {
            unsigned char c = static_cast<unsigned char>(mText[mCursorBytePos]);
            size_t adv = 1;
            if (c < 0x80) adv = 1;
            else if ((c & 0xE0) == 0xC0) adv = 2;
            else if ((c & 0xF0) == 0xE0) adv = 3;
            else if ((c & 0xF8) == 0xF0) adv = 4;
            mCursorBytePos = std::min(mText.size(), mCursorBytePos + adv);
        }
    }
    bumpGeneration();
}

void ImeController::appendExternalText(const std::string &str) {
    if (!mActive || str.empty()) return;
    if (!mPreedit.empty()) {
        commitPendingComposingAsRaw();
    }
    std::string add = str;
    for (char &c : add) {
        if (c == '\r' || c == '\n') c = ' ';
    }
    while (!add.empty() && add.front() == ' ') add.erase(add.begin());
    while (!add.empty() && add.back() == ' ') add.pop_back();
    if (add.empty()) return;

    mCursorBytePos = snapToUtf8Boundary(mCursorBytePos);
    if (mCursorBytePos > 0) {
        unsigned char prevC = static_cast<unsigned char>(mText[mCursorBytePos - 1]);
        unsigned char firstC = static_cast<unsigned char>(add.front());
        if (prevC < 128 && firstC < 128 && std::isalnum(prevC) && std::isalnum(firstC)) {
            add.insert(add.begin(), ' ');
        }
    }
    insertUtf8AtCursor(add);
    detachVoiceSpan();
    refreshPredictions();
    bumpGeneration();
}

void ImeController::updateVoicePartialText(const std::string &str) {
    if (!mActive) return;
    if (!mHasVoiceSpan) {
        if (!mPreedit.empty()) {
            commitPendingComposingAsRaw();
        }
        mCursorBytePos = snapToUtf8Boundary(mCursorBytePos);
        mHasVoiceSpan = true;
        mVoiceSpanStart = mCursorBytePos;
        mVoiceSpanLen = 0;
    }

    std::string clean = str;
    for (char &c : clean) {
        if (c == '\r' || c == '\n') c = ' ';
    }

    if (mVoiceSpanStart > mText.size()) mVoiceSpanStart = mText.size();
    mVoiceSpanStart = snapToUtf8Boundary(mVoiceSpanStart);
    size_t maxSpan = mText.size() - mVoiceSpanStart;
    if (mVoiceSpanLen > maxSpan) mVoiceSpanLen = maxSpan;
    if (mVoiceSpanLen > 0) {
        size_t endPos = snapToUtf8Boundary(mVoiceSpanStart + mVoiceSpanLen);
        mVoiceSpanLen = (endPos >= mVoiceSpanStart) ? (endPos - mVoiceSpanStart) : 0;
    }

    std::string clipped = clean;
    if (mMaxLen > 0) {
        size_t baseBytes = mText.size() - mVoiceSpanLen;
        int avail = mMaxLen - static_cast<int>(baseBytes);
        if (avail < 0) avail = 0;
        if (static_cast<int>(clipped.size()) > avail) {
            int cut = avail;
            while (cut > 0 && (static_cast<unsigned char>(clipped[cut]) & 0xC0) == 0x80) {
                --cut;
            }
            clipped.resize(static_cast<size_t>(cut));
        }
    }

    mText.replace(mVoiceSpanStart, mVoiceSpanLen, clipped);
    mVoiceSpanLen = clipped.size();
    mCursorBytePos = mVoiceSpanStart + mVoiceSpanLen;
    mHasUndo = false;
    bumpGeneration();
}

void ImeController::commitVoiceFinalText(const std::string &str) {
    if (!mActive) return;
    if (mHasVoiceSpan) {
        if (!str.empty()) {
            updateVoicePartialText(str);
        }
        detachVoiceSpan();
        refreshPredictions();
        bumpGeneration();
    } else if (!str.empty()) {
        appendExternalText(str);
    }
}

void ImeController::cancelVoicePartialText() {
    if (!mActive || !mHasVoiceSpan) return;
    if (mVoiceSpanStart > mText.size()) mVoiceSpanStart = mText.size();
    mVoiceSpanStart = snapToUtf8Boundary(mVoiceSpanStart);
    size_t maxSpan = mText.size() - mVoiceSpanStart;
    if (mVoiceSpanLen > maxSpan) mVoiceSpanLen = maxSpan;
    if (mVoiceSpanLen > 0) {
        mText.erase(mVoiceSpanStart, mVoiceSpanLen);
    }
    mCursorBytePos = mVoiceSpanStart;
    detachVoiceSpan();
    refreshPredictions();
    bumpGeneration();
}

void ImeController::setLocalSendHint(const std::string &addr) {
    if (mLocalSendAddr == addr) return;
    mLocalSendAddr = addr;
    if (mActive) bumpGeneration();
}

void ImeController::showRemoteTextPrompt(uint64_t requestId, const std::string &source,
                                         const std::string &sender, const std::string &text,
                                         RemoteDecisionCallback cb) {
    if (!mActive) {
        if (cb) cb(false);
        return;
    }
    std::string norm = normalizeRemoteText(text);
    if (norm.empty()) {
        if (cb) cb(false);
        return;
    }
    if (mPendingRemote.active && mPendingRemote.cb) {
        auto oldCb = std::move(mPendingRemote.cb);
        mPendingRemote.cb = nullptr;
        oldCb(false);
    }
    mPendingRemote.active = true;
    mPendingRemote.requestId = requestId;
    mPendingRemote.source = source.empty() ? "LocalSend" : source;
    mPendingRemote.sender = sender.empty() ? "未知设备" : sender;
    mPendingRemote.text = std::move(norm);
    mPendingRemote.cb = std::move(cb);
    mTouchDown = false;
    mPressedAction.clear();
    mPressedKeyIdx = -1;
    mSwipeUpTriggered = false;
    mSpaceSlideActive = false;
    mBackspaceRepeatDueMs = -1;
    bumpGeneration();
}

void ImeController::dismissRemoteTextPrompt(uint64_t requestId) {
    if (!mPendingRemote.active) return;
    if (requestId != 0 && mPendingRemote.requestId != requestId) return;
    auto cb = std::move(mPendingRemote.cb);
    mPendingRemote = PendingRemoteText{};
    if (mActive) bumpGeneration();
    if (cb) cb(false);
}

void ImeController::applyRemoteText(const std::string &rawText, bool replaceAll) {
    if (!mActive) return;
    std::string norm = normalizeRemoteText(rawText);
    if (norm.empty()) return;

    detachVoiceSpan();
    if (replaceAll) {
        if (!mPreedit.empty() || !mFixedPrefix.empty()) {
            mPreedit.clear();
            mDisplayPinyin.clear();
            mFixedPrefix.clear();
            mLockedT9Syllable.clear();
            mCandidates.clear();
            mSyllableFilters.clear();
            mCandExpanded = false;
            mValidNextMask = 0x03FFFFFFu;
            PinyinEngine::instance().reset26();
        }
        mUndoText = mText;
        mUndoCursorPos = mCursorBytePos;
        std::string clipped = norm;
        if (mMaxLen > 0 && static_cast<int>(clipped.size()) > mMaxLen) {
            int cut = mMaxLen;
            while (cut > 0 && (static_cast<unsigned char>(clipped[cut]) & 0xC0) == 0x80) --cut;
            clipped.resize(static_cast<size_t>(cut));
        }
        mText = std::move(clipped);
        mCursorBytePos = mText.size();
        mHasUndo = true;
    } else {
        if (!mPreedit.empty() || !mFixedPrefix.empty()) {
            commitPendingComposingAsRaw();
        }
        std::string snapText = mText;
        size_t snapCur = mCursorBytePos;
        insertUtf8AtCursor(norm);
        mUndoText = std::move(snapText);
        mUndoCursorPos = snapCur;
        mHasUndo = true;
    }
    refreshPredictions();
    bumpGeneration();
}

void ImeController::refreshPredictions() {
    mPredictions.clear();
    if (!mPreedit.empty()) return;
    if (mMode != KeyboardMode::Pinyin26 && mMode != KeyboardMode::Pinyin9) return;
    if (mCursorBytePos == 0 || mText.empty()) return;
    std::string prefix = mText.substr(0, snapToUtf8Boundary(mCursorBytePos));
    mPredictions = PinyinEngine::instance().predictNext(prefix, 12);
}

void ImeController::refreshComposing() {
    mCandScrollX = 0.0f;
    mCandGridScrollY = 0.0f;
    mFilterScrollY = 0.0f;

    if (mPreedit.empty()) {
        mDisplayPinyin.clear();
        mFixedPrefix.clear();
        mCandidates.clear();
        mSyllableFilters.clear();
        mLockedT9Syllable.clear();
        mCandExpanded = false;
        mValidNextMask = 0x03FFFFFFu;
        PinyinEngine::instance().reset26();
        refreshPredictions();
        return;
    }

    mPredictions.clear();
    PinyinEngine &eng = PinyinEngine::instance();

    if (mMode == KeyboardMode::Pinyin26) {
        Search26Result r = eng.search26(mPreedit, mShuangpin, 64);
        mFixedPrefix = std::move(r.fixedPrefix);
        mDisplayPinyin = std::move(r.displayPinyin);
        mCandidates = std::move(r.candidates);
        mSyllableFilters.clear();
        mValidNextMask = eng.validNextLettersMask(mPreedit, mShuangpin);
    } else if (mMode == KeyboardMode::Pinyin9) {
        SearchT9Result r = eng.searchT9(mPreedit, mLockedT9Syllable, 48);
        mFixedPrefix.clear();
        mDisplayPinyin = std::move(r.displayPinyin);
        mSyllableFilters = std::move(r.syllableFilters);
        mCandidates = std::move(r.candidates);
        if (mDisplayPinyin.empty()) {
            mDisplayPinyin = mPreedit;
        }
    }
}

void ImeController::commitPendingComposingAsRaw() {
    if (mPreedit.empty() && mFixedPrefix.empty()) return;
    if (!mFixedPrefix.empty()) {
        insertUtf8AtCursor(mFixedPrefix);
        std::string rem = stripApostrophes(mDisplayPinyin);
        if (!rem.empty()) {
            insertUtf8AtCursor(rem);
        }
    } else if (!mPreedit.empty()) {
        insertUtf8AtCursor(mPreedit);
    }
    mPreedit.clear();
    mDisplayPinyin.clear();
    mFixedPrefix.clear();
    mLockedT9Syllable.clear();
    mCandidates.clear();
    mSyllableFilters.clear();
    mCandExpanded = false;
    mValidNextMask = 0x03FFFFFFu;
    PinyinEngine::instance().reset26();
}

void ImeController::commitTopOrRaw() {
    if (mPreedit.empty()) return;
    if (!mCandidates.empty()) {
        if (mMode == KeyboardMode::Pinyin26) {
            select26Candidate(0);
            return;
        } else if (mMode == KeyboardMode::Pinyin9) {
            selectT9Candidate(0);
            return;
        }
    }
    commitPendingComposingAsRaw();
    refreshPredictions();
}

void ImeController::select26Candidate(size_t idx) {
    if (idx >= mCandidates.size()) return;
    detachVoiceSpan();
    const PinyinCandidate chosen = mCandidates[idx];
    PinyinEngine &eng = PinyinEngine::instance();

    std::string boostKey = mShuangpin ? mDisplayPinyin : mPreedit;
    std::string committed;
    Search26Result rem;
    if (chosen.engineIndex >= 0 &&
        eng.choose26(static_cast<size_t>(chosen.engineIndex), chosen.text,
                     boostKey, mShuangpin, committed, rem)) {
        insertUtf8AtCursor(committed);
        mPreedit.clear();
        mDisplayPinyin.clear();
        mFixedPrefix.clear();
        mCandidates.clear();
        mCandExpanded = false;
        mValidNextMask = 0x03FFFFFFu;
        refreshPredictions();
    } else if (chosen.engineIndex >= 0) {
        mFixedPrefix = std::move(rem.fixedPrefix);
        mDisplayPinyin = std::move(rem.displayPinyin);
        mCandidates = std::move(rem.candidates);
        mCandScrollX = 0.0f;
        mCandGridScrollY = 0.0f;
        mCandExpanded = false;
    } else {
        insertUtf8AtCursor(chosen.text);
        mPreedit.clear();
        mDisplayPinyin.clear();
        mFixedPrefix.clear();
        mCandidates.clear();
        mCandExpanded = false;
        refreshPredictions();
    }
    bumpGeneration();
}

void ImeController::selectT9Candidate(size_t idx) {
    if (idx >= mCandidates.size()) return;
    detachVoiceSpan();
    const PinyinCandidate chosen = mCandidates[idx];
    PinyinEngine &eng = PinyinEngine::instance();

    std::string boostKey = mLockedT9Syllable.empty()
                               ? ("t9:" + stripApostrophes(mPreedit))
                               : ("t9:" + mLockedT9Syllable + ":" + stripApostrophes(mPreedit));
    eng.recordUserChoice(boostKey, chosen.text);
    insertUtf8AtCursor(chosen.text);

    int consumed = chosen.consumedDigits;
    std::string cleanDigits = stripApostrophes(mPreedit);
    if (consumed <= 0 || static_cast<size_t>(consumed) >= cleanDigits.size()) {
        mPreedit.clear();
        mDisplayPinyin.clear();
        mLockedT9Syllable.clear();
        mCandidates.clear();
        mSyllableFilters.clear();
        refreshPredictions();
    } else {
        mPreedit = cleanDigits.substr(static_cast<size_t>(consumed));
        mLockedT9Syllable.clear();
        refreshComposing();
    }
    bumpGeneration();
}

void ImeController::selectT9Filter(const std::string &syl) {
    if (mMode != KeyboardMode::Pinyin9 || mPreedit.empty()) return;
    if (mLockedT9Syllable == syl) {
        mLockedT9Syllable.clear();
    } else {
        mLockedT9Syllable = syl;
    }
    refreshComposing();
    bumpGeneration();
}

void ImeController::selectPrediction(size_t idx) {
    if (idx >= mPredictions.size()) return;
    detachVoiceSpan();
    insertUtf8AtCursor(mPredictions[idx]);
    refreshPredictions();
    bumpGeneration();
}

void ImeController::finishIme(bool confirmed) {
    if (confirmed && !mPreedit.empty()) {
        commitPendingComposingAsRaw();
    }
    if (mVoiceRecording && mVoiceCb) {
        mVoiceCb(/*cancelOnly=*/true);
    }
    if (mPendingRemote.active) {
        auto rcb = std::move(mPendingRemote.cb);
        mPendingRemote = PendingRemoteText{};
        if (rcb) rcb(false);
    }
    auto cb = std::move(mFinishCb);
    std::string id = mUuid;
    std::string outTxt = confirmed ? mText : mInitialText;

    mActive = false;
    mScanning = false;
    mVoiceRecording = false;
    mVoiceTranscribing = false;
    detachVoiceSpan();
    mBackspaceRepeatDueMs = -1;
    mPressedAction.clear();
    clearHitGeometry();
    mPreedit.clear();
    mCandidates.clear();
    mSyllableFilters.clear();
    PinyinEngine::instance().reset26();
    bumpGeneration();
    if (cb) cb(id, outTxt, confirmed);
    if (!mSuppressActiveChangedNotify && mActiveChangedCb) {
        mActiveChangedCb(false);
    }
}

void ImeController::handleKeyAction(const std::string &act, int64_t nowMs) {
    if (act.empty()) return;
    if (act != "__VOICE_TOGGLE__") {
        detachVoiceSpan();
    }

    if (act == "__CANCEL__") {
        finishIme(false);
        return;
    }
    if (act == "__CONFIRM__") {
        finishIme(true);
        return;
    }
    if (act == "__REMOTE_REJECT__") {
        auto rcb = std::move(mPendingRemote.cb);
        mPendingRemote = PendingRemoteText{};
        bumpGeneration();
        if (rcb) rcb(false);
        return;
    }
    if (act == "__REMOTE_ACCEPT_INSERT__") {
        std::string txt = mPendingRemote.text;
        auto rcb = std::move(mPendingRemote.cb);
        mPendingRemote = PendingRemoteText{};
        applyRemoteText(txt, /*replaceAll=*/mText.empty());
        if (rcb) rcb(true);
        return;
    }
    if (act == "__REMOTE_ACCEPT_REPLACE__") {
        std::string txt = mPendingRemote.text;
        auto rcb = std::move(mPendingRemote.cb);
        mPendingRemote = PendingRemoteText{};
        applyRemoteText(txt, /*replaceAll=*/true);
        if (rcb) rcb(true);
        return;
    }
    if (act == "__REMOTE_ACCEPT_SUBMIT__") {
        std::string txt = mPendingRemote.text;
        auto rcb = std::move(mPendingRemote.cb);
        mPendingRemote = PendingRemoteText{};
        applyRemoteText(txt, /*replaceAll=*/true);
        if (rcb) rcb(true);
        finishIme(true);
        return;
    }
    if (act == "__VOICE_TOGGLE__") {
        if (!mVoiceTranscribing && mVoiceCb) {
            mVoiceCb(/*cancelOnly=*/false);
        }
        return;
    }
    if (act == "__EXPAND_CANDS__") {
        if (!mCandidates.empty()) {
            mCandExpanded = !mCandExpanded;
            mCandGridScrollY = 0.0f;
            bumpGeneration();
        }
        return;
    }
    if (act == "__GRID_PAGE_UP__") {
        mCandGridScrollY = std::max(0.0f, mCandGridScrollY - 120.0f);
        bumpGeneration();
        return;
    }
    if (act == "__GRID_PAGE_DOWN__") {
        mCandGridScrollY = std::min(mCandGridMaxScrollY, mCandGridScrollY + 120.0f);
        bumpGeneration();
        return;
    }
    if (act == "__CLEAR_PREEDIT__") {
        mPreedit.clear();
        mDisplayPinyin.clear();
        mFixedPrefix.clear();
        mLockedT9Syllable.clear();
        mCandidates.clear();
        mSyllableFilters.clear();
        mCandExpanded = false;
        PinyinEngine::instance().reset26();
        refreshPredictions();
        bumpGeneration();
        return;
    }
    if (act == "__COMMIT_RAW_PREEDIT__") {
        commitPendingComposingAsRaw();
        refreshPredictions();
        bumpGeneration();
        return;
    }
    if (act == "__TOGGLE_SHUANGPIN__") {
        if (!mPreedit.empty()) commitPendingComposingAsRaw();
        mShuangpin = !mShuangpin;
        savePreferences();
        bumpGeneration();
        return;
    }
    if (act == "__TOGGLE_MIRROR__") {
        mHandMirrored = !mHandMirrored;
        savePreferences();
        bumpGeneration();
        return;
    }
    if (act == "__LANG_TOGGLE__") {
        if (!mPreedit.empty()) commitTopOrRaw();
        if (mMode == KeyboardMode::Pinyin26) {
            mMode = KeyboardMode::English26;
            mShiftState = ShiftState::Lower;
        } else if (mMode == KeyboardMode::Pinyin9) {
            mMode = KeyboardMode::English26;
            mShiftState = ShiftState::Lower;
        } else if (mMode == KeyboardMode::English26) {
            mMode = (mReturnFromSymMode == KeyboardMode::Pinyin9)
                        ? KeyboardMode::Pinyin9
                        : KeyboardMode::Pinyin26;
            PinyinEngine::instance().ensureInitialized();
        } else if (mMode == KeyboardMode::NumPad9) {
            mMode = KeyboardMode::Pinyin9;
            PinyinEngine::instance().ensureInitialized();
        }
        if (mMode == KeyboardMode::Pinyin26 || mMode == KeyboardMode::Pinyin9 ||
            mMode == KeyboardMode::English26) {
            mPreferredTextMode = mMode;
            mReturnFromSymMode = mMode;
            savePreferences();
        }
        refreshPredictions();
        bumpGeneration();
        return;
    }
    if (act == "__SWITCH_LAYOUT__") {
        if (!mPreedit.empty()) commitTopOrRaw();
        if (mMode == KeyboardMode::Pinyin9 || mMode == KeyboardMode::NumPad9) {
            mMode = KeyboardMode::Pinyin26;
        } else {
            mMode = KeyboardMode::Pinyin9;
        }
        PinyinEngine::instance().ensureInitialized();
        mPreferredTextMode = mMode;
        mReturnFromSymMode = mMode;
        savePreferences();
        refreshPredictions();
        bumpGeneration();
        return;
    }
    if (act == "__MODE_SYM__") {
        if (!mPreedit.empty()) commitTopOrRaw();
        if (mMode == KeyboardMode::SymNum) {
            mMode = mReturnFromSymMode;
            if (mMode == KeyboardMode::Pinyin26 || mMode == KeyboardMode::Pinyin9) {
                PinyinEngine::instance().ensureInitialized();
            }
        } else {
            if (mMode != KeyboardMode::SymNum) {
                mReturnFromSymMode = mMode;
            }
            mMode = KeyboardMode::SymNum;
            mSymPage = 0;
        }
        refreshPredictions();
        bumpGeneration();
        return;
    }
    if (act == "__MODE_NUM9__") {
        if (!mPreedit.empty()) commitTopOrRaw();
        if (mMode == KeyboardMode::NumPad9) {
            mMode = KeyboardMode::Pinyin9;
            PinyinEngine::instance().ensureInitialized();
        } else {
            mMode = KeyboardMode::NumPad9;
        }
        refreshPredictions();
        bumpGeneration();
        return;
    }
    if (act == "__SYM_PAGE__") {
        mSymPage = (mSymPage == 0) ? 1 : 0;
        bumpGeneration();
        return;
    }
    if (act == "__SHIFT__") {
        if (mShiftState == ShiftState::Lower) mShiftState = ShiftState::UpperOnce;
        else if (mShiftState == ShiftState::UpperOnce) mShiftState = ShiftState::CapsLock;
        else mShiftState = ShiftState::Lower;
        bumpGeneration();
        return;
    }
    if (act == "__CLEAR__") {
        if (!mPreedit.empty()) {
            mPreedit.clear();
            mDisplayPinyin.clear();
            mFixedPrefix.clear();
            mLockedT9Syllable.clear();
            mCandidates.clear();
            mSyllableFilters.clear();
            mCandExpanded = false;
            PinyinEngine::instance().reset26();
        }
        if (!mText.empty()) {
            mUndoText = mText;
            mUndoCursorPos = mCursorBytePos;
            mHasUndo = true;
            mText.clear();
            mCursorBytePos = 0;
        }
        refreshPredictions();
        bumpGeneration();
        return;
    }
    if (act == "__UNDO_CLEAR__") {
        if (mHasUndo) {
            mText = mUndoText;
            mCursorBytePos = snapToUtf8Boundary(mUndoCursorPos);
            mHasUndo = false;
            mUndoText.clear();
            refreshPredictions();
            bumpGeneration();
        }
        return;
    }
    if (act == "__BACKSPACE__") {
        if (!mFixedPrefix.empty()) {
            std::string remDisp;
            Search26Result r;
            if (PinyinEngine::instance().cancelLastChoice26(remDisp, r, 64)) {
                mFixedPrefix = std::move(r.fixedPrefix);
                mDisplayPinyin = std::move(r.displayPinyin);
                mCandidates = std::move(r.candidates);
                mCandScrollX = 0.0f;
                bumpGeneration();
                return;
            }
        }
        if (!mPreedit.empty()) {
            mPreedit.pop_back();
            mLockedT9Syllable.clear();
            refreshComposing();
            bumpGeneration();
            return;
        }
        eraseBeforeCursor();
        refreshPredictions();
        bumpGeneration();
        return;
    }
    if (act == "__SPACE__") {
        if (!mPreedit.empty()) {
            if (!mCandidates.empty()) {
                if (mMode == KeyboardMode::Pinyin26) select26Candidate(0);
                else if (mMode == KeyboardMode::Pinyin9) selectT9Candidate(0);
            } else {
                commitPendingComposingAsRaw();
                bumpGeneration();
            }
            return;
        }
        insertUtf8AtCursor(" ");
        refreshPredictions();
        bumpGeneration();
        return;
    }
    if (act == "__APOSTROPHE__") {
        if ((mMode == KeyboardMode::Pinyin26 || mMode == KeyboardMode::Pinyin9) && !mPreedit.empty()) {
            if (mPreedit.back() != '\'') {
                mPreedit.push_back('\'');
                refreshComposing();
                bumpGeneration();
            }
        } else {
            insertUtf8AtCursor((mMode == KeyboardMode::Pinyin9) ? "。" : "'");
            refreshPredictions();
            bumpGeneration();
        }
        return;
    }
    if (act == "__T9_PUNCT_1__") {
        if (!mPreedit.empty()) {
            commitTopOrRaw();
        }
        int64_t t = (nowMs >= 0) ? nowMs : currentNowMs();
        if (mPunctLastTapMs > 0 && (t - mPunctLastTapMs) <= kPunctCycleWindowMs &&
            mCursorBytePos == mPunctBytePos + mPunctByteLen &&
            mPunctBytePos + mPunctByteLen <= mText.size()) {
            mPunctCycleIdx = (mPunctCycleIdx + 1) % kT9PunctCycleCount;
            std::string rep = kT9PunctCycle[mPunctCycleIdx];
            mText.replace(mPunctBytePos, mPunctByteLen, rep);
            mPunctByteLen = rep.size();
            mCursorBytePos = mPunctBytePos + mPunctByteLen;
        } else {
            mPunctCycleIdx = 0;
            std::string rep = kT9PunctCycle[0];
            size_t before = snapToUtf8Boundary(mCursorBytePos);
            insertUtf8AtCursor(rep);
            mPunctBytePos = before;
            mPunctByteLen = mCursorBytePos - before;
        }
        mPunctLastTapMs = t;
        refreshPredictions();
        bumpGeneration();
        return;
    }
    if (act.rfind("PY26:", 0) == 0 && act.size() >= 6) {
        char ch = static_cast<char>(std::tolower(static_cast<unsigned char>(act[5])));
        if (isValidPreeditLetter(ch)) {
            if (!mFixedPrefix.empty()) {
                insertUtf8AtCursor(mFixedPrefix);
                mPreedit = stripApostrophes(mDisplayPinyin);
                mFixedPrefix.clear();
            }
            if (mPreedit.size() < 34) {
                mPreedit.push_back(ch);
                refreshComposing();
                bumpGeneration();
            }
        }
        return;
    }
    if (act.rfind("T9:", 0) == 0 && act.size() >= 4) {
        char d = act[3];
        if (d >= '2' && d <= '9' && mPreedit.size() < 28) {
            mPreedit.push_back(d);
            refreshComposing();
            bumpGeneration();
        }
        return;
    }
    if (act.rfind("INS:", 0) == 0) {
        std::string ins = act.substr(4);
        if (!mPreedit.empty()) {
            commitTopOrRaw();
        }
        if (mMode == KeyboardMode::English26 && ins.size() == 1 &&
            ins[0] >= 'a' && ins[0] <= 'z') {
            if (mShiftState != ShiftState::Lower) {
                ins[0] = static_cast<char>(std::toupper(static_cast<unsigned char>(ins[0])));
                if (mShiftState == ShiftState::UpperOnce) {
                    mShiftState = ShiftState::Lower;
                }
            }
        }
        insertUtf8AtCursor(ins);
        refreshPredictions();
        bumpGeneration();
        return;
    }
}

bool ImeController::executeActionForTest(const std::string &action) {
    if (!mActive) return false;
    handleKeyAction(action, currentNowMs());
    return true;
}

int ImeController::findNearestKeyIndex(float px, float py, float gapTolerance) const {
    float bestScore = gapTolerance * gapTolerance;
    int bestIdx = -1;
    const bool biasActive = (mMode == KeyboardMode::Pinyin26 && !mPreedit.empty() && !mCandExpanded);

    for (size_t i = 0; i < mKeys.size(); ++i) {
        const auto &k = mKeys[i];
        if (px >= k.x && px <= k.x + k.w && py >= k.y && py <= k.y + k.h) {
            return static_cast<int>(i);
        }
        float cx = std::clamp(px, k.x, k.x + k.w);
        float cy = std::clamp(py, k.y, k.y + k.h);
        float dx = px - cx;
        float dy = py - cy;
        float d2 = dx * dx + dy * dy;
        float maxD2 = gapTolerance * gapTolerance;
        if (biasActive && k.letterChar >= 'a' && k.letterChar <= 'z') {
            if ((mValidNextMask & (1u << (k.letterChar - 'a'))) != 0) {
                float boostedTol = gapTolerance + 2.5f;
                maxD2 = boostedTol * boostedTol;
                d2 *= 0.65f; // slight priority for valid continuation letters in gap region
            }
        }
        if (d2 <= maxD2 && d2 < bestScore) {
            bestScore = d2;
            bestIdx = static_cast<int>(i);
        }
    }
    return bestIdx;
}

int ImeController::findKeyIndexByAction(const std::string &act) const {
    if (act.empty()) return -1;
    for (size_t i = 0; i < mKeys.size(); ++i) {
        if (mKeys[i].action == act) return static_cast<int>(i);
    }
    return -1;
}

bool ImeController::handleTouch(int phase, float lx, float ly, int64_t nowMs) {
    if (!mActive) return false;
    int64_t now = (nowMs >= 0) ? nowMs : currentNowMs();

    // 3 = Cancel
    if (phase == 3) {
        mTouchDown = false;
        mPressedAction.clear();
        mPressedKeyIdx = -1;
        mSwipeUpTriggered = false;
        mSpaceSlideActive = false;
        mScrollTarget = ScrollTarget::None;
        mBackspaceRepeatDueMs = -1;
        mBackspaceRepeatFired = false;
        bumpGeneration();
        return true;
    }

    // 0 = Down
    if (phase == 0) {
        mTouchDown = true;
        mDownX = lx;
        mDownY = ly;
        mLastX = lx;
        mLastY = ly;
        mSwipeUpTriggered = false;
        mSpaceSlideActive = false;
        mScrollTarget = ScrollTarget::None;
        mScrollMoved = false;
        mPressedAction.clear();
        mPressedKeyIdx = -1;
        mBackspaceRepeatDueMs = -1;
        mBackspaceRepeatFired = false;

        // Check scrollable areas first
        if (mCandStripRect.contains(lx, ly)) {
            mScrollTarget = ScrollTarget::CandStrip;
            mScrollStartOffset = mCandScrollX;
            return true;
        }
        if (mCandGridRect.contains(lx, ly)) {
            mScrollTarget = ScrollTarget::CandGrid;
            mScrollStartOffset = mCandGridScrollY;
            return true;
        }
        if (mFilterColRect.contains(lx, ly)) {
            mScrollTarget = ScrollTarget::FilterCol;
            mScrollStartOffset = mFilterScrollY;
            return true;
        }

        if (mPredStripRect.contains(lx, ly) || mInputBoxRect.contains(lx, ly)) {
            return true;
        }

        int ki = findNearestKeyIndex(lx, ly, 7.0f);
        if (ki >= 0) {
            mPressedKeyIdx = ki;
            mPressedAction = mKeys[static_cast<size_t>(ki)].action;
            if (mPressedAction == "__BACKSPACE__") {
                mBackspaceRepeatDueMs = now + kBackspaceInitialDelayMs;
            }
            bumpGeneration();
        }
        return true;
    }

    // 1 = Move
    if (phase == 1) {
        if (!mTouchDown) return true;
        mLastX = lx;
        mLastY = ly;

        if (mScrollTarget != ScrollTarget::None) {
            float dx = lx - mDownX;
            float dy = ly - mDownY;
            if (std::hypot(dx, dy) > kScrollDragThresholdPx) {
                mScrollMoved = true;
            }
            if (mScrollMoved) {
                if (mScrollTarget == ScrollTarget::CandStrip) {
                    mCandScrollX = std::clamp(mScrollStartOffset - dx, 0.0f, mCandMaxScrollX);
                } else if (mScrollTarget == ScrollTarget::CandGrid) {
                    mCandGridScrollY = std::clamp(mScrollStartOffset - dy, 0.0f, mCandGridMaxScrollY);
                } else if (mScrollTarget == ScrollTarget::FilterCol) {
                    mFilterScrollY = std::clamp(mScrollStartOffset - dy, 0.0f, mFilterMaxScrollY);
                }
                bumpGeneration();
            }
            return true;
        }

        if (mPressedAction == "__SPACE__") {
            float dx = lx - mDownX;
            if (!mSpaceSlideActive && std::fabs(dx) >= kSpaceSlideThresholdPx && mPreedit.empty()) {
                mSpaceSlideActive = true;
                mSpaceSlideAnchorX = mDownX;
                bumpGeneration();
            }
            if (mSpaceSlideActive) {
                float deltaX = lx - mSpaceSlideAnchorX;
                int steps = static_cast<int>(deltaX / kSpaceSlideStepPx);
                if (steps != 0) {
                    mSpaceSlideAnchorX += static_cast<float>(steps) * kSpaceSlideStepPx;
                    moveCursorCodepoints(steps);
                }
                return true;
            }
        }

        if (mPressedKeyIdx >= 0 && static_cast<size_t>(mPressedKeyIdx) < mKeys.size()) {
            const KeyRect &pk = mKeys[static_cast<size_t>(mPressedKeyIdx)];
            if (!pk.altUpAction.empty()) {
                float dx = lx - mDownX;
                float dy = ly - mDownY;
                bool upTrigger = (dy <= kSwipeUpMinDy && std::fabs(dy) >= std::fabs(dx) * 0.85f);
                if (upTrigger != mSwipeUpTriggered) {
                    mSwipeUpTriggered = upTrigger;
                    bumpGeneration();
                }
                if (upTrigger) return true;
            }
        }

        if (std::hypot(lx - mDownX, ly - mDownY) > 18.0f && !mSwipeUpTriggered && !mSpaceSlideActive) {
            int hoverIdx = findNearestKeyIndex(lx, ly, 5.0f);
            std::string hoverAct = (hoverIdx >= 0) ? mKeys[static_cast<size_t>(hoverIdx)].action : "";
            if (hoverAct != mPressedAction) {
                mPressedAction = hoverAct;
                mPressedKeyIdx = hoverIdx;
                if (mPressedAction != "__BACKSPACE__") {
                    mBackspaceRepeatDueMs = -1;
                }
                bumpGeneration();
            }
        }
        return true;
    }

    // 2 = Up
    if (phase == 2) {
        if (!mTouchDown) return true;
        mTouchDown = false;
        mBackspaceRepeatDueMs = -1;
        bool suppressRepeatTap = mBackspaceRepeatFired;
        mBackspaceRepeatFired = false;

        if (mScrollTarget != ScrollTarget::None) {
            ScrollTarget target = mScrollTarget;
            bool wasMoved = mScrollMoved;
            mScrollTarget = ScrollTarget::None;
            mScrollMoved = false;
            if (wasMoved) return true;

            if (target == ScrollTarget::CandStrip) {
                for (const auto &it : mCandStripItems) {
                    if (it.rect.contains(lx, ly)) {
                        if (mMode == KeyboardMode::Pinyin26) select26Candidate(static_cast<size_t>(it.index));
                        else if (mMode == KeyboardMode::Pinyin9) selectT9Candidate(static_cast<size_t>(it.index));
                        return true;
                    }
                }
            } else if (target == ScrollTarget::CandGrid) {
                for (const auto &it : mCandGridItems) {
                    if (it.rect.contains(lx, ly)) {
                        if (mMode == KeyboardMode::Pinyin26) select26Candidate(static_cast<size_t>(it.index));
                        else if (mMode == KeyboardMode::Pinyin9) selectT9Candidate(static_cast<size_t>(it.index));
                        return true;
                    }
                }
            } else if (target == ScrollTarget::FilterCol) {
                for (const auto &it : mFilterItems) {
                    if (it.rect.contains(lx, ly)) {
                        selectT9Filter(it.value);
                        return true;
                    }
                }
            }
            return true;
        }

        if (mSpaceSlideActive) {
            mSpaceSlideActive = false;
            mPressedAction.clear();
            mPressedKeyIdx = -1;
            bumpGeneration();
            return true;
        }

        // Prediction pills in idle bar / grid
        if (mPressedAction.empty() && mPredStripRect.contains(lx, ly)) {
            for (const auto &it : mPredItems) {
                if (it.rect.contains(lx, ly)) {
                    selectPrediction(static_cast<size_t>(it.index));
                    return true;
                }
            }
        }

        // Tap inside text input box -> position cursor
        if (mPressedAction.empty() && mInputBoxRect.contains(lx, ly)) {
            if (!mPreedit.empty()) {
                commitPendingComposingAsRaw();
            }
            if (!mInputGlyphBounds.empty()) {
                float bestDist = 1e9f;
                size_t bestByte = mCursorBytePos;
                for (const auto &gb : mInputGlyphBounds) {
                    float d = std::fabs(lx - gb.x);
                    if (d < bestDist) {
                        bestDist = d;
                        bestByte = gb.byteOffset;
                    }
                }
                mCursorBytePos = snapToUtf8Boundary(bestByte);
                detachVoiceSpan();
                refreshPredictions();
                bumpGeneration();
            }
            return true;
        }

        // Swipe-up alternate character execution
        if (mSwipeUpTriggered && mPressedKeyIdx >= 0 &&
            static_cast<size_t>(mPressedKeyIdx) < mKeys.size()) {
            std::string altAct = mKeys[static_cast<size_t>(mPressedKeyIdx)].altUpAction;
            mSwipeUpTriggered = false;
            mPressedAction.clear();
            mPressedKeyIdx = -1;
            if (!altAct.empty()) {
                handleKeyAction(altAct, now);
            } else {
                bumpGeneration();
            }
            return true;
        }
        mSwipeUpTriggered = false;

        std::string act;
        if (std::hypot(lx - mDownX, ly - mDownY) <= 18.0f && !mPressedAction.empty()) {
            act = mPressedAction;
        } else {
            int relIdx = findNearestKeyIndex(lx, ly, 6.0f);
            if (relIdx >= 0 && mKeys[static_cast<size_t>(relIdx)].action == mPressedAction) {
                act = mPressedAction;
            }
        }
        mPressedAction.clear();
        mPressedKeyIdx = -1;
        bumpGeneration();

        if (!act.empty() && !(act == "__BACKSPACE__" && suppressRepeatTap)) {
            handleKeyAction(act, now);
        }
        return true;
    }

    return true;
}

int64_t ImeController::checkTimers(int64_t nowMs) {
    if (!mActive || mBackspaceRepeatDueMs < 0) return -1;
    if (mPressedAction != "__BACKSPACE__" || !mTouchDown) {
        mBackspaceRepeatDueMs = -1;
        return -1;
    }
    if (nowMs >= mBackspaceRepeatDueMs) {
        mBackspaceRepeatFired = true;
        handleKeyAction("__BACKSPACE__", nowMs);
        mBackspaceRepeatDueMs = nowMs + kBackspaceRepeatIntervalMs;
        return kBackspaceRepeatIntervalMs;
    }
    return std::max<int64_t>(1, mBackspaceRepeatDueMs - nowMs);
}

std::string ImeController::modalSignature() const {
    if (!mActive) return "";
    return "IME:" + std::to_string(mOpenSeq) + ":" + std::to_string(mGeneration);
}

void ImeController::paint(cairo_t *cr, int logicalW, int logicalH) {
    if (!mActive) return;
    mLogicalW = std::max(320, logicalW);
    mLogicalH = std::max(140, logicalH);
    ImePainter::paint(*this, cr, mLogicalW, mLogicalH);
}

} // namespace ime
} // namespace openfalcon
