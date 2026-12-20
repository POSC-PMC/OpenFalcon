// SPDX-License-Identifier: MIT
#include "openfalcon/guardrail.h"
#include "jquick/jquick_json.h"
#include "openfalcon/platform_config.h"
#include "openfalcon/vhal.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <dirent.h>
#include <fstream>
#include <mutex>
#include <set>
#include <signal.h>
#include <sys/stat.h>
#include <unistd.h>
#include <unordered_set>
#include <vector>

namespace openfalcon {

std::atomic<uint8_t> g_guardrailMode{static_cast<uint8_t>(GuardrailMode::Enforce)};
std::atomic<bool> g_cmodTraceEnabled{false};
std::atomic<uint32_t> g_guardrailCategoryFlags{kGuardProtectAllDefault};

namespace {

struct GuardrailEventEntry {
    uint64_t seq = 0;
    int64_t timestampMs = 0;
    std::string appId;
    std::string engine = "openfalcon";
    std::string category;
    std::string api;
    std::string action;
    std::string target;
    std::string reason;
};

std::mutex g_guardMutex;
std::deque<GuardrailEventEntry> g_guardEvents;
uint64_t g_nextGuardSeq = 1;
uint64_t g_totalBlockedCount = 0;
uint64_t g_totalSanitizedCount = 0;
uint64_t g_totalWarnedCount = 0;
uint64_t g_totalReapedGrabCount = 0;
std::set<std::pair<std::string, std::string>> g_toastedCategories;
GuardrailToastCallback g_toastCb;

std::mutex g_policyMutex;
RuntimeGuardrailPolicy g_policy;
std::string g_activeGuardAppId;
struct timespec g_lastPolicyMtim{0, 0};
off_t g_lastPolicySize = -1;
bool g_hasPolicyStat = false;

std::mutex &hookProvidersMutex() {
    static std::mutex m;
    return m;
}
std::function<std::string()> &videoSummaryProviderStorage() {
    static std::function<std::string()> fn;
    return fn;
}
KmssinkPlaneValidator &kmssinkValidatorStorage() {
    static KmssinkPlaneValidator fn;
    return fn;
}

std::mutex &protectedPkgMutex() {
    static std::mutex m;
    return m;
}

std::vector<std::string> &protectedPkgIdsStorage() {
    static std::vector<std::string> v = builtinProtectedSystemPackageIds();
    return v;
}

int64_t guardrailWallNowMs() {
    using namespace std::chrono;
    return duration_cast<milliseconds>(system_clock::now().time_since_epoch()).count();
}

std::string jsonEscape(const std::string &s) {
    std::string out;
    out.reserve(s.size() + 8);
    for (unsigned char c : s) {
        switch (c) {
            case '"':  out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\b': out += "\\b"; break;
            case '\f': out += "\\f"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (c < 0x20) {
                    char buf[8];
                    std::snprintf(buf, sizeof(buf), "\\u%04x", static_cast<unsigned int>(c));
                    out += buf;
                } else {
                    out.push_back(static_cast<char>(c));
                }
                break;
        }
    }
    return out;
}

std::string truncateStr(const std::string &s, size_t maxLen) {
    if (s.size() <= maxLen) return s;
    return s.substr(0, maxLen) + "...(truncated)";
}

std::string formatToastForCategory(const std::string &cat) {
    if (cat == "input_grab") return "[护栏] 已拦截危险物理按键独占 (evtest --grab)";
    if (cat == "drm_hijack") return "[护栏] 当前机型不支持 kmssink plane-id=75，已阻止黑屏风险";
    if (cat == "adb_kill") return "[护栏] 已拦截关闭 ADB/调试通道的指令";
    if (cat == "runtime_kill") return "[护栏] 已拦截终止系统/OpenFalcon 进程的指令";
    if (cat == "boot_or_sys_mutation") return "[护栏] 已拦截修改系统分区/启动项的操作";
    if (cat == "fs_protected") return "[护栏] 已拦截对受保护系统路径的写入/删除";
    if (cat == "shell_permission") return "[护栏] 缺少系统桌面/控制中心权限 (shell_permission)";
    return "[护栏] 已拦截高危系统调用 (" + cat + ")";
}

std::string queryVideoSummarySafe() {
    std::function<std::string()> provider;
    {
        std::lock_guard<std::mutex> lk(hookProvidersMutex());
        provider = videoSummaryProviderStorage();
    }
    return provider ? provider() : std::string("none");
}

KmssinkPlaneValidator queryKmssinkValidatorSafe() {
    std::lock_guard<std::mutex> lk(hookProvidersMutex());
    return kmssinkValidatorStorage();
}

RuntimeGuardrailPolicy parsePolicyJsonText(const std::string &txt) {
    RuntimeGuardrailPolicy pol;
    if (txt.empty()) return pol;
    std::string err;
    JQuick::Json root = JQuick::Json::parse(txt, err);
    if (!err.empty() || !root.is_object()) return pol;

    if (root["globalMode"].is_string()) {
        pol.globalMode = parseGuardrailModeStr(root["globalMode"].string_value());
    }
    if (root["categoryFlags"].is_number()) {
        pol.categoryFlags = static_cast<uint32_t>(root["categoryFlags"].int_value()) & kGuardProtectAllDefault;
    } else {
        uint32_t flags = pol.categoryFlags;
        auto optFlag = [&](const char *k, uint32_t bit) {
            if (root[k].is_bool()) {
                if (root[k].bool_value()) flags |= bit;
                else flags &= ~bit;
            }
        };
        optFlag("protectInputGrab", kGuardProtectInputGrab);
        optFlag("protectSystemFs", kGuardProtectSystemFs);
        optFlag("protectCoreDaemons", kGuardProtectCoreDaemons);
        optFlag("protectDisplayHijack", kGuardProtectDisplayHijack);
        pol.categoryFlags = flags;
    }
    if (root["thirdPartyPreferEngine"].is_string()) {
        AppEngineChoice pref = parseAppEngineChoiceStr(
            root["thirdPartyPreferEngine"].string_value(), AppEngineChoice::StockSidecar);
        pol.thirdPartyPreferEngine = (pref == AppEngineChoice::OpenFalcon)
                                         ? AppEngineChoice::OpenFalcon
                                         : AppEngineChoice::StockSidecar;
    }
    const JQuick::Json &perApp = root["perApp"];
    if (perApp.is_object()) {
        for (const auto &kv : perApp.object_items()) {
            if (kv.first.empty() || !kv.second.is_object()) continue;
            AppRuntimeOverride ov;
            if (kv.second["engine"].is_string()) {
                ov.engine = parseAppEngineChoiceStr(kv.second["engine"].string_value(), AppEngineChoice::Auto);
            }
            if (kv.second["guardrail"].is_string()) {
                ov.guardrail = parseAppGuardrailChoiceStr(
                    kv.second["guardrail"].string_value(), AppGuardrailChoice::Inherit);
            }
            if (ov.engine != AppEngineChoice::Auto || ov.guardrail != AppGuardrailChoice::Inherit) {
                pol.perApp[kv.first] = ov;
            }
        }
    }
    return pol;
}

bool writePolicyFileAtomic(const RuntimeGuardrailPolicy &pol) {
    JQuick::Json::object perAppObj;
    for (const auto &kv : pol.perApp) {
        if (kv.first.empty()) continue;
        if (kv.second.engine == AppEngineChoice::Auto &&
            kv.second.guardrail == AppGuardrailChoice::Inherit) {
            continue;
        }
        JQuick::Json::object entry;
        entry["engine"] = std::string(appEngineChoiceName(kv.second.engine));
        entry["guardrail"] = std::string(appGuardrailChoiceName(kv.second.guardrail));
        perAppObj[kv.first] = JQuick::Json(std::move(entry));
    }

    JQuick::Json::object root;
    root["version"] = 1;
    root["globalMode"] = std::string(guardrailModeName(pol.globalMode));
    root["categoryFlags"] = static_cast<int>(pol.categoryFlags);
    root["protectInputGrab"] = (pol.categoryFlags & kGuardProtectInputGrab) != 0;
    root["protectSystemFs"] = (pol.categoryFlags & kGuardProtectSystemFs) != 0;
    root["protectCoreDaemons"] = (pol.categoryFlags & kGuardProtectCoreDaemons) != 0;
    root["protectDisplayHijack"] = (pol.categoryFlags & kGuardProtectDisplayHijack) != 0;
    root["thirdPartyPreferEngine"] = std::string(appEngineChoiceName(pol.thirdPartyPreferEngine));
    root["perApp"] = JQuick::Json(std::move(perAppObj));

    const std::string jsonOut = JQuick::Json(std::move(root)).dump() + "\n";
    const std::string dst = runtimeGuardrailPolicyPath();
    const std::string tmp = dst + ".tmp";
    FILE *fp = ::fopen(tmp.c_str(), "wb");
    if (!fp) return false;
    const size_t wr = std::fwrite(jsonOut.data(), 1, jsonOut.size(), fp);
    std::fflush(fp);
    (void)::fsync(::fileno(fp));
    ::fclose(fp);
    if (wr != jsonOut.size()) {
        ::unlink(tmp.c_str());
        return false;
    }
    const bool ok = (::rename(tmp.c_str(), dst.c_str()) == 0);
    if (ok) {
        struct stat st{};
        if (::stat(dst.c_str(), &st) == 0) {
            std::lock_guard<std::mutex> lk(g_policyMutex);
            g_lastPolicyMtim = st.st_mtim;
            g_lastPolicySize = st.st_size;
            g_hasPolicyStat = true;
        }
    }
    return ok;
}

GuardrailMode resolveEffectiveGuardrailModeLocked(const std::string &appId) {
    auto it = g_policy.perApp.find(appId);
    if (it != g_policy.perApp.end()) {
        switch (it->second.guardrail) {
            case AppGuardrailChoice::Enforce: return GuardrailMode::Enforce;
            case AppGuardrailChoice::Warn:    return GuardrailMode::Warn;
            case AppGuardrailChoice::Off:     return GuardrailMode::Off;
            case AppGuardrailChoice::Inherit:
            default:                          break;
        }
    }
    return g_policy.globalMode;
}

bool reloadPolicyLocked(bool force) {
    const std::string path = runtimeGuardrailPolicyPath();
    struct stat st{};
    if (::stat(path.c_str(), &st) != 0) {
        return false;
    }
    if (!force && g_hasPolicyStat &&
        st.st_mtim.tv_sec == g_lastPolicyMtim.tv_sec &&
        st.st_mtim.tv_nsec == g_lastPolicyMtim.tv_nsec &&
        st.st_size == g_lastPolicySize) {
        return false;
    }
    std::ifstream ifs(path, std::ios::binary);
    if (!ifs.is_open()) {
        return false;
    }
    std::string txt((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
    RuntimeGuardrailPolicy loaded = parsePolicyJsonText(txt);
    g_policy = std::move(loaded);
    g_lastPolicyMtim = st.st_mtim;
    g_lastPolicySize = st.st_size;
    g_hasPolicyStat = true;
    const GuardrailMode eff = resolveEffectiveGuardrailModeLocked(g_activeGuardAppId);
    g_guardrailMode.store(static_cast<uint8_t>(eff), std::memory_order_relaxed);
    g_guardrailCategoryFlags.store(g_policy.categoryFlags, std::memory_order_relaxed);
    return true;
}

} // namespace

GuardrailMode parseGuardrailModeStr(const std::string &s) {
    std::string lv = guardrailToLowerAscii(s);
    if (lv == "0" || lv == "off" || lv == "false" || lv == "disable") {
        return GuardrailMode::Off;
    }
    if (lv == "1" || lv == "warn" || lv == "audit") {
        return GuardrailMode::Warn;
    }
    return GuardrailMode::Enforce;
}

const char *guardrailModeName(GuardrailMode mode) {
    switch (mode) {
        case GuardrailMode::Off: return "off";
        case GuardrailMode::Warn: return "warn";
        case GuardrailMode::Enforce:
        default: return "enforce";
    }
}

const char *appEngineChoiceName(AppEngineChoice c) {
    switch (c) {
        case AppEngineChoice::OpenFalcon:   return "openfalcon";
        case AppEngineChoice::StockSidecar: return "stock";
        case AppEngineChoice::Auto:
        default:                            return "auto";
    }
}

AppEngineChoice parseAppEngineChoiceStr(const std::string &s, AppEngineChoice fallback) {
    std::string lv = guardrailToLowerAscii(s);
    if (lv == "auto" || lv == "default") return AppEngineChoice::Auto;
    if (lv == "openfalcon" || lv == "native" || lv == "of") return AppEngineChoice::OpenFalcon;
    if (lv == "stock" || lv == "sidecar" || lv == "falcon") return AppEngineChoice::StockSidecar;
    return fallback;
}

const char *appGuardrailChoiceName(AppGuardrailChoice c) {
    switch (c) {
        case AppGuardrailChoice::Enforce: return "enforce";
        case AppGuardrailChoice::Warn:    return "warn";
        case AppGuardrailChoice::Off:     return "off";
        case AppGuardrailChoice::Inherit:
        default:                          return "inherit";
    }
}

AppGuardrailChoice parseAppGuardrailChoiceStr(const std::string &s, AppGuardrailChoice fallback) {
    std::string lv = guardrailToLowerAscii(s);
    if (lv == "inherit" || lv == "auto" || lv == "global") return AppGuardrailChoice::Inherit;
    if (lv == "enforce" || lv == "strict" || lv == "2") return AppGuardrailChoice::Enforce;
    if (lv == "warn" || lv == "audit" || lv == "1") return AppGuardrailChoice::Warn;
    if (lv == "off" || lv == "disable" || lv == "0") return AppGuardrailChoice::Off;
    return fallback;
}

std::string runtimeGuardrailPolicyPath() {
    if (const char *env = std::getenv("OPENFALCON_POLICY_PATH"); env && env[0]) {
        return std::string(env);
    }
    const std::string root = resolveOpenFalconRootDir();
    struct stat st{};
    if (root != "/tmp/openfalcon" && ::stat(root.c_str(), &st) == 0 && S_ISDIR(st.st_mode)) {
        return root + "/runtime_guardrail_policy.json";
    }
    return "/tmp/openfalcon_runtime_guardrail_policy.json";
}

void initGuardrailFromEnv() {
    RuntimeGuardrailPolicy loaded;
    struct stat policySt{};
    bool hasPolicySt = false;
    {
        const std::string path = runtimeGuardrailPolicyPath();
        if (::stat(path.c_str(), &policySt) == 0) {
            hasPolicySt = true;
        }
        std::ifstream ifs(path, std::ios::binary);
        if (ifs.is_open()) {
            std::string txt((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
            loaded = parsePolicyJsonText(txt);
        }
    }

    GuardrailMode activeMode = loaded.globalMode;
    if (const char *env = std::getenv("OPENFALCON_GUARDRAIL")) {
        if (env[0]) {
            activeMode = parseGuardrailModeStr(env);
            loaded.globalMode = activeMode;
        }
    }

    {
        std::lock_guard<std::mutex> lk(g_policyMutex);
        g_policy = loaded;
        if (hasPolicySt) {
            g_lastPolicyMtim = policySt.st_mtim;
            g_lastPolicySize = policySt.st_size;
            g_hasPolicyStat = true;
        }
    }
    g_guardrailMode.store(static_cast<uint8_t>(activeMode), std::memory_order_relaxed);
    g_guardrailCategoryFlags.store(loaded.categoryFlags, std::memory_order_relaxed);
    std::fprintf(stderr, "[OpenFalcon/Guardrail] Initialized mode=%s flags=0x%x prefer3p=%s (overrides=%zu)\n",
                 guardrailModeName(activeMode),
                 loaded.categoryFlags,
                 appEngineChoiceName(loaded.thirdPartyPreferEngine),
                 loaded.perApp.size());

    if (const char *tc = std::getenv("OPENFALCON_TRACE_CMOD")) {
        if (tc[0] == '1' || guardrailToLowerAscii(tc) == "true" || guardrailToLowerAscii(tc) == "on") {
            g_cmodTraceEnabled.store(true, std::memory_order_relaxed);
            std::fprintf(stderr, "[OpenFalcon/CModTrace] Enabled via OPENFALCON_TRACE_CMOD\n");
        }
    }
}

void setGuardrailMode(GuardrailMode mode) {
    {
        std::lock_guard<std::mutex> lk(g_policyMutex);
        g_policy.globalMode = mode;
    }
    g_guardrailMode.store(static_cast<uint8_t>(mode), std::memory_order_relaxed);
    std::fprintf(stderr, "[OpenFalcon/Guardrail] Mode switched to %s\n", guardrailModeName(mode));
}

bool reloadRuntimeGuardrailPolicyFromDisk(bool force) {
    std::lock_guard<std::mutex> lk(g_policyMutex);
    return reloadPolicyLocked(force);
}

RuntimeGuardrailPolicy getRuntimeGuardrailPolicy() {
    std::lock_guard<std::mutex> lk(g_policyMutex);
    (void)reloadPolicyLocked(false);
    return g_policy;
}

bool saveRuntimeGuardrailPolicy(const RuntimeGuardrailPolicy &policy) {
    RuntimeGuardrailPolicy clean = policy;
    clean.categoryFlags &= kGuardProtectAllDefault;
    if (clean.thirdPartyPreferEngine == AppEngineChoice::Auto) {
        clean.thirdPartyPreferEngine = AppEngineChoice::StockSidecar;
    }
    std::string activeApp;
    {
        std::lock_guard<std::mutex> lk(g_policyMutex);
        g_policy = clean;
        activeApp = g_activeGuardAppId;
    }
    g_guardrailMode.store(static_cast<uint8_t>(effectiveGuardrailModeForApp(activeApp)),
                          std::memory_order_relaxed);
    g_guardrailCategoryFlags.store(clean.categoryFlags, std::memory_order_relaxed);
    return writePolicyFileAtomic(clean);
}

bool updateGlobalGuardrailPolicy(const GuardrailMode *globalMode,
                                 const uint32_t *categoryFlags,
                                 const AppEngineChoice *thirdPartyPreferEngine) {
    RuntimeGuardrailPolicy copy = getRuntimeGuardrailPolicy();
    if (globalMode) copy.globalMode = *globalMode;
    if (categoryFlags) copy.categoryFlags = (*categoryFlags) & kGuardProtectAllDefault;
    if (thirdPartyPreferEngine) {
        copy.thirdPartyPreferEngine = (*thirdPartyPreferEngine == AppEngineChoice::OpenFalcon)
                                          ? AppEngineChoice::OpenFalcon
                                          : AppEngineChoice::StockSidecar;
    }
    return saveRuntimeGuardrailPolicy(copy);
}

bool setAppRuntimePolicyOverride(const std::string &appId,
                                 const AppEngineChoice *engine,
                                 const AppGuardrailChoice *guardrail) {
    if (appId.empty()) return false;
    RuntimeGuardrailPolicy copy = getRuntimeGuardrailPolicy();
    AppRuntimeOverride cur = copy.perApp[appId];
    if (engine) cur.engine = *engine;
    if (guardrail) cur.guardrail = *guardrail;
    if (cur.engine == AppEngineChoice::Auto && cur.guardrail == AppGuardrailChoice::Inherit) {
        copy.perApp.erase(appId);
    } else {
        copy.perApp[appId] = cur;
    }
    return saveRuntimeGuardrailPolicy(copy);
}

AppRuntimeOverride getAppRuntimePolicyOverride(const std::string &appId) {
    std::lock_guard<std::mutex> lk(g_policyMutex);
    auto it = g_policy.perApp.find(appId);
    if (it != g_policy.perApp.end()) return it->second;
    return {};
}

AppEngineChoice resolveEffectiveEngine(const std::string &appId,
                                       bool isSystemPreset,
                                       bool isOfExclusive,
                                       bool requires32BitCompat,
                                       bool stockSidecarAvailable) {
    if (isOfExclusive || !stockSidecarAvailable) {
        return AppEngineChoice::OpenFalcon;
    }
    RuntimeGuardrailPolicy copy = getRuntimeGuardrailPolicy();
    auto it = copy.perApp.find(appId);
    if (it != copy.perApp.end() && it->second.engine != AppEngineChoice::Auto) {
        return it->second.engine;
    }
    if (requires32BitCompat) {
        return AppEngineChoice::OpenFalcon;
    }
    if (isSystemPreset) {
        return AppEngineChoice::StockSidecar;
    }
    return (copy.thirdPartyPreferEngine == AppEngineChoice::OpenFalcon)
               ? AppEngineChoice::OpenFalcon
               : AppEngineChoice::StockSidecar;
}

GuardrailMode resolveEffectiveGuardrailMode(const std::string &appId) {
    std::lock_guard<std::mutex> lk(g_policyMutex);
    (void)reloadPolicyLocked(false);
    return resolveEffectiveGuardrailModeLocked(appId);
}

GuardrailMode effectiveGuardrailModeForApp(const std::string &appId) {
    if (appId.empty()) {
        return guardrailMode();
    }
    std::lock_guard<std::mutex> lk(g_policyMutex);
    return resolveEffectiveGuardrailModeLocked(appId);
}

std::string activeGuardrailAppId() {
    std::lock_guard<std::mutex> lk(g_policyMutex);
    return g_activeGuardAppId;
}

void setActiveGuardrailAppContext(const std::string &appId,
                                  GuardrailMode effectiveMode,
                                  uint32_t categoryFlags) {
    {
        std::lock_guard<std::mutex> lk(g_policyMutex);
        g_activeGuardAppId = appId;
    }
    g_guardrailMode.store(static_cast<uint8_t>(effectiveMode), std::memory_order_relaxed);
    g_guardrailCategoryFlags.store(categoryFlags & kGuardProtectAllDefault, std::memory_order_relaxed);
}

void setGuardrailVideoBackendSummaryProvider(std::function<std::string()> provider) {
    std::lock_guard<std::mutex> lk(hookProvidersMutex());
    videoSummaryProviderStorage() = std::move(provider);
}

void setGuardrailKmssinkPlaneValidator(KmssinkPlaneValidator validator) {
    std::lock_guard<std::mutex> lk(hookProvidersMutex());
    kmssinkValidatorStorage() = std::move(validator);
}

GuardrailStats getGuardrailStats() {
    std::lock_guard<std::mutex> lk(g_guardMutex);
    return GuardrailStats{
        g_totalBlockedCount,
        g_totalSanitizedCount,
        g_totalWarnedCount,
        g_totalReapedGrabCount,
    };
}

std::vector<GuardrailEventRecord> getRecentGuardrailEvents(size_t maxCount) {
    std::lock_guard<std::mutex> lk(g_guardMutex);
    std::vector<GuardrailEventRecord> out;
    const size_t n = std::min(maxCount, g_guardEvents.size());
    out.reserve(n);
    for (size_t i = 0; i < n; ++i) {
        const auto &e = g_guardEvents[g_guardEvents.size() - 1 - i];
        out.push_back(GuardrailEventRecord{
            e.seq, e.timestampMs, e.appId, e.engine, e.action, e.category, e.api, e.target, e.reason});
    }
    return out;
}

void clearGuardrailEvents() {
    std::lock_guard<std::mutex> lk(g_guardMutex);
    g_guardEvents.clear();
    g_toastedCategories.clear();
}

void setGuardrailToastCallback(GuardrailToastCallback cb) {
    std::lock_guard<std::mutex> lk(g_guardMutex);
    g_toastCb = std::move(cb);
}

GuardrailVerdict classifyShellCommand(const std::string &cmd, const std::string &appId) {
    return classifyShellCommandForPolicy(cmd, guardrailCategoryFlags(), appId);
}

GuardrailVerdict classifyShellCommandForPolicy(const std::string &cmd,
                                               uint32_t categoryFlags,
                                               const std::string & /*appId*/) {
    return classifyShellCommandRules(cmd, categoryFlags, resolveOpenFalconRootDir(),
                                     queryKmssinkValidatorSafe());
}

void setGuardrailProtectedPackageIds(const std::vector<std::string> &ids) {
    std::lock_guard<std::mutex> lk(protectedPkgMutex());
    auto &dst = protectedPkgIdsStorage();
    dst.clear();
    std::unordered_set<std::string> seen;
    auto pushUnique = [&](const std::string &s) {
        if (!s.empty() && seen.insert(s).second) dst.push_back(s);
    };
    for (const auto &id : builtinProtectedSystemPackageIds()) pushUnique(id);
    for (const auto &id : ids) pushUnique(id);
}

bool isProtectedMiniAppPackagePath(const std::string &rawPath, std::string *reasonOut) {
    auto extraPred = [](const std::string &appId) -> bool {
        std::lock_guard<std::mutex> lk(protectedPkgMutex());
        for (const auto &pid : protectedPkgIdsStorage()) {
            if (appId == pid) return true;
        }
        return false;
    };
    return isProtectedMiniAppPackagePathRules(rawPath, extraPred, reasonOut);
}

bool isProtectedSystemMutationPath(const std::string &rawPath, std::string *reasonOut) {
    auto extraPred = [](const std::string &appId) -> bool {
        std::lock_guard<std::mutex> lk(protectedPkgMutex());
        for (const auto &pid : protectedPkgIdsStorage()) {
            if (appId == pid) return true;
        }
        return false;
    };
    return isProtectedSystemMutationPathRules(rawPath, FsGuardSurface::JsOrPluginFs,
                                              resolveOpenFalconRootDir(), extraPred, reasonOut);
}

bool checkFsMutationAllowed(const std::string &appId,
                            const std::string &dataDir,
                            const std::string &apiName,
                            const std::string &rawPath,
                            std::string &outReason,
                            bool recordIfBlocked) {
    if (rawPath.empty()) {
        outReason = "Empty filesystem mutation path";
        return false;
    }
    const GuardrailMode effMode = effectiveGuardrailModeForApp(appId);
    if (effMode == GuardrailMode::Off || (guardrailCategoryFlags() & kGuardProtectSystemFs) == 0) {
        return true;
    }

    std::string canon = guardrailResolveRealOrNearestParent(rawPath);
    if (canon.empty() || canon[0] != '/') {
        canon = guardrailCanonicalizeLexicalPath(rawPath);
    }

    std::string deniedReason;
    (void)isProtectedSystemMutationPath(canon, &deniedReason);

    if (deniedReason.empty() && canon[0] == '/') {
        std::string canonDataDir = dataDir.empty() ? "" : guardrailResolveRealOrNearestParent(dataDir);
        const bool inAllowedRoot =
            (!canonDataDir.empty() && guardrailHasPathPrefix(canon, canonDataDir)) ||
            guardrailHasPathPrefix(canon, "/userdata/miniapp/data/mini_app/data") ||
            guardrailHasPathPrefix(canon, "/userdata/applog") ||
            guardrailHasPathPrefix(canon, "/userdisk") ||
            guardrailHasPathPrefix(canon, "/data") ||
            guardrailHasPathPrefix(canon, "/tmp") ||
            guardrailHasPathPrefix(canon, "/var/tmp");
        if (!inAllowedRoot) {
            deniedReason = "Path outside writable user/app storage roots: '" + canon + "'";
        }
    }

    if (deniedReason.empty()) return true;

    outReason = deniedReason;
    const bool enforcing = (effMode == GuardrailMode::Enforce);
    if (recordIfBlocked) {
        recordGuardrailEvent(appId, "fs_protected", apiName,
                             enforcing ? "blocked" : "warned", canon, deniedReason);
    }
    return !enforcing;
}

void recordGuardrailEvent(const std::string &appId,
                          const std::string &category,
                          const std::string &api,
                          const std::string &action,
                          const std::string &target,
                          const std::string &reason,
                          const std::string &engine) {
    std::string effAppId = appId;
    if (effAppId.empty()) {
        effAppId = activeGuardrailAppId();
    }
    const std::string effEngine = engine.empty() ? std::string("openfalcon") : engine;
    GuardrailToastCallback toastCopy;
    bool shouldToast = false;
    {
        std::lock_guard<std::mutex> lk(g_guardMutex);
        GuardrailEventEntry ev;
        ev.seq = g_nextGuardSeq++;
        ev.timestampMs = guardrailWallNowMs();
        ev.appId = effAppId;
        ev.engine = effEngine;
        ev.category = category;
        ev.api = api;
        ev.action = action;
        ev.target = target;
        ev.reason = reason;
        if (g_guardEvents.size() >= 256) g_guardEvents.pop_front();
        g_guardEvents.push_back(std::move(ev));

        if (action == "blocked") ++g_totalBlockedCount;
        else if (action == "sanitized") ++g_totalSanitizedCount;
        else ++g_totalWarnedCount;

        if ((action == "blocked" || action == "sanitized") && category != "drm_virtualized" && g_toastCb) {
            auto key = std::make_pair(effAppId, category);
            if (g_toastedCategories.insert(key).second) {
                shouldToast = true;
                toastCopy = g_toastCb;
            }
        }
    }

    std::fprintf(stderr, "[OpenFalcon/Guardrail:%s] %s app=%s cat=%s api=%s target=%s reason=%s\n",
                 effEngine.c_str(), action.c_str(), effAppId.c_str(), category.c_str(), api.c_str(),
                 target.c_str(), reason.c_str());
    if (shouldToast && toastCopy) {
        std::string toastMsg = formatToastForCategory(category);
        if (effEngine == "stock") {
            toastMsg += " [Sidecar]";
        }
        toastCopy(toastMsg);
    }
}

int reapStrayInputGrabs(const std::string &callerReason) {
    DIR *dir = ::opendir("/proc");
    if (!dir) return 0;

    int killed = 0;
    const pid_t selfPid = ::getpid();
    struct dirent *de = nullptr;
    while ((de = ::readdir(dir)) != nullptr) {
        if (!std::isdigit(static_cast<unsigned char>(de->d_name[0]))) continue;
        char *endp = nullptr;
        long pidL = std::strtol(de->d_name, &endp, 10);
        if (!endp || *endp != '\0' || pidL <= 1) continue;
        pid_t pid = static_cast<pid_t>(pidL);
        if (pid == selfPid) continue;

        char cmdPath[64];
        std::snprintf(cmdPath, sizeof(cmdPath), "/proc/%ld/cmdline", pidL);
        std::ifstream ifs(cmdPath, std::ios::binary);
        if (!ifs.is_open()) continue;
        std::string raw((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
        if (raw.empty()) continue;
        for (char &ch : raw) {
            if (ch == '\0') ch = ' ';
        }
        if (isInputGrabProcessCmdline(raw)) {
            if (::kill(pid, SIGKILL) == 0) {
                ++killed;
                {
                    std::lock_guard<std::mutex> lk(g_guardMutex);
                    ++g_totalReapedGrabCount;
                }
                recordGuardrailEvent("system", "input_grab", "reapStrayInputGrabs",
                                     "sanitized", truncateStr(raw, 120),
                                     "Killed stray evtest/dualkey process during " + callerReason);
            }
        }
    }
    ::closedir(dir);
    return killed;
}

std::string exportGuardrailSummaryJson() {
    const std::string vbSummary = queryVideoSummarySafe();
    const std::string vhalStats = exportVhalStatsJsonObject();
    std::lock_guard<std::mutex> lk(g_guardMutex);
    return std::string("{\"mode\":\"") + guardrailModeName(guardrailMode()) +
           "\",\"videoBackend\":\"" + jsonEscape(vbSummary) +
           "\",\"blockedCount\":" + std::to_string(g_totalBlockedCount) +
           ",\"sanitizedCount\":" + std::to_string(g_totalSanitizedCount) +
           ",\"warnedCount\":" + std::to_string(g_totalWarnedCount) +
           ",\"eventCount\":" + std::to_string(g_guardEvents.size()) +
           ",\"vhalStats\":" + vhalStats + "}";
}

std::string exportGuardrailDiagJson(size_t tail, bool clear) {
    const std::string vbSummary = queryVideoSummarySafe();
    const std::string vhalStats = exportVhalStatsJsonObject();
    const std::string vhalAudit = exportVhalAuditJsonArray(tail, clear);
    std::lock_guard<std::mutex> lk(g_guardMutex);
    std::string out = "{\"ret\":0,\"code\":0";
    out += ",\"mode\":\"" + std::string(guardrailModeName(guardrailMode())) + "\"";
    out += ",\"videoBackend\":\"" + jsonEscape(vbSummary) + "\"";
    out += ",\"blockedCount\":" + std::to_string(g_totalBlockedCount);
    out += ",\"sanitizedCount\":" + std::to_string(g_totalSanitizedCount);
    out += ",\"warnedCount\":" + std::to_string(g_totalWarnedCount);
    out += ",\"reapedCount\":" + std::to_string(g_totalReapedGrabCount);
    out += ",\"vhalStats\":" + vhalStats;
    out += ",\"vhalAudit\":" + vhalAudit;
    out += ",\"events\":[";
    size_t start = (tail < g_guardEvents.size()) ? (g_guardEvents.size() - tail) : 0;
    for (size_t i = start; i < g_guardEvents.size(); ++i) {
        const auto &e = g_guardEvents[i];
        if (i > start) out += ",";
        out += "{\"seq\":" + std::to_string(e.seq) +
               ",\"tsMs\":" + std::to_string(e.timestampMs) +
               ",\"appId\":\"" + jsonEscape(e.appId) +
               "\",\"engine\":\"" + jsonEscape(e.engine) +
               "\",\"category\":\"" + jsonEscape(e.category) +
               "\",\"api\":\"" + jsonEscape(e.api) +
               "\",\"action\":\"" + jsonEscape(e.action) +
               "\",\"target\":\"" + jsonEscape(e.target) +
               "\",\"reason\":\"" + jsonEscape(e.reason) + "\"}";
    }
    out += "]}";
    if (clear) {
        g_guardEvents.clear();
        g_toastedCategories.clear();
    }
    return out;
}

} // namespace openfalcon
