// SPDX-License-Identifier: MIT
#if !defined(OF_DISPLAY_SHM_PROXY)

#include "app_plugin_inspector.h"
#include "elf_abi_probe.h"
#include "openfalcon/device_identity.h"
#include "openfalcon/sidecar_registry.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <mutex>
#include <set>
#include <string>
#include <sys/stat.h>
#include <unistd.h>
#include <unordered_map>
#include <vector>

namespace openfalcon::runtime_internal {

namespace {

bool fileContainsAnyTokenBounded(const std::string &path,
                                 const char *const *tokens,
                                 size_t tokenCount,
                                 bool requireElfExec,
                                 size_t maxScanBytes = 32ULL * 1024ULL * 1024ULL) {
    struct stat st{};
    if (::stat(path.c_str(), &st) != 0 || !S_ISREG(st.st_mode) || st.st_size < 16) {
        return false;
    }
    if (requireElfExec && ::access(path.c_str(), X_OK) != 0) {
        return false;
    }
    const size_t scanLimit = std::min<size_t>(static_cast<size_t>(st.st_size), maxScanBytes);
    int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) return false;

    size_t maxTokLen = 0;
    for (size_t i = 0; i < tokenCount; ++i) {
        maxTokLen = std::max(maxTokLen, std::strlen(tokens[i]));
    }
    const size_t overlap = (maxTokLen > 1) ? (maxTokLen - 1) : 0;
    static constexpr size_t kChunkSize = 64 * 1024;
    std::vector<char> buf(overlap + kChunkSize);
    size_t totalRead = 0;
    size_t carry = 0;
    bool firstChunk = true;
    bool matched = false;

