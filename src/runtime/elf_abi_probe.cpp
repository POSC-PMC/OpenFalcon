// SPDX-License-Identifier: MIT
#include "elf_abi_probe.h"
#include "crash_diagnostics.h"
#include "openfalcon/platform_config.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dlfcn.h>
#include <fstream>
#if defined(__GLIBC__) && !defined(__UCLIBC__)
#include <gnu/libc-version.h>
#endif
#include <mutex>
#include <string>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/un.h>
#include <unistd.h>
#include <unordered_set>
#include <vector>

namespace openfalcon::runtime_internal {

std::string readTextFile(const std::string &path) {
    std::ifstream ifs(path, std::ios::binary);
    if (!ifs) return {};
    return std::string((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
}

bool readBinaryFile(const std::string &path, std::vector<uint8_t> &out) {
    FILE *fp = fopen(path.c_str(), "rb");
    if (!fp) return false;
    fseek(fp, 0, SEEK_END);
    long sz = ftell(fp);
    fseek(fp, 0, SEEK_SET);
    if (sz < 0 || sz > 64L * 1024L * 1024L) {
        fclose(fp);
        return false;
    }
    out.resize(static_cast<size_t>(sz));
    if (sz > 0 && fread(out.data(), 1, out.size(), fp) != out.size()) {
        fclose(fp);
        return false;
    }
    fclose(fp);
    return true;
}

std::string executableDir() {
    char buf[4096];
    ssize_t n = readlink("/proc/self/exe", buf, sizeof(buf) - 1);
    if (n <= 0) return ".";
    buf[n] = '\0';
    std::string s(buf);
    size_t sl = s.rfind('/');
    return (sl != std::string::npos) ? s.substr(0, sl) : ".";
}

std::string runtimeModuleDir() {
    Dl_info info{};
    if (dladdr(reinterpret_cast<const void *>(&onSignal), &info) && info.dli_fname) {
        std::string s(info.dli_fname);
        size_t sl = s.rfind('/');
        if (sl != std::string::npos) return s.substr(0, sl);
    }
    return executableDir();
}

std::string findFirstExisting(const std::vector<std::string> &candidates) {
    struct stat st{};
    for (const auto &c : candidates) {
        if (!c.empty() && stat(c.c_str(), &st) == 0) return c;
    }
    return {};
}

std::vector<std::string> resolveExtraLibsDirs() {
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
    const std::string modDir = runtimeModuleDir();
    const std::string exeDir = executableDir();
    if (!modDir.empty()) raw.push_back(modDir + "/../extra-libs");
    if (!exeDir.empty()) raw.push_back(exeDir + "/../extra-libs");
    raw.emplace_back("/userdisk/openfalcon/current/extra-libs");
    raw.emplace_back("/userdata/openfalcon/current/extra-libs");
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

void appendColonPathUnique(std::string &colonList, const std::string &dir) {
    if (dir.empty() || ::access(dir.c_str(), F_OK) != 0) return;
    size_t pos = 0;
    while (pos <= colonList.size()) {
        size_t colon = colonList.find(':', pos);
        std::string item = (colon == std::string::npos)
                               ? colonList.substr(pos)
                               : colonList.substr(pos, colon - pos);
        if (item == dir) return;
        if (colon == std::string::npos) break;
        pos = colon + 1;
    }
    if (!colonList.empty() && colonList.back() != ':') colonList.push_back(':');
    colonList += dir;
}

void appendColonEnvUnique(const char *envName, const std::string &dir) {
    if (!envName || !envName[0] || dir.empty() || ::access(dir.c_str(), F_OK) != 0) return;
    const char *cur = std::getenv(envName);
    std::string val = (cur && cur[0]) ? std::string(cur) : std::string();
    std::string before = val;
    appendColonPathUnique(val, dir);
    if (val != before) {
        ::setenv(envName, val.c_str(), 1);
    }
}

int parseVerSuffixAfter(const std::string &s, const char *prefix) {
    const size_t pLen = std::strlen(prefix);
    if (s.rfind(prefix, 0) != 0) return -1;
    int v = 0;
    bool hasDigit = false;
    for (size_t i = pLen; i < s.size(); ++i) {
        unsigned char c = static_cast<unsigned char>(s[i]);
        if (c >= '0' && c <= '9') {
            hasDigit = true;
            if (v < 100000) v = v * 10 + (c - '0');
        } else {
            break;
        }
    }
    return hasDigit ? v : -1;
}

const HostAbiCaps &getHostAbiCaps() {
    static HostAbiCaps sCaps;
    static std::once_flag sOnce;
    std::call_once(sOnce, []() {
#if defined(__GLIBC__) && !defined(__UCLIBC__)
        if (const char *gv = gnu_get_libc_version()) {
            int minor = parseVerSuffixAfter(gv, "2.");
            if (minor > 0) sCaps.glibcMinor = minor;
        }
#endif
        std::string libstdPath;
        if (FILE *fp = std::fopen("/proc/self/maps", "r")) {
            char line[1024];
            while (std::fgets(line, sizeof(line), fp)) {
                char *p = std::strstr(line, "libstdc++.so");
                if (!p) continue;
                char *slash = p;
                while (slash > line && *slash != ' ' && *slash != '\t') --slash;
                if (*slash == ' ' || *slash == '\t') ++slash;
                size_t len = std::strcspn(slash, " \t\r\n");
                if (len > 0) {
                    libstdPath.assign(slash, len);
                    break;
                }
            }
            std::fclose(fp);
        }
        if (libstdPath.empty()) {
            libstdPath = findFirstExisting({
                "/usr/lib/aarch64-linux-gnu/libstdc++.so.6",
                "/usr/lib/libstdc++.so.6",
            });
        }
        if (!libstdPath.empty()) {
            std::ifstream ifs(libstdPath, std::ios::binary | std::ios::ate);
            if (ifs.is_open()) {
                std::streamoff sz = ifs.tellg();
                if (sz > 0 && sz <= 16 * 1024 * 1024) {
                    ifs.seekg(0, std::ios::beg);
                    std::string buf(static_cast<size_t>(sz), '\0');
                    if (ifs.read(&buf[0], sz)) {
                        auto scanMax = [&](const char *pat, int &outMax) {
                            const size_t plen = std::strlen(pat);
                            int best = -1;
                            size_t pos = 0;
                            while ((pos = buf.find(pat, pos)) != std::string::npos) {
                                size_t i = pos + plen;
                                int v = 0;
                                bool hasD = false;
                                while (i < buf.size() && buf[i] >= '0' && buf[i] <= '9') {
                                    hasD = true;
                                    if (v < 100000) v = v * 10 + (buf[i] - '0');
                                    ++i;
                                }
                                if (hasD && (i >= buf.size() || buf[i] == '\0' || buf[i] == '\n')) {
                                    if (v > best) best = v;
                                }
                                pos = i;
                            }
                            if (best >= 0) outMax = best;
                        };
                        scanMax("GLIBCXX_3.4.", sCaps.glibcxxPatch);
                        scanMax("CXXABI_1.3.", sCaps.cxxabiMinor);
                    }
                }
            }
        }
    });
    return sCaps;
}

std::string jsonEscapeStr(const std::string &s) {
    std::string out;
    for (unsigned char c : s) {
        if (c == '"') out += "\\\"";
        else if (c == '\\') out += "\\\\";
        else if (c == '\n') out += "\\n";
        else out.push_back(static_cast<char>(c));
    }
    return out;
}

std::string jsonExtractFieldStr(const std::string &json, const std::string &key) {
    std::string needle = "\"" + key + "\"";
    size_t pos = json.find(needle);
    if (pos == std::string::npos) return {};
    size_t col = json.find(':', pos + needle.size());
    if (col == std::string::npos) return {};
    size_t q = col + 1;
    while (q < json.size() && (json[q] == ' ' || json[q] == '\t')) ++q;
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
            else out.push_back(n);
        } else if (c == '"') {
            break;
        } else {
            out.push_back(c);
        }
    }
    return out;
}

bool jsonExtractFieldBool(const std::string &json, const std::string &key, bool defVal) {
    std::string needle = "\"" + key + "\"";
    size_t pos = json.find(needle);
    if (pos == std::string::npos) return defVal;
    size_t col = json.find(':', pos + needle.size());
    if (col == std::string::npos) return defVal;
    size_t v = col + 1;
    while (v < json.size() && (json[v] == ' ' || json[v] == '\t')) ++v;
    if (json.compare(v, 4, "true") == 0) return true;
    if (json.compare(v, 5, "false") == 0) return false;
    return defVal;
}

int jsonExtractFieldInt(const std::string &json, const std::string &key, int defVal) {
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

std::string urlEncodeComponent(const std::string &s) {
    static const char kHex[] = "0123456789ABCDEF";
    std::string out;
    out.reserve(s.size() + 8);
    for (unsigned char c : s) {
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
            (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.' || c == '~') {
            out.push_back(static_cast<char>(c));
        } else {
            out.push_back('%');
            out.push_back(kHex[(c >> 4) & 0xF]);
            out.push_back(kHex[c & 0xF]);
        }
    }
    return out;
}

FailedPluginDiag inspectFailedPluginElf(const std::string &fullPath,
                                        const std::string &dlErr,
                                        const std::string &hostModel) {
    FailedPluginDiag diag;
    size_t sl = fullPath.rfind('/');
    diag.fileName = (sl == std::string::npos) ? fullPath : fullPath.substr(sl + 1);
    diag.dlError = dlErr;

    auto rd16 = [](const uint8_t *p) -> uint16_t {
        return static_cast<uint16_t>(p[0]) | (static_cast<uint16_t>(p[1]) << 8);
    };
    auto rd32 = [](const uint8_t *p) -> uint32_t {
        return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) |
               (static_cast<uint32_t>(p[2]) << 16) | (static_cast<uint32_t>(p[3]) << 24);
    };
    auto rd64 = [](const uint8_t *p) -> uint64_t {
        uint64_t v = 0;
        for (int i = 0; i < 8; ++i) v |= static_cast<uint64_t>(p[i]) << (i * 8);
        return v;
    };

    std::ifstream ifs(fullPath, std::ios::binary | std::ios::ate);
    if (ifs.is_open()) {
        std::streamoff fileSize = ifs.tellg();
        auto readSlice = [&](uint64_t off, size_t len, std::vector<uint8_t> &out) -> bool {
            if (fileSize <= 0 || off > static_cast<uint64_t>(fileSize) ||
                len > static_cast<uint64_t>(fileSize) - off) {
                return false;
            }
            out.resize(len);
            if (len == 0) return true;
            ifs.seekg(static_cast<std::streamoff>(off), std::ios::beg);
            return static_cast<bool>(ifs.read(reinterpret_cast<char *>(out.data()), static_cast<std::streamsize>(len)));
        };

        std::vector<uint8_t> eh;
        if (readSlice(0, 64, eh) && eh[0] == 0x7f && eh[1] == 'E' && eh[2] == 'L' && eh[3] == 'F' &&
            eh[5] == 1) {
            if (eh[4] == 1) diag.elfBits = 32;
            else if (eh[4] == 2) diag.elfBits = 64;
            uint16_t eMachine = rd16(&eh[18]);
            switch (eMachine) {
                case 40: diag.elfArch = "ARM"; break;
                case 183: diag.elfArch = "AArch64"; break;
                case 62: diag.elfArch = "x86_64"; break;
                case 3: diag.elfArch = "x86"; break;
                case 243: diag.elfArch = "RISC-V"; break;
                default: diag.elfArch = "machine-" + std::to_string(eMachine); break;
            }

            if (diag.elfBits == 32 || diag.elfBits == 64) {
                const bool is64 = (diag.elfBits == 64);
                uint64_t phOff = is64 ? rd64(&eh[32]) : rd32(&eh[28]);
                uint16_t phEntSz = is64 ? rd16(&eh[54]) : rd16(&eh[42]);
                uint16_t phNum = is64 ? rd16(&eh[56]) : rd16(&eh[44]);
                size_t minPhSz = is64 ? 56 : 32;
                if (phNum > 0 && phNum <= 64 && phEntSz >= minPhSz && phEntSz <= 256) {
                    std::vector<uint8_t> phBuf;
                    if (readSlice(phOff, static_cast<size_t>(phNum) * phEntSz, phBuf)) {
                        struct LoadSeg { uint64_t vaddr, filesz, offset; };
                        std::vector<LoadSeg> loads;
                        uint64_t dynOff = 0, dynSz = 0;
                        for (uint16_t i = 0; i < phNum; ++i) {
                            const uint8_t *ph = &phBuf[static_cast<size_t>(i) * phEntSz];
                            uint32_t pType = rd32(ph);
                            if (pType == 1) { // PT_LOAD
                                LoadSeg ls{};
                                ls.offset = is64 ? rd64(ph + 8) : rd32(ph + 4);
                                ls.vaddr = is64 ? rd64(ph + 16) : rd32(ph + 8);
                                ls.filesz = is64 ? rd64(ph + 32) : rd32(ph + 16);
                                loads.push_back(ls);
                            } else if (pType == 2 && dynSz == 0) { // PT_DYNAMIC
                                dynOff = is64 ? rd64(ph + 8) : rd32(ph + 4);
                                dynSz = is64 ? rd64(ph + 32) : rd32(ph + 16);
                            }
                        }
                        auto vaToOff = [&](uint64_t va, uint64_t &outOff) -> bool {
                            for (const auto &ls : loads) {
                                if (va >= ls.vaddr && va - ls.vaddr < ls.filesz) {
                                    outOff = ls.offset + (va - ls.vaddr);
                                    return true;
                                }
                            }
                            return false;
                        };
                        if (dynSz > 0 && dynSz <= 256 * 1024) {
                            std::vector<uint8_t> dynBuf;
                            if (readSlice(dynOff, static_cast<size_t>(dynSz), dynBuf)) {
                                uint64_t strtabVa = 0, strSz = 0;
                                uint64_t verneedVa = 0, verneedNum = 0;
                                std::vector<uint64_t> neededOffs;
                                size_t entSz = is64 ? 16 : 8;
                                for (size_t p = 0; p + entSz <= dynBuf.size(); p += entSz) {
                                    int64_t tag = is64 ? static_cast<int64_t>(rd64(&dynBuf[p]))
                                                       : static_cast<int32_t>(rd32(&dynBuf[p]));
                                    uint64_t val = is64 ? rd64(&dynBuf[p + 8]) : rd32(&dynBuf[p + 4]);
                                    if (tag == 0) break;
                                    if (tag == 1) neededOffs.push_back(val);
                                    else if (tag == 5) strtabVa = val;
                                    else if (tag == 10) strSz = val;
                                    else if (static_cast<uint32_t>(tag) == 0x6ffffffeU) verneedVa = val;
                                    else if (static_cast<uint32_t>(tag) == 0x6fffffffU) verneedNum = val;
                                }
                                uint64_t strOff = 0;
                                if (strtabVa != 0 && strSz > 0 && strSz <= 2 * 1024 * 1024 &&
                                    vaToOff(strtabVa, strOff)) {
                                    std::vector<uint8_t> strBuf;
                                    if (readSlice(strOff, static_cast<size_t>(strSz), strBuf)) {
                                        for (uint64_t no : neededOffs) {
                                            if (no < strBuf.size()) {
                                                const char *s = reinterpret_cast<const char *>(&strBuf[no]);
                                                size_t maxL = strBuf.size() - static_cast<size_t>(no);
                                                diag.dtNeeded.emplace_back(s, strnlen(s, maxL));
                                            }
                                        }
                                        uint64_t vnOff = 0;
                                        if (verneedVa != 0 && verneedNum > 0 && verneedNum <= 64 &&
                                            vaToOff(verneedVa, vnOff)) {
                                            uint64_t curVnOff = vnOff;
                                            for (uint64_t vi = 0; vi < verneedNum; ++vi) {
                                                std::vector<uint8_t> vnBuf;
                                                if (!readSlice(curVnOff, 16, vnBuf)) break;
                                                uint16_t vnCnt = rd16(&vnBuf[2]);
                                                uint32_t vnAux = rd32(&vnBuf[8]);
                                                uint32_t vnNext = rd32(&vnBuf[12]);
                                                uint64_t curAuxOff = curVnOff + vnAux;
                                                for (uint16_t ai = 0; ai < vnCnt && ai < 128; ++ai) {
                                                    std::vector<uint8_t> auxBuf;
                                                    if (!readSlice(curAuxOff, 16, auxBuf)) break;
                                                    uint32_t vnaName = rd32(&auxBuf[8]);
                                                    uint32_t vnaNext = rd32(&auxBuf[12]);
                                                    if (vnaName < strBuf.size()) {
                                                        const char *vs = reinterpret_cast<const char *>(&strBuf[vnaName]);
                                                        size_t vMaxL = strBuf.size() - static_cast<size_t>(vnaName);
                                                        std::string vStr(vs, strnlen(vs, vMaxL));
                                                        int gm = parseVerSuffixAfter(vStr, "GLIBC_2.");
                                                        if (gm > diag.maxGlibcMinor) diag.maxGlibcMinor = gm;
                                                        int gp = parseVerSuffixAfter(vStr, "GLIBCXX_3.4.");
                                                        if (gp > diag.maxGlibcxxPatch) diag.maxGlibcxxPatch = gp;
                                                        int cm = parseVerSuffixAfter(vStr, "CXXABI_1.3.");
                                                        if (cm > diag.maxCxxabiMinor) diag.maxCxxabiMinor = cm;
                                                    }
                                                    if (vnaNext == 0) break;
                                                    curAuxOff += vnaNext;
                                                }
                                                if (vnNext == 0) break;
                                                curVnOff += vnNext;
                                            }
                                        }
                                    }
                                }
                            }
                        }
                    }
                }
            }
        }
    }

    for (const auto &lib : diag.dtNeeded) {
        if (lib == "libc.so.0" || lib.rfind("ld-uClibc.so", 0) == 0) {
            diag.libcKind = "uClibc";
            break;
        }
        if (lib.rfind("ld-musl", 0) == 0) {
            diag.libcKind = "musl";
            break;
        }
        if (lib == "libc.so.6" || lib.rfind("ld-linux", 0) == 0) {
            diag.libcKind = "glibc";
        }
    }
    if (diag.libcKind.empty() &&
        (dlErr.find("libc.so.0") != std::string::npos || dlErr.find("ld-uClibc") != std::string::npos)) {
        diag.libcKind = "uClibc";
    }

    diag.summary = diag.fileName;
    if (diag.elfBits > 0) {
        diag.summary += " [ELF" + std::to_string(diag.elfBits) + " " + diag.elfArch;
        if (!diag.libcKind.empty()) {
            diag.summary += ", " + diag.libcKind;
            if (diag.libcKind == "uClibc") diag.summary += " (libc.so.0)";
        }
        diag.summary += "]";
    } else if (!diag.libcKind.empty()) {
        diag.summary += " [" + diag.libcKind + "]";
    }
    if (!dlErr.empty()) {
        diag.summary += ": " + dlErr;
    }

    const int hostBits = static_cast<int>(sizeof(void *) * 8);
    if (diag.elfBits != 0 && diag.elfBits != hostBits) {
        diag.uiTitle = "插件架构不兼容（" + std::to_string(diag.elfBits) + "位 / " +
                       std::to_string(hostBits) + "位）";
        diag.uiDetail = "此应用依赖 " + std::to_string(diag.elfBits) + " 位 " + diag.elfArch +
                        (diag.libcKind == "uClibc" ? " (uClibc)" : "") + " 插件 " + diag.fileName +
                        "，无法在 " + std::to_string(hostBits) + " 位 " + hostModel + " 上直接加载";
        if (hostBits == 64 && diag.elfBits == 32 && diag.libcKind == "uClibc") {
            diag.uiDetail += "（可在 OpenFalcon Hub 更新页安装 32 位兼容引擎）";
        }
    } else if (diag.libcKind == "uClibc") {
#if !defined(__UCLIBC__)
        diag.uiTitle = "插件运行库不兼容（uClibc）";
        diag.uiDetail = "插件 " + diag.fileName + " 依赖 uClibc (libc.so.0)，无法在当前 glibc 系统上加载";
#else
        diag.uiTitle = "原生插件加载失败";
        diag.uiDetail = diag.fileName + " 加载失败：" + (dlErr.empty() ? "dlopen failed" : dlErr);
#endif
    } else {
        diag.uiTitle = "原生插件加载失败";
        diag.uiDetail = diag.fileName + " 加载失败：" + (dlErr.empty() ? "dlopen failed" : dlErr);
    }
    return diag;
}

bool forwardHttpUnixCommand(const std::string &sockPath,
                            const std::string &method,
                            const std::string &uri,
                            const std::string &jsonBody,
                            std::string &outBody) {
    if (sockPath.empty()) return false;
    int fd = ::socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) return false;

    struct timeval rcvTv{3, 0};
    struct timeval sndTv{2, 0};
    ::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &rcvTv, sizeof(rcvTv));
    ::setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &sndTv, sizeof(sndTv));

    struct sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    if (sockPath.size() >= sizeof(addr.sun_path)) {
        ::close(fd);
        return false;
    }
    std::snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", sockPath.c_str());

    if (::connect(fd, reinterpret_cast<struct sockaddr *>(&addr), sizeof(addr)) != 0) {
        ::close(fd);
        return false;
    }

    std::string req = method + " " + uri + " HTTP/1.1\r\n"
                      "Host: localhost\r\n"
                      "Content-Type: application/json\r\n"
                      "Connection: close\r\n"
                      "Content-Length: " + std::to_string(jsonBody.size()) + "\r\n\r\n" +
                      jsonBody;

    size_t sent = 0;
    while (sent < req.size()) {
        ssize_t n = ::send(fd, req.data() + sent, req.size() - sent, MSG_NOSIGNAL);
        if (n <= 0) {
            if (n < 0 && errno == EINTR) continue;
            ::close(fd);
            return false;
        }
        sent += static_cast<size_t>(n);
    }

    std::string resp;
    char buf[4096];
    for (;;) {
        ssize_t n = ::recv(fd, buf, sizeof(buf), 0);
        if (n > 0) {
            resp.append(buf, static_cast<size_t>(n));
        } else if (n < 0 && errno == EINTR) {
            continue;
        } else {
            break;
        }
    }
    ::close(fd);

    size_t sep = resp.find("\r\n\r\n");
    outBody = (sep != std::string::npos) ? resp.substr(sep + 4) : resp;
    return !outBody.empty();
}

long readMemAvailableKB() {
    std::ifstream ifs("/proc/meminfo");
    if (!ifs.is_open()) return -1;
    std::string line;
    while (std::getline(ifs, line)) {
        if (line.rfind("MemAvailable:", 0) == 0) {
            return std::atol(line.c_str() + 13);
        }
    }
    return -1;
}

long readMemTotalKB() {
    static const long kTotalKb = []() -> long {
        std::ifstream ifs("/proc/meminfo");
        if (!ifs.is_open()) return -1;
        std::string line;
        while (std::getline(ifs, line)) {
            if (line.rfind("MemTotal:", 0) == 0) {
                return std::atol(line.c_str() + 9);
            }
        }
        return -1;
    }();
    return kTotalKb;
}


} // namespace openfalcon::runtime_internal
