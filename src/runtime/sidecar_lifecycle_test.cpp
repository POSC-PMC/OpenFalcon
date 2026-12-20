// SPDX-License-Identifier: MIT
#include "jquick/jquick_abi.h"
#include "openfalcon/dom_bridge.h"
#include "openfalcon/platform_config.h"
#include "openfalcon/sidecar_registry.h"
#include "app_plugin_inspector.h"

extern "C" {
#include "quickjs.h"
}

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <sstream>
#include <string>
#include <sys/stat.h>
#include <unistd.h>

#ifndef OF_PROFILES_DIR
#define OF_PROFILES_DIR "profiles"
#endif

// Minimal standalone link stubs (matching lifecycle_policy_test.cpp)
namespace JQuick {
int getEnv(std::string &out) {
    out = "almond_platform";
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
void setActiveWindowRotated180(bool) {}
bool isActiveWindowRotated180() { return false; }
} // namespace openfalcon

namespace {

int g_failed = 0;

void check(bool cond, const char *label) {
    if (!cond) {
        std::fprintf(stderr, "[FAIL] %s\n", label);
        ++g_failed;
    } else {
        std::printf("[PASS] %s\n", label);
    }
}

std::string readText(const std::string &path) {
    std::ifstream ifs(path, std::ios::binary);
    if (!ifs) return {};
    std::ostringstream oss;
    oss << ifs.rdbuf();
    return oss.str();
}

void writeFile(const std::string &path, const std::string &data, mode_t mode = 0644) {
    std::ofstream ofs(path, std::ios::binary);
    ofs.write(data.data(), static_cast<std::streamsize>(data.size()));
    ofs.close();
    (void)::chmod(path.c_str(), mode);
}

openfalcon::RuntimePlatformProfile loadProfile(const char *jsonName, long memTotalKb) {
    openfalcon::ProfileDetectTestInputs in;
    in.simulateYoudaoStockDefaults = true;
    in.memTotalKb = memTotalKb;
    in.boardProfileJsonText = readText(std::string(OF_PROFILES_DIR) + "/" + jsonName);
    return openfalcon::evaluatePlatformProfileForTest(in);
}

void testHigh1GPlusRetention() {
    auto p5 = loadProfile("youdao-p5-stock.json", 1048576);
    auto t = openfalcon::resolveStockSidecarThresholds(p5);
    check(t.ramTier == openfalcon::DeviceRamTier::High1GPlus, "P5 ramTier == High1GPlus");
    check(t.abundantIdleTimeoutMs == 0, "P5 abundantIdleTimeoutMs == 0 (infinite warm residency)");

    openfalcon::StockSidecarEvalInput in;
    in.sidecarAlive = true;
    in.thresholds = t;
    in.memAvailableKB = 692 * 1024; // exact P5 reading from real device!
    in.hiddenElapsedMs = 3600LL * 1000LL; // 1 hour idle
    auto d = openfalcon::evaluateStockSidecarRetention(in);
    check(!d.shouldHibernate && d.nextCheckAfterMs == -1,
          "P5 692MB free stays warm after 1 hour with no wakeup timer");

    // Heavy subengine coexist when free RAM >= 260MB
    in.heavySubEngineLaunching = true;
    in.memAvailableKB = 450 * 1024;
    d = openfalcon::evaluateStockSidecarRetention(in);
    check(!d.shouldHibernate, "P5 450MB free coexists with Flutter/NativeGame launch");

    in.memAvailableKB = 220 * 1024;
    d = openfalcon::evaluateStockSidecarRetention(in);
    check(d.shouldHibernate && std::strcmp(d.reason, "heavy-subengine-mem") == 0,
          "P5 220MB free unloads sidecar on heavy subengine launch");

    // Moderate RAM (150..280MB): hibernates after 300s
    in.heavySubEngineLaunching = false;
    in.memAvailableKB = 200 * 1024;
    in.hiddenElapsedMs = 120 * 1000;
    d = openfalcon::evaluateStockSidecarRetention(in);
    check(!d.shouldHibernate && d.nextCheckAfterMs == 180 * 1000,
          "P5 200MB moderate RAM waits 300s total (180s left)");

    in.hiddenElapsedMs = 300 * 1000;
    d = openfalcon::evaluateStockSidecarRetention(in);
    check(d.shouldHibernate && std::strcmp(d.reason, "moderate-mem-idle") == 0,
          "P5 200MB moderate RAM hibernates at 300s");

    // Critical RAM (< 120MB): immediate hibernate
    in.memAvailableKB = 100 * 1024;
    in.hiddenElapsedMs = 0;
    d = openfalcon::evaluateStockSidecarRetention(in);
    check(d.shouldHibernate && std::strcmp(d.reason, "critical-low-memory") == 0,
          "P5 <120MB critical RAM hibernates immediately");
}

void testOverlayImmunityAndPins() {
    auto x3s = loadProfile("youdao-x3s-stock.json", 524288);
    auto t512 = openfalcon::resolveStockSidecarThresholds(x3s);
    check(t512.ramTier == openfalcon::DeviceRamTier::Standard512M, "X3S ramTier == Standard512M");

    // Pulling down openfalcon-sysui over a Stock app at 145MB free (old <200MB instant-kill!)
    openfalcon::StockSidecarEvalInput in;
    in.sidecarAlive = true;
    in.overlayPinned = true;
    in.memAvailableKB = 145 * 1024;
    in.hiddenElapsedMs = 600 * 1000;
    in.thresholds = t512;
    auto d = openfalcon::evaluateStockSidecarRetention(in);
    check(!d.shouldHibernate && d.resetHiddenTimer && d.nextCheckAfterMs == -1,
          "OverlayPinned immune at 145MB free on 512MB device & resets hidden timer");

    // Under critical OOM (< 85MB), even overlay must yield
    in.memAvailableKB = 70 * 1024;
    d = openfalcon::evaluateStockSidecarRetention(in);
    check(d.shouldHibernate && std::strcmp(d.reason, "critical-oom-under-overlay") == 0,
          "OverlayPinned yields under critical OOM (<85MB)");

    // keepAlive pin protects under moderate RAM
    in.overlayPinned = false;
    in.hasKeepAlivePinnedStockSession = true;
    in.memAvailableKB = 140 * 1024;
    in.hiddenElapsedMs = 3600 * 1000;
    d = openfalcon::evaluateStockSidecarRetention(in);
    check(!d.shouldHibernate, "keepAlive pinned stock session survives moderate RAM");

    // backStack protects under abundant RAM on 512MB
    in.hasKeepAlivePinnedStockSession = false;
    in.hasBackStackStockSession = true;
    in.memAvailableKB = 220 * 1024;
    in.hiddenElapsedMs = 900 * 1000;
    d = openfalcon::evaluateStockSidecarRetention(in);
    check(!d.shouldHibernate, "backStack stock session survives abundant RAM on 512MB");

    // Sub256M low-RAM safety (Iron Rule #4)
    auto x6p = loadProfile("youdao-x6pro-stock.json", 220 * 1024);
    auto t256 = openfalcon::resolveStockSidecarThresholds(x6p);
    openfalcon::StockSidecarEvalInput low;
    low.sidecarAlive = true;
    low.thresholds = t256;
    low.memAvailableKB = 80 * 1024;
    low.hiddenElapsedMs = 30 * 1000;
    d = openfalcon::evaluateStockSidecarRetention(low);
    check(d.shouldHibernate && std::strcmp(d.reason, "openfalcon-shell-idle") == 0,
          "Sub256M unloads after 30s idle (low-RAM iron rule)");

    low.overlayPinned = true;
    low.memAvailableKB = 80 * 1024;
    low.hiddenElapsedMs = 60 * 1000;
    d = openfalcon::evaluateStockSidecarRetention(low);
    check(!d.shouldHibernate && d.resetHiddenTimer,
          "Sub256M overlayPinned still exempt above critical 32MB");
}

void testSidecarRegistryAndPluginInspector(const std::string &tmpRoot) {
    ::setenv("OPENFALCON_ROOT", tmpRoot.c_str(), 1);
    ::unsetenv("OPENFALCON_ADDONS_DIR");
    ::unsetenv("OPENFALCON_COMPAT_FLUTTER_V1_DIR");
    ::unsetenv("OPENFALCON_COMPAT32_UCLIBC_BIN");

    const std::string canonFlutter = tmpRoot + "/addons/compat-flutter-v1";
    (void)::mkdir((tmpRoot + "/addons").c_str(), 0755);
    (void)::mkdir(canonFlutter.c_str(), 0755);
    (void)::mkdir((canonFlutter + "/bin").c_str(), 0755);
    (void)::mkdir((canonFlutter + "/lib").c_str(), 0755);
    (void)::mkdir((canonFlutter + "/share").c_str(), 0755);
    writeFile(canonFlutter + "/bin/flutter_subengine", "ELF", 0755);
    writeFile(canonFlutter + "/lib/libflutter_engine.so", "SO", 0755);
    writeFile(canonFlutter + "/share/icudtl.dat", "ICU", 0644);
    writeFile(canonFlutter + "/addon.json", "{\"version\":\"1.2.3\",\"channel\":\"beta\"}", 0644);

    auto info = openfalcon::inspectRegisteredAddon("compat-flutter-v1");
    check(info.installed && info.layout == "canonical", "Registry resolves canonical addons/compat-flutter-v1");
    check(info.version == "1.2.3" && info.channel == "beta", "Registry parses addon.json version/channel");

    // Legacy top-level fallback for compat32-uclibc
    const std::string legacy32 = tmpRoot + "/compat32-uclibc";
    (void)::mkdir(legacy32.c_str(), 0755);
    (void)::mkdir((legacy32 + "/bin").c_str(), 0755);
    writeFile(legacy32 + "/bin/miniapp32", "ELF32", 0755);
    auto info32 = openfalcon::inspectRegisteredAddon("compat32-uclibc");
    check(info32.installed && info32.layout == "legacy", "Registry falls back to legacy top-level compat32-uclibc");

    std::string diagJson = openfalcon::exportRegisteredAddonsDiagJson();
    check(diagJson.find("\"compat-flutter-v1\"") != std::string::npos &&
              diagJson.find("\"1.2.3\"") != std::string::npos,
          "exportRegisteredAddonsDiagJson emits installed addon metadata");

    // AppPluginInspector bounded chunk scan & cache
    const std::string ws = tmpRoot + "/app_video";
    (void)::mkdir(ws.c_str(), 0755);
    (void)::mkdir((ws + "/libs").c_str(), 0755);
    (void)::mkdir((ws + "/assets").c_str(), 0755);
    // Place token across 64KB chunk boundary!
    std::string blob(65536 - 4, '\0');
    blob += "VideoBridge";
    blob.append(1024, '\0');
    writeFile(ws + "/libs/libjsapi_bridge.so", blob, 0644);

    std::string elfBlob(4, '\0');
    elfBlob[0] = 0x7F; elfBlob[1] = 'E'; elfBlob[2] = 'L'; elfBlob[3] = 'F';
    elfBlob.append(65536 - 8, '\0');
    elfBlob += "drmModeSetCrtc";
    writeFile(ws + "/assets/custom_drm_bin", elfBlob, 0755);

    auto p5 = loadProfile("youdao-p5-stock.json", 1048576);
    openfalcon::AppOpenFalconManifest emptyMan;
    auto bp = openfalcon::runtime_internal::inspectAppBinaryProfile(ws, emptyMan, "VideoApp", p5);
    check(bp.hasHostVhalVideoPlugin, "AppPluginInspector detects VideoBridge across 64KB boundary");
    check(bp.hasExclusiveDrmTakeover, "AppPluginInspector detects drmModeSetCrtc across 64KB boundary");

    std::string cacheJson = openfalcon::runtime_internal::exportAppPluginCacheDiagJson();
    check(cacheJson.find("app_video") != std::string::npos,
          "exportAppPluginCacheDiagJson records scanned workspace");
    openfalcon::runtime_internal::invalidateAppBinaryProfileCache(ws);
}

} // namespace

int main() {
    char tmpl[] = "/tmp/of_sidecar_test_XXXXXX";
    char *dir = ::mkdtemp(tmpl);
    if (!dir) {
        std::fprintf(stderr, "mkdtemp failed\n");
        return 1;
    }
    testHigh1GPlusRetention();
    testOverlayImmunityAndPins();
    testSidecarRegistryAndPluginInspector(dir);

    std::string rmCmd = std::string("rm -rf ") + dir;
    (void)::system(rmCmd.c_str());

    if (g_failed != 0) {
        std::fprintf(stderr, "[FAIL] sidecar_lifecycle_test: %d failures\n", g_failed);
        return 1;
    }
    std::printf("[PASS] sidecar_lifecycle_test all checks passed.\n");
    return 0;
}
