// SPDX-License-Identifier: MIT
#include "openfalcon/display_power_policy.h"

#include <cstdio>

namespace {

using namespace openfalcon::display_power;

int g_failed = 0;

void check(bool cond, const char *label) {
    if (!cond) {
        std::fprintf(stderr, "[FAIL] %s\n", label);
        ++g_failed;
    } else {
        std::printf("[PASS] %s\n", label);
    }
}

void testParseAndPhysicalScreenOff() {
    check(parseDrmDpmsText("On\n") == DrmDpmsState::On, "parseDrmDpmsText(On)");
    check(parseDrmDpmsText("off\r\n") == DrmDpmsState::Off, "parseDrmDpmsText(off)");
    check(parseDrmDpmsText("Suspend") == DrmDpmsState::Off, "parseDrmDpmsText(Suspend)");
    check(parseDrmDpmsText("Standby") == DrmDpmsState::Off, "parseDrmDpmsText(Standby)");
    check(parseDrmDpmsText("") == DrmDpmsState::Unknown, "parseDrmDpmsText(empty)");
    check(parseWestonDrmConfState("compositor:state:off\n") == 0, "parseWestonDrmConfState(off)");
    check(parseWestonDrmConfState("compositor:state:on\n") == 1, "parseWestonDrmConfState(on)");
    check(parseWestonDrmConfState("output:all:rotate0\n") == -1, "parseWestonDrmConfState(other)");

    DisplayHardwareSample s;
    s.westonConfState = 0;
    s.backlightRaw = 100;
    check(evaluatePhysicalScreenOff(s, false), "weston conf off forces screen off");

    s.westonConfState = -1;
    s.backlightRaw = 0;
    s.blPower = 0;
    check(evaluatePhysicalScreenOff(s, false), "backlightRaw==0 reports screen off");

    s.backlightRaw = 120;
    s.blPower = 4;
    check(evaluatePhysicalScreenOff(s, false), "blPower!=0 reports screen off");

    s.blPower = 0;
    s.backlightRaw = 120;
    check(!evaluatePhysicalScreenOff(s, true), "modetest board with bl_power==0 & brightness>0 reports on");

    s.westonConfState = 1;
    s.backlightRaw = -1;
    check(!evaluatePhysicalScreenOff(s, true), "weston conf on reports on");
}

void testSelfWestonCommitGate() {
    DisplayHardwareSample s;
    s.backlightRaw = 0;
    s.blPower = 0;
    s.drmDpms = DrmDpmsState::Off;
    check(evaluateSelfWestonCommitGate(true, false, s, 0, 450) == SelfWestonCommitGate::BlockScreenOff,
          "sleep-entry backlightRaw==0 blocks commit even before wlScreenPowerOff flips");

    // Wake race: hal-screen sets brightness > 0 first, modetest DPMS:0 finishes 40-90ms later
    s.backlightRaw = 80;
    s.blPower = 0;
    s.drmDpms = DrmDpmsState::Off;
    check(evaluateSelfWestonCommitGate(true, false, s, 0, 450) == SelfWestonCommitGate::DeferWaitForDpmsOn,
          "wake race defers commit at 0ms while DPMS is Off");
    check(evaluateSelfWestonCommitGate(true, false, s, 449, 450) == SelfWestonCommitGate::DeferWaitForDpmsOn,
          "wake race defers commit at 449ms while DPMS is Off");
    check(evaluateSelfWestonCommitGate(true, false, s, 450, 450) == SelfWestonCommitGate::Allow,
          "safety valve allows commit at 450ms if DPMS stays Off");

    s.drmDpms = DrmDpmsState::On;
    check(evaluateSelfWestonCommitGate(true, false, s, 50, 450) == SelfWestonCommitGate::Allow,
          "commit allowed immediately once DPMS reaches On");

    // External stock Weston (P5 / X3S / X3 / X6P-RK3562 / P6) must never defer on connector DPMS
    s.backlightRaw = 0;
    s.drmDpms = DrmDpmsState::Off;
    check(evaluateSelfWestonCommitGate(false, false, s, 0, 450) == SelfWestonCommitGate::Allow,
          "external stock Weston allows commit when not logically off");
    check(evaluateSelfWestonCommitGate(false, true, s, 0, 450) == SelfWestonCommitGate::BlockScreenOff,
          "external stock Weston blocks commit when wlScreenPowerOff is true");
}

void testExternalHealthTransition() {
    // External idle off
    DisplayHardwareSample offSample;
    offSample.backlightRaw = 0;
    auto trOff = evaluateExternalHealthTransition(false, false, 2000, offSample);
    check(trOff.nextLogicalOff && trOff.nextObservedPhysOff && trOff.transitionedToOff && !trOff.externalWoke,
          "external idle off transitions logical & physical state to off");

    // Power-key setScreenOff(true) with async hal-screen off still dropping backlight
    DisplayHardwareSample staleOnSample;
    staleOnSample.backlightRaw = 100;
    auto trGuard = evaluateExternalHealthTransition(true, true, 120, staleOnSample);
    check(trGuard.nextLogicalOff && !trGuard.externalWoke,
          "turn-off guard ignores stale brightness>0 inside 450ms");

    // External wake after Power-key setScreenOff(true) outside the 450ms guard
    auto trWake = evaluateExternalHealthTransition(true, true, 800, staleOnSample);
    check(!trWake.nextLogicalOff && !trWake.nextObservedPhysOff && trWake.externalWoke,
          "external wake clears mLogicalScreenOff and triggers externalWoke after guard window");

    // Steady awake state
    auto trAwake = evaluateExternalHealthTransition(false, false, 5000, staleOnSample);
    check(!trAwake.nextLogicalOff && !trAwake.externalWoke && !trAwake.transitionedToOff,
          "steady awake state stays quiet");
}

void testTouchResumeAction() {
    DisplayHardwareSample s;
    s.anyTouchSuspended = true;
    s.backlightRaw = 0;
    s.drmDpms = DrmDpmsState::Off;
    check(evaluateTouchResumeAction(true, s) == TouchResumeAction::None,
          "never resume touch while backlight is 0");

    s.backlightRaw = 100;
    s.drmDpms = DrmDpmsState::On;
    check(evaluateTouchResumeAction(true, s) == TouchResumeAction::ResumeDirectlyAfterSettle,
          "Y02-1 with DPMS On resumes touch directly without redundant hal-screen on");

    s.drmDpms = DrmDpmsState::Off;
    check(evaluateTouchResumeAction(true, s) == TouchResumeAction::RunHalScreenOnThenResume,
          "Y02-1 with DPMS Off runs hal-screen on before resuming touch");

    s.drmDpms = DrmDpmsState::Unknown;
    check(evaluateTouchResumeAction(true, s) == TouchResumeAction::RunHalScreenOnThenResume,
          "Y02-1 with DPMS Unknown runs hal-screen on before resuming touch");

    s.drmDpms = DrmDpmsState::On;
    check(evaluateTouchResumeAction(false, s) == TouchResumeAction::None,
          "no-op when board has no writable ts_suspend node");
}

} // namespace

int main() {
    testParseAndPhysicalScreenOff();
    testSelfWestonCommitGate();
    testExternalHealthTransition();
    testTouchResumeAction();
    if (g_failed != 0) {
        std::fprintf(stderr, "display_power_test FAILED (%d failures)\n", g_failed);
        return 1;
    }
    std::printf("ALL display_power_test PASSED\n");
    return 0;
}
