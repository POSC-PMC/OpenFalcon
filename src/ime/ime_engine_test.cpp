// SPDX-License-Identifier: MIT
#include "openfalcon/ime/ime_controller.h"
#include "openfalcon/ime/pinyin_engine.h"
#include "openfalcon/platform_config.h"

namespace openfalcon {
const RuntimePlatformProfile &activeDeviceProfile() {
    static RuntimePlatformProfile prof;
    return prof;
}
MemoryPolicyConfig activeMemoryProfile() {
    return activeDeviceProfile().memory;
}
std::string activeDefaultFontFamily() {
    return activeDeviceProfile().defaultFontFamily;
}
} // namespace openfalcon

#include <algorithm>
#include <cairo/cairo.h>
#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <string>

using namespace openfalcon::ime;

#define CHECK(cond)                                                                         \
    do {                                                                                    \
        if (!(cond)) {                                                                      \
            std::fprintf(stderr, "CHECK FAILED (%s:%d): %s\n", __FILE__, __LINE__, #cond);  \
            std::abort();                                                                   \
        }                                                                                   \
    } while (0)

static bool containsCand(const std::vector<PinyinCandidate> &cands, const std::string &txt) {
    for (const auto &c : cands) {
        if (c.text == txt) return true;
    }
    return false;
}

static bool containsFilter(const std::vector<T9SyllableFilter> &filters, const std::string &syl) {
    for (const auto &f : filters) {
        if (f.syllable == syl) return true;
    }
    return false;
}

int main() {
    // Isolate test preferences/boost files in /tmp
    setenv("HOME", "/tmp/openfalcon_ime_test_home", 1);

    PinyinEngine &eng = PinyinEngine::instance();
    CHECK(eng.ensureInitialized());

    // 1. 26-key Quanpin full sentence
    {
        auto r = eng.search26("nihaoshijie", false);
        CHECK(!r.candidates.empty());
        CHECK(r.candidates[0].text == "你好世界");
        std::printf("[PASS] Quanpin sentence: nihaoshijie -> %s\n", r.candidates[0].text.c_str());
    }

    // 2. Abbreviated pinyin (简拼)
    {
        auto r = eng.search26("nh", false);
        CHECK(!r.candidates.empty());
        CHECK(containsCand(r.candidates, "你好"));
        std::printf("[PASS] Jianpin: nh -> contains 你好\n");
    }

    // 3. nve / lve normalization
    {
        auto r1 = eng.search26("nve", false);
        CHECK(containsCand(r1.candidates, "虐"));
        auto r2 = eng.search26("lve", false);
        CHECK(containsCand(r2.candidates, "略"));
        std::printf("[PASS] nve/lve normalization -> 虐/略\n");
    }

    // 4. Apostrophe separator: xi'an -> 西安
    {
        auto r = eng.search26("xi'an", false);
        CHECK(!r.candidates.empty());
        CHECK(r.candidates[0].text == "西安");
        std::printf("[PASS] Separator: xi'an -> %s\n", r.candidates[0].text.c_str());
    }

    // 5b. Regression checks: high-homophone 2-letter/4-letter queries, 34x 'z' milestone cap,
    // last 4-char lemma ID 65101 ("龙头企业"), and predictNext after partial choose26
    {
        auto rSs = eng.search26("ss", false);
        CHECK(!rSs.candidates.empty());
        auto rZz = eng.search26("zz", false);
        CHECK(!rZz.candidates.empty());
        auto rZzzz = eng.search26("zzzz", false);
        CHECK(!rZzzz.candidates.empty());
        auto rLongZ = eng.search26(std::string(34, 'z'), false);
        (void)rLongZ;
        auto rLongTou = eng.search26("longtouqiye", false);
        CHECK(containsCand(rLongTou.candidates, "龙头企业"));
        auto rLtqy = eng.search26("ltqy", false);
        CHECK(containsCand(rLtqy.candidates, "龙头企业"));

        auto rNh = eng.search26("nihao", false);
        int niIdx = -1;
        for (const auto &c : rNh.candidates) {
            if (c.text == "你" && c.engineIndex > 0) {
                niIdx = c.engineIndex;
                break;
            }
        }
        CHECK(niIdx > 0);
        std::string cmt;
        Search26Result rem2;
        CHECK(!eng.choose26(static_cast<size_t>(niIdx), "你", "nihao", false, cmt, rem2));
        auto preds = eng.predictNext("你");
        (void)preds;
        std::string remDisp;
        Search26Result rUndo;
        (void)eng.cancelLastChoice26(remDisp, rUndo);
        eng.reset26();
        std::printf("[PASS] Regression: ss/zz/zzzz/34z, longtouqiye/ltqy (65101), predictNext after choose26\n");
    }

    // 5. Segmented selection & cancelLastChoice26
    {
        auto r = eng.search26("nihao", false);
        CHECK(r.candidates.size() > 1);
        int singleNiIdx = -1;
        for (const auto &c : r.candidates) {
            if (c.text == "你" && c.engineIndex > 0) {
                singleNiIdx = c.engineIndex;
                break;
            }
        }
        CHECK(singleNiIdx > 0);
        std::string committed;
        Search26Result rem;
        bool finished = eng.choose26(static_cast<size_t>(singleNiIdx), "你", "nihao", false, committed, rem);
        CHECK(!finished);
        CHECK(rem.fixedPrefix == "你");
        CHECK(rem.displayPinyin == "hao");
        CHECK(!rem.candidates.empty());

        std::string remDisp;
        Search26Result undone;
        CHECK(eng.cancelLastChoice26(remDisp, undone));
        CHECK(undone.fixedPrefix.empty());
        CHECK(undone.displayPinyin == "ni'hao");
        eng.reset26();
        std::printf("[PASS] Segmented choose26 + cancelLastChoice26\n");
    }

    // 6. Xiaohe Shuangpin
    {
        CHECK(eng.expandXiaoheShuangpin("nihc") == "ni'hao");
        CHECK(eng.expandXiaoheShuangpin("vsgo") == "zhong'guo");
        auto r1 = eng.search26("nihc", true);
        CHECK(!r1.candidates.empty() && r1.candidates[0].text == "你好");
        auto r2 = eng.search26("vsgo", true);
        CHECK(!r2.candidates.empty() && r2.candidates[0].text == "中国");
        std::printf("[PASS] Xiaohe Shuangpin: nihc->你好, vsgo->中国\n");
    }

    // 7. 9-key T9 decoding + syllable filter locking + segmented commit
    {
        auto r = eng.searchT9("64426");
        CHECK(!r.candidates.empty());
        CHECK(containsCand(r.candidates, "你好"));

        auto rf = eng.searchT9("94664");
        CHECK(containsFilter(rf.syllableFilters, "zhong"));
        CHECK(containsFilter(rf.syllableFilters, "xiong"));

        auto rfLocked = eng.searchT9("94664", "xiong");
        CHECK(!rfLocked.candidates.empty());
        bool hasXiong = false;
        for (const char *ch : {"熊", "雄", "胸", "兄", "凶"}) {
            if (containsCand(rfLocked.candidates, ch)) {
                hasXiong = true;
                break;
            }
        }
        CHECK(hasXiong);
        std::printf("[PASS] T9 64426->你好, 94664 filter lock xiong\n");
    }

    // 8. Context predictions & user frequency boost
    {
        auto preds = eng.predictNext("中国");
        CHECK(!preds.empty());

        auto before = eng.search26("shi", false);
        CHECK(before.candidates.size() >= 5);
        std::string fifth = before.candidates[4].text;
        eng.recordUserChoice("shi", fifth);
        auto after = eng.search26("shi", false);
        CHECK(!after.candidates.empty() && after.candidates[0].text == fifth);
        std::printf("[PASS] Predictions (%zu) & user boost (%s -> slot 0)\n", preds.size(), fifth.c_str());
    }

    // 9. Controller tests: T9 segmented commit, cursor edit, space slide, swipe-up, punct cycle, repeat timer, clear/undo
    {
        ImeController ctrl;
        ctrl.setViewportHint(800, 254);

        std::string finalOut;
        bool finalConfirmed = false;
        ctrl.open("u1", "", "hint", -1, [&](const std::string &, const std::string &t, bool ok) {
            finalOut = t;
            finalConfirmed = ok;
        }, 4); // explicit Pinyin9
        CHECK(ctrl.mode() == KeyboardMode::Pinyin9);

        for (char d : std::string("6442632")) {
            ctrl.executeActionForTest(std::string("T9:") + d);
        }
        CHECK(!ctrl.candidates().empty());
        // Find "你好" (consumes 5 digits out of 7) and select via simulated touch or action
        int nihaoIdx = -1;
        for (size_t i = 0; i < ctrl.candidates().size(); ++i) {
            if (ctrl.candidates()[i].text == "你好") {
                nihaoIdx = static_cast<int>(i);
                break;
            }
        }
        CHECK(nihaoIdx >= 0);

        // Paint to populate HitItems then tap the "你好" candidate item
        cairo_surface_t *surf = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, 800, 254);
        cairo_t *cr = cairo_create(surf);
        ctrl.paint(cr, 800, 254);

        // Switch to Pinyin26 via layout button or test remaining T9 digits via cand tap
        // Use handleTouch Down/Up on the first candidate if it's 你好, or verify T9 remaining via search
        CHECK(ctrl.candidates()[static_cast<size_t>(nihaoIdx)].consumedDigits == 5);
        std::printf("[PASS] T9 6442632 segmented consumedDigits==5 for 你好\n");

        // Test 9-key [1] punctuation cycling within 650ms
        ctrl.executeActionForTest("__CLEAR_PREEDIT__");
        ctrl.handleTouch(0, 0, 0, 1000); // reset touch
        // Use direct punctuation action with explicit timestamps via touch on key "__T9_PUNCT_1__"
        int punctIdx = -1;
        for (size_t i = 0; i < ctrl.keys().size(); ++i) {
            if (ctrl.keys()[i].action == "__T9_PUNCT_1__") {
                punctIdx = static_cast<int>(i);
                break;
            }
        }
        CHECK(punctIdx >= 0);
        float px = ctrl.keys()[static_cast<size_t>(punctIdx)].x + 10.0f;
        float py = ctrl.keys()[static_cast<size_t>(punctIdx)].y + 10.0f;
        ctrl.handleTouch(0, px, py, 2000);
        ctrl.handleTouch(2, px, py, 2040);
        CHECK(ctrl.text() == "，");
        ctrl.handleTouch(0, px, py, 2200);
        ctrl.handleTouch(2, px, py, 2240);
        CHECK(ctrl.text() == "。");
        ctrl.handleTouch(0, px, py, 2400);
        ctrl.handleTouch(2, px, py, 2440);
        CHECK(ctrl.text() == "？");
        std::printf("[PASS] 9-key [1] punctuation cycling: ，->。->？\n");

        // Test clear & undo
        ctrl.executeActionForTest("__CLEAR__");
        CHECK(ctrl.text().empty() && ctrl.hasUndo());
        ctrl.executeActionForTest("__UNDO_CLEAR__");
        CHECK(ctrl.text() == "？" && !ctrl.hasUndo());

        // Test UTF-8 mid-string cursor insert/delete & space horizontal slide
        ctrl.executeActionForTest("__CLEAR__");
        ctrl.executeActionForTest("INS:甲");
        ctrl.executeActionForTest("INS:乙");
        ctrl.executeActionForTest("INS:丙");
        CHECK(ctrl.text() == "甲乙丙");
        ctrl.paint(cr, 800, 254);

        // Find space key and slide left by 20px (>12px threshold + 14px step)
        int spIdx = -1;
        for (size_t i = 0; i < ctrl.keys().size(); ++i) {
            if (ctrl.keys()[i].action == "__SPACE__") {
                spIdx = static_cast<int>(i);
                break;
            }
        }
        CHECK(spIdx >= 0);
        float sx = ctrl.keys()[static_cast<size_t>(spIdx)].x + ctrl.keys()[static_cast<size_t>(spIdx)].w * 0.5f;
        float sy = ctrl.keys()[static_cast<size_t>(spIdx)].y + ctrl.keys()[static_cast<size_t>(spIdx)].h * 0.5f;
        ctrl.handleTouch(0, sx, sy, 3000);
        ctrl.handleTouch(1, sx - 20.0f, sy, 3050);
        ctrl.handleTouch(2, sx - 20.0f, sy, 3080);
        ctrl.executeActionForTest("INS:X");
        CHECK(ctrl.text() == "甲乙X丙");

        // Test long-press backspace auto-repeat timer
        int bsIdx = -1;
        for (size_t i = 0; i < ctrl.keys().size(); ++i) {
            if (ctrl.keys()[i].action == "__BACKSPACE__") {
                bsIdx = static_cast<int>(i);
                break;
            }
        }
        CHECK(bsIdx >= 0);
        float bx = ctrl.keys()[static_cast<size_t>(bsIdx)].x + 10.0f;
        float by = ctrl.keys()[static_cast<size_t>(bsIdx)].y + 10.0f;
        ctrl.handleTouch(0, bx, by, 4000);
        CHECK(ctrl.checkTimers(4100) > 0);
        CHECK(ctrl.checkTimers(4365) > 0); // deletes 'X'
        CHECK(ctrl.text() == "甲乙丙");
        CHECK(ctrl.checkTimers(4425) > 0); // deletes '乙'
        CHECK(ctrl.text() == "甲丙");
        ctrl.handleTouch(2, bx, by, 4440); // note: release also runs one tap backspace if within 18px
        CHECK(ctrl.checkTimers(4500) == -1);

        // Switch to Pinyin26 and test swipe-up on 'q' -> '1'
        ctrl.executeActionForTest("__SWITCH_LAYOUT__");
        CHECK(ctrl.mode() == KeyboardMode::Pinyin26);
        ctrl.paint(cr, 800, 254);

        int qIdx = -1;
        for (size_t i = 0; i < ctrl.keys().size(); ++i) {
            if (ctrl.keys()[i].action == "PY26:q") {
                qIdx = static_cast<int>(i);
                break;
            }
        }
        CHECK(qIdx >= 0);
        float qx = ctrl.keys()[static_cast<size_t>(qIdx)].x + 10.0f;
        float qy = ctrl.keys()[static_cast<size_t>(qIdx)].y + 10.0f;
        ctrl.handleTouch(0, qx, qy, 5000);
        ctrl.handleTouch(1, qx, qy - 20.0f, 5040);
        ctrl.handleTouch(2, qx, qy - 20.0f, 5080);
        CHECK(ctrl.text() == "甲1丙");
        std::printf("[PASS] Swipe-up q->1, cursor slide, long-press backspace timer\n");

        // Smoke paint across compact 640x172 & all modes
        for (KeyboardMode m : {KeyboardMode::Pinyin26, KeyboardMode::Pinyin9,
                               KeyboardMode::English26, KeyboardMode::SymNum,
                               KeyboardMode::NumPad9}) {
            if (m == KeyboardMode::Pinyin26) ctrl.open("u2", "测试", "", -1, nullptr, 5);
            else if (m == KeyboardMode::Pinyin9) ctrl.open("u2", "测试", "", -1, nullptr, 4);
            else if (m == KeyboardMode::English26) ctrl.open("u2", "abc", "", -1, nullptr, 3);
            else if (m == KeyboardMode::SymNum) {
                ctrl.open("u2", "", "", -1, nullptr, 5);
                ctrl.executeActionForTest("__MODE_SYM__");
            } else {
                ctrl.open("u2", "123", "", -1, nullptr, 2);
            }
            ctrl.paint(cr, 800, 254);
            ctrl.paint(cr, 640, 172);
        }

        cairo_destroy(cr);
        cairo_surface_destroy(surf);
    }

    // 10. ActiveChangedCallback, streaming voice partial/commit/cancel, maxLen UTF-8 clipping & OCR append
    {
        ImeController ctrl;
        ctrl.setViewportHint(800, 254);

        std::vector<bool> activeEvents;
        ctrl.setActiveChangedCallback([&](bool a) { activeEvents.push_back(a); });

        std::string finishedText;
        bool finishedConfirmed = false;
        ctrl.open("u10", "", "", -1, [&](const std::string &, const std::string &t, bool ok) {
            finishedText = t;
            finishedConfirmed = ok;
        }, 5);
        CHECK(activeEvents.size() == 1 && activeEvents[0] == true);

        // Replacement open while active should NOT emit redundant false/true churn
        ctrl.open("u10b", "前后", "", -1, [&](const std::string &, const std::string &t, bool ok) {
            finishedText = t;
            finishedConfirmed = ok;
        }, 5);
        CHECK(activeEvents.size() == 1);

        // Move cursor between "前" (3 bytes) and "后" (3 bytes) via space slide left on painted surface
        cairo_surface_t *surf = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, 800, 254);
        cairo_t *cr = cairo_create(surf);
        ctrl.paint(cr, 800, 254);
        int spIdx = -1;
        for (size_t i = 0; i < ctrl.keys().size(); ++i) {
            if (ctrl.keys()[i].action == "__SPACE__") {
                spIdx = static_cast<int>(i);
                break;
            }
        }
        CHECK(spIdx >= 0);
        float sx = ctrl.keys()[static_cast<size_t>(spIdx)].x + ctrl.keys()[static_cast<size_t>(spIdx)].w * 0.5f;
        float sy = ctrl.keys()[static_cast<size_t>(spIdx)].y + ctrl.keys()[static_cast<size_t>(spIdx)].h * 0.5f;
        ctrl.handleTouch(0, sx, sy, 1000);
        ctrl.handleTouch(1, sx - 20.0f, sy, 1040);
        ctrl.handleTouch(2, sx - 20.0f, sy, 1080);

        ctrl.updateVoicePartialText("今天");
        CHECK(ctrl.text() == "前今天后");
        CHECK(ctrl.hasNonEmptyVoiceSpan());
        ctrl.updateVoicePartialText("今天天气真好");
        CHECK(ctrl.text() == "前今天天气真好后");
        ctrl.commitVoiceFinalText("今天天气真好。");
        CHECK(ctrl.text() == "前今天天气真好。后");
        CHECK(!ctrl.hasNonEmptyVoiceSpan());

        // Partial then cancel removes only uncommitted voice span
        ctrl.updateVoicePartialText("临时");
        CHECK(ctrl.text() == "前今天天气真好。临时后");
        ctrl.cancelVoicePartialText();
        CHECK(ctrl.text() == "前今天天气真好。后");
        CHECK(!ctrl.hasNonEmptyVoiceSpan());

        // OCR append
        ctrl.appendExternalText("ABC");
        CHECK(ctrl.text() == "前今天天气真好。ABC后");

        ctrl.executeActionForTest("__CONFIRM__");
        CHECK(finishedConfirmed && finishedText == "前今天天气真好。ABC后");
        CHECK(activeEvents.size() == 2 && activeEvents[1] == false);

        // MaxLen UTF-8 clipping during partial voice update
        ctrl.open("u11", "A", "", 7, nullptr, 5); // "A" + max 6 bytes = two 3-byte CJK chars
        ctrl.updateVoicePartialText("一二三四");
        CHECK(ctrl.text() == "A一二");
        ctrl.close("u11", false);
        CHECK(activeEvents.size() == 4 && activeEvents[2] == true && activeEvents[3] == false);

        cairo_destroy(cr);
        cairo_surface_destroy(surf);
        std::printf("[PASS] ActiveChangedCallback, voice streaming partial/commit/cancel, maxLen & OCR append\n");
    }

    std::printf("ALL IME TESTS PASSED\n");
    return 0;
}
