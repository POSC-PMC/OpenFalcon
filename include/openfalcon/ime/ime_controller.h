// SPDX-License-Identifier: MIT
#pragma once

#include "openfalcon/ime/pinyin_engine.h"

#include <cairo/cairo.h>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace openfalcon {
namespace ime {

enum class KeyboardMode : uint8_t {
    Pinyin26 = 0,
    Pinyin9 = 1,
    English26 = 2,
    SymNum = 3,
    NumPad9 = 4
};

enum class ShiftState : uint8_t {
    Lower = 0,
    UpperOnce = 1,
    CapsLock = 2
};

struct RectF {
    float x = 0.0f;
    float y = 0.0f;
    float w = 0.0f;
    float h = 0.0f;
    bool contains(float px, float py) const {
        return w > 0.0f && h > 0.0f && px >= x && px <= x + w && py >= y && py <= y + h;
    }
};

struct KeyRect {
    float x = 0.0f;
    float y = 0.0f;
    float w = 0.0f;
    float h = 0.0f;
    std::string label;
    std::string subLabel;
    std::string action;
    std::string altUpLabel;
    std::string altUpAction;
    uint8_t style = 0; // 0=normal, 1=subtle, 2=accent, 3=recording, 4=activeToggle
    char letterChar = '\0';
};

struct HitItem {
    RectF rect;
    int index = -1;
    std::string value;
};

struct GlyphBound {
    size_t byteOffset = 0;
    float x = 0.0f;
};

class ImeController {
public:
    using FinishCallback = std::function<void(const std::string &uuid, const std::string &text, bool confirmed)>;
    using VoiceCallback = std::function<void(bool cancelOnly)>;
    using ActiveChangedCallback = std::function<void(bool active)>;
    using RemoteDecisionCallback = std::function<void(bool accepted)>;

    ImeController();
    ~ImeController() = default;

    void setViewportHint(int logicalW, int logicalH);

    void open(const std::string &uuid, const std::string &initialText,
              const std::string &placeholder, int maxLen, FinishCallback cb,
              int initialPage = 0);
    void close(const std::string &uuid, bool invokeCancel = false);

    bool isActive() const { return mActive; }
    const std::string &activeUuid() const { return mUuid; }
    bool isVoiceRecording() const { return mVoiceRecording; }

    void setVoiceCallback(VoiceCallback cb) { mVoiceCb = std::move(cb); }
    void setActiveChangedCallback(ActiveChangedCallback cb) { mActiveChangedCb = std::move(cb); }
    void setScanState(bool scanning);
    void setVoiceState(bool recording, bool transcribing);
    void appendExternalText(const std::string &str);
    void updateVoicePartialText(const std::string &str);
    void commitVoiceFinalText(const std::string &str);
    void cancelVoicePartialText();
    bool hasNonEmptyVoiceSpan() const { return mHasVoiceSpan && mVoiceSpanLen > 0; }

    // LocalSend / Web fallback integration
    void setLocalSendHint(const std::string &addr);
    const std::string &localSendHint() const { return mLocalSendAddr; }
    void showRemoteTextPrompt(uint64_t requestId, const std::string &source,
                              const std::string &sender, const std::string &text,
                              RemoteDecisionCallback cb);
    void dismissRemoteTextPrompt(uint64_t requestId);
    bool hasPendingRemoteText() const { return mPendingRemote.active; }
    void applyRemoteText(const std::string &rawText, bool replaceAll);

    // Touch phases: 0=Down, 1=Move, 2=Up, 3=Cancel
    bool handleTouch(int phase, float lx, float ly, int64_t nowMs = -1);
    int64_t checkTimers(int64_t nowMs);

    void paint(cairo_t *cr, int logicalW, int logicalH);
    std::string modalSignature() const;

    // Inspection & unit testing helpers
    KeyboardMode mode() const { return mMode; }
    const std::string &text() const { return mText; }
    size_t cursorBytePos() const { return mCursorBytePos; }
    const std::string &preedit() const { return mPreedit; }
    const std::string &displayPinyin() const { return mDisplayPinyin; }
    const std::string &fixedPrefix() const { return mFixedPrefix; }
    const std::vector<PinyinCandidate> &candidates() const { return mCandidates; }
    const std::vector<T9SyllableFilter> &syllableFilters() const { return mSyllableFilters; }
    const std::vector<std::string> &predictions() const { return mPredictions; }
    bool isShuangpin() const { return mShuangpin; }
    bool isHandMirrored() const { return mHandMirrored; }
    bool isCandExpanded() const { return mCandExpanded; }
    bool hasUndo() const { return mHasUndo; }
    const std::vector<KeyRect> &keys() const { return mKeys; }
    bool executeActionForTest(const std::string &action);

private:
    friend class ImePainter;

