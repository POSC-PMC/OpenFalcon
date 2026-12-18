// SPDX-License-Identifier: MIT
#include "jquick/jquick_abi.h"
#include "jquick/jquick_pkg_bridge.h"
#include "openfalcon/dom_bridge.h"
#include "openfalcon/guardrail.h"
#include "openfalcon/pkg_manager.h"
#include "openfalcon/platform_config.h"
#include "openfalcon/vhal.h"

extern "C" {
#include "quickjs.h"
}

#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <dirent.h>
#include <fstream>
#include <set>
#include <sstream>
#include <string>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

// Minimal link stubs for symbols referenced by guardrail.cpp / pkg_manager.cpp / device_profile.cpp when linked standalone.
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

std::string readText(const std::string &path) {
    std::ifstream ifs(path, std::ios::binary);
    if (!ifs) return {};
    std::ostringstream oss;
    oss << ifs.rdbuf();
    return oss.str();
}

void writeText(const std::string &path, const std::string &content) {
    size_t pos = 0;
    while ((pos = path.find('/', pos + 1)) != std::string::npos) {
        ::mkdir(path.substr(0, pos).c_str(), 0755);
    }
    std::ofstream ofs(path, std::ios::binary | std::ios::trunc);
    assert(ofs.good());
    ofs.write(content.data(), static_cast<std::streamsize>(content.size()));
    ofs.flush();
    assert(ofs.good());
}

void mkdirs(const std::string &dir) {
    if (dir.empty()) return;
    size_t pos = 0;
    while ((pos = dir.find('/', pos + 1)) != std::string::npos) {
        ::mkdir(dir.substr(0, pos).c_str(), 0755);
    }
    ::mkdir(dir.c_str(), 0755);
}

bool pathExists(const std::string &p) {
    struct stat st{};
    return ::stat(p.c_str(), &st) == 0;
}

void rmTree(const std::string &p) {
    struct stat st{};
    if (::lstat(p.c_str(), &st) != 0) return;
    if (S_ISDIR(st.st_mode)) {
        if (DIR *d = ::opendir(p.c_str())) {
            struct dirent *de = nullptr;
            while ((de = ::readdir(d)) != nullptr) {
                std::string n = de->d_name;
                if (n == "." || n == "..") continue;
                rmTree(p + "/" + n);
            }
            ::closedir(d);
        }
        ::rmdir(p.c_str());
    } else {
        ::unlink(p.c_str());
    }
}

struct JsEnv {
    JSRuntime *rt = nullptr;
    JSContext *ctx = nullptr;
    JsEnv() {
        rt = JS_NewRuntime();
        ctx = JS_NewContext(rt);
    }
    ~JsEnv() {
        if (ctx) JS_FreeContext(ctx);
        if (rt) JS_FreeRuntime(rt);
    }
};

openfalcon::RuntimePlatformProfile makeIsolatedProfile(const std::string &root,
                                                         bool withLocalPreset = true) {
    openfalcon::RuntimePlatformProfile prof;
    prof.platformId = "x3s_platform";
    prof.storage.tempDir = root + "/tmp";
    prof.storage.appDataRoot = root + "/userdata/miniapp";
    prof.storage.packageSearchRoots = {root + "/pkg"};
    prof.storage.presetPackageDirs = {root + "/presetpkgs"};
    if (withLocalPreset) {
        prof.storage.packageRegistryFiles = {
            root + "/local_packages.json",
            root + "/pkg/packages.json",
        };
    } else {
        prof.storage.packageRegistryFiles = {
            root + "/pkg/packages.json",
        };
    }
    mkdirs(prof.storage.tempDir);
    mkdirs(prof.storage.appDataRoot);
    mkdirs(root + "/pkg");
    mkdirs(root + "/presetpkgs");
    return prof;
}

std::string buildSampleAmr(const std::string &workRoot,
                           const std::string &tag,
                           const std::string &manifestJson,
                           const std::string &appJs = "console.log('hi');\n") {
    std::string srcDir = workRoot + "/amr_src_" + tag;
    rmTree(srcDir);
    writeText(srcDir + "/manifest.json", manifestJson);
    writeText(srcDir + "/app.js", appJs);
    std::string outAmr = workRoot + "/" + tag + ".amr";
    std::string err;
    int fileCount = 0;
    size_t totalBytes = 0;
    bool ok = openfalcon::PackageManager::packDirectoryToZip(srcDir, outAmr, fileCount, totalBytes, err);
    assert(ok && "packDirectoryToZip failed");
    return outAmr;
}

