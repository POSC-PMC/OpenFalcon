// SPDX-License-Identifier: MIT
#include "openfalcon/sidecar_registry.h"
#include "openfalcon/mini_json.h"
#include "platform_fs_utils.h"

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <dlfcn.h>
#include <fstream>
#include <sstream>
#include <sys/stat.h>
#include <unistd.h>
#include <unordered_set>

namespace openfalcon {

namespace {

using platform_internal::dirExists;
using platform_internal::trimTrailingSlashesLocal;

int parseNonNegEnvInt(const char *name, int fallback) {
    if (!name || !name[0]) return fallback;
    const char *v = std::getenv(name);
    if (!v || !v[0]) return fallback;
    char *end = nullptr;
    long n = std::strtol(v, &end, 10);
    if (end == v || n < 0 || n > 1000000L) return fallback;
    return static_cast<int>(n);
}

std::string parentDirOf(const std::string &path) {
    std::string p = trimTrailingSlashesLocal(path);
    size_t sl = p.rfind('/');
    if (sl == std::string::npos) return ".";
    if (sl == 0) return "/";
    return p.substr(0, sl);
}

std::string selfExeDir() {
    char buf[512] = {};
    ssize_t len = ::readlink("/proc/self/exe", buf, sizeof(buf) - 1);
    if (len <= 0) return {};
    buf[len] = '\0';
    return parentDirOf(std::string(buf));
}

bool isSymlinkPath(const std::string &path) {
    struct stat st{};
    return !path.empty() && ::lstat(path.c_str(), &st) == 0 && S_ISLNK(st.st_mode);
}

std::string readSmallFile(const std::string &path) {
    std::ifstream ifs(path, std::ios::binary);
    if (!ifs.is_open()) return {};
    std::ostringstream oss;
    oss << ifs.rdbuf();
    return oss.str();
}

void parseAddonMetaFile(const std::string &dir, RegisteredAddonInfo &info) {
    for (const char *metaName : {"addon.json", "addon_meta.json"}) {
        std::string txt = readSmallFile(dir + "/" + metaName);
        if (txt.empty()) continue;
        mini_json::Value root;
        if (!mini_json::parse(txt, root) || !root.isObject()) continue;
        if (const auto *v = root.find("version"); v && v->isString()) {
            info.version = v->strVal;
        }
        if (const auto *c = root.find("channel"); c && c->isString()) {
            info.channel = c->strVal;
        }
        if (!info.version.empty() || !info.channel.empty()) {
            return;
        }
    }
}

bool validateAddonDir(const std::string &addonId, const std::string &dir, std::string &outEntryBin) {
    outEntryBin.clear();
    if (dir.empty()) return false;
    if (addonId == "compat-flutter-v1") {
        std::string bin = dir + "/bin/flutter_subengine";
        std::string eng = dir + "/lib/libflutter_engine.so";
        std::string icu = dir + "/share/icudtl.dat";
        if (::access(bin.c_str(), X_OK) == 0 &&
            ::access(eng.c_str(), R_OK) == 0 &&
            ::access(icu.c_str(), R_OK) == 0) {
            outEntryBin = bin;
            return true;
        }
        return false;
    }
    if (addonId == "media-mpv-v1") {
        if (::access((dir + "/lib/libmpv.so.2").c_str(), R_OK) == 0 ||
            ::access((dir + "/lib/libmpv.so").c_str(), R_OK) == 0) {
            outEntryBin = dir + "/lib/libmpv.so.2";
            return true;
        }
        return false;
    }
    if (addonId == "compat32-uclibc" || addonId == "compat32-glibc") {
        std::string bin = dir + "/bin/miniapp32";
        if (::access(bin.c_str(), X_OK) == 0) {
            outEntryBin = bin;
            return true;
        }
        return false;
    }
    if (addonId == "gpu-runtime") {
        if (::access((dir + "/mali/lib/libEGL.so.1").c_str(), R_OK) == 0 ||
            ::access((dir + "/mali/lib/libmali.so").c_str(), R_OK) == 0 ||
            dirExists(dir + "/lib")) {
            return true;
        }
        return false;
    }
    return dirExists(dir);
}

struct AddonCandidate {
    std::string dir;
    const char *layout;
};

void pushUniqueCand(std::vector<AddonCandidate> &cands, const std::string &dir, const char *layout) {
    if (dir.empty()) return;
    std::string clean = trimTrailingSlashesLocal(dir);
    if (clean.empty()) return;
    for (const auto &existing : cands) {
        if (existing.dir == clean) return;
    }
    cands.push_back(AddonCandidate{std::move(clean), layout});
}

std::string jsonEscape(const std::string &s) {
    return mini_json::escapeString(s);
}

} // namespace

StockSidecarThresholds resolveStockSidecarThresholds(const RuntimePlatformProfile &prof) {
    StockSidecarThresholds t;
    t.ramTier = prof.effectiveRamTier();

    switch (t.ramTier) {
        case DeviceRamTier::High1GPlus:
            t.abundantMemKB = 280L * 1024L;
            t.abundantIdleTimeoutMs = 0; // infinite warm residency while abundant
            t.pressureMemKB = 150L * 1024L;
            t.pressureIdleTimeoutMs = 300LL * 1000LL;
            t.criticalMemKB = 120L * 1024L;
            t.heavySubEngineCoexistMemKB = 260L * 1024L;
            break;
        case DeviceRamTier::Standard512M:
            t.abundantMemKB = 170L * 1024L;
            t.abundantIdleTimeoutMs = 600LL * 1000LL;
            t.pressureMemKB = 110L * 1024L;
            t.pressureIdleTimeoutMs = 90LL * 1000LL;
            t.criticalMemKB = 85L * 1024L;
            t.heavySubEngineCoexistMemKB = 0;
            break;
        case DeviceRamTier::Sub256M:
        case DeviceRamTier::Sub192M:
        case DeviceRamTier::Auto:
        default:
            t.abundantMemKB = 64L * 1024L;
            t.abundantIdleTimeoutMs = 30LL * 1000LL;
            t.pressureMemKB = 48L * 1024L;
            t.pressureIdleTimeoutMs = 10LL * 1000LL;
            t.criticalMemKB = 32L * 1024L;
            t.heavySubEngineCoexistMemKB = 0;
            break;
    }

    if (prof.memory.stockSidecarIdleTimeoutSec >= 0) {
        t.abundantIdleTimeoutMs = static_cast<int64_t>(prof.memory.stockSidecarIdleTimeoutSec) * 1000LL;
    }
    if (prof.memory.stockSidecarAbundantMemMB >= 0) {
        t.abundantMemKB = static_cast<long>(prof.memory.stockSidecarAbundantMemMB) * 1024L;
    }
    if (prof.memory.stockSidecarPressureMemMB >= 0) {
        t.pressureMemKB = static_cast<long>(prof.memory.stockSidecarPressureMemMB) * 1024L;
    }
    if (prof.memory.stockSidecarCriticalMemMB >= 0) {
        t.criticalMemKB = static_cast<long>(prof.memory.stockSidecarCriticalMemMB) * 1024L;
    }

    const int envIdle = parseNonNegEnvInt("OPENFALCON_STOCK_SIDECAR_IDLE_SEC", -1);
    if (envIdle >= 0) {
        t.abundantIdleTimeoutMs = static_cast<int64_t>(envIdle) * 1000LL;
    }
    const int envPress = parseNonNegEnvInt("OPENFALCON_STOCK_SIDECAR_PRESSURE_MB", -1);
    if (envPress >= 0) {
        t.pressureMemKB = static_cast<long>(envPress) * 1024L;
    }

    if (t.pressureMemKB < t.criticalMemKB) t.pressureMemKB = t.criticalMemKB;
    if (t.abundantMemKB < t.pressureMemKB) t.abundantMemKB = t.pressureMemKB;
    return t;
}

StockSidecarEvalDecision evaluateStockSidecarRetention(const StockSidecarEvalInput &in) {
    StockSidecarEvalDecision d;
    if (!in.sidecarAlive) {
        return d;
    }
    if (in.stockInForeground || in.playingAudio || in.imeVoiceRecording) {
        d.resetHiddenTimer = in.stockInForeground;
        return d;
    }
    if (in.heavySubEngineLaunching) {
        if (in.thresholds.heavySubEngineCoexistMemKB <= 0 ||
            (in.memAvailableKB >= 0 && in.memAvailableKB < in.thresholds.heavySubEngineCoexistMemKB)) {
            d.shouldHibernate = true;
            d.reason = "heavy-subengine-mem";
        }
        return d;
    }
    if (in.imeOcrCapturing) {
        return d;
    }
    if (in.overlayPinned) {
        d.resetHiddenTimer = true;
        if (in.memAvailableKB > 0 && in.memAvailableKB < in.thresholds.criticalMemKB) {
            d.shouldHibernate = true;
            d.reason = "critical-oom-under-overlay";
        }
        return d;
    }
    if (in.stockShellMode) {
        d.resetHiddenTimer = true;
        if (in.memAvailableKB > 0 && in.memAvailableKB < in.thresholds.criticalMemKB) {
            d.shouldHibernate = true;
            d.reason = "critical-low-memory";
        }
        return d;
    }
    if (in.memAvailableKB > 0 && in.memAvailableKB < in.thresholds.criticalMemKB) {
        d.shouldHibernate = true;
        d.reason = "critical-low-memory";
        return d;
    }

    const int64_t elapsed = std::max<int64_t>(0, in.hiddenElapsedMs);

    if (in.memAvailableKB > 0 && in.memAvailableKB < in.thresholds.pressureMemKB) {
        int64_t grace = in.thresholds.pressureIdleTimeoutMs;
        if (!in.hasBackStackStockSession && !in.hasKeepAlivePinnedStockSession) {
            grace = (grace > 0) ? std::min<int64_t>(15000LL, grace) : 15000LL;
        }
        if (grace <= 0) {
            return d;
        }
        if (elapsed >= grace) {
            d.shouldHibernate = true;
            d.reason = "low-memory-pressure";
        } else {
            d.nextCheckAfterMs = grace - elapsed;
        }
        return d;
    }

    if (in.memAvailableKB > 0 && in.memAvailableKB < in.thresholds.abundantMemKB) {
        if (in.hasKeepAlivePinnedStockSession) {
            return d;
        }
        const int64_t timeout = in.thresholds.pressureIdleTimeoutMs;
        if (timeout <= 0) {
            return d;
        }
        if (elapsed >= timeout) {
            d.shouldHibernate = true;
            d.reason = "moderate-mem-idle";
        } else {
            d.nextCheckAfterMs = timeout - elapsed;
        }
        return d;
    }

    // Abundant memory (or unavailable meminfo)
    if (in.hasKeepAlivePinnedStockSession) {
        return d;
    }
    const int64_t timeout = in.thresholds.abundantIdleTimeoutMs;
    if (timeout <= 0) {
        return d;
    }
    if (in.hasBackStackStockSession && timeout >= 300000LL) {
        return d;
    }
    if (elapsed >= timeout) {
        d.shouldHibernate = true;
        d.reason = "openfalcon-shell-idle";
    } else {
        d.nextCheckAfterMs = timeout - elapsed;
    }
    return d;
}

RegisteredAddonInfo inspectRegisteredAddon(const std::string &addonId,
                                           const std::string &modDir,
                                           const std::string &exeDir) {
    RegisteredAddonInfo info;
    info.id = addonId;
    info.layout = "missing";
    if (addonId.empty()) return info;

    std::vector<AddonCandidate> cands;

    // 1. Specific env overrides
    if (addonId == "compat-flutter-v1") {
        if (const char *env = std::getenv("OPENFALCON_COMPAT_FLUTTER_V1_DIR"); env && env[0]) {
            pushUniqueCand(cands, env, "env");
        }
    } else if (addonId == "compat32-uclibc") {
        if (const char *env = std::getenv("OPENFALCON_COMPAT32_UCLIBC_BIN"); env && env[0]) {
            pushUniqueCand(cands, parentDirOf(parentDirOf(env)), "env");
        }
    } else if (addonId == "compat32-glibc") {
        if (const char *env = std::getenv("OPENFALCON_COMPAT32_GLIBC_BIN"); env && env[0]) {
            pushUniqueCand(cands, parentDirOf(parentDirOf(env)), "env");
        }
    } else if (addonId == "gpu-runtime") {
        if (const char *env = std::getenv("OPENFALCON_GPU_RUNTIME"); env && env[0]) {
            pushUniqueCand(cands, env, "env");
        }
    } else if (addonId == "extra-libs") {
        if (const char *env = std::getenv("OPENFALCON_EXTRA_LIBS_DIR"); env && env[0]) {
            std::string s(env);
            size_t pos = 0;
            while (pos <= s.size()) {
                size_t colon = s.find(':', pos);
                std::string item =
                    (colon == std::string::npos) ? s.substr(pos) : s.substr(pos, colon - pos);
                if (!item.empty()) pushUniqueCand(cands, item, "env");
                if (colon == std::string::npos) break;
                pos = colon + 1;
            }
        }
    }

    // 2. OPENFALCON_ADDONS_DIR/<id>
    if (const char *addonsEnv = std::getenv("OPENFALCON_ADDONS_DIR"); addonsEnv && addonsEnv[0]) {
        pushUniqueCand(cands, std::string(addonsEnv) + "/" + addonId, "canonical");
    }

    const std::string ofRoot = resolveOpenFalconRootDir();
    // 3. Canonical <root>/addons/<id>
    pushUniqueCand(cands, ofRoot + "/addons/" + addonId, "canonical");
    pushUniqueCand(cands, "/userdisk/openfalcon/addons/" + addonId, "canonical");
    pushUniqueCand(cands, "/userdata/openfalcon/addons/" + addonId, "canonical");
    pushUniqueCand(cands, "/usr/share/openfalcon/addons/" + addonId, "canonical");

    // 4. Legacy top-level <root>/<id> and slot-relative dirs
    pushUniqueCand(cands, ofRoot + "/" + addonId, "legacy");
    if (!modDir.empty()) {
        pushUniqueCand(cands, modDir + "/../" + addonId, "legacy");
        pushUniqueCand(cands, modDir + "/" + addonId, "legacy");
    }
    if (!exeDir.empty()) {
        pushUniqueCand(cands, exeDir + "/../" + addonId, "legacy");
        pushUniqueCand(cands, exeDir + "/" + addonId, "legacy");
    }
    if (addonId == "extra-libs") {
        pushUniqueCand(cands, "/userdisk/openfalcon/current/extra-libs", "legacy");
        pushUniqueCand(cands, "/userdata/openfalcon/current/extra-libs", "legacy");
    }
    pushUniqueCand(cands, "/userdisk/openfalcon/" + addonId, "legacy");
    pushUniqueCand(cands, "/userdata/openfalcon/" + addonId, "legacy");

#if defined(OF_PLATFORM_HOST)
    // 5. Host dev build pack dirs
    const std::string binDir = exeDir.empty() ? selfExeDir() : exeDir;
    if (addonId == "compat-flutter-v1") {
        pushUniqueCand(cands, "./build/host-flutter-v1-pack", "dev");
        pushUniqueCand(cands, "./openfalcon/build/host-flutter-v1-pack", "dev");
        if (!binDir.empty()) {
            pushUniqueCand(cands, binDir + "/../host-flutter-v1-pack", "dev");
            pushUniqueCand(cands, binDir + "/host-flutter-v1-pack", "dev");
        }
    } else if (addonId == "compat32-uclibc" || addonId == "compat32-glibc") {
        pushUniqueCand(cands, "./build/" + addonId + "-pack", "dev");
        pushUniqueCand(cands, "./openfalcon/build/" + addonId + "-pack", "dev");
    } else {
        pushUniqueCand(cands, "./build/addon-" + addonId + "-pack", "dev");
        pushUniqueCand(cands, "./openfalcon/build/addon-" + addonId + "-pack", "dev");
        if (!binDir.empty()) {
            pushUniqueCand(cands, binDir + "/../addon-" + addonId + "-pack", "dev");
            pushUniqueCand(cands, binDir + "/addon-" + addonId + "-pack", "dev");
        }
    }
#endif

    for (const auto &c : cands) {
        std::string entryBin;
        if (validateAddonDir(addonId, c.dir, entryBin)) {
            info.dir = c.dir;
            info.layout = c.layout;
            info.entryBin = std::move(entryBin);
            info.installed = true;
            info.isSymlink = isSymlinkPath(c.dir);
            parseAddonMetaFile(c.dir, info);
            return info;
        }
    }
    return info;
}

std::string resolveRegisteredAddonDir(const std::string &addonId,
                                      const std::string &modDir,
                                      const std::string &exeDir) {
    return inspectRegisteredAddon(addonId, modDir, exeDir).dir;
}

std::vector<std::string> resolveRegisteredExtraLibsDirs(const std::string &modDir,
                                                        const std::string &exeDir) {
    std::vector<std::string> raw;
    if (const char *env = std::getenv("OPENFALCON_EXTRA_LIBS_DIR"); env && env[0]) {
        std::string s(env);
        size_t pos = 0;
        while (pos <= s.size()) {
            size_t colon = s.find(':', pos);
            std::string item =
                (colon == std::string::npos) ? s.substr(pos) : s.substr(pos, colon - pos);
            if (!item.empty()) raw.push_back(std::move(item));
            if (colon == std::string::npos) break;
            pos = colon + 1;
        }
    }
    const std::string ofRoot = resolveOpenFalconRootDir();
    raw.push_back(ofRoot + "/addons/extra-libs");
    raw.emplace_back("/userdisk/openfalcon/addons/extra-libs");
    raw.emplace_back("/userdata/openfalcon/addons/extra-libs");
    if (!modDir.empty()) raw.push_back(modDir + "/../extra-libs");
    if (!exeDir.empty()) raw.push_back(exeDir + "/../extra-libs");
    raw.emplace_back("/userdisk/openfalcon/current/extra-libs");
    raw.emplace_back("/userdata/openfalcon/current/extra-libs");
    raw.push_back(ofRoot + "/extra-libs");
    raw.emplace_back("/userdisk/openfalcon/extra-libs");
    raw.emplace_back("/userdata/openfalcon/extra-libs");

    std::vector<std::string> out;
    std::unordered_set<std::string> seen;
    for (const auto &cand : raw) {
        if (cand.empty() || ::access(cand.c_str(), F_OK) != 0) continue;
        std::string key = cand;
        if (char *rp = ::realpath(cand.c_str(), nullptr)) {
            key.assign(rp);
            ::free(rp);
        }
        if (seen.insert(key).second) {
            out.push_back(cand);
        }
    }
    return out;
}

GpuRuntimePaths resolveGpuRuntimePaths(const std::string &modDir,
                                       const std::string &exeDir) {
    GpuRuntimePaths out;
    static const char *const kSysEglPaths[] = {
        "/usr/lib/libEGL.so.1",
        "/usr/lib/aarch64-linux-gnu/libEGL.so.1",
        "/usr/lib/x86_64-linux-gnu/libEGL.so.1",
        "/usr/lib/arm-linux-gnueabihf/libEGL.so.1",
    };
    for (const char *p : kSysEglPaths) {
        if (::access(p, R_OK) == 0) {
            out.hasHeadlessEgl = true;
            break;
        }
    }
    const std::string root = resolveRegisteredAddonDir("gpu-runtime", modDir, exeDir);
    if (!root.empty()) {
        out.rootDir = root;
        const std::string mali = root + "/mali/lib";
        if (::access(mali.c_str(), F_OK) == 0) {
            out.maliLibDir = mali;
            if (::access((mali + "/libEGL.so.1").c_str(), R_OK) == 0) {
                out.hasHeadlessEgl = true;
            }
        }
        const std::string gpuLib = root + "/lib";
        if (::access(gpuLib.c_str(), F_OK) == 0) {
            out.gpuLibDir = gpuLib;
        }
    }
    return out;
}

BookwormLoaderPaths resolveBookwormCompatLoader(const std::string &modDir,
                                                const std::string &exeDir) {
    BookwormLoaderPaths out;
    std::string baseDir = resolveRegisteredAddonDir("compat-flutter-v1", modDir, exeDir);
    if (baseDir.empty()) return out;
    std::string ldCand = baseDir + "/lib/ld-linux-aarch64.so.1";
    if (::access(ldCand.c_str(), F_OK) == 0 && ::access(ldCand.c_str(), X_OK) != 0) {
        (void)::chmod(ldCand.c_str(), 0755);
    }
    if (::access(ldCand.c_str(), X_OK) != 0) return out;
    out.baseDir = std::move(baseDir);
    out.libDir = out.baseDir + "/lib";
    out.ldLinuxPath = std::move(ldCand);
    out.valid = true;
    return out;
}

std::string resolveRuntimeWorkerBinary(const char *envVar,
                                       const char *binName,
                                       const std::string &modDir,
                                       const std::string &exeDir) {
    if (!binName || !binName[0]) return {};
    std::vector<std::string> cands;
    if (envVar && envVar[0]) {
        if (const char *envBin = std::getenv(envVar); envBin && envBin[0]) {
            cands.emplace_back(envBin);
        }
    }
    if (!modDir.empty()) {
        cands.push_back(modDir + "/../bin/" + binName);
        cands.push_back(modDir + "/" + binName);
    }
    Dl_info dli{};
    if (::dladdr(reinterpret_cast<const void *>(&resolveRuntimeWorkerBinary), &dli) != 0 && dli.dli_fname) {
        std::string libDir = parentDirOf(dli.dli_fname);
        cands.push_back(libDir + "/../bin/" + binName);
        cands.push_back(libDir + "/" + binName);
    }
    const std::string binDir = exeDir.empty() ? selfExeDir() : exeDir;
    if (!binDir.empty()) {
        cands.push_back(binDir + "/" + binName);
        cands.push_back(binDir + "/../bin/" + binName);
    }
    const std::string ofRoot = resolveOpenFalconRootDir();
    cands.push_back(ofRoot + "/current/bin/" + binName);
    cands.push_back(ofRoot + "/bin/" + binName);
    cands.emplace_back(std::string("/userdisk/openfalcon/current/bin/") + binName);
    cands.emplace_back(std::string("/userdisk/openfalcon/bin/") + binName);
    cands.emplace_back(std::string("/userdata/openfalcon/current/bin/") + binName);
    cands.emplace_back(std::string("/usr/bin/") + binName);

    for (const auto &c : cands) {
        if (!c.empty() && ::access(c.c_str(), X_OK) == 0) {
            return c;
        }
    }
    return {};
}

std::string resolveStockSidecarPreloadSo(const std::string &modDir,
                                         const std::string &exeDir) {
    const std::string ofRoot = resolveOpenFalconRootDir();
    std::vector<std::string> cands;
    if (!modDir.empty()) cands.push_back(modDir + "/libof_stock_sidecar.so");
    if (!exeDir.empty()) {
        cands.push_back(exeDir + "/../lib/libof_stock_sidecar.so");
        cands.push_back(exeDir + "/libof_stock_sidecar.so");
    }
    cands.push_back(ofRoot + "/current/lib/libof_stock_sidecar.so");
    cands.push_back(ofRoot + "/lib/libof_stock_sidecar.so");
    cands.emplace_back("/userdisk/openfalcon/current/lib/libof_stock_sidecar.so");
    cands.emplace_back("/userdisk/openfalcon/lib/libof_stock_sidecar.so");
    cands.emplace_back("/userdata/openfalcon/current/lib/libof_stock_sidecar.so");
    for (const auto &c : cands) {
        if (!c.empty() && ::access(c.c_str(), R_OK) == 0) {
            return c;
        }
    }
    return {};
}

std::string ensureScopedRuntimeTempDir() {
    const std::string dir = "/tmp/of-rt-" + std::to_string(static_cast<unsigned long>(::getuid()));
    if (::mkdir(dir.c_str(), 0700) == 0 || dirExists(dir)) {
        return dir;
    }
    return "/tmp";
}

std::string exportRegisteredAddonsDiagJson(const std::string &modDir,
                                           const std::string &exeDir) {
    static const char *const kAddonIds[] = {
        "compat-flutter-v1",
        "media-mpv-v1",
        "compat32-uclibc",
        "compat32-glibc",
        "gpu-runtime",
        "extra-libs",
    };
    std::string out = "[";
    for (size_t i = 0; i < sizeof(kAddonIds) / sizeof(kAddonIds[0]); ++i) {
        const RegisteredAddonInfo info = inspectRegisteredAddon(kAddonIds[i], modDir, exeDir);
        if (i > 0) out += ",";
        out += "{\"id\":\"" + jsonEscape(info.id) + "\"" +
               ",\"installed\":" + (info.installed ? "true" : "false") +
               ",\"layout\":\"" + jsonEscape(info.layout) + "\"" +
               ",\"isSymlink\":" + (info.isSymlink ? "true" : "false") +
               ",\"dir\":\"" + jsonEscape(info.dir) + "\"" +
               ",\"entryBin\":\"" + jsonEscape(info.entryBin) + "\"" +
               ",\"version\":\"" + jsonEscape(info.version) + "\"" +
               ",\"channel\":\"" + jsonEscape(info.channel) + "\"}";
    }
    out += "]";
    return out;
}

} // namespace openfalcon
