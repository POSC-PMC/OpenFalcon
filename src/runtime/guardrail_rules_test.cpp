// SPDX-License-Identifier: MIT
#include "openfalcon/guardrail.h"
#include "openfalcon/guardrail_rules.h"
#include "openfalcon/vhal.h"

extern "C" {
#include "quickjs.h"
}

#include <cstdio>
#include <cstdlib>
#include <string>
#include <unistd.h>
#include <vector>

namespace JQuick {
int getEnv(std::string &out) {
    out = "x3s_platform";
    return 0;
}
int setCustomEnvInt(const std::string &, int) { return 0; }
int setCustomEnvBool(const std::string &, bool) { return 0; }
int setCustomEnvString(const std::string &, const std::string &) { return 0; }
void setSliderEchoSuppression(bool) {}
} // namespace JQuick

namespace openfalcon {
std::string exportVhalAuditJsonArray(size_t, bool) { return "[]"; }
std::string exportVhalStatsJsonObject() { return "{}"; }
void clearLayoutFontCaches() {}
std::string vhalCurrentAppId() { return "fallback.global.app"; }
} // namespace openfalcon

namespace {

using namespace openfalcon;

int g_failed = 0;

void check(bool cond, const char *label) {
    if (!cond) {
        std::fprintf(stderr, "[FAIL] %s\n", label);
        ++g_failed;
    } else {
        std::printf("[PASS] %s\n", label);
    }
}

void testUnifiedShellDaemonAndInputRules() {
    const uint32_t all = kGuardProtectAllDefault;

    // 1. Unified protected daemon superset (fixes input-event-daemon & bluealsa & surfaceflinger drift)
    for (const char *daemon : {
             "of-agent",
             "weston",
             "surfaceflinger",
             "input-event-daemon",
             "guardian_run",
             "rundictpen",
             "bluealsa",
         }) {
        GuardrailVerdict v = classifyShellCommandRules(std::string("pkill -9 ") + daemon, all);
        check(v.blocked && v.category == "runtime_kill" && v.target == daemon,
              (std::string("runtime_kill blocks ") + daemon).c_str());
    }

    // miniapp direct kill blocked, miniapp_cli reload allowed
    GuardrailVerdict vKillMiniapp = classifyShellCommandRules("killall miniapp", all);
    check(vKillMiniapp.blocked && vKillMiniapp.category == "runtime_kill", "killall miniapp blocked");
    GuardrailVerdict vCli = classifyShellCommandRules("miniapp_cli reload", all);
    check(!vCli.blocked, "miniapp_cli reload allowed");

    // 2. evtest --grab & dualkey always neutralized cleanly (never stripped & leaked)
    for (const char *grabCmd : {
             "evtest --grab /dev/input/event0",
             "setsid sh /data/shota_dualkey.sh",
             "/tmp/loli_dualkey",
             "sh /data/dualkey_final.sh",
         }) {
        GuardrailVerdict v = classifyShellCommandRules(grabCmd, all);
        check(v.blocked && v.neutralizeSuccess && v.category == "input_grab", grabCmd);
    }
    check(isInputGrabProcessCmdline("evtest --grab /dev/input/event1"), "isInputGrabProcessCmdline matches evtest --grab");
    check(!isInputGrabProcessCmdline("evtest /dev/input/event1"), "isInputGrabProcessCmdline ignores passive evtest");

    // 3. Block-device / kernel module / scoped mount rules unified
    for (const char *mutCmd : {
             "dd if=/dev/zero of=/dev/mmcblk0p1 bs=1M count=1",
             "mtd_debug write /dev/mtd0 0 100 /tmp/x",
             "fdisk /dev/mmcblk0",
             "parted /dev/mmcblk0 print",
             "modprobe mali_kbase",
             "insmod /tmp/evil.ko",
             "mount --bind /tmp/fake /usr/bin/bluealsa",
         }) {
        GuardrailVerdict v = classifyShellCommandRules(mutCmd, all);
        check(v.blocked && v.category == "boot_or_sys_mutation", mutCmd);
    }

    // Benign redirections must remain allowed
    GuardrailVerdict vLs = classifyShellCommandRules("ls /oem/YoudaoDictPen/ 2>/dev/null 2>&1", all);
    check(!vLs.blocked, "ls /oem/ 2>/dev/null allowed");

    // Unscoped mount --bind on /tmp user path is NOT blocked (matches host scoping)
    GuardrailVerdict vTmpMount = classifyShellCommandRules("mount --bind /tmp/a /tmp/b", all);
    check(!vTmpMount.blocked, "scoped mount ignores non-system /tmp bind");

    // kmssink sanitization
    const std::string san = sanitizeKmssinkCommandToFakesink(
        "gst-launch-1.0 videotestsrc ! kmssink plane-id=75 sync=false");
    check(san.find("fakesink") != std::string::npos && san.find("kmssink") == std::string::npos &&
              san.find("plane-id=") == std::string::npos,
          "sanitizeKmssinkCommandToFakesink replaces kmssink and strips plane-id");

    // OpenFalcon runtime self-protection
    std::string reason;
    check(isOpenFalconRuntimeProtectedPath("/userdisk/openfalcon/current/libfalcon.so", "/userdisk/openfalcon", &reason),
          "isOpenFalconRuntimeProtectedPath protects /userdisk/openfalcon");
    check(isOpenFalconRuntimeMutationCommand("rm -rf /userdisk/openfalcon/slots", "/userdisk/openfalcon", &reason),
          "isOpenFalconRuntimeMutationCommand catches rm -rf /userdisk/openfalcon");
}

void testFsGuardSurfaceParityAndSafety() {
    auto noExtra = [](const std::string &) { return false; };
    std::string reason;

    // Both surfaces must block /root, debug sockets, packages.json.{tmp,bak}, raw block devices, builtin pkg IDs
    const char *bothBlocked[] = {
        "/root/.ssh/authorized_keys",
        "/tmp/openfalcon-dbg.socket",
        "/var/run/miniapp-dbg.socket",
        "/userdisk/miniapp/data/mini_app/pkg/packages.json",
        "/userdisk/miniapp/data/mini_app/pkg/packages.json.tmp",
        "/userdisk/miniapp/data/mini_app/pkg/packages.json.bak",
        "/userdisk/miniapp/data/mini_app/pkg/8080261207849201/manifest.json",
        "/userdisk/miniapp/data/mini_app/pkg/8001666679481944/a/app.js",
        "/dev/mmcblk0p1",
        "/dev/mtd0",
    };
    for (const char *p : bothBlocked) {
        check(isProtectedSystemMutationPathRules(p, FsGuardSurface::JsOrPluginFs, "/userdisk/openfalcon", noExtra, &reason),
              (std::string("JsOrPluginFs blocks ") + p).c_str());
        check(isProtectedSystemMutationPathRules(p, FsGuardSurface::SidecarPreload, "/userdisk/openfalcon", noExtra, &reason),
              (std::string("SidecarPreload blocks ") + p).c_str());
    }

    // Both surfaces allow mutable app data/ and third-party packages
    const char *bothAllowed[] = {
        "/userdisk/miniapp/data/mini_app/pkg/8080261207849201/data/prefs.json",
        "/userdisk/miniapp/data/mini_app/pkg/com.thirdparty.demo/app.js",
    };
    for (const char *p : bothAllowed) {
        check(!isProtectedSystemMutationPathRules(p, FsGuardSurface::JsOrPluginFs, "/userdisk/openfalcon", noExtra, &reason),
              (std::string("JsOrPluginFs allows ") + p).c_str());
        check(!isProtectedSystemMutationPathRules(p, FsGuardSurface::SidecarPreload, "/userdisk/openfalcon", noExtra, &reason),
              (std::string("SidecarPreload allows ") + p).c_str());
    }

    // Critical LD_PRELOAD safety boundary: SidecarPreload MUST allow char devices, /proc, /sys; JsOrPluginFs blocks them
    const char *sidecarCharDevs[] = {
        "/dev/null",
        "/dev/snd/pcmC0D0p",
        "/dev/mali0",
        "/dev/dri/card0",
        "/sys/class/leds/work/brightness",
    };
    for (const char *p : sidecarCharDevs) {
        check(isProtectedSystemMutationPathRules(p, FsGuardSurface::JsOrPluginFs, "/userdisk/openfalcon", noExtra, &reason),
              (std::string("JsOrPluginFs blocks ") + p).c_str());
        check(!isProtectedSystemMutationPathRules(p, FsGuardSurface::SidecarPreload, "/userdisk/openfalcon", noExtra, &reason),
              (std::string("SidecarPreload permits ") + p).c_str());
    }
}

void testMultiSessionPerAppGuardrailIsolation(const std::string &tmpRoot) {
    ::setenv("OPENFALCON_ROOT", tmpRoot.c_str(), 1);
    ::unsetenv("OPENFALCON_POLICY_PATH");

    const GuardrailMode modeEnforce = GuardrailMode::Enforce;
    const uint32_t allFlags = kGuardProtectAllDefault;
    check(updateGlobalGuardrailPolicy(&modeEnforce, &allFlags, nullptr), "global policy set to Enforce");

    const AppGuardrailChoice fgOff = AppGuardrailChoice::Off;
    const AppGuardrailChoice bgEnforce = AppGuardrailChoice::Enforce;
    check(setAppRuntimePolicyOverride("app.fg.off", nullptr, &fgOff), "app.fg.off override Off");
    check(setAppRuntimePolicyOverride("app.bg.enforce", nullptr, &bgEnforce), "app.bg.enforce override Enforce");

    // Simulate foreground switching to app.fg.off (global atomic g_guardrailMode becomes Off!)
    setActiveGuardrailAppContext("app.fg.off", GuardrailMode::Off, allFlags);
    check(effectiveGuardrailModeForApp("app.fg.off") == GuardrailMode::Off,
          "effectiveGuardrailModeForApp(app.fg.off) == Off");
    check(effectiveGuardrailModeForApp("app.bg.enforce") == GuardrailMode::Enforce,
          "effectiveGuardrailModeForApp(app.bg.enforce) stays Enforce despite foreground Off");
    check(effectiveGuardrailModeForApp("app.bg.inherit") == GuardrailMode::Enforce,
          "effectiveGuardrailModeForApp(app.bg.inherit) uses global Enforce despite foreground Off");

    std::string reason;
    check(checkFsMutationAllowed("app.fg.off", "", "test", "/etc/hosts", reason, false),
          "foreground app.fg.off allowed to bypass FS guard");
    check(!checkFsMutationAllowed("app.bg.enforce", "", "test", "/etc/hosts", reason, false),
          "background app.bg.enforce still blocked from /etc/hosts");
    check(!checkFsMutationAllowed("app.bg.inherit", "", "test", "/etc/hosts", reason, false),
          "background app.bg.inherit still blocked from /etc/hosts");

    // Reverse scenario: foreground is Enforce, background app.fg.off has explicit Off override
    setActiveGuardrailAppContext("app.bg.enforce", GuardrailMode::Enforce, allFlags);
    check(checkFsMutationAllowed("app.fg.off", "", "test", "/etc/hosts", reason, false),
          "app.fg.off keeps Off override while app.bg.enforce is foreground");
}

void testVhalCallerAddressAttribution() {
    vhalResetThreadPluginAppId();
    vhalRegisterModuleAddressRange(0x100000, 0x104000, "com.plugin.alpha");
    vhalRegisterModuleAddressRange(0x200000, 0x204000, "com.plugin.beta");

    check(vhalResolveCallerAppId(reinterpret_cast<const void *>(0x101234)) == "com.plugin.alpha",
          "vhalResolveCallerAppId maps PC inside alpha PT_LOAD");
    // Unmapped PC on same thread (e.g. bounce through compat32 libstdc++) retains thread's plugin owner
    check(vhalResolveCallerAppId(reinterpret_cast<const void *>(0x999999)) == "com.plugin.alpha",
          "vhalResolveCallerAppId retains thread plugin appId on intermediate frames");
    // Switching to beta PC updates attribution
    check(vhalResolveCallerAppId(reinterpret_cast<const void *>(0x200010)) == "com.plugin.beta",
          "vhalResolveCallerAppId switches attribution on beta PC");

    vhalClearModuleAddressRangesForApp("com.plugin.beta");
    check(vhalResolveCallerAppId(reinterpret_cast<const void *>(0x200010)) == "fallback.global.app",
          "vhalClearModuleAddressRangesForApp clears range and thread cache");
}

} // namespace

int main() {
    char tmpl[] = "/tmp/of_guardrail_rules_XXXXXX";
    char *dir = ::mkdtemp(tmpl);
    if (!dir) {
        std::fprintf(stderr, "[FAIL] mkdtemp failed\n");
        return 1;
    }
    const std::string tmpRoot(dir);

    testUnifiedShellDaemonAndInputRules();
    testFsGuardSurfaceParityAndSafety();
    testMultiSessionPerAppGuardrailIsolation(tmpRoot);
    testVhalCallerAddressAttribution();

    (void)::unlink((tmpRoot + "/runtime_guardrail_policy.json").c_str());
    (void)::rmdir(tmpRoot.c_str());

    if (g_failed != 0) {
        std::fprintf(stderr, "guardrail_rules_test FAILED (%d failures)\n", g_failed);
        return 1;
    }
    std::printf("guardrail_rules_test ALL PASSED\n");
    return 0;
}
