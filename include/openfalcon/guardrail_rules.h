// SPDX-License-Identifier: MIT
#pragma once

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace openfalcon {

enum GuardrailCategoryFlags : uint32_t {
    kGuardProtectInputGrab     = 1u << 0,
    kGuardProtectSystemFs      = 1u << 1,
    kGuardProtectCoreDaemons   = 1u << 2,
    kGuardProtectDisplayHijack = 1u << 3,
    kGuardProtectAllDefault    = 0x0Fu,
};

struct GuardrailVerdict {
    bool blocked = false;
    bool neutralizeSuccess = false; // Return code=0 empty output instead of failure (e.g. evtest --grab / dualkey)
    std::string category;           // input_grab, drm_hijack, adb_kill, runtime_kill, boot_or_sys_mutation
    std::string target;
    std::string reason;
};

enum class FsGuardSurface : uint8_t {
    JsOrPluginFs = 0,   // JSAPI / CModule / VHAL plugin file writes
    SidecarPreload = 1, // LD_PRELOAD open/open64/openat inside stock libfalcon.so (must allow /dev/snd, /dev/dri, /dev/mali*, /proc, /sys)
};

using KmssinkPlaneValidator = std::function<bool(int planeId)>;
using ExtraProtectedPkgPredicate = std::function<bool(const std::string &appId)>;

// Canonical built-in protected system / shell package IDs shared by runtime, sidecar, and PackageManager.
const std::vector<std::string> &builtinProtectedSystemPackageIds();
bool isBuiltinProtectedSystemPackageId(const std::string &appId);

// Pure path & string helpers (zero QuickJS/JQuick dependencies).
std::string guardrailToLowerAscii(std::string s);
std::string guardrailCanonicalizeLexicalPath(const std::string &raw);
std::string guardrailResolveRealOrNearestParent(const std::string &path);
bool guardrailHasPathPrefix(const std::string &path, const std::string &prefix);
std::string stripBenignShellRedirections(const std::string &lowCmd);
std::string sanitizeKmssinkCommandToFakesink(const std::string &rawCmd);
bool isInputGrabProcessCmdline(const std::string &rawCmdline);

// OpenFalcon runtime self-protection (always enforced even for preset apps in Sidecar).
bool isOpenFalconRuntimeProtectedPath(const std::string &canonPath,
                                      const std::string &customOfRoot,
                                      std::string *reasonOut = nullptr);
bool isOpenFalconRuntimeMutationCommand(const std::string &rawCmd,
                                        const std::string &customOfRoot,
                                        std::string *reasonOut = nullptr);

// Shared shell command classifier (eliminates drift between Host Guardrail, VHAL, and Stock Sidecar).
GuardrailVerdict classifyShellCommandRules(const std::string &cmd,
                                           uint32_t categoryFlags,
                                           const std::string &customOfRoot = "",
                                           const KmssinkPlaneValidator &kmssinkValidator = nullptr);

// Shared filesystem mutation protection.
bool isProtectedMiniAppPackagePathRules(const std::string &rawPath,
                                        const ExtraProtectedPkgPredicate &extraPred,
                                        std::string *reasonOut = nullptr);
bool isProtectedSystemMutationPathRules(const std::string &rawPath,
                                        FsGuardSurface surface,
                                        const std::string &customOfRoot,
                                        const ExtraProtectedPkgPredicate &extraPred,
                                        std::string *reasonOut = nullptr);

} // namespace openfalcon
