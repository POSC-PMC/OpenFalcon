// SPDX-License-Identifier: MIT
#include "sidecar_qjs_polyfills.h"
#include "openfalcon/posix_path_utils.h"

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <fstream>
#include <map>
#include <mutex>
#include <sstream>
#include <string>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/types.h>
#include <unistd.h>
#include <vector>

namespace openfalcon::sidecar_internal {
namespace {

// --- Zero-Link-Dependency QuickJS Polyfills for Older Stock libfalcon.so ('fs'/'path'/'storage'/'util') ---

struct SidecarQjsApi {
    using RegisterCModFn = void (*)(const char *, JSModuleDef *(*)(JSContext *, const char *));
    using NewCModFn = JSModuleDef *(*)(JSContext *, const char *, int (*)(JSContext *, JSModuleDef *));
    using AddModExpFn = int (*)(JSContext *, JSModuleDef *, const char *);
    using SetModExpFn = int (*)(JSContext *, JSModuleDef *, const char *, JSValue);
    using NewObjFn = JSValue (*)(JSContext *);
    using NewArrFn = JSValue (*)(JSContext *);
    using NewStrLenFn = JSValue (*)(JSContext *, const char *, size_t);
    using NewCFunc2Fn = JSValue (*)(JSContext *, JSCFunction *, const char *, int, JSCFunctionEnum, int);
    using FreeValFn = void (*)(JSContext *, JSValue);
    using GetGlobalFn = JSValue (*)(JSContext *);
    using GetPropStrFn = JSValue (*)(JSContext *, JSValueConst, const char *);
    using SetPropStrFn = int (*)(JSContext *, JSValueConst, const char *, JSValue);
    using DefPropStrFn = int (*)(JSContext *, JSValueConst, const char *, JSValue, int);
    using SetPropU32Fn = int (*)(JSContext *, JSValueConst, uint32_t, JSValue);
    using ToCStrLen2Fn = const char *(*)(JSContext *, size_t *, JSValueConst, JS_BOOL);
    using FreeCStrFn = void (*)(JSContext *, const char *);
    using ToBoolFn = int (*)(JSContext *, JSValueConst);
    using ToInt32Fn = int (*)(JSContext *, int32_t *, JSValueConst);
    using ToInt64Fn = int (*)(JSContext *, int64_t *, JSValueConst);
    using IsFnFn = JS_BOOL (*)(JSContext *, JSValueConst);
    using NewAbCopyFn = JSValue (*)(JSContext *, const uint8_t *, size_t);
    using GetAbFn = uint8_t *(*)(JSContext *, size_t *, JSValueConst);
    using GetTaBufFn = JSValue (*)(JSContext *, JSValueConst, size_t *, size_t *, size_t *);
    using NewPromCapFn = JSValue (*)(JSContext *, JSValue *);
    using CallFn = JSValue (*)(JSContext *, JSValueConst, JSValueConst, int, JSValueConst *);
    using NewErrFn = JSValue (*)(JSContext *);
    using GetExcFn = JSValue (*)(JSContext *);
    using JsonStrFn = JSValue (*)(JSContext *, JSValueConst, JSValueConst, JSValueConst);
    using EvalFn = JSValue (*)(JSContext *, const char *, size_t, const char *, int);

    RegisterCModFn registerCModuleLoader = nullptr;
    NewCModFn newCModule = nullptr;
    AddModExpFn addModuleExport = nullptr;
    SetModExpFn setModuleExport = nullptr;
    NewObjFn newObject = nullptr;
    NewArrFn newArray = nullptr;
    NewStrLenFn newStringLen = nullptr;
    NewCFunc2Fn newCFunction2 = nullptr;
    FreeValFn freeValue = nullptr;
    GetGlobalFn getGlobalObject = nullptr;
    GetPropStrFn getPropertyStr = nullptr;
    SetPropStrFn setPropertyStr = nullptr;
    DefPropStrFn definePropertyValueStr = nullptr;
    SetPropU32Fn setPropertyUint32 = nullptr;
    ToCStrLen2Fn toCStringLen2 = nullptr;
    FreeCStrFn freeCString = nullptr;
    ToBoolFn toBool = nullptr;
    ToInt32Fn toInt32 = nullptr;
    ToInt64Fn toInt64 = nullptr;
    IsFnFn isFunction = nullptr;
    NewAbCopyFn newArrayBufferCopy = nullptr;
    GetAbFn getArrayBuffer = nullptr;
    GetTaBufFn getTypedArrayBuffer = nullptr;
    NewPromCapFn newPromiseCapability = nullptr;
    CallFn call = nullptr;
    NewErrFn newError = nullptr;
    GetExcFn getException = nullptr;
    JsonStrFn jsonStringify = nullptr;
    EvalFn eval = nullptr;

    void resolve() {
        registerCModuleLoader = reinterpret_cast<RegisterCModFn>(::dlsym(RTLD_DEFAULT, "registerCModuleLoader"));
        newCModule = reinterpret_cast<NewCModFn>(::dlsym(RTLD_DEFAULT, "JS_NewCModule"));
        addModuleExport = reinterpret_cast<AddModExpFn>(::dlsym(RTLD_DEFAULT, "JS_AddModuleExport"));
        setModuleExport = reinterpret_cast<SetModExpFn>(::dlsym(RTLD_DEFAULT, "JS_SetModuleExport"));
        newObject = reinterpret_cast<NewObjFn>(::dlsym(RTLD_DEFAULT, "JS_NewObject"));
        newArray = reinterpret_cast<NewArrFn>(::dlsym(RTLD_DEFAULT, "JS_NewArray"));
        newStringLen = reinterpret_cast<NewStrLenFn>(::dlsym(RTLD_DEFAULT, "JS_NewStringLen"));
        newCFunction2 = reinterpret_cast<NewCFunc2Fn>(::dlsym(RTLD_DEFAULT, "JS_NewCFunction2"));
        freeValue = reinterpret_cast<FreeValFn>(::dlsym(RTLD_DEFAULT, "__JS_FreeValue"));
        getGlobalObject = reinterpret_cast<GetGlobalFn>(::dlsym(RTLD_DEFAULT, "JS_GetGlobalObject"));
        getPropertyStr = reinterpret_cast<GetPropStrFn>(::dlsym(RTLD_DEFAULT, "JS_GetPropertyStr"));
        setPropertyStr = reinterpret_cast<SetPropStrFn>(::dlsym(RTLD_DEFAULT, "JS_SetPropertyStr"));
        definePropertyValueStr = reinterpret_cast<DefPropStrFn>(::dlsym(RTLD_DEFAULT, "JS_DefinePropertyValueStr"));
        setPropertyUint32 = reinterpret_cast<SetPropU32Fn>(::dlsym(RTLD_DEFAULT, "JS_SetPropertyUint32"));
        toCStringLen2 = reinterpret_cast<ToCStrLen2Fn>(::dlsym(RTLD_DEFAULT, "JS_ToCStringLen2"));
        freeCString = reinterpret_cast<FreeCStrFn>(::dlsym(RTLD_DEFAULT, "JS_FreeCString"));
        toBool = reinterpret_cast<ToBoolFn>(::dlsym(RTLD_DEFAULT, "JS_ToBool"));
        toInt32 = reinterpret_cast<ToInt32Fn>(::dlsym(RTLD_DEFAULT, "JS_ToInt32"));
        toInt64 = reinterpret_cast<ToInt64Fn>(::dlsym(RTLD_DEFAULT, "JS_ToInt64"));
        isFunction = reinterpret_cast<IsFnFn>(::dlsym(RTLD_DEFAULT, "JS_IsFunction"));
        newArrayBufferCopy = reinterpret_cast<NewAbCopyFn>(::dlsym(RTLD_DEFAULT, "JS_NewArrayBufferCopy"));
        getArrayBuffer = reinterpret_cast<GetAbFn>(::dlsym(RTLD_DEFAULT, "JS_GetArrayBuffer"));
        getTypedArrayBuffer = reinterpret_cast<GetTaBufFn>(::dlsym(RTLD_DEFAULT, "JS_GetTypedArrayBuffer"));
        newPromiseCapability = reinterpret_cast<NewPromCapFn>(::dlsym(RTLD_DEFAULT, "JS_NewPromiseCapability"));
        call = reinterpret_cast<CallFn>(::dlsym(RTLD_DEFAULT, "JS_Call"));
        newError = reinterpret_cast<NewErrFn>(::dlsym(RTLD_DEFAULT, "JS_NewError"));
        getException = reinterpret_cast<GetExcFn>(::dlsym(RTLD_DEFAULT, "JS_GetException"));
        jsonStringify = reinterpret_cast<JsonStrFn>(::dlsym(RTLD_DEFAULT, "JS_JSONStringify"));
        eval = reinterpret_cast<EvalFn>(::dlsym(RTLD_DEFAULT, "JS_Eval"));
    }

