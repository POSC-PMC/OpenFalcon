// SPDX-License-Identifier: MIT
#include "openfalcon/platform_config.h"
#include "openfalcon/sidecar_registry.h"
#include "platform_fs_utils.h"

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <dlfcn.h>
#include <string>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

namespace openfalcon {
using platform_internal::dirExists;
using platform_internal::fileExists;
using platform_internal::trimTrailingSlashesLocal;

std::string runtimeDeviceTier(const RuntimePlatformProfile &prof) {
    if (prof.memory.maxIdleBackgroundApps == 0 ||
        prof.memory.jsHeapLimitBytes <= 32ULL * 1024ULL * 1024ULL) {
        return "lite";
    }
    return "pro";
}

std::string resolveFlutterV1AddonDir() {
    return resolveRegisteredAddonDir("compat-flutter-v1");
}

bool isFlutterV1AddonInstalled() {
    return !resolveFlutterV1AddonDir().empty();
}

std::string resolveAddonDir(const std::string &addonId) {
    return resolveRegisteredAddonDir(addonId);
}

bool isMediaMpvV1AddonInstalled() {
    return !resolveAddonDir("media-mpv-v1").empty();
}

long readDeviceMemTotalKB() {
    static long sCached = -2;
    if (sCached != -2) return sCached;
    sCached = -1;
    FILE *fp = ::fopen("/proc/meminfo", "re");
    if (!fp) return -1;
    char line[128] = {};
    while (::fgets(line, sizeof(line), fp)) {
        long kb = 0;
        if (std::sscanf(line, "MemTotal: %ld kB", &kb) == 1 && kb > 0) {
            sCached = kb;
            break;
        }
    }
    ::fclose(fp);
    return sCached;
}

bool hasHeadlessEglRuntime() {
    return resolveGpuRuntimePaths().hasHeadlessEgl;
}

bool supportsNativeGameV1(const RuntimePlatformProfile &prof) {
#if defined(__UCLIBC__)
    (void)prof;
    return false;
#else
    if (prof.boardId == "youdao-r3") return false;
    const long memKb = readDeviceMemTotalKB();
    if (memKb > 0 && memKb < 200 * 1024) return false;
    return true;
#endif
}

bool hasRuntimeCapability(const std::string &cap, bool isGpuAccel, const RuntimePlatformProfile &prof) {
    if (cap == "openfalcon" || cap == "spx" || cap == "virtual_fs" ||
        cap == "fs" || cap == "sqlite" || cap == "zip" || cap == "crypto" ||
        cap == "http" || cap == "kv" || cap == "canvas.2d" ||
        cap == "http.stream" || cap == "http.download" || cap == "zip.pack" ||
        cap == "crypto.sha256" || cap == "crypto.hmac" || cap == "clipboard" ||
        cap == "wakelock" || cap == "dev.inspector" || cap == "dev.shell" || cap == "broadcast" ||
        cap == "ime.prompt" || cap == "intent" || cap == "storage.public" ||
        cap == "canvas.framebuffer" || cap == "input.multitouch" ||
        cap == "audio.sfx" || cap == "game.immersive") {
        return true;
    }
    if (cap == "http.websocket") {
        void *h = RTLD_DEFAULT;
        if (dlsym(h, "curl_easy_send") && dlsym(h, "curl_easy_recv")) return true;
        for (const char *lib : {"libcurl.so.4", "libcurl-gnutls.so.4", "libcurl.so"}) {
            void *lh = dlopen(lib, RTLD_LAZY | RTLD_LOCAL);
            if (lh) {
                bool ok = (dlsym(lh, "curl_easy_send") != nullptr) &&
                          (dlsym(lh, "curl_easy_recv") != nullptr);
                dlclose(lh);
                if (ok) return true;
            }
        }
        return false;
    }
    if (cap == "hand.left" || cap == "grip.flip180") {
        return prof.supportsLeftHandMode;
    }
    if (cap == "gpu.gles2") {
        return isGpuAccel || hasHeadlessEglRuntime();
    }
    if (cap == "canvas.glesBatch") {
        return isGpuAccel;
    }
    if (cap == "gfx.2d_accel") {
        return false;
    }
    if (cap == "ai.aid") {
        return !prof.quirks.useStockJsapiExport;
    }
    if (cap == "background.multiTask") {
        return prof.memory.maxIdleBackgroundApps > 0;
    }
    if (cap == "display.32bpp") {
        return prof.display.drmBpp >= 24;
    }
    if (cap == "runtime.flutter.v1") {
        return (sizeof(void *) == 8) &&
               (runtimeDeviceTier(prof) == "pro") &&
               isFlutterV1AddonInstalled();
    }
    if (cap == "runtime.native_game.v1") {
        return supportsNativeGameV1(prof);
    }
    if (cap == "addon.media.mpv.v1") {
        return (sizeof(void *) == 8) && isMediaMpvV1AddonInstalled();
    }
    return false;
}

std::vector<std::string> listRuntimeCapabilities(bool isGpuAccel, const RuntimePlatformProfile &prof) {
    static const char *const kKnownCaps[] = {
        "openfalcon", "spx", "virtual_fs", "fs", "sqlite", "zip",
        "crypto", "http", "kv", "canvas.2d", "http.stream", "http.download", "http.websocket",
        "zip.pack", "crypto.sha256", "crypto.hmac", "clipboard",
        "wakelock", "dev.inspector", "dev.shell", "broadcast", "ime.prompt",
        "intent", "storage.public",
        "hand.left", "grip.flip180",
        "gpu.gles2", "canvas.glesBatch", "gfx.2d_accel", "ai.aid", "background.multiTask",
        "canvas.framebuffer", "input.multitouch", "audio.sfx", "game.immersive",
        "display.32bpp", "runtime.flutter.v1", "runtime.native_game.v1", "addon.media.mpv.v1"
    };
    std::vector<std::string> out;
    for (const char *c : kKnownCaps) {
        if (hasRuntimeCapability(c, isGpuAccel, prof)) {
            out.emplace_back(c);
        }
    }
    return out;
}

} // namespace openfalcon
