// SPDX-License-Identifier: MIT
#include "openfalcon/touch_filter.h"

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

} // namespace

int main() {
    testSmallButtonTapAndPeelInGameUi();
    testRapidPvpMultiTapInGamePlay();
    testSliderDragDropoutBridgeAndThumbRollInGameUi();
    testPalmRejectionAndDualThumbCrossTalkSpike();
    testLiveProfileSwitchAndCancelAll();
    std::printf("All MultiSlotTouchPipeline tests passed.\n");
    return 0;
}