    bool ready() const {
        return registerCModuleLoader && newCModule && addModuleExport && setModuleExport &&
               newObject && newArray && newStringLen && newCFunction2 && freeValue &&
               getGlobalObject && getPropertyStr && setPropertyStr && definePropertyValueStr &&
               setPropertyUint32 && toCStringLen2 && freeCString && toBool && toInt32 &&
               toInt64 && isFunction && newArrayBufferCopy && getArrayBuffer &&
               getTypedArrayBuffer && newPromiseCapability && call && newError &&
               getException && jsonStringify;
    }
};

SidecarQjsApi g_scQjs;
std::once_flag g_scJqPolyfillOnce;
std::mutex g_scStorageMutex;

inline void scJsFreeValue(JSContext *ctx, JSValue v) {
    if (JS_VALUE_HAS_REF_COUNT(v)) {
        auto *p = reinterpret_cast<JSRefCountHeader *>(JS_VALUE_GET_PTR(v));
        if (--p->ref_count <= 0 && g_scQjs.freeValue) {
            g_scQjs.freeValue(ctx, v);
        }
    }
}

inline JSValue scJsNewString(JSContext *ctx, const std::string &s) {
    return g_scQjs.newStringLen(ctx, s.data(), s.size());
}

inline JSValue scJsNewCStr(JSContext *ctx, const char *s) {
    const char *p = s ? s : "";
    return g_scQjs.newStringLen(ctx, p, std::strlen(p));
}

inline JSValue scJsNewFunc(JSContext *ctx, JSCFunction *fn, const char *name, int nargs) {
    return g_scQjs.newCFunction2(ctx, fn, name, nargs, JS_CFUNC_generic, 0);
}

inline JSValue scJsNewFuncMagic(JSContext *ctx, JSCFunctionMagic *fn, const char *name,
                                int nargs, int magic) {
    return g_scQjs.newCFunction2(ctx, reinterpret_cast<JSCFunction *>(fn),
                                 name, nargs, JS_CFUNC_generic_magic, magic);
}

std::string scJsToStdString(JSContext *ctx, JSValueConst v, bool *outOk = nullptr) {
    size_t len = 0;
    const char *s = g_scQjs.toCStringLen2(ctx, &len, v, 0);
    if (!s) {
        if (outOk) *outOk = false;
        return {};
    }
    std::string out(s, len);
    g_scQjs.freeCString(ctx, s);
    if (outOk) *outOk = true;
    return out;
}

std::string scExtractOptStrProp(JSContext *ctx, JSValueConst v, const char *prop, const std::string &def) {
    if (!JS_IsObject(v)) return def;
    JSValue pv = g_scQjs.getPropertyStr(ctx, v, prop);
    std::string out = def;
    if (JS_IsString(pv)) {
        out = scJsToStdString(ctx, pv);
    }
    scJsFreeValue(ctx, pv);
    return out;
}

JSValue scMakeResolvedPromise(JSContext *ctx, JSValue val) {
    JSValue resolving[2] = {JS_UNDEFINED, JS_UNDEFINED};
    JSValue promise = g_scQjs.newPromiseCapability(ctx, resolving);
    if (JS_IsException(promise)) {
        scJsFreeValue(ctx, val);
        return promise;
    }
    JSValue ret = g_scQjs.call(ctx, resolving[0], JS_UNDEFINED, 1, &val);
    scJsFreeValue(ctx, ret);
    scJsFreeValue(ctx, resolving[0]);
    scJsFreeValue(ctx, resolving[1]);
    scJsFreeValue(ctx, val);
    return promise;
}

JSValue scMakeRejectedPromise(JSContext *ctx, const std::string &msg) {
    JSValue resolving[2] = {JS_UNDEFINED, JS_UNDEFINED};
    JSValue promise = g_scQjs.newPromiseCapability(ctx, resolving);
    if (JS_IsException(promise)) {
        return promise;
    }
    JSValue err = g_scQjs.newError(ctx);
    g_scQjs.setPropertyStr(ctx, err, "message", scJsNewString(ctx, msg));
    JSValue ret = g_scQjs.call(ctx, resolving[1], JS_UNDEFINED, 1, &err);
    scJsFreeValue(ctx, ret);
    scJsFreeValue(ctx, err);
    scJsFreeValue(ctx, resolving[0]);
    scJsFreeValue(ctx, resolving[1]);
    return promise;
}

void resolveSidecarJsAppDirs(JSContext *ctx,
                              std::string &outDataDir,
                              std::string &outWorkspace,
                              std::string &outAppId) {
    outDataDir.clear();
    outWorkspace.clear();
    outAppId.clear();

    JSValue global = g_scQjs.getGlobalObject(ctx);
    if (JS_IsObject(global)) {
        outDataDir = scExtractOptStrProp(ctx, global, "$dataDir", "");
        outWorkspace = scExtractOptStrProp(ctx, global, "$workspace", "");
        outAppId = scExtractOptStrProp(ctx, global, "$appid", "");
    }
    scJsFreeValue(ctx, global);

    if (outAppId.empty()) {
        outAppId = querySidecarFallbackAppId();
    }

    auto trimTrailingSlash = [](std::string &s) {
        while (s.size() > 1 && s.back() == '/') s.pop_back();
    };
    trimTrailingSlash(outDataDir);
    trimTrailingSlash(outWorkspace);

    if (outDataDir.empty() && !outAppId.empty()) {
        const std::string cands[] = {
            "/userdisk/Favorite/data/" + outAppId,
            "/userdisk/miniapp/data/mini_app/data/" + outAppId,
            "/userdisk/secondary/miniapp/data/mini_app/data/" + outAppId,
            "/data/miniapp/data/" + outAppId,
            "/userdisk/data/" + outAppId,
        };
        for (const auto &c : cands) {
            struct stat st{};
            if (::stat(c.c_str(), &st) == 0 && S_ISDIR(st.st_mode)) {
                outDataDir = c;
                break;
            }
        }
    }
    if (outDataDir.empty()) {
        if (!outWorkspace.empty()) {
            outDataDir = outWorkspace;
        } else if (!outAppId.empty()) {
            outDataDir = "/tmp/of-sidecar-data/" + outAppId;
        } else {
            outDataDir = "/tmp/of-sidecar-data/default";
        }
    }
    if (outWorkspace.empty()) {
        outWorkspace = outDataDir;
    }
}

bool scMkdirRecursivePosix(const std::string &path) {
    if (path.empty()) return false;
    std::string cur;
    if (path[0] == '/') cur = "/";
    std::stringstream ss(path);
    std::string seg;
    while (std::getline(ss, seg, '/')) {
        if (seg.empty()) continue;
        if (!cur.empty() && cur.back() != '/') cur += '/';
        cur += seg;
        if (::mkdir(cur.c_str(), 0755) != 0 && errno != EEXIST) {
            struct stat st{};
            if (::stat(cur.c_str(), &st) != 0 || !S_ISDIR(st.st_mode)) {
                return false;
            }
        }
    }
    return true;
}

bool scEnsureParentDirPosix(const std::string &filePath) {
    size_t pos = filePath.find_last_of('/');
    if (pos == std::string::npos || pos == 0) return true;
    return scMkdirRecursivePosix(filePath.substr(0, pos));
}

bool scRemoveRecursivePosix(const std::string &path) {
    struct stat st{};
    if (::lstat(path.c_str(), &st) != 0) {
        return errno == ENOENT;
    }
    if (!S_ISDIR(st.st_mode)) {
        return ::unlink(path.c_str()) == 0;
    }
    DIR *d = ::opendir(path.c_str());
    if (!d) return false;
    bool ok = true;
    struct dirent *ent = nullptr;
    while ((ent = ::readdir(d)) != nullptr) {
        if (std::strcmp(ent->d_name, ".") == 0 || std::strcmp(ent->d_name, "..") == 0) continue;
        if (!scRemoveRecursivePosix(path + "/" + ent->d_name)) ok = false;
    }
    ::closedir(d);
    if (::rmdir(path.c_str()) != 0) ok = false;
    return ok;
}

std::string scExtractFsPathArg(JSContext *ctx, JSValueConst v) {
    if (JS_IsString(v)) {
        return scJsToStdString(ctx, v);
    }
    if (JS_IsObject(v)) {
        return scExtractOptStrProp(ctx, v, "path", scExtractOptStrProp(ctx, v, "filePath", ""));
    }
    return {};
}

std::string resolveSidecarFsPath(JSContext *ctx,
                                 const std::string &rawIn,
                                 bool forWrite,
                                 const char *opName,
                                 std::string &outErr) {
    std::string dataDir, workspace, appId;
    resolveSidecarJsAppDirs(ctx, dataDir, workspace, appId);

    std::string p = rawIn;
    if (p.empty()) {
        p = dataDir;
    } else if (p.rfind("bundle://", 0) == 0) {
        p = std::string("app://") + p.substr(9);
    }

    auto stripLeadingSlashes = [](std::string rel) -> std::string {
        while (!rel.empty() && rel[0] == '/') rel.erase(0, 1);
        return rel;
    };

    std::string resolved;
    if (p[0] == '/') {
        resolved = p;
    } else if (p.rfind("file://", 0) == 0) {
        std::string sub = p.substr(7);
        resolved = (!sub.empty() && sub[0] == '/') ? sub : (dataDir + "/" + stripLeadingSlashes(sub));
    } else if (p.rfind("data://", 0) == 0) {
        std::string rel = stripLeadingSlashes(p.substr(7));
        resolved = rel.empty() ? dataDir : (dataDir + "/" + rel);
    } else if (p.rfind("app://", 0) == 0) {
        std::string rel = stripLeadingSlashes(p.substr(6));
        resolved = rel.empty() ? workspace : (workspace + "/" + rel);
    } else if (p.rfind("internal://files/", 0) == 0) {
        resolved = dataDir + "/files/" + stripLeadingSlashes(p.substr(17));
    } else if (p.rfind("internal://cache/", 0) == 0) {
        resolved = dataDir + "/cache/" + stripLeadingSlashes(p.substr(17));
    } else if (p.rfind("internal://", 0) == 0) {
        std::string rel = stripLeadingSlashes(p.substr(11));
        resolved = rel.empty() ? dataDir : (dataDir + "/" + rel);
    } else if (p.rfind("falcon://", 0) == 0) {
        std::string rel = stripLeadingSlashes(p.substr(9));
        resolved = rel.empty() ? workspace : (workspace + "/" + rel);
    } else {
        std::string dataCand = dataDir + "/" + p;
        if (!forWrite && ::access(dataCand.c_str(), F_OK) != 0 && !workspace.empty()) {
            std::string wsCand = workspace + "/" + p;
            if (::access(wsCand.c_str(), F_OK) == 0) {
                dataCand = wsCand;
            }
        }
        resolved = dataCand;
    }

    std::string lex = sidecarCanonicalLexPath(resolved);
    if (forWrite) {
        if (lex.empty() || lex == "/" || lex == "/userdisk" || lex == "/userdata") {
            outErr = "EACCES: refusing protected root mutation: " + rawIn;
            return {};
        }
        if (isSidecarEnabled() && !checkSidecarPathMutationHook(resolved.c_str(), AT_FDCWD, opName)) {
            outErr = "EACCES: protected system path: " + rawIn;
            return {};
        }
    }
    return resolved;
}

bool scExtractBinaryData(JSContext *ctx, JSValueConst v, const uint8_t **outPtr, size_t *outLen,
                         const char *&cstrToFree) {
    cstrToFree = nullptr;
    if (JS_IsObject(v)) {
        size_t sz = 0;
        uint8_t *ab = g_scQjs.getArrayBuffer(ctx, &sz, v);
        if (ab) {
            *outPtr = ab;
            *outLen = sz;
            return true;
        }
        scJsFreeValue(ctx, g_scQjs.getException(ctx));

        size_t byteOff = 0, byteLen = 0, bytesPerEl = 0;
        JSValue backed = g_scQjs.getTypedArrayBuffer(ctx, v, &byteOff, &byteLen, &bytesPerEl);
        if (!JS_IsException(backed)) {
            size_t fullSz = 0;
            uint8_t *buf = g_scQjs.getArrayBuffer(ctx, &fullSz, backed);
            if (!buf) scJsFreeValue(ctx, g_scQjs.getException(ctx));
            scJsFreeValue(ctx, backed);
            if (buf && byteOff + byteLen <= fullSz) {
                *outPtr = buf + byteOff;
                *outLen = byteLen;
                return true;
            }
        } else {
            scJsFreeValue(ctx, g_scQjs.getException(ctx));
        }
    }
    size_t clen = 0;
    const char *cs = g_scQjs.toCStringLen2(ctx, &clen, v, 0);
    if (cs) {
        cstrToFree = cs;
        *outPtr = reinterpret_cast<const uint8_t *>(cs);
        *outLen = clen;
        return true;
    }
    return false;
}

// --- Sidecar 'fs' Module ---

JSValue sc_fs_existsSync(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    if (argc < 1) return JS_FALSE;
    std::string err;
    std::string p = resolveSidecarFsPath(ctx, scExtractFsPathArg(ctx, argv[0]), false, "fs.exists", err);
    return JS_NewBool(ctx, !p.empty() && ::access(p.c_str(), F_OK) == 0);
}

JSValue sc_fs_exists(JSContext *ctx, JSValueConst thisVal, int argc, JSValueConst *argv) {
    return scMakeResolvedPromise(ctx, sc_fs_existsSync(ctx, thisVal, argc, argv));
}

JSValue scBuildStatObject(JSContext *ctx, const std::string &path, bool *outOk) {
    struct stat st{};
    if (path.empty() || ::stat(path.c_str(), &st) != 0) {
        *outOk = false;
        return JS_UNDEFINED;
    }
    struct stat lst{};
    const bool isLink = (::lstat(path.c_str(), &lst) == 0 && S_ISLNK(lst.st_mode));
    *outOk = true;
    JSValue obj = g_scQjs.newObject(ctx);
    const double atimeMs = static_cast<double>(st.st_atim.tv_sec) * 1000.0 +
                           static_cast<double>(st.st_atim.tv_nsec) / 1000000.0;
    const double mtimeMs = static_cast<double>(st.st_mtim.tv_sec) * 1000.0 +
                           static_cast<double>(st.st_mtim.tv_nsec) / 1000000.0;
    const double ctimeMs = static_cast<double>(st.st_ctim.tv_sec) * 1000.0 +
                           static_cast<double>(st.st_ctim.tv_nsec) / 1000000.0;
    g_scQjs.setPropertyStr(ctx, obj, "dev", JS_NewFloat64(ctx, static_cast<double>(st.st_dev)));
    g_scQjs.setPropertyStr(ctx, obj, "ino", JS_NewFloat64(ctx, static_cast<double>(st.st_ino)));
    g_scQjs.setPropertyStr(ctx, obj, "mode", JS_NewInt32(ctx, static_cast<int32_t>(st.st_mode)));
    g_scQjs.setPropertyStr(ctx, obj, "nlink", JS_NewFloat64(ctx, static_cast<double>(st.st_nlink)));
    g_scQjs.setPropertyStr(ctx, obj, "uid", JS_NewInt64(ctx, static_cast<int64_t>(st.st_uid)));
    g_scQjs.setPropertyStr(ctx, obj, "gid", JS_NewInt64(ctx, static_cast<int64_t>(st.st_gid)));
    g_scQjs.setPropertyStr(ctx, obj, "rdev", JS_NewFloat64(ctx, static_cast<double>(st.st_rdev)));
    g_scQjs.setPropertyStr(ctx, obj, "size", JS_NewInt64(ctx, static_cast<int64_t>(st.st_size)));
    g_scQjs.setPropertyStr(ctx, obj, "blocks", JS_NewInt64(ctx, static_cast<int64_t>(st.st_blocks)));
    g_scQjs.setPropertyStr(ctx, obj, "blksize", JS_NewInt64(ctx, static_cast<int64_t>(st.st_blksize)));
    g_scQjs.setPropertyStr(ctx, obj, "mtime", JS_NewInt64(ctx, static_cast<int64_t>(st.st_mtime)));
    g_scQjs.setPropertyStr(ctx, obj, "atimeMs", JS_NewFloat64(ctx, atimeMs));
    g_scQjs.setPropertyStr(ctx, obj, "mtimeMs", JS_NewFloat64(ctx, mtimeMs));
    g_scQjs.setPropertyStr(ctx, obj, "ctimeMs", JS_NewFloat64(ctx, ctimeMs));
    g_scQjs.setPropertyStr(ctx, obj, "birthtimeMs", JS_NewFloat64(ctx, ctimeMs));
    g_scQjs.setPropertyStr(ctx, obj, "isFile", JS_NewBool(ctx, S_ISREG(st.st_mode)));
    g_scQjs.setPropertyStr(ctx, obj, "isDirectory", JS_NewBool(ctx, S_ISDIR(st.st_mode)));
    g_scQjs.setPropertyStr(ctx, obj, "isSymbolicLink", JS_NewBool(ctx, isLink));
    return obj;
}

JSValue sc_fs_statSync(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    if (argc < 1) return JS_NULL;
    std::string err;
    std::string p = resolveSidecarFsPath(ctx, scExtractFsPathArg(ctx, argv[0]), false, "fs.stat", err);
    bool ok = false;
    JSValue obj = scBuildStatObject(ctx, p, &ok);
    return ok ? obj : JS_NULL;
}

JSValue sc_fs_stat(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    if (argc < 1) return scMakeRejectedPromise(ctx, "stat: missing path");
    std::string raw = scExtractFsPathArg(ctx, argv[0]);
    std::string err;
    std::string p = resolveSidecarFsPath(ctx, raw, false, "fs.stat", err);
    bool ok = false;
    JSValue obj = scBuildStatObject(ctx, p, &ok);
    if (!ok) return scMakeRejectedPromise(ctx, "ENOENT: no such file or directory: " + raw);
    return scMakeResolvedPromise(ctx, obj);
}

bool scIsWithFileTypesOpt(JSContext *ctx, int argc, JSValueConst *argv) {
    if (argc < 2 || !JS_IsObject(argv[1])) return false;
    JSValue v = g_scQjs.getPropertyStr(ctx, argv[1], "withFileTypes");
    bool res = (g_scQjs.toBool(ctx, v) > 0);
    scJsFreeValue(ctx, v);
    return res;
}

int scResolveDirentType(const std::string &dirPath, const struct dirent *ent) {
    if (!ent) return DT_UNKNOWN;
    if (ent->d_type != DT_UNKNOWN) return ent->d_type;
    struct stat lst{};
    if (::lstat((dirPath + "/" + ent->d_name).c_str(), &lst) != 0) return DT_UNKNOWN;
    switch (lst.st_mode & S_IFMT) {
    case S_IFREG: return DT_REG;
    case S_IFDIR: return DT_DIR;
    case S_IFLNK: return DT_LNK;
    case S_IFBLK: return DT_BLK;
    case S_IFCHR: return DT_CHR;
    case S_IFIFO: return DT_FIFO;
    case S_IFSOCK: return DT_SOCK;
    default: return DT_UNKNOWN;
    }
}

JSValue sc_fs_dirent_isType(JSContext *ctx, JSValueConst thisVal, int, JSValueConst *, int magic) {
    JSValue dtVal = g_scQjs.getPropertyStr(ctx, thisVal, "__of_dtype");
    int32_t dt = DT_UNKNOWN;
    g_scQjs.toInt32(ctx, &dt, dtVal);
    scJsFreeValue(ctx, dtVal);
    return JS_NewBool(ctx, dt == magic);
}

JSValue scMakeDirentObject(JSContext *ctx, const char *name, int dtype) {
    JSValue obj = g_scQjs.newObject(ctx);
    g_scQjs.setPropertyStr(ctx, obj, "name", scJsNewCStr(ctx, name));
    g_scQjs.definePropertyValueStr(ctx, obj, "__of_dtype", JS_NewInt32(ctx, dtype), 0);
    static const struct {
        const char *name;
        int dt;
    } kDirentMethods[] = {
        {"isBlockDevice", DT_BLK},
        {"isCharacterDevice", DT_CHR},
        {"isDirectory", DT_DIR},
        {"isFIFO", DT_FIFO},
        {"isFile", DT_REG},
        {"isSocket", DT_SOCK},
        {"isSymbolicLink", DT_LNK},
    };
    for (const auto &m : kDirentMethods) {
        g_scQjs.setPropertyStr(ctx, obj, m.name,
                               scJsNewFuncMagic(ctx, sc_fs_dirent_isType, m.name, 0, m.dt));
    }
    return obj;
}

JSValue scCollectReaddirArray(JSContext *ctx, const std::string &dirPath, DIR *d, bool withFileTypes) {
    JSValue arr = g_scQjs.newArray(ctx);
    uint32_t idx = 0;
    struct dirent *ent = nullptr;
    while ((ent = ::readdir(d)) != nullptr) {
        if (std::strcmp(ent->d_name, ".") == 0 || std::strcmp(ent->d_name, "..") == 0) continue;
        JSValue item = withFileTypes
            ? scMakeDirentObject(ctx, ent->d_name, scResolveDirentType(dirPath, ent))
            : scJsNewCStr(ctx, ent->d_name);
        g_scQjs.setPropertyUint32(ctx, arr, idx++, item);
    }
    return arr;
}

JSValue sc_fs_readdirSync(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    if (argc < 1) return g_scQjs.newArray(ctx);
    std::string err;
    std::string p = resolveSidecarFsPath(ctx, scExtractFsPathArg(ctx, argv[0]), false, "fs.readdir", err);
    const bool withFileTypes = scIsWithFileTypesOpt(ctx, argc, argv);
    DIR *d = p.empty() ? nullptr : ::opendir(p.c_str());
    if (!d) return g_scQjs.newArray(ctx);
    JSValue arr = scCollectReaddirArray(ctx, p, d, withFileTypes);
    ::closedir(d);
    return arr;
}

JSValue sc_fs_readdir(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    if (argc < 1) return scMakeRejectedPromise(ctx, "readdir: missing path");
    std::string raw = scExtractFsPathArg(ctx, argv[0]);
    std::string err;
    std::string p = resolveSidecarFsPath(ctx, raw, false, "fs.readdir", err);
    const bool withFileTypes = scIsWithFileTypesOpt(ctx, argc, argv);
    DIR *d = p.empty() ? nullptr : ::opendir(p.c_str());
    if (!d) return scMakeRejectedPromise(ctx, "ENOENT: cannot open directory: " + raw);
    JSValue arr = scCollectReaddirArray(ctx, p, d, withFileTypes);
    ::closedir(d);
    return scMakeResolvedPromise(ctx, arr);
}

bool scIsBinaryReadOpts(JSContext *ctx, int argc, JSValueConst *argv) {
    if (argc < 2) return false;
    std::string enc;
    if (JS_IsString(argv[1])) {
        enc = scJsToStdString(ctx, argv[1]);
    } else if (JS_IsObject(argv[1])) {
        enc = scExtractOptStrProp(ctx, argv[1], "encoding", "");
    }
    return enc == "binary" || enc == "arraybuffer" || enc == "buffer";
}

JSValue sc_fs_readFileSync(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    if (argc < 1) return JS_UNDEFINED;
    std::string err;
    std::string p = resolveSidecarFsPath(ctx, scExtractFsPathArg(ctx, argv[0]), false, "fs.readFile", err);
    if (p.empty()) return JS_UNDEFINED;
    std::ifstream ifs(p, std::ios::binary | std::ios::ate);
    if (!ifs) return JS_UNDEFINED;
    std::streamsize sz = ifs.tellg();
    ifs.seekg(0, std::ios::beg);
    std::string buf(static_cast<size_t>(std::max<std::streamsize>(0, sz)), '\0');
    if (sz > 0 && !ifs.read(&buf[0], sz)) return JS_UNDEFINED;
    if (scIsBinaryReadOpts(ctx, argc, argv)) {
        return g_scQjs.newArrayBufferCopy(ctx, reinterpret_cast<const uint8_t *>(buf.data()), buf.size());
    }
    return scJsNewString(ctx, buf);
}

JSValue sc_fs_readFile(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    if (argc < 1) return scMakeRejectedPromise(ctx, "readFile: missing path");
    std::string raw = scExtractFsPathArg(ctx, argv[0]);
    std::string err;
    std::string p = resolveSidecarFsPath(ctx, raw, false, "fs.readFile", err);
    if (p.empty()) return scMakeRejectedPromise(ctx, err.empty() ? ("EACCES: invalid path: " + raw) : err);
    std::ifstream ifs(p, std::ios::binary | std::ios::ate);
    if (!ifs) return scMakeRejectedPromise(ctx, "ENOENT: cannot read file: " + raw);
    std::streamsize sz = ifs.tellg();
    ifs.seekg(0, std::ios::beg);
    std::string buf(static_cast<size_t>(std::max<std::streamsize>(0, sz)), '\0');
    if (sz > 0 && !ifs.read(&buf[0], sz)) {
        return scMakeRejectedPromise(ctx, "EIO: failed reading file: " + raw);
    }
    JSValue out = scIsBinaryReadOpts(ctx, argc, argv)
        ? g_scQjs.newArrayBufferCopy(ctx, reinterpret_cast<const uint8_t *>(buf.data()), buf.size())
        : scJsNewString(ctx, buf);
    return scMakeResolvedPromise(ctx, out);
}

bool scWriteFileImpl(JSContext *ctx, int argc, JSValueConst *argv, std::string &errOut, bool forceAppend) {
    if (argc < 2) { errOut = "writeFile: missing arguments"; return false; }
    std::string raw = scExtractFsPathArg(ctx, argv[0]);
    std::string p = resolveSidecarFsPath(ctx, raw, true, forceAppend ? "fs.appendFile" : "fs.writeFile", errOut);
    if (p.empty() || !scEnsureParentDirPosix(p)) {
        if (errOut.empty()) errOut = "EACCES: invalid write path: " + raw;
        return false;
    }
    bool append = forceAppend;
    if (!append && argc >= 3) {
        if (JS_IsString(argv[2])) {
            std::string m = scJsToStdString(ctx, argv[2]);
            append = (m == "a" || m == "a+" || m == "append");
        } else if (JS_IsObject(argv[2])) {
            JSValue av = g_scQjs.getPropertyStr(ctx, argv[2], "append");
            if (g_scQjs.toBool(ctx, av) > 0) append = true;
            scJsFreeValue(ctx, av);
            std::string flag = scExtractOptStrProp(ctx, argv[2], "flag", "");
            if (!flag.empty() && flag[0] == 'a') append = true;
        }
    }
    const uint8_t *ptr = nullptr;
    size_t len = 0;
    const char *cstr = nullptr;
    if (!scExtractBinaryData(ctx, argv[1], &ptr, &len, cstr)) {
        errOut = "data should be string or ArrayBuffer";
        return false;
    }
    std::ios::openmode mode = std::ios::binary | (append ? std::ios::app : std::ios::trunc);
    std::ofstream ofs(p, mode);
    bool ok = false;
    if (ofs) {
        if (len > 0) ofs.write(reinterpret_cast<const char *>(ptr), static_cast<std::streamsize>(len));
        ok = ofs.good();
    }
    if (cstr) g_scQjs.freeCString(ctx, cstr);
    if (!ok) errOut = "EIO: failed writing file: " + raw;
    return ok;
}

JSValue sc_fs_writeFileSync(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    std::string err;
    return JS_NewBool(ctx, scWriteFileImpl(ctx, argc, argv, err, false));
}

JSValue sc_fs_writeFile(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    std::string err;
    if (!scWriteFileImpl(ctx, argc, argv, err, false)) return scMakeRejectedPromise(ctx, err);
    return scMakeResolvedPromise(ctx, JS_TRUE);
}

JSValue sc_fs_appendFileSync(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    std::string err;
    return JS_NewBool(ctx, scWriteFileImpl(ctx, argc, argv, err, true));
}

JSValue sc_fs_appendFile(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    std::string err;
    if (!scWriteFileImpl(ctx, argc, argv, err, true)) return scMakeRejectedPromise(ctx, err);
    return scMakeResolvedPromise(ctx, JS_TRUE);
}

JSValue sc_fs_mkdirSync(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    if (argc < 1) return JS_FALSE;
    std::string err;
    std::string p = resolveSidecarFsPath(ctx, scExtractFsPathArg(ctx, argv[0]), true, "fs.mkdir", err);
    return JS_NewBool(ctx, !p.empty() && scMkdirRecursivePosix(p));
}

JSValue sc_fs_mkdir(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    if (argc < 1) return scMakeRejectedPromise(ctx, "mkdir: missing path");
    std::string raw = scExtractFsPathArg(ctx, argv[0]);
    std::string err;
    std::string p = resolveSidecarFsPath(ctx, raw, true, "fs.mkdir", err);
    if (p.empty() || !scMkdirRecursivePosix(p)) {
        return scMakeRejectedPromise(ctx, err.empty() ? ("EIO: mkdir failed: " + raw) : err);
    }
    return scMakeResolvedPromise(ctx, JS_TRUE);
}

JSValue sc_fs_rmSync(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    if (argc < 1) return JS_FALSE;
    std::string err;
    std::string p = resolveSidecarFsPath(ctx, scExtractFsPathArg(ctx, argv[0]), true, "fs.rm", err);
    return JS_NewBool(ctx, !p.empty() && scRemoveRecursivePosix(p));
}

JSValue sc_fs_rm(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    if (argc < 1) return scMakeRejectedPromise(ctx, "rm: missing path");
    std::string raw = scExtractFsPathArg(ctx, argv[0]);
    std::string err;
    std::string p = resolveSidecarFsPath(ctx, raw, true, "fs.rm", err);
    if (p.empty() || !scRemoveRecursivePosix(p)) {
        return scMakeRejectedPromise(ctx, err.empty() ? ("EIO: rm failed: " + raw) : err);
    }
    return scMakeResolvedPromise(ctx, JS_TRUE);
}

JSValue sc_fs_unlinkSync(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    if (argc < 1) return JS_FALSE;
    std::string err;
    std::string p = resolveSidecarFsPath(ctx, scExtractFsPathArg(ctx, argv[0]), true, "fs.unlink", err);
    return JS_NewBool(ctx, !p.empty() && (::unlink(p.c_str()) == 0 || errno == ENOENT));
}

JSValue sc_fs_unlink(JSContext *ctx, JSValueConst thisVal, int argc, JSValueConst *argv) {
    return scMakeResolvedPromise(ctx, sc_fs_unlinkSync(ctx, thisVal, argc, argv));
}

bool scRenameFileImpl(JSContext *ctx, int argc, JSValueConst *argv, std::string &errOut) {
    if (argc < 2) { errOut = "rename: missing arguments"; return false; }
    std::string oldP = resolveSidecarFsPath(ctx, scExtractFsPathArg(ctx, argv[0]), true, "fs.rename", errOut);
    if (oldP.empty()) return false;
    std::string newP = resolveSidecarFsPath(ctx, scExtractFsPathArg(ctx, argv[1]), true, "fs.rename", errOut);
    if (newP.empty() || !scEnsureParentDirPosix(newP)) {
        if (errOut.empty()) errOut = "EACCES: invalid rename destination";
        return false;
    }
    if (::rename(oldP.c_str(), newP.c_str()) != 0) {
        errOut = std::string("rename failed: ") + std::strerror(errno);
        return false;
    }
    return true;
}

JSValue sc_fs_renameSync(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    std::string err;
    return JS_NewBool(ctx, scRenameFileImpl(ctx, argc, argv, err));
}

JSValue sc_fs_rename(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    std::string err;
    if (!scRenameFileImpl(ctx, argc, argv, err)) return scMakeRejectedPromise(ctx, err);
    return scMakeResolvedPromise(ctx, JS_TRUE);
}

bool scCopyFileImpl(JSContext *ctx, int argc, JSValueConst *argv, std::string &errOut) {
    if (argc < 2) { errOut = "copyFile: missing arguments"; return false; }
    std::string srcP = resolveSidecarFsPath(ctx, scExtractFsPathArg(ctx, argv[0]), false, "fs.copyFile", errOut);
    std::string dstRaw = scExtractFsPathArg(ctx, argv[1]);
    std::string dstP = resolveSidecarFsPath(ctx, dstRaw, true, "fs.copyFile", errOut);
    if (srcP.empty() || dstP.empty() || !scEnsureParentDirPosix(dstP)) {
        if (errOut.empty()) errOut = "EACCES: invalid copyFile path";
        return false;
    }
    bool allowOverwrite = true;
    if (argc >= 3 && !JS_IsUndefined(argv[2])) {
        if (JS_IsBool(argv[2])) {
            allowOverwrite = (g_scQjs.toBool(ctx, argv[2]) > 0);
        } else if (JS_IsNumber(argv[2])) {
            int32_t flags = 0;
            g_scQjs.toInt32(ctx, &flags, argv[2]);
            if ((flags & 1) != 0) allowOverwrite = false;
        }
    }
    if (!allowOverwrite && ::access(dstP.c_str(), F_OK) == 0) {
        errOut = "EEXIST: destination file already exists: " + dstRaw;
        return false;
    }
    std::ifstream ifs(srcP, std::ios::binary);
    if (!ifs) {
        errOut = "ENOENT: cannot open source file";
        return false;
    }
    std::ofstream ofs(dstP, std::ios::binary | std::ios::trunc);
    if (!ofs) {
        errOut = "EIO: cannot open destination file";
        return false;
    }
    char buf[32768];
    while (ifs) {
        ifs.read(buf, sizeof(buf));
        std::streamsize n = ifs.gcount();
        if (n > 0) {
            ofs.write(buf, n);
            if (!ofs) { errOut = "EIO: copyFile write failed"; return false; }
        }
    }
    ofs.flush();
    return ofs.good();
}

JSValue sc_fs_copyFileSync(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    std::string err;
    return JS_NewBool(ctx, scCopyFileImpl(ctx, argc, argv, err));
}

JSValue sc_fs_copyFile(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    std::string err;
    if (!scCopyFileImpl(ctx, argc, argv, err)) return scMakeRejectedPromise(ctx, err);
    return scMakeResolvedPromise(ctx, JS_TRUE);
}

JSValue scBuildStatfsObject(JSContext *ctx, const std::string &rawPath,
                            bool allowFallback, std::string &errOut) {
    const bool hasExplicit = !rawPath.empty();
    std::string errTmp;
    std::string p = resolveSidecarFsPath(ctx, hasExplicit ? rawPath : "data://", false, "fs.statfs", errTmp);
    if (p.empty() && allowFallback) p = "/userdisk";
    struct statvfs vfs{};
    if (p.empty() || ::statvfs(p.c_str(), &vfs) != 0) {
        if (!allowFallback ||
            (::statvfs("/userdisk", &vfs) != 0 && ::statvfs("/", &vfs) != 0)) {
            errOut = std::string("can not statvfs ") + (p.empty() ? rawPath : p) +
                     ", error: " + std::strerror(errno);
            return JS_UNDEFINED;
        }
    }
    const double fr = static_cast<double>(vfs.f_frsize ? vfs.f_frsize : vfs.f_bsize);
    const double totalBytes = static_cast<double>(vfs.f_blocks) * fr;
    const double freeBytes = static_cast<double>(vfs.f_bfree) * fr;
    const double availBytes = static_cast<double>(vfs.f_bavail) * fr;
    JSValue obj = g_scQjs.newObject(ctx);
    g_scQjs.setPropertyStr(ctx, obj, "total", JS_NewFloat64(ctx, totalBytes));
    g_scQjs.setPropertyStr(ctx, obj, "free", JS_NewFloat64(ctx, freeBytes));
    g_scQjs.setPropertyStr(ctx, obj, "avail", JS_NewFloat64(ctx, availBytes));
    g_scQjs.setPropertyStr(ctx, obj, "bsize", JS_NewFloat64(ctx, fr));
    g_scQjs.setPropertyStr(ctx, obj, "blocks", JS_NewFloat64(ctx, static_cast<double>(vfs.f_blocks)));
    g_scQjs.setPropertyStr(ctx, obj, "bfree", JS_NewFloat64(ctx, static_cast<double>(vfs.f_bfree)));
    g_scQjs.setPropertyStr(ctx, obj, "bavail", JS_NewFloat64(ctx, static_cast<double>(vfs.f_bavail)));
    g_scQjs.setPropertyStr(ctx, obj, "totalBytes", JS_NewFloat64(ctx, totalBytes));
    g_scQjs.setPropertyStr(ctx, obj, "freeBytes", JS_NewFloat64(ctx, freeBytes));
    g_scQjs.setPropertyStr(ctx, obj, "availableBytes", JS_NewFloat64(ctx, availBytes));
    return obj;
}

JSValue sc_fs_statvfs(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    std::string raw = (argc >= 1) ? scExtractFsPathArg(ctx, argv[0]) : "";
    std::string err;
    JSValue obj = scBuildStatfsObject(ctx, raw, true, err);
    return JS_IsUndefined(obj) ? JS_NULL : obj;
}

JSValue sc_fs_statfsSync(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    std::string raw = (argc >= 1) ? scExtractFsPathArg(ctx, argv[0]) : "";
    std::string err;
    JSValue obj = scBuildStatfsObject(ctx, raw, raw.empty(), err);
    return JS_IsUndefined(obj) ? JS_NULL : obj;
}

JSValue sc_fs_statfs(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    std::string raw = (argc >= 1) ? scExtractFsPathArg(ctx, argv[0]) : "";
    std::string err;
    JSValue obj = scBuildStatfsObject(ctx, raw, raw.empty(), err);
    if (JS_IsUndefined(obj)) return scMakeRejectedPromise(ctx, err);
    return scMakeResolvedPromise(ctx, obj);
}

struct ScExportEntry {
    const char *name;
    JSCFunction *fn;
    int nargs;
};

int sidecarInitSimpleCModule(JSContext *ctx,
                             JSModuleDef *m,
                             const ScExportEntry *entries,
                             size_t count,
                             const char *extraStrName1 = nullptr,
                             const char *extraStrVal1 = nullptr,
                             const char *extraStrName2 = nullptr,
                             const char *extraStrVal2 = nullptr) {
    JSValue defObj = g_scQjs.newObject(ctx);
    for (size_t i = 0; i < count; ++i) {
        JSValue fnVal = scJsNewFunc(ctx, entries[i].fn, entries[i].name, entries[i].nargs);
        g_scQjs.setPropertyStr(ctx, defObj, entries[i].name, JS_DupValue(ctx, fnVal));
        g_scQjs.setModuleExport(ctx, m, entries[i].name, fnVal);
    }
    if (extraStrName1 && extraStrVal1) {
        JSValue v1 = scJsNewCStr(ctx, extraStrVal1);
        g_scQjs.setPropertyStr(ctx, defObj, extraStrName1, JS_DupValue(ctx, v1));
        g_scQjs.setModuleExport(ctx, m, extraStrName1, v1);
    }
    if (extraStrName2 && extraStrVal2) {
        JSValue v2 = scJsNewCStr(ctx, extraStrVal2);
        g_scQjs.setPropertyStr(ctx, defObj, extraStrName2, JS_DupValue(ctx, v2));
        g_scQjs.setModuleExport(ctx, m, extraStrName2, v2);
    }
    g_scQjs.setModuleExport(ctx, m, "default", defObj);
    return 0;
}

const ScExportEntry kSidecarFsEntries[] = {
    {"exists", sc_fs_exists, 1},
    {"existsSync", sc_fs_existsSync, 1},
    {"stat", sc_fs_stat, 1},
    {"statSync", sc_fs_statSync, 1},
    {"readdir", sc_fs_readdir, 2},
    {"readdirSync", sc_fs_readdirSync, 2},
    {"readFile", sc_fs_readFile, 2},
    {"readFileSync", sc_fs_readFileSync, 2},
    {"writeFile", sc_fs_writeFile, 3},
    {"writeFileSync", sc_fs_writeFileSync, 3},
    {"appendFile", sc_fs_appendFile, 3},
    {"appendFileSync", sc_fs_appendFileSync, 3},
    {"mkdir", sc_fs_mkdir, 2},
    {"mkdirSync", sc_fs_mkdirSync, 2},
    {"rm", sc_fs_rm, 2},
    {"rmSync", sc_fs_rmSync, 2},
    {"unlink", sc_fs_unlink, 1},
    {"unlinkSync", sc_fs_unlinkSync, 1},
    {"rmdir", sc_fs_rm, 2},
    {"rmdirSync", sc_fs_rmSync, 2},
    {"rename", sc_fs_rename, 2},
    {"renameSync", sc_fs_renameSync, 2},
    {"copyFile", sc_fs_copyFile, 3},
    {"copyFileSync", sc_fs_copyFileSync, 3},
    {"statvfs", sc_fs_statvfs, 1},
    {"statfs", sc_fs_statfs, 1},
    {"statfsSync", sc_fs_statfsSync, 1},
};

int sidecarInitFsModule(JSContext *ctx, JSModuleDef *m) {
    return sidecarInitSimpleCModule(ctx, m, kSidecarFsEntries,
                                    sizeof(kSidecarFsEntries) / sizeof(kSidecarFsEntries[0]));
}

JSModuleDef *sidecarLoadFsModule(JSContext *ctx, const char *name) {
    JSModuleDef *m = g_scQjs.newCModule(ctx, name, sidecarInitFsModule);
    if (!m) return nullptr;
    for (const auto &e : kSidecarFsEntries) {
        g_scQjs.addModuleExport(ctx, m, e.name);
    }
    g_scQjs.addModuleExport(ctx, m, "default");
    return m;
}

// --- Sidecar 'path' Module ---

std::vector<std::string> scExtractPathArgs(JSContext *ctx, int argc, JSValueConst *argv) {
    std::vector<std::string> parts;
    parts.reserve(static_cast<size_t>(std::max(0, argc)));
    for (int i = 0; i < argc; ++i) {
        if (JS_IsUndefined(argv[i]) || JS_IsNull(argv[i])) continue;
        bool ok = false;
        std::string s = scJsToStdString(ctx, argv[i], &ok);
        if (ok) parts.push_back(std::move(s));
    }
    return parts;
}

JSValue sc_path_join(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    return scJsNewString(ctx, openfalcon::pathutil::joinPosixPaths(scExtractPathArgs(ctx, argc, argv)));
}

JSValue sc_path_dirname(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    if (argc < 1) return scJsNewCStr(ctx, ".");
    return scJsNewString(ctx, openfalcon::pathutil::dirnamePosixPath(scJsToStdString(ctx, argv[0])));
}

JSValue sc_path_basename(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    if (argc < 1) return scJsNewCStr(ctx, "");
    std::string raw = scJsToStdString(ctx, argv[0]);
    std::string ext = (argc >= 2 && JS_IsString(argv[1])) ? scJsToStdString(ctx, argv[1]) : std::string();
    return scJsNewString(ctx, openfalcon::pathutil::basenamePosixPath(raw, ext));
}

JSValue sc_path_extname(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    if (argc < 1) return scJsNewCStr(ctx, "");
    return scJsNewString(ctx, openfalcon::pathutil::extnamePosixPath(scJsToStdString(ctx, argv[0])));
}

JSValue sc_path_normalize(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    if (argc < 1) return scJsNewCStr(ctx, ".");
    return scJsNewString(ctx, openfalcon::pathutil::normalizePosixPath(scJsToStdString(ctx, argv[0])));
}

JSValue sc_path_resolve(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    std::string dataDir, workspace, appId;
    resolveSidecarJsAppDirs(ctx, dataDir, workspace, appId);
    return scJsNewString(ctx, openfalcon::pathutil::resolvePosixPaths(scExtractPathArgs(ctx, argc, argv), dataDir));
}

JSValue sc_path_isAbsolute(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    if (argc < 1) return JS_FALSE;
    return JS_NewBool(ctx, openfalcon::pathutil::isAbsolutePosixPath(scJsToStdString(ctx, argv[0])));
}

JSValue sc_path_parse(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    std::string raw = (argc >= 1) ? scJsToStdString(ctx, argv[0]) : std::string();
    std::string root = openfalcon::pathutil::isAbsolutePosixPath(raw) ? "/" : "";
    std::string dir = raw.empty() ? "" : openfalcon::pathutil::dirnamePosixPath(raw);
    if (dir == "." && raw.find('/') == std::string::npos && raw.find('\\') == std::string::npos) {
        dir.clear();
    }
    std::string base = openfalcon::pathutil::basenamePosixPath(raw);
    if (base.empty() && root == "/") base.clear();
    std::string ext = openfalcon::pathutil::extnamePosixPath(raw);
    std::string name = (!ext.empty() && base.size() >= ext.size())
        ? base.substr(0, base.size() - ext.size())
        : base;
    JSValue obj = g_scQjs.newObject(ctx);
    g_scQjs.setPropertyStr(ctx, obj, "root", scJsNewString(ctx, root));
    g_scQjs.setPropertyStr(ctx, obj, "dir", scJsNewString(ctx, dir));
    g_scQjs.setPropertyStr(ctx, obj, "base", scJsNewString(ctx, base));
    g_scQjs.setPropertyStr(ctx, obj, "ext", scJsNewString(ctx, ext));
    g_scQjs.setPropertyStr(ctx, obj, "name", scJsNewString(ctx, name));
    return obj;
}

JSValue sc_path_format(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    if (argc < 1 || !JS_IsObject(argv[0])) return scJsNewCStr(ctx, "");
    std::string dir = scExtractOptStrProp(ctx, argv[0], "dir", "");
    std::string root = scExtractOptStrProp(ctx, argv[0], "root", "");
    std::string base = scExtractOptStrProp(ctx, argv[0], "base", "");
    if (base.empty()) {
        std::string name = scExtractOptStrProp(ctx, argv[0], "name", "");
        std::string ext = scExtractOptStrProp(ctx, argv[0], "ext", "");
        if (!ext.empty() && ext[0] != '.') ext.insert(ext.begin(), '.');
        base = name + ext;
    }
    std::string prefix = !dir.empty() ? dir : root;
    std::string out;
    if (prefix.empty()) {
        out = base;
    } else if (prefix.back() == '/' || prefix.back() == '\\') {
        out = prefix + base;
    } else {
        out = prefix + "/" + base;
    }
    return scJsNewString(ctx, out);
}

const ScExportEntry kSidecarPathEntries[] = {
    {"join", sc_path_join, 2},
    {"dirname", sc_path_dirname, 1},
    {"basename", sc_path_basename, 2},
    {"extname", sc_path_extname, 1},
    {"normalize", sc_path_normalize, 1},
    {"resolve", sc_path_resolve, 2},
    {"isAbsolute", sc_path_isAbsolute, 1},
    {"parse", sc_path_parse, 1},
    {"format", sc_path_format, 1},
};

int sidecarInitPathModule(JSContext *ctx, JSModuleDef *m) {
    const size_t count = sizeof(kSidecarPathEntries) / sizeof(kSidecarPathEntries[0]);
    JSValue defObj = g_scQjs.newObject(ctx);
    JSValue posixObj = g_scQjs.newObject(ctx);
    for (size_t i = 0; i < count; ++i) {
        JSValue fnVal = scJsNewFunc(ctx, kSidecarPathEntries[i].fn,
                                    kSidecarPathEntries[i].name,
                                    kSidecarPathEntries[i].nargs);
        g_scQjs.setPropertyStr(ctx, posixObj, kSidecarPathEntries[i].name, JS_DupValue(ctx, fnVal));
        g_scQjs.setPropertyStr(ctx, defObj, kSidecarPathEntries[i].name, JS_DupValue(ctx, fnVal));
        g_scQjs.setModuleExport(ctx, m, kSidecarPathEntries[i].name, fnVal);
    }
    g_scQjs.setPropertyStr(ctx, posixObj, "sep", scJsNewCStr(ctx, "/"));
    g_scQjs.setPropertyStr(ctx, posixObj, "delimiter", scJsNewCStr(ctx, ":"));
    g_scQjs.setPropertyStr(ctx, defObj, "sep", scJsNewCStr(ctx, "/"));
    g_scQjs.setPropertyStr(ctx, defObj, "delimiter", scJsNewCStr(ctx, ":"));
    g_scQjs.setPropertyStr(ctx, defObj, "posix", JS_DupValue(ctx, posixObj));
    g_scQjs.setModuleExport(ctx, m, "sep", scJsNewCStr(ctx, "/"));
    g_scQjs.setModuleExport(ctx, m, "delimiter", scJsNewCStr(ctx, ":"));
    g_scQjs.setModuleExport(ctx, m, "posix", posixObj);
    g_scQjs.setModuleExport(ctx, m, "default", defObj);
    return 0;
}

JSModuleDef *sidecarLoadPathModule(JSContext *ctx, const char *name) {
    JSModuleDef *m = g_scQjs.newCModule(ctx, name, sidecarInitPathModule);
    if (!m) return nullptr;
    for (const auto &e : kSidecarPathEntries) {
        g_scQjs.addModuleExport(ctx, m, e.name);
    }
    g_scQjs.addModuleExport(ctx, m, "sep");
    g_scQjs.addModuleExport(ctx, m, "delimiter");
    g_scQjs.addModuleExport(ctx, m, "posix");
    g_scQjs.addModuleExport(ctx, m, "default");
    return m;
}

// --- Sidecar 'storage' Module ---

std::string scEscapeJsonStr(const std::string &in) {
    std::string out;
    out.reserve(in.size() + 8);
    out.push_back('"');
    for (unsigned char c : in) {
        switch (c) {
        case '"': out += "\\\""; break;
        case '\\': out += "\\\\"; break;
        case '\b': out += "\\b"; break;
        case '\f': out += "\\f"; break;
        case '\n': out += "\\n"; break;
        case '\r': out += "\\r"; break;
        case '\t': out += "\\t"; break;
        default:
            if (c < 0x20) {
                char hex[7];
                std::snprintf(hex, sizeof(hex), "\\u%04x", c);
                out += hex;
            } else {
                out.push_back(static_cast<char>(c));
            }
            break;
        }
    }
    out.push_back('"');
    return out;
}

std::string scParseJsonStringToken(const std::string &s, size_t &pos) {
    if (pos >= s.size() || s[pos] != '"') return {};
    ++pos;
    std::string out;
    while (pos < s.size()) {
        char ch = s[pos++];
        if (ch == '"') break;
        if (ch == '\\' && pos < s.size()) {
            char esc = s[pos++];
            switch (esc) {
            case '"': out.push_back('"'); break;
            case '\\': out.push_back('\\'); break;
            case '/': out.push_back('/'); break;
            case 'b': out.push_back('\b'); break;
            case 'f': out.push_back('\f'); break;
            case 'n': out.push_back('\n'); break;
            case 'r': out.push_back('\r'); break;
            case 't': out.push_back('\t'); break;
            case 'u':
                if (pos + 4 <= s.size()) {
                    unsigned int code = 0;
                    for (int i = 0; i < 4; ++i) {
                        char h = s[pos + i];
                        code <<= 4;
                        if (h >= '0' && h <= '9') code |= static_cast<unsigned int>(h - '0');
                        else if (h >= 'a' && h <= 'f') code |= static_cast<unsigned int>(h - 'a' + 10);
                        else if (h >= 'A' && h <= 'F') code |= static_cast<unsigned int>(h - 'A' + 10);
                    }
                    out.push_back(static_cast<char>(code & 0xFFu));
                    pos += 4;
                }
                break;
            default: out.push_back(esc); break;
            }
        } else {
            out.push_back(ch);
        }
    }
    return out;
}

std::string scStorageFilePath(JSContext *ctx) {
    std::string dataDir, ws, appId;
    resolveSidecarJsAppDirs(ctx, dataDir, ws, appId);
    return dataDir + "/.of_jq_storage.json";
}

std::map<std::string, std::string> scReadStorageMap(const std::string &path) {
    std::map<std::string, std::string> m;
    std::ifstream ifs(path, std::ios::binary);
    if (!ifs) return m;
    std::ostringstream oss;
    oss << ifs.rdbuf();
    std::string raw = oss.str();
    size_t pos = 0;
    auto skipWs = [&]() {
        while (pos < raw.size() && (raw[pos] == ' ' || raw[pos] == '\n' || raw[pos] == '\r' || raw[pos] == '\t')) ++pos;
    };
    skipWs();
    if (pos >= raw.size() || raw[pos] != '{') return m;
    ++pos;
    while (pos < raw.size()) {
        skipWs();
        if (pos >= raw.size() || raw[pos] == '}') break;
        if (raw[pos] == ',') { ++pos; continue; }
        if (raw[pos] != '"') break;
        std::string k = scParseJsonStringToken(raw, pos);
        skipWs();
        if (pos >= raw.size() || raw[pos] != ':') break;
        ++pos;
        skipWs();
        if (pos >= raw.size() || raw[pos] != '"') break;
        std::string v = scParseJsonStringToken(raw, pos);
        m[std::move(k)] = std::move(v);
    }
    return m;
}

void scWriteStorageMap(const std::string &path, const std::map<std::string, std::string> &m) {
    if (!scEnsureParentDirPosix(path)) return;
    std::string errUnused;
    if (isSidecarEnabled() && !checkSidecarPathMutationHook(path.c_str(), AT_FDCWD, "storage.write")) {
        return;
    }
    std::string tmp = path + ".tmp." + std::to_string(static_cast<long>(::getpid()));
    {
        std::ofstream ofs(tmp, std::ios::binary | std::ios::trunc);
        if (!ofs) return;
        ofs << "{\n";
        bool first = true;
        for (const auto &kv : m) {
            if (!first) ofs << ",\n";
            first = false;
            ofs << "  " << scEscapeJsonStr(kv.first) << ": " << scEscapeJsonStr(kv.second);
        }
        ofs << "\n}\n";
        ofs.flush();
        if (!ofs.good()) return;
    }
    (void)::rename(tmp.c_str(), path.c_str());
}

std::string scSerializeStorageVal(JSContext *ctx, JSValueConst v) {
    if (JS_IsUndefined(v) || JS_IsNull(v)) return "";
    if (JS_IsString(v)) return scJsToStdString(ctx, v);
    if (JS_IsObject(v)) {
        JSValue json = g_scQjs.jsonStringify(ctx, v, JS_UNDEFINED, JS_UNDEFINED);
        if (!JS_IsException(json) && JS_IsString(json)) {
            std::string out = scJsToStdString(ctx, json);
            scJsFreeValue(ctx, json);
            return out;
        }
        if (JS_IsException(json)) scJsFreeValue(ctx, g_scQjs.getException(ctx));
        scJsFreeValue(ctx, json);
    }
    return scJsToStdString(ctx, v);
}

void scInvokeSuccessOpt(JSContext *ctx, int argc, JSValueConst *argv, JSValueConst payload) {
    if (argc >= 1 && JS_IsObject(argv[0])) {
        JSValue fn = g_scQjs.getPropertyStr(ctx, argv[0], "success");
        if (g_scQjs.isFunction(ctx, fn)) {
            JSValue r = g_scQjs.call(ctx, fn, argv[0], 1, &payload);
            scJsFreeValue(ctx, r);
        }
        scJsFreeValue(ctx, fn);
    }
}

JSValue sc_storage_get(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    const std::string spath = scStorageFilePath(ctx);
    if (argc > 0 && JS_IsObject(argv[0])) {
        std::string key = scExtractOptStrProp(ctx, argv[0], "key", "");
        bool found = false;
        std::string val;
        {
            std::lock_guard<std::mutex> lk(g_scStorageMutex);
            auto m = scReadStorageMap(spath);
            auto it = m.find(key);
            if (it != m.end()) { found = true; val = it->second; }
        }
        JSValue dataVal = JS_UNDEFINED;
        bool hasDef = false;
        if (found) {
            dataVal = scJsNewString(ctx, val);
        } else {
            JSValue defProp = g_scQjs.getPropertyStr(ctx, argv[0], "default");
            hasDef = !JS_IsUndefined(defProp);
            dataVal = hasDef ? defProp : scJsNewCStr(ctx, "");
        }
        const bool ok = found || hasDef;
        JSValue res = g_scQjs.newObject(ctx);
        g_scQjs.setPropertyStr(ctx, res, "success", JS_NewBool(ctx, ok));
        g_scQjs.setPropertyStr(ctx, res, "error", JS_NewInt32(ctx, ok ? 0 : 1));
        g_scQjs.setPropertyStr(ctx, res, "code", JS_NewInt32(ctx, ok ? 0 : -1));
        g_scQjs.setPropertyStr(ctx, res, "data", dataVal);
        scInvokeSuccessOpt(ctx, argc, argv, res);
        return scMakeResolvedPromise(ctx, res);
    }
    std::string key = (argc > 0) ? scJsToStdString(ctx, argv[0]) : std::string();
    bool found = false;
    std::string val;
    if (!key.empty()) {
        std::lock_guard<std::mutex> lk(g_scStorageMutex);
        auto m = scReadStorageMap(spath);
        auto it = m.find(key);
        if (it != m.end()) { found = true; val = it->second; }
    }
    if (found) return scMakeResolvedPromise(ctx, scJsNewString(ctx, val));
    if (argc > 1 && !JS_IsUndefined(argv[1])) return scMakeResolvedPromise(ctx, JS_DupValue(ctx, argv[1]));
    return scMakeResolvedPromise(ctx, JS_UNDEFINED);
}

JSValue sc_storage_set(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    const std::string spath = scStorageFilePath(ctx);
    if (argc > 0 && JS_IsObject(argv[0])) {
        std::string key = scExtractOptStrProp(ctx, argv[0], "key", "");
        JSValue raw = g_scQjs.getPropertyStr(ctx, argv[0], "data");
        if (JS_IsUndefined(raw)) {
            scJsFreeValue(ctx, raw);
            raw = g_scQjs.getPropertyStr(ctx, argv[0], "value");
        }
        if (!key.empty()) {
            std::string sv = scSerializeStorageVal(ctx, raw);
            std::lock_guard<std::mutex> lk(g_scStorageMutex);
            auto m = scReadStorageMap(spath);
            m[key] = sv;
            scWriteStorageMap(spath, m);
        }
        scJsFreeValue(ctx, raw);
        JSValue res = g_scQjs.newObject(ctx);
        g_scQjs.setPropertyStr(ctx, res, "success", JS_TRUE);
        g_scQjs.setPropertyStr(ctx, res, "code", JS_NewInt32(ctx, 0));
        scInvokeSuccessOpt(ctx, argc, argv, res);
        return scMakeResolvedPromise(ctx, res);
    }
    if (argc >= 2) {
        std::string key = scJsToStdString(ctx, argv[0]);
        if (!key.empty()) {
            std::string sv = scSerializeStorageVal(ctx, argv[1]);
            std::lock_guard<std::mutex> lk(g_scStorageMutex);
            auto m = scReadStorageMap(spath);
            m[key] = sv;
            scWriteStorageMap(spath, m);
        }
    }
    return scMakeResolvedPromise(ctx, JS_TRUE);
}

JSValue sc_storage_keys(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    const std::string spath = scStorageFilePath(ctx);
    JSValue arr = g_scQjs.newArray(ctx);
    {
        std::lock_guard<std::mutex> lk(g_scStorageMutex);
        auto m = scReadStorageMap(spath);
        uint32_t i = 0;
        for (const auto &kv : m) {
            g_scQjs.setPropertyUint32(ctx, arr, i++, scJsNewString(ctx, kv.first));
        }
    }
    if (argc > 0 && (JS_IsObject(argv[0]) || g_scQjs.isFunction(ctx, argv[0]))) {
        JSValue res = g_scQjs.newObject(ctx);
        g_scQjs.setPropertyStr(ctx, res, "success", JS_TRUE);
        g_scQjs.setPropertyStr(ctx, res, "code", JS_NewInt32(ctx, 0));
        g_scQjs.setPropertyStr(ctx, res, "data", JS_DupValue(ctx, arr));
        g_scQjs.setPropertyStr(ctx, res, "keys", arr);
        scInvokeSuccessOpt(ctx, argc, argv, res);
        return scMakeResolvedPromise(ctx, res);
    }
    return scMakeResolvedPromise(ctx, arr);
}

JSValue sc_storage_remove(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    const std::string spath = scStorageFilePath(ctx);
    if (argc > 0 && JS_IsObject(argv[0])) {
        std::string key = scExtractOptStrProp(ctx, argv[0], "key", "");
        if (!key.empty()) {
            std::lock_guard<std::mutex> lk(g_scStorageMutex);
            auto m = scReadStorageMap(spath);
            m.erase(key);
            scWriteStorageMap(spath, m);
        }
        JSValue res = g_scQjs.newObject(ctx);
        g_scQjs.setPropertyStr(ctx, res, "success", JS_TRUE);
        g_scQjs.setPropertyStr(ctx, res, "code", JS_NewInt32(ctx, 0));
        scInvokeSuccessOpt(ctx, argc, argv, res);
        return scMakeResolvedPromise(ctx, res);
    }
    if (argc > 0) {
        std::string key = scJsToStdString(ctx, argv[0]);
        if (!key.empty()) {
            std::lock_guard<std::mutex> lk(g_scStorageMutex);
            auto m = scReadStorageMap(spath);
            m.erase(key);
            scWriteStorageMap(spath, m);
        }
    }
    return scMakeResolvedPromise(ctx, JS_TRUE);
}

JSValue sc_storage_clear(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    const std::string spath = scStorageFilePath(ctx);
    {
        std::lock_guard<std::mutex> lk(g_scStorageMutex);
        scWriteStorageMap(spath, {});
    }
    if (argc > 0 && (JS_IsObject(argv[0]) || g_scQjs.isFunction(ctx, argv[0]))) {
        JSValue res = g_scQjs.newObject(ctx);
        g_scQjs.setPropertyStr(ctx, res, "success", JS_TRUE);
        g_scQjs.setPropertyStr(ctx, res, "code", JS_NewInt32(ctx, 0));
        scInvokeSuccessOpt(ctx, argc, argv, res);
        return scMakeResolvedPromise(ctx, res);
    }
    return scMakeResolvedPromise(ctx, JS_TRUE);
}

JSValue sc_storage_getItemSync(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    if (argc < 1) return JS_NULL;
    std::string key = scJsToStdString(ctx, argv[0]);
    if (key.empty()) return JS_NULL;
    std::lock_guard<std::mutex> lk(g_scStorageMutex);
    auto m = scReadStorageMap(scStorageFilePath(ctx));
    auto it = m.find(key);
    return (it == m.end()) ? JS_NULL : scJsNewString(ctx, it->second);
}

JSValue sc_storage_setItemSync(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    if (argc < 2) return JS_FALSE;
    std::string key = scJsToStdString(ctx, argv[0]);
    if (key.empty()) return JS_FALSE;
    std::string val = scSerializeStorageVal(ctx, argv[1]);
    std::lock_guard<std::mutex> lk(g_scStorageMutex);
    auto m = scReadStorageMap(scStorageFilePath(ctx));
    m[key] = val;
    scWriteStorageMap(scStorageFilePath(ctx), m);
    return JS_TRUE;
}

JSValue sc_storage_removeItemSync(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    if (argc < 1) return JS_FALSE;
    std::string key = scJsToStdString(ctx, argv[0]);
    if (!key.empty()) {
        std::lock_guard<std::mutex> lk(g_scStorageMutex);
        auto m = scReadStorageMap(scStorageFilePath(ctx));
        m.erase(key);
        scWriteStorageMap(scStorageFilePath(ctx), m);
    }
    return JS_TRUE;
}

JSValue sc_storage_clearSync(JSContext *ctx, JSValueConst, int, JSValueConst *) {
    std::lock_guard<std::mutex> lk(g_scStorageMutex);
    scWriteStorageMap(scStorageFilePath(ctx), {});
    return JS_TRUE;
}

JSValue sc_storage_keysSync(JSContext *ctx, JSValueConst, int, JSValueConst *) {
    JSValue arr = g_scQjs.newArray(ctx);
    std::lock_guard<std::mutex> lk(g_scStorageMutex);
    auto m = scReadStorageMap(scStorageFilePath(ctx));
    uint32_t i = 0;
    for (const auto &kv : m) {
        g_scQjs.setPropertyUint32(ctx, arr, i++, scJsNewString(ctx, kv.first));
    }
    return arr;
}

const ScExportEntry kSidecarStorageEntries[] = {
    {"getStorage", sc_storage_get, 2},
    {"setStorage", sc_storage_set, 2},
    {"getStorageKeys", sc_storage_keys, 1},
    {"removeStorage", sc_storage_remove, 1},
    {"clearStorage", sc_storage_clear, 1},
    {"getItem", sc_storage_getItemSync, 1},
    {"setItem", sc_storage_setItemSync, 2},
    {"removeItem", sc_storage_removeItemSync, 1},
    {"clear", sc_storage_clearSync, 0},
    {"keysSync", sc_storage_keysSync, 0},
    {"getKeysSync", sc_storage_keysSync, 0},
};

int sidecarInitStorageModule(JSContext *ctx, JSModuleDef *m) {
    return sidecarInitSimpleCModule(ctx, m, kSidecarStorageEntries,
                                    sizeof(kSidecarStorageEntries) / sizeof(kSidecarStorageEntries[0]));
}

JSModuleDef *sidecarLoadStorageModule(JSContext *ctx, const char *name) {
    JSModuleDef *m = g_scQjs.newCModule(ctx, name, sidecarInitStorageModule);
    if (!m) return nullptr;
    for (const auto &e : kSidecarStorageEntries) {
        g_scQjs.addModuleExport(ctx, m, e.name);
    }
    g_scQjs.addModuleExport(ctx, m, "default");
    return m;
}

// --- Sidecar 'util' Module ---

int sidecarInitUtilModule(JSContext *ctx, JSModuleDef *m) {
    static const char kUtilScript[] = R"JS((function(){
  function inspect(v) {
    if (typeof v === "string") return JSON.stringify(v);
    if (v && typeof v === "object") { try { return JSON.stringify(v); } catch (_) {} }
    return String(v);
  }
  function format(fmt) {
    var args = Array.prototype.slice.call(arguments, 1);
    if (typeof fmt !== "string") {
      return Array.prototype.map.call(arguments, function(a) {
        return typeof a === "string" ? a : inspect(a);
      }).join(" ");
    }
    var i = 0;
    var out = fmt.replace(/%[sdjifO%]/g, function(tok) {
      if (tok === "%%") return "%";
      if (i >= args.length) return tok;
      var v = args[i++];
      if (tok === "%s") return String(v);
      if (tok === "%d" || tok === "%i") return String(parseInt(v, 10));
      if (tok === "%f") return String(parseFloat(v));
      try { return JSON.stringify(v); } catch (_) { return String(v); }
    });
    while (i < args.length) out += " " + inspect(args[i++]);
    return out;
  }
  function inherits(ctor, superCtor) {
    if (ctor && superCtor) {
      ctor.super_ = superCtor;
      Object.setPrototypeOf(ctor.prototype, superCtor.prototype);
    }
  }
  function promisify(fn) {
    return function() {
      var args = Array.prototype.slice.call(arguments);
      var self = this;
      return new Promise(function(resolve, reject) {
        args.push(function(err, res) {
          if (err) reject(err);
          else resolve(res);
        });
        fn.apply(self, args);
      });
    };
  }
  return { inherits: inherits, format: format, inspect: inspect, promisify: promisify };
})())JS";

    JSValue obj = JS_UNDEFINED;
    if (g_scQjs.eval) {
        obj = g_scQjs.eval(ctx, kUtilScript, sizeof(kUtilScript) - 1, "<of-util>", JS_EVAL_TYPE_GLOBAL);
        if (JS_IsException(obj)) {
            scJsFreeValue(ctx, g_scQjs.getException(ctx));
            obj = g_scQjs.newObject(ctx);
        }
    } else {
        obj = g_scQjs.newObject(ctx);
    }
    for (const char *k : {"inherits", "format", "inspect", "promisify"}) {
        JSValue prop = g_scQjs.getPropertyStr(ctx, obj, k);
        g_scQjs.setModuleExport(ctx, m, k, prop);
    }
    g_scQjs.setModuleExport(ctx, m, "default", obj);
    return 0;
}