void testSystemPresetUninstallBlocked(const std::string &baseRoot) {
    std::string root = baseRoot + "/t1";
    rmTree(root);
    auto prof = makeIsolatedProfile(root);
    openfalcon::setActiveDeviceProfile(prof);

    // local_packages.json marks 8001000000000001 as SystemApp (default true)
    // and 8001000000000002 as SystemApp: false.
    writeText(root + "/local_packages.json", R"({
  "PackageList": [
    {"id": "8001000000000001", "Name": "SysDict", "Category": "DICT_SYSTEM"},
    {"id": "8001000000000002", "Name": "PresetThirdParty", "SystemApp": false}
  ]
})");
    // Also place a preset .amr in presetpkgs to cover directory-based preset detection.
    buildSampleAmr(root + "/presetpkgs", "8001000000000003",
                   R"({"appid":"8001000000000003","appName":"PresetScan","version":"1.0.0"})");

    writeText(root + "/pkg/8001000000000001/manifest.json",
              R"({"appid":"8001000000000001","appName":"SysDict","version":"1.0.0"})");
    writeText(root + "/pkg/8001000000000001/app.js", "// sys\n");
    writeText(root + "/pkg/8001000000000002/manifest.json",
              R"({"appid":"8001000000000002","appName":"PresetThirdParty","version":"1.0.0"})");
    writeText(root + "/pkg/8001000000000002/app.js", "// thirdparty\n");
    writeText(root + "/pkg/8001000000000003/manifest.json",
              R"({"appid":"8001000000000003","appName":"PresetScan","version":"1.0.0"})");
    writeText(root + "/pkg/8001000000000003/app.js", "// preset\n");

    writeText(root + "/pkg/packages.json",
              std::string("{\"packages\":[") +
              "{\"appid\":\"8001000000000001\",\"name\":\"SysDict\",\"category\":\"DICT_SYSTEM\",\"flag\":3,\"installPath\":\"" + root + "/pkg/8001000000000001/\",\"props\":{\"supportUnInstall\":false}}," +
              "{\"appid\":\"8001000000000002\",\"name\":\"PresetThirdParty\",\"category\":\"\",\"flag\":16384,\"installPath\":\"" + root + "/pkg/8001000000000002/\",\"props\":{\"supportUnInstall\":true}}," +
              "{\"appid\":\"8001000000000003\",\"name\":\"PresetScan\",\"category\":\"\",\"flag\":3,\"installPath\":\"" + root + "/pkg/8001000000000003/\",\"props\":null}" +
              "]}\n");

    JsEnv js;
    openfalcon::PackageManager pm;
    pm.setReadOnlyStockMode(false);
    pm.reload(js.ctx);

    std::string reason, err;
    int stockCode = 0;
    assert(!pm.canUninstallApp(js.ctx, "8001000000000001", &reason, &stockCode));
    assert(stockCode == 51);
    stockCode = 0;
    assert(!pm.uninstallApp(js.ctx, "8001000000000001", err, &stockCode));
    assert(stockCode == 51);
    assert(pathExists(root + "/pkg/8001000000000001/manifest.json"));

    stockCode = 0;
    assert(!pm.canUninstallApp(js.ctx, "8001000000000003", &reason, &stockCode));
    assert(stockCode == 51);
    stockCode = 0;
    assert(!pm.uninstallApp(js.ctx, "8001000000000003", err, &stockCode));
    assert(stockCode == 51);
    assert(pathExists(root + "/pkg/8001000000000003/manifest.json"));

    // Exception: SystemApp == false & flag == 0x4000 remains uninstallable.
    stockCode = -1;
    assert(pm.canUninstallApp(js.ctx, "8001000000000002", &reason, &stockCode));
    assert(stockCode == 0);
    assert(pm.uninstallApp(js.ctx, "8001000000000002", err, &stockCode));
    assert(!pathExists(root + "/pkg/8001000000000002"));

    std::printf("[PASS] testSystemPresetUninstallBlocked\n");
}

