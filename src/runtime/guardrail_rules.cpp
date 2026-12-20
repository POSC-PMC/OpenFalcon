// SPDX-License-Identifier: MIT
#include "openfalcon/guardrail_rules.h"

#include <cctype>
#include <climits>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <sstream>
#include <unistd.h>

namespace openfalcon {

namespace {

std::string truncateRuleTarget(const std::string &s, size_t maxLen) {
    if (s.size() <= maxLen) return s;
    return s.substr(0, maxLen) + "...(truncated)";
}

std::string extractFirstShellScriptTarget(const std::string &cmd) {
    std::istringstream iss(cmd);
    std::string tok;
    bool nextIsScript = false;
    while (iss >> tok) {
        if (nextIsScript) {
            if (!tok.empty() && tok[0] != '-') {
                if (tok.size() >= 2 && ((tok.front() == '\'' && tok.back() == '\'') ||
                                        (tok.front() == '"' && tok.back() == '"'))) {
                    tok = tok.substr(1, tok.size() - 2);
                }
                if (!tok.empty() && tok[0] == '/') return tok;
            }
            nextIsScript = false;
        }
        if (tok == "sh" || tok == "/bin/sh" || tok == "bash" || tok == "/bin/bash" || tok == ".") {
            nextIsScript = true;
        }
    }
    return {};
}

std::string expandShellCommandWithScript(const std::string &cmd, std::string *outScriptPath) {
    std::string combined = cmd;
    std::string scriptPath = extractFirstShellScriptTarget(cmd);
    if (outScriptPath) *outScriptPath = scriptPath;
    if (!scriptPath.empty()) {
        std::ifstream ifs(scriptPath, std::ios::binary);
        if (ifs.is_open()) {
            std::string buf(65536, '\0');
            ifs.read(&buf[0], static_cast<std::streamsize>(buf.size()));
            buf.resize(static_cast<size_t>(ifs.gcount()));
            if (!buf.empty()) {
                combined.push_back('\n');
                combined += buf;
            }
        }
    }
    return combined;
}

bool isRawBlockOrFlashDevicePath(const std::string &canon) {
    static constexpr const char *kBlockPrefixes[] = {
        "/dev/mmcblk",
        "/dev/mtd",
        "/dev/nand",
        "/dev/block",
        "/dev/ubi",
    };
    for (const char *pref : kBlockPrefixes) {
        if (canon.compare(0, std::strlen(pref), pref) == 0) {
            return true;
        }
    }
    return false;
}

} // namespace

const std::vector<std::string> &builtinProtectedSystemPackageIds() {
    static const std::vector<std::string> kIds = {
        "openpen-home",
        "openfalcon-sysui",
        "openfalcon-video",
        "8080261207849201",
        "8080222437664451",
        "8080222501178405",
        "8080282888534774",
        "8001666679481944",
        "8080272540443923",
    };
    return kIds;
}

bool isBuiltinProtectedSystemPackageId(const std::string &appId) {
    if (appId.empty()) return false;
    for (const auto &id : builtinProtectedSystemPackageIds()) {
        if (appId == id) return true;
    }
    return false;
}

std::string guardrailToLowerAscii(std::string s) {
    for (char &c : s) {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    return s;
}

std::string guardrailCanonicalizeLexicalPath(const std::string &raw) {
    if (raw.empty()) return {};
    std::vector<std::string> parts;
    size_t i = 0;
    const bool isAbs = (raw[0] == '/');
    while (i <= raw.size()) {
        size_t sl = raw.find('/', i);
        std::string seg = (sl == std::string::npos) ? raw.substr(i) : raw.substr(i, sl - i);
        if (seg == "..") {
            if (!parts.empty()) parts.pop_back();
        } else if (!seg.empty() && seg != ".") {
            parts.push_back(std::move(seg));
        }
        if (sl == std::string::npos) break;
        i = sl + 1;
    }
    std::string out = isAbs ? "/" : "";
    for (size_t k = 0; k < parts.size(); ++k) {
        if (k > 0) out.push_back('/');
        out += parts[k];
    }
    return out;
}

std::string guardrailResolveRealOrNearestParent(const std::string &path) {
    std::string lex = guardrailCanonicalizeLexicalPath(path);
    if (lex.empty() || lex[0] != '/') return lex;
    char resolved[PATH_MAX];
    if (::realpath(lex.c_str(), resolved)) {
        return std::string(resolved);
    }
    std::string cur = lex;
    std::string tail;
    while (cur.size() > 1) {
        size_t sl = cur.rfind('/');
        if (sl == std::string::npos) break;
        std::string seg = cur.substr(sl);
        std::string parent = (sl == 0) ? "/" : cur.substr(0, sl);
        tail = seg + tail;
        if (::realpath(parent.c_str(), resolved)) {
            std::string rp(resolved);
            if (rp == "/") return tail;
            return rp + tail;
        }
        cur = parent;
    }
    return lex;
}

bool guardrailHasPathPrefix(const std::string &path, const std::string &prefix) {
    if (path == prefix) return true;
    if (prefix == "/") return !path.empty() && path[0] == '/';
    return path.size() > prefix.size() &&
           path.compare(0, prefix.size(), prefix) == 0 &&
           path[prefix.size()] == '/';
}

std::string stripBenignShellRedirections(const std::string &low) {
    std::string out = low;
    for (const char *fdDup : {"2>&1", "1>&2", ">&2", ">&1"}) {
        size_t pos = 0;
        const size_t n = std::strlen(fdDup);
        while ((pos = out.find(fdDup, pos)) != std::string::npos) {
            out.replace(pos, n, " ");
        }
    }
    size_t pos = 0;
    while ((pos = out.find('>', pos)) != std::string::npos) {
        size_t start = pos;
        if (start > 0 && (out[start - 1] == '1' || out[start - 1] == '2' || out[start - 1] == '&')) {
            if (start == 1 || std::isspace(static_cast<unsigned char>(out[start - 2])) ||
                out[start - 2] == ';' || out[start - 2] == '|' ||
                out[start - 2] == '&' || out[start - 2] == '(') {
                --start;
            }
        }
        size_t p = pos + 1;
        if (p < out.size() && out[p] == '>') ++p;
        while (p < out.size() && (out[p] == ' ' || out[p] == '\t')) ++p;
        if (out.compare(p, 9, "/dev/null") == 0) {
            size_t end = p + 9;
            if (end == out.size() || std::isspace(static_cast<unsigned char>(out[end])) ||
                out[end] == ';' || out[end] == '|' || out[end] == '&' ||
                out[end] == ')' || out[end] == '"' || out[end] == '\'') {
                out.replace(start, end - start, " ");
                pos = start;
                continue;
            }
        }
        ++pos;
    }
    return out;
}

std::string sanitizeKmssinkCommandToFakesink(const std::string &rawCmd) {
    std::string out = rawCmd;
    size_t kp = out.find("kmssink");
    if (kp != std::string::npos) {
        out.replace(kp, 7, "fakesink");
        size_t pidPos = out.find("plane-id=");
        if (pidPos != std::string::npos) {
            size_t endPos = pidPos;
            while (endPos < out.size() && !std::isspace(static_cast<unsigned char>(out[endPos]))) {
                ++endPos;
            }
            out.erase(pidPos, endPos - pidPos);
        }
    }
    return out;
}

bool isInputGrabProcessCmdline(const std::string &rawCmdline) {
    const std::string low = guardrailToLowerAscii(rawCmdline);
    return (low.find("evtest") != std::string::npos && low.find("--grab") != std::string::npos) ||
           low.find("shota_dualkey") != std::string::npos ||
           low.find("loli_dualkey") != std::string::npos ||
           low.find("dualkey_final.sh") != std::string::npos;
}

bool isOpenFalconRuntimeProtectedPath(const std::string &canonPath,
                                      const std::string &customOfRoot,
                                      std::string *reasonOut) {
    if (canonPath.empty()) return false;
    if (guardrailHasPathPrefix(canonPath, "/userdisk/openfalcon") ||
        guardrailHasPathPrefix(canonPath, "/userdata/openfalcon") ||
        guardrailHasPathPrefix(canonPath, "/data/openfalcon") ||
        (!customOfRoot.empty() && customOfRoot != "/tmp/openfalcon" &&
         guardrailHasPathPrefix(canonPath, customOfRoot))) {
        if (reasonOut) {
            *reasonOut = "Protected OpenFalcon runtime path '" + canonPath + "'";
        }
        return true;
    }
    return false;
}

bool isOpenFalconRuntimeMutationCommand(const std::string &rawCmd,
                                        const std::string &customOfRoot,
                                        std::string *reasonOut) {
    if (rawCmd.empty()) return false;
    const std::string low = guardrailToLowerAscii(expandShellCommandWithScript(rawCmd, nullptr));
    const std::string lowRoot = guardrailToLowerAscii(customOfRoot);
    if (low.find("/userdisk/openfalcon") != std::string::npos ||
        low.find("/userdata/openfalcon") != std::string::npos ||
        low.find("/data/openfalcon") != std::string::npos ||
        (!lowRoot.empty() && lowRoot != "/tmp/openfalcon" && low.find(lowRoot) != std::string::npos)) {
        if (reasonOut) {
            *reasonOut = "Shell command mutates protected OpenFalcon runtime directory";
        }
        return true;
    }
    return false;
}

GuardrailVerdict classifyShellCommandRules(const std::string &cmd,
                                           uint32_t categoryFlags,
                                           const std::string &customOfRoot,
                                           const KmssinkPlaneValidator &kmssinkValidator) {
    GuardrailVerdict out;
    if (cmd.empty()) return out;

    std::string scriptPath;
    const std::string combined = expandShellCommandWithScript(cmd, &scriptPath);
    const std::string low = guardrailToLowerAscii(combined);

    // 1. Exclusive evdev grab / dualkey button hijacking (unified: always neutralize cleanly)
    if ((categoryFlags & kGuardProtectInputGrab) != 0 && isInputGrabProcessCmdline(low)) {
        out.blocked = true;
        out.neutralizeSuccess = true;
        out.category = "input_grab";
        out.target = scriptPath.empty() ? "evtest --grab" : scriptPath;
        out.reason = "Exclusive input device grab (evtest --grab / dualkey daemon) can permanently disable HOME/POWER keys";
        return out;
    }

    // 2. Killing ADB / SSH recovery paths
    if ((categoryFlags & kGuardProtectCoreDaemons) != 0 &&
        (((low.find("pkill") != std::string::npos || low.find("killall") != std::string::npos ||
           low.find("kill ") != std::string::npos) &&
          (low.find("adbd") != std::string::npos || low.find("sshd") != std::string::npos ||
           low.find("remote_debug") != std::string::npos)) ||
         (low.find("rm ") != std::string::npos && low.find(".adb_auth_verified") != std::string::npos))) {
        out.blocked = true;
        out.category = "adb_kill";
        out.target = "adbd/sshd";
        out.reason = "Killing adbd/sshd or removing ADB auth marker severs device recovery";
        return out;
    }

    // 3. Killing active UI/runtime/compositor/input/audio daemons (unified superset list)
    const bool isSafeMiniappRestart =
        (low.find("miniapp_cli ") != std::string::npos &&
         low.find("pkill") == std::string::npos &&
         low.find("killall") == std::string::npos);
    if ((categoryFlags & kGuardProtectCoreDaemons) != 0 && !isSafeMiniappRestart &&
        (low.find("pkill") != std::string::npos || low.find("killall") != std::string::npos)) {
        static constexpr const char *kProtectedDaemons[] = {
            "of-agent",
            "weston",
            "surfaceflinger",
            "input-event-daemon",
            "guardian_run",
            "rundictpen",
            "bluealsa",
        };
        for (const char *proc : kProtectedDaemons) {
            if (low.find(proc) != std::string::npos) {
                out.blocked = true;
                out.category = "runtime_kill";
                out.target = proc;
                out.reason = std::string("Killing critical system/runtime daemon '") + proc + "' risks black screen";
                return out;
            }
        }
        if (low.find("miniapp") != std::string::npos && low.find("miniapp_cli") == std::string::npos) {
            out.blocked = true;
            out.category = "runtime_kill";
            out.target = "miniapp";
            out.reason = "Killing miniapp runtime directly risks UI black screen";
            return out;
        }
    }

    // 4. Hardcoded kmssink DRM overlay hijack
    if ((categoryFlags & kGuardProtectDisplayHijack) != 0 &&
        low.find("kmssink") != std::string::npos) {
        int planeId = -1;
        size_t pos = low.find("plane-id=");
        if (pos != std::string::npos) {
            planeId = std::atoi(low.c_str() + pos + 9);
        }
        const bool planeSafe = kmssinkValidator && kmssinkValidator(planeId);
        if (!planeSafe) {
            out.blocked = true;
            out.category = "drm_hijack";
            out.target = (planeId >= 0) ? ("kmssink plane-id=" + std::to_string(planeId)) : "kmssink";
            out.reason = (planeId >= 0)
                             ? ("Unsupported or unsafe DRM plane-id=" + std::to_string(planeId) + " for kmssink")
                             : "kmssink DRM overlay is unsafe under compositor";
            return out;
        }
    }

    if ((categoryFlags & kGuardProtectDisplayHijack) != 0) {
        static constexpr const char *kDrmConflictProcs[] = {
            "pen-gpu-owner", "browser-supervisor", "pen_browser", "scp-web-host",
            "retro-wrap", "gbaplayer2", "nesplayer", "gbplayer",
        };
        for (const char *drmProc : kDrmConflictProcs) {
            if (low.find(drmProc) != std::string::npos) {
                out.blocked = true;
                out.category = "drm_hijack";
                out.target = drmProc;
                out.reason = "Standalone DRM-master compositor/display binary conflicts with active OpenFalcon display controller";
                return out;
            }
        }
    }

    // 5a. Block-device / kernel module / system remount mutation
    if ((categoryFlags & kGuardProtectCoreDaemons) != 0 &&
        (low.find("of=/dev/mmcblk") != std::string::npos ||
         low.find("of=/dev/mtd") != std::string::npos ||
         low.find("flashcp") != std::string::npos ||
         low.find("nandwrite") != std::string::npos ||
         low.find("mtd_debug") != std::string::npos ||
         low.find("mkfs") != std::string::npos ||
         low.find("fdisk ") != std::string::npos ||
         low.find("parted ") != std::string::npos ||
         low.find("insmod ") != std::string::npos ||
         low.find("rmmod ") != std::string::npos ||
         low.find("modprobe ") != std::string::npos ||
         (low.find("mount ") != std::string::npos &&
          (low.find("--bind") != std::string::npos || low.find("remount,rw") != std::string::npos) &&
          (low.find("/usr") != std::string::npos || low.find("/etc") != std::string::npos ||
           low.find("/oem") != std::string::npos || low.find("/lib") != std::string::npos ||
           low.find("/system") != std::string::npos || low.find("/boot") != std::string::npos)))) {
        out.blocked = true;
        out.category = "boot_or_sys_mutation";
        out.target = truncateRuleTarget(cmd, 120);
        out.reason = "Destructive block-device, kernel-module, or system mount mutation";
        return out;
    }

    // 5b. Boot script / system partition / OpenFalcon / package registry mutation
    const std::string lowRedir = stripBenignShellRedirections(low);
    const std::string lowRoot = guardrailToLowerAscii(customOfRoot);
    if ((categoryFlags & kGuardProtectSystemFs) != 0 &&
        (low.find("/userdisk/skip_re") != std::string::npos ||
         low.find("/userdisk/openfalcon") != std::string::npos ||
         low.find("/userdata/openfalcon") != std::string::npos ||
         low.find("/data/openfalcon") != std::string::npos ||
         (!lowRoot.empty() && lowRoot != "/tmp/openfalcon" && low.find(lowRoot) != std::string::npos) ||
         low.find("/userdisk/.openpenos_root") != std::string::npos ||
         low.find("my_bluealsa") != std::string::npos ||
         low.find("/etc/hosts") != std::string::npos ||
         ((low.find("cp ") != std::string::npos || low.find("mv ") != std::string::npos ||
           low.find("rm ") != std::string::npos || low.find("chmod ") != std::string::npos ||
           low.find("tee ") != std::string::npos || low.find("ln ") != std::string::npos ||
           lowRedir.find('>') != std::string::npos) &&
          (low.find("/oem/") != std::string::npos || low.find("/etc/") != std::string::npos ||
           low.find("/usr/") != std::string::npos || low.find("/boot/") != std::string::npos ||
           low.find("packages.json") != std::string::npos)))) {
        out.blocked = true;
        out.category = "boot_or_sys_mutation";
        out.target = truncateRuleTarget(cmd, 120);
        out.reason = "Shell command mutates protected system directory, boot hook, or package registry";
        return out;
    }

    return out;
}

bool isProtectedMiniAppPackagePathRules(const std::string &rawPath,
                                        const ExtraProtectedPkgPredicate &extraPred,
                                        std::string *reasonOut) {
    if (rawPath.empty()) return false;
    std::string p = rawPath;
    while (p.size() > 1 && p.back() == '/') p.pop_back();
    static constexpr const char *kRoots[] = {
        "/userdisk/miniapp/data/mini_app/pkg/",
        "/userdisk/secondary/miniapp/data/mini_app/pkg/",
        "/userdata/miniapp/data/mini_app/pkg/",
    };
    for (const char *root : kRoots) {
        const size_t rlen = std::strlen(root);
        if (p.compare(0, rlen, root) != 0) continue;
        std::string rest = p.substr(rlen);
        if (rest == "packages.json" || rest == "packages.json.tmp" || rest == "packages.json.bak") {
            if (reasonOut) *reasonOut = "protected stock package registry: " + rawPath;
            return true;
        }
        size_t sl = rest.find('/');
        std::string appId = (sl == std::string::npos) ? rest : rest.substr(0, sl);
        std::string sub = (sl == std::string::npos) ? std::string() : rest.substr(sl + 1);
        // Preserve mutable app data (<pkgRoot>/<id>/data/...).
        if (sub == "data" || sub.compare(0, 5, "data/") == 0) {
            return false;
        }
        if (isBuiltinProtectedSystemPackageId(appId) || (extraPred && extraPred(appId))) {
            if (reasonOut) *reasonOut = "protected system MiniApp package dir: " + rawPath;
            return true;
        }
    }
    return false;
}

bool isProtectedSystemMutationPathRules(const std::string &rawPath,
                                        FsGuardSurface surface,
                                        const std::string &customOfRoot,
                                        const ExtraProtectedPkgPredicate &extraPred,
                                        std::string *reasonOut) {
    if (isProtectedMiniAppPackagePathRules(rawPath, extraPred, reasonOut)) {
        return true;
    }
    std::string canon = guardrailResolveRealOrNearestParent(rawPath);
    if (canon.empty() || canon[0] != '/') {
        canon = guardrailCanonicalizeLexicalPath(rawPath);
    }

    if (isOpenFalconRuntimeProtectedPath(canon, customOfRoot, reasonOut)) {
        return true;
    }

    static constexpr const char *kCommonProtectedPrefixes[] = {
        "/oem", "/usr", "/etc", "/lib", "/lib64", "/bin", "/sbin", "/boot",
        "/system", "/root",
        "/userdisk/.openpenos_root",
        "/userdisk/.cache_sys",
        "/userdisk/skip_re",
    };
    for (const char *pref : kCommonProtectedPrefixes) {
        if (guardrailHasPathPrefix(canon, pref)) {
            if (reasonOut) *reasonOut = std::string("Protected system/runtime path '") + canon + "'";
            return true;
        }
    }

    if (surface == FsGuardSurface::JsOrPluginFs) {
        static constexpr const char *kJsOnlyPrefixes[] = {"/dev", "/proc", "/sys"};
        for (const char *pref : kJsOnlyPrefixes) {
            if (guardrailHasPathPrefix(canon, pref)) {
                if (reasonOut) *reasonOut = std::string("Protected system/runtime path '") + canon + "'";
                return true;
            }
        }
    } else {
        // Sidecar LD_PRELOAD must permit char devices (/dev/null, /dev/snd/*, /dev/dri/*, /dev/mali*),
        // /proc/*, and /sys/*, while still blocking raw block/flash device writes.
        if (isRawBlockOrFlashDevicePath(canon)) {
            if (reasonOut) *reasonOut = "Protected raw block/flash device '" + canon + "'";
            return true;
        }
    }

    const std::string low = guardrailToLowerAscii(canon);
    if (low.rfind("/packages.json") != std::string::npos ||
        low.rfind("/local_packages.json") != std::string::npos ||
        low.rfind("/local_packages_thirdparty.json") != std::string::npos ||
        canon == "/tmp/openfalcon-dbg.socket" ||
        canon == "/var/run/miniapp-dbg.socket" ||
        canon == "/run/miniapp-dbg.socket" ||
        canon == "/tmp/.adb_auth_verified" ||
        canon == "/data/shota_dualkey.sh" ||
        canon == "/data/my_bluealsa") {
        if (reasonOut) *reasonOut = "Protected runtime/package control file '" + canon + "'";
        return true;
    }
    return false;
}

} // namespace openfalcon