JSModuleDef *sidecarLoadUtilModule(JSContext *ctx, const char *name) {
    JSModuleDef *m = g_scQjs.newCModule(ctx, name, sidecarInitUtilModule);
    if (!m) return nullptr;
    for (const char *k : {"inherits", "format", "inspect", "promisify", "default"}) {
        g_scQjs.addModuleExport(ctx, m, k);
    }
    return m;
}

bool isSidecarPolyfillTestEnabled() {
    const char *e = std::getenv("OF_SIDECAR_TEST_POLYFILL");
    return (e && std::strcmp(e, "1") == 0);
}

} // namespace

void ensureStockSidecarJqPolyfills() {
    if (!isSidecarOwner() && !isSidecarPolyfillTestEnabled()) {
        return;
    }
    std::call_once(g_scJqPolyfillOnce, []() {
        const char *forceEnv = std::getenv("OF_SIDECAR_FORCE_JQ_POLYFILL");
        const bool force = (forceEnv && std::strcmp(forceEnv, "1") == 0);
        if (!force && ::dlsym(RTLD_DEFAULT, "_Z17register_jq_jsapiv") != nullptr) {
            std::fprintf(stderr,
                         "[StockSidecar] Stock libfalcon already provides register_jq_jsapi(); skipping jq polyfills\n");
            return;
        }
        g_scQjs.resolve();
        if (!g_scQjs.ready()) {
            std::fprintf(stderr,
                         "[StockSidecar] QuickJS/JQuick symbols incomplete; skipping jq polyfills\n");
            return;
        }
        g_scQjs.registerCModuleLoader("fs", sidecarLoadFsModule);
        g_scQjs.registerCModuleLoader("node:fs", sidecarLoadFsModule);
        g_scQjs.registerCModuleLoader("path", sidecarLoadPathModule);
        g_scQjs.registerCModuleLoader("node:path", sidecarLoadPathModule);
        g_scQjs.registerCModuleLoader("storage", sidecarLoadStorageModule);
        g_scQjs.registerCModuleLoader("util", sidecarLoadUtilModule);
        std::fprintf(stderr,
                     "[StockSidecar] Registered non-invasive jq polyfills: fs, node:fs, path, node:path, storage, util\n");
    });
}


} // namespace openfalcon::sidecar_internal
