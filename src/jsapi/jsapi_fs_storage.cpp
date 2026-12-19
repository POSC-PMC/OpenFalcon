// SPDX-License-Identifier: MIT
#include "jsapi_internal.h"
#include "jquick/jquick_abi.h"
#include "openfalcon/dom_bridge.h"
#include "openfalcon/guardrail.h"
#include "openfalcon/pkg_manager.h"
#include "openfalcon/platform_config.h"
#include "openfalcon/posix_path_utils.h"
#include "openfalcon/renderer.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <deque>
#include <dirent.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <fstream>
#include <iomanip>
#include <memory>
#include <mutex>
#include <poll.h>
#include <sstream>
#include <string>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/types.h>
#include <thread>
#include <unistd.h>
#include <unordered_map>
#include <vector>
#include <zlib.h>

namespace openfalcon::jsapi_internal {
// ======================= "fs" module =======================
std::string extractFsPathArg(JSContext *ctx, JSValueConst v) {
    if (JS_IsString(v)) {
        const char *s = JS_ToCString(ctx, v);
        std::string out(s ? s : "");
        if (s) JS_FreeCString(ctx, s);
        return out;
    }
    if (JS_IsObject(v)) {
        return extractOptStrProp(ctx, v, "path", extractOptStrProp(ctx, v, "filePath", ""));
    }
    return {};
}

bool extractBinaryData(JSContext *ctx, JSValueConst v, const uint8_t **outPtr, size_t *outLen,
                              std::string &tmpStr, const char *&cstrToFree) {
    cstrToFree = nullptr;
    if (JS_IsObject(v)) {
        size_t sz = 0;
        uint8_t *ab = JS_GetArrayBuffer(ctx, &sz, v);
        if (ab) {
            *outPtr = ab;
            *outLen = sz;
            return true;
        }
        JS_FreeValue(ctx, JS_GetException(ctx));

        size_t byteOff = 0, byteLen = 0, bytesPerEl = 0;
        JSValue backed = JS_GetTypedArrayBuffer(ctx, v, &byteOff, &byteLen, &bytesPerEl);
        if (!JS_IsException(backed)) {
            size_t fullSz = 0;
            uint8_t *buf = JS_GetArrayBuffer(ctx, &fullSz, backed);
            if (!buf) JS_FreeValue(ctx, JS_GetException(ctx));
            JS_FreeValue(ctx, backed);
            if (buf && byteOff + byteLen <= fullSz) {
                *outPtr = buf + byteOff;
                *outLen = byteLen;
                return true;
            }
        } else {
            JS_FreeValue(ctx, JS_GetException(ctx));
        }
    }
    size_t clen = 0;
    const char *cs = JS_ToCStringLen(ctx, &clen, v);
    if (cs) {
        cstrToFree = cs;
        *outPtr = reinterpret_cast<const uint8_t *>(cs);
        *outLen = clen;
        return true;
    }
    tmpStr.clear();
    return false;
}

JSValue js_fs_existsSync(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    if (argc < 1) return JS_FALSE;
    std::string p = resolveFsPath(ctx, extractFsPathArg(ctx, argv[0]), false);
    return JS_NewBool(ctx, !p.empty() && ::access(p.c_str(), F_OK) == 0);
}

JSValue js_fs_exists(JSContext *ctx, JSValueConst thisVal, int argc, JSValueConst *argv) {
    return makeResolvedPromise(ctx, js_fs_existsSync(ctx, thisVal, argc, argv));
}

static JSValue buildStatObject(JSContext *ctx, const std::string &path, bool *outOk) {
    struct stat st{};
    if (path.empty() || ::stat(path.c_str(), &st) != 0) {
        *outOk = false;
        return JS_UNDEFINED;
    }
    struct stat lst{};
    const bool isLink = (::lstat(path.c_str(), &lst) == 0 && S_ISLNK(lst.st_mode));
    *outOk = true;
    JSValue obj = JS_NewObject(ctx);
    const double atimeMs = static_cast<double>(st.st_atim.tv_sec) * 1000.0 +
                           static_cast<double>(st.st_atim.tv_nsec) / 1000000.0;
    const double mtimeMs = static_cast<double>(st.st_mtim.tv_sec) * 1000.0 +
                           static_cast<double>(st.st_mtim.tv_nsec) / 1000000.0;
    const double ctimeMs = static_cast<double>(st.st_ctim.tv_sec) * 1000.0 +
                           static_cast<double>(st.st_ctim.tv_nsec) / 1000000.0;
    JS_SetPropertyStr(ctx, obj, "dev", JS_NewFloat64(ctx, static_cast<double>(st.st_dev)));
    JS_SetPropertyStr(ctx, obj, "ino", JS_NewFloat64(ctx, static_cast<double>(st.st_ino)));
    JS_SetPropertyStr(ctx, obj, "mode", JS_NewInt32(ctx, static_cast<int32_t>(st.st_mode)));
    JS_SetPropertyStr(ctx, obj, "nlink", JS_NewFloat64(ctx, static_cast<double>(st.st_nlink)));
    JS_SetPropertyStr(ctx, obj, "uid", JS_NewInt64(ctx, static_cast<int64_t>(st.st_uid)));
    JS_SetPropertyStr(ctx, obj, "gid", JS_NewInt64(ctx, static_cast<int64_t>(st.st_gid)));
    JS_SetPropertyStr(ctx, obj, "rdev", JS_NewFloat64(ctx, static_cast<double>(st.st_rdev)));
    JS_SetPropertyStr(ctx, obj, "size", JS_NewInt64(ctx, static_cast<int64_t>(st.st_size)));
    JS_SetPropertyStr(ctx, obj, "blocks", JS_NewInt64(ctx, static_cast<int64_t>(st.st_blocks)));
    JS_SetPropertyStr(ctx, obj, "blksize", JS_NewInt64(ctx, static_cast<int64_t>(st.st_blksize)));
    JS_SetPropertyStr(ctx, obj, "mtime", JS_NewInt64(ctx, static_cast<int64_t>(st.st_mtime)));
    JS_SetPropertyStr(ctx, obj, "atimeMs", JS_NewFloat64(ctx, atimeMs));
    JS_SetPropertyStr(ctx, obj, "mtimeMs", JS_NewFloat64(ctx, mtimeMs));
    JS_SetPropertyStr(ctx, obj, "ctimeMs", JS_NewFloat64(ctx, ctimeMs));
    JS_SetPropertyStr(ctx, obj, "birthtimeMs", JS_NewFloat64(ctx, ctimeMs));
    JS_SetPropertyStr(ctx, obj, "isFile", JS_NewBool(ctx, S_ISREG(st.st_mode)));
    JS_SetPropertyStr(ctx, obj, "isDirectory", JS_NewBool(ctx, S_ISDIR(st.st_mode)));
    JS_SetPropertyStr(ctx, obj, "isSymbolicLink", JS_NewBool(ctx, isLink));
    return obj;
}

JSValue js_fs_statSync(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    if (argc < 1) return JS_NULL;
    std::string p = resolveFsPath(ctx, extractFsPathArg(ctx, argv[0]), false);
    bool ok = false;
    JSValue obj = buildStatObject(ctx, p, &ok);
    return ok ? obj : JS_NULL;
}

JSValue js_fs_stat(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    if (argc < 1) return makeRejectedPromise(ctx, "stat: missing path");
    std::string raw = extractFsPathArg(ctx, argv[0]);
    std::string p = resolveFsPath(ctx, raw, false);
    bool ok = false;
    JSValue obj = buildStatObject(ctx, p, &ok);
    if (!ok) return makeRejectedPromise(ctx, "ENOENT: no such file or directory: " + raw);
    return makeResolvedPromise(ctx, obj);
}

static bool isUserStorageRootDir(const std::string &resolvedPath) {
    if (resolvedPath.empty()) return false;
    std::string clean = resolvedPath;
    while (clean.size() > 1 && clean.back() == '/') clean.pop_back();
    std::string userRoot = resolveUserStorageDirectory();
    while (userRoot.size() > 1 && userRoot.back() == '/') userRoot.pop_back();
    return clean == userRoot;
}

static bool isWithFileTypesOpt(JSContext *ctx, int argc, JSValueConst *argv) {
    if (argc < 2 || !JS_IsObject(argv[1])) return false;
    JSValue v = JS_GetPropertyStr(ctx, argv[1], "withFileTypes");
    bool res = (JS_ToBool(ctx, v) > 0);
    JS_FreeValue(ctx, v);
    return res;
}

static int resolveDirentType(const std::string &dirPath, const struct dirent *ent) {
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

static JSValue js_fs_dirent_isType(JSContext *ctx, JSValueConst thisVal, int, JSValueConst *, int magic) {
    JSValue dtVal = JS_GetPropertyStr(ctx, thisVal, "__of_dtype");
    int32_t dt = DT_UNKNOWN;
    JS_ToInt32(ctx, &dt, dtVal);
    JS_FreeValue(ctx, dtVal);
    return JS_NewBool(ctx, dt == magic);
}

static JSValue makeDirentObject(JSContext *ctx, const char *name, int dtype) {
    JSValue obj = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, obj, "name", JS_NewString(ctx, name ? name : ""));
    JS_DefinePropertyValueStr(ctx, obj, "__of_dtype", JS_NewInt32(ctx, dtype), 0);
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
        JS_SetPropertyStr(ctx, obj, m.name,
                          JS_NewCFunctionMagic(ctx, js_fs_dirent_isType, m.name, 0,
                                               JS_CFUNC_generic_magic, m.dt));
    }
    return obj;
}