    while (totalRead < scanLimit) {
        size_t toRead = std::min<size_t>(kChunkSize, scanLimit - totalRead);
        ssize_t n = ::read(fd, buf.data() + carry, toRead);
        if (n <= 0) break;
        if (firstChunk) {
            firstChunk = false;
            if (requireElfExec) {
                if (n < 4 || buf[0] != 0x7F || buf[1] != 'E' || buf[2] != 'L' || buf[3] != 'F') {
                    break;
                }
            }
        }
        const size_t avail = carry + static_cast<size_t>(n);
        for (size_t ti = 0; ti < tokenCount; ++ti) {
            const char *tok = tokens[ti];
            const size_t tlen = std::strlen(tok);
            if (tlen == 0 || tlen > avail) continue;
            // Search raw bytes (may contain NULs in ELF files)
            const char firstCh = tok[0];
            for (size_t pos = 0; pos + tlen <= avail; ++pos) {
                if (buf[pos] == firstCh && std::memcmp(buf.data() + pos, tok, tlen) == 0) {
                    matched = true;
                    break;
                }
            }
            if (matched) break;
        }
        if (matched) break;
        totalRead += static_cast<size_t>(n);
        if (overlap > 0 && avail >= overlap) {
            std::memmove(buf.data(), buf.data() + avail - overlap, overlap);
            carry = overlap;
        } else {
            carry = avail;
        }
    }
    ::close(fd);
    return matched;
}

bool scanExclusiveDrmTakeover(const std::string &workspaceDir,
                              const openfalcon::AppOpenFalconManifest &ofManifest) {
    if (workspaceDir.empty()) return false;
    if (ofManifest.hasPermission("drm.exclusive")) return true;
    for (const auto &cap : ofManifest.requiresCapabilities) {
        if (cap == "drm.exclusive" || cap == "display.exclusive") {
            return true;
        }
    }
    if ((::access((workspaceDir + "/assets/browser-runtime/browser-supervisor").c_str(), F_OK) == 0) ||
        (::access((workspaceDir + "/assets/browser-runtime/pen_browser").c_str(), F_OK) == 0) ||
        (::access((workspaceDir + "/assets/scp-web-host").c_str(), F_OK) == 0) ||
        (::access((workspaceDir + "/assets/bin/retro-wrap").c_str(), F_OK) == 0) ||
        (::access((workspaceDir + "/assets/bin/gbaplayer2").c_str(), F_OK) == 0)) {
        return true;
    }

    static const char *const kDrmTokens[] = {
        "drmModeSetCrtc",
        "drmModeAtomicCommit",
        "libweston-",
    };
    const std::string assetsDir = workspaceDir + "/assets";
    DIR *d0 = ::opendir(assetsDir.c_str());
    if (!d0) return false;
    bool hit = false;
    struct dirent *e0 = nullptr;
    while (!hit && (e0 = ::readdir(d0)) != nullptr) {
        if (e0->d_name[0] == '.') continue;
        std::string p0 = assetsDir + "/" + e0->d_name;
        struct stat s0{};
        if (::stat(p0.c_str(), &s0) != 0) continue;
        if (S_ISREG(s0.st_mode)) {
            if (fileContainsAnyTokenBounded(p0, kDrmTokens, 3, /*requireElfExec=*/true)) {
                hit = true;
            }
        } else if (S_ISDIR(s0.st_mode)) {
            if (DIR *d1 = ::opendir(p0.c_str())) {
                struct dirent *e1 = nullptr;
                while (!hit && (e1 = ::readdir(d1)) != nullptr) {
                    if (e1->d_name[0] == '.') continue;
                    if (fileContainsAnyTokenBounded(p0 + "/" + e1->d_name, kDrmTokens, 3, /*requireElfExec=*/true)) {
                        hit = true;
                    }
                }
                ::closedir(d1);
            }
        }
    }
    ::closedir(d0);
    return hit;
}

bool scanHostVhalVideoPlugin(const std::string &workspaceDir) {
    if (workspaceDir.empty()) return false;
    static const char *const kVideoTokens[] = {
        "VideoBridge",
        "shota_vsink",
        "gst_parse_launch",
    };
    for (const char *sub : {"", "/lib", "/libs", "/assets", "/assets/lib", "/plugins"}) {
        std::string d = workspaceDir + sub;
        DIR *dir = ::opendir(d.c_str());
        if (!dir) continue;
        struct dirent *ent = nullptr;
        while ((ent = ::readdir(dir)) != nullptr) {
            std::string nm(ent->d_name);
            if (nm.size() > 3 && nm.compare(nm.size() - 3, 3, ".so") == 0) {
                if (fileContainsAnyTokenBounded(d + "/" + nm, kVideoTokens, 3, /*requireElfExec=*/false,
                                                16ULL * 1024ULL * 1024ULL)) {
                    ::closedir(dir);
                    return true;
                }
            }
        }
        ::closedir(dir);
    }
    return false;
}

std::string subEngineKindName(SubEngineKind k) {
    switch (k) {
        case SubEngineKind::Compat32Uclibc: return "compat32-uclibc";
        case SubEngineKind::Compat32Glibc: return "compat32-glibc";
        case SubEngineKind::FlutterV1: return "flutter-v1";
        case SubEngineKind::StockFalcon: return "stock-falcon";
        case SubEngineKind::Compat64Glibc: return "compat64-glibc";
        case SubEngineKind::NativeGameV1: return "native-game-v1";
        case SubEngineKind::None:
        default: return "none";
    }
}

struct CachedBinaryEntry {
    AppBinaryProfile profile;
};

std::mutex g_cacheMu;
std::unordered_map<std::string, CachedBinaryEntry> g_profileCache;

bool readDirMtime(const std::string &dir, int64_t &outSec, int64_t &outNsec) {
    outSec = 0;
    outNsec = 0;
    if (dir.empty()) return false;
    struct stat st{};
    if (::stat(dir.c_str(), &st) != 0) return false;
#if defined(__APPLE__)
    outSec = static_cast<int64_t>(st.st_mtimespec.tv_sec);
    outNsec = static_cast<int64_t>(st.st_mtimespec.tv_nsec);
#else
    outSec = static_cast<int64_t>(st.st_mtim.tv_sec);
    outNsec = static_cast<int64_t>(st.st_mtim.tv_nsec);
#endif
    return true;
}

SubEngineCandidate detectSubEngineUncached(const std::string &workspaceDir,
                                           const openfalcon::AppOpenFalconManifest &ofManifest,
                                           const std::string &appNameForUi,
                                           const openfalcon::RuntimePlatformProfile &profile,
                                           int &outMaxGlibcMinor,
                                           int &outMaxGlibcxxPatch) {
    SubEngineCandidate cand;
    outMaxGlibcMinor = 0;
    outMaxGlibcxxPatch = 0;

    const std::string flutterDir = workspaceDir + "/of_flutter";
    const bool isFlutterApp =
        (ofManifest.runtime == "flutter-v1") ||
        (::access((flutterDir + "/libapp.so").c_str(), R_OK) == 0) ||
        (::access((flutterDir + "/libapp_x64.so").c_str(), R_OK) == 0);

    if (isFlutterApp) {
        cand.needed = true;
        cand.kind = SubEngineKind::FlutterV1;
        cand.libcKind = "flutter-v1";

        if (openfalcon::runtimeDeviceTier(profile) != "pro") {
            cand.guardTitle = "当前机型不支持此应用";
            cand.guardDetail = "「" + appNameForUi + "」基于 Flutter v1 构建，需要高配 64 位机型，无法在 " +
                               profile.shortModel + " 上运行";
            return cand;
        }

        const auto base = openfalcon::resolveBookwormCompatLoader(runtimeModuleDir(), executableDir());
        const std::string baseDir = base.baseDir.empty()
                                        ? openfalcon::resolveRegisteredAddonDir("compat-flutter-v1")
                                        : base.baseDir;
        if (baseDir.empty()) {
            cand.guardTitle = "缺少 Flutter 扩展引擎";
            cand.guardDetail = "「" + appNameForUi + "」需要 Flutter 引擎底座扩展包（可在 OpenFalcon Hub 安装 compat-flutter-v1）";
            return cand;
        }

        const bool needsMpv =
            std::find(ofManifest.requiresCapabilities.begin(),
                      ofManifest.requiresCapabilities.end(),
                      "addon.media.mpv.v1") != ofManifest.requiresCapabilities.end();
        if (needsMpv && !openfalcon::isMediaMpvV1AddonInstalled()) {
            cand.guardTitle = "缺少媒体扩展包";
            cand.guardDetail = "「" + appNameForUi + "」需要媒体扩展包 (media-mpv-v1)，请先安装";
            return cand;
        }

        std::string appAbiTxt = readTextFile(flutterDir + "/abi.json");
        std::string engAbiTxt = readTextFile(baseDir + "/engine-abi.json");
        if (!appAbiTxt.empty() && !engAbiTxt.empty()) {
            std::string appRev = jsonExtractFieldStr(appAbiTxt, "engineRevision");
            std::string engRev = jsonExtractFieldStr(engAbiTxt, "engineRevision");
            if (!appRev.empty() && !engRev.empty() && appRev != engRev) {
                cand.guardTitle = "Flutter 引擎版本不匹配";
                cand.guardDetail = "「" + appNameForUi + "」要求引擎 " + appRev.substr(0, 10) +
                                   "，当前已安装 " + engRev.substr(0, 10) + "，请更新应用或扩展引擎";
                return cand;
            }
        }

        cand.compatBaseDir = baseDir;
        cand.binPath = baseDir + "/bin/flutter_subengine";
        cand.libDir = baseDir + "/lib";
        cand.ldLinuxPath = base.ldLinuxPath;
        return cand;
    }

    const std::string gameDir = workspaceDir + "/of_game";
    const bool isNativeGame =
        (ofManifest.runtime == "native-game-v1") ||
        (::access((gameDir + "/bin").c_str(), F_OK) == 0);
    if (isNativeGame) {
        cand.needed = true;
        cand.kind = SubEngineKind::NativeGameV1;
        cand.libcKind = "native-game-v1";

        if (!openfalcon::hasRuntimeCapability("runtime.native_game.v1", false, profile)) {
            cand.guardTitle = "当前机型不支持此原生游戏";
            cand.guardDetail = "「" + appNameForUi + "」需要至少 256MB 内存机型（不支持 uClibc），无法在 " +
                               profile.shortModel + " 上运行";
            return cand;
        }

        std::string gameBin;
#if defined(__x86_64__)
        gameBin = gameDir + "/bin/game_x64";
#elif defined(__aarch64__)
        gameBin = gameDir + "/bin/game_arm64";
#elif defined(__arm__)
#if defined(__UCLIBC__)
        gameBin = gameDir + "/bin/game_arm32_uclibc";
#else
        gameBin = findFirstExisting({
            gameDir + "/bin/game_arm32",
            gameDir + "/bin/game_arm32_uclibc",
        });
#endif
#endif
        if (gameBin.empty() || ::access(gameBin.c_str(), F_OK) != 0) {
            cand.guardTitle = "缺少当前架构游戏二进制";
            cand.guardDetail = "「" + appNameForUi + "」未包含适配当前架构的原生游戏执行文件";
            return cand;
        }
        if (::access(gameBin.c_str(), X_OK) != 0) {
            (void)::chmod(gameBin.c_str(), 0755);
        }
        if (::access(gameBin.c_str(), X_OK) != 0) {
            cand.guardTitle = "游戏二进制不可执行";
            cand.guardDetail = "无法为「" + appNameForUi + "」授予执行权限";
            return cand;
        }

        cand.binPath = gameBin;
        cand.libDir = gameDir + "/lib";

#if defined(__aarch64__)
        const HostAbiCaps &caps = getHostAbiCaps();
        auto exceedsHostAbi = [&](const FailedPluginDiag &dg) -> bool {
            return (dg.maxGlibcMinor > caps.glibcMinor) ||
                   (dg.maxGlibcxxPatch > caps.glibcxxPatch) ||
                   (dg.maxCxxabiMinor > caps.cxxabiMinor);
        };
        bool needsCompatLoader = false;
        FailedPluginDiag binDiag = inspectFailedPluginElf(gameBin, "", "");
        outMaxGlibcMinor = std::max(outMaxGlibcMinor, binDiag.maxGlibcMinor);
        outMaxGlibcxxPatch = std::max(outMaxGlibcxxPatch, binDiag.maxGlibcxxPatch);
        if (exceedsHostAbi(binDiag)) {
            needsCompatLoader = true;
        } else if (DIR *gd = ::opendir(cand.libDir.c_str())) {
            struct dirent *ge = nullptr;
            while ((ge = ::readdir(gd)) != nullptr) {
                std::string fn = ge->d_name;
                if (fn.size() <= 3 || fn.find(".so") == std::string::npos) continue;
                std::string full = cand.libDir + "/" + fn;
                struct stat st{};
                if (::stat(full.c_str(), &st) != 0 || !S_ISREG(st.st_mode)) continue;
                FailedPluginDiag ldDiag = inspectFailedPluginElf(full, "", "");
                outMaxGlibcMinor = std::max(outMaxGlibcMinor, ldDiag.maxGlibcMinor);
                outMaxGlibcxxPatch = std::max(outMaxGlibcxxPatch, ldDiag.maxGlibcxxPatch);
                if (exceedsHostAbi(ldDiag)) {
                    needsCompatLoader = true;
                    break;
                }
            }
            ::closedir(gd);
        }
        if (needsCompatLoader) {
            const auto bw = openfalcon::resolveBookwormCompatLoader(runtimeModuleDir(), executableDir());
            if (!bw.valid) {
                cand.guardTitle = "缺少 64 位高版本运行库底座";
                cand.guardDetail = "「" + appNameForUi + "」需要 GLIBC_2." + std::to_string(outMaxGlibcMinor) +
                                   " / GLIBCXX_3.4." + std::to_string(outMaxGlibcxxPatch) +
                                   "，请在 OpenFalcon Hub 安装 64 位运行库底座扩展包（compat-flutter-v1）";
                cand.binPath.clear();
                return cand;
            }
            cand.compatBaseDir = bw.baseDir;
            cand.ldLinuxPath = bw.ldLinuxPath;
        }
#endif
        return cand;
    }

#if INTPTR_MAX == INT64_MAX
    std::string libsDir = workspaceDir + "/libs";
    DIR *d = ::opendir(libsDir.c_str());
    if (!d) return cand;

    bool hasElf64 = false;
    bool hasElf32Arm = false;
    bool hasUclibc = false;

    auto scanDir = [&](const std::string &dirPath) {
        DIR *sub = ::opendir(dirPath.c_str());
        if (!sub) return;
        struct dirent *ent = nullptr;
        while ((ent = ::readdir(sub)) != nullptr) {
            std::string fn = ent->d_name;
            if (fn.size() <= 3 || fn.find(".so") == std::string::npos) continue;
            std::string full = dirPath + "/" + fn;
            struct stat st{};
            if (::stat(full.c_str(), &st) != 0 || !S_ISREG(st.st_mode)) continue;
            FailedPluginDiag diag = inspectFailedPluginElf(full, "", "");
            outMaxGlibcMinor = std::max(outMaxGlibcMinor, diag.maxGlibcMinor);
            outMaxGlibcxxPatch = std::max(outMaxGlibcxxPatch, diag.maxGlibcxxPatch);
            if (diag.elfBits == 64) {
                hasElf64 = true;
            } else if (diag.elfBits == 32 && (diag.elfArch == "ARM" || diag.elfArch == "armv7")) {
                hasElf32Arm = true;
                if (diag.libcKind == "uClibc") hasUclibc = true;
            }
        }
        ::closedir(sub);
    };

    scanDir(libsDir);
    struct dirent *ent = nullptr;
    while ((ent = ::readdir(d)) != nullptr) {
        std::string dn = ent->d_name;
        if (dn == "." || dn == "..") continue;
        std::string subPath = libsDir + "/" + dn;
        struct stat st{};
        if (::stat(subPath.c_str(), &st) == 0 && S_ISDIR(st.st_mode)) {
            scanDir(subPath);
        }
    }
    ::closedir(d);

#if defined(__aarch64__)
    if (hasElf64) {
        std::vector<std::string> archSearchDirs;
        {
            std::string platStem = profile.platformId;
            if (platStem.size() > 9 && platStem.compare(platStem.size() - 9, 9, "_platform") == 0) {
                platStem.erase(platStem.size() - 9);
            }
            if (!platStem.empty()) archSearchDirs.push_back(libsDir + "/arm64-" + platStem);
        }
        archSearchDirs.push_back(libsDir + "/arm64");
        archSearchDirs.push_back(libsDir + "/arm64-v8a");
        if (DIR *ld2 = ::opendir(libsDir.c_str())) {
            std::vector<std::string> extraArmDirs;
            struct dirent *e2 = nullptr;
            while ((e2 = ::readdir(ld2)) != nullptr) {
                std::string dn = e2->d_name;
                if (dn.rfind("arm64-", 0) == 0 && dn != "arm64-v8a") {
                    std::string full = libsDir + "/" + dn;
                    if (std::find(archSearchDirs.begin(), archSearchDirs.end(), full) == archSearchDirs.end()) {
                        extraArmDirs.push_back(full);
                    }
                }
            }
            ::closedir(ld2);
            std::sort(extraArmDirs.begin(), extraArmDirs.end());
            archSearchDirs.insert(archSearchDirs.end(), extraArmDirs.begin(), extraArmDirs.end());
        }
        archSearchDirs.push_back(libsDir);

        std::set<std::string> seenNames;
        std::vector<std::pair<std::string, FailedPluginDiag>> jsapi64;
        std::unordered_map<std::string, FailedPluginDiag> helper64;
        for (const auto &dirPath : archSearchDirs) {
            DIR *sd = ::opendir(dirPath.c_str());
            if (!sd) continue;
            std::vector<std::string> entries;
            struct dirent *se = nullptr;
            while ((se = ::readdir(sd)) != nullptr) {
                std::string fn = se->d_name;
                if (fn.size() <= 3 || fn.find(".so") == std::string::npos) continue;
                entries.push_back(fn);
            }
            ::closedir(sd);
            std::sort(entries.begin(), entries.end());
            for (const auto &fn : entries) {
                if (!seenNames.insert(fn).second) continue;
                std::string full = dirPath + "/" + fn;
                struct stat st{};
                if (::stat(full.c_str(), &st) != 0 || !S_ISREG(st.st_mode)) continue;
                FailedPluginDiag diag = inspectFailedPluginElf(full, "", "");
                if (diag.elfBits != 64) continue;
                if (fn.rfind("libjsapi_", 0) == 0) {
                    jsapi64.emplace_back(fn, std::move(diag));
                } else {
                    helper64[fn] = std::move(diag);
                }
            }
        }

        const HostAbiCaps &caps = getHostAbiCaps();
        auto exceedsHostAbi = [&](const FailedPluginDiag &dg) -> bool {
            return (dg.maxGlibcMinor > caps.glibcMinor) ||
                   (dg.maxGlibcxxPatch > caps.glibcxxPatch) ||
                   (dg.maxCxxabiMinor > caps.cxxabiMinor);
        };
        std::string triggerPlugin;
        int reqGlibc = 0;
        int reqGlibcxx = 0;
        for (const auto &kv : jsapi64) {
            if (exceedsHostAbi(kv.second)) {
                triggerPlugin = kv.first;
                reqGlibc = kv.second.maxGlibcMinor;
                reqGlibcxx = kv.second.maxGlibcxxPatch;
                break;
            }
            for (const auto &dep : kv.second.dtNeeded) {
                auto hit = helper64.find(dep);
                if (hit != helper64.end() && exceedsHostAbi(hit->second)) {
                    triggerPlugin = kv.first + "->" + dep;
                    reqGlibc = hit->second.maxGlibcMinor;
                    reqGlibcxx = hit->second.maxGlibcxxPatch;
                    break;
                }
            }
            if (!triggerPlugin.empty()) break;
        }

        if (!triggerPlugin.empty()) {
            cand.needed = true;
            cand.kind = SubEngineKind::Compat64Glibc;
            cand.libcKind = "compat64-glibc236";

            const std::string modDir = runtimeModuleDir();
            const std::string exeDir = executableDir();
            std::string bin64 = openfalcon::resolveRuntimeWorkerBinary(
                "OPENFALCON_COMPAT64_GLIBC_BIN", "miniapp64", modDir, exeDir);
            const auto bw = openfalcon::resolveBookwormCompatLoader(modDir, exeDir);
            if (bin64.empty() || !bw.valid || ::access(bin64.c_str(), X_OK) != 0) {
                cand.guardTitle = "缺少 64 位高版本运行库底座";
                cand.guardDetail = "「" + appNameForUi + "」的原生插件（" + triggerPlugin +
                                   "）需要 GLIBC_2." + std::to_string(reqGlibc) +
                                   " / GLIBCXX_3.4." + std::to_string(reqGlibcxx) +
                                   "，请在 OpenFalcon Hub 更新或安装 64 位运行库底座扩展包（compat-flutter-v1）";
                cand.binPath.clear();
                return cand;
            }
            cand.binPath = bin64;
            cand.libDir = bw.libDir;
            cand.ldLinuxPath = bw.ldLinuxPath;
            cand.compatBaseDir = modDir + "/..";
            return cand;
        }
    }
#endif

    if (hasElf64 || !hasElf32Arm) {
        return cand;
    }

    cand.needed = true;
    cand.kind = hasUclibc ? SubEngineKind::Compat32Uclibc : SubEngineKind::Compat32Glibc;
    cand.libcKind = hasUclibc ? "uClibc" : "glibc";

    const char *addonId = hasUclibc ? "compat32-uclibc" : "compat32-glibc";
    const auto info = openfalcon::inspectRegisteredAddon(addonId, runtimeModuleDir(), executableDir());
    if (!info.installed || info.entryBin.empty() || ::access(info.entryBin.c_str(), X_OK) != 0) {
        cand.binPath.clear();
        return cand;
    }

    cand.binPath = info.entryBin;
    cand.compatBaseDir = info.dir;
    cand.libDir = info.dir + "/lib";
#endif
    return cand;
}

} // namespace

