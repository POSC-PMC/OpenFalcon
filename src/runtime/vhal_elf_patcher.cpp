// SPDX-License-Identifier: MIT
#include "openfalcon/vhal.h"
#include "vhal_internal.h"
#include "openfalcon/elf_got_patcher.h"
#include "openfalcon/gst_pipeline_underlay.h"

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <dlfcn.h>
#include <mutex>
#include <string>
#include <unordered_set>
#include <vector>

#if defined(__linux__)
#include <link.h>
#endif

namespace openfalcon {

namespace {

struct VhalModuleAddrRange {
    uintptr_t start = 0;
    uintptr_t end = 0;
    std::string appId;
};

std::mutex g_vhalPatchMutex;
std::unordered_set<std::string> g_vhalHookedMods;
std::vector<VhalModuleAddrRange> g_vhalAddrRanges;
thread_local std::string t_lastPluginAppId;

} // namespace

void vhalRegisterModuleAddressRange(uintptr_t start, uintptr_t end, const std::string &appId) {
    if (end <= start || appId.empty()) return;
    std::lock_guard<std::mutex> lk(g_vhalPatchMutex);
    for (auto &r : g_vhalAddrRanges) {
        if (r.start == start && r.end == end) {
            r.appId = appId;
            return;
        }
    }
    g_vhalAddrRanges.push_back(VhalModuleAddrRange{start, end, appId});
}

void vhalClearModuleAddressRangesForApp(const std::string &appId) {
    if (appId.empty()) return;
    std::lock_guard<std::mutex> lk(g_vhalPatchMutex);
    g_vhalAddrRanges.erase(
        std::remove_if(g_vhalAddrRanges.begin(), g_vhalAddrRanges.end(),
                       [&](const VhalModuleAddrRange &r) { return r.appId == appId; }),
        g_vhalAddrRanges.end());
    if (t_lastPluginAppId == appId) {
        t_lastPluginAppId.clear();
    }
}

void vhalResetThreadPluginAppId() {
    t_lastPluginAppId.clear();
}

std::string vhalResolveCallerAppId(const void *retAddr) {
    const uintptr_t pc = reinterpret_cast<uintptr_t>(retAddr);
    if (pc != 0) {
        std::lock_guard<std::mutex> lk(g_vhalPatchMutex);
        for (const auto &r : g_vhalAddrRanges) {
            if (pc >= r.start && pc < r.end) {
                t_lastPluginAppId = r.appId;
                return r.appId;
            }
        }
    }
    if (!t_lastPluginAppId.empty()) {
        return t_lastPluginAppId;
    }
    return vhalCurrentAppId();
}

void *vhalLookupPluginDlsym(void *handle, const char *symbol) {
    return vhalLookupGstPluginDlsym(handle, symbol);
}

void installPluginVhalHooks(const std::string &pluginSoPath, const std::string &ownerAppId) {
    if (pluginSoPath.empty()) return;
    std::string canon = vhal_internal::resolvePathReal(pluginSoPath);
    if (canon.empty()) canon = pluginSoPath;
    if (vhal_internal::hasDirPrefix(canon, "/etc/miniapp") ||
        vhal_internal::hasDirPrefix(canon, "/oem") ||
        vhal_internal::hasDirPrefix(canon, "/usr/lib")) {
        return;
    }

    vhal_internal::ensureRealLibcLoaded();

    bool alreadyHooked = false;
    {
        std::lock_guard<std::mutex> lk(g_vhalPatchMutex);
        alreadyHooked = !g_vhalHookedMods.insert(canon).second;
    }
    if (alreadyHooked) return;

#if defined(__linux__)
    const std::string resolvedOwner = ownerAppId.empty()
                                          ? vhal_internal::inferAppIdFromPluginPath(canon)
                                          : ownerAppId;
    const size_t sl = canon.rfind('/');
    const std::string targetBase = (sl == std::string::npos) ? canon : canon.substr(sl + 1);
    const bool matchSubEngineStdcpp = vhal_internal::isSubEngineMode();

    auto buildSpecs = [](const auto &rawTable) -> std::vector<ElfGotHookSpec> {
        std::vector<ElfGotHookSpec> out;
        out.reserve(rawTable.size());
        for (const auto &spec : rawTable) {
            out.push_back(ElfGotHookSpec{spec.symName, spec.replacement, nullptr});
        }
        return out;
    };

    const auto primarySpecs = buildSpecs(vhal_internal::vhalHookTable(false));
    const auto stdcppSpecs = buildSpecs(vhal_internal::vhalHookTable(true));

    size_t totalPatched = 0;
    size_t totalRelro = 0;

    auto matchModule = [&](const char *dlpiName, bool &outMatchedPrimary, bool &outMatchedStdcpp) -> bool {
        outMatchedPrimary = false;
        outMatchedStdcpp = false;
        if (!dlpiName || !dlpiName[0]) return false;
        std::string curName(dlpiName);
        std::string curCanon = vhal_internal::resolvePathReal(curName);
        size_t csl = curName.rfind('/');
        std::string curBase = (csl == std::string::npos) ? curName : curName.substr(csl + 1);
        outMatchedPrimary = (curCanon == canon || curName == canon || curBase == targetBase);
        outMatchedStdcpp = matchSubEngineStdcpp &&
                           (curBase == "libstdc++.so.6" || curBase.rfind("libstdc++.so.", 0) == 0);
        if (!outMatchedPrimary && !outMatchedStdcpp) return false;
        // Never patch shared OS/vendor libs outside third-party apps (except compat32 stdc++ in sub-engine)
        if (!outMatchedStdcpp &&
            (vhal_internal::hasDirPrefix(curCanon, "/etc") ||
             vhal_internal::hasDirPrefix(curCanon, "/oem") ||
             vhal_internal::hasDirPrefix(curCanon, "/usr") ||
             vhal_internal::hasDirPrefix(curCanon, "/lib") ||
             vhal_internal::hasDirPrefix(curCanon, "/lib64"))) {
            return false;
        }
        return true;
    };

    ElfGotPatchOptions primaryOpts;
    primaryOpts.hooks = primarySpecs.data();
    primaryOpts.hookCount = primarySpecs.size();
    primaryOpts.shouldInspectModule = [&](const struct dl_phdr_info *, const char *dlpiName, uintptr_t, uintptr_t) {
        bool mp = false, ms = false;
        return matchModule(dlpiName, mp, ms) && mp;
    };
    primaryOpts.onPtLoadSegment = [&](const struct dl_phdr_info *, uintptr_t segStart, uintptr_t segEnd) {
        if (!resolvedOwner.empty()) {
            vhalRegisterModuleAddressRange(segStart, segEnd, resolvedOwner);
        }
    };
    ElfGotPatchStats s1 = patchLoadedElfGotSlots(primaryOpts);
    totalPatched += s1.patchedSlots;
    totalRelro += s1.restoredRelroPages;

    if (matchSubEngineStdcpp) {
        ElfGotPatchOptions stdOpts;
        stdOpts.hooks = stdcppSpecs.data();
        stdOpts.hookCount = stdcppSpecs.size();
        stdOpts.shouldInspectModule = [&](const struct dl_phdr_info *, const char *dlpiName, uintptr_t, uintptr_t) {
            bool mp = false, ms = false;
            return matchModule(dlpiName, mp, ms) && !mp && ms;
        };
        ElfGotPatchStats s2 = patchLoadedElfGotSlots(stdOpts);
        totalPatched += s2.patchedSlots;
        totalRelro += s2.restoredRelroPages;
    }

    std::fprintf(stderr,
                 "[OpenFalcon/VHAL] Hooked plugin %s (app=%s, got_slots=%zu, relro_restored=%zu, subEngine=%d)\n",
                 targetBase.c_str(), resolvedOwner.c_str(), totalPatched,
                 totalRelro, matchSubEngineStdcpp ? 1 : 0);
#endif
}

} // namespace openfalcon