static JSValue collectReaddirArray(JSContext *ctx, const std::string &dirPath, DIR *d, bool withFileTypes) {
    const bool filterStorageRoot = isUserStorageRootDir(dirPath);
    JSValue arr = JS_NewArray(ctx);
    uint32_t idx = 0;
    struct dirent *ent = nullptr;
    while ((ent = ::readdir(d)) != nullptr) {
        if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0) continue;
        if (filterStorageRoot && isBlockedUserStorageTopEntry(ent->d_name)) continue;
        JSValue item = withFileTypes
            ? makeDirentObject(ctx, ent->d_name, resolveDirentType(dirPath, ent))
            : JS_NewString(ctx, ent->d_name);
        JS_SetPropertyUint32(ctx, arr, idx++, item);
    }
    return arr;
}

JSValue js_fs_readdirSync(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    if (argc < 1) return JS_NewArray(ctx);
    std::string p = resolveFsPath(ctx, extractFsPathArg(ctx, argv[0]), false);
    const bool withFileTypes = isWithFileTypesOpt(ctx, argc, argv);
    DIR *d = p.empty() ? nullptr : ::opendir(p.c_str());
    if (!d) return JS_NewArray(ctx);
    JSValue arr = collectReaddirArray(ctx, p, d, withFileTypes);
    ::closedir(d);
    return arr;
}

JSValue js_fs_readdir(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    if (argc < 1) return makeRejectedPromise(ctx, "readdir: missing path");
    std::string raw = extractFsPathArg(ctx, argv[0]);
    std::string p = resolveFsPath(ctx, raw, false);
    const bool withFileTypes = isWithFileTypesOpt(ctx, argc, argv);
    DIR *d = p.empty() ? nullptr : ::opendir(p.c_str());
    if (!d) return makeRejectedPromise(ctx, "ENOENT: cannot open directory: " + raw);
    JSValue arr = collectReaddirArray(ctx, p, d, withFileTypes);
    ::closedir(d);
    return makeResolvedPromise(ctx, arr);
}

