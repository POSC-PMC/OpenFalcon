// SPDX-License-Identifier: MIT
#include "openfalcon/platform_config.h"
#include "openfalcon/device_identity.h"
#include "openfalcon/intent_broker.h"
#include "platform_fs_utils.h"

#include <algorithm>
#include <cctype>
#include <cstdio>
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
using platform_internal::mkdirsLocal;
using platform_internal::normalizeClampedRelPath;
using platform_internal::readWholeFile;
using platform_internal::toLowerAsciiLocal;
using platform_internal::trimTrailingSlashesLocal;

std::string resolveAppDataDirectory(const std::string &appId, const std::string &workspaceDir) {
    auto withTrailingSlash = [](std::string p) -> std::string {
        if (!p.empty() && p.back() != '/') p.push_back('/');
        return p;
    };
    std::string ws = workspaceDir;
    while (ws.size() > 1 && ws.back() == '/') ws.pop_back();
    if (ws.size() > 2) {
        std::string tail = ws.substr(ws.size() - 2);
        if (tail == "/a" || tail == "/b") {
            std::string candidate = ws.substr(0, ws.size() - 2) + "/data";
            if (dirExists(candidate)) {
                return withTrailingSlash(candidate);
            }
        }
    }
    if (appId.empty()) return {};
    const auto &prof = activeDeviceProfile();

    // Prefer sibling .../mini_app/data/<appId> matching the partition of workspaceDir when present
    if (!ws.empty()) {
        size_t pkgPos = ws.find("/mini_app/pkg/");
        if (pkgPos != std::string::npos) {
            std::string partDataBase = ws.substr(0, pkgPos) + "/mini_app/data";
            if (dirExists(partDataBase)) {
                return withTrailingSlash(partDataBase + "/" + appId);
            }
        }
    }

    for (const auto &extraRoot : prof.storage.extraAppDataRoots) {
        if (extraRoot.empty()) continue;
        std::string r = extraRoot;
        while (r.size() > 1 && r.back() == '/') r.pop_back();
        if (dirExists(r + "/" + appId)) {
            return withTrailingSlash(r + "/" + appId);
        }
    }

    std::string root = prof.storage.appDataRoot.empty()
                           ? std::string("/userdisk/miniapp/data/mini_app/data")
                           : prof.storage.appDataRoot;
    while (root.size() > 1 && root.back() == '/') root.pop_back();
    if (prof.quirks.readOnlyStockFs && !dirExists(root)) {
        for (const auto &extraRoot : prof.storage.extraAppDataRoots) {
            if (extraRoot.empty()) continue;
            std::string r = extraRoot;
            while (r.size() > 1 && r.back() == '/') r.pop_back();
            if (dirExists(r)) {
                return withTrailingSlash(r + "/" + appId);
            }
        }
    }
    return withTrailingSlash(root + "/" + appId);
}

namespace {

std::string sanitizeIdSegment(const std::string &id) {
    if (id.empty()) return "_default";
    std::string out;
    out.reserve(id.size());
    for (unsigned char c : id) {
        if (std::isalnum(c) || c == '.' || c == '-' || c == '_') {
            out.push_back(static_cast<char>(c));
        } else {
            out.push_back('_');
        }
    }
    return out.empty() ? "_default" : out;
}

} // namespace

std::string resolveAppTempDirectory(const std::string &appId, const RuntimePlatformProfile &prof) {
    std::string baseTmp = trimTrailingSlashesLocal(prof.storage.tempDir.empty() ? "/tmp" : prof.storage.tempDir);
    std::string dir = baseTmp + "/of_tmp/" + sanitizeIdSegment(appId);
    mkdirsLocal(dir);
    return dir;
}

std::string resolveSharedStorageDirectory(const RuntimePlatformProfile &prof) {
    if (!prof.storage.sharedDir.empty()) {
        std::string d = trimTrailingSlashesLocal(prof.storage.sharedDir);
        mkdirsLocal(d);
        return d;
    }
    if (dirExists("/userdisk")) {
        std::string d = "/userdisk/shared";
        mkdirsLocal(d);
        return d;
    }
    std::string baseTmp = trimTrailingSlashesLocal(prof.storage.tempDir.empty() ? "/tmp" : prof.storage.tempDir);
    std::string fallback = baseTmp + "/openfalcon-shared";
    mkdirsLocal(fallback);
    return fallback;
}

bool isBlockedUserStorageTopEntry(const std::string &name) {
    if (name.empty() || name[0] == '.') return true;
    std::string low = toLowerAsciiLocal(name);
    static constexpr const char *const kBlocked[] = {
        "openfalcon",
        "miniapp",
        "secondary",
        "corefile",
        "database",
        "pstore",
        "pstore_perf.log",
        "swap",
        "uresource",
        "lost+found",
        "denial",
        "loli",
        "loliapp",
        "shota",
        "shotaapp",
        "aspchat",
        "bch",
        "skip_re",
        "openpenos-boot.sh",
    };
    for (const char *b : kBlocked) {
        if (low == b) return true;
    }
    return false;
}