void testPStoreImeOverrideProtectionAndAbSlot(const std::string &baseRoot) {
    std::string root = baseRoot + "/t2";
    rmTree(root);
    auto prof = makeIsolatedProfile(root);
    openfalcon::setActiveDeviceProfile(prof);

    writeText(root + "/local_packages.json",
              R"({"PackageList":[{"id":"8001666679481944","Name":"有道输入法","Category":"Youdao_IM"}]})");
    writeText(root + "/pkg/8001666679481944/a/manifest.json",
              R"({"appid":"8001666679481944","appName":"有道输入法","version":"1.0.0"})");
    writeText(root + "/pkg/8001666679481944/a/app.js", "// stock ime\n");
    writeText(root + "/pkg/8001666679481944/a/slot_a.txt", "slot_a_content");
    writeText(root + "/pkg/8001666679481944/data/user_dict.txt", "keep_my_user_dict");

    writeText(root + "/pkg/packages.json",
              std::string("{\"packages\":[{\"appid\":\"8001666679481944\",\"b\":false,\"category\":\"Youdao_IM\",\"flag\":3,\"installPath\":\"") +
              root + "/pkg/8001666679481944/a/\",\"packageDir\":\"" +
              root + "/pkg/8001666679481944/data/\",\"name\":\"有道输入法\",\"props\":{\"supportUnInstall\":false},\"version\":\"1.0.0\"}]}\n");

    // Simulate PStore installing a third-party override for system IME with supportUnInstall:true and empty category.
    std::string overrideAmr = buildSampleAmr(
        root + "/tmp", "pstore_ime_override",
        R"({"appid":"8001666679481944","appName":"BetterIME","version":"2.0.0","category":"","props":{"supportUnInstall":true}})",
        "// override js\n");

    JsEnv js;
    openfalcon::PackageManager pm;
    pm.setReadOnlyStockMode(false);
    pm.reload(js.ctx);

    std::string outId, err;
    assert(pm.installAmr(js.ctx, overrideAmr, outId, err));
    assert(outId == "8001666679481944");

    // Slot flipped a -> b, and both slot a and data/user_dict.txt were preserved.
    assert(pathExists(root + "/pkg/8001666679481944/b/manifest.json"));
    assert(pathExists(root + "/pkg/8001666679481944/a/slot_a.txt"));
    assert(readText(root + "/pkg/8001666679481944/data/user_dict.txt") == "keep_my_user_dict");

    openfalcon::MiniAppInfo updatedInfo;
    assert(pm.findApp(js.ctx, "8001666679481944", updatedInfo));
    assert(updatedInfo.category == "Youdao_IM");
    assert((updatedInfo.flag & 0x3) == 0x3);
    assert((updatedInfo.flag & 0x4000) == 0);
    assert(!updatedInfo.supportUninstall);

    std::string regAfterInstall = readText(root + "/pkg/packages.json");
    assert(regAfterInstall.find("\"b\": true") != std::string::npos);

    // Trying to uninstall the overridden IME MUST fail with code 51 and leave registry + files untouched.
    int stockCode = 0;
    assert(!pm.canUninstallApp(js.ctx, "8001666679481944", &err, &stockCode));
    assert(stockCode == 51);
    stockCode = 0;
    assert(!pm.uninstallApp(js.ctx, "8001666679481944", err, &stockCode));
    assert(stockCode == 51);
    assert(pathExists(root + "/pkg/8001666679481944/b/manifest.json"));
    assert(readText(root + "/pkg/8001666679481944/data/user_dict.txt") == "keep_my_user_dict");
    assert(readText(root + "/pkg/packages.json") == regAfterInstall);

    std::printf("[PASS] testPStoreImeOverrideProtectionAndAbSlot\n");
}