AppBinaryProfile inspectAppBinaryProfile(const std::string &workspaceDir,
                                         const openfalcon::AppOpenFalconManifest &ofManifest,
                                         const std::string &appNameForUi,
                                         const openfalcon::RuntimePlatformProfile &profile) {
    int64_t mtimeSec = 0;
    int64_t mtimeNsec = 0;
    const bool hasStat = readDirMtime(workspaceDir, mtimeSec, mtimeNsec);

    if (!workspaceDir.empty() && hasStat) {
        std::lock_guard<std::mutex> lk(g_cacheMu);
        auto it = g_profileCache.find(workspaceDir);
        if (it != g_profileCache.end() &&
            it->second.profile.dirMtimeSec == mtimeSec &&
            it->second.profile.dirMtimeNsec == mtimeNsec) {
            return it->second.profile;
        }
    }

    AppBinaryProfile prof;
    prof.workspaceDir = workspaceDir;
    prof.dirMtimeSec = mtimeSec;
    prof.dirMtimeNsec = mtimeNsec;
    prof.subEngine = detectSubEngineUncached(workspaceDir, ofManifest, appNameForUi, profile,
                                             prof.maxPluginGlibcMinor, prof.maxPluginGlibcxxPatch);
    prof.hasExclusiveDrmTakeover = scanExclusiveDrmTakeover(workspaceDir, ofManifest);
    prof.hasHostVhalVideoPlugin = scanHostVhalVideoPlugin(workspaceDir);

    if (!workspaceDir.empty() && hasStat) {
        std::lock_guard<std::mutex> lk(g_cacheMu);
        if (g_profileCache.size() >= 128) {
            g_profileCache.clear();
        }
        g_profileCache[workspaceDir] = CachedBinaryEntry{prof};
    }
    return prof;
}

