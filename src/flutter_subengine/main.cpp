// SPDX-License-Identifier: MIT
// Standalone OpenFalcon Flutter Sidecar Embedder (`flutter_subengine`)
// Compile-time deps: ONLY libc / libstdc++ / dl / pthread / m + single header flutter_embedder.h.
// Graphics & Flutter engine symbols are loaded dynamically at startup via dlopen().

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "flutter_embedder.h"
#include "openfalcon/subengine_ipc.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <dlfcn.h>
#include <elf.h>
#include <fcntl.h>
#include <map>
#include <mutex>
#include <poll.h>
#include <pthread.h>
#include <queue>
#include <set>
#include <string>
#include <sys/eventfd.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

#if defined(__aarch64__) || defined(__ARM_NEON)
#include <arm_neon.h>
#endif

namespace {

// Self-contained minimal EGL & GLES2/3 types/constants (zero external GL headers).
using OfEglDisplay = void *;
using OfEglConfig = void *;
using OfEglContext = void *;
using OfEglSurface = void *;
using OfEglNativeDisplay = void *;
using OfEglNativeWindow = void *;
using OfEglBool = unsigned int;
using OfEglInt = int;
using OfEglEnum = unsigned int;
using OfGlUint = unsigned int;
using OfGlInt = int;
using OfGlSizei = int;
using OfGlEnum = unsigned int;
using OfGlBoolean = unsigned char;

constexpr OfEglDisplay kEglNoDisplay = nullptr;
constexpr OfEglContext kEglNoContext = nullptr;
constexpr OfEglSurface kEglNoSurface = nullptr;
constexpr OfEglNativeDisplay kEglDefaultDisplay = nullptr;
constexpr OfEglBool kEglFalse = 0;
constexpr OfEglBool kEglTrue = 1;
constexpr OfEglEnum kEglOpenGlEsApi = 0x30A0u;
constexpr OfEglInt kEglSurfaceType = 0x3033;
constexpr OfEglInt kEglPbufferBit = 0x0001;
constexpr OfEglInt kEglRenderableType = 0x3040;
constexpr OfEglInt kEglOpenGlEs2Bit = 0x0004;
constexpr OfEglInt kEglOpenGlEs3BitKhr = 0x0040;
constexpr OfEglInt kEglRedSize = 0x3024;
constexpr OfEglInt kEglGreenSize = 0x3023;
constexpr OfEglInt kEglBlueSize = 0x3022;
constexpr OfEglInt kEglAlphaSize = 0x3021;
constexpr OfEglInt kEglStencilSize = 0x3026;
constexpr OfEglInt kEglDepthSize = 0x3025;
constexpr OfEglInt kEglWidth = 0x3057;
constexpr OfEglInt kEglHeight = 0x3056;
constexpr OfEglInt kEglExtensions = 0x3055;
constexpr OfEglInt kEglContextClientVersion = 0x3098;
constexpr OfEglInt kEglNone = 0x3038;
constexpr OfEglEnum kEglPlatformGbmKhr = 0x31D7u;
constexpr OfEglEnum kEglPlatformWaylandKhr = 0x31D8u;
constexpr OfEglEnum kEglPlatformSurfacelessMesa = 0x31DDu;
constexpr OfEglEnum kEglLinuxDmaBufExt = 0x3270u;
constexpr OfEglInt kEglLinuxDrmFourccExt = 0x3271;
constexpr OfEglInt kEglDmaBufPlane0FdExt = 0x3272;
constexpr OfEglInt kEglDmaBufPlane0OffsetExt = 0x3273;
constexpr OfEglInt kEglDmaBufPlane0PitchExt = 0x3274;
constexpr OfEglEnum kEglSyncFenceKhr = 0x30F9u;
constexpr OfEglInt kEglSyncFlushCommandsBitKhr = 0x0001;
constexpr OfEglEnum kEglSyncNativeFenceAndroid = 0x3144u;
constexpr OfEglInt kEglSyncNativeFenceFdAndroid = 0x3145;
constexpr OfEglInt kEglNoNativeFenceFdAndroid = -1;
constexpr OfGlEnum kGlBgraExt = 0x80E1u;

struct OfDrmModeCreateDumb {
    uint32_t height;
    uint32_t width;
    uint32_t bpp;
    uint32_t flags;
    uint32_t handle;
    uint32_t pitch;
    uint64_t size;
};
static_assert(offsetof(OfDrmModeCreateDumb, height) == 0, "height must be at offset 0");
static_assert(offsetof(OfDrmModeCreateDumb, width) == 4, "width must be at offset 4");
static_assert(sizeof(OfDrmModeCreateDumb) == 32, "OfDrmModeCreateDumb size mismatch");

struct OfDrmModeDestroyDumb {
    uint32_t handle;
};
static_assert(sizeof(OfDrmModeDestroyDumb) == 4, "OfDrmModeDestroyDumb size mismatch");

struct OfDrmPrimeHandle {
    uint32_t handle;
    uint32_t flags;
    int32_t fd;
};
static_assert(sizeof(OfDrmPrimeHandle) == 12, "OfDrmPrimeHandle size mismatch");

constexpr unsigned long kOfDrmIoctlModeCreateDumb = _IOWR('d', 0xB2, OfDrmModeCreateDumb);
constexpr unsigned long kOfDrmIoctlModeDestroyDumb = _IOWR('d', 0xB4, OfDrmModeDestroyDumb);
constexpr unsigned long kOfDrmIoctlPrimeHandleToFd = _IOWR('d', 0x2D, OfDrmPrimeHandle);

constexpr OfGlEnum kGlFramebuffer = 0x8D40u;
constexpr OfGlEnum kGlRenderbuffer = 0x8D41u;
constexpr OfGlEnum kGlColorAttachment0 = 0x8CE0u;
constexpr OfGlEnum kGlDepthAttachment = 0x8D00u;
constexpr OfGlEnum kGlStencilAttachment = 0x8D20u;
constexpr OfGlEnum kGlFramebufferComplete = 0x8CD5u;
constexpr OfGlEnum kGlTexture2d = 0x0DE1u;
constexpr OfGlEnum kGlTextureMinFilter = 0x2801u;
constexpr OfGlEnum kGlTextureMagFilter = 0x2800u;
constexpr OfGlEnum kGlTextureWrapS = 0x2802u;
constexpr OfGlEnum kGlTextureWrapT = 0x2803u;
constexpr OfGlInt kGlLinear = 0x2601;
constexpr OfGlInt kGlClampToEdge = 0x812F;
constexpr OfGlEnum kGlRgba = 0x1908u;
constexpr OfGlEnum kGlUnsignedByte = 0x1401u;
constexpr OfGlEnum kGlStencilIndex8 = 0x8D48u;
constexpr OfGlEnum kGlDepth24Stencil8 = 0x88F0u;
constexpr OfGlEnum kGlPackAlignment = 0x0CF5u;
constexpr OfGlEnum kGlVendor = 0x1F00u;
constexpr OfGlEnum kGlRenderer = 0x1F01u;
constexpr OfGlEnum kGlVersion = 0x1F02u;
constexpr OfGlEnum kGlExtensions = 0x1F03u;
constexpr OfGlEnum kGlNumExtensions = 0x821Du;
constexpr OfGlEnum kGlShadingLanguageVersion = 0x8B8Cu;

struct EglProcs {
    OfEglDisplay (*getDisplay)(OfEglNativeDisplay) = nullptr;
    OfEglDisplay (*getPlatformDisplay)(OfEglEnum, void *, const intptr_t *) = nullptr;
    OfEglDisplay (*getPlatformDisplayExt)(OfEglEnum, void *, const OfEglInt *) = nullptr;
    OfEglBool (*initialize)(OfEglDisplay, OfEglInt *, OfEglInt *) = nullptr;
    OfEglBool (*terminate)(OfEglDisplay) = nullptr;
    const char *(*queryString)(OfEglDisplay, OfEglInt) = nullptr;
    OfEglBool (*bindApi)(OfEglEnum) = nullptr;
    OfEglBool (*chooseConfig)(OfEglDisplay, const OfEglInt *, OfEglConfig *, OfEglInt, OfEglInt *) = nullptr;
    OfEglSurface (*createPbufferSurface)(OfEglDisplay, OfEglConfig, const OfEglInt *) = nullptr;
    OfEglBool (*destroySurface)(OfEglDisplay, OfEglSurface) = nullptr;
    OfEglContext (*createContext)(OfEglDisplay, OfEglConfig, OfEglContext, const OfEglInt *) = nullptr;
    OfEglBool (*destroyContext)(OfEglDisplay, OfEglContext) = nullptr;
    OfEglBool (*makeCurrent)(OfEglDisplay, OfEglSurface, OfEglSurface, OfEglContext) = nullptr;
    OfEglInt (*getError)() = nullptr;
    void *(*getProcAddress)(const char *) = nullptr;
    void *(*createImageKhr)(OfEglDisplay, OfEglContext, OfEglEnum, void *, const OfEglInt *) = nullptr;
    OfEglBool (*destroyImageKhr)(OfEglDisplay, void *) = nullptr;
    void *(*createSyncKhr)(OfEglDisplay, OfEglEnum, const OfEglInt *) = nullptr;
    OfEglBool (*destroySyncKhr)(OfEglDisplay, void *) = nullptr;
    OfEglInt (*clientWaitSyncKhr)(OfEglDisplay, void *, OfEglInt, uint64_t) = nullptr;
    int (*dupNativeFenceFdAndroid)(OfEglDisplay, void *) = nullptr;
};

struct GlesProcs {
    void (*genFramebuffers)(OfGlSizei, OfGlUint *) = nullptr;
    void (*deleteFramebuffers)(OfGlSizei, const OfGlUint *) = nullptr;
    void (*bindFramebuffer)(OfGlEnum, OfGlUint) = nullptr;
    void (*framebufferTexture2d)(OfGlEnum, OfGlEnum, OfGlEnum, OfGlUint, OfGlInt) = nullptr;
    void (*framebufferRenderbuffer)(OfGlEnum, OfGlEnum, OfGlEnum, OfGlUint) = nullptr;
    OfGlEnum (*checkFramebufferStatus)(OfGlEnum) = nullptr;
    void (*genTextures)(OfGlSizei, OfGlUint *) = nullptr;
    void (*deleteTextures)(OfGlSizei, const OfGlUint *) = nullptr;
    void (*bindTexture)(OfGlEnum, OfGlUint) = nullptr;
    void (*texParameteri)(OfGlEnum, OfGlEnum, OfGlInt) = nullptr;
    void (*texImage2d)(OfGlEnum, OfGlInt, OfGlInt, OfGlSizei, OfGlSizei, OfGlInt, OfGlEnum, OfGlEnum, const void *) = nullptr;
    void (*genRenderbuffers)(OfGlSizei, OfGlUint *) = nullptr;
    void (*deleteRenderbuffers)(OfGlSizei, const OfGlUint *) = nullptr;
    void (*bindRenderbuffer)(OfGlEnum, OfGlUint) = nullptr;
    void (*renderbufferStorage)(OfGlEnum, OfGlEnum, OfGlSizei, OfGlSizei) = nullptr;
    void (*pixelStorei)(OfGlEnum, OfGlInt) = nullptr;
    void (*readPixels)(OfGlInt, OfGlInt, OfGlSizei, OfGlSizei, OfGlEnum, OfGlEnum, void *) = nullptr;
    void (*flush)() = nullptr;
    void (*finish)() = nullptr;
    const uint8_t *(*getString)(OfGlEnum) = nullptr;
    const uint8_t *(*getStringi)(OfGlEnum, OfGlUint) = nullptr;
    void (*getIntegerv)(OfGlEnum, OfGlInt *) = nullptr;
    void (*eglImageTargetTexture2dOes)(OfGlEnum, void *) = nullptr;
};

struct MaliGlQuirkState {
    bool active = false;
    const uint8_t *(*realGetString)(OfGlEnum) = nullptr;
    const uint8_t *(*realGetStringi)(OfGlEnum, OfGlUint) = nullptr;
    void (*realGetIntegerv)(OfGlEnum, OfGlInt *) = nullptr;
    std::vector<std::string> filteredExts;
    std::string filteredExtJoined;
} gMaliQuirk;

const uint8_t *wrappedGlGetString(OfGlEnum name) {
    if (gMaliQuirk.active) {
        if (name == kGlVersion) {
            return reinterpret_cast<const uint8_t *>("OpenGL ES 2.0");
        }
        if (name == kGlShadingLanguageVersion) {
            return reinterpret_cast<const uint8_t *>("OpenGL ES GLSL ES 1.00");
        }
        if (name == kGlExtensions) {
            return reinterpret_cast<const uint8_t *>(gMaliQuirk.filteredExtJoined.c_str());
        }
    }
    return gMaliQuirk.realGetString ? gMaliQuirk.realGetString(name) : nullptr;
}

const uint8_t *wrappedGlGetStringi(OfGlEnum name, OfGlUint index) {
    if (gMaliQuirk.active && name == kGlExtensions) {
        if (index < gMaliQuirk.filteredExts.size()) {
            return reinterpret_cast<const uint8_t *>(gMaliQuirk.filteredExts[index].c_str());
        }
        return nullptr;
    }
    return gMaliQuirk.realGetStringi ? gMaliQuirk.realGetStringi(name, index) : nullptr;
}

void wrappedGlGetIntegerv(OfGlEnum pname, OfGlInt *data) {
    if (gMaliQuirk.active && pname == kGlNumExtensions && data) {
        *data = static_cast<OfGlInt>(gMaliQuirk.filteredExts.size());
        return;
    }
    if (gMaliQuirk.realGetIntegerv) {
        gMaliQuirk.realGetIntegerv(pname, data);
    }
}

void noopGlInvalidateFramebuffer(OfGlEnum, OfGlSizei, const OfGlEnum *) {}
void noopGlInvalidateSubFramebuffer(OfGlEnum, OfGlSizei, const OfGlEnum *, OfGlInt, OfGlInt, OfGlSizei, OfGlSizei) {}

int parseEnvFd(const char *name) {
    const char *v = std::getenv(name);
    if (!v || !v[0]) return -1;
    char *endp = nullptr;
    long fd = std::strtol(v, &endp, 10);
    if (!endp || *endp != '\0' || fd < 0) return -1;
    return static_cast<int>(fd);
}

std::string getEnvStr(const char *name, const std::string &fallback = "") {
    const char *v = std::getenv(name);
    return (v && v[0]) ? std::string(v) : fallback;
}

bool dirExists(const char *path) {
    struct stat st{};
    return path && path[0] && ::stat(path, &st) == 0 && S_ISDIR(st.st_mode);
}

void mkdirsLocal(const std::string &path) {
    if (path.empty()) return;
    std::string cur;
    for (size_t pos = 0; pos < path.size();) {
        size_t sl = path.find('/', pos + 1);
        if (sl == std::string::npos) {
            (void)::mkdir(path.c_str(), 0755);
            break;
        }
        cur = path.substr(0, sl);
        if (!cur.empty()) (void)::mkdir(cur.c_str(), 0755);
        pos = sl;
    }
}

void bootstrapSandboxEnv(const std::string &appId, const std::string &compatDir) {
    std::string safeId = appId.empty() ? std::string("flutter_app") : appId;
    std::string dataDir = getEnvStr("OF_SUBENGINE_DATA_DIR");
    if (dataDir.empty()) dataDir = getEnvStr("OPENFALCON_DIR_DATA");
    if (dataDir.empty()) dataDir = "/tmp/of-flutter-data/" + safeId;
    while (dataDir.size() > 1 && dataDir.back() == '/') dataDir.pop_back();

    std::string xdgData = dataDir + "/xdg_data";
    std::string xdgConfig = dataDir + "/xdg_config";
    std::string xdgCache = "/tmp/of-flutter-cache/" + safeId;
    mkdirsLocal(dataDir);
    mkdirsLocal(xdgData);
    mkdirsLocal(xdgConfig);
    mkdirsLocal(xdgCache);

    ::setenv("HOME", dataDir.c_str(), 1);
    ::setenv("XDG_DATA_HOME", xdgData.c_str(), 1);
    ::setenv("XDG_CONFIG_HOME", xdgConfig.c_str(), 1);
    ::setenv("XDG_CACHE_HOME", xdgCache.c_str(), 1);

    const char *curCert = std::getenv("SSL_CERT_FILE");
    if (!curCert || !curCert[0] || ::access(curCert, R_OK) != 0) {
        if (::access("/etc/ssl/certs/ca-certificates.crt", R_OK) == 0) {
            ::setenv("SSL_CERT_FILE", "/etc/ssl/certs/ca-certificates.crt", 1);
        } else {
            std::string addonCert = compatDir + "/share/ca-certificates.crt";
            if (::access(addonCert.c_str(), R_OK) == 0) {
                ::setenv("SSL_CERT_FILE", addonCert.c_str(), 1);
            }
        }
    }
}

bool fileReadable(const std::string &path) {
    return !path.empty() && ::access(path.c_str(), R_OK) == 0;
}

std::string jsonEscape(const std::string &s) {
    std::string out;
    out.reserve(s.size() + 8);
    for (unsigned char c : s) {
        if (c == '"') out += "\\\"";
        else if (c == '\\') out += "\\\\";
        else if (c == '\b') out += "\\b";
        else if (c == '\f') out += "\\f";
        else if (c == '\n') out += "\\n";
        else if (c == '\r') out += "\\r";
        else if (c == '\t') out += "\\t";
        else if (c < 0x20) {
            char buf[8];
            std::snprintf(buf, sizeof(buf), "\\u%04x", static_cast<unsigned>(c));
            out += buf;
        } else {
            out.push_back(static_cast<char>(c));
        }
    }
    return out;
}

std::string jsonExtractStr(const std::string &json, const std::string &key) {
    std::string needle = "\"" + key + "\"";
    size_t pos = json.find(needle);
    if (pos == std::string::npos) return {};
    size_t col = json.find(':', pos + needle.size());
    if (col == std::string::npos) return {};
    size_t q = col + 1;
    while (q < json.size() && (json[q] == ' ' || json[q] == '\t' || json[q] == '\n' || json[q] == '\r')) ++q;
    if (q >= json.size() || json[q] != '"') return {};
    ++q;
    std::string out;
    while (q < json.size()) {
        char c = json[q++];
        if (c == '\\' && q < json.size()) {
            char n = json[q++];
            if (n == 'n') out.push_back('\n');
            else if (n == 'r') out.push_back('\r');
            else if (n == 't') out.push_back('\t');
            else if (n == 'b') out.push_back('\b');
            else if (n == 'f') out.push_back('\f');
            else out.push_back(n);
        } else if (c == '"') {
            break;
        } else {
            out.push_back(c);
        }
    }
    return out;
}

int jsonExtractInt(const std::string &json, const std::string &key, int defVal) {
    std::string needle = "\"" + key + "\"";
    size_t pos = json.find(needle);
    if (pos == std::string::npos) return defVal;
    size_t col = json.find(':', pos + needle.size());
    if (col == std::string::npos) return defVal;
    size_t v = col + 1;
    while (v < json.size() && (json[v] == ' ' || json[v] == '\t')) ++v;
    if (v >= json.size()) return defVal;
    char *endp = nullptr;
    long parsed = std::strtol(json.c_str() + v, &endp, 10);
    if (endp == json.c_str() + v) return defVal;
    return static_cast<int>(parsed);
}

// Extract the raw JSON value slice (object, array, string, number, bool, null) of `"args":<slice>`
std::string jsonExtractRawField(const std::string &json, const std::string &key) {
    std::string needle = "\"" + key + "\"";
    size_t pos = json.find(needle);
    if (pos == std::string::npos) return "null";
    size_t col = json.find(':', pos + needle.size());
    if (col == std::string::npos) return "null";
    size_t p = col + 1;
    while (p < json.size() && std::isspace(static_cast<unsigned char>(json[p]))) ++p;
    if (p >= json.size()) return "null";

    char first = json[p];
    if (first == '{' || first == '[') {
        char openCh = first;
        char closeCh = (first == '{') ? '}' : ']';
        int depth = 0;
        bool inStr = false;
        size_t i = p;
        for (; i < json.size(); ++i) {
            char c = json[i];
            if (inStr) {
                if (c == '\\' && i + 1 < json.size()) {
                    ++i;
                } else if (c == '"') {
                    inStr = false;
                }
            } else {
                if (c == '"') inStr = true;
                else if (c == openCh) ++depth;
                else if (c == closeCh) {
                    --depth;
                    if (depth == 0) {
                        return json.substr(p, i - p + 1);
                    }
                }
            }
        }
        return json.substr(p);
    }
    if (first == '"') {
        size_t i = p + 1;
        for (; i < json.size(); ++i) {
            if (json[i] == '\\' && i + 1 < json.size()) ++i;
            else if (json[i] == '"') return json.substr(p, i - p + 1);
        }
        return json.substr(p);
    }
    size_t i = p;
    while (i < json.size() && json[i] != ',' && json[i] != '}' && json[i] != ']' &&
           !std::isspace(static_cast<unsigned char>(json[i]))) {
        ++i;
    }
    return json.substr(p, i - p);
}

// Extract the first integer in `"args":[<int>, ...]` for TextInput.setClient
int jsonExtractFirstArrayInt(const std::string &json, int defVal) {
    size_t arr = json.find('[');
    if (arr == std::string::npos) return defVal;
    size_t p = arr + 1;
    while (p < json.size() && std::isspace(static_cast<unsigned char>(json[p]))) ++p;
    if (p >= json.size()) return defVal;
    char *endp = nullptr;
    long v = std::strtol(json.c_str() + p, &endp, 10);
    if (endp == json.c_str() + p) return defVal;
    return static_cast<int>(v);
}

int utf16LengthOfUtf8(const std::string &utf8) {
    int count = 0;
    size_t i = 0;
    const size_t n = utf8.size();
    while (i < n) {
        unsigned char c = static_cast<unsigned char>(utf8[i]);
        uint32_t cp = 0;
        size_t seq = 1;
        if (c < 0x80) {
            cp = c;
            seq = 1;
        } else if ((c & 0xE0) == 0xC0 && i + 1 < n) {
            cp = ((c & 0x1F) << 6) | (static_cast<unsigned char>(utf8[i + 1]) & 0x3F);
            seq = 2;
        } else if ((c & 0xF0) == 0xE0 && i + 2 < n) {
            cp = ((c & 0x0F) << 12) |
                 ((static_cast<unsigned char>(utf8[i + 1]) & 0x3F) << 6) |
                 (static_cast<unsigned char>(utf8[i + 2]) & 0x3F);
            seq = 3;
        } else if ((c & 0xF8) == 0xF0 && i + 3 < n) {
            cp = ((c & 0x07) << 18) |
                 ((static_cast<unsigned char>(utf8[i + 1]) & 0x3F) << 12) |
                 ((static_cast<unsigned char>(utf8[i + 2]) & 0x3F) << 6) |
                 (static_cast<unsigned char>(utf8[i + 3]) & 0x3F);
            seq = 4;
        } else {
            cp = 0xFFFD;
            seq = 1;
        }
        count += (cp > 0xFFFF) ? 2 : 1;
        i += seq;
    }
    return count;
}

// Generate a pure <fontconfig> XML (no <!DOCTYPE>) pointing libfontconfig directly
// at firmware CJK fonts and a writable cache dir in /tmp.
void bootstrapFontconfig() {
    if (std::getenv("FONTCONFIG_FILE") && std::getenv("FONTCONFIG_FILE")[0]) {
        return;
    }
    const char *kCacheDir = "/tmp/of-flutter-fc-cache";
    (void)::mkdir(kCacheDir, 0755);

    const char *kFontDirs[] = {
        "/etc/miniapp/resources/fonts",
        "/oem/secondary/etc/miniapp/resources/fonts",
        "/usr/share/fonts",
        "/usr/local/share/fonts",
    };

    const char *kConfPath = "/tmp/of-flutter-fonts.conf";
    FILE *fp = std::fopen(kConfPath, "w");
    if (!fp) return;

    std::fprintf(fp,
                 "<?xml version=\"1.0\"?>\n"
                 "<fontconfig>\n"
                 "  <cachedir>%s</cachedir>\n",
                 kCacheDir);
    for (const char *d : kFontDirs) {
        if (dirExists(d)) {
            std::fprintf(fp, "  <dir>%s</dir>\n", d);
        }
    }
    std::fprintf(fp,
                 "  <alias>\n"
                 "    <family>sans-serif</family>\n"
                 "    <prefer>\n"
                 "      <family>HarmonyOS Sans SC</family>\n"
                 "      <family>Noto Sans SC</family>\n"
                 "      <family>Alibaba PuHuiTi</family>\n"
                 "      <family>PuHuiTi</family>\n"
                 "      <family>Noto Sans CJK SC</family>\n"
                 "      <family>WenQuanYi Micro Hei</family>\n"
                 "      <family>Noto Sans</family>\n"
                 "    </prefer>\n"
                 "  </alias>\n"
                 "  <alias>\n"
                 "    <family>serif</family>\n"
                 "    <prefer>\n"
                 "      <family>HarmonyOS Sans SC</family>\n"
                 "      <family>Noto Sans SC</family>\n"
                 "      <family>Noto Serif</family>\n"
                 "    </prefer>\n"
                 "  </alias>\n"
                 "  <alias>\n"
                 "    <family>monospace</family>\n"
                 "    <prefer>\n"
                 "      <family>HarmonyOS Sans SC</family>\n"
                 "      <family>Noto Sans SC</family>\n"
                 "      <family>DejaVu Sans Mono</family>\n"
                 "    </prefer>\n"
                 "  </alias>\n"
                 "  <alias>\n"
                 "    <family>Roboto</family>\n"
                 "    <prefer>\n"
                 "      <family>HarmonyOS Sans SC</family>\n"
                 "      <family>Noto Sans SC</family>\n"
                 "      <family>Alibaba PuHuiTi</family>\n"
                 "      <family>WenQuanYi Micro Hei</family>\n"
                 "    </prefer>\n"
                 "  </alias>\n"
                 "</fontconfig>\n");
    std::fclose(fp);
    ::setenv("FONTCONFIG_FILE", kConfPath, 1);
}

bool preadExact(int fd, void *buf, size_t count, off_t offset) {
    uint8_t *dst = static_cast<uint8_t *>(buf);
    size_t done = 0;
    while (done < count) {
        ssize_t r = ::pread(fd, dst + done, count - done, offset + static_cast<off_t>(done));
        if (r < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        if (r == 0) return false;
        done += static_cast<size_t>(r);
    }
    return true;
}

// Inspect the on-disk ELF DT_STRTAB of the specific shared object owning `symAddr`
// (without walking DT_NEEDED into libdrm.so.2) to check for symbol imports like drmSetInterfaceVersion.
bool elfModuleReferencesSymbol(void *symAddr, const char *targetSym) {
    if (!symAddr || !targetSym || !targetSym[0]) return false;
    Dl_info dlInfo{};
    if (::dladdr(symAddr, &dlInfo) == 0 || !dlInfo.dli_fname || !dlInfo.dli_fname[0]) {
        return false;
    }
    int fd = ::open(dlInfo.dli_fname, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return false;

    Elf64_Ehdr ehdr{};
    if (!preadExact(fd, &ehdr, sizeof(ehdr), 0) ||
        std::memcmp(ehdr.e_ident, ELFMAG, SELFMAG) != 0 ||
        ehdr.e_ident[EI_CLASS] != ELFCLASS64 ||
        ehdr.e_phentsize != sizeof(Elf64_Phdr) ||
        ehdr.e_phnum == 0 || ehdr.e_phnum > 64) {
        ::close(fd);
        return false;
    }

    std::vector<Elf64_Phdr> phdrs(ehdr.e_phnum);
    if (!preadExact(fd, phdrs.data(), phdrs.size() * sizeof(Elf64_Phdr),
                    static_cast<off_t>(ehdr.e_phoff))) {
        ::close(fd);
        return false;
    }

    uint64_t dynOff = 0;
    uint64_t dynSz = 0;
    for (const auto &ph : phdrs) {
        if (ph.p_type == PT_DYNAMIC) {
            dynOff = ph.p_offset;
            dynSz = ph.p_filesz;
            break;
        }
    }
    if (dynSz == 0 || dynSz > (1024ULL * 1024ULL) || (dynSz % sizeof(Elf64_Dyn)) != 0) {
        ::close(fd);
        return false;
    }

    std::vector<Elf64_Dyn> dyns(static_cast<size_t>(dynSz / sizeof(Elf64_Dyn)));
    if (!preadExact(fd, dyns.data(), dyns.size() * sizeof(Elf64_Dyn), static_cast<off_t>(dynOff))) {
        ::close(fd);
        return false;
    }

    uint64_t strtabVa = 0;
    uint64_t strtabSz = 0;
    for (const auto &dyn : dyns) {
        if (dyn.d_tag == DT_NULL) break;
        if (dyn.d_tag == DT_STRTAB) strtabVa = dyn.d_un.d_ptr;
        else if (dyn.d_tag == DT_STRSZ) strtabSz = dyn.d_un.d_val;
    }
    if (strtabVa == 0 || strtabSz == 0 || strtabSz > (8ULL * 1024ULL * 1024ULL)) {
        ::close(fd);
        return false;
    }

    uint64_t strtabOff = 0;
    bool mapped = false;
    for (const auto &ph : phdrs) {
        if (ph.p_type != PT_LOAD || ph.p_filesz == 0) continue;
        if (strtabVa >= ph.p_vaddr && (strtabVa - ph.p_vaddr) < ph.p_filesz) {
            uint64_t inSeg = strtabVa - ph.p_vaddr;
            if (strtabSz <= ph.p_filesz - inSeg) {
                strtabOff = ph.p_offset + inSeg;
                mapped = true;
                break;
            }
        }
    }
    if (!mapped) {
        ::close(fd);
        return false;
    }

    std::vector<char> strtab(static_cast<size_t>(strtabSz));
    bool readOk = preadExact(fd, strtab.data(), strtab.size(), static_cast<off_t>(strtabOff));
    ::close(fd);
    if (!readOk) return false;

    std::string needle;
    needle.reserve(std::strlen(targetSym) + 2);
    needle.push_back('\0');
    needle.append(targetSym);
    needle.push_back('\0');
    return std::search(strtab.begin(), strtab.end(), needle.begin(), needle.end()) != strtab.end();
}

struct ScheduledTask {
    uint64_t targetTimeNanos = 0;
    uint64_t seq = 0;
    FlutterTask task{};
    bool operator>(const ScheduledTask &o) const {
        if (targetTimeNanos != o.targetTimeNanos) return targetTimeNanos > o.targetTimeNanos;
        return seq > o.seq;
    }
};

class FlutterSubEngineApp {
public:
    bool run(int argc, char **argv) {
        mMainThread = ::pthread_self();

        std::string appId;
        std::string appDir;
        std::string entryPage = "index";
        for (int i = 1; i < argc; ++i) {
            if (!argv[i]) continue;
            std::string a = argv[i];
            if (a == "--app" && i + 1 < argc) appId = argv[++i];
            else if (a == "--app-dir" && i + 1 < argc) appDir = argv[++i];
            else if (a == "--page" && i + 1 < argc) entryPage = argv[++i];
            else if (a == "--profile" && i + 1 < argc) ++i;
            else if (a == "--socket" && i + 1 < argc) ++i;
        }
        if (appDir.empty()) appDir = getEnvStr("OPENFALCON_DIR_APP");

        mShmFd = parseEnvFd("OPENFALCON_SHM_FD");
        mIpcFd = parseEnvFd("OPENFALCON_IPC_FD");
        if (mShmFd < 0 || mIpcFd < 0 || appDir.empty()) {
            std::fprintf(stderr, "[OpenFalcon/Flutter] Missing env/args (shm=%d ipc=%d appDir=%s)\n",
                         mShmFd, mIpcFd, appDir.c_str());
            return false;
        }

        int fl = ::fcntl(mIpcFd, F_GETFL, 0);
        if (fl >= 0) (void)::fcntl(mIpcFd, F_SETFL, fl | O_NONBLOCK);

        struct stat st{};
        if (::fstat(mShmFd, &st) != 0 || static_cast<size_t>(st.st_size) < sizeof(openfalcon::OfSubEngineShmHeader)) {
            std::fprintf(stderr, "[OpenFalcon/Flutter] Invalid shm fd size\n");
            return false;
        }
        mUiShmSize = static_cast<size_t>(st.st_size);
        void *mapped = ::mmap(nullptr, mUiShmSize, PROT_READ | PROT_WRITE, MAP_SHARED, mShmFd, 0);
        if (mapped == MAP_FAILED) {
            std::fprintf(stderr, "[OpenFalcon/Flutter] mmap shm failed: %s\n", std::strerror(errno));
            return false;
        }
        mUiShmMap = static_cast<uint8_t *>(mapped);
        mHdr = reinterpret_cast<openfalcon::OfSubEngineShmHeader *>(mUiShmMap);

        if (mHdr->magic != openfalcon::kOfSubEngineShmMagic ||
            mHdr->width == 0 || mHdr->height == 0 || mHdr->stride == 0) {
            std::fprintf(stderr, "[OpenFalcon/Flutter] Invalid SHM header\n");
            return false;
        }
        mWidth = static_cast<int>(mHdr->width);
        mHeight = static_cast<int>(mHdr->height);
        mStride = static_cast<int>(mHdr->stride);
        mCurSlot = static_cast<int>(__atomic_load_n(&mHdr->uiReadySlot, __ATOMIC_ACQUIRE) & 1u);

        double designHeight = 240.0;
        if (const char *dhEnv = std::getenv("OPENFALCON_DESIGN_HEIGHT")) {
            double dh = std::atof(dhEnv);
            if (dh >= 60.0 && dh <= 1080.0) designHeight = dh;
        }
        const double pixelRatio = static_cast<double>(mHeight) / designHeight;

        std::string compatDir = getEnvStr("OPENFALCON_COMPAT_DIR");
        if (compatDir.empty()) {
            char exeBuf[512] = {};
            ssize_t len = ::readlink("/proc/self/exe", exeBuf, sizeof(exeBuf) - 1);
            if (len > 0) {
                exeBuf[len] = '\0';
                std::string exePath(exeBuf);
                size_t sl1 = exePath.rfind('/');
                if (sl1 != std::string::npos) {
                    std::string binDir = exePath.substr(0, sl1);
                    size_t sl2 = binDir.rfind('/');
                    compatDir = (sl2 != std::string::npos) ? binDir.substr(0, sl2) : binDir;
                }
            }
        }

        bootstrapSandboxEnv(appId, compatDir);
        bootstrapFontconfig();
        if (!getEnvStr("OPENFALCON_ADDON_MPV_DIR").empty() && ::access("/dev/mpp_service", F_OK) == 0) {
            const char *vendorMppCands[] = {
                "/usr/lib/librockchip_mpp.so.1",
                "/usr/lib/aarch64-linux-gnu/librockchip_mpp.so.1",
                "/usr/lib/librockchip_mpp.so.0",
            };
            for (const char *cand : vendorMppCands) {
                if (::access(cand, R_OK) == 0 && ::dlopen(cand, RTLD_NOW | RTLD_GLOBAL) != nullptr) {
                    break;
                }
            }
        }

        std::string engineSo = compatDir + "/lib/libflutter_engine.so";
        mEngineHandle = ::dlopen(engineSo.c_str(), RTLD_NOW | RTLD_LOCAL);
        if (!mEngineHandle) {
            std::fprintf(stderr, "[OpenFalcon/Flutter] dlopen(%s) failed: %s\n",
                         engineSo.c_str(), ::dlerror());
            markBootFailed();
            return false;
        }

        using GetProcsFn = FlutterEngineResult (*)(FlutterEngineProcTable *);
        auto getProcs = reinterpret_cast<GetProcsFn>(::dlsym(mEngineHandle, "FlutterEngineGetProcAddresses"));
        if (!getProcs) {
            std::fprintf(stderr, "[OpenFalcon/Flutter] Missing FlutterEngineGetProcAddresses\n");
            markBootFailed();
            return false;
        }

        std::memset(&mProcs, 0, sizeof(mProcs));
        mProcs.struct_size = sizeof(FlutterEngineProcTable);
        if (getProcs(&mProcs) != kSuccess) {
            std::fprintf(stderr, "[OpenFalcon/Flutter] FlutterEngineGetProcAddresses failed\n");
            markBootFailed();
            return false;
        }

        mTaskEventFd = ::eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
        if (mTaskEventFd < 0) {
            markBootFailed();
            return false;
        }

        std::string assetsPath = appDir + "/of_flutter/flutter_assets";
        std::string icuPath = compatDir + "/share/icudtl.dat";
        if (!dirExists(assetsPath.c_str()) || !fileReadable(icuPath)) {
            std::fprintf(stderr, "[OpenFalcon/Flutter] Missing assets (%s) or icudtl.dat (%s)\n",
                         assetsPath.c_str(), icuPath.c_str());
            markBootFailed();
            return false;
        }

        std::string aotPath;
#if defined(__x86_64__)
        if (fileReadable(appDir + "/of_flutter/libapp_x64.so")) {
            aotPath = appDir + "/of_flutter/libapp_x64.so";
        } else {
            aotPath = appDir + "/of_flutter/libapp.so";
        }
#else
        aotPath = appDir + "/of_flutter/libapp.so";
#endif

        FlutterEngineAOTData aotData = nullptr;
        if (mProcs.RunsAOTCompiledDartCode && mProcs.RunsAOTCompiledDartCode()) {
            if (!fileReadable(aotPath)) {
                std::fprintf(stderr, "[OpenFalcon/Flutter] Missing AOT ELF %s\n", aotPath.c_str());
                markBootFailed();
                return false;
            }
            FlutterEngineAOTDataSource aotSrc{};
            aotSrc.type = kFlutterEngineAOTDataSourceTypeElfPath;
            aotSrc.elf_path = aotPath.c_str();
            if (mProcs.CreateAOTData(&aotSrc, &aotData) != kSuccess || !aotData) {
                std::fprintf(stderr, "[OpenFalcon/Flutter] CreateAOTData(%s) failed\n", aotPath.c_str());
                markBootFailed();
                return false;
            }
            mAotData = aotData;
        }

        FlutterTaskRunnerDescription platformRunner{};
        platformRunner.struct_size = sizeof(FlutterTaskRunnerDescription);
        platformRunner.user_data = this;
        platformRunner.identifier = 1;
        platformRunner.runs_task_on_current_thread_callback = [](void *ud) -> bool {
            auto *self = static_cast<FlutterSubEngineApp *>(ud);
            return ::pthread_equal(::pthread_self(), self->mMainThread) != 0;
        };
        platformRunner.post_task_callback = [](FlutterTask task, uint64_t targetNanos, void *ud) {
            auto *self = static_cast<FlutterSubEngineApp *>(ud);
            self->postPlatformTask(task, targetNanos);
        };

        FlutterCustomTaskRunners customRunners{};
        customRunners.struct_size = sizeof(FlutterCustomTaskRunners);
        customRunners.platform_task_runner = &platformRunner;

        std::string useSwEnv = getEnvStr("OPENFALCON_FLUTTER_SOFTWARE");
        if (useSwEnv != "1") {
            mUseGl = initHeadlessEgl();
        }
        std::fprintf(stderr, "[OpenFalcon/Flutter] Renderer mode: %s\n",
                     mUseGl ? "kOpenGL (headless EGL/GLES FBO)" : "kSoftware");

        FlutterRendererConfig rendererCfg{};
        std::vector<const char *> engineArgv = {
            "flutter_subengine",
            "--disable-service-auth-codes",
        };
        if (mUseGl) {
            rendererCfg.type = kOpenGL;
            rendererCfg.open_gl.struct_size = sizeof(FlutterOpenGLRendererConfig);
            rendererCfg.open_gl.make_current = [](void *ud) -> bool {
                return static_cast<FlutterSubEngineApp *>(ud)->onGlMakeCurrent();
            };
            rendererCfg.open_gl.clear_current = [](void *ud) -> bool {
                return static_cast<FlutterSubEngineApp *>(ud)->onGlClearCurrent();
            };
            rendererCfg.open_gl.present = [](void *ud) -> bool {
                return static_cast<FlutterSubEngineApp *>(ud)->onGlPresent();
            };
            rendererCfg.open_gl.make_resource_current = [](void *ud) -> bool {
                return static_cast<FlutterSubEngineApp *>(ud)->onGlMakeResourceCurrent();
            };
            rendererCfg.open_gl.fbo_reset_after_present = true;
            rendererCfg.open_gl.gl_proc_resolver = [](void *ud, const char *name) -> void * {
                return static_cast<FlutterSubEngineApp *>(ud)->resolveGlProc(name);
            };
            rendererCfg.open_gl.fbo_with_frame_info_callback =
                [](void *ud, const FlutterFrameInfo *info) -> uint32_t {
                return static_cast<FlutterSubEngineApp *>(ud)->onGlRequestFbo(info);
            };
        } else {
            rendererCfg.type = kSoftware;
            rendererCfg.software.struct_size = sizeof(FlutterSoftwareRendererConfig);
            rendererCfg.software.surface_present_callback =
                [](void *ud, const void *allocation, size_t rowBytes, size_t height) -> bool {
                return static_cast<FlutterSubEngineApp *>(ud)->onSoftwarePresent(allocation, rowBytes, height);
            };
            engineArgv.push_back("--enable-impeller=false");
        }
        std::string routeArg;
        if (!entryPage.empty() && entryPage != "index" && entryPage != "/") {
            routeArg = "--route=" + entryPage;
            engineArgv.push_back(routeArg.c_str());
        }

        FlutterProjectArgs projectArgs{};
        projectArgs.struct_size = sizeof(FlutterProjectArgs);
        projectArgs.assets_path = assetsPath.c_str();
        projectArgs.icu_data_path = icuPath.c_str();
        projectArgs.command_line_argc = static_cast<int>(engineArgv.size());
        projectArgs.command_line_argv = engineArgv.data();
        projectArgs.platform_message_callback = [](const FlutterPlatformMessage *msg, void *ud) {
            static_cast<FlutterSubEngineApp *>(ud)->onPlatformMessage(msg);
        };
        projectArgs.custom_task_runners = &customRunners;
        projectArgs.shutdown_dart_vm_when_done = true;
        projectArgs.aot_data = mAotData;
        projectArgs.log_tag = "OpenFalcon/Flutter";
        projectArgs.log_message_callback = [](const char *tag, const char *msg, void *) {
            std::fprintf(stderr, "[%s] %s\n", tag ? tag : "flutter", msg ? msg : "");
        };

        FlutterEngineResult rc = mProcs.Run(
            FLUTTER_ENGINE_VERSION, &rendererCfg, &projectArgs, this, &mEngine);
        if (rc != kSuccess || !mEngine) {
            std::fprintf(stderr, "[OpenFalcon/Flutter] FlutterEngineRun failed (%d)\n", static_cast<int>(rc));
            markBootFailed();
            cleanup();
            return false;
        }

        if (mProcs.NotifyDisplayUpdate) {
            FlutterEngineDisplay disp{};
            disp.struct_size = sizeof(FlutterEngineDisplay);
            disp.display_id = 0;
            disp.single_display = true;
            disp.refresh_rate = 60.0;
            disp.width = static_cast<size_t>(mWidth);
            disp.height = static_cast<size_t>(mHeight);
            disp.device_pixel_ratio = pixelRatio;
            mProcs.NotifyDisplayUpdate(mEngine, kFlutterEngineDisplaysUpdateTypeStartup, &disp, 1);
        }

        if (mProcs.UpdateLocales) {
            FlutterLocale locZh{};
            locZh.struct_size = sizeof(FlutterLocale);
            locZh.language_code = "zh";
            locZh.country_code = "CN";
            locZh.script_code = "Hans";
            FlutterLocale locEn{};
            locEn.struct_size = sizeof(FlutterLocale);
            locEn.language_code = "en";
            locEn.country_code = "US";
            const FlutterLocale *locs[] = {&locZh, &locEn};
            mProcs.UpdateLocales(mEngine, locs, 2);
        }

        FlutterWindowMetricsEvent metrics{};
        metrics.struct_size = sizeof(FlutterWindowMetricsEvent);
        metrics.width = static_cast<size_t>(mWidth);
        metrics.height = static_cast<size_t>(mHeight);
        metrics.pixel_ratio = pixelRatio;
        metrics.display_id = 0;
        metrics.view_id = 0;
        mProcs.SendWindowMetricsEvent(mEngine, &metrics);

        std::fprintf(stderr,
                     "[OpenFalcon/Flutter] Running '%s' (%dx%d, designH=%.0f, pixelRatio=%.4f, aot=%s)\n",
                     appId.c_str(), mWidth, mHeight, designHeight, pixelRatio,
                     mAotData ? aotPath.c_str() : "jit");

        eventLoop();
        cleanup();
        return true;
    }

private:
    void markBootFailed() {
        if (mHdr) {
            __atomic_store_n(&mHdr->bootFailed, 1u, __ATOMIC_RELEASE);
            __atomic_store_n(&mHdr->bootDone, 1u | openfalcon::kOfSubBootCapChunkedIpc, __ATOMIC_RELEASE);
        }
    }

    void postPlatformTask(FlutterTask task, uint64_t targetTimeNanos) {
        {
            std::lock_guard<std::mutex> lk(mTaskMutex);
            mTasks.push(ScheduledTask{targetTimeNanos, ++mTaskSeq, task});
        }
        uint64_t one = 1;
        ssize_t r = ::write(mTaskEventFd, &one, sizeof(one));
        (void)r;
    }

    int drainDueTasksAndComputeWaitMs() {
        const uint64_t nowNs = mProcs.GetCurrentTime ? mProcs.GetCurrentTime() : 0;
        std::vector<FlutterTask> due;
        int waitMs = -1;
        {
            std::lock_guard<std::mutex> lk(mTaskMutex);
            while (!mTasks.empty() && mTasks.top().targetTimeNanos <= nowNs) {
                due.push_back(mTasks.top().task);
                mTasks.pop();
            }
            if (!mTasks.empty()) {
                uint64_t deltaNs = mTasks.top().targetTimeNanos - nowNs;
                waitMs = static_cast<int>(std::min<uint64_t>(deltaNs / 1000000ULL, 1000ULL));
                if (waitMs == 0 && deltaNs > 0) waitMs = 1;
            }
        }
        for (const FlutterTask &t : due) {
            mProcs.RunTask(mEngine, &t);
        }
        return waitMs;
    }

    void *openFirstLib(const char *const *cands, size_t count) {
        for (size_t i = 0; i < count; ++i) {
            if (!cands[i]) continue;
            if (void *h = ::dlopen(cands[i], RTLD_NOW | RTLD_LOCAL)) {
                return h;
            }
        }
        return nullptr;
    }

    template <typename Fn>
    bool loadSym(void *handle, const char *name, Fn &out, void *(*fallbackResolver)(const char *) = nullptr) {
        void *p = handle ? ::dlsym(handle, name) : nullptr;
        if (!p && fallbackResolver) p = fallbackResolver(name);
        out = reinterpret_cast<Fn>(p);
        return out != nullptr;
    }

    bool initHeadlessEgl() {
        // Save WAYLAND_DISPLAY, then clear it temporarily so GBM / Surfaceless can initialize
        // without Wayland on targets like X6 Pro / X7 Pro / x86_64 host, and restore it if needed
        // for Wayland-winsys Mali drivers (e.g., P5/X3S r25p0-wayland).
        const std::string savedWaylandDisplay = getEnvStr("WAYLAND_DISPLAY");
        ::unsetenv("WAYLAND_DISPLAY");
        const char *eglCands[] = {"libEGL.so.1", "/usr/lib/libEGL.so.1", "/usr/lib/libmali.so.1", "libEGL.so"};
        const char *glesCands[] = {"libGLESv2.so.2", "/usr/lib/libGLESv2.so.2", "/usr/lib/libmali.so.1", "libGLESv2.so"};
        mEglHandle = openFirstLib(eglCands, sizeof(eglCands) / sizeof(eglCands[0]));
        mGlesHandle = openFirstLib(glesCands, sizeof(glesCands) / sizeof(glesCands[0]));
        if (!mEglHandle || !mGlesHandle) {
            std::fprintf(stderr, "[OpenFalcon/Flutter] Headless EGL dlopen skipped (egl=%p gles=%p: %s)\n",
                         mEglHandle, mGlesHandle, ::dlerror());
            return false;
        }

        if (!loadSym(mEglHandle, "eglGetProcAddress", mEgl.getProcAddress)) {
            std::fprintf(stderr, "[OpenFalcon/Flutter] Missing eglGetProcAddress\n");
            return false;
        }
        auto eglSym = [&](auto &fn, const char *name) {
            return loadSym(mEglHandle, name, fn, mEgl.getProcAddress);
        };
        if (!eglSym(mEgl.getDisplay, "eglGetDisplay") ||
            !eglSym(mEgl.initialize, "eglInitialize") ||
            !eglSym(mEgl.terminate, "eglTerminate") ||
            !eglSym(mEgl.bindApi, "eglBindAPI") ||
            !eglSym(mEgl.chooseConfig, "eglChooseConfig") ||
            !eglSym(mEgl.createPbufferSurface, "eglCreatePbufferSurface") ||
            !eglSym(mEgl.destroySurface, "eglDestroySurface") ||
            !eglSym(mEgl.createContext, "eglCreateContext") ||
            !eglSym(mEgl.destroyContext, "eglDestroyContext") ||
            !eglSym(mEgl.makeCurrent, "eglMakeCurrent") ||
            !eglSym(mEgl.getError, "eglGetError")) {
            std::fprintf(stderr, "[OpenFalcon/Flutter] Missing required EGL entrypoints\n");
            return false;
        }
        (void)eglSym(mEgl.getPlatformDisplay, "eglGetPlatformDisplay");
        (void)eglSym(mEgl.getPlatformDisplayExt, "eglGetPlatformDisplayEXT");
        (void)eglSym(mEgl.queryString, "eglQueryString");
        (void)eglSym(mEgl.createImageKhr, "eglCreateImageKHR");
        (void)eglSym(mEgl.destroyImageKhr, "eglDestroyImageKHR");
        (void)eglSym(mEgl.createSyncKhr, "eglCreateSyncKHR");
        (void)eglSym(mEgl.destroySyncKhr, "eglDestroySyncKHR");
        (void)eglSym(mEgl.clientWaitSyncKhr, "eglClientWaitSyncKHR");
        (void)eglSym(mEgl.dupNativeFenceFdAndroid, "eglDupNativeFenceFDANDROID");

        auto glesSym = [&](auto &fn, const char *name) {
            return loadSym(mGlesHandle, name, fn, mEgl.getProcAddress);
        };
        if (!glesSym(mGl.genFramebuffers, "glGenFramebuffers") ||
            !glesSym(mGl.deleteFramebuffers, "glDeleteFramebuffers") ||
            !glesSym(mGl.bindFramebuffer, "glBindFramebuffer") ||
            !glesSym(mGl.framebufferTexture2d, "glFramebufferTexture2D") ||
            !glesSym(mGl.framebufferRenderbuffer, "glFramebufferRenderbuffer") ||
            !glesSym(mGl.checkFramebufferStatus, "glCheckFramebufferStatus") ||
            !glesSym(mGl.genTextures, "glGenTextures") ||
            !glesSym(mGl.deleteTextures, "glDeleteTextures") ||
            !glesSym(mGl.bindTexture, "glBindTexture") ||
            !glesSym(mGl.texParameteri, "glTexParameteri") ||
            !glesSym(mGl.texImage2d, "glTexImage2D") ||
            !glesSym(mGl.genRenderbuffers, "glGenRenderbuffers") ||
            !glesSym(mGl.deleteRenderbuffers, "glDeleteRenderbuffers") ||
            !glesSym(mGl.bindRenderbuffer, "glBindRenderbuffer") ||
            !glesSym(mGl.renderbufferStorage, "glRenderbufferStorage") ||
            !glesSym(mGl.pixelStorei, "glPixelStorei") ||
            !glesSym(mGl.readPixels, "glReadPixels") ||
            !glesSym(mGl.flush, "glFlush") ||
            !glesSym(mGl.finish, "glFinish") ||
            !glesSym(mGl.getString, "glGetString") ||
            !glesSym(mGl.getIntegerv, "glGetIntegerv")) {
            std::fprintf(stderr, "[OpenFalcon/Flutter] Missing required GLES2/3 entrypoints\n");
            return false;
        }
        (void)glesSym(mGl.getStringi, "glGetStringi");
        (void)glesSym(mGl.eglImageTargetTexture2dOes, "glEGLImageTargetTexture2DOES");

        auto tryInitDisplay = [&](OfEglDisplay dpy) -> bool {
            if (dpy == kEglNoDisplay) return false;
            OfEglInt maj = 0, min = 0;
            if (mEgl.initialize(dpy, &maj, &min) == kEglTrue) {
                mEglDpy = dpy;
                std::fprintf(stderr, "[OpenFalcon/Flutter] EGL initialized v%d.%d\n", maj, min);
                return true;
            }
            return false;
        };

        auto initGbmDisplay = [&]() -> bool {
            if (getEnvStr("OPENFALCON_FLUTTER_DISABLE_GBM") == "1") return false;
            const char *gbmCands[] = {"libgbm.so.1", "/usr/lib/libgbm.so.1", "/usr/lib/libmali.so.1", "libgbm.so"};
            mGbmHandle = openFirstLib(gbmCands, sizeof(gbmCands) / sizeof(gbmCands[0]));
            if (!mGbmHandle) return false;
            using CreateDevFn = void *(*)(int);
            using DestroyDevFn = void (*)(void *);
            auto createDev = reinterpret_cast<CreateDevFn>(::dlsym(mGbmHandle, "gbm_create_device"));
            mGbmDestroyDevice = reinterpret_cast<DestroyDevFn>(::dlsym(mGbmHandle, "gbm_device_destroy"));
            if (!createDev) return false;

            void *gbmWinsysSym = ::dlsym(mEglHandle, "egl_winsys_get_implementation_gbm");
            if (!gbmWinsysSym && mGbmHandle) {
                gbmWinsysSym = ::dlsym(mGbmHandle, "egl_winsys_get_implementation_gbm");
            }
            if (elfModuleReferencesSymbol(reinterpret_cast<void *>(mEgl.getDisplay), "drmSetInterfaceVersion") ||
                elfModuleReferencesSymbol(reinterpret_cast<void *>(createDev), "drmSetInterfaceVersion") ||
                (gbmWinsysSym && elfModuleReferencesSymbol(gbmWinsysSym, "drmSetInterfaceVersion"))) {
                std::fprintf(stderr,
                             "[OpenFalcon/Flutter] Skipping headless GBM probe: driver imports drmSetInterfaceVersion (master-only GBM)\n");
                return false;
            }

            auto isGpuRenderNode = [](const char *baseName) -> bool {
                std::string drvLink = std::string("/sys/class/drm/") + baseName + "/device/driver";
                char buf[256] = {};
                ssize_t len = ::readlink(drvLink.c_str(), buf, sizeof(buf) - 1);
                if (len <= 0) return true;
                buf[len] = '\0';
                std::string drvPath(buf);
                size_t sl = drvPath.rfind('/');
                std::string drvName = (sl != std::string::npos) ? drvPath.substr(sl + 1) : drvPath;
                for (char &ch : drvName) {
                    ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
                }
                return drvName.find("npu") == std::string::npos;
            };

            const char *renderBases[] = {"renderD128", "renderD129", "renderD130", "renderD131"};
            for (const char *base : renderBases) {
                if (!isGpuRenderNode(base)) continue;
                std::string node = std::string("/dev/dri/") + base;
                int fd = ::open(node.c_str(), O_RDWR | O_CLOEXEC);
                if (fd < 0) continue;
                void *dev = createDev(fd);
                if (!dev) {
                    ::close(fd);
                    continue;
                }
                bool ok = false;
                if (mEgl.getPlatformDisplayExt) {
                    ok = tryInitDisplay(mEgl.getPlatformDisplayExt(kEglPlatformGbmKhr, dev, nullptr));
                }
                if (!ok && mEgl.getPlatformDisplay) {
                    ok = tryInitDisplay(mEgl.getPlatformDisplay(kEglPlatformGbmKhr, dev, nullptr));
                }
                if (!ok && !mEgl.getPlatformDisplayExt && !mEgl.getPlatformDisplay && mEgl.getDisplay) {
                    ok = tryInitDisplay(mEgl.getDisplay(reinterpret_cast<OfEglNativeDisplay>(dev)));
                }
                if (ok) {
                    mGbmDev = dev;
                    mGbmFd = fd;
                    return true;
                }
                if (mGbmDestroyDevice) mGbmDestroyDevice(dev);
                ::close(fd);
            }
            return false;
        };

        (void)initGbmDisplay();
        if (mEglDpy == kEglNoDisplay && mEgl.getPlatformDisplay) {
            (void)tryInitDisplay(mEgl.getPlatformDisplay(kEglPlatformSurfacelessMesa, nullptr, nullptr));
        }
        if (mEglDpy == kEglNoDisplay && mEgl.getPlatformDisplayExt) {
            (void)tryInitDisplay(mEgl.getPlatformDisplayExt(kEglPlatformSurfacelessMesa, nullptr, nullptr));
        }
        if (mEglDpy == kEglNoDisplay) {
            if (!savedWaylandDisplay.empty()) {
                ::setenv("WAYLAND_DISPLAY", savedWaylandDisplay.c_str(), 1);
            }
            (void)tryInitDisplay(mEgl.getDisplay(kEglDefaultDisplay));
            if (mEglDpy == kEglNoDisplay && !savedWaylandDisplay.empty()) {
                if (mEgl.getPlatformDisplayExt) {
                    (void)tryInitDisplay(mEgl.getPlatformDisplayExt(kEglPlatformWaylandKhr, nullptr, nullptr));
                }
                if (mEglDpy == kEglNoDisplay && mEgl.getPlatformDisplay) {
                    (void)tryInitDisplay(mEgl.getPlatformDisplay(kEglPlatformWaylandKhr, nullptr, nullptr));
                }
            }
        }
        if (mEglDpy == kEglNoDisplay) {
            std::fprintf(stderr, "[OpenFalcon/Flutter] eglInitialize failed (err=0x%x)\n", mEgl.getError());
            return false;
        }
        if (mEgl.bindApi(kEglOpenGlEsApi) != kEglTrue) {
            std::fprintf(stderr, "[OpenFalcon/Flutter] eglBindAPI(GL_ES) failed\n");
            return false;
        }

        const OfEglInt cfgEs3Pbuf[] = {
            kEglSurfaceType, kEglPbufferBit,
            kEglRenderableType, kEglOpenGlEs3BitKhr,
            kEglRedSize, 8, kEglGreenSize, 8, kEglBlueSize, 8, kEglAlphaSize, 8,
            kEglStencilSize, 8,
            kEglNone
        };
        const OfEglInt cfgEs2Pbuf[] = {
            kEglSurfaceType, kEglPbufferBit,
            kEglRenderableType, kEglOpenGlEs2Bit,
            kEglRedSize, 8, kEglGreenSize, 8, kEglBlueSize, 8, kEglAlphaSize, 8,
            kEglStencilSize, 8,
            kEglNone
        };
        const OfEglInt cfgEs2Any[] = {
            kEglRenderableType, kEglOpenGlEs2Bit,
            kEglRedSize, 8, kEglGreenSize, 8, kEglBlueSize, 8, kEglAlphaSize, 8,
            kEglNone
        };
        const OfEglInt cfgEs3Any[] = {
            kEglRenderableType, kEglOpenGlEs3BitKhr,
            kEglRedSize, 8, kEglGreenSize, 8, kEglBlueSize, 8, kEglAlphaSize, 8,
            kEglStencilSize, 8,
            kEglNone
        };
        const char *exts = mEgl.queryString ? mEgl.queryString(mEglDpy, kEglExtensions) : nullptr;
        const bool hasSurfaceless = exts && std::strstr(exts, "EGL_KHR_surfaceless_context") != nullptr;

        const OfEglInt *cfgAttempts[] = {
            hasSurfaceless ? cfgEs3Any : cfgEs3Pbuf,
            hasSurfaceless ? cfgEs3Pbuf : cfgEs3Any,
            cfgEs2Pbuf,
            cfgEs2Any
        };
        OfEglConfig cfg = nullptr;
        OfEglInt numCfg = 0;
        for (const OfEglInt *attribs : cfgAttempts) {
            if (mEgl.chooseConfig(mEglDpy, attribs, &cfg, 1, &numCfg) == kEglTrue && numCfg > 0 && cfg) {
                break;
            }
            cfg = nullptr;
        }
        if (!cfg) {
            std::fprintf(stderr, "[OpenFalcon/Flutter] eglChooseConfig failed (err=0x%x)\n", mEgl.getError());
            return false;
        }

        const OfEglInt ctxAttribsEs3[] = {kEglContextClientVersion, 3, kEglNone};
        const OfEglInt ctxAttribsEs2[] = {kEglContextClientVersion, 2, kEglNone};
        mEglMainCtx = mEgl.createContext(mEglDpy, cfg, kEglNoContext, ctxAttribsEs3);
        int glVer = 3;
        if (mEglMainCtx == kEglNoContext) {
            mEglMainCtx = mEgl.createContext(mEglDpy, cfg, kEglNoContext, ctxAttribsEs2);
            glVer = 2;
        }
        if (mEglMainCtx == kEglNoContext) {
            std::fprintf(stderr, "[OpenFalcon/Flutter] eglCreateContext(main) failed (err=0x%x)\n", mEgl.getError());
            return false;
        }
        mEglResourceCtx = mEgl.createContext(
            mEglDpy, cfg, mEglMainCtx, (glVer == 3) ? ctxAttribsEs3 : ctxAttribsEs2);

        mEglMainSurf = kEglNoSurface;
        mEglResourceSurf = kEglNoSurface;

        bool boundMain = false;
        if (hasSurfaceless &&
            mEgl.makeCurrent(mEglDpy, kEglNoSurface, kEglNoSurface, mEglMainCtx) == kEglTrue) {
            boundMain = true;
        } else {
            const OfEglInt pbufAttribs[] = {
                kEglWidth, std::max(16, mWidth),
                kEglHeight, std::max(16, mHeight),
                kEglNone
            };
            mEglMainSurf = mEgl.createPbufferSurface(mEglDpy, cfg, pbufAttribs);
            if (mEglMainSurf != kEglNoSurface && mEglResourceCtx != kEglNoContext) {
                mEglResourceSurf = mEgl.createPbufferSurface(mEglDpy, cfg, pbufAttribs);
                if (mEglResourceSurf == kEglNoSurface) {
                    if (mEgl.destroySurface) {
                        (void)mEgl.destroySurface(mEglDpy, mEglMainSurf);
                    }
                    mEglMainSurf = kEglNoSurface;
                }
            }
            if (mEglMainSurf == kEglNoSurface && !hasSurfaceless) {
                std::fprintf(stderr, "[OpenFalcon/Flutter] eglCreatePbufferSurface failed (err=0x%x)\n", mEgl.getError());
                return false;
            }
            if (mEgl.makeCurrent(mEglDpy, mEglMainSurf, mEglMainSurf, mEglMainCtx) == kEglTrue) {
                boundMain = true;
            }
        }
        if (!boundMain) {
            std::fprintf(stderr, "[OpenFalcon/Flutter] Initial eglMakeCurrent failed (err=0x%x)\n", mEgl.getError());
            return false;
        }

        const char *glVendor = reinterpret_cast<const char *>(mGl.getString(kGlVendor));
        const char *glRenderer = reinterpret_cast<const char *>(mGl.getString(kGlRenderer));
        const char *glVersion = reinterpret_cast<const char *>(mGl.getString(kGlVersion));
        const char *glExts = reinterpret_cast<const char *>(mGl.getString(kGlExtensions));
        std::fprintf(stderr, "[OpenFalcon/Flutter] GL vendor='%s' renderer='%s' version='%s'\n",
                     glVendor ? glVendor : "", glRenderer ? glRenderer : "", glVersion ? glVersion : "");

        mHasReadFormatBgra = (glExts && std::strstr(glExts, "GL_EXT_read_format_bgra") != nullptr);
        const std::string hostCaps = getEnvStr("OPENFALCON_SUB_HOST_CAPS");
        const bool hostWantsDma = (hostCaps.find("dmabuf") != std::string::npos);
        const bool envAllowsDma = (getEnvStr("OPENFALCON_SUBENGINE_DMABUF") != "0");
        const bool eglHasDma = (exts && std::strstr(exts, "EGL_EXT_image_dma_buf_import") != nullptr);
        const bool glHasEglImg = (glExts && std::strstr(glExts, "GL_OES_EGL_image") != nullptr);
        mHasNativeFenceExport = (exts && std::strstr(exts, "EGL_ANDROID_native_fence_sync") != nullptr &&
                                 mEgl.createSyncKhr && mEgl.destroySyncKhr && mEgl.dupNativeFenceFdAndroid);
        mHasFenceSync = (exts && std::strstr(exts, "EGL_KHR_fence_sync") != nullptr &&
                         mEgl.createSyncKhr && mEgl.destroySyncKhr && mEgl.clientWaitSyncKhr);
        mCanAttemptDmaBuf = hostWantsDma && envAllowsDma && eglHasDma && glHasEglImg &&
                            mEgl.createImageKhr && mEgl.destroyImageKhr && mGl.eglImageTargetTexture2dOes;
        std::fprintf(stderr, "[OpenFalcon/Flutter] Zero-copy caps: hostDma=%d canDma=%d fence=%d khrSync=%d readBgra=%d\n",
                     hostWantsDma ? 1 : 0, mCanAttemptDmaBuf ? 1 : 0,
                     mHasNativeFenceExport ? 1 : 0, mHasFenceSync ? 1 : 0, mHasReadFormatBgra ? 1 : 0);

        gMaliQuirk.realGetString = mGl.getString;
        gMaliQuirk.realGetStringi = mGl.getStringi;
        gMaliQuirk.realGetIntegerv = mGl.getIntegerv;
        gMaliQuirk.filteredExts.clear();
        gMaliQuirk.filteredExtJoined.clear();
        std::string vendorStr = glVendor ? glVendor : "";
        std::string quirkOverride = getEnvStr("OPENFALCON_FLUTTER_MALI_QUIRKS");
        gMaliQuirk.active = (vendorStr.find("ARM") != std::string::npos && quirkOverride != "0") ||
                            (quirkOverride == "1");
        if (gMaliQuirk.active && glExts) {
            const char *p = glExts;
            while (*p) {
                while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r') ++p;
                if (!*p) break;
                const char *start = p;
                while (*p && *p != ' ' && *p != '\t' && *p != '\n' && *p != '\r') ++p;
                std::string tok(start, static_cast<size_t>(p - start));
                if (tok == "GL_EXT_multisampled_render_to_texture" ||
                    tok == "GL_EXT_multisampled_render_to_texture2" ||
                    tok == "GL_IMG_multisampled_render_to_texture" ||
                    tok == "GL_EXT_discard_framebuffer") {
                    continue;
                }
                if (!gMaliQuirk.filteredExtJoined.empty()) gMaliQuirk.filteredExtJoined.push_back(' ');
                gMaliQuirk.filteredExtJoined += tok;
                gMaliQuirk.filteredExts.push_back(std::move(tok));
            }
            std::fprintf(stderr, "[OpenFalcon/Flutter] Applied ARM libmali Impeller GLES quirks (filteredExts=%zu)\n",
                         gMaliQuirk.filteredExts.size());
        }

        (void)mEgl.makeCurrent(mEglDpy, kEglNoSurface, kEglNoSurface, kEglNoContext);
        std::fprintf(stderr, "[OpenFalcon/Flutter] Headless EGL GLES%d ready (surf=%p resCtx=%p)\n",
                     glVer, mEglMainSurf, mEglResourceCtx);
        return true;
    }

    bool onGlMakeCurrent() {
        if (mEglDpy == kEglNoDisplay || mEglMainCtx == kEglNoContext) return false;
        return mEgl.makeCurrent(mEglDpy, mEglMainSurf, mEglMainSurf, mEglMainCtx) == kEglTrue;
    }

    bool onGlClearCurrent() {
        if (mEglDpy == kEglNoDisplay) return true;
        return mEgl.makeCurrent(mEglDpy, kEglNoSurface, kEglNoSurface, kEglNoContext) == kEglTrue;
    }

    bool onGlMakeResourceCurrent() {
        if (mEglDpy == kEglNoDisplay || mEglResourceCtx == kEglNoContext) return false;
        return mEgl.makeCurrent(mEglDpy, mEglResourceSurf, mEglResourceSurf, mEglResourceCtx) == kEglTrue;
    }

    void *resolveGlProc(const char *name) {
        if (!name || !name[0]) return nullptr;
        if (gMaliQuirk.active) {
            if (std::strcmp(name, "glGetString") == 0) {
                return reinterpret_cast<void *>(&wrappedGlGetString);
            }
            if (std::strcmp(name, "glGetStringi") == 0) {
                return gMaliQuirk.realGetStringi ? reinterpret_cast<void *>(&wrappedGlGetStringi) : nullptr;
            }
            if (std::strcmp(name, "glGetIntegerv") == 0) {
                return reinterpret_cast<void *>(&wrappedGlGetIntegerv);
            }
            if (std::strcmp(name, "glFramebufferTexture2DMultisampleEXT") == 0 ||
                std::strcmp(name, "glRenderbufferStorageMultisampleEXT") == 0 ||
                std::strcmp(name, "glFramebufferTexture2DMultisampleIMG") == 0 ||
                std::strcmp(name, "glRenderbufferStorageMultisampleIMG") == 0 ||
                std::strcmp(name, "glDiscardFramebufferEXT") == 0) {
                return nullptr;
            }
            if (std::strcmp(name, "glInvalidateFramebuffer") == 0) {
                return reinterpret_cast<void *>(&noopGlInvalidateFramebuffer);
            }
            if (std::strcmp(name, "glInvalidateSubFramebuffer") == 0) {
                return reinterpret_cast<void *>(&noopGlInvalidateSubFramebuffer);
            }
        }
        if (void *p = mGlesHandle ? ::dlsym(mGlesHandle, name) : nullptr) return p;
        if (mEgl.getProcAddress) {
            if (void *p = mEgl.getProcAddress(name)) return p;
        }
        return mEglHandle ? ::dlsym(mEglHandle, name) : nullptr;
    }

    void destroyDmaFboRing() {
        for (size_t i = 0; i < openfalcon::kOfSubDmaBufSlots; ++i) {
            DmaFboSlot &s = mDmaSlots[i];
            if (s.fboId != 0 && mGl.deleteFramebuffers) {
                mGl.deleteFramebuffers(1, &s.fboId);
                s.fboId = 0;
            }
            if (s.texId != 0 && mGl.deleteTextures) {
                mGl.deleteTextures(1, &s.texId);
                s.texId = 0;
            }
            if (s.eglImage && mEgl.destroyImageKhr && mEglDpy != kEglNoDisplay) {
                (void)mEgl.destroyImageKhr(mEglDpy, s.eglImage);
                s.eglImage = nullptr;
            }
            if (s.dumbHandle != 0 && mDrmDumbFd >= 0) {
                OfDrmModeDestroyDumb dreq{};
                dreq.handle = s.dumbHandle;
                (void)::ioctl(mDrmDumbFd, kOfDrmIoctlModeDestroyDumb, &dreq);
                s.dumbHandle = 0;
            }
            s.pitch = 0;
        }
        if (mDmaDepthStencilRbo != 0 && mGl.deleteRenderbuffers) {
            mGl.deleteRenderbuffers(1, &mDmaDepthStencilRbo);
            mDmaDepthStencilRbo = 0;
        }
        if (mDrmDumbFd >= 0) {
            ::close(mDrmDumbFd);
            mDrmDumbFd = -1;
        }
        mDmaRingActive = false;
        mDmaRingW = 0;
        mDmaRingH = 0;
    }

    bool ensureDmaFboRing(int w, int h) {
        if (mDmaRingActive && mDmaRingW == w && mDmaRingH == h) {
            return true;
        }
        destroyDmaFboRing();
        if (!mCanAttemptDmaBuf || mDmaBufDisabled.load(std::memory_order_acquire) || mIpcFd < 0) {
            return false;
        }

        auto isGpuCardNode = [](const char *baseName) -> bool {
            std::string drvLink = std::string("/sys/class/drm/") + baseName + "/device/driver";
            char buf[256] = {};
            ssize_t len = ::readlink(drvLink.c_str(), buf, sizeof(buf) - 1);
            if (len <= 0) return true;
            buf[len] = '\0';
            std::string drvPath(buf);
            for (char &ch : drvPath) {
                ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
            }
            return drvPath.find("npu") == std::string::npos;
        };

        const char *cardBases[] = {"card0", "card1", "card2", "card3"};
        int drmFd = -1;
        for (const char *base : cardBases) {
            if (!isGpuCardNode(base)) continue;
            std::string path = std::string("/dev/dri/") + base;
            int fd = ::open(path.c_str(), O_RDWR | O_CLOEXEC);
            if (fd < 0) continue;
            OfDrmModeCreateDumb probe{};
            probe.height = 16;
            probe.width = 16;
            probe.bpp = 32;
            if (::ioctl(fd, kOfDrmIoctlModeCreateDumb, &probe) == 0) {
                OfDrmModeDestroyDumb dreq{probe.handle};
                (void)::ioctl(fd, kOfDrmIoctlModeDestroyDumb, &dreq);
                drmFd = fd;
                break;
            }
            ::close(fd);
        }
        if (drmFd < 0) {
            std::fprintf(stderr, "[OpenFalcon/Flutter] DMA-BUF disabled: no DRM dumb-capable card node\n");
            mDmaBufDisabled.store(true, std::memory_order_release);
            return false;
        }

        mDrmDumbFd = drmFd;
        int exportFds[openfalcon::kOfSubDmaBufSlots] = {-1, -1, -1, -1};
        uint32_t pitches[openfalcon::kOfSubDmaBufSlots] = {0, 0, 0, 0};
        auto closeExportFds = [&]() {
            for (size_t i = 0; i < openfalcon::kOfSubDmaBufSlots; ++i) {
                if (exportFds[i] >= 0) {
                    ::close(exportFds[i]);
                    exportFds[i] = -1;
                }
            }
        };

        mGl.genRenderbuffers(1, &mDmaDepthStencilRbo);
        mGl.bindRenderbuffer(kGlRenderbuffer, mDmaDepthStencilRbo);
        mGl.renderbufferStorage(kGlRenderbuffer, kGlDepth24Stencil8, w, h);
        bool useCombinedDs = true;

        bool ok = true;
        for (size_t i = 0; i < openfalcon::kOfSubDmaBufSlots; ++i) {
            OfDrmModeCreateDumb creq{};
            creq.height = static_cast<uint32_t>(h);
            creq.width = static_cast<uint32_t>(w);
            creq.bpp = 32;
            if (::ioctl(mDrmDumbFd, kOfDrmIoctlModeCreateDumb, &creq) != 0 || creq.handle == 0 || creq.pitch == 0) {
                ok = false;
                break;
            }
            mDmaSlots[i].dumbHandle = creq.handle;
            mDmaSlots[i].pitch = creq.pitch;
            pitches[i] = creq.pitch;

            OfDrmPrimeHandle preq{};
            preq.handle = creq.handle;
            preq.flags = O_RDWR | O_CLOEXEC;
            if (::ioctl(mDrmDumbFd, kOfDrmIoctlPrimeHandleToFd, &preq) != 0 || preq.fd < 0) {
                ok = false;
                break;
            }
            exportFds[i] = preq.fd;

            const OfEglInt imgAttribs[] = {
                kEglWidth, w,
                kEglHeight, h,
                kEglLinuxDrmFourccExt, static_cast<OfEglInt>(openfalcon::kOfDrmFormatArgb8888),
                kEglDmaBufPlane0FdExt, exportFds[i],
                kEglDmaBufPlane0OffsetExt, 0,
                kEglDmaBufPlane0PitchExt, static_cast<OfEglInt>(creq.pitch),
                kEglNone
            };
            void *img = mEgl.createImageKhr(mEglDpy, kEglNoContext, kEglLinuxDmaBufExt, nullptr, imgAttribs);
            if (!img) {
                ok = false;
                break;
            }
            mDmaSlots[i].eglImage = img;

            mGl.genTextures(1, &mDmaSlots[i].texId);
            mGl.bindTexture(kGlTexture2d, mDmaSlots[i].texId);
            mGl.texParameteri(kGlTexture2d, kGlTextureMinFilter, kGlLinear);
            mGl.texParameteri(kGlTexture2d, kGlTextureMagFilter, kGlLinear);
            mGl.texParameteri(kGlTexture2d, kGlTextureWrapS, kGlClampToEdge);
            mGl.texParameteri(kGlTexture2d, kGlTextureWrapT, kGlClampToEdge);
            mGl.eglImageTargetTexture2dOes(kGlTexture2d, img);

            mGl.genFramebuffers(1, &mDmaSlots[i].fboId);
            mGl.bindFramebuffer(kGlFramebuffer, mDmaSlots[i].fboId);
            mGl.framebufferTexture2d(kGlFramebuffer, kGlColorAttachment0, kGlTexture2d, mDmaSlots[i].texId, 0);
            if (useCombinedDs) {
                mGl.framebufferRenderbuffer(kGlFramebuffer, kGlDepthAttachment, kGlRenderbuffer, mDmaDepthStencilRbo);
                mGl.framebufferRenderbuffer(kGlFramebuffer, kGlStencilAttachment, kGlRenderbuffer, mDmaDepthStencilRbo);
                if (mGl.checkFramebufferStatus(kGlFramebuffer) != kGlFramebufferComplete && i == 0) {
                    useCombinedDs = false;
                    mGl.framebufferRenderbuffer(kGlFramebuffer, kGlDepthAttachment, kGlRenderbuffer, 0);
                    mGl.renderbufferStorage(kGlRenderbuffer, kGlStencilIndex8, w, h);
                    mGl.framebufferRenderbuffer(kGlFramebuffer, kGlStencilAttachment, kGlRenderbuffer, mDmaDepthStencilRbo);
                }
            } else {
                mGl.framebufferRenderbuffer(kGlFramebuffer, kGlStencilAttachment, kGlRenderbuffer, mDmaDepthStencilRbo);
            }
            if (mGl.checkFramebufferStatus(kGlFramebuffer) != kGlFramebufferComplete) {
                ok = false;
                break;
            }
        }
        mGl.bindTexture(kGlTexture2d, 0);
        mGl.bindRenderbuffer(kGlRenderbuffer, 0);

        if (!ok) {
            closeExportFds();
            destroyDmaFboRing();
            std::fprintf(stderr, "[OpenFalcon/Flutter] DMA-BUF ring setup failed (%dx%d), falling back to SHM\n", w, h);
            mDmaBufDisabled.store(true, std::memory_order_release);
            return false;
        }

        const uint32_t nextGen = mDmaRingGen.fetch_add(1, std::memory_order_relaxed) + 1u;
        openfalcon::OfSubEngineMsg setup{};
        setup.type = static_cast<uint32_t>(openfalcon::OfSubMsgType::DmaBufSetup);
        setup.param0 = (static_cast<uint32_t>(w) << 16) | static_cast<uint32_t>(h);
        setup.param1 = openfalcon::kOfDrmFormatArgb8888;
        setup.reserved = nextGen;
        std::snprintf(setup.text, sizeof(setup.text), "%u,%u,%u,%u",
                      pitches[0], pitches[1], pitches[2], pitches[3]);

        bool sent = false;
        {
            std::lock_guard<std::mutex> lk(mIpcSendMutex);
            sent = openfalcon::sendOfSubEnginePacketWithFds(
                mIpcFd, setup, exportFds, openfalcon::kOfSubDmaBufSlots, 250);
        }
        closeExportFds();
        if (!sent) {
            destroyDmaFboRing();
            std::fprintf(stderr, "[OpenFalcon/Flutter] DmaBufSetup IPC send failed, falling back to SHM\n");
            mDmaBufDisabled.store(true, std::memory_order_release);
            return false;
        }

        mDmaRingActive = true;
        mDmaRingW = w;
        mDmaRingH = h;
        mActiveDmaSlot = 0;
        mLastPresentedDmaSlot.store(-1, std::memory_order_release);
        mHostHeldDmaSlot.store(-1, std::memory_order_release);
        mPrevHostHeldDmaSlot.store(-1, std::memory_order_release);
        std::fprintf(stderr, "[OpenFalcon/Flutter] Zero-copy DMA-BUF ring active (gen=%u, %dx%d, slots=%zu, pitches=%u,%u,%u,%u)\n",
                     nextGen, w, h, openfalcon::kOfSubDmaBufSlots,
                     pitches[0], pitches[1], pitches[2], pitches[3]);
        return true;
    }

    uint32_t onGlRequestFbo(const FlutterFrameInfo *info) {
        int w = (info && info->size.width > 0) ? static_cast<int>(info->size.width) : mWidth;
        int h = (info && info->size.height > 0) ? static_cast<int>(info->size.height) : mHeight;
        if (w <= 0) w = mWidth;
        if (h <= 0) h = mHeight;

        if (mCanAttemptDmaBuf && !mDmaBufDisabled.load(std::memory_order_acquire)) {
            if (ensureDmaFboRing(w, h)) {
                const int held = mHostHeldDmaSlot.load(std::memory_order_acquire);
                const int prevHeld = mPrevHostHeldDmaSlot.load(std::memory_order_acquire);
                const int last = mLastPresentedDmaSlot.load(std::memory_order_acquire);
                int pick = (mActiveDmaSlot + 1) % static_cast<int>(openfalcon::kOfSubDmaBufSlots);
                for (size_t k = 0; k < openfalcon::kOfSubDmaBufSlots; ++k) {
                    const int cand = (mActiveDmaSlot + 1 + static_cast<int>(k)) %
                                     static_cast<int>(openfalcon::kOfSubDmaBufSlots);
                    if (cand != last && cand != held && cand != prevHeld) {
                        pick = cand;
                        break;
                    }
                }
                mActiveDmaSlot = pick;
                mFboW = w;
                mFboH = h;
                mGl.bindFramebuffer(kGlFramebuffer, mDmaSlots[pick].fboId);
                return mDmaSlots[pick].fboId;
            }
        } else if (mDmaRingActive) {
            destroyDmaFboRing();
        }

        if (mFboId != 0 && mFboW == w && mFboH == h) {
            mGl.bindFramebuffer(kGlFramebuffer, mFboId);
            return mFboId;
        }

        destroyGlFbo();
        mFboW = w;
        mFboH = h;

        mGl.genTextures(1, &mFboTexId);
        mGl.bindTexture(kGlTexture2d, mFboTexId);
        mGl.texParameteri(kGlTexture2d, kGlTextureMinFilter, kGlLinear);
        mGl.texParameteri(kGlTexture2d, kGlTextureMagFilter, kGlLinear);
        mGl.texParameteri(kGlTexture2d, kGlTextureWrapS, kGlClampToEdge);
        mGl.texParameteri(kGlTexture2d, kGlTextureWrapT, kGlClampToEdge);
        mGl.texImage2d(kGlTexture2d, 0, static_cast<OfGlInt>(kGlRgba), w, h, 0, kGlRgba, kGlUnsignedByte, nullptr);

        mGl.genFramebuffers(1, &mFboId);
        mGl.bindFramebuffer(kGlFramebuffer, mFboId);
        mGl.framebufferTexture2d(kGlFramebuffer, kGlColorAttachment0, kGlTexture2d, mFboTexId, 0);

        mGl.genRenderbuffers(1, &mFboDepthStencilRbo);
        mGl.bindRenderbuffer(kGlRenderbuffer, mFboDepthStencilRbo);
        mGl.renderbufferStorage(kGlRenderbuffer, kGlDepth24Stencil8, w, h);
        mGl.framebufferRenderbuffer(kGlFramebuffer, kGlDepthAttachment, kGlRenderbuffer, mFboDepthStencilRbo);
        mGl.framebufferRenderbuffer(kGlFramebuffer, kGlStencilAttachment, kGlRenderbuffer, mFboDepthStencilRbo);

        if (mGl.checkFramebufferStatus(kGlFramebuffer) != kGlFramebufferComplete) {
            mGl.framebufferRenderbuffer(kGlFramebuffer, kGlDepthAttachment, kGlRenderbuffer, 0);
            mGl.renderbufferStorage(kGlRenderbuffer, kGlStencilIndex8, w, h);
            mGl.framebufferRenderbuffer(kGlFramebuffer, kGlStencilAttachment, kGlRenderbuffer, mFboDepthStencilRbo);
        }

        OfGlEnum status = mGl.checkFramebufferStatus(kGlFramebuffer);
        if (status != kGlFramebufferComplete) {
            std::fprintf(stderr, "[OpenFalcon/Flutter] FBO incomplete (0x%x) for %dx%d\n", status, w, h);
        }
        mGl.bindTexture(kGlTexture2d, 0);
        mGl.bindRenderbuffer(kGlRenderbuffer, 0);
        return mFboId;
    }

    void destroyGlFbo() {
        if (mFboId != 0 && mGl.deleteFramebuffers) {
            mGl.deleteFramebuffers(1, &mFboId);
            mFboId = 0;
        }
        if (mFboTexId != 0 && mGl.deleteTextures) {
            mGl.deleteTextures(1, &mFboTexId);
            mFboTexId = 0;
        }
        if (mFboDepthStencilRbo != 0 && mGl.deleteRenderbuffers) {
            mGl.deleteRenderbuffers(1, &mFboDepthStencilRbo);
            mFboDepthStencilRbo = 0;
        }
        mFboW = 0;
        mFboH = 0;
    }

    bool onGlPresent() {
        if (!mHdr || !mUiShmMap) return false;
        if (!mVisible.load(std::memory_order_acquire)) return true;

        if (mDmaRingActive && !mDmaBufDisabled.load(std::memory_order_acquire)) {
            int fenceFd = -1;
            if (mHasNativeFenceExport && mEgl.createSyncKhr && mEgl.dupNativeFenceFdAndroid && mEgl.destroySyncKhr) {
                const OfEglInt syncAttribs[] = {
                    kEglSyncNativeFenceFdAndroid, kEglNoNativeFenceFdAndroid,
                    kEglNone
                };
                void *sync = mEgl.createSyncKhr(mEglDpy, kEglSyncNativeFenceAndroid, syncAttribs);
                if (sync) {
                    mGl.flush();
                    int dupFd = mEgl.dupNativeFenceFdAndroid(mEglDpy, sync);
                    if (dupFd >= 0) {
                        fenceFd = dupFd;
                    }
                    (void)mEgl.destroySyncKhr(mEglDpy, sync);
                } else {
                    mGl.flush();
                }
            } else {
                // Without cross-process Android native fence fds, retire Flutter's render pass
                // into this slot before notifying Host so Rockchip CMA/GEM reads never see stale N-3 frames.
                bool waited = false;
                if (mHasFenceSync) {
                    void *sync = mEgl.createSyncKhr(mEglDpy, kEglSyncFenceKhr, nullptr);
                    if (sync) {
                        (void)mEgl.clientWaitSyncKhr(mEglDpy, sync, kEglSyncFlushCommandsBitKhr, 100000000ULL);
                        (void)mEgl.destroySyncKhr(mEglDpy, sync);
                        waited = true;
                    }
                }
                if (!waited) {
                    if (mGl.finish) mGl.finish();
                    else mGl.flush();
                }
            }

            const uint32_t slot = static_cast<uint32_t>(mActiveDmaSlot);
            mLastPresentedDmaSlot.store(mActiveDmaSlot, std::memory_order_release);
            __atomic_store_n(&mHdr->uiReadySlot, slot, __ATOMIC_RELEASE);
            const uint32_t seq = __atomic_add_fetch(&mHdr->uiFrameSeq, 1u, __ATOMIC_RELEASE);
            __atomic_store_n(&mHdr->bootDone,
                             1u | openfalcon::kOfSubBootCapChunkedIpc | openfalcon::kOfSubBootCapDmaBuf,
                             __ATOMIC_RELEASE);

            openfalcon::OfSubEngineMsg msg{};
            msg.type = static_cast<uint32_t>(openfalcon::OfSubMsgType::FramePresented);
            msg.param0 = seq;
            msg.param1 = slot | openfalcon::kOfSubFrameFlagDmaBuf;
            msg.reserved = (static_cast<uint32_t>(mFboW) << 16) | static_cast<uint32_t>(mFboH);
            bool sent = false;
            {
                std::lock_guard<std::mutex> lk(mIpcSendMutex);
                sent = openfalcon::sendOfSubEnginePacketWithFds(
                    mIpcFd, msg, fenceFd >= 0 ? &fenceFd : nullptr, fenceFd >= 0 ? 1u : 0u, 100);
            }
            if (fenceFd >= 0) {
                ::close(fenceFd);
            }
            return sent;
        }

        if (mFboId == 0 || mFboW <= 0 || mFboH <= 0) return false;

        mGl.bindFramebuffer(kGlFramebuffer, mFboId);
        mGl.pixelStorei(kGlPackAlignment, 4);

        const size_t rowBytes = static_cast<size_t>(mFboW) * 4u;
        mGlReadBuf.resize(rowBytes * static_cast<size_t>(mFboH));
        const OfGlEnum readFmt = mHasReadFormatBgra ? kGlBgraExt : kGlRgba;
        mGl.readPixels(0, 0, mFboW, mFboH, readFmt, kGlUnsignedByte, mGlReadBuf.data());

        std::lock_guard<std::mutex> lk(mFrameMutex);
        int nextSlot = 1 - (mCurSlot & 1);
        uint8_t *dstBase = mUiShmMap + mHdr->uiOffset[nextSlot];
        const size_t copyRows = std::min<size_t>(static_cast<size_t>(mFboH), static_cast<size_t>(mHeight));
        const size_t copyPixels = std::min<size_t>(static_cast<size_t>(mFboW), static_cast<size_t>(mWidth));

        // OpenGL FBO origin is bottom-left; SHM Cairo ARGB32 (LE BGRA8) is top-down.
        if (mHasReadFormatBgra) {
            const size_t copyBytes = copyPixels * 4u;
            for (size_t y = 0; y < copyRows; ++y) {
                const size_t srcY = static_cast<size_t>(mFboH) - 1u - y;
                std::memcpy(dstBase + y * static_cast<size_t>(mStride),
                            mGlReadBuf.data() + srcY * rowBytes,
                            copyBytes);
            }
        } else {
            for (size_t y = 0; y < copyRows; ++y) {
                const size_t srcY = static_cast<size_t>(mFboH) - 1u - y;
                const uint8_t *src8 = mGlReadBuf.data() + srcY * rowBytes;
                uint8_t *dst8 = dstBase + y * static_cast<size_t>(mStride);
                size_t x = 0;
#if defined(__aarch64__) || defined(__ARM_NEON)
                for (; x + 8u <= copyPixels; x += 8u) {
                    uint8x8x4_t px = vld4_u8(src8 + x * 4u);
                    uint8x8_t tmp = px.val[0];
                    px.val[0] = px.val[2];
                    px.val[2] = tmp;
                    vst4_u8(dst8 + x * 4u, px);
                }
#endif
                const uint32_t *src32 = reinterpret_cast<const uint32_t *>(src8);
                uint32_t *dst32 = reinterpret_cast<uint32_t *>(dst8);
                for (; x < copyPixels; ++x) {
                    uint32_t px = src32[x];
                    dst32[x] = (px & 0xFF00FF00u) | ((px & 0x00FF0000u) >> 16) | ((px & 0x000000FFu) << 16);
                }
            }
        }
        if (copyRows < static_cast<size_t>(mHeight)) {
            std::memset(dstBase + copyRows * static_cast<size_t>(mStride), 0,
                        (static_cast<size_t>(mHeight) - copyRows) * static_cast<size_t>(mStride));
        }

        mCurSlot = nextSlot;
        __atomic_store_n(&mHdr->uiReadySlot, static_cast<uint32_t>(nextSlot), __ATOMIC_RELEASE);
        uint32_t seq = __atomic_add_fetch(&mHdr->uiFrameSeq, 1u, __ATOMIC_RELEASE);
        __atomic_store_n(&mHdr->bootDone, 1u | openfalcon::kOfSubBootCapChunkedIpc, __ATOMIC_RELEASE);

        openfalcon::OfSubEngineMsg msg{};
        msg.type = static_cast<uint32_t>(openfalcon::OfSubMsgType::FramePresented);
        msg.param0 = seq;
        msg.param1 = static_cast<uint32_t>(nextSlot);
        sendIpcMsg(msg);
        return true;
    }

    bool onSoftwarePresent(const void *allocation, size_t rowBytes, size_t height) {
        if (!allocation || !mHdr || !mUiShmMap) return false;
        if (!mVisible.load(std::memory_order_acquire)) return true;

        std::lock_guard<std::mutex> lk(mFrameMutex);
        int nextSlot = 1 - (mCurSlot & 1);
        uint8_t *dst = mUiShmMap + mHdr->uiOffset[nextSlot];
        const uint8_t *src = static_cast<const uint8_t *>(allocation);
        const size_t copyRows = std::min<size_t>(height, static_cast<size_t>(mHeight));
        const size_t copyBytes = std::min<size_t>(rowBytes, static_cast<size_t>(mStride));

        for (size_t y = 0; y < copyRows; ++y) {
            std::memcpy(dst + y * static_cast<size_t>(mStride), src + y * rowBytes, copyBytes);
        }
        if (copyRows < static_cast<size_t>(mHeight)) {
            std::memset(dst + copyRows * static_cast<size_t>(mStride), 0,
                        (static_cast<size_t>(mHeight) - copyRows) * static_cast<size_t>(mStride));
        }

        mCurSlot = nextSlot;
        __atomic_store_n(&mHdr->uiReadySlot, static_cast<uint32_t>(nextSlot), __ATOMIC_RELEASE);
        uint32_t seq = __atomic_add_fetch(&mHdr->uiFrameSeq, 1u, __ATOMIC_RELEASE);
        __atomic_store_n(&mHdr->bootDone, 1u | openfalcon::kOfSubBootCapChunkedIpc, __ATOMIC_RELEASE);

        openfalcon::OfSubEngineMsg msg{};
        msg.type = static_cast<uint32_t>(openfalcon::OfSubMsgType::FramePresented);
        msg.param0 = seq;
        msg.param1 = static_cast<uint32_t>(nextSlot);
        sendIpcMsg(msg);
        return true;
    }

    bool sendIpcMsg(const openfalcon::OfSubEngineMsg &msg) {
        if (mIpcFd < 0) return false;
        std::lock_guard<std::mutex> lk(mIpcSendMutex);
        return ::send(mIpcFd, &msg, sizeof(msg), MSG_NOSIGNAL) == static_cast<ssize_t>(sizeof(msg));
    }

    void sendNavExit(const std::string &appId = "", const std::string &page = "index", bool forceClose = true) {
        openfalcon::OfSubEngineMsg msg{};
        msg.type = static_cast<uint32_t>(openfalcon::OfSubMsgType::NavRequest);
        msg.param0 = forceClose ? 1u : 0u;
        if (!appId.empty()) std::snprintf(msg.appId, sizeof(msg.appId), "%s", appId.c_str());
        if (!page.empty()) std::snprintf(msg.text, sizeof(msg.text), "%s", page.c_str());
        sendIpcMsg(msg);
    }

    void replyPlatformMessage(const FlutterPlatformMessage *msg, const std::string &payload) {
        if (!msg || !msg->response_handle || !mProcs.SendPlatformMessageResponse) return;
        mProcs.SendPlatformMessageResponse(
            mEngine,
            msg->response_handle,
            reinterpret_cast<const uint8_t *>(payload.data()),
            payload.size());
    }

    void sendJsonToFlutter(const char *channel, const std::string &jsonPayload) {
        if (!mEngine || !mProcs.SendPlatformMessage) return;
        FlutterPlatformMessage pm{};
        pm.struct_size = sizeof(FlutterPlatformMessage);
        pm.channel = channel;
        pm.message = reinterpret_cast<const uint8_t *>(jsonPayload.data());
        pm.message_size = jsonPayload.size();
        pm.response_handle = nullptr;
        mProcs.SendPlatformMessage(mEngine, &pm);
    }

    void onPlatformMessage(const FlutterPlatformMessage *msg) {
        if (!msg || !msg->channel) return;
        std::string ch(msg->channel);
        std::string body;
        if (msg->message && msg->message_size > 0) {
            body.assign(reinterpret_cast<const char *>(msg->message), msg->message_size);
        }

        if (ch == "flutter/platform") {
            std::string method = jsonExtractStr(body, "method");
            if (method == "SystemNavigator.pop") {
                replyPlatformMessage(msg, "[null]");
                sendNavExit("", "index", true);
                mQuit = true;
                return;
            }
            if (method == "Clipboard.setData") {
                mClipboardText = jsonExtractStr(body, "text");
                replyPlatformMessage(msg, "[null]");
                return;
            }
            if (method == "Clipboard.getData") {
                replyPlatformMessage(msg, "[{\"text\":\"" + jsonEscape(mClipboardText) + "\"}]");
                return;
            }
            replyPlatformMessage(msg, "[null]");
            return;
        }

        if (ch == "flutter/textinput") {
            std::string method = jsonExtractStr(body, "method");
            if (method == "TextInput.setClient") {
                mTextClientId = jsonExtractFirstArrayInt(body, 1);
                mTextHint = jsonExtractStr(body, "hintText");
                if (mTextHint.empty()) mTextHint = jsonExtractStr(body, "labelText");
                mTextMaxLen = std::max(1, jsonExtractInt(body, "maxLength", 256));
                std::string act = jsonExtractStr(body, "inputAction");
                mTextInputAction = act.empty() ? "TextInputAction.done" : act;
                if (body.find("TextInputType.number") != std::string::npos ||
                    body.find("TextInputType.phone") != std::string::npos) {
                    mTextInitialPage = 2;
                } else if (body.find("TextInputType.emailAddress") != std::string::npos ||
                           body.find("TextInputType.url") != std::string::npos ||
                           body.find("TextInputType.visiblePassword") != std::string::npos) {
                    mTextInitialPage = 3;
                } else {
                    mTextInitialPage = 0;
                }
                replyPlatformMessage(msg, "[null]");
                return;
            }
            if (method == "TextInput.setEditingState") {
                mEditingText = jsonExtractStr(body, "text");
                replyPlatformMessage(msg, "[null]");
                return;
            }
            if (method == "TextInput.show") {
                mImeUuid = "fl_ime_" + std::to_string(++mImeSeq);
                openfalcon::OfSubEngineMsg req{};
                req.type = static_cast<uint32_t>(openfalcon::OfSubMsgType::ImeOpenRequest);
                req.param0 = static_cast<uint32_t>(mTextMaxLen);
                req.param1 = static_cast<uint32_t>(mTextInitialPage);
                std::snprintf(req.appId, sizeof(req.appId), "%s", mImeUuid.c_str());
                std::string jsonArgs = "{\"text\":\"" + jsonEscape(mEditingText) +
                                       "\",\"placeholder\":\"" + jsonEscape(mTextHint) + "\"}";
                std::snprintf(req.text, sizeof(req.text), "%s", jsonArgs.c_str());
                sendIpcMsg(req);
                replyPlatformMessage(msg, "[null]");
                return;
            }
            if (method == "TextInput.hide" || method == "TextInput.clearClient") {
                if (!mImeUuid.empty()) {
                    openfalcon::OfSubEngineMsg req{};
                    req.type = static_cast<uint32_t>(openfalcon::OfSubMsgType::ImeCloseRequest);
                    req.param0 = (method == "TextInput.clearClient") ? 1u : 0u;
                    std::snprintf(req.appId, sizeof(req.appId), "%s", mImeUuid.c_str());
                    sendIpcMsg(req);
                }
                if (method == "TextInput.clearClient") {
                    mTextClientId = 0;
                    mEditingText.clear();
                    mTextHint.clear();
                    mTextInputAction = "TextInputAction.done";
                    mTextInitialPage = 0;
                }
                replyPlatformMessage(msg, "[null]");
                return;
            }
            replyPlatformMessage(msg, "[null]");
            return;
        }

        if (ch == "openfalcon/bridge") {
            std::string method = jsonExtractStr(body, "method");
            std::string argsRaw = jsonExtractRawField(body, "args");
            if (method.empty()) {
                replyPlatformMessage(msg, "[\"bad_args\",\"missing method\",null]");
                return;
            }
            uint32_t reqId = ++mRpcSeq;
            if (msg->response_handle) {
                // Transfer ownership? Embedder response_handle passed to platform_message_callback
                // remains valid until SendPlatformMessageResponse is called on it.
                mPendingRpcs[reqId] = msg->response_handle;
            }
            bool sent = false;
            {
                std::lock_guard<std::mutex> lk(mIpcSendMutex);
                sent = openfalcon::sendOfSubEngineTextMsg(
                    mIpcFd,
                    openfalcon::OfSubMsgType::ChannelRpcReq,
                    reqId,
                    openfalcon::kOfSubReqCapChunkedIpc,
                    method,
                    argsRaw,
                    /*peerSupportsChunking=*/true);
            }
            if (!sent) {
                auto it = mPendingRpcs.find(reqId);
                if (it != mPendingRpcs.end()) {
                    mProcs.SendPlatformMessageResponse(
                        mEngine, it->second,
                        reinterpret_cast<const uint8_t *>("[\"ipc_err\",\"send failed\",null]"), 29);
                    mPendingRpcs.erase(it);
                }
            }
            return;
        }

        if (ch.rfind("flutter/", 0) != 0 &&
            ch.rfind("openfalcon/", 0) != 0 &&
            ch.rfind("of_loopback/", 0) != 0 &&
            mEngine && mProcs.SendPlatformMessage) {
            std::string loopCh = "of_loopback/" + ch;
            FlutterPlatformMessageResponseHandle *fwdResp = nullptr;
            if (msg->response_handle && mProcs.PlatformMessageCreateResponseHandle) {
                struct LoopbackCtx {
                    FlutterSubEngineApp *self;
                    const FlutterPlatformMessageResponseHandle *orig;
                };
                auto *ctx = new LoopbackCtx{this, msg->response_handle};
                mPendingLoopbacks.insert(msg->response_handle);
                FlutterEngineResult rc = mProcs.PlatformMessageCreateResponseHandle(
                    mEngine,
                    [](const uint8_t *data, size_t size, void *ud) {
                        auto *c = static_cast<LoopbackCtx *>(ud);
                        if (c->self && c->self->mEngine &&
                            c->self->mPendingLoopbacks.erase(c->orig) > 0 &&
                            c->self->mProcs.SendPlatformMessageResponse) {
                            c->self->mProcs.SendPlatformMessageResponse(
                                c->self->mEngine, c->orig, data, size);
                        }
                        delete c;
                    },
                    ctx,
                    &fwdResp);
                if (rc != kSuccess || !fwdResp) {
                    mPendingLoopbacks.erase(msg->response_handle);
                    delete ctx;
                    mProcs.SendPlatformMessageResponse(mEngine, msg->response_handle, nullptr, 0);
                    return;
                }
            }
            FlutterPlatformMessage pm{};
            pm.struct_size = sizeof(FlutterPlatformMessage);
            pm.channel = loopCh.c_str();
            pm.message = msg->message;
            pm.message_size = msg->message_size;
            pm.response_handle = fwdResp;
            mProcs.SendPlatformMessage(mEngine, &pm);
            if (fwdResp && mProcs.PlatformMessageReleaseResponseHandle) {
                mProcs.PlatformMessageReleaseResponseHandle(mEngine, fwdResp);
            }
            return;
        }

        if (msg->response_handle) {
            mProcs.SendPlatformMessageResponse(mEngine, msg->response_handle, nullptr, 0);
        }
    }

    void handleTouch(uint32_t rawPhase, uint32_t slot, float x, float y) {
        if (!mEngine || !mProcs.SendPointerEvent) return;
        const size_t sIdx = std::min<size_t>(slot, kMaxTouchSlots - 1);
        const uint64_t tsUs = (mProcs.GetCurrentTime ? mProcs.GetCurrentTime() : 0) / 1000ULL;

        auto sendPtr = [&](FlutterPointerPhase ph) {
            FlutterPointerEvent ev{};
            ev.struct_size = sizeof(FlutterPointerEvent);
            ev.phase = ph;
            ev.timestamp = static_cast<size_t>(tsUs);
            ev.x = static_cast<double>(x);
            ev.y = static_cast<double>(y);
            ev.device = static_cast<int32_t>(sIdx + 1);
            ev.signal_kind = kFlutterPointerSignalKindNone;
            ev.device_kind = kFlutterPointerDeviceKindTouch;
            ev.view_id = 0;
            mProcs.SendPointerEvent(mEngine, &ev, 1);
        };

        switch (rawPhase) {
            case 0: // Down
                if (!mTouchAdded[sIdx]) {
                    sendPtr(kAdd);
                    mTouchAdded[sIdx] = true;
                }
                sendPtr(kDown);
                mTouchDown[sIdx] = true;
                break;
            case 1: // Move
                if (mTouchDown[sIdx]) sendPtr(kMove);
                break;
            case 2: // Up
                if (mTouchDown[sIdx]) {
                    sendPtr(kUp);
                    mTouchDown[sIdx] = false;
                }
                break;
            case 3: // Cancel
                if (mTouchDown[sIdx]) {
                    sendPtr(kCancel);
                    mTouchDown[sIdx] = false;
                }
                break;
            default:
                break;
        }
    }

    void handleNavigateBack() {
        if (!mEngine || !mProcs.SendPlatformMessage || !mProcs.PlatformMessageCreateResponseHandle) {
            sendNavExit("", "index", true);
            return;
        }
        FlutterPlatformMessageResponseHandle *respHandle = nullptr;
        FlutterEngineResult rc = mProcs.PlatformMessageCreateResponseHandle(
            mEngine,
            [](const uint8_t *data, size_t size, void *ud) {
                auto *self = static_cast<FlutterSubEngineApp *>(ud);
                std::string resp = (data && size > 0)
                                       ? std::string(reinterpret_cast<const char *>(data), size)
                                       : std::string();
                const bool handled = (resp.find("true") != std::string::npos);
                if (!handled) {
                    self->sendNavExit("", "index", true);
                    self->mQuit = true;
                }
            },
            this,
            &respHandle);
        if (rc != kSuccess || !respHandle) {
            sendNavExit("", "index", true);
            return;
        }
        static const char kPopJson[] = "{\"method\":\"popRoute\",\"args\":null}";
        FlutterPlatformMessage pm{};
        pm.struct_size = sizeof(FlutterPlatformMessage);
        pm.channel = "flutter/navigation";
        pm.message = reinterpret_cast<const uint8_t *>(kPopJson);
        pm.message_size = sizeof(kPopJson) - 1;
        pm.response_handle = respHandle;
        mProcs.SendPlatformMessage(mEngine, &pm);
        mProcs.PlatformMessageReleaseResponseHandle(mEngine, respHandle);
    }

    void drainIpc() {
        for (;;) {
            openfalcon::OfSubEngineMsg msg{};
            ssize_t n = ::recv(mIpcFd, &msg, sizeof(msg), MSG_DONTWAIT);
            if (n <= 0) {
                if (n == 0) {
                    mQuit = true;
                } else if (errno == EINTR) {
                    continue;
                }
                break;
            }
            if (static_cast<size_t>(n) < sizeof(openfalcon::OfSubEngineMsg)) continue;
            std::string fullText;
            if (!mIpcAssembler.consume(msg, fullText)) {
                continue;
            }
            switch (static_cast<openfalcon::OfSubMsgType>(msg.type)) {
                case openfalcon::OfSubMsgType::TouchEvent:
                    handleTouch(msg.param0, msg.param1, msg.x, msg.y);
                    break;
                case openfalcon::OfSubMsgType::NavigateBack:
                    handleNavigateBack();
                    break;
                case openfalcon::OfSubMsgType::SetRotate180:
                    if (mHdr) {
                        __atomic_store_n(&mHdr->rotate180, msg.param0 ? 1u : 0u, __ATOMIC_RELEASE);
                    }
                    break;
                case openfalcon::OfSubMsgType::LifecycleShow: {
                    bool vis = (msg.param0 != 0);
                    mVisible.store(vis, std::memory_order_release);
                    sendJsonToFlutter("flutter/lifecycle",
                                      vis ? "AppLifecycleState.resumed" : "AppLifecycleState.paused");
                    if (vis && mEngine && mProcs.ScheduleFrame) {
                        mProcs.ScheduleFrame(mEngine);
                    }
                    break;
                }
                case openfalcon::OfSubMsgType::Shutdown:
                    mQuit = true;
                    return;
                case openfalcon::OfSubMsgType::FrameAck:
                    if (mDmaRingActive && (msg.param1 & openfalcon::kOfSubFrameFlagDmaBuf) != 0) {
                        const int ackedSlot = static_cast<int>(msg.param1 & 0xFFu) %
                                              static_cast<int>(openfalcon::kOfSubDmaBufSlots);
                        const int prev = mHostHeldDmaSlot.exchange(ackedSlot, std::memory_order_acq_rel);
                        if (prev >= 0 && prev != ackedSlot) {
                            mPrevHostHeldDmaSlot.store(prev, std::memory_order_release);
                        }
                    }
                    break;
                case openfalcon::OfSubMsgType::DmaBufAck:
                    if (msg.param1 == 0 && msg.param0 == mDmaRingGen.load(std::memory_order_acquire)) {
                        std::fprintf(stderr,
                                     "[OpenFalcon/Flutter] Host rejected DMA-BUF ring gen=%u; switching to SHM fallback\n",
                                     msg.param0);
                        mDmaBufDisabled.store(true, std::memory_order_release);
                        if (mEngine && mProcs.ScheduleFrame) {
                            mProcs.ScheduleFrame(mEngine);
                        }
                    }
                    break;
                case openfalcon::OfSubMsgType::ImeResult: {
                    bool confirmed = (msg.param0 != 0);
                    if (confirmed && mTextClientId > 0) {
                        std::string committed = std::move(fullText);
                        mEditingText = committed;
                        int u16Len = utf16LengthOfUtf8(committed);
                        std::string updatePayload =
                            "{\"method\":\"TextInputClient.updateEditingState\",\"args\":[" +
                            std::to_string(mTextClientId) + ",{\"text\":\"" + jsonEscape(committed) +
                            "\",\"selectionBase\":" + std::to_string(u16Len) +
                            ",\"selectionExtent\":" + std::to_string(u16Len) +
                            ",\"composingBase\":-1,\"composingExtent\":-1}]}";
                        sendJsonToFlutter("flutter/textinput", updatePayload);
                        std::string actionPayload =
                            "{\"method\":\"TextInputClient.performAction\",\"args\":[" +
                            std::to_string(mTextClientId) + ",\"" +
                            jsonEscape(mTextInputAction.empty() ? "TextInputAction.done" : mTextInputAction) +
                            "\"]}";
                        sendJsonToFlutter("flutter/textinput", actionPayload);
                    }
                    break;
                }
                case openfalcon::OfSubMsgType::ChannelRpcResp: {
                    auto it = mPendingRpcs.find(msg.param0);
                    if (it != mPendingRpcs.end()) {
                        bool ok = (msg.param1 != 0);
                        std::string payload = std::move(fullText);
                        if (payload.empty()) payload = ok ? "null" : "\"error\"";
                        std::string env = ok ? ("[" + payload + "]")
                                             : ("[\"rpc_error\"," + payload + ",null]");
                        mProcs.SendPlatformMessageResponse(
                            mEngine, it->second,
                            reinterpret_cast<const uint8_t *>(env.data()), env.size());
                        mPendingRpcs.erase(it);
                    }
                    break;
                }
                case openfalcon::OfSubMsgType::AidEvent: {
                    std::string evType(msg.appId, strnlen(msg.appId, sizeof(msg.appId)));
                    std::string rawJson = std::move(fullText);
                    if (rawJson.empty()) rawJson = "{}";
                    if ((evType == "scan_result" || evType == "asr_result") && mTextClientId > 0) {
                        const bool ok = (rawJson.find("\"ok\":true") != std::string::npos ||
                                         rawJson.find("\"ok\": true") != std::string::npos);
                        std::string addTxt = jsonExtractStr(rawJson, "text");
                        if (ok && !addTxt.empty()) {
                            mEditingText += addTxt;
                            if (mTextMaxLen > 0 && static_cast<int>(mEditingText.size()) > mTextMaxLen) {
                                size_t cut = static_cast<size_t>(mTextMaxLen);
                                while (cut > 0 && (static_cast<unsigned char>(mEditingText[cut]) & 0xC0) == 0x80) {
                                    --cut;
                                }
                                mEditingText.resize(cut);
                            }
                            int u16Len = utf16LengthOfUtf8(mEditingText);
                            std::string updatePayload =
                                "{\"method\":\"TextInputClient.updateEditingState\",\"args\":[" +
                                std::to_string(mTextClientId) + ",{\"text\":\"" + jsonEscape(mEditingText) +
                                "\",\"selectionBase\":" + std::to_string(u16Len) +
                                ",\"selectionExtent\":" + std::to_string(u16Len) +
                                ",\"composingBase\":-1,\"composingExtent\":-1}]}";
                            sendJsonToFlutter("flutter/textinput", updatePayload);
                        }
                    }
                    std::string payload =
                        "{\"method\":\"onAidEvent\",\"args\":{\"type\":\"" +
                        jsonEscape(evType) + "\",\"data\":" + rawJson + "}}";
                    sendJsonToFlutter("openfalcon/bridge", payload);
                    break;
                }
                default:
                    break;
            }
        }
    }

    void eventLoop() {
        while (!mQuit) {
            int waitMs = drainDueTasksAndComputeWaitMs();
            if (mQuit) break;

            struct pollfd pfds[2] = {
                {mIpcFd, POLLIN, 0},
                {mTaskEventFd, POLLIN, 0},
            };
            int prc = ::poll(pfds, 2, waitMs);
            if (prc < 0) {
                if (errno == EINTR) continue;
                break;
            }
            if (pfds[1].revents & POLLIN) {
                uint64_t val = 0;
                while (::read(mTaskEventFd, &val, sizeof(val)) > 0) {}
            }
            if (pfds[0].revents & (POLLERR | POLLHUP)) {
                mQuit = true;
                break;
            }
            if (pfds[0].revents & POLLIN) {
                drainIpc();
            }
        }
    }

    void cleanup() {
        for (auto &kv : mPendingRpcs) {
            if (kv.second && mProcs.SendPlatformMessageResponse) {
                mProcs.SendPlatformMessageResponse(mEngine, kv.second, nullptr, 0);
            }
        }
        mPendingRpcs.clear();
        for (const FlutterPlatformMessageResponseHandle *h : mPendingLoopbacks) {
            if (h && mProcs.SendPlatformMessageResponse) {
                mProcs.SendPlatformMessageResponse(mEngine, h, nullptr, 0);
            }
        }
        mPendingLoopbacks.clear();
        if (mEngine && mProcs.Shutdown) {
            mProcs.Shutdown(mEngine);
            mEngine = nullptr;
        }
        if (mAotData && mProcs.CollectAOTData) {
            mProcs.CollectAOTData(mAotData);
            mAotData = nullptr;
        }
        if (mTaskEventFd >= 0) {
            ::close(mTaskEventFd);
            mTaskEventFd = -1;
        }
        if (mUiShmMap && mUiShmSize > 0) {
            ::munmap(mUiShmMap, mUiShmSize);
            mUiShmMap = nullptr;
            mUiShmSize = 0;
        }
        mHdr = nullptr;
        if (mShmFd >= 0) {
            ::close(mShmFd);
            mShmFd = -1;
        }
        if (mIpcFd >= 0) {
            ::close(mIpcFd);
            mIpcFd = -1;
        }
        if (mEglDpy != kEglNoDisplay) {
            if (mEgl.makeCurrent && mEglMainCtx != kEglNoContext && (mFboId != 0 || mDmaRingActive)) {
                if (mEgl.makeCurrent(mEglDpy, mEglMainSurf, mEglMainSurf, mEglMainCtx) == kEglTrue) {
                    destroyDmaFboRing();
                    destroyGlFbo();
                }
            }
            if (mEgl.makeCurrent) {
                (void)mEgl.makeCurrent(mEglDpy, kEglNoSurface, kEglNoSurface, kEglNoContext);
            }
            if (mEglResourceSurf != kEglNoSurface && mEgl.destroySurface) {
                mEgl.destroySurface(mEglDpy, mEglResourceSurf);
                mEglResourceSurf = kEglNoSurface;
            }
            if (mEglMainSurf != kEglNoSurface && mEgl.destroySurface) {
                mEgl.destroySurface(mEglDpy, mEglMainSurf);
                mEglMainSurf = kEglNoSurface;
            }
            if (mEglResourceCtx != kEglNoContext && mEgl.destroyContext) {
                mEgl.destroyContext(mEglDpy, mEglResourceCtx);
                mEglResourceCtx = kEglNoContext;
            }
            if (mEglMainCtx != kEglNoContext && mEgl.destroyContext) {
                mEgl.destroyContext(mEglDpy, mEglMainCtx);
                mEglMainCtx = kEglNoContext;
            }
            if (mEgl.terminate) {
                mEgl.terminate(mEglDpy);
            }
            mEglDpy = kEglNoDisplay;
        }
        if (mGbmDev && mGbmDestroyDevice) {
            mGbmDestroyDevice(mGbmDev);
        }
        mGbmDev = nullptr;
        if (mGbmFd >= 0) {
            ::close(mGbmFd);
            mGbmFd = -1;
        }
        // Intentionally skip dlclose() on libmali/EGL handles to avoid driver TLS/atexit crashes.
        if (mEngineHandle) {
            ::dlclose(mEngineHandle);
            mEngineHandle = nullptr;
        }
    }

    static constexpr size_t kMaxTouchSlots = 10;

    pthread_t mMainThread{};
    int mShmFd = -1;
    int mIpcFd = -1;
    int mTaskEventFd = -1;
    uint8_t *mUiShmMap = nullptr;
    size_t mUiShmSize = 0;
    openfalcon::OfSubEngineShmHeader *mHdr = nullptr;
    openfalcon::OfSubIpcChunkAssembler mIpcAssembler;
    int mWidth = 0;
    int mHeight = 0;
    int mStride = 0;
    int mCurSlot = 0;

    bool mUseGl = false;
    void *mEglHandle = nullptr;
    void *mGlesHandle = nullptr;
    void *mGbmHandle = nullptr;
    void *mGbmDev = nullptr;
    void (*mGbmDestroyDevice)(void *) = nullptr;
    int mGbmFd = -1;
    EglProcs mEgl{};
    GlesProcs mGl{};
    OfEglDisplay mEglDpy = kEglNoDisplay;
    OfEglContext mEglMainCtx = kEglNoContext;
    OfEglContext mEglResourceCtx = kEglNoContext;
    OfEglSurface mEglMainSurf = kEglNoSurface;
    OfEglSurface mEglResourceSurf = kEglNoSurface;
    OfGlUint mFboId = 0;
    OfGlUint mFboTexId = 0;
    OfGlUint mFboDepthStencilRbo = 0;
    int mFboW = 0;
    int mFboH = 0;
    std::vector<uint8_t> mGlReadBuf;

    struct DmaFboSlot {
        uint32_t dumbHandle = 0;
        uint32_t pitch = 0;
        void *eglImage = nullptr;
        OfGlUint texId = 0;
        OfGlUint fboId = 0;
    };
    bool mHasReadFormatBgra = false;
    bool mHasNativeFenceExport = false;
    bool mHasFenceSync = false;
    bool mCanAttemptDmaBuf = false;
    std::atomic<bool> mDmaBufDisabled{false};
    std::atomic<uint32_t> mDmaRingGen{0};
    bool mDmaRingActive = false;
    int mDrmDumbFd = -1;
    OfGlUint mDmaDepthStencilRbo = 0;
    DmaFboSlot mDmaSlots[openfalcon::kOfSubDmaBufSlots]{};
    int mDmaRingW = 0;
    int mDmaRingH = 0;
    int mActiveDmaSlot = 0;
    std::atomic<int> mLastPresentedDmaSlot{-1};
    std::atomic<int> mHostHeldDmaSlot{-1};
    std::atomic<int> mPrevHostHeldDmaSlot{-1};

    void *mEngineHandle = nullptr;
    FlutterEngineProcTable mProcs{};
    FlutterEngine mEngine = nullptr;
    FlutterEngineAOTData mAotData = nullptr;

    std::mutex mTaskMutex;
    uint64_t mTaskSeq = 0;
    std::priority_queue<ScheduledTask, std::vector<ScheduledTask>, std::greater<ScheduledTask>> mTasks;

    std::mutex mFrameMutex;
    std::mutex mIpcSendMutex;
    std::atomic<bool> mVisible{true};
    bool mQuit = false;

    bool mTouchAdded[kMaxTouchSlots] = {};
    bool mTouchDown[kMaxTouchSlots] = {};

    std::string mClipboardText;
    int mTextClientId = 0;
    std::string mEditingText;
    std::string mTextHint;
    int mTextMaxLen = 256;
    int mTextInitialPage = 0;
    std::string mTextInputAction = "TextInputAction.done";
    uint64_t mImeSeq = 0;
    std::string mImeUuid;

    uint32_t mRpcSeq = 0;
    std::map<uint32_t, const FlutterPlatformMessageResponseHandle *> mPendingRpcs;
    std::set<const FlutterPlatformMessageResponseHandle *> mPendingLoopbacks;
};

} // namespace

int main(int argc, char **argv) {
    FlutterSubEngineApp app;
    return app.run(argc, argv) ? 0 : 1;
}
