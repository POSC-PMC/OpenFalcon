// SPDX-License-Identifier: MIT
#pragma once

#include "openfalcon/system_jsapis.h"

#include <cstddef>
#include <cstdint>
#include <string>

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
bool mkdirRecursivePosix(const std::string &path);
bool ensureParentDirPosix(const std::string &filePath);
bool removeRecursivePosix(const std::string &path);
std::string runCmdCapture(const std::string &cmd);
void invokeSuccessIfPresent(JSContext *ctx, int argc, JSValueConst *argv, JSValue payload);
std::string resolveAppLocalPath(JSContext *ctx, const std::string &p);
std::string resolveFsPath(JSContext *ctx, const std::string &p, bool forWrite = false);
std::string extractOptStrProp(JSContext *ctx, JSValueConst v, const char *prop, const std::string &def = "");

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

std::string urlEncodeComponent(const std::string &s);
void closeWebSocketsForAppImpl(const std::string &appId);

} // namespace openfalcon::jsapi_internal