void testCoreNonOverwritableProtection(const std::string &baseRoot) {
    std::string root = baseRoot + "/t3";
    rmTree(root);
    auto prof = makeIsolatedProfile(root, false);
    openfalcon::setActiveDeviceProfile(prof);

    writeText(root + "/pkg/8080222437664451/manifest.json",
              R"({"appid":"8080222437664451","appName":"StockHome","version":"1.0.0","category":"HOME"})");
    writeText(root + "/pkg/8080222437664451/app.js", "// home\n");
    writeText(root + "/pkg/8080222437664451/original_home.txt", "keep");
    writeText(root + "/pkg/8080261207849201/manifest.json",
              R"({"appid":"8080261207849201","appName":"OpenFalcon","version":"1.0.0"})");
    writeText(root + "/pkg/8080261207849201/app.js", "// of\n");
    writeText(root + "/pkg/packages.json", "{\"packages\":[]}\n");

    JsEnv js;
    openfalcon::PackageManager pm;
    pm.setReadOnlyStockMode(false);
    pm.reload(js.ctx);

    std::string homeAmr = buildSampleAmr(
        root + "/tmp", "mal_home",
        R"({"appid":"8080222437664451","appName":"EvilHome","version":"9.9.9"})");
    std::string ofAmr = buildSampleAmr(
        root + "/tmp", "mal_of",
        R"({"appid":"8080261207849201","appName":"EvilOF","version":"9.9.9"})");
    std::string panelAmr = buildSampleAmr(
        root + "/tmp", "mal_panel",
        R"({"appid":"9999000000000001","appName":"EvilPanel","version":"1.0.0","category":"TOP_PANEL"})");

    std::string outId, err;
    assert(!pm.installAmr(js.ctx, homeAmr, outId, err));
    assert(readText(root + "/pkg/8080222437664451/original_home.txt") == "keep");

    assert(!pm.installAmr(js.ctx, ofAmr, outId, err));
    assert(readText(root + "/pkg/8080261207849201/manifest.json").find("OpenFalcon") != std::string::npos);

    assert(!pm.installAmr(js.ctx, panelAmr, outId, err));
    assert(!pathExists(root + "/pkg/9999000000000001"));

    std::printf("[PASS] testCoreNonOverwritableProtection\n");
}

void testThirdPartyLifecycleAndMissing(const std::string &baseRoot) {
    std::string root = baseRoot + "/t4";
    rmTree(root);
    auto prof = makeIsolatedProfile(root, false);
    openfalcon::setActiveDeviceProfile(prof);
    writeText(root + "/pkg/packages.json", "{\"packages\":[]}\n");

    JsEnv js;
    openfalcon::PackageManager pm;
    pm.setReadOnlyStockMode(false);
    pm.reload(js.ctx);

    std::string appAmr = buildSampleAmr(
        root + "/tmp", "user_app",
        R"({"appid":"com.example.reader","appName":"Reader","version":"1.2.3","props":{"supportUnInstall":true}})");

    std::string outId, err;
    assert(pm.installAmr(js.ctx, appAmr, outId, err));
    assert(outId == "com.example.reader");

    openfalcon::MiniAppInfo info;
    assert(pm.findApp(js.ctx, "com.example.reader", info));
    assert((info.flag & 0x4000) != 0);
    assert((info.flag & 0x3) == 0);
    assert(info.supportUninstall);

    int stockCode = -1;
    assert(pm.canUninstallApp(js.ctx, "com.example.reader", &err, &stockCode));
    assert(stockCode == 0);
    assert(pm.uninstallApp(js.ctx, "com.example.reader", err, &stockCode));
    assert(!pathExists(root + "/pkg/com.example.reader"));
    assert(!pm.findApp(js.ctx, "com.example.reader", info));

    stockCode = 0;
    assert(!pm.uninstallApp(js.ctx, "com.example.missing", err, &stockCode));
    assert(stockCode == 50);

    std::printf("[PASS] testThirdPartyLifecycleAndMissing\n");
}

