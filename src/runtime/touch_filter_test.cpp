// SPDX-License-Identifier: MIT
#include "openfalcon/touch_filter.h"
#include "openfalcon/evdev_touch_tracker.h"

#include <cassert>
#include <cmath>
#include <cstdio>
#include <vector>

using namespace openfalcon;

namespace {

struct EmittedEv {
    TouchPhase phase;
    float x;
    float y;
    int64_t tMs;
    uint32_t slot;
};

int countPhase(const std::vector<EmittedEv> &evs, TouchPhase ph, int slotFilter = -1) {
    int c = 0;
    for (const auto &e : evs) {
        if (e.phase == ph && (slotFilter < 0 || static_cast<int>(e.slot) == slotFilter)) {
            ++c;
        }
    }
    return c;
}

void testSmallButtonTapAndPeelInGameUi() {
    MultiSlotTouchPipeline pipe;
    pipe.setViewport(960, 266);
    pipe.setProfile(TouchProfileKind::GameUi);

    std::vector<EmittedEv> evs;
    auto emit = [&](TouchPhase ph, float x, float y, int64_t t, uint32_t slot) {
        evs.push_back(EmittedEv{ph, x, y, t, slot});
    };

    // Press small close button [X] at (920, 18), jitter ±3.5px while holding 24ms, then 19px peel jump on Up
    pipe.process(TouchPhase::Down, 920.0f, 18.0f, 1000, 0, emit);
    pipe.process(TouchPhase::Move, 922.5f, 20.5f, 1008, 0, emit);
    pipe.process(TouchPhase::Move, 918.5f, 16.5f, 1016, 0, emit);
    pipe.process(TouchPhase::Up, 902.0f, 24.0f, 1024, 0, emit);

    assert(countPhase(evs, TouchPhase::Down, 0) == 1);
    assert(countPhase(evs, TouchPhase::Move, 0) == 0);
    assert(countPhase(evs, TouchPhase::Up, 0) == 1);
    assert(pipe.nextDeadlineMs(1024) < 0); // 0ms release delay for short tap

    const EmittedEv &upEv = evs.back();
    assert(upEv.phase == TouchPhase::Up);
    assert(std::hypot(upEv.x - 920.0f, upEv.y - 18.0f) <= 1.0f);
    std::printf("[PASS] testSmallButtonTapAndPeelInGameUi\n");
}

void testRapidPvpMultiTapInGamePlay() {
    MultiSlotTouchPipeline pipe;
    pipe.setViewport(960, 266);
    pipe.setProfile(TouchProfileKind::GamePlay);

    std::vector<EmittedEv> evs;
    auto emit = [&](TouchPhase ph, float x, float y, int64_t t, uint32_t slot) {
        evs.push_back(EmittedEv{ph, x, y, t, slot});
    };

    for (int i = 0; i < 4; ++i) {
        int64_t t0 = 2000 + i * 45;
        pipe.process(TouchPhase::Down, 720.0f, 140.0f, t0, 0, emit);
        pipe.process(TouchPhase::Up, 720.5f, 140.2f, t0 + 25, 0, emit);
        assert(pipe.nextDeadlineMs(t0 + 25) < 0);
    }

    assert(countPhase(evs, TouchPhase::Down, 0) == 4);
    assert(countPhase(evs, TouchPhase::Up, 0) == 4);
    std::printf("[PASS] testRapidPvpMultiTapInGamePlay\n");
}

void testSliderDragDropoutBridgeAndThumbRollInGameUi() {
    MultiSlotTouchPipeline pipe;
    pipe.setViewport(960, 266);
    pipe.setProfile(TouchProfileKind::GameUi);

    std::vector<EmittedEv> evs;
    auto emit = [&](TouchPhase ph, float x, float y, int64_t t, uint32_t slot) {
        evs.push_back(EmittedEv{ph, x, y, t, slot});
    };

    pipe.process(TouchPhase::Down, 200.0f, 130.0f, 100, 0, emit);
    // Horizontal slider drag with +/-6.5px Y wobble and a 16ms dropout at t=180..196ms
    for (int step = 1; step <= 13; ++step) {
        int64_t t = 100 + step * 15;
        float x = 200.0f + static_cast<float>(step) * 16.0f; // reaches 408 at step 13 (t=295)
        float y = 130.0f + ((step <= 1) ? 0.5f : ((step % 2 == 0) ? 6.2f : -6.2f));
        if (t == 190) {
            pipe.process(TouchPhase::Up, x - 4.0f, 130.0f, 180, 0, emit);
            assert(pipe.nextDeadlineMs(180) > 0);
            pipe.process(TouchPhase::Down, x, 132.0f, 196, 0, emit); // 16ms dropout, 4px away
        } else {
            pipe.process(TouchPhase::Move, x, y, t, 0, emit);
        }
    }
    pipe.process(TouchPhase::Move, 420.0f, 131.0f, 305, 0, emit);
    // Thumb-roll backward -11px in final 15ms on lift
    pipe.process(TouchPhase::Up, 409.0f, 135.0f, 320, 0, emit);
    assert(pipe.nextDeadlineMs(320) > 0);
    pipe.flushDue(345, emit);
    assert(pipe.nextDeadlineMs(345) < 0);

    assert(countPhase(evs, TouchPhase::Down, 0) == 1);
    assert(countPhase(evs, TouchPhase::Up, 0) == 1);

    for (const auto &e : evs) {
        if (e.phase == TouchPhase::Move && e.x >= 220.0f) {
            assert(std::fabs(e.y - 130.0f) <= 2.0f);
        }
    }
    const EmittedEv &upEv = evs.back();
    assert(upEv.phase == TouchPhase::Up);
    assert(upEv.x >= 415.0f); // Preserved peak instead of rolling back to 409
    std::printf("[PASS] testSliderDragDropoutBridgeAndThumbRollInGameUi (upX=%.2f)\n", upEv.x);
}

void testPalmRejectionAndDualThumbCrossTalkSpike() {
    // 1) GameUi narrow-bezel palm rejection on slot 1
    {
        MultiSlotTouchPipeline pipe;
        pipe.setViewport(960, 266);
        pipe.setProfile(TouchProfileKind::GameUi);
        std::vector<EmittedEv> evs;
        auto emit = [&](TouchPhase ph, float x, float y, int64_t t, uint32_t slot) {
            evs.push_back(EmittedEv{ph, x, y, t, slot});
        };
        pipe.process(TouchPhase::Down, 300.0f, 130.0f, 100, 0, emit);
        pipe.process(TouchPhase::Move, 320.0f, 130.0f, 110, 0, emit);
        // Gripping palm touches narrow top bezel at y=4
        pipe.process(TouchPhase::Down, 450.0f, 4.0f, 120, 1, emit);
        pipe.process(TouchPhase::Move, 452.0f, 5.0f, 130, 1, emit);
        pipe.process(TouchPhase::Up, 452.0f, 4.0f, 145, 1, emit);
        pipe.process(TouchPhase::Up, 320.0f, 130.0f, 160, 0, emit);
        pipe.flushDue(200, emit);
        assert(countPhase(evs, TouchPhase::Down, 1) == 0);
        assert(countPhase(evs, TouchPhase::Up, 1) == 0);
    }

    // 2) GamePlay dual-thumb + single-frame 2-finger cross-talk spike filter
    {
        MultiSlotTouchPipeline pipe;
        pipe.setViewport(960, 266);
        pipe.setProfile(TouchProfileKind::GamePlay);
        std::vector<EmittedEv> evs;
        auto emit = [&](TouchPhase ph, float x, float y, int64_t t, uint32_t slot) {
            evs.push_back(EmittedEv{ph, x, y, t, slot});
        };
        pipe.process(TouchPhase::Down, 85.0f, 195.0f, 100, 0, emit);
        pipe.process(TouchPhase::Move, 92.0f, 195.0f, 110, 0, emit);
        pipe.process(TouchPhase::Down, 780.0f, 185.0f, 115, 1, emit);
        // 1-frame 380px cross-talk spike on slot 0 right after slot 1 touched down
        pipe.process(TouchPhase::Move, 472.0f, 190.0f, 122, 0, emit);
        // Genuine next sample back at slot 0
        pipe.process(TouchPhase::Move, 98.0f, 195.0f, 132, 0, emit);

        assert(countPhase(evs, TouchPhase::Down, 1) == 1);
        for (const auto &e : evs) {
            if (e.slot == 0) {
                assert(e.x < 150.0f);
            }
        }
    }
    std::printf("[PASS] testPalmRejectionAndDualThumbCrossTalkSpike\n");
}

void testLiveProfileSwitchAndCancelAll() {
    MultiSlotTouchPipeline pipe;
    pipe.setViewport(960, 266);
    pipe.setProfile(TouchProfileKind::GameUi);

    std::vector<EmittedEv> evs;
    auto emit = [&](TouchPhase ph, float x, float y, int64_t t, uint32_t slot) {
        evs.push_back(EmittedEv{ph, x, y, t, slot});
    };

    pipe.process(TouchPhase::Down, 100.0f, 180.0f, 500, 0, emit);
    pipe.process(TouchPhase::Down, 700.0f, 180.0f, 510, 1, emit);
    pipe.setProfile(TouchProfileKind::GamePlay);
    pipe.setProfile(TouchProfileKind::Standard);
    assert(countPhase(evs, TouchPhase::Up) == 0);
    assert(countPhase(evs, TouchPhase::Cancel) == 0);

    pipe.cancelAll(530, emit);
    assert(countPhase(evs, TouchPhase::Cancel, 0) == 1);
    assert(countPhase(evs, TouchPhase::Cancel, 1) == 1);
    std::printf("[PASS] testLiveProfileSwitchAndCancelAll\n");
}

struct RawEvRec {
    TouchPhase phase;
    int x;
    int y;
    int64_t tMs;
    uint32_t slot;
};

struct input_event makeEv(uint16_t type, uint16_t code, int32_t value) {
    struct input_event ev{};
    ev.type = type;
    ev.code = code;
    ev.value = value;
    return ev;
}

void testEvdevMtAndMoveCoalescing() {
    EvdevTouchTracker tracker;
    EvdevTouchConfig cfg{};
    cfg.targetWidth = 960;
    cfg.targetHeight = 266;
    cfg.contentWidth = 960;
    cfg.contentHeight = 266;
    cfg.spanWidth = 960;
    cfg.spanHeight = 266;
    tracker.configure(cfg);
    tracker.setAbsRangesForTest(0, 959, 0, 265, true);

    std::vector<RawEvRec> out;
    auto emit = [&](TouchPhase ph, int x, int y, int64_t t, uint32_t slot) {
        out.push_back(RawEvRec{ph, x, y, t, slot});
    };

    const struct input_event seq[] = {
        makeEv(EV_ABS, ABS_MT_SLOT, 0),
        makeEv(EV_ABS, ABS_MT_TRACKING_ID, 1),
        makeEv(EV_ABS, ABS_MT_POSITION_X, 100),
        makeEv(EV_ABS, ABS_MT_POSITION_Y, 120),
        makeEv(EV_ABS, ABS_MT_SLOT, 1),
        makeEv(EV_ABS, ABS_MT_TRACKING_ID, 2),
        makeEv(EV_ABS, ABS_MT_POSITION_X, 700),
        makeEv(EV_ABS, ABS_MT_POSITION_Y, 150),
        makeEv(EV_SYN, SYN_REPORT, 0),
        // Two moves on slot 0 coalesced into one Move per drain
        makeEv(EV_ABS, ABS_MT_SLOT, 0),
        makeEv(EV_ABS, ABS_MT_POSITION_X, 120),
        makeEv(EV_SYN, SYN_REPORT, 0),
        makeEv(EV_ABS, ABS_MT_POSITION_X, 140),
        makeEv(EV_SYN, SYN_REPORT, 0),
        // Up on slot 1
        makeEv(EV_ABS, ABS_MT_SLOT, 1),
        makeEv(EV_ABS, ABS_MT_TRACKING_ID, -1),
        makeEv(EV_SYN, SYN_REPORT, 0),
    };
    tracker.feedEvents(seq, sizeof(seq) / sizeof(seq[0]), 1000, emit);
    assert(out.size() == 4);
    assert(out[0].phase == TouchPhase::Down && out[0].slot == 0 && out[0].x == 100 && out[0].y == 120);
    assert(out[1].phase == TouchPhase::Down && out[1].slot == 1 && out[1].x == 700 && out[1].y == 150);
    assert(out[2].phase == TouchPhase::Up && out[2].slot == 1);
    assert(out[3].phase == TouchPhase::Move && out[3].slot == 0 && out[3].x == 140 && out[3].y == 120);
    assert(tracker.anyDown());

    tracker.cancelAll(1050, emit);
    assert(out.size() == 5 && out[4].phase == TouchPhase::Cancel && out[4].slot == 0);
    assert(!tracker.anyDown());
    std::printf("[PASS] testEvdevMtAndMoveCoalescing\n");
}

void testEvdevSingleTouchBtnTouchFallback() {
    EvdevTouchTracker tracker;
    EvdevTouchConfig cfg{};
    cfg.targetWidth = 640;
    cfg.targetHeight = 172;
    cfg.spanWidth = 640;
    cfg.spanHeight = 172;
    tracker.configure(cfg);
    tracker.setAbsRangesForTest(0, 639, 0, 171, false);

    std::vector<RawEvRec> out;
    auto emit = [&](TouchPhase ph, int x, int y, int64_t t, uint32_t slot) {
        out.push_back(RawEvRec{ph, x, y, t, slot});
    };

    const struct input_event seq[] = {
        makeEv(EV_ABS, ABS_X, 200),
        makeEv(EV_ABS, ABS_Y, 80),
        makeEv(EV_KEY, BTN_TOUCH, 1),
        makeEv(EV_SYN, SYN_REPORT, 0),
        makeEv(EV_ABS, ABS_X, 250),
        makeEv(EV_SYN, SYN_REPORT, 0),
        makeEv(EV_KEY, BTN_TOUCH, 0),
        makeEv(EV_SYN, SYN_REPORT, 0),
    };
    tracker.feedEvents(seq, sizeof(seq) / sizeof(seq[0]), 2000, emit);
    assert(out.size() == 3);
    assert(out[0].phase == TouchPhase::Down && out[0].x == 200 && out[0].y == 80);
    assert(out[1].phase == TouchPhase::Move && out[1].x == 250 && out[1].y == 80);
    assert(out[2].phase == TouchPhase::Up && out[2].x == 250 && out[2].y == 80);
    assert(!tracker.anyDown());
    std::printf("[PASS] testEvdevSingleTouchBtnTouchFallback\n");
}

void testEvdevSyntheticKeepAwakeDedupAndHold() {
    EvdevTouchTracker tracker;
    EvdevTouchConfig cfg{};
    cfg.targetWidth = 960;
    cfg.targetHeight = 266;
    cfg.spanWidth = 960;
    cfg.spanHeight = 266;
    cfg.filterSyntheticTap = true;
    tracker.configure(cfg);
    tracker.setAbsRangesForTest(0, 959, 0, 265, true);

    std::vector<RawEvRec> out;
    int synthDrops = 0;
    auto emit = [&](TouchPhase ph, int x, int y, int64_t t, uint32_t slot) {
        out.push_back(RawEvRec{ph, x, y, t, slot});
    };
    auto onDrop = [&](TouchPhase, int, int, int64_t, uint32_t) { ++synthDrops; };

    // Real finger down at (300, 100)
    const struct input_event realDown[] = {
        makeEv(EV_ABS, ABS_MT_SLOT, 0),
        makeEv(EV_ABS, ABS_MT_TRACKING_ID, 10),
        makeEv(EV_ABS, ABS_MT_POSITION_X, 300),
        makeEv(EV_ABS, ABS_MT_POSITION_Y, 100),
        makeEv(EV_SYN, SYN_REPORT, 0),
    };
    tracker.feedEvents(realDown, 5, 1000, emit, onDrop);
    assert(out.size() == 1 && out[0].phase == TouchPhase::Down);

    // Stock yd_hal_tap() synthetic out-of-bounds tap
    const struct input_event synth1[] = {
        makeEv(EV_ABS, ABS_MT_TRACKING_ID, 11),
        makeEv(EV_ABS, ABS_MT_POSITION_X, 1500),
        makeEv(EV_ABS, ABS_MT_POSITION_Y, 1500),
        makeEv(EV_SYN, SYN_REPORT, 0),
    };
    tracker.feedEvents(synth1, 4, 1020, emit, onDrop);
    assert(synthDrops == 1);
    assert(tracker.anyDown()); // active real finger preserved

    // Deduplicated repeat synthetic frame without coords stays dropped (sticky flags)
    const struct input_event synth2[] = {
        makeEv(EV_ABS, ABS_MT_TRACKING_ID, 12),
        makeEv(EV_SYN, SYN_REPORT, 0),
    };
    tracker.feedEvents(synth2, 2, 1040, emit, onDrop);
    assert(synthDrops == 2);
    assert(out.size() == 1);

    // Timer expires after 180ms hold -> synthetic Up releases stuck finger
    assert(tracker.checkTimers(1100, emit) > 0);
    assert(tracker.checkTimers(1250, emit) < 0);
    assert(out.size() == 2 && out[1].phase == TouchPhase::Up && out[1].x == 300 && out[1].y == 100);
    assert(!tracker.anyDown());
    std::printf("[PASS] testEvdevSyntheticKeepAwakeDedupAndHold\n");
}

void testEvdevStripScaleAndRotationMapping() {
    // Uncropped 480px sensor over 266px strip with tpXOffset=113 (X7 orange_platform)
    assert(EvdevTouchTracker::scaleAxis(200, 0, 479, 266, 113) == 200);
    // Normal scaled sensor
    assert(EvdevTouchTracker::scaleAxis(1000, 0, 2000, 800, 0) == 400);

    EvdevTouchConfig cfg{};
    cfg.targetWidth = 960;
    cfg.targetHeight = 480;
    cfg.contentWidth = 960;
    cfg.contentHeight = 266;
    cfg.stripOffsetY = 107;
    cfg.tpXOffset = 113;
    cfg.tpYOffset = 0;

    double sx = 0.0, sy = 0.0;
    cfg.tpDirection = 0;
    EvdevTouchTracker::mapRawToTarget(cfg, 213, 50, sx, sy);
    assert(sx == 100.0 && sy == 157.0);

    cfg.tpDirection = 90;
    EvdevTouchTracker::mapRawToTarget(cfg, 213, 50, sx, sy);
    assert(sx == 50.0 && sy == 107.0 + (266 - 1 - 100));

    cfg.tpDirection = 180;
    EvdevTouchTracker::mapRawToTarget(cfg, 213, 50, sx, sy);
    assert(sx == (960 - 1 - 100) && sy == 107.0 + (266 - 1 - 50));

    cfg.tpDirection = 270;
    EvdevTouchTracker::mapRawToTarget(cfg, 213, 50, sx, sy);
    assert(sx == (960 - 1 - 50) && sy == 107.0 + 100);
    std::printf("[PASS] testEvdevStripScaleAndRotationMapping\n");
}

} // namespace

int main() {
    testSmallButtonTapAndPeelInGameUi();
    testRapidPvpMultiTapInGamePlay();
    testSliderDragDropoutBridgeAndThumbRollInGameUi();
    testPalmRejectionAndDualThumbCrossTalkSpike();
    testLiveProfileSwitchAndCancelAll();
    testEvdevMtAndMoveCoalescing();
    testEvdevSingleTouchBtnTouchFallback();
    testEvdevSyntheticKeepAwakeDedupAndHold();
    testEvdevStripScaleAndRotationMapping();
    std::printf("All MultiSlotTouchPipeline & EvdevTouchTracker tests passed.\n");
    return 0;
}
