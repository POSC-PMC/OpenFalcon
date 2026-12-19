// SPDX-License-Identifier: MIT
#include "jquick/jquick_abi.h"
#include "openfalcon/dom_bridge.h"
#include "openfalcon/guardrail.h"
#include "openfalcon/platform_config.h"
#include "openfalcon/vhal.h"

extern "C" {
#include "quickjs.h"
}

#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <sstream>
#include <string>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

#ifndef OF_PROFILES_DIR
#define OF_PROFILES_DIR "profiles"
#endif

// Minimal link stubs matching pkg_security_test.cpp when linked standalone.
namespace JQuick {
int getEnv(std::string &out) {
    out = "x3s_platform";
    return 0;
}
int setCustomEnvInt(const std::string &, int) { return 0; }
int setCustomEnvBool(const std::string &, bool) { return 0; }
int setCustomEnvString(const std::string &, const std::string &) { return 0; }
void setSliderEchoSuppression(bool) {}
} // namespace JQuick

namespace openfalcon {
DomBridge *DomBridge::fromContext(JSContext *) { return nullptr; }
std::string exportVhalAuditJsonArray(size_t, bool) { return "[]"; }
std::string exportVhalStatsJsonObject() { return "{}"; }
void clearLayoutFontCaches() {}
} // namespace openfalcon

