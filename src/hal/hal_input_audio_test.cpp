// SPDX-License-Identifier: MIT
#include "openfalcon/device_hal.h"
#include "device_hal_internal.h"
#include "openfalcon/hal_key_policy.h"

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <string>
#include <sys/stat.h>
#include <unistd.h>

namespace JQuick {
int setCustomEnvBool(const std::string &, bool) { return 0; }
int setCustomEnvInt(const std::string &, int) { return 0; }
int setCustomEnvString(const std::string &, const std::string &) { return 0; }
} // namespace JQuick

namespace openfalcon {
static bool g_stubRotated180 = false;
void setActiveWindowRotated180(bool r) { g_stubRotated180 = r; }
bool isActiveWindowRotated180() { return g_stubRotated180; }
void clearLayoutFontCaches() {}
} // namespace openfalcon

namespace {

using namespace openfalcon;

int g_failed = 0;

void check(bool cond, const char *label) {
    if (!cond) {
        std::fprintf(stderr, "[FAIL] %s\n", label);
        ++g_failed;
    } else {
        std::printf("[PASS] %s\n", label);
    }
}

void writeFile(const std::string &path, const std::string &text) {
    std::ofstream ofs(path, std::ios::binary | std::ios::trunc);
    ofs.write(text.data(), static_cast<std::streamsize>(text.size()));
}

std::string readFile(const std::string &path) {
    std::ifstream ifs(path, std::ios::binary);
    if (!ifs) return {};
    std::string out((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
    while (!out.empty() && (out.back() == '\n' || out.back() == '\r')) out.pop_back();
    return out;
}

void testHalKeyStateMachine() {
    HardwareHalConfig hal;
    hal.powerKeyCode = 116;
    hal.homeKeyCodes = {172};
    hal.funcKeyCodes = {194};
    hal_key::HalKeyStateMachine sm;

    // 1. Home short press when awake
    auto r = sm.onKeyEvent(172, true, 1000, false, false, true, true, hal);
    check(r.emitRawKey && r.rawKeyName == "FUNC" && !r.wakeScreen && !r.fireHome, "home down awake emits FUNC raw key");
    r = sm.onKeyEvent(172, false, 1150, false, false, true, true, hal);
    check(r.fireHome && !r.wakeScreen, "home short release fires fireHome");

    // 2. Home long press at 480ms suppresses short release
    (void)sm.onKeyEvent(172, true, 2000, false, false, true, false, hal);
    bool homeLong = false, pwrMenu = false;
    int64_t next = sm.onTimerTick(2200, true, homeLong, pwrMenu);
    check(!homeLong && next == 280, "home hold timer returns remaining 280ms");
    next = sm.onTimerTick(2480, true, homeLong, pwrMenu);
    check(homeLong && !pwrMenu && next == -1, "home hold triggers at 480ms");
    r = sm.onKeyEvent(172, false, 2600, false, false, true, false, hal);
    check(!r.fireHome, "home release after long press suppressed");

    // 3. Power short press when awake
    (void)sm.onKeyEvent(116, true, 3000, false, false, true, true, hal);
    r = sm.onKeyEvent(116, false, 3150, false, false, true, true, hal);
    check(r.firePowerShort && !r.wakeScreen, "power short release fires firePowerShort");

    // 4. Power long press at 750ms suppresses short release
    (void)sm.onKeyEvent(116, true, 4000, false, false, true, false, hal);
    next = sm.onTimerTick(4750, true, homeLong, pwrMenu);
    check(pwrMenu && !homeLong, "power hold triggers power menu at 750ms");
    r = sm.onKeyEvent(116, false, 4900, false, false, true, false, hal);
    check(!r.firePowerShort, "power release after long press suppressed");

    // 5. Asleep power down wakes and suppresses release
    r = sm.onKeyEvent(116, true, 5000, true, true, true, false, hal);
    check(r.wakeScreen, "power down while asleep wakes screen");
    r = sm.onKeyEvent(116, false, 5100, false, false, true, false, hal);
    check(!r.firePowerShort, "power release after wake press suppressed");

    // 6. PMIC mem-suspend swallowed down edge: release while asleep still wakes
    sm.reset();
    r = sm.onKeyEvent(116, false, 6000, true, true, true, false, hal);
    check(r.wakeScreen && !r.firePowerShort, "swallowed power press release while asleep wakes screen");

    // 7. Media keys & pen tip filter
    r = sm.onKeyEvent(164, true, 7000, false, false, true, false, hal);
    check(r.mediaAction && std::string(r.mediaAction) == "toggle", "KEY_PLAYPAUSE maps to toggle");
    r = sm.onKeyEvent(184, true, 7100, false, false, true, true, hal);
    check(r.emitRawKey && r.rawKeyName == "PEN_BTN" && !r.fireHome, "PEN_BTN emits raw key only");
}

void testAudioVolumeAndHeadSetParsing() {
    HardwareHalConfig lin;
    lin.volumeCurve = VolumeCurveKind::LinearPercent;
    lin.volumeRawMin = 0;
    lin.volumeRawMax = 100;
    check(hal_internal::codecRawToPercentHal(0, lin) == 0, "linear raw 0 -> 0%");
    check(hal_internal::codecRawToPercentHal(50, lin) == 50, "linear raw 50 -> 50%");
    check(hal_internal::percentToCodecRawHal(75, lin) == 75, "linear 75% -> raw 75");

    HardwareHalConfig rk;
    rk.volumeCurve = VolumeCurveKind::Rk817Db;
    rk.volumeRawMin = 100;
    rk.volumeRawMax = 255;
    int raw50 = hal_internal::percentToCodecRawHal(50, rk);
    int pct50 = hal_internal::codecRawToPercentHal(raw50, rk);
    check(pct50 >= 49 && pct50 <= 51, "Rk817Db 50% round-trip within 1%");
    check(hal_internal::percentToCodecRawHal(0, rk) == 0, "Rk817Db 0% -> raw 0");

    auto bt = hal_internal::parseStockHeadSetStatusText("4@0B:4B:EA:29:16:96@");
    check(bt.present && bt.code == 4 && bt.payload == "0B:4B:EA:29:16:96", "parse BT headSetStatus");
    check(hal_internal::isValidMacAddress(bt.payload), "BT MAC address valid");

    auto spk = hal_internal::parseStockHeadSetStatusText("0@@");
    check(spk.present && spk.code == 0 && spk.payload.empty(), "parse speaker headSetStatus");
    auto usb = hal_internal::parseStockHeadSetStatusText("2@@");
    check(usb.present && usb.code == 2, "parse USB headset headSetStatus");
    auto analog = hal_internal::parseStockHeadSetStatusText("1@@");
    check(analog.present && analog.code == 1, "parse analog headset headSetStatus");
}

void testHeadlessDeviceHalHubWithWindowBridge() {
    char tmpl[] = "/tmp/of_hal_test_XXXXXX";
    char *dir = ::mkdtemp(tmpl);
    check(dir != nullptr, "mkdtemp for headless HAL test");
    if (!dir) return;
    const std::string root(dir);
    const std::string cfgPath = root + "/sys_config.conf";
    const std::string blPath = root + "/brightness";
    const std::string batDir = root + "/battery";
    (void)::mkdir(batDir.c_str(), 0755);
    writeFile(blPath, "128\n");
    writeFile(batDir + "/capacity", "73\n");
    writeFile(batDir + "/status", "Charging\n");
    detail::setFallbackSysConfigPath(cfgPath);

    RuntimePlatformProfile prof;
    prof.platformId = "host_test";
    prof.supportsLeftHandMode = true;
    prof.gripRightRotates180 = true;
    prof.hal.backlightPath = blPath;
    prof.hal.backlightDefault = 128;
    prof.hal.backlightMax = 255;
    prof.hal.batteryPaths = {batDir};

    PenGripHand mockGrip = PenGripHand::Right;
    int setGripCalls = 0;
    int markDirtyCalls = 0;

    HalWindowBridge bridge;
    bridge.getGripHand = [&]() { return mockGrip; };
    bridge.setGripHand = [&](PenGripHand h) {
        mockGrip = h;
        ++setGripCalls;
    };
    bridge.isRotated180 = [&]() { return mockGrip == PenGripHand::Right; };
    bridge.markDirty = [&]() { ++markDirtyCalls; };

    auto &hal = DeviceHalHub::instance();
    hal.init(prof, bridge, false);
    check(hal.isInitialized(), "DeviceHalHub initializes headlessly via HalWindowBridge");

    auto bat = hal.getBatteryStatus();
    check(bat.level == 73 && bat.charging, "getBatteryStatus reads temp sysfs capacity & Charging");

    check(hal.setGripHand(PenGripHand::Left), "setGripHand(Left) succeeds");
    check(mockGrip == PenGripHand::Left && setGripCalls == 1 && markDirtyCalls == 1,
          "HalWindowBridge receives setGripHand and markDirty");
    check(!isActiveWindowRotated180(), "setGripHand(Left) updates rotated180 callback");

    check(hal.setBacklightRawTransient(20), "setBacklightRawTransient writes temp brightness");
    check(readFile(blPath) == "20", "temp brightness updated to 20");
    check(detail::readSysConfigValueFromFile(cfgPath.c_str(), "brightness").empty(),
          "transient backlight write does not overwrite saved brightness");

    check(hal.setBrightnessPercent(60), "setBrightnessPercent updates temp brightness");
    check(std::atoi(readFile(blPath).c_str()) >= 150, "setBrightnessPercent(60) scales to ~153/255");

    // Verify supportsLeftHandMode = false forces Right hand
    hal.shutdown();
    check(!hal.isInitialized(), "DeviceHalHub shutdown clears initialized flag");
    prof.supportsLeftHandMode = false;
    hal.init(prof, bridge, false);
    (void)hal.setGripHand(PenGripHand::Left);
    check(mockGrip == PenGripHand::Right, "supportsLeftHandMode=false clamps grip hand to Right");
    hal.shutdown();

    (void)::unlink(cfgPath.c_str());
    (void)::unlink(blPath.c_str());
    (void)::unlink((batDir + "/capacity").c_str());
    (void)::unlink((batDir + "/status").c_str());
    (void)::rmdir(batDir.c_str());
    (void)::rmdir(root.c_str());
}

} // namespace

int main() {
    testHalKeyStateMachine();
    testAudioVolumeAndHeadSetParsing();
    testHeadlessDeviceHalHubWithWindowBridge();

    if (g_failed != 0) {
        std::fprintf(stderr, "hal_input_audio_test FAILED (%d failures)\n", g_failed);
        return 1;
    }
    std::printf("hal_input_audio_test ALL PASSED\n");
    return 0;
}
