// SPDX-License-Identifier: MIT
#include "jquick/jquick_abi.h"
#include "openfalcon/dom_bridge.h"
#include "openfalcon/platform_config.h"

#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <string>
#include <sys/stat.h>
#include <unistd.h>

// Minimal standalone link stubs (same pattern as pkg_security_test.cpp)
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
void clearLayoutFontCaches() {}
} // namespace openfalcon

namespace {

using namespace openfalcon;

std::string loadProfileText(const char *fileName) {
    const std::string path = std::string(OF_PROFILES_DIR) + "/" + fileName;
    std::ifstream ifs(path, std::ios::binary);
    if (!ifs) {
        fprintf(stderr, "[FAIL] Cannot read profile file: %s\n", path.c_str());
        std::exit(1);
    }
    return std::string((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
}

RuntimePlatformProfile evalFile(const char *fileName,
                                bool stockDefaults,
                                size_t memTotalKb = 524288,
                                const std::string &stockCfg = "",
                                const std::string &sku = "",
                                const std::string &dtModel = "") {
    ProfileDetectTestInputs in;
    in.stripModeFlag = true;
    in.simulateYoudaoStockDefaults = stockDefaults;
    in.memTotalKb = memTotalKb;
    in.stockCfgJsonText = stockCfg;
    in.sku = sku;
    in.dtModel = dtModel;
    in.boardProfileJsonText = loadProfileText(fileName);
    return evaluatePlatformProfileForTest(in);
}

void testAll12ProfilesGolden() {
    struct Expect {
        const char *file;
        bool stock;
        size_t memKb;
        const char *boardId;
        const char *platformId;
        int w;
        int h;
        int yOff;
        int surfH;
        bool leftHand;
        bool rightRot180;
    };

    const Expect kTable[] = {
        {"youdao-x3s.json",                false, 1048576, "youdao-x3s",   "x3s_platform",        800, 254, 113, 480, true,  true},
        {"youdao-p5-openpenos.json",       false, 1048576, "youdao-p5",    "almond_platform",     960, 266, 107, 480, true,  false},
        {"youdao-p5-stock.json",           true,  1048576, "youdao-p5",    "almond_platform",     960, 266, 107, 480, true,  false},
        {"youdao-x3s-stock.json",          true,  1048576, "youdao-x3s",   "x3s_platform",        800, 254, 113, 480, true,  false},
        {"youdao-x3-stock.json",           true,  1048576, "youdao-x3",    "cherry3326_platform", 800, 254, 113, 480, true,  false},
        {"youdao-x7pro-stock.json",        true,  1048576, "youdao-x7pro", "popcorn_platform",    936, 280,   0, 280, true,  false},
        {"youdao-x7-stock.json",           true,  1048576, "youdao-x7",    "orange_platform",     960, 266, 107, 480, true,  false},
        {"youdao-p6-stock.json",           true,  1048576, "youdao-p6",    "olive_platform",      960, 266, 107, 480, true,  false},
        {"youdao-x6pro-rk3562-stock.json", true,  1048576, "youdao-x6pro", "melon_platform",      960, 266, 107, 480, true,  false},
        {"youdao-x6pro-stock.json",        true,   262144, "youdao-x6pro", "melon_platform",      960, 266,   0, 266, true,  false},
        {"youdao-x5-stock.json",           true,   262144, "youdao-x5",    "coco_platform",       800, 254,   0, 254, true,  false},
        {"youdao-r3-stock.json",           true,   131072, "youdao-r3",    "y11_platform",        640, 172,   0, 172, false, false},
    };

    for (const auto &e : kTable) {
        RuntimePlatformProfile p = evalFile(e.file, e.stock, e.memKb);
        if (p.boardId != e.boardId || p.platformId != e.platformId ||
            p.screenWidth != e.w || p.screenHeight != e.h ||
            p.yOffset != e.yOff || p.surfaceHeight != e.surfH ||
            p.supportsLeftHandMode != e.leftHand || p.gripRightRotates180 != e.rightRot180) {
            fprintf(stderr,
                    "[FAIL] Golden mismatch for %s:\n"
                    "  got: board=%s plat=%s %dx%d yOff=%d surfH=%d left=%d rot180=%d\n"
                    "  exp: board=%s plat=%s %dx%d yOff=%d surfH=%d left=%d rot180=%d\n",
                    e.file,
                    p.boardId.c_str(), p.platformId.c_str(), p.screenWidth, p.screenHeight,
                    p.yOffset, p.surfaceHeight, int(p.supportsLeftHandMode), int(p.gripRightRotates180),
                    e.boardId, e.platformId, e.w, e.h, e.yOff, e.surfH, int(e.leftHand), int(e.rightRot180));
            std::exit(1);
        }
    }
    printf("[PASS] testAll12ProfilesGolden\n");
}

void testRegressionGuards() {
    // 1. P5 OpenPenOS profile regression guard (Bug #1)
    {
        auto p = evalFile("youdao-p5-openpenos.json", false, 1048576);
        assert(!p.gripRightRotates180);
        assert(p.topPanelAppId == "openfalcon-sysui");
        assert(p.isProtectedResidentApp("openfalcon-sysui"));
    }

    // 2. X7P Y02-1 sibling platformId preservation
    {
        auto p = evalFile("youdao-x7pro-stock.json", true, 1048576,
                          R"({"platform":"y02_1_platform","screen":{"width":936,"height":280,"xoffset":0,"yoffset":0,"direction":270}})",
                          "OVERHEAD_Y02-1_SKU_CHN_PRO",
                          "Youdao RK3562 Y02-1");
        assert(p.boardId == "youdao-x7pro");
        assert(p.platformId == "y02_1_platform");
        assert(p.screenWidth == 936 && p.screenHeight == 280);
    }

    // 3. X7 Orange DRM strip + touch offset
    {
        auto p = evalFile("youdao-x7-stock.json", true, 1048576);
        assert(p.platformId == "orange_platform");
        assert(p.screenWidth == 960 && p.screenHeight == 266);
        assert(p.yOffset == 107);
        assert(p.display.tpXOffset == 113);
    }

    // 4. X6 Pro dual-SoC disambiguation (Gen1 CV1826 fbdev vs Gen2 RK3562 Wayland+Weston)
    {
        auto cv = evalFile("youdao-x6pro-stock.json", true, 262144);
        auto rk = evalFile("youdao-x6pro-rk3562-stock.json", true, 1048576);
        assert(cv.platformId == "melon_platform");
        assert(cv.yOffset == 0 && cv.surfaceHeight == 266);
        assert(cv.memory.maxIdleBackgroundApps == 0);
        assert(rk.platformId == "melon_platform");
        assert(rk.yOffset == 107 && rk.surfaceHeight == 480);
        assert(rk.memory.maxIdleBackgroundApps > 0);
        assert(rk.quirks.westonHandlesSpinRotation);
        // When runtime detects melon_pro_platform (e.g. RK3562 X6 Pro sibling), verify json doesn't clobber it
        assert(rk.platformId == "melon_platform");
        // When stock cfg.json reports melon_pro_platform + X62 SKU, preserve melon_pro_platform through board JSON
        auto rkPro = evalFile("youdao-x6pro-rk3562-stock.json", true, 1048576,
                              R"({"platform":"melon_pro_platform","screen":{"width":960,"height":266,"xoffset":0,"yoffset":107,"direction":270}})",
                              "OVERHEAD_X62_SKU_CHN_PLUS");
        assert(rkPro.boardId == "youdao-x6pro");
        assert(rkPro.platformId == "melon_pro_platform");
        assert(rkPro.quirks.westonHandlesSpinRotation);
    }

    // 5. X3 vs X3S p5-stock siblings
    {
        auto x3 = evalFile("youdao-x3-stock.json", true, 524288);
        auto x3s = evalFile("youdao-x3s-stock.json", true, 1048576);
        assert(x3.platformId == "cherry3326_platform");
        assert(x3s.platformId == "x3s_platform");
        assert(x3.screenWidth == 800 && x3.screenHeight == 254 && x3.surfaceHeight == 480);
        assert(x3s.screenWidth == 800 && x3s.screenHeight == 254 && x3s.surfaceHeight == 480);
        // Stock cfg.json identifying cherry3566_platform must also be preserved on sibling hardware
        auto x3sCfg = evalFile("youdao-x3s-stock.json", true, 1048576,
                               R"({"platform":"cherry3566_platform","screen":{"width":800,"height":254,"xoffset":0,"yoffset":113,"direction":270}})",
                               "OVERHEAD_CHERRY3566_SKU_CHN_STD");
        assert(x3sCfg.platformId == "cherry3566_platform");
    }

    // 6. R3 128 MiB low-RAM guard
    {
        auto r3 = evalFile("youdao-r3-stock.json", true, 131072);
        assert(r3.platformId == "y11_platform");
        assert(r3.screenWidth == 640 && r3.screenHeight == 172);
        assert(!r3.supportsLeftHandMode);
        assert(r3.memory.maxIdleBackgroundApps == 0);
        assert(r3.protectedResidentAppIds.empty());
        assert(!r3.isProtectedResidentApp("openfalcon-sysui"));
        assert(r3.memory.jsHeapLimitBytes <= 32ULL * 1024ULL * 1024ULL);
    }

    // 7. X6P CV1826 maxIdleBackgroundApps == 0 clears protectedResidentAppIds at runtime
    {
        auto x6cv = evalFile("youdao-x6pro-stock.json", true, 262144);
        assert(x6cv.memory.maxIdleBackgroundApps == 0);
        assert(x6cv.protectedResidentAppIds.empty());
        assert(!x6cv.isProtectedResidentApp("openfalcon-sysui"));
    }

    // 8. Version constant matches release track
    {
        std::string ver = kOpenFalconVersion;
        assert(ver.find("0.4.3") == 0);
    }

    // 9. Orthogonal capability axes & provenance diagnostics
    {
        auto x7 = evalFile("youdao-x7-stock.json", true, 1048576);
        assert(x7.effectiveCompositorTopology() == CompositorTopology::SelfManagedWeston);
        assert(x7.effectiveStockSidecarBackend() == StockSidecarBackend::DrmEvdev);
        assert(x7.effectiveGpuBootstrapPolicy() == GpuBootstrapPolicy::GuardedKernelModule);
        assert(!x7.isLowMemorySub256M());

        auto y021 = evalFile("youdao-x7pro-stock.json", true, 1048576,
                             R"({"platform":"y02_1_platform","screen":{"width":936,"height":280,"xoffset":0,"yoffset":0,"direction":270}})",
                             "OVERHEAD_Y02-1_SKU_CHN_PRO",
                             "Youdao RK3562 Y02-1");
        assert(y021.effectiveGpuBootstrapPolicy() == GpuBootstrapPolicy::PreloadedFwMali);
        assert(y021.effectiveCompositorTopology() == CompositorTopology::SelfManagedWeston);

        auto r3 = evalFile("youdao-r3-stock.json", true, 131072);
        assert(r3.effectiveCompositorTopology() == CompositorTopology::DirectDrm);
        assert(r3.effectiveStockSidecarBackend() == StockSidecarBackend::Disabled);
        assert(r3.effectiveGpuBootstrapPolicy() == GpuBootstrapPolicy::None);
        assert(r3.isLowMemorySub256M());

        auto x5 = evalFile("youdao-x5-stock.json", true, 262144);
        assert(x5.effectiveCompositorTopology() == CompositorTopology::DirectFbdev);
        assert(x5.effectiveStockSidecarBackend() == StockSidecarBackend::FbdevEvdev);

        auto p6 = evalFile("youdao-p6-stock.json", true, 1048576);
        assert(p6.effectiveCompositorTopology() == CompositorTopology::ExternalWayland);
        assert(p6.effectiveStockSidecarBackend() == StockSidecarBackend::WaylandXdg);
        assert(p6.effectiveGpuBootstrapPolicy() == GpuBootstrapPolicy::PreloadedFwMali);

        auto p5 = evalFile("youdao-p5-stock.json", true, 1048576);
        assert(p5.effectiveCompositorTopology() == CompositorTopology::ExternalWayland);
        assert(p5.effectiveStockSidecarBackend() == StockSidecarBackend::WaylandWlShell);
        assert(!p5.resolutionTrace.empty());

        std::string diagJson = exportEffectiveProfileDiagJson(y021);
        assert(diagJson.find("\"platformId\":\"y02_1_platform\"") != std::string::npos);
        assert(diagJson.find("\"gpuBootstrap\":\"preloaded_fw_mali\"") != std::string::npos);
        assert(diagJson.find("\"resolutionTrace\":[") != std::string::npos);
        assert(diagJson.find("\"activeEnv\":{") != std::string::npos);
    }

    printf("[PASS] testRegressionGuards\n");
}

} // namespace

int main() {
    std::string tmpRoot = "/tmp/of_prof_test_" + std::to_string(getpid());
    mkdir(tmpRoot.c_str(), 0755);
    setenv("OPENFALCON_ROOT", tmpRoot.c_str(), 1);
    setenv("OPENFALCON_CONFIG_DIR", tmpRoot.c_str(), 1);

    testAll12ProfilesGolden();
    testRegressionGuards();

    printf("ALL profile_matrix_test PASSED\n");
    return 0;
}
