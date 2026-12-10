// SPDX-License-Identifier: MIT
#include "openfalcon/pkg_manager.h"
#include "openfalcon/device_identity.h"
#include "openfalcon/platform_config.h"

#include <zlib.h>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <fstream>
#include <map>
#include <poll.h>
#include <set>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

namespace openfalcon {

namespace {

const char *kUserPkgRoot = "/userdisk/miniapp/data/mini_app/pkg";
const char *kUserDataRoot = "/userdisk/miniapp/data/mini_app/data";
const char *kUserPackagesJson = "/userdisk/miniapp/data/mini_app/pkg/packages.json";
const char *kSysPackagesJson = "/etc/miniapp/resources/local_packages.json";
const char *kSysCfgJson = "/etc/miniapp/resources/cfg.json";

void mkdirp(const std::string &dir) {
    std::string cur;
    for (size_t i = 0; i < dir.size(); ++i) {
        cur.push_back(dir[i]);
        if (dir[i] == '/' && cur.size() > 1) {
            mkdir(cur.c_str(), 0755);
        }
    }
    if (!cur.empty()) mkdir(cur.c_str(), 0755);
}

void rmrf(const std::string &path) {
    struct stat st{};
    if (lstat(path.c_str(), &st) != 0) return;
    if (S_ISDIR(st.st_mode) && !S_ISLNK(st.st_mode)) {
        DIR *d = opendir(path.c_str());
        if (d) {
            struct dirent *ent;
            while ((ent = readdir(d)) != nullptr) {
                if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0) continue;
                rmrf(path + "/" + ent->d_name);
            }
            closedir(d);
        }
        rmdir(path.c_str());
    } else {
        unlink(path.c_str());
    }
}

std::string readFileText(const std::string &path) {
    std::ifstream ifs(path, std::ios::binary);
    if (!ifs) return {};
    return std::string((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
}

bool writeFileAtomic(const std::string &path, const std::string &content) {
    size_t slash = path.rfind('/');
    if (slash != std::string::npos) mkdirp(path.substr(0, slash));
    std::string tmp = path + ".tmp";
    FILE *fp = fopen(tmp.c_str(), "wb");
    if (!fp) return false;
    size_t wr = fwrite(content.data(), 1, content.size(), fp);
    fflush(fp);
    fsync(fileno(fp));
    fclose(fp);
    if (wr != content.size()) {
        unlink(tmp.c_str());
        return false;
    }
    return rename(tmp.c_str(), path.c_str()) == 0;
}

uint16_t rdLe16(const uint8_t *p) {
    return static_cast<uint16_t>(p[0]) | (static_cast<uint16_t>(p[1]) << 8);
}

uint32_t rdLe32(const uint8_t *p) {
    return static_cast<uint32_t>(p[0]) |
           (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) |
           (static_cast<uint32_t>(p[3]) << 24);
}

bool isSafeRelativePath(const std::string &rel) {
    if (rel.empty() || rel[0] == '/') return false;
    if (rel.find("..") != std::string::npos) return false;
    return true;
}

std::string jsPropStr(JSContext *ctx, JSValueConst obj, const char *key, const std::string &def = "") {
    if (!JS_IsObject(obj)) return def;
    JSValue v = JS_GetPropertyStr(ctx, obj, key);
    std::string out = def;
    if (JS_IsString(v)) {
        const char *s = JS_ToCString(ctx, v);
        if (s) { out = s; JS_FreeCString(ctx, s); }
    }
    JS_FreeValue(ctx, v);
    return out;
}

bool evaluateDesktopVisibility(JSContext *ctx, JSValueConst propsObj) {
    if (!JS_IsObject(propsObj)) return true;
    JSValue addDesk = JS_GetPropertyStr(ctx, propsObj, "addDesktop");
    bool vis = true;
    if (JS_IsBool(addDesk)) {
        vis = JS_ToBool(ctx, addDesk) != 0;
    } else if (JS_IsObject(addDesk)) {
        const auto &prof = activeDeviceProfile();
        std::string activePlat = prof.platformId;
        JQuick::getEnv(activePlat);
        JSValue pv = JS_GetPropertyStr(ctx, addDesk, activePlat.c_str());
        if (JS_IsBool(pv)) {
            vis = JS_ToBool(ctx, pv) != 0;
        } else {
            for (const auto &fbPlat : prof.desktopFallbackPlatforms) {
                if (fbPlat.empty() || fbPlat == activePlat) continue;
                JSValue fbv = JS_GetPropertyStr(ctx, addDesk, fbPlat.c_str());
                if (JS_IsBool(fbv)) {
                    vis = JS_ToBool(ctx, fbv) != 0;
                    JS_FreeValue(ctx, fbv);
                    break;
                }
                JS_FreeValue(ctx, fbv);
            }
        }
        JS_FreeValue(ctx, pv);
    }
    JS_FreeValue(ctx, addDesk);
    return vis;
}

void extractBootupAliases(JSContext *ctx, JSValueConst propsObj, std::vector<std::string> &out) {
    if (!JS_IsObject(propsObj)) return;
    JSValue bootup = JS_GetPropertyStr(ctx, propsObj, "Bootup");
    if (JS_IsArray(ctx, bootup)) {
        uint32_t blen = 0;
        JSValue lv = JS_GetPropertyStr(ctx, bootup, "length");
        JS_ToUint32(ctx, &blen, lv);
        JS_FreeValue(ctx, lv);
        for (uint32_t j = 0; j < blen; ++j) {
            JSValue bv = JS_GetPropertyUint32(ctx, bootup, j);
            if (JS_IsString(bv)) {
                const char *s = JS_ToCString(ctx, bv);
                if (s && s[0]) out.emplace_back(s);
                if (s) JS_FreeCString(ctx, s);
            }
            JS_FreeValue(ctx, bv);
        }
    }
    JS_FreeValue(ctx, bootup);
}

std::string stripTrailingSlashes(std::string p) {
    while (p.size() > 1 && p.back() == '/') p.pop_back();
    return p;
}

std::string locateUnpackedPkgDir(const std::string &appId, const std::string &hintDir, int slotBPref = -1) {
    struct stat st{};
    auto isDir = [&](const std::string &p) -> bool {
        return !p.empty() && stat(p.c_str(), &st) == 0 && S_ISDIR(st.st_mode);
    };
    auto hasAppEntry = [&](const std::string &d) -> bool {
        if (!isDir(d)) return false;
        if (stat((d + "/app.js.bin").c_str(), &st) == 0 ||
            stat((d + "/app.js").c_str(), &st) == 0) {
            return true;
        }
        if (stat((d + "/manifest.json").c_str(), &st) == 0) {
            AppOpenFalconManifest ofm = parseAppOpenFalconManifest(d);
            if (!ofm.entry.empty()) {
                return stat((d + "/" + ofm.entry).c_str(), &st) == 0 ||
                       stat((d + "/" + ofm.entry + ".bin").c_str(), &st) == 0;
            }
        }
        return false;
    };
    const char *const kSubOrderDefault[3] = {"", "/b", "/a"};
    const char *const kSubOrderB[3] = {"/b", "/a", ""};
    const char *const kSubOrderA[3] = {"/a", "/b", ""};
    const char *const *subOrder = (slotBPref == 1) ? kSubOrderB
                                : (slotBPref == 0) ? kSubOrderA
                                                   : kSubOrderDefault;

    std::string cleanHint = stripTrailingSlashes(hintDir);
    if (isDir(cleanHint)) {
        for (int si = 0; si < 3; ++si) {
            std::string cand = cleanHint + subOrder[si];
            if (hasAppEntry(cand)) return cand;
        }
    }
    if (!appId.empty()) {
        const auto &roots = activeDeviceProfile().storage.packageSearchRoots;
        if (!roots.empty()) {
            for (const auto &rawRoot : roots) {
                std::string root = stripTrailingSlashes(rawRoot);
                if (root.empty()) continue;
                std::string appBase = root + "/" + appId;
                if (!isDir(appBase)) continue;
                for (int si = 0; si < 3; ++si) {
                    std::string cand = appBase + subOrder[si];
                    if (hasAppEntry(cand)) return cand;
                }
            }
        } else {
            std::string appBase = std::string(kUserPkgRoot) + "/" + appId;
            if (isDir(appBase)) {
                for (int si = 0; si < 3; ++si) {
                    std::string cand = appBase + subOrder[si];
                    if (hasAppEntry(cand)) return cand;
                }
            }
        }
        std::string tmpDir = stripTrailingSlashes(activeDeviceProfile().storage.tempDir);
        if (!tmpDir.empty()) {
            std::string presetTmp = tmpDir + "/openfalcon-preset/" + appId;
            if (hasAppEntry(presetTmp)) return presetTmp;
        }
    }
    return {};
}

std::string resolvePreferredIcon(JSContext *ctx, JSValueConst propsObj,
                                 const std::string &pkgDir, const std::string &defaultIcon) {
    if (JS_IsObject(propsObj)) {
        JSValue icons = JS_GetPropertyStr(ctx, propsObj, "Icons");
        if (JS_IsObject(icons)) {
            const auto &prof = activeDeviceProfile();
            std::string activePlat = prof.platformId;
            JQuick::getEnv(activePlat);
            std::vector<std::string> candidates = {activePlat, prof.theme};
            for (const auto &fb : prof.iconFallbackKeys) {
                if (!fb.empty()) candidates.push_back(fb);
            }
            for (const auto &k : candidates) {
                if (k.empty()) continue;
                std::string cand = jsPropStr(ctx, icons, k.c_str());
                if (!cand.empty()) {
                    std::string full = (cand[0] == '/') ? cand : (pkgDir + "/" + cand);
                    struct stat st{};
                    if (stat(full.c_str(), &st) == 0) {
                        JS_FreeValue(ctx, icons);
                        return full;
                    }
                }
            }
        }
        JS_FreeValue(ctx, icons);
    }
    if (!defaultIcon.empty()) {
        std::string full = (defaultIcon[0] == '/') ? defaultIcon : (pkgDir + "/" + defaultIcon);
        struct stat st{};
        if (stat(full.c_str(), &st) == 0) return full;
    }
    for (const char *fb : {"icon.png", "app_icon.png", "assets/icons/pstore.png", "assets/icon.png"}) {
        std::string full = pkgDir + "/" + fb;
        struct stat st{};
        if (stat(full.c_str(), &st) == 0) return full;
    }
    return {};
}

std::string ensureTrailingSlash(std::string p) {
    if (!p.empty() && p.back() != '/') p.push_back('/');
    return p;
}

std::set<std::string> loadSystemPresetAppIds(JSContext *ctx) {
    std::set<std::string> ids;
    if (!ctx) return ids;
    const char *const kPresetFiles[] = {
        "/etc/miniapp/resources/local_packages.json",
        "/oem/YoudaoDictPen/output/resources/local_packages.json",
    };
    for (const char *path : kPresetFiles) {
        std::string txt = readFileText(path);
        if (txt.empty()) continue;
        JSValue root = JS_ParseJSON(ctx, txt.c_str(), txt.size(), path);
        if (JS_IsObject(root)) {
            JSValue arr = JS_GetPropertyStr(ctx, root, "PackageList");
            if (!JS_IsArray(ctx, arr)) {
                JS_FreeValue(ctx, arr);
                arr = JS_GetPropertyStr(ctx, root, "packages");
            }
            if (JS_IsArray(ctx, arr)) {
                uint32_t len = 0;
                JSValue lv = JS_GetPropertyStr(ctx, arr, "length");
                JS_ToUint32(ctx, &len, lv);
                JS_FreeValue(ctx, lv);
                for (uint32_t i = 0; i < len; ++i) {
                    JSValue item = JS_GetPropertyUint32(ctx, arr, i);
                    std::string id = jsPropStr(ctx, item, "id");
                    if (id.empty()) id = jsPropStr(ctx, item, "appid");
                    bool sysApp = true;
                    JSValue sa = JS_GetPropertyStr(ctx, item, "SystemApp");
                    if (JS_IsBool(sa)) sysApp = (JS_ToBool(ctx, sa) != 0);
                    JS_FreeValue(ctx, sa);
                    if (!id.empty() && sysApp) ids.insert(id);
                    JS_FreeValue(ctx, item);
                }
            }
            JS_FreeValue(ctx, arr);
        }
        JS_FreeValue(ctx, root);
    }
    return ids;
}

bool getJsonBoolOrDefault(JSContext *ctx, JSValueConst obj, const char *key, bool defVal, bool *outHasKey = nullptr) {
    if (!JS_IsObject(obj)) {
        if (outHasKey) *outHasKey = false;
        return defVal;
    }
    JSValue v = JS_GetPropertyStr(ctx, obj, key);
    bool res = defVal;
    bool has = false;
    if (JS_IsBool(v)) {
        res = (JS_ToBool(ctx, v) != 0);
        has = true;
    } else if (JS_IsNumber(v)) {
        int32_t iv = 0;
        if (JS_ToInt32(ctx, &iv, v) == 0) {
            res = (iv != 0);
            has = true;
        }
    }
    JS_FreeValue(ctx, v);
    if (outHasKey) *outHasKey = has;
    return res;
}

int32_t getJsonInt32OrDefault(JSContext *ctx, JSValueConst obj, const char *key, int32_t defVal, bool *outHasKey = nullptr) {
    if (!JS_IsObject(obj)) {
        if (outHasKey) *outHasKey = false;
        return defVal;
    }
    JSValue v = JS_GetPropertyStr(ctx, obj, key);
    int32_t res = defVal;
    bool has = false;
    if (JS_IsNumber(v) && JS_ToInt32(ctx, &res, v) == 0) {
        has = true;
    }
    JS_FreeValue(ctx, v);
    if (outHasKey) *outHasKey = has;
    return res;
}

std::string jsValueToCompactJson(JSContext *ctx, JSValueConst v) {
    if (!ctx || JS_IsUndefined(v) || JS_IsNull(v)) return {};
    JSValue j = JS_JSONStringify(ctx, v, JS_UNDEFINED, JS_UNDEFINED);
    std::string out;
    if (JS_IsString(j)) {
        const char *cs = JS_ToCString(ctx, j);
        if (cs) {
            out = cs;
            JS_FreeCString(ctx, cs);
        }
    } else if (JS_IsException(j)) {
        JS_FreeValue(ctx, JS_GetException(ctx));
    }
    JS_FreeValue(ctx, j);
    return out;
}

} // namespace

PackageManager::PackageManager() = default;
PackageManager::~PackageManager() = default;

void PackageManager::invalidateCache() {
    std::lock_guard<std::recursive_mutex> lk(mMutex);
    mCacheValid = false;
}

std::string PackageManager::registryFilePath() const {
    const auto &prof = activeDeviceProfile();
    for (auto it = prof.storage.packageRegistryFiles.rbegin(); it != prof.storage.packageRegistryFiles.rend(); ++it) {
        if (it->empty()) continue;
        if (it->rfind("/etc/", 0) == 0 || it->rfind("/oem/", 0) == 0) continue;
        struct stat st{};
        if (stat(it->c_str(), &st) == 0) return *it;
    }
    return kUserPackagesJson;
}

bool PackageManager::reload(JSContext *parseCtx) {
    std::lock_guard<std::recursive_mutex> lk(mMutex);
    mCacheValid = false;
    ensureDirectoriesAndRegistry(parseCtx);
    (void)listInstalledApps(parseCtx, true);
    return true;
}

bool PackageManager::reloadIfChanged(JSContext *parseCtx) {
    std::lock_guard<std::recursive_mutex> lk(mMutex);
    std::string fp = computeRegistryFingerprint();
    if (mCacheValid && fp == mCacheFingerprint) {
        return false;
    }
    return reload(parseCtx);
}

std::string PackageManager::computeRegistryFingerprint() const {
    std::string fp;
    fp.reserve(256);
    auto appendStat = [&](const std::string &p) {
        if (p.empty()) return;
        struct stat st{};
        if (stat(p.c_str(), &st) == 0) {
            char buf[96];
            snprintf(buf, sizeof(buf), ":%lld:%ld:%lld;",
                     static_cast<long long>(st.st_mtime),
                     static_cast<long>(st.st_mtim.tv_nsec),
                     static_cast<long long>(st.st_size));
            fp += p;
            fp += buf;
        } else {
            fp += p;
            fp += ":missing;";
        }
    };
    const auto &prof = activeDeviceProfile();
    fp += prof.platformId;
    fp.push_back('|');
    if (!prof.storage.packageRegistryFiles.empty()) {
        for (const auto &path : prof.storage.packageRegistryFiles) {
            appendStat(path);
        }
    } else {
        appendStat(kSysPackagesJson);
        appendStat(kUserPackagesJson);
    }
    if (!mReadOnlyStockMode) {
        appendStat(kUserPkgRoot);
    }
    return fp;
}

bool PackageManager::extractZipArchive(const std::string &zipPath, const std::string &destDir, std::string &outErr) {
    FILE *fp = fopen(zipPath.c_str(), "rb");
    if (!fp) {
        outErr = "Cannot open archive: " + zipPath;
        return false;
    }
    fseek(fp, 0, SEEK_END);
    long fileSize = ftell(fp);
    fseek(fp, 0, SEEK_SET);
    if (fileSize < 22 || fileSize > 256L * 1024L * 1024L) {
        fclose(fp);
        outErr = "Invalid archive size";
        return false;
    }

    std::vector<uint8_t> data(static_cast<size_t>(fileSize));
    if (fread(data.data(), 1, data.size(), fp) != data.size()) {
        fclose(fp);
        outErr = "Failed reading archive";
        return false;
    }
    fclose(fp);

    // Locate End of Central Directory (0x06054b50)
    long eocdPos = -1;
    long minSearch = std::max(0L, fileSize - 65558L);
    for (long p = fileSize - 22; p >= minSearch; --p) {
        if (rdLe32(&data[p]) == 0x06054b50u) {
            eocdPos = p;
            break;
        }
    }
    if (eocdPos < 0) {
        outErr = "Not a valid ZIP/.amr archive (missing EOCD)";
        return false;
    }

    uint16_t totalEntries = rdLe16(&data[eocdPos + 10]);
    uint32_t cdSize = rdLe32(&data[eocdPos + 12]);
    uint32_t cdOffset = rdLe32(&data[eocdPos + 16]);
    if (cdOffset > data.size() || cdSize > data.size() - cdOffset) {
        outErr = "Corrupt ZIP central directory";
        return false;
    }

    mkdirp(destDir);
    size_t pos = cdOffset;
    for (uint16_t i = 0; i < totalEntries && data.size() >= 46 && pos <= data.size() - 46; ++i) {
        if (rdLe32(&data[pos]) != 0x02014b50u) {
            outErr = "Corrupt central directory entry";
            return false;
        }
        uint16_t method = rdLe16(&data[pos + 10]);
        uint32_t compSize = rdLe32(&data[pos + 20]);
        uint32_t uncompSize = rdLe32(&data[pos + 24]);
        uint16_t nameLen = rdLe16(&data[pos + 28]);
        uint16_t extraLen = rdLe16(&data[pos + 30]);
        uint16_t commentLen = rdLe16(&data[pos + 32]);
        uint32_t localHdrOff = rdLe32(&data[pos + 42]);

        const size_t entryMetaLen = static_cast<size_t>(nameLen) +
                                    static_cast<size_t>(extraLen) +
                                    static_cast<size_t>(commentLen);
        if (entryMetaLen > data.size() - 46 - pos) break;
        std::string entryName(reinterpret_cast<const char *>(&data[pos + 46]), nameLen);
        pos += 46 + entryMetaLen;

        while (!entryName.empty() && entryName[0] == '/') entryName.erase(0, 1);
        if (entryName.empty() || !isSafeRelativePath(entryName)) continue;

        std::string outPath = destDir + "/" + entryName;
        if (entryName.back() == '/') {
            mkdirp(outPath);
            continue;
        }

        size_t slash = outPath.rfind('/');
        if (slash != std::string::npos) mkdirp(outPath.substr(0, slash));

        if (data.size() < 30 || localHdrOff > data.size() - 30 ||
            rdLe32(&data[localHdrOff]) != 0x04034b50u) {
            outErr = "Corrupt local file header for " + entryName;
            return false;
        }
        uint16_t lfNameLen = rdLe16(&data[localHdrOff + 26]);
        uint16_t lfExtraLen = rdLe16(&data[localHdrOff + 28]);
        const size_t lfVarLen = static_cast<size_t>(lfNameLen) + static_cast<size_t>(lfExtraLen);
        if (lfVarLen > data.size() - 30 - localHdrOff) {
            outErr = "Corrupt local file header lengths for " + entryName;
            return false;
        }
        const size_t payloadOff = static_cast<size_t>(localHdrOff) + 30 + lfVarLen;
        if (compSize > data.size() - payloadOff) {
            outErr = "Truncated entry data for " + entryName;
            return false;
        }
        if (uncompSize > 256u * 1024u * 1024u) {
            outErr = "Entry too large: " + entryName;
            return false;
        }

        std::vector<uint8_t> outBuf(uncompSize);
        if (method == 0) {
            if (compSize != uncompSize) {
                outErr = "Stored size mismatch in " + entryName;
                return false;
            }
            if (uncompSize > 0) memcpy(outBuf.data(), &data[payloadOff], uncompSize);
        } else if (method == 8) {
            z_stream strm{};
            if (inflateInit2(&strm, -MAX_WBITS) != Z_OK) {
                outErr = "zlib init failed";
                return false;
            }
            strm.next_in = const_cast<Bytef *>(&data[payloadOff]);
            strm.avail_in = compSize;
            strm.next_out = outBuf.data();
            strm.avail_out = uncompSize;
            int zrc = inflate(&strm, Z_FINISH);
            inflateEnd(&strm);
            if (zrc != Z_STREAM_END && !(uncompSize == 0 && zrc == Z_OK)) {
                outErr = "zlib inflate failed on " + entryName;
                return false;
            }
        } else {
            outErr = "Unsupported ZIP compression method " + std::to_string(method);
            return false;
        }

        FILE *ofp = fopen(outPath.c_str(), "wb");
        if (!ofp) {
            outErr = "Cannot write file " + outPath;
            return false;
        }
        if (!outBuf.empty()) fwrite(outBuf.data(), 1, outBuf.size(), ofp);
        fclose(ofp);

        if (entryName.size() > 3 && entryName.substr(entryName.size() - 3) == ".so") {
            chmod(outPath.c_str(), 0755);
        }
    }
    return true;
}

bool PackageManager::readManifestFile(JSContext *ctx, const std::string &pkgDir, MiniAppInfo &outInfo) {
    std::string txt = readFileText(pkgDir + "/manifest.json");
    if (txt.empty() || !ctx) return false;
    JSValue m = JS_ParseJSON(ctx, txt.c_str(), txt.size(), "manifest.json");
    if (!JS_IsObject(m)) {
        JS_FreeValue(ctx, m);
        return false;
    }
    outInfo.appid = jsPropStr(ctx, m, "appid");
    outInfo.appName = jsPropStr(ctx, m, "appName", outInfo.appid);
    outInfo.version = jsPropStr(ctx, m, "version", "1.0.0");
    outInfo.pkgDir = pkgDir;
    std::string rawIcon = jsPropStr(ctx, m, "icon", "icon.png");

    JSValue props = JS_GetPropertyStr(ctx, m, "props");
    outInfo.showOnDesktop = evaluateDesktopVisibility(ctx, props);
    outInfo.iconPath = resolvePreferredIcon(ctx, props, pkgDir, rawIcon);
    extractBootupAliases(ctx, props, outInfo.bootupAliases);
    if (JS_IsObject(props)) {
        JSValue su = JS_GetPropertyStr(ctx, props, "supportUnInstall");
        if (JS_IsBool(su)) outInfo.supportUninstall = JS_ToBool(ctx, su) != 0;
        JS_FreeValue(ctx, su);
    }
    JS_FreeValue(ctx, props);
    JS_FreeValue(ctx, m);
    return !outInfo.appid.empty();
}

void PackageManager::ensureDirectoriesAndRegistry(JSContext *parseCtx) {
    std::lock_guard<std::recursive_mutex> lk(mMutex);
    const auto &prof = activeDeviceProfile();
    if (!mReadOnlyStockMode) {
        mkdirp(kUserPkgRoot);
        mkdirp(kUserDataRoot);
        mkdirp("/userdisk/pstore");
        mkdirp("/userdisk/loli/datas");
        mkdirp("/userdata/cfg");
        mkdirp("/userdata/pstore");
        mkdirp("/userdata/applog");
        mkdirp("/etc/miniapp/resources");
        ensureSysConfigFile(prof.fallbackSn, prof.fallbackSku, prof.hal.backlightDefault);

        struct stat st{};
        if (stat(kSysCfgJson, &st) != 0) {
            char cfgBuf[512];
            snprintf(cfgBuf, sizeof(cfgBuf),
                     "{\n"
                     "  \"width\": %d,\n"
                     "  \"height\": %d,\n"
                     "  \"screen\": { \"width\": %d, \"height\": %d, \"xoffset\": %d, \"yoffset\": %d },\n"
                     "  \"platform\": \"%s\"\n"
                     "}\n",
                     prof.screenWidth, prof.screenHeight,
                     prof.screenWidth, prof.screenHeight, prof.xOffset, prof.yOffset,
                     prof.platformId.c_str());
            writeFileAtomic(kSysCfgJson, cfgBuf);
        }
        if (stat(kSysPackagesJson, &st) != 0) {
            writeFileAtomic(kSysPackagesJson, "{\n  \"packages\": []\n}\n");
        }
    }

    if (!parseCtx) return;

    const std::string targetRegPath = registryFilePath();
    std::string regTxt = readFileText(targetRegPath);
    if (mReadOnlyStockMode && regTxt.empty()) {
        // On Youdao Stock OS, never fabricate a new packages.json if stock didn't have one.
        return;
    }

    // Synchronize packages.json with any unpacked directories in /userdisk/miniapp/data/mini_app/pkg/
    // and normalize stock/OpenFalcon entries (name, installPath trailing '/', b, category, 0x4000 flag)
    // while preserving user props (e.g. PStore addDesktop toggles).
    JSValue rootObj = regTxt.empty() ? JS_UNDEFINED : JS_ParseJSON(parseCtx, regTxt.c_str(), regTxt.size(), "packages.json");
    if (!JS_IsObject(rootObj)) {
        if (mReadOnlyStockMode) {
            JS_FreeValue(parseCtx, rootObj);
            return;
        }
        JS_FreeValue(parseCtx, rootObj);
        rootObj = JS_NewObject(parseCtx);
    }
    JSValue pkgsArr = JS_GetPropertyStr(parseCtx, rootObj, "packages");
    if (!JS_IsArray(parseCtx, pkgsArr)) {
        JS_FreeValue(parseCtx, pkgsArr);
        if (mReadOnlyStockMode) {
            JS_FreeValue(parseCtx, rootObj);
            return;
        }
        pkgsArr = JS_NewArray(parseCtx);
        JS_SetPropertyStr(parseCtx, rootObj, "packages", JS_DupValue(parseCtx, pkgsArr));
    }

    const std::set<std::string> systemPresetIds = loadSystemPresetAppIds(parseCtx);
    std::map<std::string, uint32_t> existingIds;
    uint32_t arrLen = 0;
    JSValue lenVal = JS_GetPropertyStr(parseCtx, pkgsArr, "length");
    JS_ToUint32(parseCtx, &arrLen, lenVal);
    JS_FreeValue(parseCtx, lenVal);

    bool modified = (regTxt.empty());

    auto computeNormalizedFlag = [&](const std::string &id, int32_t curFlag, bool hasFlag, JSValueConst propsObj) -> int32_t {
        bool supportUninstIsFalse = false;
        if (JS_IsObject(propsObj)) {
            bool hasSu = false;
            bool su = getJsonBoolOrDefault(parseCtx, propsObj, "supportUnInstall", true, &hasSu);
            if (hasSu && !su) supportUninstIsFalse = true;
        }
        bool isSystem = (systemPresetIds.count(id) > 0) || ((curFlag & 0x3) != 0) || supportUninstIsFalse;
        if (!isSystem && (curFlag & 0x4000) == 0) {
            return curFlag | 0x4000;
        }
        (void)hasFlag;
        return curFlag;
    };

    for (uint32_t i = 0; i < arrLen; ++i) {
        JSValue item = JS_GetPropertyUint32(parseCtx, pkgsArr, i);
        if (!JS_IsObject(item)) {
            JS_FreeValue(parseCtx, item);
            continue;
        }
        std::string id = jsPropStr(parseCtx, item, "appid");
        if (id.empty()) id = jsPropStr(parseCtx, item, "id");
        if (!id.empty()) existingIds[id] = i;

        std::string name = jsPropStr(parseCtx, item, "name");
        std::string altName = jsPropStr(parseCtx, item, "appName");
        std::string installPath = jsPropStr(parseCtx, item, "installPath");
        std::string altPath = jsPropStr(parseCtx, item, "path");

        std::string resolvedPath = installPath.empty() ? altPath : installPath;
        bool hasB = false;
        bool bVal = getJsonBoolOrDefault(parseCtx, item, "b", false, &hasB);
        if (!hasB && resolvedPath.size() >= 2) {
            std::string cleanP = stripTrailingSlashes(resolvedPath);
            if (cleanP.size() >= 2 && cleanP.compare(cleanP.size() - 2, 2, "/b") == 0) bVal = true;
        }
        if (resolvedPath.empty() && !id.empty()) {
            resolvedPath = locateUnpackedPkgDir(id, "", hasB ? (bVal ? 1 : 0) : -1);
        }
        std::string normInstallPath = resolvedPath.empty() ? std::string() : ensureTrailingSlash(resolvedPath);

        JSValue propsVal = JS_GetPropertyStr(parseCtx, item, "props");
        std::string manifestDir = resolvedPath.empty() ? std::string() : stripTrailingSlashes(resolvedPath);
        if ((name.empty() && altName.empty()) || jsPropStr(parseCtx, item, "icon").empty() ||
            jsPropStr(parseCtx, item, "version").empty()) {
            if (!manifestDir.empty()) {
                std::string mfTxt = readFileText(manifestDir + "/manifest.json");
                if (!mfTxt.empty()) {
                    JSValue mf = JS_ParseJSON(parseCtx, mfTxt.c_str(), mfTxt.size(), "manifest.json");
                    if (JS_IsObject(mf)) {
                        if (name.empty() && altName.empty()) {
                            altName = jsPropStr(parseCtx, mf, "appName", id);
                        }
                        if (jsPropStr(parseCtx, item, "icon").empty()) {
                            std::string mIcon = jsPropStr(parseCtx, mf, "icon");
                            if (!mIcon.empty()) {
                                JS_SetPropertyStr(parseCtx, item, "icon", JS_NewString(parseCtx, mIcon.c_str()));
                                modified = true;
                            }
                        }
                        if (jsPropStr(parseCtx, item, "version").empty()) {
                            std::string mVer = jsPropStr(parseCtx, mf, "version", "1.0.0");
                            JS_SetPropertyStr(parseCtx, item, "version", JS_NewString(parseCtx, mVer.c_str()));
                            modified = true;
                        }
                    }
                    JS_FreeValue(parseCtx, mf);
                }
            }
        }

        if (name.empty()) {
            std::string chosenName = !altName.empty() ? altName : id;
            if (!chosenName.empty()) {
                JS_SetPropertyStr(parseCtx, item, "name", JS_NewString(parseCtx, chosenName.c_str()));
                modified = true;
            }
        }
        if (!altName.empty()) {
            JSAtom anAtom = JS_NewAtom(parseCtx, "appName");
            JS_DeleteProperty(parseCtx, item, anAtom, 0);
            JS_FreeAtom(parseCtx, anAtom);
            modified = true;
        }
        if (!normInstallPath.empty() && installPath != normInstallPath) {
            JS_SetPropertyStr(parseCtx, item, "installPath", JS_NewString(parseCtx, normInstallPath.c_str()));
            modified = true;
        }
        if (!altPath.empty()) {
            JSAtom pAtom = JS_NewAtom(parseCtx, "path");
            JS_DeleteProperty(parseCtx, item, pAtom, 0);
            JS_FreeAtom(parseCtx, pAtom);
            modified = true;
        }
        if (!hasB) {
            JS_SetPropertyStr(parseCtx, item, "b", JS_NewBool(parseCtx, bVal ? 1 : 0));
            modified = true;
        }
        JSValue catVal = JS_GetPropertyStr(parseCtx, item, "category");
        if (!JS_IsString(catVal)) {
            JS_SetPropertyStr(parseCtx, item, "category", JS_NewString(parseCtx, ""));
            modified = true;
        }
        JS_FreeValue(parseCtx, catVal);

        bool hasFlag = false;
        int32_t curFlag = getJsonInt32OrDefault(parseCtx, item, "flag", 0, &hasFlag);
        int32_t newFlag = computeNormalizedFlag(id, curFlag, hasFlag, propsVal);
        if (!hasFlag || newFlag != curFlag) {
            JS_SetPropertyStr(parseCtx, item, "flag", JS_NewInt32(parseCtx, newFlag));
            modified = true;
        }

        JS_FreeValue(parseCtx, propsVal);
        JS_FreeValue(parseCtx, item);
    }

    std::string pkgRoot = kUserPkgRoot;
    if (size_t sl = targetRegPath.rfind('/'); sl != std::string::npos) {
        pkgRoot = targetRegPath.substr(0, sl);
    }
    DIR *d = opendir(pkgRoot.c_str());
    if (d) {
        struct dirent *ent;
        while ((ent = readdir(d)) != nullptr) {
            if (ent->d_name[0] == '.') continue;
            std::string subDir = pkgRoot + "/" + ent->d_name;
            std::string mfDir = locateUnpackedPkgDir(ent->d_name, subDir, -1);
            if (mfDir.empty()) mfDir = subDir;
            std::string mfTxt = readFileText(mfDir + "/manifest.json");
            if (mfTxt.empty()) continue;

            JSValue mf = JS_ParseJSON(parseCtx, mfTxt.c_str(), mfTxt.size(), "manifest.json");
            if (!JS_IsObject(mf)) {
                JS_FreeValue(parseCtx, mf);
                continue;
            }
            std::string id = jsPropStr(parseCtx, mf, "appid");
            if (!id.empty() && !existingIds.count(id)) {
                bool isB = (mfDir.size() >= 2 && mfDir.compare(mfDir.size() - 2, 2, "/b") == 0);
                JSValue props = JS_GetPropertyStr(parseCtx, mf, "props");
                int32_t flag = computeNormalizedFlag(id, 0, false, props);
                if (systemPresetIds.count(id) > 0 && (flag & 0x3) == 0) flag = 3;

                JSValue entry = JS_NewObject(parseCtx);
                JS_SetPropertyStr(parseCtx, entry, "appid", JS_NewString(parseCtx, id.c_str()));
                JS_SetPropertyStr(parseCtx, entry, "b", JS_NewBool(parseCtx, isB ? 1 : 0));
                JS_SetPropertyStr(parseCtx, entry, "category", JS_NewString(parseCtx, jsPropStr(parseCtx, mf, "category", "").c_str()));
                JS_SetPropertyStr(parseCtx, entry, "flag", JS_NewInt32(parseCtx, flag));
                JS_SetPropertyStr(parseCtx, entry, "icon", JS_NewString(parseCtx, jsPropStr(parseCtx, mf, "icon", "icon.png").c_str()));
                JS_SetPropertyStr(parseCtx, entry, "installPath", JS_NewString(parseCtx, ensureTrailingSlash(mfDir).c_str()));
                JS_SetPropertyStr(parseCtx, entry, "name", JS_NewString(parseCtx, jsPropStr(parseCtx, mf, "appName", id).c_str()));
                if (JS_IsObject(props)) {
                    JS_SetPropertyStr(parseCtx, entry, "props", props);
                } else {
                    JS_FreeValue(parseCtx, props);
                    JS_SetPropertyStr(parseCtx, entry, "props", JS_NULL);
                }
                JS_SetPropertyStr(parseCtx, entry, "version", JS_NewString(parseCtx, jsPropStr(parseCtx, mf, "version", "1.0.0").c_str()));
                JS_SetPropertyUint32(parseCtx, pkgsArr, arrLen++, entry);
                existingIds[id] = arrLen - 1;
                modified = true;
            }
            JS_FreeValue(parseCtx, mf);
        }
        closedir(d);
    }

    if (modified) {
        JSValue jsonStr = JS_JSONStringify(parseCtx, rootObj, JS_UNDEFINED, JS_NewInt32(parseCtx, 2));
        const char *cs = JS_ToCString(parseCtx, jsonStr);
        if (cs) {
            writeFileAtomic(targetRegPath, std::string(cs) + "\n");
            JS_FreeCString(parseCtx, cs);
        }
        JS_FreeValue(parseCtx, jsonStr);
    }

    JS_FreeValue(parseCtx, pkgsArr);
    JS_FreeValue(parseCtx, rootObj);
}

std::vector<MiniAppInfo> PackageManager::listInstalledApps(JSContext *parseCtx, bool includeHidden) {
    std::lock_guard<std::recursive_mutex> lk(mMutex);
    std::string preFp = computeRegistryFingerprint();
    if (mCacheValid && preFp == mCacheFingerprint) {
        if (includeHidden) return mCachedAllApps;
        std::vector<MiniAppInfo> visible;
        visible.reserve(mCachedAllApps.size());
        for (const auto &a : mCachedAllApps) {
            if (a.showOnDesktop) visible.push_back(a);
        }
        return visible;
    }

    ensureDirectoriesAndRegistry(parseCtx);
    std::vector<MiniAppInfo> result;
    if (!parseCtx) return result;

    std::map<std::string, MiniAppInfo> byId;

    auto scanRegistry = [&](const std::string &jsonPath, bool isSys) {
        std::string txt = readFileText(jsonPath);
        if (txt.empty()) return;
        JSValue root = JS_ParseJSON(parseCtx, txt.c_str(), txt.size(), jsonPath.c_str());
        JSValue arr = JS_UNDEFINED;
        if (JS_IsArray(parseCtx, root)) {
            arr = JS_DupValue(parseCtx, root);
        } else if (JS_IsObject(root)) {
            arr = JS_GetPropertyStr(parseCtx, root, "packages");
            if (!JS_IsArray(parseCtx, arr)) {
                JS_FreeValue(parseCtx, arr);
                arr = JS_GetPropertyStr(parseCtx, root, "PackageList");
            }
        }
        if (JS_IsArray(parseCtx, arr)) {
            uint32_t len = 0;
            JSValue lv = JS_GetPropertyStr(parseCtx, arr, "length");
            JS_ToUint32(parseCtx, &len, lv);
            JS_FreeValue(parseCtx, lv);

            for (uint32_t i = 0; i < len; ++i) {
                JSValue item = JS_GetPropertyUint32(parseCtx, arr, i);
                std::string id = jsPropStr(parseCtx, item, "appid");
                if (id.empty()) id = jsPropStr(parseCtx, item, "id");
                std::string rawPath = jsPropStr(parseCtx, item, "path");
                if (rawPath.empty()) rawPath = jsPropStr(parseCtx, item, "installPath");
                int slotBPref = -1;
                JSValue bVal = JS_GetPropertyStr(parseCtx, item, "b");
                if (JS_IsBool(bVal)) {
                    slotBPref = (JS_ToBool(parseCtx, bVal) != 0) ? 1 : 0;
                } else if (JS_IsNumber(bVal)) {
                    int32_t bi = 0;
                    if (JS_ToInt32(parseCtx, &bi, bVal) == 0) slotBPref = (bi != 0) ? 1 : 0;
                }
                JS_FreeValue(parseCtx, bVal);
                std::string pkgDir = locateUnpackedPkgDir(id, rawPath, slotBPref);
                if (id.empty() || pkgDir.empty()) {
                    JS_FreeValue(parseCtx, item);
                    continue;
                }

                std::string regName = jsPropStr(parseCtx, item, "name");
                if (regName.empty()) regName = jsPropStr(parseCtx, item, "appName");
                if (regName.empty()) regName = jsPropStr(parseCtx, item, "Name");
                std::string regVer = jsPropStr(parseCtx, item, "version");
                if (regVer.empty()) regVer = jsPropStr(parseCtx, item, "Version");
                std::string regCat = jsPropStr(parseCtx, item, "category");
                if (regCat.empty()) regCat = jsPropStr(parseCtx, item, "Category");
                int32_t regFlag = getJsonInt32OrDefault(parseCtx, item, "flag", 0);
                JSValue regProps = JS_GetPropertyStr(parseCtx, item, "props");

                MiniAppInfo info;
                const bool hasInlineMeta =
                    JS_IsObject(regProps) && !regName.empty() && !regVer.empty();
                if (hasInlineMeta) {
                    info.appid = id;
                    info.appName = regName;
                    info.version = regVer;
                    info.pkgDir = pkgDir;
                } else if (!readManifestFile(parseCtx, pkgDir, info)) {
                    info.appid = id;
                    info.pkgDir = pkgDir;
                }
                info.installPath = ensureTrailingSlash(pkgDir);
                info.flag = regFlag;
                info.isSystemPreset = isSys;
                if (!regName.empty()) info.appName = regName;
                if (!regVer.empty()) info.version = regVer;
                if (!regCat.empty()) info.category = regCat;

                // Registry props override manifest props (e.g. PStore desktop visibility & icon preferences!)
                if (JS_IsObject(regProps)) {
                    info.propsJson = jsValueToCompactJson(parseCtx, regProps);
                    info.showOnDesktop = evaluateDesktopVisibility(parseCtx, regProps);
                    if (info.showOnDesktop) {
                        std::string ovrIcon = resolvePreferredIcon(parseCtx, regProps, pkgDir, jsPropStr(parseCtx, item, "icon"));
                        if (!ovrIcon.empty()) info.iconPath = ovrIcon;
                    }
                    extractBootupAliases(parseCtx, regProps, info.bootupAliases);
                    JSValue su = JS_GetPropertyStr(parseCtx, regProps, "supportUnInstall");
                    if (JS_IsBool(su)) info.supportUninstall = JS_ToBool(parseCtx, su) != 0;
                    JS_FreeValue(parseCtx, su);
                }
                JS_FreeValue(parseCtx, regProps);

                info.isSystem = isSys;
                if (!info.appid.empty()) {
                    auto prevIt = byId.find(info.appid);
                    if (prevIt != byId.end()) {
                        if (info.category.empty() && !prevIt->second.category.empty()) {
                            info.category = prevIt->second.category;
                        }
                        if (prevIt->second.isSystemPreset) {
                            info.isSystemPreset = true;
                        }
                        if (info.flag == 0 && prevIt->second.flag != 0) {
                            info.flag = prevIt->second.flag;
                        }
                    }
                    byId[info.appid] = info;
                }
                JS_FreeValue(parseCtx, item);
            }
        }
        JS_FreeValue(parseCtx, arr);
        JS_FreeValue(parseCtx, root);
    };

    const auto &regFiles = activeDeviceProfile().storage.packageRegistryFiles;
    if (!regFiles.empty()) {
        for (const auto &path : regFiles) {
            if (path.empty()) continue;
            bool isSys = (path.rfind("/etc/", 0) == 0 || path.rfind("/oem/", 0) == 0);
            scanRegistry(path, isSys);
        }
    } else {
        scanRegistry(kSysPackagesJson, true);
        scanRegistry(kUserPackagesJson, false);
    }

    mCachedAllApps.clear();
    mCachedAllApps.reserve(byId.size());
    for (const auto &kv : byId) {
        mCachedAllApps.push_back(kv.second);
        if (includeHidden || kv.second.showOnDesktop) {
            result.push_back(kv.second);
        }
    }
    mCacheFingerprint = computeRegistryFingerprint();
    mCacheValid = true;
    return result;
}

bool PackageManager::findApp(JSContext *parseCtx, const std::string &appId, MiniAppInfo &outInfo) {
    std::lock_guard<std::recursive_mutex> lk(mMutex);
    auto all = listInstalledApps(parseCtx, true);
    for (const auto &a : all) {
        if (a.appid == appId) {
            outInfo = a;
            return true;
        }
    }
    for (const auto &a : all) {
        if (!a.category.empty() && a.category == appId) {
            outInfo = a;
            return true;
        }
        for (const auto &alias : a.bootupAliases) {
            if (alias == appId) {
                outInfo = a;
                return true;
            }
        }
    }
    // Direct fallback check in pkg root (supports both <appid> and stock <appid>/{b,a})
    std::string dir = locateUnpackedPkgDir(appId, "");
    if (!dir.empty() && readManifestFile(parseCtx, dir, outInfo)) {
        return true;
    }

    // On-demand fallback: if a preset .amr exists in presetPackageDirs (e.g. fresh wipe or Host simulation),
    // resolve category/alias from local_packages.json if needed and unpack once into tempDir/openfalcon-preset/<id>.
    const auto &prof = activeDeviceProfile();
    std::string targetId = appId;
    if (parseCtx) {
        for (const auto &regPath : prof.storage.packageRegistryFiles) {
            std::string txt = readFileText(regPath);
            if (txt.empty()) continue;
            JSValue root = JS_ParseJSON(parseCtx, txt.c_str(), txt.size(), regPath.c_str());
            JSValue arr = JS_IsObject(root) ? JS_GetPropertyStr(parseCtx, root, "PackageList") : JS_UNDEFINED;
            if (JS_IsArray(parseCtx, arr)) {
                uint32_t len = 0;
                JSValue lv = JS_GetPropertyStr(parseCtx, arr, "length");
                JS_ToUint32(parseCtx, &len, lv);
                JS_FreeValue(parseCtx, lv);
                for (uint32_t i = 0; i < len; ++i) {
                    JSValue item = JS_GetPropertyUint32(parseCtx, arr, i);
                    std::string id = jsPropStr(parseCtx, item, "id");
                    if (id.empty()) id = jsPropStr(parseCtx, item, "appid");
                    std::string cat = jsPropStr(parseCtx, item, "Category");
                    if (cat.empty()) cat = jsPropStr(parseCtx, item, "category");
                    JS_FreeValue(parseCtx, item);
                    if (!id.empty() && (id == appId || (!cat.empty() && cat == appId))) {
                        targetId = id;
                        break;
                    }
                }
            }
            JS_FreeValue(parseCtx, arr);
            JS_FreeValue(parseCtx, root);
            if (targetId != appId) break;
        }
    }
    if (!targetId.empty() && isSafeRelativePath(targetId)) {
        for (const auto &pdir : prof.storage.presetPackageDirs) {
            if (pdir.empty()) continue;
            std::string amrPath = stripTrailingSlashes(pdir) + "/" + targetId + ".amr";
            struct stat st{};
            if (stat(amrPath.c_str(), &st) == 0 && S_ISREG(st.st_mode)) {
                std::string tmpBase = stripTrailingSlashes(prof.storage.tempDir.empty() ? "/tmp" : prof.storage.tempDir);
                std::string unpackDest = tmpBase + "/openfalcon-preset/" + targetId;
                std::string err;
                if (extractZipArchive(amrPath, unpackDest, err) && readManifestFile(parseCtx, unpackDest, outInfo)) {
                    mCacheValid = false;
                    fprintf(stderr, "[OpenFalcon/Pkg] Unpacked preset archive %s -> %s\n",
                            amrPath.c_str(), unpackDest.c_str());
                    return true;
                }
            }
        }
    }
    return false;
}

std::string PackageManager::resolveAppIdAlias(JSContext *parseCtx, const std::string &idOrAlias) {
    if (idOrAlias.empty()) return {};
    MiniAppInfo info;
    if (findApp(parseCtx, idOrAlias, info) && !info.appid.empty()) {
        return info.appid;
    }
    return idOrAlias;
}

bool PackageManager::installAmr(JSContext *parseCtx, const std::string &amrPath,
                                std::string &outAppId, std::string &outErr) {
    std::lock_guard<std::recursive_mutex> lk(mMutex);
    if (!parseCtx) {
        outErr = "No JS parser context";
        return false;
    }
    static uint32_t sInstallSeq = 1;
    std::string stageDir = std::string(kUserPkgRoot) + "/.installing_" +
                           std::to_string(getpid()) + "_" + std::to_string(sInstallSeq++);
    rmrf(stageDir);
    if (!extractZipArchive(amrPath, stageDir, outErr)) {
        rmrf(stageDir);
        return false;
    }

    MiniAppInfo info;
    if (!readManifestFile(parseCtx, stageDir, info) || info.appid.empty()) {
        rmrf(stageDir);
        outErr = "Invalid or missing manifest.json in .amr package";
        return false;
    }
    if (info.appid[0] == '.' ||
        info.appid.find('/') != std::string::npos ||
        info.appid.find('\\') != std::string::npos ||
        info.appid.find("..") != std::string::npos) {
        rmrf(stageDir);
        outErr = "Invalid appid in manifest.json";
        return false;
    }
    outAppId = info.appid;

    std::string finalDir = std::string(kUserPkgRoot) + "/" + info.appid;
    std::string backupDir = finalDir + ".old";
    rmrf(backupDir);
    struct stat st{};
    if (stat(finalDir.c_str(), &st) == 0) {
        rename(finalDir.c_str(), backupDir.c_str());
    }
    if (rename(stageDir.c_str(), finalDir.c_str()) != 0) {
        if (stat(backupDir.c_str(), &st) == 0) rename(backupDir.c_str(), finalDir.c_str());
        rmrf(stageDir);
        outErr = "Failed moving extracted package into " + finalDir;
        return false;
    }
    rmrf(backupDir);
    mkdirp(std::string(kUserDataRoot) + "/" + info.appid);

    // Update /userdisk/miniapp/data/mini_app/pkg/packages.json
    ensureDirectoriesAndRegistry(parseCtx);
    const std::string targetRegPath = registryFilePath();
    std::string regTxt = readFileText(targetRegPath);
    JSValue root = regTxt.empty() ? JS_UNDEFINED : JS_ParseJSON(parseCtx, regTxt.c_str(), regTxt.size(), "packages.json");
    if (!JS_IsObject(root)) {
        JS_FreeValue(parseCtx, root);
        root = JS_NewObject(parseCtx);
    }
    JSValue arr = JS_GetPropertyStr(parseCtx, root, "packages");
    if (!JS_IsArray(parseCtx, arr)) {
        JS_FreeValue(parseCtx, arr);
        arr = JS_NewArray(parseCtx);
        JS_SetPropertyStr(parseCtx, root, "packages", JS_DupValue(parseCtx, arr));
    }

    std::string mfTxt = readFileText(finalDir + "/manifest.json");
    JSValue mf = JS_ParseJSON(parseCtx, mfTxt.c_str(), mfTxt.size(), "manifest.json");

    uint32_t len = 0;
    JSValue lv = JS_GetPropertyStr(parseCtx, arr, "length");
    JS_ToUint32(parseCtx, &len, lv);
    JS_FreeValue(parseCtx, lv);

    const std::set<std::string> systemPresetIds = loadSystemPresetAppIds(parseCtx);
    bool existingFound = false;
    bool existingB = false;
    std::string existingCategory;
    int32_t existingFlag = 0;
    JSValue existingAddDesktop = JS_UNDEFINED;
    for (uint32_t i = 0; i < len; ++i) {
        JSValue it = JS_GetPropertyUint32(parseCtx, arr, i);
        if (jsPropStr(parseCtx, it, "appid") == info.appid) {
            existingFound = true;
            existingB = getJsonBoolOrDefault(parseCtx, it, "b", false);
            existingCategory = jsPropStr(parseCtx, it, "category");
            existingFlag = getJsonInt32OrDefault(parseCtx, it, "flag", 0);
            JSValue oldProps = JS_GetPropertyStr(parseCtx, it, "props");
            if (JS_IsObject(oldProps)) {
                JSValue ad = JS_GetPropertyStr(parseCtx, oldProps, "addDesktop");
                if (JS_IsObject(ad) || JS_IsBool(ad)) {
                    existingAddDesktop = ad;
                } else {
                    JS_FreeValue(parseCtx, ad);
                }
            }
            JS_FreeValue(parseCtx, oldProps);
            JS_FreeValue(parseCtx, it);
            break;
        }
        JS_FreeValue(parseCtx, it);
    }

    std::string mfCat = jsPropStr(parseCtx, mf, "category", "");
    std::string finalCat = !mfCat.empty() ? mfCat : existingCategory;
    JSValue mfProps = JS_GetPropertyStr(parseCtx, mf, "props");
    bool isSystem = (systemPresetIds.count(info.appid) > 0) ||
                    (existingFound && (existingFlag & 0x3) != 0);
    if (!isSystem && JS_IsObject(mfProps)) {
        bool hasSu = false;
        bool su = getJsonBoolOrDefault(parseCtx, mfProps, "supportUnInstall", true, &hasSu);
        if (hasSu && !su) isSystem = true;
    }
    int32_t finalFlag = isSystem
        ? ((existingFound && existingFlag != 0) ? existingFlag : 3)
        : ((existingFlag & ~0x3) | 0x4000);

    JSValue finalProps = JS_UNDEFINED;
    if (JS_IsObject(mfProps)) {
        finalProps = mfProps;
    } else {
        JS_FreeValue(parseCtx, mfProps);
        finalProps = JS_NewObject(parseCtx);
    }
    if (!JS_IsUndefined(existingAddDesktop)) {
        JS_SetPropertyStr(parseCtx, finalProps, "addDesktop", existingAddDesktop);
    }

    JSValue newEntry = JS_NewObject(parseCtx);
    JS_SetPropertyStr(parseCtx, newEntry, "appid", JS_NewString(parseCtx, info.appid.c_str()));
    JS_SetPropertyStr(parseCtx, newEntry, "b", JS_NewBool(parseCtx, existingB ? 1 : 0));
    JS_SetPropertyStr(parseCtx, newEntry, "category", JS_NewString(parseCtx, finalCat.c_str()));
    JS_SetPropertyStr(parseCtx, newEntry, "flag", JS_NewInt32(parseCtx, finalFlag));
    JS_SetPropertyStr(parseCtx, newEntry, "icon", JS_NewString(parseCtx, jsPropStr(parseCtx, mf, "icon", "icon.png").c_str()));
    JS_SetPropertyStr(parseCtx, newEntry, "installPath", JS_NewString(parseCtx, ensureTrailingSlash(finalDir).c_str()));
    JS_SetPropertyStr(parseCtx, newEntry, "name", JS_NewString(parseCtx, info.appName.c_str()));
    JS_SetPropertyStr(parseCtx, newEntry, "props", finalProps);
    JS_SetPropertyStr(parseCtx, newEntry, "version", JS_NewString(parseCtx, info.version.c_str()));

    bool replaced = false;
    for (uint32_t i = 0; i < len; ++i) {
        JSValue it = JS_GetPropertyUint32(parseCtx, arr, i);
        if (jsPropStr(parseCtx, it, "appid") == info.appid) {
            JS_SetPropertyUint32(parseCtx, arr, i, JS_DupValue(parseCtx, newEntry));
            replaced = true;
            JS_FreeValue(parseCtx, it);
            break;
        }
        JS_FreeValue(parseCtx, it);
    }
    if (!replaced) {
        JS_SetPropertyUint32(parseCtx, arr, len, JS_DupValue(parseCtx, newEntry));
    }
    JS_FreeValue(parseCtx, newEntry);
    JS_FreeValue(parseCtx, mf);

    JSValue outJson = JS_JSONStringify(parseCtx, root, JS_UNDEFINED, JS_NewInt32(parseCtx, 2));
    const char *cs = JS_ToCString(parseCtx, outJson);
    if (cs) {
        writeFileAtomic(targetRegPath, std::string(cs) + "\n");
        JS_FreeCString(parseCtx, cs);
    }
    JS_FreeValue(parseCtx, outJson);
    JS_FreeValue(parseCtx, arr);
    JS_FreeValue(parseCtx, root);
    mCacheValid = false;
    sync();
    return true;
}

bool PackageManager::uninstallApp(JSContext *parseCtx, const std::string &appId, std::string &outErr) {
    std::lock_guard<std::recursive_mutex> lk(mMutex);
    if (appId.empty() || appId[0] == '.' ||
        appId.find('/') != std::string::npos ||
        appId.find('\\') != std::string::npos ||
        appId.find("..") != std::string::npos) {
        outErr = "Invalid appID";
        return false;
    }
    std::string pkgDir = std::string(kUserPkgRoot) + "/" + appId;
    rmrf(pkgDir);

    if (parseCtx) {
        std::string regTxt = readFileText(kUserPackagesJson);
        if (!regTxt.empty()) {
            JSValue root = JS_ParseJSON(parseCtx, regTxt.c_str(), regTxt.size(), "packages.json");
            if (JS_IsObject(root)) {
                JSValue arr = JS_GetPropertyStr(parseCtx, root, "packages");
                if (JS_IsArray(parseCtx, arr)) {
                    JSValue filtered = JS_NewArray(parseCtx);
                    uint32_t len = 0, outIdx = 0;
                    JSValue lv = JS_GetPropertyStr(parseCtx, arr, "length");
                    JS_ToUint32(parseCtx, &len, lv);
                    JS_FreeValue(parseCtx, lv);
                    for (uint32_t i = 0; i < len; ++i) {
                        JSValue it = JS_GetPropertyUint32(parseCtx, arr, i);
                        if (jsPropStr(parseCtx, it, "appid") != appId) {
                            JS_SetPropertyUint32(parseCtx, filtered, outIdx++, it);
                        } else {
                            JS_FreeValue(parseCtx, it);
                        }
                    }
                    JS_SetPropertyStr(parseCtx, root, "packages", filtered);
                    JSValue outJson = JS_JSONStringify(parseCtx, root, JS_UNDEFINED, JS_NewInt32(parseCtx, 2));
                    const char *cs = JS_ToCString(parseCtx, outJson);
                    if (cs) {
                        writeFileAtomic(kUserPackagesJson, std::string(cs) + "\n");
                        JS_FreeCString(parseCtx, cs);
                    }
                    JS_FreeValue(parseCtx, outJson);
                }
                JS_FreeValue(parseCtx, arr);
            }
            JS_FreeValue(parseCtx, root);
        }
    }
    mCacheValid = false;
    sync();
    return true;
}

// ControlSocketServer
ControlSocketServer::ControlSocketServer() = default;
ControlSocketServer::~ControlSocketServer() {
    stop();
}

bool ControlSocketServer::start(const std::string &socketPath, CommandHandler asyncHandler) {
    stop();
    mSocketPath = socketPath;
    size_t slash = socketPath.rfind('/');
    if (slash != std::string::npos) mkdirp(socketPath.substr(0, slash));
    unlink(socketPath.c_str());

    mListenFd = socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (mListenFd < 0) return false;

    struct sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    strncpy(addr.sun_path, socketPath.c_str(), sizeof(addr.sun_path) - 1);

    if (bind(mListenFd, reinterpret_cast<struct sockaddr *>(&addr), sizeof(addr)) != 0) {
        close(mListenFd);
        mListenFd = -1;
        return false;
    }
    chmod(socketPath.c_str(), 0666);
    if (listen(mListenFd, 16) != 0) {
        close(mListenFd);
        mListenFd = -1;
        return false;
    }

    if (asyncHandler) {
        if (pipe2(mWakePipe, O_NONBLOCK | O_CLOEXEC) != 0) {
            mWakePipe[0] = mWakePipe[1] = -1;
        }
        mHandler = std::move(asyncHandler);
        mRunning.store(true);
        mWorkerThread = std::thread([this]() {
            while (mRunning.load()) {
                struct pollfd pfds[2]{};
                nfds_t nfds = 0;
                if (mListenFd >= 0) {
                    pfds[nfds++] = pollfd{mListenFd, POLLIN, 0};
                }
                if (mWakePipe[0] >= 0) {
                    pfds[nfds++] = pollfd{mWakePipe[0], POLLIN, 0};
                }
                if (nfds == 0) break;
                int prc = poll(pfds, nfds, -1);
                if (prc <= 0) continue;
                if (!mRunning.load()) break;
                if (pfds[0].revents & POLLIN) {
                    acceptAndHandle(mHandler);
                }
                if (nfds > 1 && (pfds[1].revents & POLLIN)) {
                    char drain[32];
                    while (read(mWakePipe[0], drain, sizeof(drain)) > 0) {}
                }
            }
        });
    }
    return true;
}

void ControlSocketServer::stop() {
    mRunning.store(false);
    if (mWakePipe[1] >= 0) {
        char wake = 1;
        (void)write(mWakePipe[1], &wake, 1);
    }
    if (mWorkerThread.joinable()) {
        if (std::this_thread::get_id() == mWorkerThread.get_id()) {
            mWorkerThread.detach();
        } else {
            mWorkerThread.join();
        }
    }
    if (mWakePipe[0] >= 0) { close(mWakePipe[0]); mWakePipe[0] = -1; }
    if (mWakePipe[1] >= 0) { close(mWakePipe[1]); mWakePipe[1] = -1; }
    mHandler = nullptr;

    if (mListenFd >= 0) {
        close(mListenFd);
        mListenFd = -1;
    }
    if (!mSocketPath.empty()) {
        unlink(mSocketPath.c_str());
        mSocketPath.clear();
    }
}

void ControlSocketServer::acceptAndHandle(const CommandHandler &handler) {
    if (mListenFd < 0) return;
    for (;;) {
        int cfd = accept4(mListenFd, nullptr, nullptr, SOCK_CLOEXEC);
        if (cfd < 0) break;

        struct timeval tv{2, 0};
        setsockopt(cfd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
        setsockopt(cfd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

        std::string req;
        char buf[4096];
        size_t headerEnd = std::string::npos;
        size_t contentLen = 0;
        while (req.size() < 65536) {
            ssize_t n = recv(cfd, buf, sizeof(buf), 0);
            if (n <= 0) break;
            req.append(buf, static_cast<size_t>(n));
            if (headerEnd == std::string::npos) {
                headerEnd = req.find("\r\n\r\n");
                if (headerEnd != std::string::npos) {
                    std::string hdrs = req.substr(0, headerEnd);
                    for (char &c : hdrs) c = static_cast<char>(tolower(static_cast<unsigned char>(c)));
                    size_t clPos = hdrs.find("content-length:");
                    if (clPos != std::string::npos) {
                        contentLen = static_cast<size_t>(std::strtoul(hdrs.c_str() + clPos + 15, nullptr, 10));
                    }
                }
            }
            if (headerEnd != std::string::npos && req.size() >= headerEnd + 4 + contentLen) {
                break;
            }
        }

        std::string method = "GET";
        std::string path = "/";
        std::string body;
        size_t firstLineEnd = req.find("\r\n");
        if (firstLineEnd != std::string::npos) {
            std::string firstLine = req.substr(0, firstLineEnd);
            size_t sp1 = firstLine.find(' ');
            size_t sp2 = (sp1 != std::string::npos) ? firstLine.find(' ', sp1 + 1) : std::string::npos;
            if (sp1 != std::string::npos && sp2 != std::string::npos) {
                method = firstLine.substr(0, sp1);
                path = firstLine.substr(sp1 + 1, sp2 - sp1 - 1);
            }
        }
        if (headerEnd != std::string::npos) {
            body = req.substr(headerEnd + 4, contentLen);
        }

        std::string respJson = handler ? handler(method, path, body) : "{\"code\":-1,\"message\":\"no handler\"}";
        std::string httpResp =
            "HTTP/1.1 200 OK\r\n"
            "Content-Type: application/json; charset=utf-8\r\n"
            "Connection: close\r\n"
            "Content-Length: " + std::to_string(respJson.size()) + "\r\n\r\n" +
            respJson;
        (void)send(cfd, httpResp.data(), httpResp.size(), MSG_NOSIGNAL);
        close(cfd);
    }
}

} // namespace openfalcon