namespace {

using namespace openfalcon;

std::string readTextFileLocal(const std::string &path) {
    std::ifstream ifs(path, std::ios::binary);
    if (!ifs) return {};
    std::ostringstream oss;
    oss << ifs.rdbuf();
    return oss.str();
}

void removeFileIfExists(const std::string &path) {
    (void)::unlink(path.c_str());
}

int g_failed = 0;

void check(bool cond, const char *label) {
    if (!cond) {
        std::fprintf(stderr, "[FAIL] %s\n", label);
        ++g_failed;
    } else {
        std::printf("[PASS] %s\n", label);
    }
}

void testLowMemoryR3Profile() {
    const std::string r3Json = readTextFileLocal(std::string(OF_PROFILES_DIR) + "/youdao-r3-stock.json");
    check(!r3Json.empty(), "R3 profile JSON loaded from OF_PROFILES_DIR");

    ProfileDetectTestInputs in;
    in.simulateYoudaoStockDefaults = true;
    in.memTotalKb = 131072; // 128 MiB
    in.boardProfileJsonText = r3Json;
    RuntimePlatformProfile prof = evaluatePlatformProfileForTest(in);

    check(prof.effectiveRamTier() == DeviceRamTier::Sub192M, "R3 128MiB effectiveRamTier == Sub192M");
    check(prof.isLowMemorySub256M(), "R3 128MiB isLowMemorySub256M == true");
    check(prof.memory.maxIdleBackgroundApps == 0, "R3 maxIdleBackgroundApps == 0");
    check(prof.protectedResidentAppIds.empty(), "R3 protectedResidentAppIds cleared when maxIdle == 0");
    check(!prof.isProtectedResidentApp("openfalcon-sysui"), "R3 openfalcon-sysui is not protected resident");
    check(prof.effectiveStockSidecarBackend() == StockSidecarBackend::Disabled,
          "R3 effectiveStockSidecarBackend == Disabled");

    // applyShellModeToProfile must keep protectedResidentAppIds empty on low-RAM R3
    applyShellModeToProfile(prof, "openfalcon");
    check(prof.protectedResidentAppIds.empty(), "R3 applyShellModeToProfile preserves empty protected list");
    applyShellModeToProfile(prof, "stock");
    check(prof.protectedResidentAppIds.empty(), "R3 stock mode preserves empty protected list");
}

void testStandardProfilesAndShellPrefs(const std::string &tmpRoot) {
    const std::string p5Json = readTextFileLocal(std::string(OF_PROFILES_DIR) + "/youdao-p5-stock.json");
    const std::string x7pJson = readTextFileLocal(std::string(OF_PROFILES_DIR) + "/youdao-x7pro-stock.json");
    check(!p5Json.empty() && !x7pJson.empty(), "P5 and X7P profile JSONs loaded");

    ProfileDetectTestInputs p5In;
    p5In.simulateYoudaoStockDefaults = true;
    p5In.memTotalKb = 1048576; // 1 GiB
    p5In.boardProfileJsonText = p5Json;
    RuntimePlatformProfile p5 = evaluatePlatformProfileForTest(p5In);

    check(!p5.isLowMemorySub256M(), "P5 1GiB isLowMemorySub256M == false");
    check(p5.effectiveRamTier() == DeviceRamTier::High1GPlus, "P5 1GiB effectiveRamTier == High1GPlus");
    check(p5.memory.maxIdleBackgroundApps >= 1, "P5 maxIdleBackgroundApps >= 1");
    check(p5.isProtectedResidentApp("openfalcon-sysui"), "P5 openfalcon-sysui is protected resident");

    ProfileDetectTestInputs x7pIn;
    x7pIn.simulateYoudaoStockDefaults = true;
    x7pIn.memTotalKb = 1048576;
    x7pIn.boardProfileJsonText = x7pJson;
    RuntimePlatformProfile x7p = evaluatePlatformProfileForTest(x7pIn);
    check(!x7p.isLowMemorySub256M(), "X7P 1GiB isLowMemorySub256M == false");
    check(x7p.isProtectedResidentApp("openfalcon-sysui"), "X7P openfalcon-sysui is protected resident");

    // Verify shell prefs round-trip & deduplication in isolated OPENFALCON_ROOT
    check(shellPrefsPath(p5) == tmpRoot + "/shell_prefs.json", "shellPrefsPath uses OPENFALCON_ROOT");

    ShellPreferences toSave;
    toSave.shellMode = "stock";
    toSave.selectedHomeAppId = "openpen-home";
    toSave.selectedSysUiAppId = "openfalcon-sysui";
    toSave.touchMode = "game";
    toSave.pinnedApps = {"com.demo.music", "com.demo.timer", "com.demo.music"};
    check(saveShellPrefs(toSave, p5), "saveShellPrefs succeeds");

    ShellPreferences loaded = loadShellPrefs(p5);
    check(loaded.shellMode == "stock", "loaded shellMode == stock");
    check(loaded.touchMode == "game", "loaded touchMode == game");
    check(loaded.pinnedApps.size() == 2 &&
              loaded.pinnedApps[0] == "com.demo.music" &&
              loaded.pinnedApps[1] == "com.demo.timer",
          "loaded pinnedApps deduplicated and ordered");

    // Verify applyShellPrefsToProfile & applyShellModeToProfile switching
    p5.stockHomeAppId = "com.youdao.home";
    p5.stockTopPanelAppId = "com.youdao.toppanel";
    p5.quirks.useStockFalconSidecar = true;

    applyShellPrefsToProfile(p5, loaded);
    check(p5.defaultHomeAppId == "com.youdao.home", "stock mode switches defaultHomeAppId to stockHomeAppId");
    check(p5.topPanelAppId == "openfalcon-sysui", "stock mode with sidecar keeps custom sysui");
    check(p5.isProtectedResidentApp("openpen-home"), "openpen-home added to protected list");

    applyShellModeToProfile(p5, "openfalcon");
    check(p5.defaultHomeAppId == "openpen-home", "openfalcon mode restores custom home");
    check(p5.topPanelAppId == "openfalcon-sysui", "openfalcon mode keeps custom sysui");

    // When sidecar is unavailable in stock mode, topPanel falls back to stockTopPanelAppId
    p5.quirks.useStockFalconSidecar = false;
    applyShellModeToProfile(p5, "stock");
    check(p5.topPanelAppId == "com.youdao.toppanel", "stock mode without sidecar uses stockTopPanelAppId");
}

void testGuardrailEngineRouting(const std::string &tmpRoot) {
    check(runtimeGuardrailPolicyPath() == tmpRoot + "/runtime_guardrail_policy.json",
          "runtimeGuardrailPolicyPath uses OPENFALCON_ROOT");
    check(!reloadRuntimeGuardrailPolicyFromDisk(true),
          "initial guardrail policy reload returns false when file does not exist yet");

    // Reset to known baseline
    const GuardrailMode modeEnforce = GuardrailMode::Enforce;
    const uint32_t allFlags = kGuardProtectAllDefault;
    const AppEngineChoice preferStock = AppEngineChoice::StockSidecar;
    check(updateGlobalGuardrailPolicy(&modeEnforce, &allFlags, &preferStock),
          "updateGlobalGuardrailPolicy (prefer StockSidecar) succeeds");

    // Exclusive & unavailable-sidecar always resolve to OpenFalcon
    check(resolveEffectiveEngine("com.test.excl", false, true, false, true) == AppEngineChoice::OpenFalcon,
          "OF-exclusive app always uses OpenFalcon");
    check(resolveEffectiveEngine("com.test.nosidecar", true, false, false, false) == AppEngineChoice::OpenFalcon,
          "unavailable sidecar always uses OpenFalcon");
    // 32-bit compat without explicit override routes to OpenFalcon
    check(resolveEffectiveEngine("com.test.arm32", false, false, true, true) == AppEngineChoice::OpenFalcon,
          "requires32BitCompat defaults to OpenFalcon");
    // System preset routes to StockSidecar when sidecar is available
    check(resolveEffectiveEngine("com.youdao.dict", true, false, false, true) == AppEngineChoice::StockSidecar,
          "system preset routes to StockSidecar");
    // Third-party follows global thirdPartyPreferEngine
    check(resolveEffectiveEngine("com.third.party", false, false, false, true) == AppEngineChoice::StockSidecar,
          "third-party follows thirdPartyPreferEngine=StockSidecar");

    const AppEngineChoice preferOf = AppEngineChoice::OpenFalcon;
    check(updateGlobalGuardrailPolicy(nullptr, nullptr, &preferOf),
          "updateGlobalGuardrailPolicy (prefer OpenFalcon) succeeds");
    check(resolveEffectiveEngine("com.third.party", false, false, false, true) == AppEngineChoice::OpenFalcon,
          "third-party follows thirdPartyPreferEngine=OpenFalcon");
    check(resolveEffectiveEngine("com.youdao.dict", true, false, false, true) == AppEngineChoice::StockSidecar,
          "system preset remains StockSidecar despite third-party preference");

    // Per-app override persists across disk reload
    const AppEngineChoice overrideOf = AppEngineChoice::OpenFalcon;
    const AppGuardrailChoice overrideWarn = AppGuardrailChoice::Warn;
    check(setAppRuntimePolicyOverride("com.test.app", &overrideOf, &overrideWarn),
          "setAppRuntimePolicyOverride persists to disk");
    check(reloadRuntimeGuardrailPolicyFromDisk(true), "reload guardrail policy from disk succeeds");

    AppRuntimeOverride ov = getAppRuntimePolicyOverride("com.test.app");
    check(ov.engine == AppEngineChoice::OpenFalcon && ov.guardrail == AppGuardrailChoice::Warn,
          "reloaded per-app override matches");
    check(resolveEffectiveEngine("com.test.app", true, false, false, true) == AppEngineChoice::OpenFalcon,
          "per-app override takes precedence over system preset");
    check(resolveEffectiveEngine("com.test.app", true, true, false, true) == AppEngineChoice::OpenFalcon,
          "OF-exclusive still resolves to OpenFalcon");

    // Clear override by setting back to Auto/Inherit
    const AppEngineChoice overrideAuto = AppEngineChoice::Auto;
    const AppGuardrailChoice overrideInherit = AppGuardrailChoice::Inherit;
    check(setAppRuntimePolicyOverride("com.test.app", &overrideAuto, &overrideInherit),
          "clear per-app override succeeds");
    check(resolveEffectiveEngine("com.test.app", true, false, false, true) == AppEngineChoice::StockSidecar,
          "cleared per-app override falls back to system preset routing");
}

} // namespace

int main() {
    char tmpl[] = "/tmp/of_lifecycle_test_XXXXXX";
    char *dir = ::mkdtemp(tmpl);
    if (!dir) {
        std::fprintf(stderr, "[FAIL] mkdtemp failed\n");
        return 1;
    }
    const std::string tmpRoot(dir);
    ::setenv("OPENFALCON_ROOT", tmpRoot.c_str(), 1);
    ::unsetenv("OPENFALCON_POLICY_PATH");

    testLowMemoryR3Profile();
    testStandardProfilesAndShellPrefs(tmpRoot);
    testGuardrailEngineRouting(tmpRoot);

    removeFileIfExists(tmpRoot + "/shell_prefs.json");
    removeFileIfExists(tmpRoot + "/runtime_guardrail_policy.json");
    (void)::rmdir(tmpRoot.c_str());

    if (g_failed != 0) {
        std::fprintf(stderr, "lifecycle_policy_test FAILED (%d failures)\n", g_failed);
        return 1;
    }
    std::printf("lifecycle_policy_test ALL PASSED\n");
    return 0;
}
