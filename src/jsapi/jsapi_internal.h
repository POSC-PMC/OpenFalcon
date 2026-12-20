// SPDX-License-Identifier: MIT
#pragma once

#include "openfalcon/system_jsapis.h"

#include <cstddef>
#include <cstdint>
#include <string>

namespace JQuick {
struct PackageInfo;
}

namespace openfalcon::jsapi_internal {

struct JsApiHostContext {
    WlCairoWindow *win = nullptr;
    PackageManager *pkg = nullptr;
    PowerManager *pwr = nullptr;
    SystemSessionHooks hooks;
};

JsApiHostContext &jsapiHostCtx();

struct ExportEntry {
    const char *name;
    JSCFunction *fn;
    int nargs;
};

JSModuleDef *buildSimpleCModuleRaw(JSContext *ctx,
                                   const char *modName,
                                   const ExportEntry *entries,
                                   size_t count,
                                   const char *extraAlias = nullptr,
                                   JSCFunction *customCtor = nullptr,
                                   int ctorNargs = 1,
                                   const char *extraAlias2 = nullptr);

template <size_t N>
inline JSModuleDef *buildSimpleCModule(JSContext *ctx,
                                       const char *modName,
                                       const ExportEntry (&entries)[N],
                                       const char *extraAlias = nullptr,
                                       JSCFunction *customCtor = nullptr,
                                       int ctorNargs = 1,
                                       const char *extraAlias2 = nullptr) {
    return buildSimpleCModuleRaw(ctx, modName, entries, N, extraAlias, customCtor, ctorNargs, extraAlias2);
}

// Shared helpers implemented in system_jsapis.cpp
JSValue makeResolvedPromise(JSContext *ctx, JSValue val);
JSValue makeRejectedPromise(JSContext *ctx, const std::string &msg);
JSValue js_noop_stub(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv);
JSValue js_stub_true(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv);
JSValue js_global_on(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv);
JSValue js_global_off(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv);
JSValue js_global_getBrightness(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv);
JSValue js_global_setBrightness(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv);
bool checkCallerShellPermission(JSContext *ctx, const char *permSpec, const char *apiName);
bool hasCallerShellPermissionSilent(JSContext *ctx, const char *permSpec);
std::string escapeJson(const std::string &s);
bool mkdirRecursivePosix(const std::string &path);
bool ensureParentDirPosix(const std::string &filePath);
bool removeRecursivePosix(const std::string &path);
std::string runCmdCapture(const std::string &cmd);
void invokeSuccessIfPresent(JSContext *ctx, int argc, JSValueConst *argv, JSValue payload);
std::string resolveAppLocalPath(JSContext *ctx, const std::string &p);
std::string resolveFsPath(JSContext *ctx, const std::string &p, bool forWrite = false);
std::string extractOptStrProp(JSContext *ctx, JSValueConst v, const char *prop, const std::string &def = "");
JSValue parseJsonOrString(JSContext *ctx, const std::string &raw);
std::string stringifyJsArgToJson(JSContext *ctx, JSValueConst v, const char *def = "{}");
int64_t nextWifiScanSeq();

// Shared FS argument helpers implemented in jsapi_fs_storage.cpp
std::string extractFsPathArg(JSContext *ctx, JSValueConst v);
bool extractBinaryData(JSContext *ctx,
                       JSValueConst v,
                       const uint8_t **outPtr,
                       size_t *outLen,
                       std::string &tmpStr,
                       const char *&cstrToFree);

// Domain module loaders
JSModuleDef *loadFsModule(JSContext *ctx, const char *name);
JSModuleDef *loadPathModule(JSContext *ctx, const char *name);
JSModuleDef *loadStorageModule(JSContext *ctx, const char *name);
JSModuleDef *loadCryptoModule(JSContext *ctx, const char *name);
JSModuleDef *loadZipModule(JSContext *ctx, const char *name);
JSModuleDef *loadSqlite3Module(JSContext *ctx, const char *name);
JSModuleDef *loadHttpModule(JSContext *ctx, const char *name);

// Split domain modules (Phase 9)
JSModuleDef *loadPmModule(JSContext *ctx, const char *name);
JSModuleDef *loadAmModule(JSContext *ctx, const char *name);
JSModuleDef *loadUpdaterModule(JSContext *ctx, const char *name);
JSValue serializeStockPkgToJs(JSContext *ctx, const JQuick::PackageInfo &p);
JSValue js_am_startApp(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv);
JSValue js_pm_isAppPinned(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv);
JSValue js_pm_getPinnedApps(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv);
JSValue js_pm_getMaxPinnedApps(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv);
JSValue js_pm_setAppPinned(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv);

#if defined(OF_WITH_BUILTIN_HW_JSAPIS)
JSModuleDef *loadVolumeModule(JSContext *ctx, const char *name);
JSModuleDef *loadSoundModule(JSContext *ctx, const char *name);
JSModuleDef *loadWifiModule(JSContext *ctx, const char *name);
JSModuleDef *loadBluetoothModule(JSContext *ctx, const char *name);
JSModuleDef *loadHeadSetInfoModule(JSContext *ctx, const char *name);
JSModuleDef *loadBrightnessModule(JSContext *ctx, const char *name);
JSModuleDef *loadOcrModule(JSContext *ctx, const char *name);
JSModuleDef *loadAsrModule(JSContext *ctx, const char *name);
JSModuleDef *loadAiModule(JSContext *ctx, const char *name);
void registerAidEventListener(JSContext *ctx, const char *mapProp, int argc, JSValueConst *argv);
void unregisterAidEventListener(JSContext *ctx, const char *mapProp, int argc, JSValueConst *argv);
int emitAidEventMap(JSContext *ctx, const char *mapProp, const char *evName, JSValueConst payload);
JSValue js_ai_getStatus(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv);
JSValue js_ai_getModels(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv);
JSValue js_ai_selectModel(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv);
#endif

std::string urlEncodeComponent(const std::string &s);
void closeWebSocketsForAppImpl(const std::string &appId);

} // namespace openfalcon::jsapi_internal