void invalidateAppBinaryProfileCache(const std::string &workspaceDir) {
    std::lock_guard<std::mutex> lk(g_cacheMu);
    if (workspaceDir.empty()) {
        g_profileCache.clear();
    } else {
        g_profileCache.erase(workspaceDir);
    }
}

std::string exportAppPluginCacheDiagJson() {
    std::lock_guard<std::mutex> lk(g_cacheMu);
    std::string out = "[";
    bool first = true;
    for (const auto &kv : g_profileCache) {
        if (!first) out += ",";
        first = false;
        const auto &p = kv.second.profile;
        out += "{\"workspaceDir\":\"" + jsonEscapeStr(p.workspaceDir) + "\"" +
               ",\"subEngine\":\"" + subEngineKindName(p.subEngine.kind) + "\"" +
               ",\"hasExclusiveDrmTakeover\":" + (p.hasExclusiveDrmTakeover ? "true" : "false") +
               ",\"hasHostVhalVideoPlugin\":" + (p.hasHostVhalVideoPlugin ? "true" : "false") +
               ",\"maxGlibcMinor\":" + std::to_string(p.maxPluginGlibcMinor) +
               ",\"maxGlibcxxPatch\":" + std::to_string(p.maxPluginGlibcxxPatch) + "}";
    }
    out += "]";
    return out;
}

} // namespace openfalcon::runtime_internal

#endif // !defined(OF_DISPLAY_SHM_PROXY)
