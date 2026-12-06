// SPDX-License-Identifier: MIT
#include "openfalcon/platform_config.h"
#include "jquick/jquick_json.h"
#include "openfalcon/device_identity.h"
#include "openfalcon/renderer.h"

#include <cstdio>
#include <cstdlib>
#include <dlfcn.h>
#include <fstream>
#include <sys/stat.h>

namespace openfalcon {

namespace {

std::string readWholeFile(const char *path) {
    std::ifstream ifs(path, std::ios::binary);
    if (!ifs) return {};
    return std::string((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
}

bool fileExists(const char *path) {
    struct stat st{};
    return path && stat(path, &st) == 0;
}

#if defined(OF_PLATFORM_YOUDAO_STOCK)
WlCairoWindow *g_stockWin = nullptr;
StockPlatformAdapter::NavigateBackFn g_stockBackFn;
#endif

} // namespace

RuntimePlatformProfile detectPlatformProfile(bool stripModeFlag) {
    RuntimePlatformProfile prof;
    prof.stripMode = stripModeFlag;

#if defined(OF_PLATFORM_YOUDAO_STOCK)
    prof.osName = "YoudaoOS";
    prof.defaultHomeAppId = "8080222437664451";
    prof.readOnlyStockFs = true;
    prof.useStockJsapiExport = true;

    // Parse /etc/miniapp/resources/cfg.json for model-accurate viewport geometry
    std::string cfgTxt = readWholeFile("/etc/miniapp/resources/cfg.json");
    if (!cfgTxt.empty()) {
        std::string err;
        JQuick::Json cfg = JQuick::Json::parse(cfgTxt, err, JQuick::COMMENTS);
        const JQuick::Json &scr = cfg["screen"];
        if (scr.is_object()) {
            int w = scr["width"].int_value();
            int h = scr["height"].int_value();
            if (w >= 200 && h >= 100) {
                prof.screenWidth = w;
                prof.screenHeight = h;
                prof.xOffset = scr["xoffset"].int_value();
                prof.yOffset = scr["yoffset"].int_value();
                if (prof.yOffset > 0) {
                    prof.surfaceHeight = prof.screenHeight + prof.yOffset * 2;
                } else {
                    prof.surfaceHeight = prof.screenHeight;
                }
            }
        } else {
            int w = cfg["width"].int_value();
            int h = cfg["height"].int_value();
            if (w >= 200 && h >= 100) {
                prof.screenWidth = w;
                prof.screenHeight = h;
            }
        }
    }

    // Identify Youdao platform key & model from SKU / screen dimensions
    std::string sku = detail::readSysConfigValue("sku");
    if (sku.find("P5") != std::string::npos || prof.screenWidth == 960) {
        prof.platformId = "almond_platform";
        prof.deviceModel = "Youdao Dictionary Pen P5";
    } else if (sku.find("YDPY02") != std::string::npos || sku.find("X7") != std::string::npos ||
               prof.screenWidth == 1120) {
        prof.platformId = "plum_platform";
        prof.deviceModel = "Youdao Dictionary Pen X7 Pro";
    } else if (sku.find("P6") != std::string::npos) {
        prof.platformId = "coco_platform";
        prof.deviceModel = "Youdao Dictionary Pen P6";
    } else {
        prof.platformId = "x3s_platform";
        prof.deviceModel = "Youdao Dictionary Pen X3S";
    }
#else
    prof.platformId = "x3s_platform";
    prof.deviceModel = "Youdao Dictionary Pen X3S";
    prof.osName = "OpenPenOS";
    prof.defaultHomeAppId = "openpen-home";
    prof.screenWidth = 800;
    prof.screenHeight = 254;
    prof.xOffset = 0;
    prof.yOffset = 113;
    prof.surfaceHeight = 480;
#endif

    JQuick::setCustomEnvString("platform", prof.platformId);
    JQuick::setCustomEnvString("deviceModel", prof.deviceModel);
    JQuick::setCustomEnvInt("screenWidth", prof.screenWidth);
    JQuick::setCustomEnvInt("screenHeight", prof.screenHeight);
    return prof;
}

#if defined(OF_PLATFORM_YOUDAO_STOCK)

bool StockPlatformAdapter::init(WlCairoWindow *window, NavigateBackFn onBackKey) {
    // Ensure fontconfig/libc have zh_CN UTF-8 locale even when launched from a minimal adb/daemon env
    setenv("LC_ALL", "zh_CN.utf8", 0);
    setenv("LANG", "zh_CN.utf8", 0);

    g_stockWin = window;
    g_stockBackFn = std::move(onBackKey);

    JQuick::registerScreenFlippedCallback([](bool flipped) {
        if (g_stockWin) {
            g_stockWin->setGripHand(flipped ? PenGripHand::Right : PenGripHand::Left);
            g_stockWin->markDirty();
        }
    });

    JQuick::registerInjectKeyEventFunc([](JQuick::KeyAction action, KeyCode /*code*/, int /*flags*/) -> bool {
        if (action == JQuick::KeyDown && g_stockWin) {
            // Ensure fresh frame is presented immediately when Power button wakes DSI-1 from DPMS Off
            g_stockWin->markDirty();
        }
        // Return false so YKeyEventTranslator forwards Power (wake/sleep/poweroff),
        // Home (back/voice/top-panel), and Head (pen-tip OCR scan) to YButtonEventModule!
        return false;
    });

    // Note: Do NOT call YBrightnessModule::keepScreenOn() on physical TouchPhase::Down!
    // Stock Linux `input-event-daemon` already monitors /dev/input/event5 directly to reset
    // the screen-off idle timer. Calling YBrightnessModule::keepScreenOn() invokes yd_hal_tap(),
    // which opens /dev/input/event5 and injects synthetic (1025, 1025) + ABS_MT_TRACKING_ID=-1
    // events mid-press (~54-113ms later), corrupting active single-click touches.

    JQuick::clearCModuleLoaders();
    bool loadedAny = false;
    void *exportHandle = nullptr;
    for (const char *soPath : {
             "/etc/miniapp/jsapis/libjsapi_export_core.so",
             "/etc/miniapp/jsapis/libjsapi_export.so",
         }) {
        if (fileExists(soPath)) {
            void *h = nullptr;
            if (JQuick::loadSystemJsapiPlugin(soPath, &h)) {
                fprintf(stderr, "[OpenFalcon/Stock] Loaded stock hardware JSAPI plugin: %s\n", soPath);
                if (h) exportHandle = h;
                loadedAny = true;
            } else {
                fprintf(stderr, "[OpenFalcon/Stock] Warning: failed loading %s\n", soPath);
            }
        }
    }

    mSystemLoaders = JQuick::snapshotCModuleLoaders();
    fprintf(stderr, "[OpenFalcon/Stock] Captured %zu stock hardware JSAPI modules (loaded=%d)\n",
            mSystemLoaders.size(), loadedAny ? 1 : 0);

    // Ensure DRM/Weston panel & backlight wake immediately on startup even if prior session slept
    if (fileExists("/usr/bin/hal-screen")) {
        (void)system("/usr/bin/hal-screen on >/dev/null 2>&1");
    }
    using SingletonFn = void *(*)();
    if (exportHandle) {
        if (auto getBtnInst = reinterpret_cast<SingletonFn>(
                dlsym(exportHandle, "_ZN11YDALBASEAPI10YSingletonIN7YDALAPI18YButtonEventModuleEE8instanceEv"))) {
            (void)getBtnInst();
        }
    }

    return true;
}

void StockPlatformAdapter::shutdown() {
    if (g_stockWin) {
        g_stockWin->setPreTouchCallback(nullptr);
    }
    JQuick::registerScreenFlippedCallback(nullptr);
    JQuick::registerInjectKeyEventFunc(nullptr);
    g_stockBackFn = nullptr;
    g_stockWin = nullptr;
}

#endif

} // namespace openfalcon