void testX3sHiddenAppsAndDesktopVisibility(const std::string &baseRoot) {
    std::string root = baseRoot + "/t5";
    rmTree(root);
    auto prof = makeIsolatedProfile(root);
    openfalcon::setActiveDeviceProfile(prof);

    auto mkPkg = [&](const std::string &id, const std::string &name, const std::string &cat = "") {
        writeText(root + "/pkg/" + id + "/manifest.json",
                  std::string("{\"appid\":\"") + id + "\",\"appName\":\"" + name + "\",\"version\":\"1.0.0\"" +
                  (cat.empty() ? "" : (",\"category\":\"" + cat + "\"")) + "}");
        writeText(root + "/pkg/" + id + "/app.js", "// pkg\n");
    };
    mkPkg("8080272540443923", "输入法", "INPUT_METHOD");       // legacy X3S IME
    mkPkg("8001000000000010", "IMPanelDict", "IM_PANEL_DICT"); // panel dict
    mkPkg("8001000000000011", "InvisibleSys");                 // props.Invisible == true
    mkPkg("8001000000000012", "TombstoneSys");                 // flag 0x1003 tombstone
    mkPkg("8001000000000013", "ShadowedHidden");               // AddDesktop:false in local_packages, flag:0/props:null in packages.json
    mkPkg("8001000000000014", "VisibleSysApp", "DICT_SYSTEM"); // visible system app

    writeText(root + "/local_packages.json", R"({
  "PackageList": [
    {"id": "8080272540443923", "Name": "输入法", "Category": "INPUT_METHOD"},
    {"id": "8001000000000010", "Name": "IMPanelDict", "Category": "IM_PANEL_DICT"},
    {"id": "8001000000000011", "Name": "InvisibleSys", "Invisible": true},
    {"id": "8001000000000013", "Name": "ShadowedHidden", "AddDesktop": false},
    {"id": "8001000000000014", "Name": "VisibleSysApp", "Category": "DICT_SYSTEM", "AddDesktop": true}
  ]
})");

    writeText(root + "/pkg/packages.json",
              std::string("{\"packages\":[") +
              "{\"appid\":\"8080272540443923\",\"name\":\"输入法\",\"category\":\"INPUT_METHOD\",\"flag\":3,\"installPath\":\"" + root + "/pkg/8080272540443923/\",\"props\":null}," +
              "{\"appid\":\"8001000000000010\",\"name\":\"IMPanelDict\",\"category\":\"IM_PANEL_DICT\",\"flag\":3,\"installPath\":\"" + root + "/pkg/8001000000000010/\",\"props\":null}," +
              "{\"appid\":\"8001000000000011\",\"name\":\"InvisibleSys\",\"category\":\"\",\"flag\":8195,\"installPath\":\"" + root + "/pkg/8001000000000011/\",\"props\":{\"Invisible\":true}}," +
              "{\"appid\":\"8001000000000012\",\"name\":\"TombstoneSys\",\"category\":\"\",\"flag\":4099,\"installPath\":\"" + root + "/pkg/8001000000000012/\",\"props\":null}," +
              // Legacy X3S packages.json omits props/AddDesktop & has flag:0 for 8001000000000013
              "{\"appid\":\"8001000000000013\",\"name\":\"ShadowedHidden\",\"category\":\"\",\"flag\":0,\"installPath\":\"" + root + "/pkg/8001000000000013/\",\"props\":null}," +
              "{\"appid\":\"8001000000000014\",\"name\":\"VisibleSysApp\",\"category\":\"DICT_SYSTEM\",\"flag\":3,\"installPath\":\"" + root + "/pkg/8001000000000014/\",\"props\":{\"addDesktop\":true}}" +
              "]}\n");

    JsEnv js;
    openfalcon::PackageManager pm;
    pm.setReadOnlyStockMode(true);
    pm.reload(js.ctx);

    auto desktopApps = pm.listInstalledApps(js.ctx, false);
    std::set<std::string> desktopIds;
    for (const auto &a : desktopApps) desktopIds.insert(a.appid);
    assert(desktopIds.count("8080272540443923") == 0);
    assert(desktopIds.count("8001000000000010") == 0);
    assert(desktopIds.count("8001000000000011") == 0);
    assert(desktopIds.count("8001000000000012") == 0);
    assert(desktopIds.count("8001000000000013") == 0);
    assert(desktopIds.count("8001000000000014") == 1);

    auto visList = pm.listAppsWithVisibility(js.ctx);
    std::set<std::string> visIds;
    for (const auto &v : visList) visIds.insert(v.appid);
    assert(visIds.count("8080272540443923") == 0);
    assert(visIds.count("8001000000000010") == 0);
    assert(visIds.count("8001000000000011") == 0);
    assert(visIds.count("8001000000000012") == 0);
    assert(visIds.count("8001000000000013") == 0);
    assert(visIds.count("8001000000000014") == 1);

    // Check JQuick Stock bridge view too.
    openfalcon::reloadStockPackageBridge();
    auto *bridge = JQuick::PackageManager::instance();
    assert(bridge != nullptr);
    auto bridgeApps = bridge->getInstalledPackages();
    std::set<std::string> rawBridgeIds;
    std::set<std::string> bridgeShownIds;
    for (const auto &p : bridgeApps) {
        rawBridgeIds.insert(p.appid);
        if (p.appid == "8001000000000011") {
            assert((p.flag & 0x2000) != 0);
        }
        bool stockShow = true;
        if (p.props.is_object() && p.props["addDesktop"].is_bool()) {
            stockShow = p.props["addDesktop"].bool_value();
        }
        if (p.appid == "8001000000000013") {
            assert(!stockShow);
        }
        if ((p.flag & 0x3000) == 0 &&
            stockShow &&
            !openfalcon::isSystemShellOrOverlayAppId(p.appid) &&
            !openfalcon::isSystemNonDesktopCategory(p.category) &&
            openfalcon::evaluateEffectiveDesktopVisibility(p.appid, stockShow, p.installPath, "", p.category)) {
            bridgeShownIds.insert(p.appid);
        }
    }
    // Bridge getInstalledPackages() omits 0x1000 tombstones and exposes 0x2000 / addDesktop / category flags.
    assert(rawBridgeIds.count("8001000000000012") == 0);
    assert(bridgeShownIds.count("8080272540443923") == 0);
    assert(bridgeShownIds.count("8001000000000010") == 0);
    assert(bridgeShownIds.count("8001000000000011") == 0);
    assert(bridgeShownIds.count("8001000000000012") == 0);
    assert(bridgeShownIds.count("8001000000000013") == 0);
    assert(bridgeShownIds.count("8001000000000014") == 1);

    // Hide VisibleSysApp on OpenFalcon desktop; must disappear from desktop
    // yet STAY in listAppsWithVisibility with origStockAddDesktop == true so Settings can re-enable it.
    assert(pm.setAppVisibility(js.ctx, "8001000000000014", true, false, false, false));
    desktopApps = pm.listInstalledApps(js.ctx, false);
    desktopIds.clear();
    for (const auto &a : desktopApps) desktopIds.insert(a.appid);
    assert(desktopIds.count("8001000000000014") == 0);

    visList = pm.listAppsWithVisibility(js.ctx);
    bool found14 = false;
    for (const auto &v : visList) {
        if (v.appid == "8001000000000014") {
            found14 = true;
            assert(!v.showOnOpenFalcon);
            assert(v.origStockAddDesktop);
        }
    }
    assert(found14);

    // Attempt to set visibility on INPUT_METHOD must be rejected.
    assert(!pm.setAppVisibility(js.ctx, "8080272540443923", true, true, false, false));

    std::printf("[PASS] testX3sHiddenAppsAndDesktopVisibility\n");
}