    enum class ScrollTarget : uint8_t {
        None = 0,
        CandStrip = 1,
        CandGrid = 2,
        FilterCol = 3
    };

    void bumpGeneration();
    void loadPreferences();
    void savePreferences();
    static std::string resolvePrefsPath();

    void refreshComposing();
    void refreshPredictions();
    void commitPendingComposingAsRaw();
    void commitTopOrRaw();
    void insertUtf8AtCursor(const std::string &utf8);
    void eraseBeforeCursor();
    void moveCursorCodepoints(int delta);
    size_t snapToUtf8Boundary(size_t pos) const;

    void handleKeyAction(const std::string &act, int64_t nowMs);
    void detachVoiceSpan();
    void select26Candidate(size_t idx);
    void selectT9Candidate(size_t idx);
    void selectT9Filter(const std::string &syl);
    void selectPrediction(size_t idx);
    void finishIme(bool confirmed);
    void clearHitGeometry();

    int findNearestKeyIndex(float px, float py, float gapTolerance) const;
    int findKeyIndexByAction(const std::string &act) const;
    int64_t currentNowMs() const;

    bool mActive = false;
    bool mSuppressActiveChangedNotify = false;
    bool mScanning = false;
    bool mVoiceRecording = false;
    bool mVoiceTranscribing = false;
    bool mHasVoiceSpan = false;
    size_t mVoiceSpanStart = 0;
    size_t mVoiceSpanLen = 0;
    uint64_t mOpenSeq = 0;
    uint64_t mGeneration = 1;

    std::string mUuid;
    std::string mInitialText;
    std::string mText;
    std::string mPlaceholder;
    int mMaxLen = -1;
    size_t mCursorBytePos = 0;

    bool mHasUndo = false;
    std::string mUndoText;
    size_t mUndoCursorPos = 0;

    int mLogicalW = 800;
    int mLogicalH = 254;
    bool mPrefsLoaded = false;
    KeyboardMode mPreferredTextMode = KeyboardMode::Pinyin26;
    KeyboardMode mMode = KeyboardMode::Pinyin26;
    KeyboardMode mReturnFromSymMode = KeyboardMode::Pinyin26;
    ShiftState mShiftState = ShiftState::Lower;
    int mSymPage = 0;
    bool mShuangpin = false;
    bool mHandMirrored = false;

    std::string mPreedit;
    std::string mDisplayPinyin;
    std::string mFixedPrefix;
    std::string mLockedT9Syllable;
    std::vector<PinyinCandidate> mCandidates;
    std::vector<T9SyllableFilter> mSyllableFilters;
    std::vector<std::string> mPredictions;
    uint32_t mValidNextMask = 0x03FFFFFFu;
    bool mCandExpanded = false;

    float mCandScrollX = 0.0f;
    float mCandMaxScrollX = 0.0f;
    float mCandGridScrollY = 0.0f;
    float mCandGridMaxScrollY = 0.0f;
    float mFilterScrollY = 0.0f;
    float mFilterMaxScrollY = 0.0f;

    // Interactive geometry populated by painter
    std::vector<KeyRect> mKeys;
    RectF mInputBoxRect;
    std::vector<GlyphBound> mInputGlyphBounds;
    RectF mCandStripRect;
    std::vector<HitItem> mCandStripItems;
    RectF mCandGridRect;
    std::vector<HitItem> mCandGridItems;
    RectF mFilterColRect;
    std::vector<HitItem> mFilterItems;
    RectF mPredStripRect;
    std::vector<HitItem> mPredItems;

    // Touch & gesture state
    bool mTouchDown = false;
    float mDownX = 0.0f;
    float mDownY = 0.0f;
    float mLastX = 0.0f;
    float mLastY = 0.0f;
    std::string mPressedAction;
    int mPressedKeyIdx = -1;
    bool mSwipeUpTriggered = false;
    bool mSpaceSlideActive = false;
    float mSpaceSlideAnchorX = 0.0f;

    ScrollTarget mScrollTarget = ScrollTarget::None;
    bool mScrollMoved = false;
    float mScrollStartOffset = 0.0f;

    int64_t mBackspaceRepeatDueMs = -1;
    bool mBackspaceRepeatFired = false;

    int64_t mPunctLastTapMs = 0;
    size_t mPunctCycleIdx = 0;
    size_t mPunctBytePos = 0;
    size_t mPunctByteLen = 0;

    FinishCallback mFinishCb;
    VoiceCallback mVoiceCb;
    ActiveChangedCallback mActiveChangedCb;

    struct PendingRemoteText {
        bool active = false;
        uint64_t requestId = 0;
        std::string source;
        std::string sender;
        std::string text;
        RemoteDecisionCallback cb;
    };
    PendingRemoteText mPendingRemote;
    std::string mLocalSendAddr;
};

} // namespace ime
} // namespace openfalcon