static bool isBinaryReadOpts(JSContext *ctx, int argc, JSValueConst *argv) {
    if (argc < 2) return false;
    std::string enc;
    if (JS_IsString(argv[1])) {
        const char *s = JS_ToCString(ctx, argv[1]);
        if (s) { enc = s; JS_FreeCString(ctx, s); }
    } else if (JS_IsObject(argv[1])) {
        enc = extractOptStrProp(ctx, argv[1], "encoding", "");
    }
    return enc == "binary" || enc == "arraybuffer" || enc == "buffer";
}

JSValue js_fs_readFileSync(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    if (argc < 1) return JS_UNDEFINED;
    std::string p = resolveFsPath(ctx, extractFsPathArg(ctx, argv[0]), false);
    if (p.empty()) return JS_UNDEFINED;
    std::ifstream ifs(p, std::ios::binary | std::ios::ate);
    if (!ifs) return JS_UNDEFINED;
    std::streamsize sz = ifs.tellg();
    ifs.seekg(0, std::ios::beg);
    std::string buf(static_cast<size_t>(std::max<std::streamsize>(0, sz)), '\0');
    if (sz > 0 && !ifs.read(&buf[0], sz)) return JS_UNDEFINED;
    if (isBinaryReadOpts(ctx, argc, argv)) {
        return JS_NewArrayBufferCopy(ctx, reinterpret_cast<const uint8_t *>(buf.data()), buf.size());
    }
    return JS_NewStringLen(ctx, buf.data(), buf.size());
}

JSValue js_fs_readFile(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    if (argc < 1) return makeRejectedPromise(ctx, "readFile: missing path");
    std::string raw = extractFsPathArg(ctx, argv[0]);
    std::string p = resolveFsPath(ctx, raw, false);
    if (p.empty()) return makeRejectedPromise(ctx, "EACCES: access denied or invalid path: " + raw);
    std::ifstream ifs(p, std::ios::binary | std::ios::ate);
    if (!ifs) return makeRejectedPromise(ctx, "ENOENT: cannot read file: " + raw);
    std::streamsize sz = ifs.tellg();
    ifs.seekg(0, std::ios::beg);
    std::string buf(static_cast<size_t>(std::max<std::streamsize>(0, sz)), '\0');
    if (sz > 0 && !ifs.read(&buf[0], sz)) {
        return makeRejectedPromise(ctx, "EIO: failed reading file: " + raw);
    }
    JSValue out = isBinaryReadOpts(ctx, argc, argv)
        ? JS_NewArrayBufferCopy(ctx, reinterpret_cast<const uint8_t *>(buf.data()), buf.size())
        : JS_NewStringLen(ctx, buf.data(), buf.size());
    return makeResolvedPromise(ctx, out);
}

static bool writeFileImpl(JSContext *ctx, int argc, JSValueConst *argv, std::string &errOut,
                          bool forceAppend = false) {
    if (argc < 2) { errOut = "writeFile: missing arguments"; return false; }
    std::string raw = extractFsPathArg(ctx, argv[0]);
    std::string p = resolveFsPath(ctx, raw, true);
    if (p.empty() || !ensureParentDirPosix(p)) {
        errOut = "EACCES: invalid write path: " + raw;
        return false;
    }
    bool append = forceAppend;
    if (!append && argc >= 3) {
        if (JS_IsString(argv[2])) {
            const char *m = JS_ToCString(ctx, argv[2]);
            if (m) { append = (strcmp(m, "a") == 0 || strcmp(m, "a+") == 0 || strcmp(m, "append") == 0); JS_FreeCString(ctx, m); }
        } else if (JS_IsObject(argv[2])) {
            JSValue av = JS_GetPropertyStr(ctx, argv[2], "append");
            if (JS_ToBool(ctx, av) > 0) append = true;
            JS_FreeValue(ctx, av);
            std::string flag = extractOptStrProp(ctx, argv[2], "flag", "");
            if (!flag.empty() && flag[0] == 'a') append = true;
        }
    }
    const uint8_t *ptr = nullptr;
    size_t len = 0;
    std::string tmp;
    const char *cstr = nullptr;
    if (!extractBinaryData(ctx, argv[1], &ptr, &len, tmp, cstr)) {
        errOut = "EINVAL: unsupported write data";
        return false;
    }
    std::ios::openmode mode = std::ios::binary | (append ? std::ios::app : std::ios::trunc);
    std::ofstream ofs(p, mode);
    bool ok = false;
    if (ofs) {
        if (len > 0) ofs.write(reinterpret_cast<const char *>(ptr), static_cast<std::streamsize>(len));
        ok = ofs.good();
    }
    if (cstr) JS_FreeCString(ctx, cstr);
    if (!ok) errOut = "EIO: failed writing file: " + raw;
    return ok;
}

JSValue js_fs_writeFileSync(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    std::string err;
    return JS_NewBool(ctx, writeFileImpl(ctx, argc, argv, err, false));
}

JSValue js_fs_writeFile(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    std::string err;
    if (!writeFileImpl(ctx, argc, argv, err, false)) return makeRejectedPromise(ctx, err);
    return makeResolvedPromise(ctx, JS_TRUE);
}

JSValue js_fs_appendFileSync(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    std::string err;
    return JS_NewBool(ctx, writeFileImpl(ctx, argc, argv, err, true));
}