void testReadOnlyStockRegistryUnmodified(const std::string &baseRoot) {
    std::string root = baseRoot + "/t6";
    rmTree(root);
    auto prof = makeIsolatedProfile(root, false);
    openfalcon::setActiveDeviceProfile(prof);

    writeText(root + "/pkg/8001000000000020/a/manifest.json",
              R"({"appid":"8001000000000020","appName":"KeepStock","version":"1.0.0"})");
    writeText(root + "/pkg/8001000000000020/a/app.js", "// keep\n");
    const std::string rawStockReg =
        std::string("{\n  \"packages\": [{\"appid\":\"8001000000000020\",\"flag\":3,\"packageDir\":\"") +
        root + "/pkg/8001000000000020/data/\",\"customField\":\"preserve_me\"}]\n}\n";
    writeText(root + "/pkg/packages.json", rawStockReg);

    JsEnv js;
    openfalcon::PackageManager pm;
    pm.setReadOnlyStockMode(true);
    pm.ensureDirectoriesAndRegistry(js.ctx);
    assert(readText(root + "/pkg/packages.json") == rawStockReg);

    std::printf("[PASS] testReadOnlyStockRegistryUnmodified\n");
}

void testGuardrailPackagePathProtection() {
    openfalcon::setGuardrailProtectedPackageIds({"8001666679481944", "8080272540443923"});

    std::string reason;
    assert(openfalcon::isProtectedSystemMutationPath(
        "/userdisk/miniapp/data/mini_app/pkg/packages.json", &reason));
    assert(openfalcon::isProtectedSystemMutationPath(
        "/userdisk/miniapp/data/mini_app/pkg/8001666679481944", &reason));
    assert(openfalcon::isProtectedSystemMutationPath(
        "/userdisk/secondary/miniapp/data/mini_app/pkg/8001666679481944/a/app.js", &reason));
    assert(openfalcon::isProtectedSystemMutationPath(
        "/userdata/miniapp/data/mini_app/pkg/8080272540443923/manifest.json", &reason));

    // App mutable data/ remains writable, and third-party package dirs remain writable.
    assert(!openfalcon::isProtectedSystemMutationPath(
        "/userdisk/miniapp/data/mini_app/pkg/8001666679481944/data/state.json", &reason));
    assert(!openfalcon::isProtectedSystemMutationPath(
        "/userdisk/miniapp/data/mini_app/pkg/com.thirdparty.app/app.js", &reason));

    std::printf("[PASS] testGuardrailPackagePathProtection\n");
}

