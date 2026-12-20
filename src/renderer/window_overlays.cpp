// SPDX-License-Identifier: MIT
#include "wl_window_internal.h"
#include "openfalcon/font_manager.h"
#include "openfalcon/ime/ime_controller.h"
#include "openfalcon/platform_config.h"

#if defined(OF_DISPLAY_SHM_PROXY)
#include "openfalcon/shm_proxy_display.h"
#endif

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace openfalcon {

void WlCairoWindow::showToast(const std::string &msg, int64_t durationMs) {
#if defined(OF_DISPLAY_SHM_PROXY)
    if (mShmProxy && mShmProxy->sendToastRequest(msg, durationMs)) {
        return;
    }
#endif
    mToast.text = msg;
    mToast.expireMs = window_internal::windowMonotonicMs() + std::max<int64_t>(500, durationMs);
    mDirty = true;
}

void WlCairoWindow::clearToast() {
    if (mToast.text.empty() && mToast.expireMs == 0) return;
    mToast.text.clear();
    mToast.expireMs = 0;
    mDirty = true;
}

void WlCairoWindow::showHeadsUpBanner(uint64_t id,
                                      const std::string &appName,
                                      const std::string &title,
                                      const std::string &body,
                                      const std::string &actionUrl,
                                      int64_t durationMs) {
    mHeadsUp.active = true;
    mHeadsUp.id = id;
    mHeadsUp.appName = appName;
    mHeadsUp.title = title;
    mHeadsUp.body = body;
    mHeadsUp.actionUrl = actionUrl;
    mHeadsUp.expireMs = window_internal::windowMonotonicMs() + std::clamp<int64_t>(durationMs, 1500, 10000);
    mHeadsUp.dragging = false;
    mHeadsUp.dragOffsetY = 0.0f;
    mDirty = true;
}

void WlCairoWindow::dismissHeadsUpBanner() {
    if (!mHeadsUp.active) return;
    mHeadsUp.active = false;
    mHeadsUp.dragging = false;
    mHeadsUp.dragOffsetY = 0.0f;
    mHeadsUp.expireMs = 0;
    mDirty = true;
}


void WlCairoWindow::openIme(const std::string &uuid, const std::string &initialText,
                            const std::string &placeholder, int maxLen, ImeFinishCallback cb,
                            int initialPage, void *ownerTag) {
    if (!mIme) return;
    mImeOwnerTag = ownerTag;
    mIme->setViewportHint(mLogicalW, mLogicalH);
    mIme->setVoiceCallback(mImeVoiceCb);
    mIme->setActiveChangedCallback(mImeActiveChangedCb);
    mIme->open(uuid, initialText, placeholder, maxLen, std::move(cb), initialPage);
    if (!mIme->isActive()) mImeOwnerTag = nullptr;
    mDirty = true;
}

void WlCairoWindow::closeIme(const std::string &uuid, bool invokeCancel) {
    if (!mIme || !mIme->isActive()) return;
    mIme->close(uuid, invokeCancel);
    if (!mIme->isActive()) mImeOwnerTag = nullptr;
    mDirty = true;
}

bool WlCairoWindow::isImeActive() const {
    return mIme && mIme->isActive();
}

std::string WlCairoWindow::activeImeUuid() const {
    return (mIme && mIme->isActive()) ? mIme->activeUuid() : std::string();
}

void WlCairoWindow::setImeVoiceCallback(ImeVoiceCallback cb) {
    mImeVoiceCb = std::move(cb);
    if (mIme) mIme->setVoiceCallback(mImeVoiceCb);
}

void WlCairoWindow::triggerImeVoiceToggle() {
    if (!mIme || !mIme->isActive() || !mImeVoiceCb) return;
    if (mIme->executeActionForTest("__VOICE_TOGGLE__")) {
        mDirty = true;
    }
}

void WlCairoWindow::setImeActiveChangedCallback(ImeActiveChangedCallback cb) {
    mImeActiveChangedCb = std::move(cb);
    if (mIme) mIme->setActiveChangedCallback(mImeActiveChangedCb);
}

void WlCairoWindow::setImeScanState(bool scanning) {
    if (!mIme) return;
    bool wasActive = mIme->isActive();
    std::string before = mIme->modalSignature();
    mIme->setScanState(scanning);
    if (wasActive && mIme->modalSignature() != before) mDirty = true;
}

void WlCairoWindow::setImeVoiceState(bool recording, bool transcribing) {
    if (!mIme) return;
    bool wasActive = mIme->isActive();
    std::string before = mIme->modalSignature();
    mIme->setVoiceState(recording, transcribing);
    if (wasActive && mIme->modalSignature() != before) mDirty = true;
}

void WlCairoWindow::appendImeText(const std::string &str) {
    if (!mIme || !mIme->isActive()) return;
    std::string before = mIme->modalSignature();
    mIme->appendExternalText(str);
    if (mIme->modalSignature() != before) mDirty = true;
}

void WlCairoWindow::updateImeVoicePartialText(const std::string &str) {
    if (!mIme || !mIme->isActive()) return;
    std::string before = mIme->modalSignature();
    mIme->updateVoicePartialText(str);
    if (mIme->modalSignature() != before) mDirty = true;
}

void WlCairoWindow::commitImeVoiceFinalText(const std::string &str) {
    if (!mIme || !mIme->isActive()) return;
    std::string before = mIme->modalSignature();
    mIme->commitVoiceFinalText(str);
    if (mIme->modalSignature() != before) mDirty = true;
}

void WlCairoWindow::cancelImeVoicePartialText() {
    if (!mIme || !mIme->isActive()) return;
    std::string before = mIme->modalSignature();
    mIme->cancelVoicePartialText();
    if (mIme->modalSignature() != before) mDirty = true;
}

bool WlCairoWindow::hasImeVoicePartialSpan() const {
    return mIme && mIme->hasNonEmptyVoiceSpan();
}

bool WlCairoWindow::isImeVoiceRecording() const {
    return mIme && mIme->isVoiceRecording();
}

std::string WlCairoWindow::imeText() const {
    return (mIme && mIme->isActive()) ? mIme->text() : std::string();
}

void WlCairoWindow::setImeLocalSendHint(const std::string &addr) {
    if (!mIme) return;
    bool wasActive = mIme->isActive();
    std::string before = mIme->modalSignature();
    mIme->setLocalSendHint(addr);
    if (wasActive && mIme->modalSignature() != before) mDirty = true;
}

std::string WlCairoWindow::imeLocalSendHint() const {
    return mIme ? mIme->localSendHint() : std::string();
}

void WlCairoWindow::showImeRemoteTextPrompt(uint64_t requestId, const std::string &source,
                                            const std::string &sender, const std::string &text,
                                            std::function<void(bool)> cb) {
    if (!mIme || !mIme->isActive()) {
        if (cb) cb(false);
        return;
    }
    std::string before = mIme->modalSignature();
    mIme->showRemoteTextPrompt(requestId, source, sender, text, std::move(cb));
    if (mIme->modalSignature() != before) mDirty = true;
}

void WlCairoWindow::dismissImeRemoteTextPrompt(uint64_t requestId) {
    if (!mIme) return;
    std::string before = mIme->modalSignature();
    mIme->dismissRemoteTextPrompt(requestId);
    if (mIme->modalSignature() != before) mDirty = true;
}

bool WlCairoWindow::hasImePendingRemoteText() const {
    return mIme && mIme->isActive() && mIme->hasPendingRemoteText();
}

bool WlCairoWindow::triggerImeActionForDiag(const std::string &action) {
    if (!mIme || !mIme->isActive()) return false;
    std::string before = mIme->modalSignature();
    bool ok = mIme->executeActionForTest(action);
    if (mIme->modalSignature() != before) mDirty = true;
    return ok;
}

void WlCairoWindow::paintImeOverlay(cairo_t *cr) {
    if (!mIme || !mIme->isActive()) return;
    mIme->paint(cr, mLogicalW, mLogicalH);
}

bool WlCairoWindow::handleImeTouch(TouchPhase phase, float lx, float ly) {
    if (!mIme || !mIme->isActive()) return false;
    std::string before = mIme->modalSignature();
    bool handled = mIme->handleTouch(static_cast<int>(phase), lx, ly, mLastTouchMs);
    if (mIme->modalSignature() != before) {
        mDirty = true;
    }
    return handled;
}

namespace {

struct PowerCardDef {
    const char *title;
    const char *sub;
    const char *act;
    double r, g, b;
};

static const PowerCardDef kPowerCards[4] = {
    {"息屏待机", "关闭背光省电", "SCREEN_OFF", 0.07, 0.07, 0.08},
    {"原厂系统", "切换回有道固件", "STOCK", 0.05, 0.16, 0.30},
    {"重启设备", "重新启动 OpenPenOS", "REBOOT", 0.07, 0.07, 0.08},
    {"关机", "安全关闭电源", "POWEROFF", 0.24, 0.06, 0.06},
};

} // namespace

void WlCairoWindow::rebuildPowerMenuButtons() {
    mPowerMenu.buttons.clear();
    const float W = static_cast<float>(std::max(320, mLogicalW));
    const float H = static_cast<float>(std::max(140, mLogicalH));
    const bool compact = (H < 210.0f);
    const float cancelX = W - 104.0f;
    const float cancelY = compact ? 8.0f : 12.0f;
    const float cancelH = compact ? 32.0f : 38.0f;
    mPowerMenu.buttons.push_back(KeyRect{cancelX, cancelY, 84, cancelH, "取消", "CANCEL"});
    float startX = 20.0f, gap = 14.0f;
    float cw = (W - 40.0f - 3 * gap) / 4.0f;
    float cy = compact ? 46.0f : 66.0f;
    float ch = std::max(compact ? 72.0f : 100.0f, H - cy - (compact ? 10.0f : 22.0f));
    for (int i = 0; i < 4; ++i) {
        float cx = startX + i * (cw + gap);
        mPowerMenu.buttons.push_back(KeyRect{cx, cy, cw, ch, kPowerCards[i].title, kPowerCards[i].act});
    }
}

void WlCairoWindow::openPowerMenu(PowerActionCallback cb) {
    mPowerMenu.active = true;
    ++mPowerMenu.openSeq;
    mPowerMenu.pressedAction.clear();
    mPowerMenu.cb = std::move(cb);
    rebuildPowerMenuButtons();
    mDirty = true;
}

void WlCairoWindow::closePowerMenu() {
    mPowerMenu.active = false;
    mPowerMenu.pressedAction.clear();
    mPowerMenu.cb = nullptr;
    mPowerMenu.buttons.clear();
    mDirty = true;
}

void WlCairoWindow::paintPowerMenuOverlay(cairo_t *cr) {
    if (!mPowerMenu.active) return;
    rebuildPowerMenuButtons();

    // Pure-black #000000 backdrop
    cairo_set_source_rgba(cr, 0.0, 0.0, 0.0, 1.0);
    cairo_rectangle(cr, 0, 0, mLogicalW, mLogicalH);
    cairo_fill(cr);

    const float W = static_cast<float>(std::max(320, mLogicalW));
    const float H = static_cast<float>(std::max(140, mLogicalH));
    const bool compact = (H < 210.0f);

    selectUiFontFace(cr, defaultUiFontFamily(), CAIRO_FONT_SLANT_NORMAL, CAIRO_FONT_WEIGHT_BOLD);
    cairo_set_font_size(cr, compact ? 19.0 : 22.0);
    cairo_set_source_rgba(cr, 0.96, 0.96, 0.98, 1.0);
    cairo_move_to(cr, 24.0, compact ? 30.0 : 38.0);
    cairo_show_text(cr, "电源与系统切换");

    // Cancel pill
    const float cancelX = W - 104.0f;
    const float cancelY = compact ? 8.0f : 12.0f;
    const float cancelH = compact ? 32.0f : 38.0f;
    bool cancelPressed = (mPowerMenu.pressedAction == "CANCEL");
    window_internal::windowRoundedRectPath(cr, cancelX, cancelY, 84, cancelH, compact ? 8.0 : 10.0);
    cairo_set_source_rgba(cr, cancelPressed ? 0.22 : 0.10, cancelPressed ? 0.23 : 0.10, cancelPressed ? 0.26 : 0.12, 1.0);
    cairo_fill_preserve(cr);
    cairo_set_source_rgba(cr, cancelPressed ? 0.45 : 0.22, cancelPressed ? 0.46 : 0.22, cancelPressed ? 0.52 : 0.25, 1.0);
    cairo_set_line_width(cr, 1.0);
    cairo_stroke(cr);
    cairo_set_font_size(cr, compact ? 16.0 : 18.0);
    cairo_set_source_rgba(cr, 0.90, 0.90, 0.92, 1.0);
    cairo_move_to(cr, cancelX + 24.0f, cancelY + (compact ? 22.0f : 25.0f));
    cairo_show_text(cr, "取消");

    float startX = 20.0f, gap = 14.0f;
    float cw = (W - 40.0f - 3 * gap) / 4.0f;
    float cy = compact ? 46.0f : 66.0f;
    float ch = std::max(compact ? 72.0f : 100.0f, H - cy - (compact ? 10.0f : 22.0f));
    for (int i = 0; i < 4; ++i) {
        float cx = startX + i * (cw + gap);
        bool pressed = (mPowerMenu.pressedAction == kPowerCards[i].act);
        double boost = pressed ? 0.10 : 0.0;
        window_internal::windowRoundedRectPath(cr, cx, cy, cw, ch, compact ? 10.0 : 14.0);
        cairo_set_source_rgba(cr, std::min(1.0, kPowerCards[i].r + boost),
                              std::min(1.0, kPowerCards[i].g + boost),
                              std::min(1.0, kPowerCards[i].b + boost), 1.0);
        cairo_fill_preserve(cr);
        cairo_set_source_rgba(cr, pressed ? 0.48 : 0.20, pressed ? 0.50 : 0.21, pressed ? 0.56 : 0.24, 1.0);
        cairo_set_line_width(cr, pressed ? 1.5 : 1.0);
        cairo_stroke(cr);

        selectUiFontFace(cr, defaultUiFontFamily(), CAIRO_FONT_SLANT_NORMAL, CAIRO_FONT_WEIGHT_BOLD);
        cairo_set_font_size(cr, compact ? 18.0 : 22.0);
        cairo_text_extents_t ext{};
        cairo_text_extents(cr, kPowerCards[i].title, &ext);
        cairo_set_source_rgba(cr, 0.97, 0.97, 0.99, 1.0);
        cairo_move_to(cr, cx + (cw - ext.width) * 0.5, cy + ch * 0.47);
        cairo_show_text(cr, kPowerCards[i].title);

        selectUiFontFace(cr, defaultUiFontFamily(), CAIRO_FONT_SLANT_NORMAL, CAIRO_FONT_WEIGHT_NORMAL);
        cairo_set_font_size(cr, compact ? 13.0 : 15.0);
        cairo_text_extents(cr, kPowerCards[i].sub, &ext);
        cairo_set_source_rgba(cr, 0.65, 0.66, 0.70, 1.0);
        cairo_move_to(cr, cx + (cw - ext.width) * 0.5, cy + ch * 0.70);
        cairo_show_text(cr, kPowerCards[i].sub);
    }
}

bool WlCairoWindow::handlePowerMenuTouch(TouchPhase phase, float lx, float ly) {
    if (mPowerMenu.buttons.empty()) {
        rebuildPowerMenuButtons();
    }

    auto hitAction = [&](float margin) -> std::string {
        std::string best;
        float bestD2 = margin * margin;
        for (const auto &b : mPowerMenu.buttons) {
            if (lx >= b.x && lx <= b.x + b.w && ly >= b.y && ly <= b.y + b.h) {
                return b.action;
            }
            float cx = std::clamp(lx, b.x, b.x + b.w);
            float cy = std::clamp(ly, b.y, b.y + b.h);
            float d2 = (lx - cx) * (lx - cx) + (ly - cy) * (ly - cy);
            if (d2 <= bestD2) {
                bestD2 = d2;
                best = b.action;
            }
        }
        return best;
    };

    if (phase == TouchPhase::Cancel) {
        mPowerMenu.pressedAction.clear();
        mDirty = true;
        return true;
    }
    if (phase == TouchPhase::Down) {
        mPowerMenu.downX = lx;
        mPowerMenu.downY = ly;
        mPowerMenu.pressedAction = hitAction(8.0f);
        mDirty = true;
        return true;
    }
    if (phase == TouchPhase::Move) {
        if (std::hypot(lx - mPowerMenu.downX, ly - mPowerMenu.downY) > 20.0f) {
            std::string cur = hitAction(6.0f);
            if (cur != mPowerMenu.pressedAction) {
                mPowerMenu.pressedAction = cur;
                mDirty = true;
            }
        }
        return true;
    }
    if (phase == TouchPhase::Up) {
        std::string action;
        if (std::hypot(lx - mPowerMenu.downX, ly - mPowerMenu.downY) <= 20.0f && !mPowerMenu.pressedAction.empty()) {
            action = mPowerMenu.pressedAction;
        } else {
            action = hitAction(8.0f);
            if (!mPowerMenu.pressedAction.empty() && action != mPowerMenu.pressedAction) {
                action.clear();
            }
        }
        mPowerMenu.pressedAction.clear();
        mDirty = true;
        if (!action.empty()) {
            auto cb = mPowerMenu.cb;
            closePowerMenu();
            if (cb) {
                if (action == "SCREEN_OFF") cb(PowerAction::ScreenOff);
                else if (action == "STOCK") cb(PowerAction::SwitchStock);
                else if (action == "REBOOT") cb(PowerAction::Reboot);
                else if (action == "POWEROFF") cb(PowerAction::PowerOff);
                else cb(PowerAction::Cancel);
            }
        }
        return true;
    }
    return true;
}

void WlCairoWindow::showIntentChooser(const std::string &title,
                                      const std::vector<IntentChooserItem> &items,
                                      bool allowDefaultToggle,
                                      IntentChooserCallback cb) {
    if (mIntentChooser.active && mIntentChooser.cb) {
        auto oldCb = std::move(mIntentChooser.cb);
        mIntentChooser.cb = nullptr;
        oldCb(-1, false);
    }
    mIntentChooser.active = true;
    ++mIntentChooser.openSeq;
    mIntentChooser.title = title.empty() ? "打开方式" : title;
    mIntentChooser.items = items;
    mIntentChooser.allowDefaultToggle = allowDefaultToggle;
    mIntentChooser.alwaysChecked = false;
    mIntentChooser.scrollX = 0.0f;
    mIntentChooser.maxScrollX = 0.0f;
    mIntentChooser.dragging = false;
    mIntentChooser.pressedIdx = -1;
    mIntentChooser.cb = std::move(cb);
    mDirty = true;
}

void WlCairoWindow::closeIntentChooser(bool invokeCancel) {
    if (!mIntentChooser.active) return;
    auto cb = std::move(mIntentChooser.cb);
    mIntentChooser.active = false;
    mIntentChooser.items.clear();
    mIntentChooser.pressedIdx = -1;
    mIntentChooser.dragging = false;
    mIntentChooser.scrollX = 0.0f;
    mIntentChooser.maxScrollX = 0.0f;
    mIntentChooser.cb = nullptr;
    mDirty = true;
    if (invokeCancel && cb) {
        cb(-1, false);
    }
}

void WlCairoWindow::paintIntentChooserOverlay(cairo_t *cr) {
    if (!mIntentChooser.active) return;

    cairo_set_source_rgba(cr, 0.0, 0.0, 0.0, 1.0);
    cairo_rectangle(cr, 0, 0, mLogicalW, mLogicalH);
    cairo_fill(cr);

    const float W = static_cast<float>(std::max(320, mLogicalW));
    const float H = static_cast<float>(std::max(140, mLogicalH));
    const bool compact = (H < 210.0f);

    const float padX = 20.0f;
    const float headerY = compact ? 8.0f : 12.0f;
    const float pillH = compact ? 30.0f : 34.0f;
    const float cancelW = 76.0f;
    const float cancelX = W - padX - cancelW;
    const float alwaysW = mIntentChooser.allowDefaultToggle ? 88.0f : 0.0f;
    const float alwaysX = mIntentChooser.allowDefaultToggle ? (cancelX - 10.0f - alwaysW) : cancelX;
    const float titleMaxW = std::max(80.0f, alwaysX - padX - 12.0f);

    // Header Title (clipped)
    cairo_save(cr);
    cairo_rectangle(cr, padX, headerY, titleMaxW, pillH);
    cairo_clip(cr);
    selectUiFontFace(cr, defaultUiFontFamily(), CAIRO_FONT_SLANT_NORMAL, CAIRO_FONT_WEIGHT_BOLD);
    cairo_set_font_size(cr, compact ? 17.0 : 20.0);
    cairo_set_source_rgba(cr, 0.96, 0.97, 0.99, 1.0);
    cairo_move_to(cr, padX, headerY + (compact ? 21.0 : 24.0));
    cairo_show_text(cr, mIntentChooser.title.c_str());
    cairo_restore(cr);

    // Optional "[ ] 始终" toggle pill
    if (mIntentChooser.allowDefaultToggle) {
        bool on = mIntentChooser.alwaysChecked;
        bool pressed = (mIntentChooser.pressedIdx == -3);
        window_internal::windowRoundedRectPath(cr, alwaysX, headerY, alwaysW, pillH, pillH * 0.5);
        if (on) {
            cairo_set_source_rgba(cr, 0.16, 0.28, 0.45, 1.0);
        } else {
            cairo_set_source_rgba(cr, pressed ? 0.20 : 0.10, pressed ? 0.22 : 0.11, pressed ? 0.26 : 0.13, 1.0);
        }
        cairo_fill_preserve(cr);
        cairo_set_source_rgba(cr, on ? 0.52 : 0.26, on ? 0.72 : 0.28, on ? 0.98 : 0.32, 1.0);
        cairo_set_line_width(cr, 1.0);
        cairo_stroke(cr);

        selectUiFontFace(cr, defaultUiFontFamily(), CAIRO_FONT_SLANT_NORMAL, CAIRO_FONT_WEIGHT_NORMAL);
        cairo_set_font_size(cr, compact ? 13.0 : 14.0);
        cairo_set_source_rgba(cr, on ? 0.92 : 0.80, on ? 0.96 : 0.82, 0.99, 1.0);
        cairo_move_to(cr, alwaysX + 14.0f, headerY + (compact ? 20.0 : 22.0));
        cairo_show_text(cr, on ? "✓ 始终" : "仅这次");
    }

    // Cancel pill
    {
        bool pressed = (mIntentChooser.pressedIdx == -2);
        window_internal::windowRoundedRectPath(cr, cancelX, headerY, cancelW, pillH, pillH * 0.5);
        cairo_set_source_rgba(cr, pressed ? 0.22 : 0.10, pressed ? 0.23 : 0.10, pressed ? 0.26 : 0.12, 1.0);
        cairo_fill_preserve(cr);
        cairo_set_source_rgba(cr, pressed ? 0.45 : 0.24, pressed ? 0.46 : 0.24, pressed ? 0.52 : 0.28, 1.0);
        cairo_set_line_width(cr, 1.0);
        cairo_stroke(cr);

        selectUiFontFace(cr, defaultUiFontFamily(), CAIRO_FONT_SLANT_NORMAL, CAIRO_FONT_WEIGHT_NORMAL);
        cairo_set_font_size(cr, compact ? 14.0 : 15.0);
        cairo_set_source_rgba(cr, 0.92, 0.93, 0.96, 1.0);
        cairo_text_extents_t ext{};
        cairo_text_extents(cr, "取消", &ext);
        cairo_move_to(cr, cancelX + (cancelW - ext.width) * 0.5, headerY + (compact ? 20.0 : 22.0));
        cairo_show_text(cr, "取消");
    }

    const size_t count = mIntentChooser.items.size();
    const float gap = 12.0f;
    const float listTop = compact ? 46.0f : 58.0f;
    const float cardH = std::max(compact ? 74.0f : 112.0f, H - listTop - (compact ? 10.0f : 18.0f));
    const float visibleW = W - padX * 2.0f;
    const float cardW = (count <= 3)
                            ? std::max(140.0f, (visibleW - gap * static_cast<float>(std::max<size_t>(1, count) - 1)) /
                                                   static_cast<float>(std::max<size_t>(1, count)))
                            : std::max(168.0f, (visibleW - gap * 2.0f) / 3.2f);
    const float totalContentW = (count > 0)
                                    ? (static_cast<float>(count) * cardW + static_cast<float>(count - 1) * gap)
                                    : 0.0f;
    mIntentChooser.maxScrollX = std::max(0.0f, totalContentW - visibleW);
    mIntentChooser.scrollX = std::clamp(mIntentChooser.scrollX, 0.0f, mIntentChooser.maxScrollX);

    cairo_save(cr);
    cairo_rectangle(cr, padX, listTop, visibleW, cardH);
    cairo_clip(cr);

    for (size_t i = 0; i < count; ++i) {
        const auto &it = mIntentChooser.items[i];
        float cx = padX + static_cast<float>(i) * (cardW + gap) - mIntentChooser.scrollX;
        if (cx + cardW < padX || cx > W - padX) continue;

        bool pressed = (mIntentChooser.pressedIdx == static_cast<int>(i));
        double boost = pressed ? 0.08 : 0.0;
        window_internal::windowRoundedRectPath(cr, cx, listTop, cardW, cardH, compact ? 12.0 : 16.0);
        cairo_set_source_rgba(cr, 0.11 + boost, 0.12 + boost, 0.15 + boost, 1.0);
        cairo_fill_preserve(cr);
        cairo_set_source_rgba(cr, pressed ? 0.55 : 0.24, pressed ? 0.72 : 0.26, pressed ? 0.98 : 0.30, 1.0);
        cairo_set_line_width(cr, pressed ? 1.6 : 1.0);
        cairo_stroke(cr);

        const float iconSz = compact ? 32.0f : 42.0f;
        const float iconX = cx + (cardW - iconSz) * 0.5f;
        const float iconY = listTop + (compact ? 10.0f : 14.0f);
        cairo_surface_t *iconSurf = (!it.iconPath.empty()) ? resolveImageSurface(it.iconPath, nullptr) : nullptr;
        if (iconSurf && cairo_surface_status(iconSurf) == CAIRO_STATUS_SUCCESS) {
            int iw = cairo_image_surface_get_width(iconSurf);
            int ih = cairo_image_surface_get_height(iconSurf);
            if (iw > 0 && ih > 0) {
                cairo_save(cr);
                window_internal::windowRoundedRectPath(cr, iconX, iconY, iconSz, iconSz, 8.0);
                cairo_clip(cr);
                cairo_translate(cr, iconX, iconY);
                cairo_scale(cr, static_cast<double>(iconSz) / iw, static_cast<double>(iconSz) / ih);
                cairo_set_source_surface(cr, iconSurf, 0, 0);
                cairo_paint(cr);
                cairo_restore(cr);
            }
        } else {
            window_internal::windowRoundedRectPath(cr, iconX, iconY, iconSz, iconSz, 8.0);
            cairo_set_source_rgba(cr, 0.22, 0.36, 0.58, 1.0);
            cairo_fill(cr);
            selectUiFontFace(cr, defaultUiFontFamily(), CAIRO_FONT_SLANT_NORMAL, CAIRO_FONT_WEIGHT_BOLD);
            cairo_set_font_size(cr, compact ? 15.0 : 18.0);
            cairo_set_source_rgba(cr, 0.95, 0.97, 1.0, 1.0);
            std::string initial = it.appName.empty() ? "A" : it.appName.substr(0, 1);
            cairo_text_extents_t ext{};
            cairo_text_extents(cr, initial.c_str(), &ext);
            cairo_move_to(cr, iconX + (iconSz - ext.width) * 0.5, iconY + (iconSz + ext.height) * 0.5);
            cairo_show_text(cr, initial.c_str());
        }

        cairo_save(cr);
        cairo_rectangle(cr, cx + 8.0f, iconY + iconSz + 4.0f, cardW - 16.0f, cardH - (iconY + iconSz - listTop) - 6.0f);
        cairo_clip(cr);
        selectUiFontFace(cr, defaultUiFontFamily(), CAIRO_FONT_SLANT_NORMAL, CAIRO_FONT_WEIGHT_BOLD);
        cairo_set_font_size(cr, compact ? 14.0 : 16.0);
        cairo_set_source_rgba(cr, 0.95, 0.96, 0.98, 1.0);
        cairo_text_extents_t tExt{};
        cairo_text_extents(cr, it.appName.c_str(), &tExt);
        float tx = cx + std::max(8.0f, (cardW - static_cast<float>(tExt.width)) * 0.5f);
        float ty = iconY + iconSz + (compact ? 18.0f : 22.0f);
        cairo_move_to(cr, tx, ty);
        cairo_show_text(cr, it.appName.c_str());

        if (!it.subtitle.empty()) {
            selectUiFontFace(cr, defaultUiFontFamily(), CAIRO_FONT_SLANT_NORMAL, CAIRO_FONT_WEIGHT_NORMAL);
            cairo_set_font_size(cr, compact ? 11.0 : 12.5);
            cairo_set_source_rgba(cr, 0.68, 0.72, 0.78, 1.0);
            cairo_text_extents_t sExt{};
            cairo_text_extents(cr, it.subtitle.c_str(), &sExt);
            float sx = cx + std::max(8.0f, (cardW - static_cast<float>(sExt.width)) * 0.5f);
            cairo_move_to(cr, sx, ty + (compact ? 15.0f : 18.0f));
            cairo_show_text(cr, it.subtitle.c_str());
        }
        cairo_restore(cr);
    }
    cairo_restore(cr);
}

bool WlCairoWindow::handleIntentChooserTouch(TouchPhase phase, float lx, float ly) {
    if (!mIntentChooser.active) return false;

    const float W = static_cast<float>(std::max(320, mLogicalW));
    const float H = static_cast<float>(std::max(140, mLogicalH));
    const bool compact = (H < 210.0f);
    const float padX = 20.0f;
    const float headerY = compact ? 8.0f : 12.0f;
    const float pillH = compact ? 30.0f : 34.0f;
    const float cancelW = 76.0f;
    const float cancelX = W - padX - cancelW;
    const float alwaysW = mIntentChooser.allowDefaultToggle ? 88.0f : 0.0f;
    const float alwaysX = mIntentChooser.allowDefaultToggle ? (cancelX - 10.0f - alwaysW) : cancelX;
    const float listTop = compact ? 46.0f : 58.0f;
    const float cardH = std::max(compact ? 74.0f : 112.0f, H - listTop - (compact ? 10.0f : 18.0f));
    const float visibleW = W - padX * 2.0f;
    const size_t count = mIntentChooser.items.size();
    const float gap = 12.0f;
    const float cardW = (count <= 3)
                            ? std::max(140.0f, (visibleW - gap * static_cast<float>(std::max<size_t>(1, count) - 1)) /
                                                   static_cast<float>(std::max<size_t>(1, count)))
                            : std::max(168.0f, (visibleW - gap * 2.0f) / 3.2f);

    auto hitTarget = [&]() -> int {
        if (ly >= headerY - 6.0f && ly <= headerY + pillH + 6.0f) {
            if (lx >= cancelX - 6.0f && lx <= cancelX + cancelW + 6.0f) return -2;
            if (mIntentChooser.allowDefaultToggle &&
                lx >= alwaysX - 6.0f && lx <= alwaysX + alwaysW + 6.0f) return -3;
        }
        if (lx >= padX && lx <= W - padX && ly >= listTop && ly <= listTop + cardH) {
            float contentX = (lx - padX) + mIntentChooser.scrollX;
            for (size_t i = 0; i < count; ++i) {
                float cx = static_cast<float>(i) * (cardW + gap);
                if (contentX >= cx && contentX <= cx + cardW) {
                    return static_cast<int>(i);
                }
            }
        }
        return -1;
    };

    if (phase == TouchPhase::Cancel) {
        mIntentChooser.pressedIdx = -1;
        mIntentChooser.dragging = false;
        mDirty = true;
        return true;
    }
    if (phase == TouchPhase::Down) {
        mIntentChooser.downX = mIntentChooser.lastX = lx;
        mIntentChooser.downY = ly;
        mIntentChooser.dragging = false;
        mIntentChooser.pressedIdx = hitTarget();
        mDirty = true;
        return true;
    }
    if (phase == TouchPhase::Move) {
        if (mIntentChooser.maxScrollX > 0.5f &&
            (mIntentChooser.dragging || std::fabs(lx - mIntentChooser.downX) > 10.0f)) {
            mIntentChooser.dragging = true;
            mIntentChooser.pressedIdx = -1;
            float dx = lx - mIntentChooser.lastX;
            mIntentChooser.scrollX = std::clamp(mIntentChooser.scrollX - dx, 0.0f, mIntentChooser.maxScrollX);
            mDirty = true;
        }
        mIntentChooser.lastX = lx;
        return true;
    }
    if (phase == TouchPhase::Up) {
        int target = mIntentChooser.dragging ? -1 : hitTarget();
        if (target == -1 && !mIntentChooser.dragging &&
            std::hypot(lx - mIntentChooser.downX, ly - mIntentChooser.downY) <= 18.0f) {
            target = mIntentChooser.pressedIdx;
        }
        mIntentChooser.pressedIdx = -1;
        mIntentChooser.dragging = false;
        mDirty = true;
        if (target == -3 && mIntentChooser.allowDefaultToggle) {
            mIntentChooser.alwaysChecked = !mIntentChooser.alwaysChecked;
            return true;
        }
        if (target == -2) {
            closeIntentChooser(/*invokeCancel=*/true);
            return true;
        }
        if (target >= 0 && static_cast<size_t>(target) < count) {
            bool setDef = mIntentChooser.allowDefaultToggle && mIntentChooser.alwaysChecked;
            auto cb = std::move(mIntentChooser.cb);
            mIntentChooser.cb = nullptr;
            closeIntentChooser(/*invokeCancel=*/false);
            if (cb) cb(target, setDef);
            return true;
        }
        return true;
    }
    return true;
}

void WlCairoWindow::paintToastOverlay(cairo_t *cr) {
    if (mToast.text.empty()) return;
    selectUiFontFace(cr, defaultUiFontFamily(), CAIRO_FONT_SLANT_NORMAL, CAIRO_FONT_WEIGHT_NORMAL);
    cairo_set_font_size(cr, 19.0);
    cairo_text_extents_t ext{};
    cairo_text_extents(cr, mToast.text.c_str(), &ext);
    cairo_font_extents_t fext{};
    cairo_font_extents(cr, &fext);

    double tw = std::min<double>(mLogicalW - 48.0, (ext.x_advance > 0 ? ext.x_advance : ext.width) + 36.0);
    double th = 42.0;
    double tx = (mLogicalW - tw) * 0.5;
    double ty = mLogicalH - th - 16.0;

    window_internal::windowRoundedRectPath(cr, tx, ty, tw, th, 21.0);
    cairo_set_source_rgba(cr, 0.08, 0.08, 0.10, 0.96);
    cairo_fill_preserve(cr);
    cairo_set_source_rgba(cr, 0.25, 0.26, 0.30, 1.0);
    cairo_set_line_width(cr, 1.0);
    cairo_stroke(cr);

    cairo_save(cr);
    cairo_rectangle(cr, tx + 14.0, ty, tw - 28.0, th);
    cairo_clip(cr);
    cairo_set_source_rgba(cr, 0.97, 0.97, 0.99, 1.0);
    double textX = tx + std::max(14.0, (tw - (ext.x_advance > 0 ? ext.x_advance : ext.width)) * 0.5);
    double textY = ty + (th + fext.ascent - fext.descent) * 0.5;
    cairo_move_to(cr, textX, textY);
    cairo_show_text(cr, mToast.text.c_str());
    cairo_restore(cr);
}

void WlCairoWindow::headsUpBounds(double &outX, double &outY, double &outW, double &outH) const {
    outW = std::clamp(static_cast<double>(mLogicalW) * 0.56, 280.0, 480.0);
    outH = 44.0;
    outX = (static_cast<double>(mLogicalW) - outW) * 0.5;
    outY = 6.0 + static_cast<double>(mHeadsUp.dragOffsetY);
}

std::string WlCairoWindow::hudOverlaySignature() const {
    std::string sig = mToast.text;
    if (mHeadsUp.active) {
        sig += "|HU:" + std::to_string(mHeadsUp.id) + ":" + mHeadsUp.title + ":" +
               mHeadsUp.body + ":" + std::to_string(static_cast<int>(std::lround(mHeadsUp.dragOffsetY)));
    }
    return sig;
}

void WlCairoWindow::paintHeadsUpOverlay(cairo_t *cr) {
    if (!mHeadsUp.active) return;
    double bx = 0.0, by = 0.0, bw = 0.0, bh = 0.0;
    headsUpBounds(bx, by, bw, bh);
    if (by + bh <= 0.0) return;

    cairo_save(cr);
    window_internal::windowRoundedRectPath(cr, bx, by, bw, bh, bh * 0.5);
    cairo_set_source_rgba(cr, 0.118, 0.122, 0.145, 0.96); // #1E1F25
    cairo_fill_preserve(cr);
    cairo_set_source_rgba(cr, 0.267, 0.278, 0.310, 1.0); // #44474F
    cairo_set_line_width(cr, 1.2);
    cairo_stroke(cr);

    // M3 primary accent indicator dot
    cairo_new_sub_path(cr);
    cairo_arc(cr, bx + 20.0, by + bh * 0.5, 5.0, 0.0, 2.0 * M_PI);
    cairo_set_source_rgba(cr, 0.659, 0.780, 0.980, 1.0); // #A8C7FA
    cairo_fill(cr);

    const double textX = bx + 34.0;
    const double textMaxW = std::max(40.0, bw - 50.0);
    cairo_rectangle(cr, textX, by + 2.0, textMaxW, bh - 4.0);
    cairo_clip(cr);

    const std::string header = mHeadsUp.appName.empty()
                                   ? mHeadsUp.title
                                   : (mHeadsUp.title.empty() ? mHeadsUp.appName : (mHeadsUp.appName + " · " + mHeadsUp.title));
    if (!mHeadsUp.body.empty()) {
        selectUiFontFace(cr, defaultUiFontFamily(), CAIRO_FONT_SLANT_NORMAL, CAIRO_FONT_WEIGHT_BOLD);
        cairo_set_font_size(cr, 14.0);
        cairo_set_source_rgba(cr, 0.886, 0.886, 0.914, 1.0); // #E2E2E9
        cairo_move_to(cr, textX, by + 18.0);
        cairo_show_text(cr, header.c_str());

        selectUiFontFace(cr, defaultUiFontFamily(), CAIRO_FONT_SLANT_NORMAL, CAIRO_FONT_WEIGHT_NORMAL);
        cairo_set_font_size(cr, 12.5);
        cairo_set_source_rgba(cr, 0.769, 0.776, 0.816, 1.0); // #C4C6D0
        cairo_move_to(cr, textX, by + 35.0);
        cairo_show_text(cr, mHeadsUp.body.c_str());
    } else {
        selectUiFontFace(cr, defaultUiFontFamily(), CAIRO_FONT_SLANT_NORMAL, CAIRO_FONT_WEIGHT_BOLD);
        cairo_set_font_size(cr, 15.0);
        cairo_set_source_rgba(cr, 0.886, 0.886, 0.914, 1.0);
        cairo_move_to(cr, textX, by + 27.0);
        cairo_show_text(cr, header.c_str());
    }
    cairo_restore(cr);
}

void WlCairoWindow::paintHudOverlays(cairo_t *cr) {
    paintHeadsUpOverlay(cr);
    paintToastOverlay(cr);
}

bool WlCairoWindow::handleHeadsUpTouch(TouchPhase phase, float lx, float ly) {
    if (!mHeadsUp.active) return false;
    double bx = 0.0, by = 0.0, bw = 0.0, bh = 0.0;
    headsUpBounds(bx, by, bw, bh);

    if (phase == TouchPhase::Down) {
        if (lx >= bx - 6.0 && lx <= bx + bw + 6.0 && ly >= 0.0 && ly <= by + bh + 8.0) {
            mHeadsUp.dragging = true;
            mHeadsUp.downX = lx;
            mHeadsUp.downY = ly;
            mHeadsUp.dragOffsetY = 0.0f;
            mDirty = true;
            return true;
        }
        return false;
    }
    if (!mHeadsUp.dragging) return false;

    if (phase == TouchPhase::Move) {
        float dy = ly - mHeadsUp.downY;
        mHeadsUp.dragOffsetY = (dy < 0.0f) ? std::max(-48.0f, dy) : 0.0f;
        mDirty = true;
        return true;
    }

    mHeadsUp.dragging = false;
    float dx = lx - mHeadsUp.downX;
    float dy = ly - mHeadsUp.downY;
    if (phase == TouchPhase::Cancel || dy <= -12.0f) {
        dismissHeadsUpBanner();
        return true;
    }
    if (std::fabs(dx) < 16.0f && std::fabs(dy) < 16.0f) {
        std::string url = mHeadsUp.actionUrl;
        auto cb = mHeadsUpActionCb;
        dismissHeadsUpBanner();
        if (cb && !url.empty()) cb(url);
        return true;
    }
    mHeadsUp.dragOffsetY = 0.0f;
    mDirty = true;
    return true;
}


} // namespace openfalcon