JSValue js_fs_appendFile(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    std::string err;
    if (!writeFileImpl(ctx, argc, argv, err, true)) return makeRejectedPromise(ctx, err);
    return makeResolvedPromise(ctx, JS_TRUE);
}

JSValue js_fs_mkdirSync(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    if (argc < 1) return JS_FALSE;
    std::string p = resolveFsPath(ctx, extractFsPathArg(ctx, argv[0]), true);
    return JS_NewBool(ctx, mkdirRecursivePosix(p));
}

JSValue js_fs_mkdir(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    if (argc < 1) return makeRejectedPromise(ctx, "mkdir: missing path");
    std::string raw = extractFsPathArg(ctx, argv[0]);
    std::string p = resolveFsPath(ctx, raw, true);
    if (!mkdirRecursivePosix(p)) return makeRejectedPromise(ctx, "EIO: mkdir failed: " + raw);
    return makeResolvedPromise(ctx, JS_TRUE);
}

JSValue js_fs_rmSync(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    if (argc < 1) return JS_FALSE;
    std::string p = resolveFsPath(ctx, extractFsPathArg(ctx, argv[0]), true);
    if (p.empty() || isUserStorageRootDir(p)) return JS_FALSE;
    return JS_NewBool(ctx, removeRecursivePosix(p));
}

JSValue js_fs_rm(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    if (argc < 1) return makeRejectedPromise(ctx, "rm: missing path");
    std::string raw = extractFsPathArg(ctx, argv[0]);
    std::string p = resolveFsPath(ctx, raw, true);
    if (p.empty() || isUserStorageRootDir(p) || !removeRecursivePosix(p)) {
        return makeRejectedPromise(ctx, "EIO: rm failed: " + raw);
    }
    return makeResolvedPromise(ctx, JS_TRUE);
}

JSValue js_fs_unlinkSync(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    if (argc < 1) return JS_FALSE;
    std::string p = resolveFsPath(ctx, extractFsPathArg(ctx, argv[0]), true);
    return JS_NewBool(ctx, !p.empty() && (::unlink(p.c_str()) == 0 || errno == ENOENT));
}

JSValue js_fs_unlink(JSContext *ctx, JSValueConst thisVal, int argc, JSValueConst *argv) {
    return makeResolvedPromise(ctx, js_fs_unlinkSync(ctx, thisVal, argc, argv));
}

JSValue js_fs_rmdir(JSContext *ctx, JSValueConst thisVal, int argc, JSValueConst *argv) {
    return js_fs_rm(ctx, thisVal, argc, argv);
}

static bool renameFileImpl(JSContext *ctx, int argc, JSValueConst *argv) {
    if (argc < 2) return false;
    std::string oldP = resolveFsPath(ctx, extractFsPathArg(ctx, argv[0]), true);
    std::string newP = resolveFsPath(ctx, extractFsPathArg(ctx, argv[1]), true);
    if (oldP.empty() || newP.empty() || !ensureParentDirPosix(newP)) return false;
    return ::rename(oldP.c_str(), newP.c_str()) == 0;
}

JSValue js_fs_renameSync(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    return JS_NewBool(ctx, renameFileImpl(ctx, argc, argv));
}

JSValue js_fs_rename(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    if (argc < 2) return makeRejectedPromise(ctx, "rename: missing arguments");
    if (!renameFileImpl(ctx, argc, argv)) {
        return makeRejectedPromise(ctx, "EIO: rename failed");
    }
    return makeResolvedPromise(ctx, JS_TRUE);
}