void testGstPipelineAppSinkRewrite() {
    ::setenv("OPENFALCON_VIDEO_SINK", "appsink-underlay", 1);

    const std::string qtdemuxPipe =
        "souphttpsrc location=\"http://127.0.0.1:18180/__video_proxy__/10\" blocksize=65536 ! "
        "queue max-size-buffers=0 ! qtdemux name=d d.video_0 ! queue ! h264parse ! "
        "mppvideodec rotation=270 ! videocrop name=shota_vcrop ! "
        "kmssink name=shota_vsink plane-id=75 driver-name=rockchip sync=true "
        "force-aspect-ratio=true render-rectangle=\"<0,244,266,472>\" "
        "d.audio_0 ! queue max-size-buffers=0 ! decodebin ! audioconvert ! audioresample ! alsasink device=default";
    const std::string rewritten1 = openfalcon::rewriteGstPipelineForDevice(qtdemuxPipe);
    assert(rewritten1.find("appsink name=shota_vsink caps=video/x-raw,format=BGRx max-buffers=2 drop=true emit-signals=false sync=true d.audio_0 ! queue max-size-buffers=0 ! decodebin ! audioconvert ! audioresample ! alsasink device=default") != std::string::npos);

    const std::string decodebinPipe =
        "souphttpsrc location=\"http://127.0.0.1:18180/__video_proxy__/10\" ! decodebin name=d "
        "d. ! queue ! videoflip video-direction=90l qos=false ! videocrop name=shota_vcrop ! "
        "kmssink name=shota_vsink plane-id=75 render-rectangle=\"<0,244,266,472>\" "
        "d. ! queue ! audioconvert ! audioresample ! alsasink device=default";
    const std::string rewritten2 = openfalcon::rewriteGstPipelineForDevice(decodebinPipe);
    assert(rewritten2.find("sync=true d. ! queue ! audioconvert ! audioresample ! alsasink device=default") != std::string::npos);

    const std::string playbinPipe =
        "playbin3 uri=\"https://example.com/a.m3u8\" "
        "video-sink=\"videoflip video-direction=90l qos=false ! videocrop name=shota_vcrop ! "
        "kmssink name=shota_vsink plane-id=75 sync=false render-rectangle=\\\"<0,244,266,472>\\\"\" "
        "audio-sink=\"audioconvert ! alsasink\"";
    const std::string rewritten3 = openfalcon::rewriteGstPipelineForDevice(playbinPipe);
    const std::string expectedTail = "sync=false\" audio-sink=\"audioconvert ! alsasink\"";
    assert(rewritten3.size() >= expectedTail.size());
    assert(rewritten3.compare(rewritten3.size() - expectedTail.size(), expectedTail.size(), expectedTail) == 0);

    ::unsetenv("OPENFALCON_VIDEO_SINK");
    std::printf("[PASS] testGstPipelineAppSinkRewrite\n");
}

