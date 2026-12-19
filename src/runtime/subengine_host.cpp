// SPDX-License-Identifier: MIT
#if !defined(OF_DISPLAY_SHM_PROXY)

#include "subengine_host.h"
#include "crash_diagnostics.h"
#include "elf_abi_probe.h"
#include "openfalcon/device_identity.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <fstream>
#include <string>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

namespace openfalcon::runtime_internal {

std::string readSmallTextFile(const std::string &path) {
    std::ifstream ifs(path, std::ios::binary);
    if (!ifs.is_open()) return {};
    return std::string((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
}

SubEngineCandidate detectSubEngineForApp(const std::string &workspaceDir,
                                         const openfalcon::AppOpenFalconManifest &ofManifest,
                                         const std::string &appNameForUi,
                                         const openfalcon::RuntimePlatformProfile &profile) {
    SubEngineCandidate cand;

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

        std::string baseDir = openfalcon::resolveFlutterV1AddonDir();
        if (baseDir.empty()) {
            cand.guardTitle = "缺少 Flutter 扩展引擎";
            cand.guardDetail = "「" + appNameForUi + "」需要 Flutter 扩展引擎 v1（可在 OpenFalcon Hub 更新页安装 compat-flutter-v1）";
            return cand;
        }

        const bool needsMpv =
            std::find(ofManifest.requiresCapabilities.begin(),
                      ofManifest.requiresCapabilities.end(),
                      "addon.media.mpv.v1") != ofManifest.requiresCapabilities.end();
        if (needsMpv && !openfalcon::isMediaMpvV1AddonInstalled()) {
            cand.guardTitle = "缺少媒体扩展包";
            cand.guardDetail = "「" + appNameForUi + "」需要缺少媒体扩展包 (media-mpv-v1)，请先安装";
            return cand;
        }

        std::string appAbiPath = flutterDir + "/abi.json";
        std::string engAbiPath = baseDir + "/engine-abi.json";
        std::string appAbiTxt = readSmallTextFile(appAbiPath);
        std::string engAbiTxt = readSmallTextFile(engAbiPath);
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
        std::string ldCand = cand.libDir + "/ld-linux-aarch64.so.1";
        if (::access(ldCand.c_str(), F_OK) == 0) {
            if (::access(ldCand.c_str(), X_OK) != 0) {
                (void)::chmod(ldCand.c_str(), 0755);
            }
            if (::access(ldCand.c_str(), X_OK) == 0) {
                cand.ldLinuxPath = ldCand;
            }
        }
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
        int reqGlibc = 0;
        int reqGlibcxx = 0;
        FailedPluginDiag binDiag = inspectFailedPluginElf(gameBin, "", "");
        if (exceedsHostAbi(binDiag)) {
            needsCompatLoader = true;
            reqGlibc = binDiag.maxGlibcMinor;
            reqGlibcxx = binDiag.maxGlibcxxPatch;
        } else if (DIR *gd = ::opendir(cand.libDir.c_str())) {
            struct dirent *ge = nullptr;
            while ((ge = ::readdir(gd)) != nullptr) {
                std::string fn = ge->d_name;
                if (fn.size() <= 3 || fn.find(".so") == std::string::npos) continue;
                std::string full = cand.libDir + "/" + fn;
                struct stat st{};
                if (::stat(full.c_str(), &st) != 0 || !S_ISREG(st.st_mode)) continue;
                FailedPluginDiag ldDiag = inspectFailedPluginElf(full, "", "");
                if (exceedsHostAbi(ldDiag)) {
                    needsCompatLoader = true;
                    reqGlibc = ldDiag.maxGlibcMinor;
                    reqGlibcxx = ldDiag.maxGlibcxxPatch;
                    break;
                }
            }
            ::closedir(gd);
        }
        if (needsCompatLoader) {
            std::string bwDir = openfalcon::resolveFlutterV1AddonDir();
            std::string ldCand = !bwDir.empty() ? (bwDir + "/lib/ld-linux-aarch64.so.1") : std::string();
            if (!ldCand.empty() && ::access(ldCand.c_str(), F_OK) == 0 && ::access(ldCand.c_str(), X_OK) != 0) {
                (void)::chmod(ldCand.c_str(), 0755);
            }
            if (bwDir.empty() || ldCand.empty() || ::access(ldCand.c_str(), X_OK) != 0) {
                cand.guardTitle = "缺少高版本运行库扩展";
                cand.guardDetail = "「" + appNameForUi + "」需要 GLIBC_2." + std::to_string(reqGlibc) +
                                   " / GLIBCXX_3.4." + std::to_string(reqGlibcxx) +
                                   "，请在 OpenFalcon Hub 安装 compat-flutter-v1 扩展包";
                cand.binPath.clear();
                return cand;
            }
            cand.compatBaseDir = bwDir;
            cand.ldLinuxPath = ldCand;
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
            std::string bin64;
            if (const char *eb = std::getenv("OPENFALCON_COMPAT64_GLIBC_BIN"); eb && eb[0]) {
                if (::access(eb, X_OK) == 0) bin64 = eb;
            }
            if (bin64.empty()) {
                bin64 = findFirstExisting({
                    exeDir + "/miniapp64",
                    modDir + "/../bin/miniapp64",
                    modDir + "/miniapp64",
                    "/userdisk/openfalcon/current/bin/miniapp64",
                    "/userdata/openfalcon/current/bin/miniapp64",
                });
            }
            std::string bwDir = openfalcon::resolveFlutterV1AddonDir();
            std::string ldCand = !bwDir.empty() ? (bwDir + "/lib/ld-linux-aarch64.so.1") : std::string();
            if (!ldCand.empty() && ::access(ldCand.c_str(), F_OK) == 0 && ::access(ldCand.c_str(), X_OK) != 0) {
                (void)::chmod(ldCand.c_str(), 0755);
            }
            if (bin64.empty() || ldCand.empty() || ::access(bin64.c_str(), X_OK) != 0 ||
                ::access(ldCand.c_str(), X_OK) != 0) {
                cand.guardTitle = "缺少 64 位高版本运行库扩展";
                cand.guardDetail = "「" + appNameForUi + "」的原生插件（" + triggerPlugin +
                                   "）需要 GLIBC_2." + std::to_string(reqGlibc) +
                                   " / GLIBCXX_3.4." + std::to_string(reqGlibcxx) +
                                   "，请在 OpenFalcon Hub 更新或安装 compat-flutter-v1 扩展包";
                cand.binPath.clear();
                return cand;
            }
            cand.binPath = bin64;
            cand.libDir = bwDir + "/lib";
            cand.ldLinuxPath = ldCand;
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

    std::string bin;
    if (hasUclibc) {
        if (const char *eb = std::getenv("OPENFALCON_COMPAT32_UCLIBC_BIN")) {
            if (eb[0]) bin = eb;
        }
        if (bin.empty()) {
            const char *kCands[] = {
                "/userdisk/openfalcon/compat32-uclibc/bin/miniapp32",
                "/userdata/openfalcon/compat32-uclibc/bin/miniapp32",
            };
            for (const char *c : kCands) {
                if (::access(c, X_OK) == 0) {
                    bin = c;
                    break;
                }
            }
            if (bin.empty()) bin = kCands[0];
        }
    } else {
        if (const char *eb = std::getenv("OPENFALCON_COMPAT32_GLIBC_BIN")) {
            if (eb[0]) bin = eb;
        }
        if (bin.empty()) {
            const char *kCands[] = {
                "/userdisk/openfalcon/compat32-glibc/bin/miniapp32",
                "/userdata/openfalcon/compat32-glibc/bin/miniapp32",
            };
            for (const char *c : kCands) {
                if (::access(c, X_OK) == 0) {
                    bin = c;
                    break;
                }
            }
            if (bin.empty()) bin = kCands[0];
        }
    }

    if (::access(bin.c_str(), X_OK) != 0) {
        cand.binPath.clear();
        return cand;
    }

    cand.binPath = bin;
    size_t sl = bin.rfind('/');
    std::string binDir = (sl == std::string::npos) ? std::string(".") : bin.substr(0, sl);
    size_t sl2 = binDir.rfind('/');
    cand.compatBaseDir = (sl2 == std::string::npos) ? binDir : binDir.substr(0, sl2);
    cand.libDir = cand.compatBaseDir + "/lib";
#endif
    return cand;
}


} // namespace openfalcon::runtime_internal

#endif // !defined(OF_DISPLAY_SHM_PROXY)