static bool copyFileImpl(JSContext *ctx, int argc, JSValueConst *argv, std::string &errOut) {
    if (argc < 2) { errOut = "copyFile: missing arguments"; return false; }
    std::string srcP = resolveFsPath(ctx, extractFsPathArg(ctx, argv[0]), false);
    std::string dstRaw = extractFsPathArg(ctx, argv[1]);
    std::string dstP = resolveFsPath(ctx, dstRaw, true);
    if (srcP.empty() || dstP.empty() || !ensureParentDirPosix(dstP)) {
        errOut = "EACCES: invalid copyFile path";
        return false;
    }
    bool allowOverwrite = true;
    if (argc >= 3 && !JS_IsUndefined(argv[2])) {
        if (JS_IsBool(argv[2])) {
            allowOverwrite = (JS_ToBool(ctx, argv[2]) > 0);
        } else if (JS_IsNumber(argv[2])) {
            int32_t flags = 0;
            JS_ToInt32(ctx, &flags, argv[2]);
            if ((flags & 1) != 0) allowOverwrite = false; // Node COPYFILE_EXCL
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

JSValue js_fs_copyFileSync(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    std::string err;
    return JS_NewBool(ctx, copyFileImpl(ctx, argc, argv, err));
}

JSValue js_fs_copyFile(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    std::string err;
    if (!copyFileImpl(ctx, argc, argv, err)) return makeRejectedPromise(ctx, err);
    return makeResolvedPromise(ctx, JS_TRUE);
}

static bool readRangeImpl(JSContext *ctx, int argc, JSValueConst *argv, std::vector<uint8_t> &out, std::string &errOut) {
    out.clear();
    if (argc < 3) { errOut = "readRange: expected (path, offset, length)"; return false; }
    std::string raw = extractFsPathArg(ctx, argv[0]);
    std::string p = resolveFsPath(ctx, raw, false);
    int64_t offset = 0;
    int64_t length = 0;
    JS_ToInt64(ctx, &offset, argv[1]);
    JS_ToInt64(ctx, &length, argv[2]);
    if (p.empty() || offset < 0 || length < 0) {
        errOut = "EINVAL: invalid readRange arguments";
        return false;
    }
    size_t want = static_cast<size_t>(std::min<int64_t>(length, 16LL * 1024LL * 1024LL));
    int fd = ::open(p.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        errOut = "ENOENT: cannot open file: " + raw;
        return false;
    }
    out.resize(want);
    size_t got = 0;
    while (got < want) {
        ssize_t n = ::pread(fd, out.data() + got, want - got, static_cast<off_t>(offset + static_cast<int64_t>(got)));
        if (n <= 0) {
            if (n < 0 && errno == EINTR) continue;
            break;
        }
        got += static_cast<size_t>(n);
    }
    ::close(fd);
    out.resize(got);
    return true;
}

JSValue js_fs_readRangeSync(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    std::vector<uint8_t> buf;
    std::string err;
    if (!readRangeImpl(ctx, argc, argv, buf, err)) return JS_UNDEFINED;
    return JS_NewArrayBufferCopy(ctx, buf.data(), buf.size());
}

JSValue js_fs_readRange(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    std::vector<uint8_t> buf;
    std::string err;
    if (!readRangeImpl(ctx, argc, argv, buf, err)) return makeRejectedPromise(ctx, err);
    return makeResolvedPromise(ctx, JS_NewArrayBufferCopy(ctx, buf.data(), buf.size()));
}

JSValue js_fs_writeRangeSync(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    if (argc < 3) return JS_NewInt32(ctx, -1);
    std::string raw = extractFsPathArg(ctx, argv[0]);
    std::string p = resolveFsPath(ctx, raw, true);
    int64_t offset = 0;
    JS_ToInt64(ctx, &offset, argv[1]);
    if (p.empty() || offset < 0 || !ensureParentDirPosix(p)) return JS_NewInt32(ctx, -1);
    const uint8_t *ptr = nullptr;
    size_t len = 0;
    std::string tmp;
    const char *cstr = nullptr;
    if (!extractBinaryData(ctx, argv[2], &ptr, &len, tmp, cstr)) {
        return JS_NewInt32(ctx, -1);
    }
    int fd = ::open(p.c_str(), O_WRONLY | O_CREAT | O_CLOEXEC, 0644);
    int64_t written = -1;
    if (fd >= 0) {
        size_t done = 0;
        bool ok = true;
        while (done < len) {
            ssize_t n = ::pwrite(fd, ptr + done, len - done, static_cast<off_t>(offset + static_cast<int64_t>(done)));
            if (n <= 0) {
                if (n < 0 && errno == EINTR) continue;
                ok = false;
                break;
            }
            done += static_cast<size_t>(n);
        }
        ::close(fd);
        if (ok) written = static_cast<int64_t>(done);
    }
    if (cstr) JS_FreeCString(ctx, cstr);
    return JS_NewInt64(ctx, written);
}

static JSValue buildStatfsObject(JSContext *ctx, const std::string &rawPath,
                                 bool allowFallback, std::string &errOut) {
    const bool hasExplicit = !rawPath.empty();
    std::string p = resolveFsPath(ctx, hasExplicit ? rawPath : "data://", false);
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
    JSValue obj = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, obj, "total", JS_NewFloat64(ctx, totalBytes));
    JS_SetPropertyStr(ctx, obj, "free", JS_NewFloat64(ctx, freeBytes));
    JS_SetPropertyStr(ctx, obj, "avail", JS_NewFloat64(ctx, availBytes));
    JS_SetPropertyStr(ctx, obj, "bsize", JS_NewFloat64(ctx, fr));
    JS_SetPropertyStr(ctx, obj, "blocks", JS_NewFloat64(ctx, static_cast<double>(vfs.f_blocks)));
    JS_SetPropertyStr(ctx, obj, "bfree", JS_NewFloat64(ctx, static_cast<double>(vfs.f_bfree)));
    JS_SetPropertyStr(ctx, obj, "bavail", JS_NewFloat64(ctx, static_cast<double>(vfs.f_bavail)));
    JS_SetPropertyStr(ctx, obj, "totalBytes", JS_NewFloat64(ctx, totalBytes));
    JS_SetPropertyStr(ctx, obj, "freeBytes", JS_NewFloat64(ctx, freeBytes));
    JS_SetPropertyStr(ctx, obj, "availableBytes", JS_NewFloat64(ctx, availBytes));
    return obj;
}

JSValue js_fs_statvfs(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    std::string raw = (argc >= 1) ? extractFsPathArg(ctx, argv[0]) : "";
    std::string err;
    JSValue obj = buildStatfsObject(ctx, raw, true, err);
    return JS_IsUndefined(obj) ? JS_NULL : obj;
}

JSValue js_fs_statfsSync(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    std::string raw = (argc >= 1) ? extractFsPathArg(ctx, argv[0]) : "";
    std::string err;
    JSValue obj = buildStatfsObject(ctx, raw, raw.empty(), err);
    return JS_IsUndefined(obj) ? JS_NULL : obj;
}

JSValue js_fs_statfs(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    std::string raw = (argc >= 1) ? extractFsPathArg(ctx, argv[0]) : "";
    std::string err;
    JSValue obj = buildStatfsObject(ctx, raw, raw.empty(), err);
    if (JS_IsUndefined(obj)) return makeRejectedPromise(ctx, err);
    return makeResolvedPromise(ctx, obj);
}

// ======================= "path" module =======================
static std::vector<std::string> extractPathArgs(JSContext *ctx, int argc, JSValueConst *argv) {
    std::vector<std::string> parts;
    parts.reserve(static_cast<size_t>(std::max(0, argc)));
    for (int i = 0; i < argc; ++i) {
        if (JS_IsUndefined(argv[i]) || JS_IsNull(argv[i])) continue;
        const char *s = JS_ToCString(ctx, argv[i]);
        if (s) {
            parts.emplace_back(s);
            JS_FreeCString(ctx, s);
        }
    }
    return parts;
}

JSValue js_path_join(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    std::string out = pathutil::joinPosixPaths(extractPathArgs(ctx, argc, argv));
    return JS_NewStringLen(ctx, out.data(), out.size());
}

JSValue js_path_dirname(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    if (argc < 1) return JS_NewString(ctx, ".");
    const char *s = JS_ToCString(ctx, argv[0]);
    std::string out = pathutil::dirnamePosixPath(s ? s : "");
    if (s) JS_FreeCString(ctx, s);
    return JS_NewStringLen(ctx, out.data(), out.size());
}

JSValue js_path_basename(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    if (argc < 1) return JS_NewString(ctx, "");
    const char *s = JS_ToCString(ctx, argv[0]);
    std::string raw(s ? s : "");
    if (s) JS_FreeCString(ctx, s);
    std::string ext;
    if (argc >= 2 && JS_IsString(argv[1])) {
        const char *es = JS_ToCString(ctx, argv[1]);
        if (es) { ext = es; JS_FreeCString(ctx, es); }
    }
    std::string out = pathutil::basenamePosixPath(raw, ext);
    return JS_NewStringLen(ctx, out.data(), out.size());
}

JSValue js_path_extname(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    if (argc < 1) return JS_NewString(ctx, "");
    const char *s = JS_ToCString(ctx, argv[0]);
    std::string out = pathutil::extnamePosixPath(s ? s : "");
    if (s) JS_FreeCString(ctx, s);
    return JS_NewStringLen(ctx, out.data(), out.size());
}

JSValue js_path_normalize(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    if (argc < 1) return JS_NewString(ctx, ".");
    const char *s = JS_ToCString(ctx, argv[0]);
    std::string out = pathutil::normalizePosixPath(s ? s : "");
    if (s) JS_FreeCString(ctx, s);
    return JS_NewStringLen(ctx, out.data(), out.size());
}

JSValue js_path_resolve(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    std::string base = resolveFsPath(ctx, "", false);
    std::string out = pathutil::resolvePosixPaths(extractPathArgs(ctx, argc, argv), base);
    return JS_NewStringLen(ctx, out.data(), out.size());
}

JSValue js_path_isAbsolute(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    if (argc < 1) return JS_FALSE;
    const char *s = JS_ToCString(ctx, argv[0]);
    bool abs = pathutil::isAbsolutePosixPath(s ? s : "");
    if (s) JS_FreeCString(ctx, s);
    return JS_NewBool(ctx, abs);
}

JSValue js_path_parse(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    std::string raw;
    if (argc >= 1) {
        const char *s = JS_ToCString(ctx, argv[0]);
        if (s) { raw = s; JS_FreeCString(ctx, s); }
    }
    std::string root = pathutil::isAbsolutePosixPath(raw) ? "/" : "";
    std::string dir = raw.empty() ? "" : pathutil::dirnamePosixPath(raw);
    if (dir == "." && raw.find('/') == std::string::npos && raw.find('\\') == std::string::npos) {
        dir.clear();
    }
    std::string base = pathutil::basenamePosixPath(raw);
    if (base.empty() && root == "/") base.clear();
    std::string ext = pathutil::extnamePosixPath(raw);
    std::string name = (!ext.empty() && base.size() >= ext.size())
        ? base.substr(0, base.size() - ext.size())
        : base;
    JSValue obj = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, obj, "root", JS_NewStringLen(ctx, root.data(), root.size()));
    JS_SetPropertyStr(ctx, obj, "dir", JS_NewStringLen(ctx, dir.data(), dir.size()));
    JS_SetPropertyStr(ctx, obj, "base", JS_NewStringLen(ctx, base.data(), base.size()));
    JS_SetPropertyStr(ctx, obj, "ext", JS_NewStringLen(ctx, ext.data(), ext.size()));
    JS_SetPropertyStr(ctx, obj, "name", JS_NewStringLen(ctx, name.data(), name.size()));
    return obj;
}

JSValue js_path_format(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    if (argc < 1 || !JS_IsObject(argv[0])) return JS_NewString(ctx, "");
    std::string dir = extractOptStrProp(ctx, argv[0], "dir", "");
    std::string root = extractOptStrProp(ctx, argv[0], "root", "");
    std::string base = extractOptStrProp(ctx, argv[0], "base", "");
    if (base.empty()) {
        std::string name = extractOptStrProp(ctx, argv[0], "name", "");
        std::string ext = extractOptStrProp(ctx, argv[0], "ext", "");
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
    return JS_NewStringLen(ctx, out.data(), out.size());
}

// ======================= "storage" module =======================
static std::string serializeJsStorageValue(JSContext *ctx, JSValueConst v) {
    if (JS_IsUndefined(v) || JS_IsNull(v)) return "";
    if (JS_IsString(v)) {
        const char *s = JS_ToCString(ctx, v);
        std::string out(s ? s : "");
        if (s) JS_FreeCString(ctx, s);
        return out;
    }
    if (JS_IsObject(v)) {
        JSValue json = JS_JSONStringify(ctx, v, JS_UNDEFINED, JS_UNDEFINED);
        if (!JS_IsException(json) && JS_IsString(json)) {
            const char *s = JS_ToCString(ctx, json);
            std::string out(s ? s : "");
            if (s) JS_FreeCString(ctx, s);
            JS_FreeValue(ctx, json);
            return out;
        }
        if (JS_IsException(json)) JS_FreeValue(ctx, JS_GetException(ctx));
        JS_FreeValue(ctx, json);
    }
    const char *s = JS_ToCString(ctx, v);
    std::string out(s ? s : "");
    if (s) JS_FreeCString(ctx, s);
    return out;
}

JSValue js_storage_get(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    DomBridge *dom = DomBridge::fromContext(ctx);
    if (argc > 0 && JS_IsObject(argv[0])) {
        std::string key = extractOptStrProp(ctx, argv[0], "key", "");
        bool found = false;
        std::string val = (dom && !key.empty()) ? dom->storageGet(key, found) : "";
        JSValue dataVal = JS_UNDEFINED;
        bool hasDefault = false;
        if (found) {
            dataVal = JS_NewString(ctx, val.c_str());
        } else {
            JSValue defProp = JS_GetPropertyStr(ctx, argv[0], "default");
            hasDefault = !JS_IsUndefined(defProp);
            dataVal = hasDefault ? defProp : JS_NewString(ctx, "");
        }
        bool ok = found || hasDefault;
        JSValue res = JS_NewObject(ctx);
        JS_SetPropertyStr(ctx, res, "success", JS_NewBool(ctx, ok));
        JS_SetPropertyStr(ctx, res, "error", JS_NewInt32(ctx, ok ? 0 : 1));
        JS_SetPropertyStr(ctx, res, "code", JS_NewInt32(ctx, ok ? 0 : -1));
        JS_SetPropertyStr(ctx, res, "data", dataVal);
        invokeSuccessIfPresent(ctx, argc, argv, res);
        return makeResolvedPromise(ctx, res);
    }
    std::string key;
    if (argc > 0) {
        const char *ks = JS_ToCString(ctx, argv[0]);
        if (ks) { key = ks; JS_FreeCString(ctx, ks); }
    }
    bool found = false;
    std::string val = (dom && !key.empty()) ? dom->storageGet(key, found) : "";
    if (found) {
        return makeResolvedPromise(ctx, JS_NewString(ctx, val.c_str()));
    }
    if (argc > 1 && !JS_IsUndefined(argv[1])) {
        return makeResolvedPromise(ctx, JS_DupValue(ctx, argv[1]));
    }
    return makeResolvedPromise(ctx, JS_NewString(ctx, ""));
}

JSValue js_storage_set(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    DomBridge *dom = DomBridge::fromContext(ctx);
    if (argc > 0 && JS_IsObject(argv[0])) {
        std::string key = extractOptStrProp(ctx, argv[0], "key", "");
        JSValue raw = JS_GetPropertyStr(ctx, argv[0], "data");
        if (JS_IsUndefined(raw)) {
            JS_FreeValue(ctx, raw);
            raw = JS_GetPropertyStr(ctx, argv[0], "value");
        }
        if (dom && !key.empty()) dom->storageSet(key, serializeJsStorageValue(ctx, raw));
        JS_FreeValue(ctx, raw);
        JSValue res = JS_NewObject(ctx);
        JS_SetPropertyStr(ctx, res, "success", JS_TRUE);
        JS_SetPropertyStr(ctx, res, "code", JS_NewInt32(ctx, 0));
        invokeSuccessIfPresent(ctx, argc, argv, res);
        return makeResolvedPromise(ctx, res);
    }
    if (dom && argc >= 2) {
        const char *ks = JS_ToCString(ctx, argv[0]);
        if (ks) {
            dom->storageSet(ks, serializeJsStorageValue(ctx, argv[1]));
            JS_FreeCString(ctx, ks);
        }
    }
    return makeResolvedPromise(ctx, JS_TRUE);
}

JSValue js_storage_keys(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    DomBridge *dom = DomBridge::fromContext(ctx);
    JSValue arr = JS_NewArray(ctx);
    if (dom) {
        auto keys = dom->storageKeys();
        for (uint32_t i = 0; i < keys.size(); ++i) {
            JS_SetPropertyUint32(ctx, arr, i, JS_NewString(ctx, keys[i].c_str()));
        }
    }
    if (argc > 0 && (JS_IsObject(argv[0]) || JS_IsFunction(ctx, argv[0]))) {
        JSValue res = JS_NewObject(ctx);
        JS_SetPropertyStr(ctx, res, "success", JS_TRUE);
        JS_SetPropertyStr(ctx, res, "code", JS_NewInt32(ctx, 0));
        JS_SetPropertyStr(ctx, res, "data", JS_DupValue(ctx, arr));
        JS_SetPropertyStr(ctx, res, "keys", arr);
        invokeSuccessIfPresent(ctx, argc, argv, res);
        return makeResolvedPromise(ctx, res);
    }
    return makeResolvedPromise(ctx, arr);
}

JSValue js_storage_remove(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    DomBridge *dom = DomBridge::fromContext(ctx);
    if (argc > 0 && JS_IsObject(argv[0])) {
        std::string key = extractOptStrProp(ctx, argv[0], "key", "");
        if (dom && !key.empty()) dom->storageRemove(key);
        JSValue res = JS_NewObject(ctx);
        JS_SetPropertyStr(ctx, res, "success", JS_TRUE);
        JS_SetPropertyStr(ctx, res, "code", JS_NewInt32(ctx, 0));
        invokeSuccessIfPresent(ctx, argc, argv, res);
        return makeResolvedPromise(ctx, res);
    }
    if (dom && argc > 0) {
        const char *ks = JS_ToCString(ctx, argv[0]);
        if (ks) { dom->storageRemove(ks); JS_FreeCString(ctx, ks); }
    }
    return makeResolvedPromise(ctx, JS_TRUE);
}

JSValue js_storage_clear(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    if (DomBridge *dom = DomBridge::fromContext(ctx)) dom->storageClear();
    if (argc > 0 && (JS_IsObject(argv[0]) || JS_IsFunction(ctx, argv[0]))) {
        JSValue res = JS_NewObject(ctx);
        JS_SetPropertyStr(ctx, res, "success", JS_TRUE);
        JS_SetPropertyStr(ctx, res, "code", JS_NewInt32(ctx, 0));
        invokeSuccessIfPresent(ctx, argc, argv, res);
        return makeResolvedPromise(ctx, res);
    }
    return makeResolvedPromise(ctx, JS_TRUE);
}

JSValue js_storage_getItemSync(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    DomBridge *dom = DomBridge::fromContext(ctx);
    if (!dom || argc < 1) return JS_NULL;
    const char *ks = JS_ToCString(ctx, argv[0]);
    if (!ks) return JS_NULL;
    bool found = false;
    std::string val = dom->storageGet(ks, found);
    JS_FreeCString(ctx, ks);
    return found ? JS_NewString(ctx, val.c_str()) : JS_NULL;
}

JSValue js_storage_setItemSync(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    DomBridge *dom = DomBridge::fromContext(ctx);
    if (dom && argc >= 2) {
        const char *ks = JS_ToCString(ctx, argv[0]);
        if (ks) { dom->storageSet(ks, serializeJsStorageValue(ctx, argv[1])); JS_FreeCString(ctx, ks); }
    }
    return JS_UNDEFINED;
}

JSValue js_storage_removeItemSync(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    DomBridge *dom = DomBridge::fromContext(ctx);
    if (dom && argc >= 1) {
        const char *ks = JS_ToCString(ctx, argv[0]);
        if (ks) { dom->storageRemove(ks); JS_FreeCString(ctx, ks); }
    }
    return JS_UNDEFINED;
}

JSValue js_storage_clearSync(JSContext *ctx, JSValueConst, int, JSValueConst *) {
    if (DomBridge *dom = DomBridge::fromContext(ctx)) dom->storageClear();
    return JS_UNDEFINED;
}

JSValue js_storage_keysSync(JSContext *ctx, JSValueConst, int, JSValueConst *) {
    DomBridge *dom = DomBridge::fromContext(ctx);
    JSValue arr = JS_NewArray(ctx);
    if (dom) {
        auto keys = dom->storageKeys();
        for (uint32_t i = 0; i < keys.size(); ++i) {
            JS_SetPropertyUint32(ctx, arr, i, JS_NewString(ctx, keys[i].c_str()));
        }
    }
    return arr;
}


JSModuleDef *loadFsModule(JSContext *ctx, const char *name) {
    static const ExportEntry kEntries[] = {
        {"exists", js_fs_exists, 1},
        {"existsSync", js_fs_existsSync, 1},
        {"stat", js_fs_stat, 1},
        {"statSync", js_fs_statSync, 1},
        {"readdir", js_fs_readdir, 2},
        {"readdirSync", js_fs_readdirSync, 2},
        {"readFile", js_fs_readFile, 2},
        {"readFileSync", js_fs_readFileSync, 2},
        {"writeFile", js_fs_writeFile, 3},
        {"writeFileSync", js_fs_writeFileSync, 3},
        {"appendFile", js_fs_appendFile, 3},
        {"appendFileSync", js_fs_appendFileSync, 3},
        {"mkdir", js_fs_mkdir, 2},
        {"mkdirSync", js_fs_mkdirSync, 2},
        {"rm", js_fs_rm, 2},
        {"rmSync", js_fs_rmSync, 2},
        {"unlink", js_fs_unlink, 1},
        {"unlinkSync", js_fs_unlinkSync, 1},
        {"rmdir", js_fs_rmdir, 2},
        {"rmdirSync", js_fs_rmSync, 2},
        {"rename", js_fs_rename, 2},
        {"renameSync", js_fs_renameSync, 2},
        {"copyFile", js_fs_copyFile, 3},
        {"copyFileSync", js_fs_copyFileSync, 3},
        {"readRange", js_fs_readRange, 3},
        {"readRangeSync", js_fs_readRangeSync, 3},
        {"writeRangeSync", js_fs_writeRangeSync, 3},
        {"statvfs", js_fs_statvfs, 1},
        {"statfs", js_fs_statfs, 1},
        {"statfsSync", js_fs_statfsSync, 1},
    };
    return buildSimpleCModule(ctx, name, kEntries, "FS");
}

JSModuleDef *loadPathModule(JSContext *ctx, const char *name) {
    static const ExportEntry kEntries[] = {
        {"join", js_path_join, 2},
        {"dirname", js_path_dirname, 1},
        {"basename", js_path_basename, 2},
        {"extname", js_path_extname, 1},
        {"normalize", js_path_normalize, 1},
        {"resolve", js_path_resolve, 2},
        {"isAbsolute", js_path_isAbsolute, 1},
        {"parse", js_path_parse, 1},
        {"format", js_path_format, 1},
    };
    return buildSimpleCModule(ctx, name, kEntries, "Path");
}

JSModuleDef *loadStorageModule(JSContext *ctx, const char *name) {
    static const ExportEntry kEntries[] = {
        {"getStorage", js_storage_get, 2},
        {"setStorage", js_storage_set, 2},
        {"getStorageKeys", js_storage_keys, 1},
        {"removeStorage", js_storage_remove, 1},
        {"clearStorage", js_storage_clear, 1},
        {"getItem", js_storage_getItemSync, 1},
        {"setItem", js_storage_setItemSync, 2},
        {"removeItem", js_storage_removeItemSync, 1},
        {"clear", js_storage_clearSync, 0},
        {"keysSync", js_storage_keysSync, 0},
        {"getKeysSync", js_storage_keysSync, 0},
    };
    return buildSimpleCModule(ctx, name, kEntries, "Storage");
}

} // namespace openfalcon::jsapi_internal