std::string resolveUserStorageDirectory(const RuntimePlatformProfile &prof) {
    if (const char *envDir = std::getenv("OPENFALCON_STORAGE_DIR")) {
        if (envDir[0]) {
            std::string d = trimTrailingSlashesLocal(envDir);
            mkdirsLocal(d);
            return d;
        }
    }
    if (!prof.storage.userStorageDir.empty()) {
        std::string d = trimTrailingSlashesLocal(prof.storage.userStorageDir);
        mkdirsLocal(d);
        return d;
    }
    if (dirExists("/userdisk")) {
        return "/userdisk";
    }
    std::string baseTmp = trimTrailingSlashesLocal(prof.storage.tempDir.empty() ? "/tmp" : prof.storage.tempDir);
    std::string fallback = baseTmp + "/openfalcon-storage";
    mkdirsLocal(fallback);
    return fallback;
}

std::string resolveOpenFalconRootDir() {
    if (const char *envRoot = std::getenv("OPENFALCON_ROOT"); envRoot && envRoot[0]) {
        std::string r(envRoot);
        while (r.size() > 1 && r.back() == '/') r.pop_back();
        if (!r.empty()) return r;
    }
    static constexpr const char *kRootDirs[] = {
        "/userdisk/openfalcon",
        "/userdata/openfalcon",
        "/data/openfalcon",
    };
    for (const char *d : kRootDirs) {
        if (dirExists(d) && ::access(d, W_OK) == 0) {
            return std::string(d);
        }
    }
    for (const char *d : kRootDirs) {
        if (dirExists(d)) {
            return std::string(d);
        }
    }
    static constexpr const char *kParentMounts[] = {
        "/userdisk",
        "/userdata",
        "/data",
    };
    for (const char *p : kParentMounts) {
        if (dirExists(p) && ::access(p, W_OK) == 0) {
            return std::string(p) + "/openfalcon";
        }
    }
    return "/tmp/openfalcon";
}

std::string resolveConfigStorageDirectory(const RuntimePlatformProfile &prof) {
    if (const char *envDir = std::getenv("OPENFALCON_CONFIG_DIR")) {
        if (envDir[0]) {
            std::string d = trimTrailingSlashesLocal(envDir);
            mkdirsLocal(d);
            return d;
        }
    }
    const std::string root = resolveOpenFalconRootDir();
    if (root != "/tmp/openfalcon") {
        std::string d = root + "/config";
        mkdirsLocal(d);
        if (dirExists(d)) {
            return d;
        }
    }
    std::string baseTmp = trimTrailingSlashesLocal(prof.storage.tempDir.empty() ? "/tmp" : prof.storage.tempDir);
    std::string fallback = baseTmp + "/openfalcon-config";
    mkdirsLocal(fallback);
    return fallback;
}

std::string resolveVirtualUriPath(const std::string &uriOrPath,
                                  const std::string &workspaceDir,
                                  const std::string &dataDir,
                                  const std::string &appId,
                                  bool *outIsVirtual,
                                  bool *outReadOnly) {
    if (outIsVirtual) *outIsVirtual = false;
    if (outReadOnly) *outReadOnly = false;
    if (uriOrPath.empty()) return {};

    auto joinRootAndSub = [](const std::string &root, const std::string &rawSub) -> std::string {
        std::string cleanRoot = trimTrailingSlashesLocal(root.empty() ? "." : root);
        std::string normSub;
        normalizeClampedRelPath(rawSub, normSub, false);
        return normSub.empty() ? cleanRoot : (cleanRoot + "/" + normSub);
    };

    if (uriOrPath.rfind("app://", 0) == 0) {
        if (outIsVirtual) *outIsVirtual = true;
        if (outReadOnly) *outReadOnly = true;
        return joinRootAndSub(workspaceDir, uriOrPath.substr(6));
    }
    if (uriOrPath.rfind("data://", 0) == 0) {
        if (outIsVirtual) *outIsVirtual = true;
        std::string effData = dataDir.empty() ? resolveAppDataDirectory(appId, workspaceDir) : dataDir;
        mkdirsLocal(effData);
        return joinRootAndSub(effData, uriOrPath.substr(7));
    }
    if (uriOrPath.rfind("tmp://", 0) == 0) {
        if (outIsVirtual) *outIsVirtual = true;
        return joinRootAndSub(resolveAppTempDirectory(appId), uriOrPath.substr(6));
    }
    if (uriOrPath.rfind("shared://", 0) == 0) {
        if (outIsVirtual) *outIsVirtual = true;
        return joinRootAndSub(resolveSharedStorageDirectory(), uriOrPath.substr(9));
    }
    if (uriOrPath.rfind("storage://", 0) == 0) {
        if (outIsVirtual) *outIsVirtual = true;
        std::string normSub;
        if (!normalizeClampedRelPath(uriOrPath.substr(10), normSub, /*rejectParentEscape=*/true)) {
            return {};
        }
        std::string root = trimTrailingSlashesLocal(resolveUserStorageDirectory());
        if (normSub.empty()) {
            return root;
        }
        size_t sl = normSub.find('/');
        std::string topSeg = (sl == std::string::npos) ? normSub : normSub.substr(0, sl);
        if (isBlockedUserStorageTopEntry(topSeg)) {
            return {};
        }
        return root + "/" + normSub;
    }
    if (uriOrPath.rfind("grant://", 0) == 0) {
        return IntentBroker::instance().resolveGrantUriPath(appId, uriOrPath, outIsVirtual, outReadOnly);
    }
    return uriOrPath;
}

} // namespace openfalcon