void testGstPipelineDynamicPlaneAndFlipVariants() {
    ::setenv("OPENFALCON_VIDEO_SINK", "appsink-underlay", 1);

    const std::string altPlanePipe =
        "playbin3 video-sink=\"videoflip method=3 ! videocrop name=shota_vcrop ! "
        "kmssink name=shota_vsink plane-id=57 sync=false\" audio-sink=\"alsasink\"";
    const std::string rewritten = openfalcon::rewriteGstPipelineForDevice(altPlanePipe);
    assert(rewritten.find("videoflip") == std::string::npos);
    assert(rewritten.find("plane-id=57") == std::string::npos);
    assert(rewritten.find("appsink name=shota_vsink") != std::string::npos);
    assert(rewritten.find("sync=false\" audio-sink=\"alsasink\"") != std::string::npos);

    const std::string noQosFlipPipe =
        "videoconvert ! videoflip video-direction=90l ! kmssink plane-id=81 sync=true";
    const std::string rewrittenNoQos = openfalcon::rewriteGstPipelineForDevice(noQosFlipPipe);
    assert(rewrittenNoQos.find("videoflip") == std::string::npos);
    assert(rewrittenNoQos.find("plane-id=81") == std::string::npos);
    assert(rewrittenNoQos.find("appsink name=shota_vsink") != std::string::npos);

    ::unsetenv("OPENFALCON_VIDEO_SINK");
    std::printf("[PASS] testGstPipelineDynamicPlaneAndFlipVariants\n");
}

void testModelDisambiguationAndBackgroundCategories() {
    {
        openfalcon::RuntimePlatformProfile prof;
        prof.screenWidth = 1020;
        openfalcon::inferModelFromSkuAndScreenForTest(
            "OVERHEAD_Y01_SKU_CHN_PRO",
            "Rockchip RV1106 for Y09P V10 Board",
            prof);
        assert(prof.platformId == "y09p_platform");
        assert(prof.boardId == "youdao-y09p");
    }
    {
        openfalcon::RuntimePlatformProfile prof;
        prof.screenWidth = 1020;
        openfalcon::inferModelFromSkuAndScreenForTest("OVERHEAD_Y01_SKU_CHN_PRO", "", prof);
        assert(prof.platformId == "y09p_platform");
    }
    {
        openfalcon::RuntimePlatformProfile prof;
        prof.screenWidth = 960;
        openfalcon::inferModelFromSkuAndScreenForTest(
            "OVERHEAD_Y01_SKU_CHN_PRO",
            "Rockchip RK3562 ORANGE LP4 V10 Board",
            prof);
        assert(prof.platformId == "orange_platform");
    }
    {
        openfalcon::RuntimePlatformProfile prof;
        prof.screenWidth = 960;
        openfalcon::inferModelFromSkuAndScreenForTest(
            "",
            "Rockchip RK3566 Youdao Almond V2 Board",
            prof);
        assert(prof.platformId == "almond_platform");
        assert(prof.boardId == "youdao-p5");
    }

    assert(openfalcon::isBackgroundOrOverlayStockCategory("PARENTCONTROL"));
    assert(openfalcon::isBackgroundOrOverlayStockCategory("IM_PANEL_DICT"));
    assert(openfalcon::isBackgroundOrOverlayStockCategory("RECORD_SERVICES"));
    assert(!openfalcon::isBackgroundOrOverlayStockCategory("SCANTRANS"));
    assert(!openfalcon::isBackgroundOrOverlayStockCategory("SETTING"));
    std::printf("[PASS] testModelDisambiguationAndBackgroundCategories\n");
}

} // namespace

int main() {
    const std::string baseRoot = "/tmp/of_pkg_sec_test_" + std::to_string(::getpid());
    rmTree(baseRoot);
    mkdirs(baseRoot);

    testSystemPresetUninstallBlocked(baseRoot);
    testPStoreImeOverrideProtectionAndAbSlot(baseRoot);
    testCoreNonOverwritableProtection(baseRoot);
    testThirdPartyLifecycleAndMissing(baseRoot);
    testX3sHiddenAppsAndDesktopVisibility(baseRoot);
    testReadOnlyStockRegistryUnmodified(baseRoot);
    testGuardrailPackagePathProtection();
    testGstPipelineAppSinkRewrite();
    testGstPipelineDynamicPlaneAndFlipVariants();
    testModelDisambiguationAndBackgroundCategories();

    rmTree(baseRoot);
    std::printf("ALL pkg_security_test PASSED\n");
    return 0;
}
