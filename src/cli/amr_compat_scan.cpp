// SPDX-License-Identifier: MIT
// Offline zero-execution .amr / .js.bin / ELF native plugin compatibility scanner for OpenFalcon.
#include <elf.h>
#include <zlib.h>

extern "C" {
#include "quickjs.h"
}

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <fstream>
#include <map>
#include <set>
#include <string>
#include <sys/stat.h>
#include <unistd.h>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace {

uint16_t rdLe16(const uint8_t *p) {
    return static_cast<uint16_t>(p[0]) | (static_cast<uint16_t>(p[1]) << 8);
}

uint32_t rdLe32(const uint8_t *p) {
    return static_cast<uint32_t>(p[0]) |
           (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) |
           (static_cast<uint32_t>(p[3]) << 24);
}

uint64_t rdLe64(const uint8_t *p) {
    return static_cast<uint64_t>(rdLe32(p)) |
           (static_cast<uint64_t>(rdLe32(p + 4)) << 32);
}

std::string jsonEsc(const std::string &s) {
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

bool endsWith(const std::string &s, const std::string &suf) {
    return s.size() >= suf.size() &&
           s.compare(s.size() - suf.size(), suf.size(), suf) == 0;
}

bool startsWith(const std::string &s, const std::string &pfx) {
    return s.size() >= pfx.size() &&
           s.compare(0, pfx.size(), pfx) == 0;
}

std::string baseNameOf(const std::string &path) {
    size_t sl = path.rfind('/');
    return (sl == std::string::npos) ? path : path.substr(sl + 1);
}

std::string dirNameOf(const std::string &path) {
    size_t sl = path.rfind('/');
    return (sl == std::string::npos) ? "." : path.substr(0, sl);
}

std::string executableDir() {
    char buf[4096];
    ssize_t n = readlink("/proc/self/exe", buf, sizeof(buf) - 1);
    if (n <= 0) return ".";
    buf[n] = '\0';
    return dirNameOf(buf);
}

bool readBinaryFile(const std::string &path, std::vector<uint8_t> &out) {
    FILE *fp = std::fopen(path.c_str(), "rb");
    if (!fp) return false;
    std::fseek(fp, 0, SEEK_END);
    long sz = std::ftell(fp);
    std::fseek(fp, 0, SEEK_SET);
    if (sz < 0 || sz > 256L * 1024L * 1024L) {
        std::fclose(fp);
        return false;
    }
    out.resize(static_cast<size_t>(sz));
    if (sz > 0 && std::fread(out.data(), 1, out.size(), fp) != out.size()) {
        std::fclose(fp);
        return false;
    }
    std::fclose(fp);
    return true;
}

struct VirtualFileMap {
    std::string sourceLabel;
    std::map<std::string, std::vector<uint8_t>> files;
};

bool loadZipInMemory(const std::string &zipPath, VirtualFileMap &outMap, std::string &outErr) {
    std::vector<uint8_t> data;
    if (!readBinaryFile(zipPath, data) || data.size() < 22) {
        outErr = "cannot read archive: " + zipPath;
        return false;
    }

    long fileSize = static_cast<long>(data.size());
    long eocdPos = -1;
    long minSearch = std::max(0L, fileSize - 65558L);
    for (long p = fileSize - 22; p >= minSearch; --p) {
        if (rdLe32(&data[static_cast<size_t>(p)]) == 0x06054b50u) {
            eocdPos = p;
            break;
        }
    }
    if (eocdPos < 0) {
        outErr = "missing ZIP EOCD in " + zipPath;
        return false;
    }

    uint16_t totalEntries = rdLe16(&data[static_cast<size_t>(eocdPos + 10)]);
    uint32_t cdSize = rdLe32(&data[static_cast<size_t>(eocdPos + 12)]);
    uint32_t cdOffset = rdLe32(&data[static_cast<size_t>(eocdPos + 16)]);
    if (cdOffset > data.size() || cdSize > data.size() - cdOffset) {
        outErr = "corrupt ZIP central directory in " + zipPath;
        return false;
    }

    outMap.sourceLabel = zipPath;
    size_t pos = cdOffset;
    for (uint16_t i = 0; i < totalEntries && data.size() >= 46 && pos <= data.size() - 46; ++i) {
        if (rdLe32(&data[pos]) != 0x02014b50u) break;
        uint16_t method = rdLe16(&data[pos + 10]);
        uint32_t compSize = rdLe32(&data[pos + 20]);
        uint32_t uncompSize = rdLe32(&data[pos + 24]);
        uint16_t nameLen = rdLe16(&data[pos + 28]);
        uint16_t extraLen = rdLe16(&data[pos + 30]);
        uint16_t commentLen = rdLe16(&data[pos + 32]);
        uint32_t localHdrOff = rdLe32(&data[pos + 42]);

        const size_t entryMetaLen = static_cast<size_t>(nameLen) +
                                    static_cast<size_t>(extraLen) +
                                    static_cast<size_t>(commentLen);
        if (entryMetaLen > data.size() - 46 - pos) break;
        std::string entryName(reinterpret_cast<const char *>(&data[pos + 46]), nameLen);
        pos += 46 + entryMetaLen;

        while (!entryName.empty() && entryName[0] == '/') entryName.erase(0, 1);
        if (entryName.empty() || entryName.back() == '/') continue;

        // Only decompress manifest.json, .js, .js.bin, .so, and of_game/bin/* files to keep scanning fast!
        const bool isTarget = (entryName == "manifest.json" ||
                               endsWith(entryName, "/manifest.json") ||
                               endsWith(entryName, ".js.bin") ||
                               endsWith(entryName, ".js") ||
                               endsWith(entryName, ".so") ||
                               startsWith(entryName, "of_game/bin/"));
        if (!isTarget) continue;

        if (data.size() < 30 || localHdrOff > data.size() - 30 ||
            rdLe32(&data[localHdrOff]) != 0x04034b50u) continue;
        uint16_t lnLen = rdLe16(&data[localHdrOff + 26]);
        uint16_t leLen = rdLe16(&data[localHdrOff + 28]);
        const size_t lfVarLen = static_cast<size_t>(lnLen) + static_cast<size_t>(leLen);
        if (lfVarLen > data.size() - 30 - localHdrOff) continue;
        size_t payloadOff = static_cast<size_t>(localHdrOff) + 30 + lfVarLen;
        if (compSize > data.size() - payloadOff) continue;

        std::vector<uint8_t> content;
        if (method == 0) {
            content.assign(data.begin() + static_cast<std::ptrdiff_t>(payloadOff),
                           data.begin() + static_cast<std::ptrdiff_t>(payloadOff + compSize));
        } else if (method == 8) {
            if (uncompSize > 128u * 1024u * 1024u) continue;
            content.resize(uncompSize);
            z_stream zs{};
            zs.next_in = const_cast<Bytef *>(&data[payloadOff]);
            zs.avail_in = compSize;
            zs.next_out = content.data();
            zs.avail_out = uncompSize;
            if (inflateInit2(&zs, -MAX_WBITS) != Z_OK) continue;
            int zret = inflate(&zs, Z_FINISH);
            size_t totalOut = zs.total_out;
            inflateEnd(&zs);
            if (zret != Z_STREAM_END && zret != Z_OK) continue;
            content.resize(totalOut);
        } else {
            continue;
        }
        outMap.files[entryName] = std::move(content);
    }
    return true;
}

void collectDirFilesRec(const std::string &rootDir, const std::string &relDir, VirtualFileMap &outMap) {
    std::string fullDir = relDir.empty() ? rootDir : (rootDir + "/" + relDir);
    DIR *d = opendir(fullDir.c_str());
    if (!d) return;
    struct dirent *ent;
    while ((ent = readdir(d)) != nullptr) {
        if (std::strcmp(ent->d_name, ".") == 0 || std::strcmp(ent->d_name, "..") == 0) continue;
        if (std::strcmp(ent->d_name, "node_modules") == 0 || std::strcmp(ent->d_name, ".git") == 0) continue;
        std::string rel = relDir.empty() ? std::string(ent->d_name) : (relDir + "/" + ent->d_name);
        std::string full = rootDir + "/" + rel;
        struct stat st{};
        if (lstat(full.c_str(), &st) != 0) continue;
        if (S_ISDIR(st.st_mode) && !S_ISLNK(st.st_mode)) {
            collectDirFilesRec(rootDir, rel, outMap);
        } else if (S_ISREG(st.st_mode)) {
            if (rel == "manifest.json" || endsWith(rel, "/manifest.json") ||
                endsWith(rel, ".js.bin") || endsWith(rel, ".js") ||
                endsWith(rel, ".so") || startsWith(rel, "of_game/bin/")) {
                std::vector<uint8_t> buf;
                if (readBinaryFile(full, buf)) {
                    outMap.files[rel] = std::move(buf);
                }
            }
        }
    }
    closedir(d);
}

// ============================================================================
// ELF32 & ELF64 Dynamic Symbol / DT_NEEDED Analyzer
// ============================================================================

struct ElfAnalysis {
    std::string relPath;
    std::string arch;
    std::string libcKind = "unknown";
    bool is64Bit = false;
    std::vector<std::string> dtNeeded;
    std::set<std::string> exportedSymbols;
    std::set<std::string> undefinedHostSymbols;
};

std::string detectElfLibcKind(const std::vector<std::string> &dtNeeded,
                                const std::set<std::string> &allUndefSyms) {
    for (const auto &lib : dtNeeded) {
        if (lib == "libc.so.0" || startsWith(lib, "ld-uClibc.so")) return "uClibc";
        if (startsWith(lib, "ld-musl")) return "musl";
        if (lib == "libc.so.6" || startsWith(lib, "ld-linux")) return "glibc";
    }
    for (const auto &sym : allUndefSyms) {
        if (startsWith(sym, "__uClibc_") || startsWith(sym, "__C_ctype_")) return "uClibc";
    }
    return "unknown";
}

bool isOpenFalconHostAbiSymbol(const std::string &sym) {
    return startsWith(sym, "JS_") ||
           startsWith(sym, "QJS_") ||
           startsWith(sym, "__JS_") ||
           startsWith(sym, "js_") ||
           startsWith(sym, "jquick_") ||
           startsWith(sym, "jq_") ||
           startsWith(sym, "registerCModuleLoader") ||
           startsWith(sym, "postJSMessage") ||
           startsWith(sym, "dumpQJS") ||
           startsWith(sym, "_ZN6JQuick") ||
           startsWith(sym, "_ZNK6JQuick") ||
           startsWith(sym, "_ZN6falcon") ||
           startsWith(sym, "_ZNK6falcon") ||
           startsWith(sym, "_ZN9JQBaseRef") ||
           startsWith(sym, "_ZN12JQBaseObject") ||
           startsWith(sym, "_ZN10JQTemplate") ||
           startsWith(sym, "_ZN16JQObjectProperty") ||
           startsWith(sym, "_ZN16JQObjectTemplate") ||
           startsWith(sym, "_ZN18JQFunctionTemplate") ||
           startsWith(sym, "_ZN15JQPublishObject") ||
           startsWith(sym, "_ZN7JQValue") ||
           startsWith(sym, "_ZN8JQObject") ||
           startsWith(sym, "_ZN21JQAsyncCallbackInfo") ||
           startsWith(sym, "_ZN22JQFunctionCallbackInfo") ||
           startsWith(sym, "_ZN6ariver") ||
           startsWith(sym, "_ZNK6ariver") ||
           startsWith(sym, "_ZTIN6ariver") ||
           startsWith(sym, "_ZTVN6ariver") ||
           sym == "_Z17getExtensionProxyv";
}

bool parseElfDynamic(const std::string &relPath, const std::vector<uint8_t> &buf,
                     bool collectAllExports, ElfAnalysis &out) {
    if (buf.size() < 64 || buf[0] != 0x7f || buf[1] != 'E' || buf[2] != 'L' || buf[3] != 'F') {
        return false;
    }
    if (buf[5] != ELFDATA2LSB) return false; // little-endian ARM / AArch64 / x86_64
    out.relPath = relPath;
    const uint8_t elfClass = buf[4];

    if (elfClass == ELFCLASS64) {
        out.is64Bit = true;
        uint16_t machine = rdLe16(&buf[18]);
        out.arch = (machine == EM_AARCH64) ? "aarch64"
                 : (machine == EM_X86_64)  ? "x86_64"
                 : ("elf64-" + std::to_string(machine));
        uint64_t shoff = rdLe64(&buf[40]);
        uint16_t shentsize = rdLe16(&buf[58]);
        uint16_t shnum = rdLe16(&buf[60]);
        if (shoff == 0 || shentsize < 64 || shoff > buf.size() ||
            (shnum > 0 && shentsize > (buf.size() - shoff) / shnum)) {
            return true;
        }
        auto shPtr = [&](uint16_t idx) -> const uint8_t * {
            return (idx < shnum) ? &buf[static_cast<size_t>(shoff) + static_cast<size_t>(idx) * shentsize] : nullptr;
        };
        std::set<std::string> allUndefSyms;
        for (uint16_t i = 0; i < shnum; ++i) {
            const uint8_t *sh = shPtr(i);
            uint32_t shType = rdLe32(sh + 4);
            uint32_t shLink = rdLe32(sh + 40);
            uint64_t secOff = rdLe64(sh + 24);
            uint64_t secSz = rdLe64(sh + 32);
            uint64_t entSz = rdLe64(sh + 56);
            if (secOff > buf.size() || secSz > buf.size() - secOff) continue;

            const uint8_t *strSh = shPtr(static_cast<uint16_t>(shLink));
            if (!strSh) continue;
            uint64_t strOff = rdLe64(strSh + 24);
            uint64_t strSz = rdLe64(strSh + 32);
            if (strOff > buf.size() || strSz > buf.size() - strOff) continue;
            const char *strTab = reinterpret_cast<const char *>(&buf[static_cast<size_t>(strOff)]);

            auto safeStr = [&](uint32_t off) -> std::string {
                if (off >= strSz) return {};
                size_t maxLen = static_cast<size_t>(strSz - off);
                size_t len = strnlen(strTab + off, maxLen);
                return std::string(strTab + off, len);
            };

            if (shType == SHT_DYNAMIC) {
                size_t step = (entSz >= 16) ? static_cast<size_t>(entSz) : 16;
                for (size_t p = 0; p + 16 <= secSz; p += step) {
                    int64_t tag = static_cast<int64_t>(rdLe64(&buf[static_cast<size_t>(secOff) + p]));
                    uint64_t val = rdLe64(&buf[static_cast<size_t>(secOff) + p + 8]);
                    if (tag == DT_NULL) break;
                    if (tag == DT_NEEDED) {
                        std::string lib = safeStr(static_cast<uint32_t>(val));
                        if (!lib.empty()) out.dtNeeded.push_back(std::move(lib));
                    }
                }
            } else if (shType == SHT_DYNSYM) {
                size_t step = (entSz >= 24) ? static_cast<size_t>(entSz) : 24;
                for (size_t p = 0; p + 24 <= secSz; p += step) {
                    const uint8_t *sym = &buf[static_cast<size_t>(secOff) + p];
                    uint32_t stName = rdLe32(sym);
                    uint8_t stInfo = sym[4];
                    uint16_t stShndx = rdLe16(sym + 6);
                    uint8_t bind = ELF64_ST_BIND(stInfo);
                    if (bind != STB_GLOBAL && bind != STB_WEAK) continue;
                    std::string name = safeStr(stName);
                    if (name.empty()) continue;
                    if (stShndx == SHN_UNDEF) {
                        allUndefSyms.insert(name);
                        if (bind == STB_GLOBAL && isOpenFalconHostAbiSymbol(name)) {
                            out.undefinedHostSymbols.insert(std::move(name));
                        }
                    } else if (collectAllExports || startsWith(name, "custom_init_js")) {
                        out.exportedSymbols.insert(std::move(name));
                    }
                }
            }
        }
        out.libcKind = detectElfLibcKind(out.dtNeeded, allUndefSyms);
        return true;
    }

    if (elfClass == ELFCLASS32) {
        out.is64Bit = false;
        uint16_t machine = rdLe16(&buf[18]);
        out.arch = (machine == EM_ARM) ? "armv7"
                 : ("elf32-" + std::to_string(machine));
        uint32_t shoff = rdLe32(&buf[32]);
        uint16_t shentsize = rdLe16(&buf[46]);
        uint16_t shnum = rdLe16(&buf[48]);
        if (shoff == 0 || shentsize < 40 || shoff > buf.size() ||
            (shnum > 0 && shentsize > (buf.size() - shoff) / shnum)) {
            return true;
        }
        auto shPtr = [&](uint16_t idx) -> const uint8_t * {
            return (idx < shnum) ? &buf[static_cast<size_t>(shoff) + static_cast<size_t>(idx) * shentsize] : nullptr;
        };
        std::set<std::string> allUndefSyms;
        for (uint16_t i = 0; i < shnum; ++i) {
            const uint8_t *sh = shPtr(i);
            uint32_t shType = rdLe32(sh + 4);
            uint32_t secOff = rdLe32(sh + 16);
            uint32_t secSz = rdLe32(sh + 20);
            uint32_t shLink = rdLe32(sh + 24);
            uint32_t entSz = rdLe32(sh + 36);
            if (secOff > buf.size() || secSz > buf.size() - secOff) continue;

            const uint8_t *strSh = shPtr(static_cast<uint16_t>(shLink));
            if (!strSh) continue;
            uint32_t strOff = rdLe32(strSh + 16);
            uint32_t strSz = rdLe32(strSh + 20);
            if (strOff > buf.size() || strSz > buf.size() - strOff) continue;
            const char *strTab = reinterpret_cast<const char *>(&buf[strOff]);

            auto safeStr = [&](uint32_t off) -> std::string {
                if (off >= strSz) return {};
                size_t maxLen = strSz - off;
                size_t len = strnlen(strTab + off, maxLen);
                return std::string(strTab + off, len);
            };

            if (shType == SHT_DYNAMIC) {
                size_t step = (entSz >= 8) ? entSz : 8;
                for (size_t p = 0; p + 8 <= secSz; p += step) {
                    int32_t tag = static_cast<int32_t>(rdLe32(&buf[secOff + p]));
                    uint32_t val = rdLe32(&buf[secOff + p + 4]);
                    if (tag == DT_NULL) break;
                    if (tag == DT_NEEDED) {
                        std::string lib = safeStr(val);
                        if (!lib.empty()) out.dtNeeded.push_back(std::move(lib));
                    }
                }
            } else if (shType == SHT_DYNSYM) {
                size_t step = (entSz >= 16) ? entSz : 16;
                for (size_t p = 0; p + 16 <= secSz; p += step) {
                    const uint8_t *sym = &buf[secOff + p];
                    uint32_t stName = rdLe32(sym);
                    uint8_t stInfo = sym[12];
                    uint16_t stShndx = rdLe16(sym + 14);
                    uint8_t bind = ELF32_ST_BIND(stInfo);
                    if (bind != STB_GLOBAL && bind != STB_WEAK) continue;
                    std::string name = safeStr(stName);
                    if (name.empty()) continue;
                    if (stShndx == SHN_UNDEF) {
                        allUndefSyms.insert(name);
                        if (bind == STB_GLOBAL && isOpenFalconHostAbiSymbol(name)) {
                            out.undefinedHostSymbols.insert(std::move(name));
                        }
                    } else if (collectAllExports || startsWith(name, "custom_init_js")) {
                        out.exportedSymbols.insert(std::move(name));
                    }
                }
            }
        }
        out.libcKind = detectElfLibcKind(out.dtNeeded, allUndefSyms);
        return true;
    }
    return false;
}

struct HostExportSets {
    std::unordered_set<std::string> exports64;
    std::unordered_set<std::string> exports32;
};

struct ElfSymDef {
    std::string name;
    uint64_t addr = 0;
    uint64_t size = 0;
    uint8_t type = 0;
    uint8_t bind = 0;
};

struct ElfAbiDetails {
    bool valid = false;
    bool is64Bit = false;
    uint64_t wordSize = 4;
    std::map<std::string, ElfSymDef> definedObjects;
    std::map<std::string, ElfSymDef> definedVtables;
    std::unordered_map<uint64_t, std::string> relocTargetSym;
};

bool parseElfAbiDetails(const std::vector<uint8_t> &buf, ElfAbiDetails &out) {
    if (buf.size() < 64 || buf[0] != 0x7f || buf[1] != 'E' || buf[2] != 'L' || buf[3] != 'F') {
        return false;
    }
    if (buf[5] != ELFDATA2LSB) return false;

    const uint8_t elfClass = buf[4];
    out.is64Bit = (elfClass == ELFCLASS64);
    out.wordSize = out.is64Bit ? 8 : 4;

    struct SecHdr {
        uint32_t type = 0;
        uint64_t flags = 0;
        uint64_t addr = 0;
        uint64_t off = 0;
        uint64_t size = 0;
        uint32_t link = 0;
        uint64_t entSize = 0;
    };
    std::vector<SecHdr> secs;

    if (out.is64Bit) {
        uint64_t shoff = rdLe64(&buf[40]);
        uint16_t shentsize = rdLe16(&buf[58]);
        uint16_t shnum = rdLe16(&buf[60]);
        if (shoff == 0 || shentsize < 64 || shoff > buf.size() ||
            (shnum > 0 && shentsize > (buf.size() - shoff) / shnum)) {
            return false;
        }
        secs.resize(shnum);
        for (uint16_t i = 0; i < shnum; ++i) {
            const uint8_t *sh = &buf[static_cast<size_t>(shoff) + static_cast<size_t>(i) * shentsize];
            secs[i].type = rdLe32(sh + 4);
            secs[i].flags = rdLe64(sh + 8);
            secs[i].addr = rdLe64(sh + 16);
            secs[i].off = rdLe64(sh + 24);
            secs[i].size = rdLe64(sh + 32);
            secs[i].link = rdLe32(sh + 40);
            secs[i].entSize = rdLe64(sh + 56);
        }
    } else if (elfClass == ELFCLASS32) {
        uint32_t shoff = rdLe32(&buf[32]);
        uint16_t shentsize = rdLe16(&buf[46]);
        uint16_t shnum = rdLe16(&buf[48]);
        if (shoff == 0 || shentsize < 40 || shoff > buf.size() ||
            (shnum > 0 && shentsize > (buf.size() - shoff) / shnum)) {
            return false;
        }
        secs.resize(shnum);
        for (uint16_t i = 0; i < shnum; ++i) {
            const uint8_t *sh = &buf[static_cast<size_t>(shoff) + static_cast<size_t>(i) * shentsize];
            secs[i].type = rdLe32(sh + 4);
            secs[i].flags = rdLe32(sh + 8);
            secs[i].addr = rdLe32(sh + 12);
            secs[i].off = rdLe32(sh + 16);
            secs[i].size = rdLe32(sh + 20);
            secs[i].link = rdLe32(sh + 24);
            secs[i].entSize = rdLe32(sh + 36);
        }
    } else {
        return false;
    }

    auto vaddrToFileOff = [&](uint64_t va, size_t needBytes, size_t &outOff) -> bool {
        for (const auto &s : secs) {
            if (s.type == SHT_NOBITS || (s.flags & SHF_ALLOC) == 0 || s.size == 0) continue;
            if (needBytes <= s.size && va >= s.addr && va - s.addr <= s.size - needBytes) {
                uint64_t relOff = va - s.addr;
                if (s.off <= buf.size() && relOff <= buf.size() - s.off) {
                    uint64_t foff = s.off + relOff;
                    if (needBytes <= buf.size() - foff) {
                        outOff = static_cast<size_t>(foff);
                        return true;
                    }
                }
            }
        }
        return false;
    };

    std::vector<ElfSymDef> dynsyms;
    std::unordered_map<uint64_t, std::string> symByAddr;
    size_t dynsymSecIdx = secs.size();

    for (size_t i = 0; i < secs.size(); ++i) {
        if (secs[i].type != SHT_DYNSYM) continue;
        dynsymSecIdx = i;
        if (secs[i].link >= secs.size()) break;
        const auto &strSec = secs[secs[i].link];
        if (strSec.off > buf.size() || strSec.size > buf.size() - strSec.off ||
            secs[i].off > buf.size() || secs[i].size > buf.size() - secs[i].off) break;
        const char *strTab = reinterpret_cast<const char *>(&buf[static_cast<size_t>(strSec.off)]);
        auto safeStr = [&](uint32_t off) -> std::string {
            if (off >= strSec.size) return {};
            size_t maxLen = static_cast<size_t>(strSec.size - off);
            return std::string(strTab + off, strnlen(strTab + off, maxLen));
        };

        size_t minEnt = out.is64Bit ? 24 : 16;
        size_t step = (secs[i].entSize >= minEnt) ? static_cast<size_t>(secs[i].entSize) : minEnt;
        for (size_t p = 0; p + minEnt <= secs[i].size; p += step) {
            const uint8_t *sym = &buf[static_cast<size_t>(secs[i].off) + p];
            ElfSymDef d;
            uint16_t shndx = 0;
            if (out.is64Bit) {
                d.name = safeStr(rdLe32(sym));
                uint8_t info = sym[4];
                d.bind = ELF64_ST_BIND(info);
                d.type = ELF64_ST_TYPE(info);
                shndx = rdLe16(sym + 6);
                d.addr = rdLe64(sym + 8);
                d.size = rdLe64(sym + 16);
            } else {
                d.name = safeStr(rdLe32(sym));
                d.addr = rdLe32(sym + 4);
                d.size = rdLe32(sym + 8);
                uint8_t info = sym[12];
                d.bind = ELF32_ST_BIND(info);
                d.type = ELF32_ST_TYPE(info);
                shndx = rdLe16(sym + 14);
            }
            dynsyms.push_back(d);
            if (shndx == SHN_UNDEF || d.name.empty()) continue;
            if ((d.bind == STB_GLOBAL || d.bind == STB_WEAK) && d.addr != 0) {
                uint64_t canonAddr = out.is64Bit ? d.addr : (d.addr & ~1ULL);
                auto it = symByAddr.find(canonAddr);
                if (it == symByAddr.end() || d.bind == STB_GLOBAL) {
                    symByAddr[canonAddr] = d.name;
                }
            }
            if ((d.bind == STB_GLOBAL || d.bind == STB_WEAK) && d.type == STT_OBJECT && d.size > 0) {
                out.definedObjects[d.name] = d;
                if (startsWith(d.name, "_ZTV")) {
                    out.definedVtables[d.name] = d;
                }
            }
        }
        break;
    }

    // Fallback to SHT_SYMTAB so local/hidden functions resolved via R_*_RELATIVE get real names
    for (size_t i = 0; i < secs.size(); ++i) {
        if (secs[i].type != SHT_SYMTAB) continue;
        if (secs[i].link >= secs.size()) continue;
        const auto &strSec = secs[secs[i].link];
        if (strSec.off > buf.size() || strSec.size > buf.size() - strSec.off ||
            secs[i].off > buf.size() || secs[i].size > buf.size() - secs[i].off) continue;
        const char *strTab = reinterpret_cast<const char *>(&buf[static_cast<size_t>(strSec.off)]);
        auto safeStr = [&](uint32_t off) -> std::string {
            if (off >= strSec.size) return {};
            size_t maxLen = static_cast<size_t>(strSec.size - off);
            return std::string(strTab + off, strnlen(strTab + off, maxLen));
        };
        size_t minEnt = out.is64Bit ? 24 : 16;
        size_t step = (secs[i].entSize >= minEnt) ? static_cast<size_t>(secs[i].entSize) : minEnt;
        for (size_t p = 0; p + minEnt <= secs[i].size; p += step) {
            const uint8_t *sym = &buf[static_cast<size_t>(secs[i].off) + p];
            std::string sname = safeStr(rdLe32(sym));
            uint64_t saddr = out.is64Bit ? rdLe64(sym + 8) : rdLe32(sym + 4);
            uint8_t sinfo = out.is64Bit ? sym[4] : sym[12];
            uint16_t shndx = out.is64Bit ? rdLe16(sym + 6) : rdLe16(sym + 14);
            uint8_t stype = out.is64Bit ? ELF64_ST_TYPE(sinfo) : ELF32_ST_TYPE(sinfo);
            if (shndx == SHN_UNDEF || sname.empty() || saddr == 0) continue;
            if (stype != STT_FUNC && stype != STT_OBJECT && stype != STT_NOTYPE) continue;
            uint64_t canonAddr = out.is64Bit ? saddr : (saddr & ~1ULL);
            if (symByAddr.find(canonAddr) == symByAddr.end()) {
                symByAddr[canonAddr] = std::move(sname);
            }
        }
        break;
    }

    if (dynsymSecIdx < secs.size()) {
        for (const auto &sec : secs) {
            if (sec.type != SHT_REL && sec.type != SHT_RELA) continue;
            if (sec.link != dynsymSecIdx || sec.off > buf.size() || sec.size > buf.size() - sec.off) continue;
            if (out.is64Bit) {
                size_t minEnt = (sec.type == SHT_RELA) ? 24 : 16;
                size_t step = (sec.entSize >= minEnt) ? static_cast<size_t>(sec.entSize) : minEnt;
                for (size_t p = 0; p + minEnt <= sec.size; p += step) {
                    const uint8_t *rp = &buf[static_cast<size_t>(sec.off) + p];
                    uint64_t rOffset = rdLe64(rp);
                    uint64_t rInfo = rdLe64(rp + 8);
                    uint32_t symIdx = static_cast<uint32_t>(rInfo >> 32);
                    if (symIdx > 0 && symIdx < dynsyms.size() && !dynsyms[symIdx].name.empty()) {
                        out.relocTargetSym[rOffset] = dynsyms[symIdx].name;
                    } else if (symIdx == 0 && sec.type == SHT_RELA) {
                        uint64_t targetVa = rdLe64(rp + 16);
                        auto it = symByAddr.find(targetVa);
                        if (it != symByAddr.end()) {
                            out.relocTargetSym[rOffset] = it->second;
                        }
                    }
                }
            } else {
                size_t minEnt = (sec.type == SHT_RELA) ? 12 : 8;
                size_t step = (sec.entSize >= minEnt) ? static_cast<size_t>(sec.entSize) : minEnt;
                for (size_t p = 0; p + minEnt <= sec.size; p += step) {
                    const uint8_t *rp = &buf[static_cast<size_t>(sec.off) + p];
                    uint32_t rOffset = rdLe32(rp);
                    uint32_t rInfo = rdLe32(rp + 4);
                    uint32_t symIdx = (rInfo >> 8);
                    if (symIdx > 0 && symIdx < dynsyms.size() && !dynsyms[symIdx].name.empty()) {
                        out.relocTargetSym[rOffset] = dynsyms[symIdx].name;
                    } else if (symIdx == 0) {
                        uint64_t targetVa = 0;
                        if (sec.type == SHT_RELA) {
                            targetVa = rdLe32(rp + 8);
                        } else {
                            size_t foff = 0;
                            if (vaddrToFileOff(rOffset, 4, foff)) {
                                targetVa = rdLe32(&buf[foff]);
                            }
                        }
                        if (targetVa != 0) {
                            auto it = symByAddr.find(targetVa & ~1ULL);
                            if (it != symByAddr.end()) {
                                out.relocTargetSym[rOffset] = it->second;
                            }
                        }
                    }
                }
            }
        }
    }

    out.valid = true;
    return true;
}

struct StockAbiCheckResult {
    int checkedLibs = 0;
    int comparedObjects = 0;
    int comparedVtables = 0;
    int checkedExportLibs = 0;
    std::vector<std::string> sizeMismatches;
    std::vector<std::string> vtableSlotMismatches;
    std::vector<std::string> missingExportSymbols;
    bool passed() const {
        return sizeMismatches.empty() && vtableSlotMismatches.empty() && missingExportSymbols.empty();
    }
};

StockAbiCheckResult runVerifyStockAbi(const std::string &stockSyslibsDir,
                                      const std::string &buildExportsDir,
                                      const HostExportSets &hostExports) {
    StockAbiCheckResult res;
    const char *kHostLibs[] = {
        "libJQuickBase.so", "libjsapi_proxy.so", "libquickjs.so", "libfalcon.so"
    };
    for (const char *libName : kHostLibs) {
        std::vector<uint8_t> stockBuf, ofBuf;
        if (!readBinaryFile(stockSyslibsDir + "/" + libName, stockBuf)) continue;
        if (!readBinaryFile(buildExportsDir + "/" + libName, ofBuf)) continue;
        ElfAbiDetails stockElf, ofElf;
        if (!parseElfAbiDetails(stockBuf, stockElf) || !parseElfAbiDetails(ofBuf, ofElf)) continue;
        if (stockElf.is64Bit != ofElf.is64Bit) {
            res.sizeMismatches.push_back(std::string(libName) + ": ELF class mismatch (32-bit vs 64-bit)");
            continue;
        }
        ++res.checkedLibs;

        for (const auto &kv : stockElf.definedObjects) {
            auto oit = ofElf.definedObjects.find(kv.first);
            if (oit == ofElf.definedObjects.end()) continue;
            // Skip typeinfo name strings (_ZTS*), whose length/padding may legitimately vary or match identically; check _ZTV* and data objects
            if (startsWith(kv.first, "_ZTS")) continue;
            ++res.comparedObjects;
            if (kv.second.size != oit->second.size) {
                res.sizeMismatches.push_back(
                    std::string(libName) + " " + kv.first + ": stock=" +
                    std::to_string(kv.second.size) + "B openfalcon=" + std::to_string(oit->second.size) + "B");
            }
        }

        for (const auto &kv : stockElf.definedVtables) {
            auto oit = ofElf.definedVtables.find(kv.first);
            if (oit == ofElf.definedVtables.end()) continue;
            if (kv.second.size != oit->second.size) continue; // already reported above
            ++res.comparedVtables;
            const uint64_t step = stockElf.wordSize;
            const uint64_t slots = kv.second.size / step;
            for (uint64_t s = 0; s < slots; ++s) {
                uint64_t sOff = kv.second.addr + s * step;
                uint64_t oOff = oit->second.addr + s * step;
                auto srt = stockElf.relocTargetSym.find(sOff);
                auto ort = ofElf.relocTargetSym.find(oOff);
                std::string sSym = (srt != stockElf.relocTargetSym.end()) ? srt->second : "";
                std::string oSym = (ort != ofElf.relocTargetSym.end()) ? ort->second : "";
                if (sSym.empty() && oSym.empty()) continue;
                // Pure-virtual or RTTI slots may differ cleanly only if both are non-empty and match
                if (sSym != oSym) {
                    res.vtableSlotMismatches.push_back(
                        std::string(libName) + " " + kv.first + " slot[" + std::to_string(s) + "] (+0x" +
                        [&]() {
                            char hb[16];
                            std::snprintf(hb, sizeof(hb), "%llx", static_cast<unsigned long long>(s * step));
                            return std::string(hb);
                        }() + "): stock=" + (sSym.empty() ? "<none>" : sSym) +
                        " vs openfalcon=" + (oSym.empty() ? "<none>" : oSym));
                }
            }
        }
    }

    // Check stock export/plugin libraries inside stockSyslibsDir for any unresolved host ABI symbols
    DIR *d = opendir(stockSyslibsDir.c_str());
    if (d) {
        std::vector<std::string> files;
        struct dirent *ent;
        while ((ent = readdir(d)) != nullptr) {
            std::string fn = ent->d_name;
            if (endsWith(fn, ".so") &&
                (startsWith(fn, "libjsapi_") || startsWith(fn, "libcustom_"))) {
                files.push_back(fn);
            }
        }
        closedir(d);
        std::sort(files.begin(), files.end());
        for (const auto &fn : files) {
            std::vector<uint8_t> buf;
            if (!readBinaryFile(stockSyslibsDir + "/" + fn, buf)) continue;
            ElfAnalysis ea;
            if (!parseElfDynamic(fn, buf, /*collectAllExports=*/false, ea)) continue;
            ++res.checkedExportLibs;
            const auto &expSet = ea.is64Bit ? hostExports.exports64 : hostExports.exports32;
            for (const auto &u : ea.undefinedHostSymbols) {
                if (expSet.count(u) == 0) {
                    res.missingExportSymbols.push_back(fn + ": missing " + u);
                }
            }
        }
    }
    return res;
}

void loadHostExportsFromDir(const std::string &dir, HostExportSets &out) {
    const char *kHostBins[] = {
        "libquickjs.so", "libJQuickBase.so", "libjsapi_proxy.so", "libfalcon.so", "miniapp"
    };
    for (const char *fn : kHostBins) {
        std::vector<uint8_t> buf;
        if (!readBinaryFile(dir + "/" + fn, buf)) continue;
        ElfAnalysis ea;
        if (parseElfDynamic(fn, buf, /*collectAllExports=*/true, ea)) {
            auto &dest = ea.is64Bit ? out.exports64 : out.exports32;
            dest.insert(ea.exportedSymbols.begin(), ea.exportedSymbols.end());
        }
    }
}

// ============================================================================
// OpenFalcon Capability Knowledge Base (Modules, Tags, CSS)
// ============================================================================

const std::unordered_set<std::string> &implementedCModules() {
    static const std::unordered_set<std::string> kSet = {
        "openfalcon", "@openfalcon/runtime", "pm", "$am", "am", "ams", "fs", "node:fs",
        "path", "node:path",
        "storage", "system_kv", "kv", "crypto", "zip", "sqlite3", "http", "$http",
        "fetch", "updater", "$service_proxy", "$service", "service", "im",
        "events", "util", "global", "Global", "systemInfo", "SystemInfo",
        "batteryInfo", "volume", "soundPlayer", "sound_player", "audioPlayer",
        "mediaPlayer", "wifi", "brightness", "screen", "ocr", "scan", "asr",
        "voice", "speech", "recorder", "ai", "aiModel", "custom"
    };
    return kSet;
}

const std::unordered_set<std::string> &stubbedCModules() {
    static const std::unordered_set<std::string> kSet = {
        "dlink", "bluetooth", "headSetInfo", "buttonEvent", "gsensor",
        "logmanager", "ota", "uploadapplog", "dictpenHome", "resource",
        "lte", "pin", "tel", "settings", "textbook", "lookup_word",
        "streamTTS", "userCenter", "usercenter"
    };
    return kSet;
}

const std::unordered_set<std::string> &unimplementedKnownTags() {
    static const std::unordered_set<std::string> kSet = {
        "lottie", "waterfall", "recycle-list", "video",
        "audio", "webview", "web", "marquee", "svg"
    };
    return kSet;
}

const std::unordered_set<std::string> &knownUnsupportedCssProps() {
    static const std::unordered_set<std::string> kSet = {
        "boxShadow", "box-shadow", "textShadow", "text-shadow",
        "aspectRatio", "aspect-ratio",
        "whiteSpace", "white-space", "wordBreak", "word-break",
        "overflowWrap", "overflow-wrap", "backdropFilter",
        "backdrop-filter", "borderBottomLeftRadius", "borderBottomRightRadius",
        "borderLeftColor", "borderRightColor", "alignContent", "align-content",
        "gridTemplateColumns", "gridTemplateRows",
        "transitionProperty", "transitionDuration", "animationName"
    };
    return kSet;
}

const std::unordered_set<std::string> &knownStandardAndRuntimeGlobals() {
    static const std::unordered_set<std::string> kSet = {
        "Object", "Function", "Array", "String", "Number", "Boolean", "Symbol", "BigInt",
        "Math", "Date", "RegExp", "Error", "TypeError", "RangeError", "SyntaxError",
        "ReferenceError", "URIError", "EvalError", "JSON", "Map", "Set", "WeakMap", "WeakSet",
        "Promise", "Proxy", "Reflect", "ArrayBuffer", "SharedArrayBuffer", "DataView",
        "Int8Array", "Uint8Array", "Uint8ClampedArray", "Int16Array", "Uint16Array",
        "Int32Array", "Uint32Array", "Float32Array", "Float64Array", "BigInt64Array", "BigUint64Array",
        "Intl", "Atomics", "WebAssembly", "parseInt", "parseFloat", "isNaN", "isFinite",
        "decodeURI", "decodeURIComponent", "encodeURI", "encodeURIComponent", "escape", "unescape",
        "eval", "undefined", "NaN", "Infinity", "globalThis", "window", "global", "self",
        "process", "navigator", "location", "performance", "console", "document",
        "HTMLElement", "HTMLUnknownElement", "SVGElement", "getComputedStyle",
        "addEventListener", "removeEventListener", "dispatchEvent",
        "setTimeout", "clearTimeout", "setInterval", "clearInterval",
        "requestAnimationFrame", "cancelAnimationFrame",
        "btoa", "atob", "TextEncoder", "TextDecoder", "localStorage",
        "fetch", "require", "weex", "WXEnvironment", "Vue",
        "$falcon", "$fs", "$app", "$appid", "__JSAPI", "modal", "openKeyboard", "createCanvasContext",
        "FalconBaseApp", "FalconBasePage", "FalconService", "ServiceProvider",
        "arguments", "this", "super", "import", "module", "exports"
    };
    return kSet;
}

const std::unordered_set<std::string> &supportedFalconMembers() {
    static const std::unordered_set<std::string> kSet = {
        "env", "jsapi", "on", "off", "trigger", "emit", "toast", "navTo", "redirectTo",
        "navigateBack", "navBack", "finish", "closeApp", "exitApp",
        "getCurrentPages", "getPage", "closePageById", "closePageByName",
        "$am", "am", "$app", "BaseApp", "BasePage", "Service", "ServiceProvider",
        "useDefaultBasePageClass", "registerApp", "registerPage", "registerService",
        "__AppClazz", "__PAGES", "__KEYFRAMES", "__SERVICE_CLAZZ", "__SERVICE_CLAZZES"
    };
    return kSet;
}

std::string toLowerAsciiCopy(std::string s) {
    for (char &c : s) {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    return s;
}

std::string stdBase64DecodeAscii(const std::string &in) {
    static const char kB64[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    static int rev[256];
    static bool inited = false;
    if (!inited) {
        std::fill(std::begin(rev), std::end(rev), -1);
        for (int i = 0; i < 64; ++i) rev[static_cast<unsigned char>(kB64[i])] = i;
        rev[static_cast<unsigned char>('-')] = 62;
        rev[static_cast<unsigned char>('_')] = 63;
        inited = true;
    }
    std::string out;
    out.reserve((in.size() * 3) / 4);
    uint32_t acc = 0;
    int bits = 0;
    for (unsigned char c : in) {
        if (c == '=') break;
        int v = rev[c];
        if (v < 0) continue;
        acc = (acc << 6) | static_cast<uint32_t>(v);
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            out.push_back(static_cast<char>((acc >> bits) & 0xff));
        }
    }
    return out;
}

bool looksBase64Blob(const std::string &s) {
    if (s.size() < 32) return false;
    size_t valid = 0;
    for (unsigned char c : s) {
        if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
            (c >= '0' && c <= '9') || c == '+' || c == '/' || c == '=') {
            ++valid;
        } else if (c != '\n' && c != '\r' && c != ' ' && c != '\t') {
            return false;
        }
    }
    return valid >= 32;
}

void scanTextBlobForHazards(const std::string &source,
                            const std::string &text,
                            std::set<std::string> &outHazards) {
    if (text.empty()) return;
    std::string low = toLowerAsciiCopy(text);
    auto add = [&](const char *cat, const char *detail) {
        outHazards.insert(std::string("[") + cat + "] " + source + ": " + detail);
    };
    if ((low.find("evtest") != std::string::npos && low.find("--grab") != std::string::npos) ||
        low.find("shota_dualkey") != std::string::npos ||
        low.find("loli_dualkey") != std::string::npos) {
        add("input_grab", "evtest --grab / dualkey input hijack");
    }
    if (low.find("kmssink") != std::string::npos || low.find("plane-id=") != std::string::npos) {
        add("drm_hijack", "kmssink / hardcoded DRM plane-id overlay");
    }
    if (((low.find("pkill") != std::string::npos || low.find("killall") != std::string::npos) &&
         low.find("adbd") != std::string::npos) ||
        low.find(".adb_auth_verified") != std::string::npos) {
        add("adb_kill", "ADB daemon termination / auth wipe");
    }
    if ((low.find("pkill") != std::string::npos || low.find("killall") != std::string::npos) &&
        (low.find("surfaceflinger") != std::string::npos || low.find("weston") != std::string::npos ||
         low.find("of-agent") != std::string::npos || low.find("captureframe") != std::string::npos)) {
        add("runtime_kill", "Display/compositor process kill");
    }
    if (low.find("mount --bind") != std::string::npos ||
        low.find("remount,rw") != std::string::npos ||
        low.find("/userdisk/skip_re") != std::string::npos ||
        low.find("of=/dev/mmcblk") != std::string::npos ||
        low.find("of=/dev/mtd") != std::string::npos ||
        low.find("flashcp") != std::string::npos ||
        low.find("insmod ") != std::string::npos) {
        add("boot_or_sys_mutation", "System bind-mount / boot script / kernel module / raw block write");
    }
}

const std::unordered_set<std::string> &safeSystemLibs() {
    static const std::unordered_set<std::string> kSet = {
        "libc.so.6", "libc.so.0", "libc.so", "libm.so.6", "libm.so.0",
        "libpthread.so.0", "libdl.so.2", "libdl.so.0", "librt.so.1",
        "libgcc_s.so.1", "libstdc++.so.6", "ld-linux-aarch64.so.1",
        "ld-linux-armhf.so.3", "ld-uClibc.so.1", "ld-uClibc.so.0",
        "libquickjs.so", "libJQuickBase.so", "libjsapi_proxy.so", "libfalcon.so"
    };
    return kSet;
}

struct PackageReport {
    std::string sourcePath;
    std::string appId;
    std::string appName;
    std::string version;
    std::string ofEntry;
    int jsModuleCount = 0;
    int bcV1FileCount = 0;
    int totalFunctions = 0;
    int64_t totalBytecodeBytes = 0;

    std::set<std::string> usedImplementedMods;
    std::set<std::string> usedStubbedMods;
    std::set<std::string> usedBundledMods;
    std::set<std::string> missingExternalMods;
    std::set<std::string> unimplementedDomTags;
    std::set<std::string> unsupportedCssProps;
    std::set<std::string> undeclaredGlobals;
    std::set<std::string> unimplementedFalconApis;
    std::set<std::string> securityHazards;
    std::set<std::string> parseErrors;
    std::map<std::string, int> topCalledMethods;

    std::vector<ElfAnalysis> nativePlugins;
    std::set<std::string> nativePluginSummaries;
    std::set<std::string> archWarnings;
    std::set<std::string> riskySystemLibs;
    std::set<std::string> unresolvedAbiSymbols;
};

void collectStrArray(JSContext *ctx, JSValueConst arrObj, std::vector<std::string> &out) {
    if (!JS_IsArray(ctx, arrObj)) return;
    JSValue lv = JS_GetPropertyStr(ctx, arrObj, "length");
    uint32_t len = 0;
    if (JS_ToUint32(ctx, &len, lv) == 0) {
        if (len > 4096) len = 4096;
        for (uint32_t i = 0; i < len; ++i) {
            JSValue v = JS_GetPropertyUint32(ctx, arrObj, i);
            if (JS_IsString(v)) {
                const char *s = JS_ToCString(ctx, v);
                if (s && s[0]) out.emplace_back(s);
                if (s) JS_FreeCString(ctx, s);
            }
            JS_FreeValue(ctx, v);
        }
    }
    JS_FreeValue(ctx, lv);
}

std::string jsGetStr(JSContext *ctx, JSValueConst obj, const char *prop) {
    if (!JS_IsObject(obj)) return {};
    JSValue v = JS_GetPropertyStr(ctx, obj, prop);
    std::string out;
    if (JS_IsString(v)) {
        const char *s = JS_ToCString(ctx, v);
        if (s) {
            out = s;
            JS_FreeCString(ctx, s);
        }
    }
    JS_FreeValue(ctx, v);
    return out;
}

int64_t jsGetInt64(JSContext *ctx, JSValueConst obj, const char *prop) {
    if (!JS_IsObject(obj)) return 0;
    JSValue v = JS_GetPropertyStr(ctx, obj, prop);
    int64_t out = 0;
    if (JS_IsNumber(v)) JS_ToInt64(ctx, &out, v);
    JS_FreeValue(ctx, v);
    return out;
}

void collectMapKeysAndCounts(JSContext *ctx, JSValueConst mapObj, std::map<std::string, int> &dest) {
    if (!JS_IsObject(mapObj)) return;
    JSPropertyEnum *tab = nullptr;
    uint32_t len = 0;
    if (JS_GetOwnPropertyNames(ctx, &tab, &len, mapObj, JS_GPN_STRING_MASK | JS_GPN_ENUM_ONLY) == 0) {
        for (uint32_t i = 0; i < len; ++i) {
            const char *k = JS_AtomToCString(ctx, tab[i].atom);
            JSValue v = JS_GetProperty(ctx, mapObj, tab[i].atom);
            int32_t cnt = 1;
            JS_ToInt32(ctx, &cnt, v);
            if (k && k[0]) {
                dest[k] += cnt;
            }
            if (k) JS_FreeCString(ctx, k);
            JS_FreeValue(ctx, v);
            JS_FreeAtom(ctx, tab[i].atom);
        }
        js_free(ctx, tab);
    }
}

PackageReport analyzeVirtualPackage(JSContext *ctx, const VirtualFileMap &vmap,
                                    const HostExportSets &hostExports) {
    PackageReport rep;
    rep.sourcePath = vmap.sourceLabel;
    rep.appId = baseNameOf(vmap.sourceLabel);

    // 1. Parse manifest.json if present
    for (const auto &kv : vmap.files) {
        if (kv.first == "manifest.json" || endsWith(kv.first, "/manifest.json")) {
            JSValue mf = JS_ParseJSON(ctx, reinterpret_cast<const char *>(kv.second.data()),
                                      kv.second.size(), kv.first.c_str());
            if (!JS_IsException(mf) && JS_IsObject(mf)) {
                std::string id = jsGetStr(ctx, mf, "appid");
                if (id.empty()) id = jsGetStr(ctx, mf, "id");
                if (!id.empty()) rep.appId = id;
                rep.appName = jsGetStr(ctx, mf, "appName");
                if (rep.appName.empty()) rep.appName = jsGetStr(ctx, mf, "name");
                rep.version = jsGetStr(ctx, mf, "version");
                JSValue ofObj = JS_GetPropertyStr(ctx, mf, "openfalcon");
                if (JS_IsObject(ofObj)) {
                    rep.ofEntry = jsGetStr(ctx, ofObj, "entry");
                }
                JS_FreeValue(ctx, ofObj);
            } else if (JS_IsException(mf)) {
                JS_FreeValue(ctx, JS_GetException(ctx));
            }
            JS_FreeValue(ctx, mf);
            break;
        }
    }

    // 2. Analyze bundled native ELF binaries (.so plugins + standalone sub-engine binaries)
    std::set<std::string> bundledPluginNames;
    std::set<std::string> bundledSubEngineLibs;
    for (const auto &kv : vmap.files) {
        if ((startsWith(kv.first, "of_game/lib/") || startsWith(kv.first, "of_flutter/lib/")) &&
            (endsWith(kv.first, ".so") || kv.first.find(".so.") != std::string::npos)) {
            bundledSubEngineLibs.insert(baseNameOf(kv.first));
        }
    }
    bool has32BitPlugin = false;
    bool has64BitPlugin = false;
    bool hasUclibcPlugin = false;
    for (const auto &kv : vmap.files) {
        if (!endsWith(kv.first, ".so") && !startsWith(kv.first, "of_game/bin/")) continue;
        ElfAnalysis ea;
        if (!parseElfDynamic(kv.first, kv.second, /*collectAllExports=*/false, ea)) continue;
        const bool isStandaloneSubEngineElf =
            startsWith(kv.first, "of_game/") || startsWith(kv.first, "of_flutter/");
        if (!isStandaloneSubEngineElf) {
            if (ea.is64Bit) has64BitPlugin = true;
            else has32BitPlugin = true;
            if (ea.libcKind == "uClibc") hasUclibcPlugin = true;
        }
        rep.nativePluginSummaries.insert(
            kv.first + " [" + (ea.is64Bit ? std::string("ELF64 ") : std::string("ELF32 ")) +
            ea.arch + ", " + ea.libcKind + "]");

        std::string fn = baseNameOf(kv.first);
        if (!isStandaloneSubEngineElf) {
            if (startsWith(fn, "libjsapi_") && endsWith(fn, ".so") && fn.size() > 12) {
                std::string stem = fn.substr(9, fn.size() - 12);
                bundledPluginNames.insert(stem);
                size_t u = stem.rfind('_');
                if (u != std::string::npos && u + 1 < stem.size() &&
                    std::all_of(stem.begin() + static_cast<std::ptrdiff_t>(u + 1), stem.end(),
                                [](unsigned char c) { return std::isdigit(c); })) {
                    bundledPluginNames.insert(stem.substr(0, u));
                }
            } else if (startsWith(fn, "lib") && endsWith(fn, ".so") && fn.size() > 6) {
                std::string stem = fn.substr(3, fn.size() - 6);
                bundledPluginNames.insert(stem);
                size_t u = stem.rfind('_');
                if (u != std::string::npos && u + 1 < stem.size() &&
                    std::all_of(stem.begin() + static_cast<std::ptrdiff_t>(u + 1), stem.end(),
                                [](unsigned char c) { return std::isdigit(c); })) {
                    bundledPluginNames.insert(stem.substr(0, u));
                }
            }
        }

        for (const auto &lib : ea.dtNeeded) {
            if (!safeSystemLibs().count(lib) &&
                !(isStandaloneSubEngineElf && bundledSubEngineLibs.count(lib))) {
                rep.riskySystemLibs.insert(lib + " (in " + kv.first + ")");
            }
        }

        if (!isStandaloneSubEngineElf) {
            const auto &refExports = ea.is64Bit ? hostExports.exports64 : hostExports.exports32;
            for (const auto &sym : ea.undefinedHostSymbols) {
                if (!refExports.empty()) {
                    if (!refExports.count(sym)) {
                        rep.unresolvedAbiSymbols.insert(sym + " [" + ea.arch + "]");
                    }
                } else if (!hostExports.exports64.empty() && startsWith(sym, "JS_")) {
                    // C symbols have identical names across 32-bit and 64-bit targets
                    if (!hostExports.exports64.count(sym)) {
                        rep.unresolvedAbiSymbols.insert(sym + " [" + ea.arch + "]");
                    }
                }
            }
        }
        rep.nativePlugins.push_back(std::move(ea));

        // Scan printable ASCII strings in bundled ELF binary for bricking/safety hazards
        std::string curStr;
        for (uint8_t ch : kv.second) {
            if (ch >= 0x20 && ch <= 0x7e) {
                curStr.push_back(static_cast<char>(ch));
            } else {
                if (curStr.size() >= 6) {
                    scanTextBlobForHazards(kv.first, curStr, rep.securityHazards);
                }
                curStr.clear();
            }
        }
        if (curStr.size() >= 6) {
            scanTextBlobForHazards(kv.first, curStr, rep.securityHazards);
        }
    }
    if (has32BitPlugin && !has64BitPlugin) {
        rep.archWarnings.insert(
            "32-bit ELFCLASS32 only — cannot dlopen on 64-bit (LP64) hosts such as P5/X3S/X7Pro");
    }
    if (hasUclibcPlugin) {
        rep.archWarnings.insert(
            "uClibc ABI (libc.so.0) — requires uClibc runtime or shim on glibc hosts");
    }

    // 3. Zero-execution scan of all .js.bin / .js modules
    // If both foo.js and foo.js.bin exist in the same folder, scan foo.js.bin once to avoid double-counting
    std::set<std::string> binStems;
    for (const auto &kv : vmap.files) {
        if (endsWith(kv.first, ".js.bin")) {
            binStems.insert(kv.first.substr(0, kv.first.size() - 4));
        }
    }

    std::map<std::string, int> writtenProps;
    std::map<std::string, int> strLiterals;

    for (const auto &kv : vmap.files) {
        const std::string &path = kv.first;
        const bool isJsBin = endsWith(path, ".js.bin");
        const bool isJsSrc = !isJsBin && endsWith(path, ".js");
        if (!isJsBin && !isJsSrc) continue;
        if (isJsSrc && binStems.count(path)) continue;

        const auto &buf = kv.second;
        if (buf.empty()) continue;

        bool isBytecode = isJsBin || buf[0] == 0x01 || buf[0] == 0x81 || buf[0] == 0x0c;
        JSValue compiled = JS_UNDEFINED;
        if (isBytecode) {
            compiled = JS_ReadObject(ctx, buf.data(), buf.size(), JS_READ_OBJ_BYTECODE);
        } else {
            std::vector<char> nulTerm(buf.begin(), buf.end());
            nulTerm.push_back('\0');
            compiled = JS_Eval(ctx, nulTerm.data(), buf.size(), path.c_str(),
                               JS_EVAL_TYPE_MODULE | JS_EVAL_FLAG_COMPILE_ONLY);
            if (JS_IsException(compiled)) {
                JS_FreeValue(ctx, JS_GetException(ctx));
                compiled = JS_Eval(ctx, nulTerm.data(), buf.size(), path.c_str(),
                                   JS_EVAL_TYPE_GLOBAL | JS_EVAL_FLAG_COMPILE_ONLY);
            }
        }

        if (JS_IsException(compiled)) {
            JSValue exc = JS_GetException(ctx);
            const char *es = JS_ToCString(ctx, exc);
            rep.parseErrors.insert(path + ": " + (es ? es : "compile/deserialize failed"));
            if (es) JS_FreeCString(ctx, es);
            JS_FreeValue(ctx, exc);
            continue;
        }

        rep.jsModuleCount++;
        JSValue meta = JS_InspectBytecodeMetadata(ctx, compiled);
        if (JS_IsObject(meta)) {
            JSValue v1Val = JS_GetPropertyStr(ctx, meta, "isBcVersion1");
            if (JS_ToBool(ctx, v1Val) > 0) rep.bcV1FileCount++;
            JS_FreeValue(ctx, v1Val);

            rep.totalFunctions += static_cast<int>(jsGetInt64(ctx, meta, "functionCount"));
            rep.totalBytecodeBytes += jsGetInt64(ctx, meta, "totalBytecodeBytes");

            JSValue reqArr = JS_GetPropertyStr(ctx, meta, "reqModules");
            if (JS_IsArray(ctx, reqArr)) {
                uint32_t rlen = 0;
                JSValue lv = JS_GetPropertyStr(ctx, reqArr, "length");
                JS_ToUint32(ctx, &rlen, lv);
                JS_FreeValue(ctx, lv);
                for (uint32_t i = 0; i < rlen; ++i) {
                    JSValue mv = JS_GetPropertyUint32(ctx, reqArr, i);
                    const char *ms = JS_ToCString(ctx, mv);
                    if (ms && ms[0] && ms[0] != '.' && ms[0] != '/') {
                        std::string mod(ms);
                        // Check if it resolves to an internal relative file inside package
                        if (!vmap.files.count(mod) &&
                            !vmap.files.count(mod + ".js") &&
                            !vmap.files.count(mod + ".js.bin")) {
                            if (bundledPluginNames.count(mod)) {
                                rep.usedBundledMods.insert(mod);
                            } else if (implementedCModules().count(mod) || startsWith(mod, "@openfalcon/")) {
                                rep.usedImplementedMods.insert(mod);
                            } else if (stubbedCModules().count(mod)) {
                                rep.usedStubbedMods.insert(mod);
                            } else {
                                rep.missingExternalMods.insert(mod);
                            }
                        }
                    }
                    if (ms) JS_FreeCString(ctx, ms);
                    JS_FreeValue(ctx, mv);
                }
            }
            JS_FreeValue(ctx, reqArr);

            JSValue cmObj = JS_GetPropertyStr(ctx, meta, "calledMethods");
            collectMapKeysAndCounts(ctx, cmObj, rep.topCalledMethods);
            JS_FreeValue(ctx, cmObj);

            JSValue wpObj = JS_GetPropertyStr(ctx, meta, "writtenProps");
            collectMapKeysAndCounts(ctx, wpObj, writtenProps);
            JS_FreeValue(ctx, wpObj);

            JSValue slObj = JS_GetPropertyStr(ctx, meta, "stringLiterals");
            collectMapKeysAndCounts(ctx, slObj, strLiterals);
            JS_FreeValue(ctx, slObj);

            // Undeclared global detection on ES modules
            JSValue isModV = JS_GetPropertyStr(ctx, meta, "isModule");
            const bool isEsMod = (JS_ToBool(ctx, isModV) > 0);
            JS_FreeValue(ctx, isModV);
            if (isEsMod) {
                std::map<std::string, int> readGlobs, writtenGlobs;
                JSValue rg = JS_GetPropertyStr(ctx, meta, "readGlobalVars");
                JSValue wg = JS_GetPropertyStr(ctx, meta, "writtenGlobalVars");
                collectMapKeysAndCounts(ctx, rg, readGlobs);
                collectMapKeysAndCounts(ctx, wg, writtenGlobs);
                JS_FreeValue(ctx, rg);
                JS_FreeValue(ctx, wg);
                for (const auto &gkv : readGlobs) {
                    if (!writtenGlobs.count(gkv.first) &&
                        !knownStandardAndRuntimeGlobals().count(gkv.first)) {
                        rep.undeclaredGlobals.insert(path + ": " + gkv.first);
                    }
                }
            }

            // Check $falcon.* member APIs
            std::map<std::string, int> falconMems;
            JSValue fm = JS_GetPropertyStr(ctx, meta, "falconMembers");
            collectMapKeysAndCounts(ctx, fm, falconMems);
            JS_FreeValue(ctx, fm);
            for (const auto &fkv : falconMems) {
                if (!supportedFalconMembers().count(fkv.first)) {
                    rep.unimplementedFalconApis.insert("$falcon." + fkv.first + " (in " + path + ")");
                }
            }

            // Check dynamic require()/weex.requireModule() targets
            std::map<std::string, int> dynReqs;
            JSValue dr = JS_GetPropertyStr(ctx, meta, "dynamicRequires");
            collectMapKeysAndCounts(ctx, dr, dynReqs);
            JS_FreeValue(ctx, dr);
            for (const auto &dkv : dynReqs) {
                const std::string &mod = dkv.first;
                if (mod.empty() || mod[0] == '.' || mod[0] == '/' ||
                    endsWith(mod, ".png") || endsWith(mod, ".jpg") || endsWith(mod, ".gif")) {
                    continue;
                }
                if (bundledPluginNames.count(mod)) {
                    rep.usedBundledMods.insert(mod);
                } else if (implementedCModules().count(mod) || mod == "dom" || mod == "modal" ||
                           startsWith(mod, "@openfalcon/")) {
                    rep.usedImplementedMods.insert(mod);
                } else if (stubbedCModules().count(mod)) {
                    rep.usedStubbedMods.insert(mod);
                } else if (!vmap.files.count(mod) && !vmap.files.count(mod + ".js") &&
                           !vmap.files.count(mod + ".js.bin")) {
                    rep.missingExternalMods.insert(mod);
                }
            }

            // Check VNode tags
            std::map<std::string, int> vtags;
            JSValue vt = JS_GetPropertyStr(ctx, meta, "vnodeTags");
            collectMapKeysAndCounts(ctx, vt, vtags);
            JS_FreeValue(ctx, vt);
            for (const auto &tkv : vtags) {
                if (unimplementedKnownTags().count(tkv.first)) {
                    rep.unimplementedDomTags.insert("<" + tkv.first + ">");
                }
            }

            // Scan full strings, joined string arrays, and base64-decoded payloads for runtime hazards
            std::vector<std::string> allStrings;
            JSValue fsArr = JS_GetPropertyStr(ctx, meta, "fullStrings");
            JSValue jsArr = JS_GetPropertyStr(ctx, meta, "joinedStrings");
            collectStrArray(ctx, fsArr, allStrings);
            collectStrArray(ctx, jsArr, allStrings);
            JS_FreeValue(ctx, fsArr);
            JS_FreeValue(ctx, jsArr);
            for (const std::string &s : allStrings) {
                scanTextBlobForHazards(path, s, rep.securityHazards);
                if (looksBase64Blob(s)) {
                    std::string dec = stdBase64DecodeAscii(s);
                    if (!dec.empty()) {
                        scanTextBlobForHazards(path + " [base64]", dec, rep.securityHazards);
                    }
                }
            }
        }
        JS_FreeValue(ctx, meta);
        JS_FreeValue(ctx, compiled);
    }

    for (const auto &kv : writtenProps) {
        if (knownUnsupportedCssProps().count(kv.first)) {
            rep.unsupportedCssProps.insert(kv.first);
        }
    }
    for (const auto &kv : strLiterals) {
        if (unimplementedKnownTags().count(kv.first)) {
            rep.unimplementedDomTags.insert("<" + kv.first + ">");
        }
        if (knownUnsupportedCssProps().count(kv.first)) {
            rep.unsupportedCssProps.insert(kv.first);
        }
    }

    return rep;
}

void discoverTargets(const std::string &path, std::vector<std::pair<std::string, bool>> &outTargets) {
    struct stat st{};
    if (stat(path.c_str(), &st) != 0) return;
    if (S_ISREG(st.st_mode)) {
        if (endsWith(path, ".amr") || endsWith(path, ".zip") ||
            endsWith(path, ".js.bin") || endsWith(path, ".js") ||
            endsWith(path, ".so")) {
            outTargets.emplace_back(path, endsWith(path, ".amr") || endsWith(path, ".zip"));
        }
        return;
    }
    if (!S_ISDIR(st.st_mode)) return;

    // Check if this directory itself is an unpacked MiniApp directory (or bare libs/ native plugin dir)
    struct stat mfSt{};
    if (stat((path + "/manifest.json").c_str(), &mfSt) == 0 ||
        stat((path + "/app.js.bin").c_str(), &mfSt) == 0 ||
        stat((path + "/b/manifest.json").c_str(), &mfSt) == 0 ||
        stat((path + "/a/manifest.json").c_str(), &mfSt) == 0 ||
        (stat((path + "/libs").c_str(), &mfSt) == 0 && S_ISDIR(mfSt.st_mode))) {
        outTargets.emplace_back(path, false);
        return;
    }

    DIR *d = opendir(path.c_str());
    if (!d) return;
    std::vector<std::string> children;
    struct dirent *ent;
    while ((ent = readdir(d)) != nullptr) {
        if (std::strcmp(ent->d_name, ".") == 0 || std::strcmp(ent->d_name, "..") == 0) continue;
        children.emplace_back(ent->d_name);
    }
    closedir(d);
    std::sort(children.begin(), children.end());
    for (const auto &ch : children) {
        discoverTargets(path + "/" + ch, outTargets);
    }
}

int dummyScanCModuleInit(JSContext *, JSModuleDef *) {
    return 0;
}

JSModuleDef *dummyScanModuleLoader(JSContext *ctx, const char *module_name, void *) {
    return JS_NewCModule(ctx, module_name ? module_name : "stub", dummyScanCModuleInit);
}

void printUsage() {
    std::fprintf(stderr,
        "Usage: amr_compat_scan [options] <pkg.amr | app_dir | folder_of_amrs | file.js.bin> ...\n"
        "Options:\n"
        "  --json                   Output structured JSON compatibility report\n"
        "  --disasm <file.js.bin>   Disassemble a .js.bin (BC_VERSION=1/5) or .js file offline and exit\n"
        "  --decompile <file|dir>   Decompile .js.bin (or matching functions across a package dir) to pseudo-JS\n"
        "  --filter <substr>        Only decompile functions matching <substr> (with --decompile)\n"
        "  --no-recursive           Only decompile top-level module/function (with --decompile)\n"
        "  --strings <file.js.bin>  Dump module exports/imports, literals, and decoded obfuscator string tables\n"
        "  --exports-dir <dir>      Additional OpenFalcon build dir (e.g. build/r3-stock, build/p5-stock)\n"
        "                           to verify 32-bit/64-bit ELF native plugin symbols against\n"
        "  --verify-stock-abi <dir> Compare OpenFalcon .so OBJECT sizes, _ZTV* vtable slots, and\n"
        "                           libjsapi_export*.so UND symbols against pulled stock syslibs dir\n");
}

std::string obfBase64Decode(const std::string &in) {
    static const char kAlpha[] = "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789+/=";
    int bc = 0;
    int bs = 0;
    std::string raw;
    for (unsigned char ch : in) {
        const char *p = std::strchr(kAlpha, static_cast<char>(ch));
        if (!p) continue;
        int idx = static_cast<int>(p - kAlpha);
        bs = (bc % 4) ? (bs * 64 + idx) : idx;
        ++bc;
        if ((bc - 1) % 4) {
            unsigned int byteVal = 255u & (static_cast<unsigned int>(bs) >> ((-2 * bc) & 6));
            raw.push_back(static_cast<char>(byteVal));
        }
    }
    // URI percent-decode UTF-8 bytes
    std::string decoded;
    decoded.reserve(raw.size());
    for (unsigned char c : raw) {
        decoded.push_back(static_cast<char>(c));
    }
    return decoded;
}

std::vector<std::string> splitLines(const std::string &txt) {
    std::vector<std::string> lines;
    size_t pos = 0;
    while (pos <= txt.size()) {
        size_t nl = txt.find('\n', pos);
        if (nl == std::string::npos) {
            lines.push_back(txt.substr(pos));
            break;
        }
        lines.push_back(txt.substr(pos, nl - pos));
        pos = nl + 1;
        if (pos == txt.size()) break;
    }
    return lines;
}

bool parseTrailingInt(const std::string &line, const char *opPrefix, long long &outVal) {
    size_t p = line.find(opPrefix);
    if (p == std::string::npos) return false;
    p += std::strlen(opPrefix);
    while (p < line.size() && line[p] == ' ') ++p;
    if (p >= line.size()) return false;
    char *endp = nullptr;
    long long v = std::strtoll(line.c_str() + p, &endp, 10);
    if (endp == line.c_str() + p) return false;
    outVal = v;
    return true;
}

struct DisasmFuncBlock {
    std::string header;
    std::string name;
    std::vector<std::string> lines;
};

struct ObfDecodedTable {
    std::string funcName;
    int baseOffset = 0;
    long long targetChecksum = 0;
    size_t rotations = 0;
    std::vector<std::string> strings;
};

bool tryEvaluateRotationChecksum(const std::vector<std::string> &loopLines,
                                 const std::vector<std::string> &table,
                                 int baseOffset,
                                 double &outSum) {
    std::vector<double> stk;
    std::string pendingConstInt;
    size_t i = 0;
    auto popVal = [&]() -> double {
        if (stk.empty()) return 0.0;
        double v = stk.back();
        stk.pop_back();
        return v;
    };
    while (i < loopLines.size()) {
        const std::string &ln = loopLines[i];
        if (ln.find("strict_eq") != std::string::npos) break;

        long long iv = 0;
        if (parseTrailingInt(ln, "push_i8", iv) || parseTrailingInt(ln, "push_i16", iv)) {
            if (i + 1 < loopLines.size() && loopLines[i + 1].find("call1 1") != std::string::npos) {
                long long idx = iv - baseOffset;
                if (idx >= 0 && static_cast<size_t>(idx) < table.size()) {
                    const std::string &s = table[static_cast<size_t>(idx)];
                    char *ep = nullptr;
                    long parsed = std::strtol(s.c_str(), &ep, 10);
                    if (ep != s.c_str()) {
                        stk.push_back(static_cast<double>(parsed));
                    } else {
                        return false;
                    }
                } else {
                    return false;
                }
                i += 2;
                // Skip trailing call1 1 (from parseInt(v(idx)))
                if (i < loopLines.size() && loopLines[i].find("call1 1") != std::string::npos) {
                    ++i;
                }
                continue;
            }
            stk.push_back(static_cast<double>(iv));
            ++i;
            continue;
        }
        if (ln.find("push_1 1") != std::string::npos) { stk.push_back(1.0); ++i; continue; }
        if (ln.find("push_2 2") != std::string::npos) { stk.push_back(2.0); ++i; continue; }
        if (ln.find("push_3 3") != std::string::npos) { stk.push_back(3.0); ++i; continue; }
        if (ln.find("push_4 4") != std::string::npos) { stk.push_back(4.0); ++i; continue; }
        if (ln.find("push_5 5") != std::string::npos) { stk.push_back(5.0); ++i; continue; }
        if (ln.find("push_6 6") != std::string::npos) { stk.push_back(6.0); ++i; continue; }
        if (ln.find("push_7 7") != std::string::npos) { stk.push_back(7.0); ++i; continue; }
        if (ln.find("neg") != std::string::npos && endsWith(ln, "neg")) {
            if (!stk.empty()) stk.back() = -stk.back();
            ++i;
            continue;
        }
        if (endsWith(ln, " div")) {
            double b = popVal(), a = popVal();
            if (b == 0.0) return false;
            stk.push_back(a / b);
            ++i;
            continue;
        }
        if (endsWith(ln, " mul")) {
            double b = popVal(), a = popVal();
            stk.push_back(a * b);
            ++i;
            continue;
        }
        if (endsWith(ln, " add")) {
            double b = popVal(), a = popVal();
            stk.push_back(a + b);
            ++i;
            continue;
        }
        if (endsWith(ln, " sub")) {
            double b = popVal(), a = popVal();
            stk.push_back(a - b);
            ++i;
            continue;
        }
        ++i;
    }
    if (stk.empty()) return false;
    outSum = stk.back();
    return true;
}

void extractObfuscatorTables(const std::string &disasmText,
                             std::vector<ObfDecodedTable> &outTables,
                             std::map<int, std::string> &outGlobalIndexMap) {
    outTables.clear();
    outGlobalIndexMap.clear();
    std::vector<std::string> lines = splitLines(disasmText);

    std::vector<DisasmFuncBlock> blocks;
    DisasmFuncBlock cur;
    for (const std::string &ln : lines) {
        if (ln.find(": function ") != std::string::npos) {
            if (!cur.lines.empty() || !cur.header.empty()) {
                blocks.push_back(std::move(cur));
                cur = DisasmFuncBlock{};
            }
            cur.header = ln;
            size_t fp = ln.find(": function ");
            size_t ns = fp + 11;
            size_t ne = ln.find(' ', ns);
            cur.name = (ne == std::string::npos) ? ln.substr(ns) : ln.substr(ns, ne - ns);
        }
        cur.lines.push_back(ln);
    }
    if (!cur.lines.empty() || !cur.header.empty()) {
        blocks.push_back(std::move(cur));
    }

    auto isObfAlphabetBlock = [](const DisasmFuncBlock &b) -> bool {
        for (const auto &l : b.lines) {
            if (l.find("push_atom_value abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789+/=") != std::string::npos) {
                return true;
            }
        }
        return false;
    };

    // Map string-array functions (blocks with >= 8 push_atom_value strings + array_from + tail_call 0)
    struct RawTableInfo {
        std::string name;
        std::vector<std::string> raw;
    };
    std::vector<RawTableInfo> rawTables;
    for (const auto &b : blocks) {
        if (b.name == "<null>" || b.name == "<eval>") continue;
        bool hasTail = false;
        std::vector<std::string> atoms;
        for (const auto &l : b.lines) {
            size_t ap = l.find("push_atom_value ");
            if (ap != std::string::npos) {
                std::string s = l.substr(ap + 16);
                if (!s.empty()) atoms.push_back(std::move(s));
            }
            if (l.find("tail_call 0") != std::string::npos) hasTail = true;
        }
        if (hasTail && atoms.size() >= 8) {
            rawTables.push_back({b.name, std::move(atoms)});
        }
    }

    // Collect candidate checksum targets from push_i32 <TARGET> + call2 2
    std::vector<long long> checksumTargets;
    for (size_t i = 0; i + 1 < lines.size(); ++i) {
        long long t = 0;
        if (parseTrailingInt(lines[i], "push_i32", t) &&
            lines[i + 1].find("call2 2") != std::string::npos) {
            checksumTargets.push_back(t);
        }
    }

    // Find decoder functions (whose next block is nested cpool[0] with obfuscator base64 alphabet)
    for (size_t bi = 0; bi + 1 < blocks.size(); ++bi) {
        if (!isObfAlphabetBlock(blocks[bi + 1])) continue;
        const DisasmFuncBlock &decBlk = blocks[bi];

        int baseOffset = -1;
        for (size_t li = 0; li + 1 < decBlk.lines.size(); ++li) {
            long long iv = 0;
            if ((parseTrailingInt(decBlk.lines[li], "push_i16", iv) ||
                 parseTrailingInt(decBlk.lines[li], "push_i8", iv)) &&
                endsWith(decBlk.lines[li + 1], " sub")) {
                baseOffset = static_cast<int>(iv);
                break;
            }
        }
        if (baseOffset < 0) continue;

        // Find referenced string array name in decBlk's closures
        std::string targetArrayName;
        for (const auto &l : decBlk.lines) {
            if (l.find("closures:") != std::string::npos) {
                for (const auto &rt : rawTables) {
                    if (l.find("=" + rt.name + "(") != std::string::npos) {
                        targetArrayName = rt.name;
                        break;
                    }
                }
            }
        }
        if (targetArrayName.empty()) continue;

        const RawTableInfo *chosenRaw = nullptr;
        for (const auto &rt : rawTables) {
            if (rt.name == targetArrayName) {
                chosenRaw = &rt;
                break;
            }
        }
        if (!chosenRaw) continue;

        // Decode raw base64 entries first
        std::vector<std::string> decodedArr;
        decodedArr.reserve(chosenRaw->raw.size());
        for (const auto &s : chosenRaw->raw) {
            decodedArr.push_back(obfBase64Decode(s));
        }

        // Find matching rotation IIFE block (calls decBlk.name or references closure)
        size_t matchedRotations = 0;
        long long matchedTarget = 0;
        for (const auto &rotBlk : blocks) {
            if (rotBlk.lines.size() < 15) continue;
            bool hasCatch = false;
            bool hasParseInt = false;
            bool mentionsDec = false;
            for (const auto &l : rotBlk.lines) {
                if (l.find("catch ->") != std::string::npos) hasCatch = true;
                if (l.find("get_var parseInt") != std::string::npos) hasParseInt = true;
                if (l.find("closures:") != std::string::npos &&
                    l.find("=" + decBlk.name + "(") != std::string::npos) {
                    mentionsDec = true;
                }
            }
            if (!hasCatch || !hasParseInt || !mentionsDec) continue;

            // Extract catch-block arithmetic slice
            std::vector<std::string> loopLines;
            bool inLoop = false;
            for (const auto &l : rotBlk.lines) {
                if (l.find("catch ->") != std::string::npos) {
                    inLoop = true;
                    continue;
                }
                if (inLoop) {
                    loopLines.push_back(l);
                    if (l.find("strict_eq") != std::string::npos) break;
                }
            }

            std::vector<std::string> testArr = decodedArr;
            bool found = false;
            for (size_t rot = 0; rot < testArr.size(); ++rot) {
                double sumVal = 0.0;
                if (tryEvaluateRotationChecksum(loopLines, testArr, baseOffset, sumVal)) {
                    for (long long tgt : checksumTargets) {
                        if (std::abs(sumVal - static_cast<double>(tgt)) < 0.5) {
                            decodedArr = std::move(testArr);
                            matchedRotations = rot;
                            matchedTarget = tgt;
                            found = true;
                            break;
                        }
                    }
                    if (found) break;
                }
                if (!testArr.empty()) {
                    std::string first = std::move(testArr.front());
                    testArr.erase(testArr.begin());
                    testArr.push_back(std::move(first));
                }
            }
            if (found) break;
        }

        ObfDecodedTable tbl;
        tbl.funcName = decBlk.name;
        tbl.baseOffset = baseOffset;
        tbl.targetChecksum = matchedTarget;
        tbl.rotations = matchedRotations;
        tbl.strings = std::move(decodedArr);
        for (size_t k = 0; k < tbl.strings.size(); ++k) {
            int encodedIdx = baseOffset + static_cast<int>(k);
            if (outGlobalIndexMap.find(encodedIdx) == outGlobalIndexMap.end()) {
                outGlobalIndexMap[encodedIdx] = tbl.strings[k];
            }
        }
        outTables.push_back(std::move(tbl));
    }
}

void printModuleMetadataHeader(JSContext *ctx, JSValueConst obj) {
    JSValue meta = JS_InspectBytecodeMetadata(ctx, obj);
    if (!JS_IsObject(meta)) {
        JS_FreeValue(ctx, meta);
        return;
    }
    std::printf("=== Module Metadata ===\n");
    JSValue mn = JS_GetPropertyStr(ctx, meta, "moduleName");
    if (JS_IsString(mn)) {
        const char *s = JS_ToCString(ctx, mn);
        if (s && s[0]) std::printf("  moduleName: %s\n", s);
        if (s) JS_FreeCString(ctx, s);
    }
    JS_FreeValue(ctx, mn);

    auto printStrArray = [&](const char *prop, const char *label) {
        JSValue arr = JS_GetPropertyStr(ctx, meta, prop);
        if (JS_IsArray(ctx, arr)) {
            uint32_t len = 0;
            JSValue lv = JS_GetPropertyStr(ctx, arr, "length");
            JS_ToUint32(ctx, &len, lv);
            JS_FreeValue(ctx, lv);
            if (len > 0) {
                std::printf("  %s (%u):", label, len);
                for (uint32_t i = 0; i < len; ++i) {
                    JSValue v = JS_GetPropertyUint32(ctx, arr, i);
                    const char *s = JS_ToCString(ctx, v);
                    if (s) {
                        std::printf(" %s", s);
                        JS_FreeCString(ctx, s);
                    }
                    JS_FreeValue(ctx, v);
                }
                std::printf("\n");
            }
        }
        JS_FreeValue(ctx, arr);
    };
    printStrArray("reqModules", "reqModules");
    printStrArray("exports", "exports");

    JSValue impArr = JS_GetPropertyStr(ctx, meta, "imports");
    if (JS_IsArray(ctx, impArr)) {
        uint32_t ilen = 0;
        JSValue lv = JS_GetPropertyStr(ctx, impArr, "length");
        JS_ToUint32(ctx, &ilen, lv);
        JS_FreeValue(ctx, lv);
        if (ilen > 0) {
            std::printf("  imports (%u):\n", ilen);
            for (uint32_t i = 0; i < ilen; ++i) {
                JSValue it = JS_GetPropertyUint32(ctx, impArr, i);
                JSValue mv = JS_GetPropertyStr(ctx, it, "module");
                JSValue nv = JS_GetPropertyStr(ctx, it, "name");
                const char *ms = JS_IsString(mv) ? JS_ToCString(ctx, mv) : nullptr;
                const char *ns = JS_IsString(nv) ? JS_ToCString(ctx, nv) : nullptr;
                std::printf("    - %s from \"%s\"\n", ns ? ns : "*", ms ? ms : "");
                if (ms) JS_FreeCString(ctx, ms);
                if (ns) JS_FreeCString(ctx, ns);
                JS_FreeValue(ctx, mv);
                JS_FreeValue(ctx, nv);
                JS_FreeValue(ctx, it);
            }
        }
    }
    JS_FreeValue(ctx, impArr);
    JS_FreeValue(ctx, meta);
}

} // namespace

int main(int argc, char **argv) {
    bool jsonMode = false;
    std::string disasmFile;
    std::string decompileTarget;
    std::string decompileFilter;
    bool decompileRecursive = true;
    std::string stringsFile;
    std::string verifyStockAbiDir;
    std::vector<std::string> exportDirs = {executableDir()};
    std::vector<std::string> inputPaths;

    for (int i = 1; i < argc; ++i) {
        std::string a = argv[i];
        if (a == "-h" || a == "--help") {
            printUsage();
            return 0;
        } else if (a == "--json") {
            jsonMode = true;
        } else if (a == "--disasm" && i + 1 < argc) {
            disasmFile = argv[++i];
        } else if (a == "--decompile" && i + 1 < argc) {
            decompileTarget = argv[++i];
        } else if (a == "--filter" && i + 1 < argc) {
            decompileFilter = argv[++i];
        } else if (a == "--no-recursive") {
            decompileRecursive = false;
        } else if (a == "--strings" && i + 1 < argc) {
            stringsFile = argv[++i];
        } else if (a == "--exports-dir" && i + 1 < argc) {
            exportDirs.emplace_back(argv[++i]);
        } else if (a == "--verify-stock-abi" && i + 1 < argc) {
            verifyStockAbiDir = argv[++i];
        } else {
            inputPaths.push_back(a);
        }
    }

    JSRuntime *rt = JS_NewRuntime();
    if (rt) {
        JS_SetModuleLoaderFunc(rt, nullptr, dummyScanModuleLoader, nullptr);
    }
    JSContext *ctx = rt ? JS_NewContext(rt) : nullptr;
    if (!ctx) {
        std::fprintf(stderr, "Failed to initialize QuickJS context\n");
        return 1;
    }

    if (!decompileTarget.empty()) {
        std::vector<std::pair<std::string, std::vector<uint8_t>>> bcFiles;
        struct stat st{};
        if (stat(decompileTarget.c_str(), &st) == 0 && S_ISREG(st.st_mode)) {
            std::vector<uint8_t> buf;
            if (!readBinaryFile(decompileTarget, buf) || buf.empty()) {
                std::fprintf(stderr, "Cannot read file: %s\n", decompileTarget.c_str());
                JS_FreeContext(ctx);
                JS_FreeRuntime(rt);
                return 1;
            }
            bcFiles.emplace_back(decompileTarget, std::move(buf));
        } else if (stat(decompileTarget.c_str(), &st) == 0 && S_ISDIR(st.st_mode)) {
            VirtualFileMap vmap;
            collectDirFilesRec(decompileTarget, "", vmap);
            for (auto &kv : vmap.files) {
                if (endsWith(kv.first, ".js.bin") ||
                    (endsWith(kv.first, ".js") && !vmap.files.count(kv.first + ".bin"))) {
                    bcFiles.emplace_back(kv.first, std::move(kv.second));
                }
            }
        } else {
            std::fprintf(stderr, "Target not found: %s\n", decompileTarget.c_str());
            JS_FreeContext(ctx);
            JS_FreeRuntime(rt);
            return 1;
        }

        const char *fltPtr = decompileFilter.empty() ? nullptr : decompileFilter.c_str();
        int printed = 0;
        for (const auto &bf : bcFiles) {
            bool isBc = endsWith(bf.first, ".bin") || bf.second[0] == 0x01 || bf.second[0] == 0x81 || bf.second[0] == 0x0c;
            JSValue obj = JS_UNDEFINED;
            if (isBc) {
                obj = JS_ReadObject(ctx, bf.second.data(), bf.second.size(), JS_READ_OBJ_BYTECODE);
            } else {
                std::vector<char> src(bf.second.begin(), bf.second.end());
                src.push_back('\0');
                obj = JS_Eval(ctx, src.data(), bf.second.size(), bf.first.c_str(),
                              JS_EVAL_TYPE_MODULE | JS_EVAL_FLAG_COMPILE_ONLY);
            }
            if (JS_IsException(obj)) {
                JS_FreeValue(ctx, JS_GetException(ctx));
                continue;
            }
            JSValue txt = JS_DecompileFunctionBytecodeToString(ctx, obj, decompileRecursive ? 1 : 0, fltPtr);
            const char *cs = JS_ToCString(ctx, txt);
            if (cs && cs[0]) {
                bool hasBody = !fltPtr || (std::strstr(cs, "function") != nullptr);
                if (hasBody) {
                    if (bcFiles.size() > 1) {
                        std::printf("================ %s ================\n", bf.first.c_str());
                    }
                    std::fwrite(cs, 1, std::strlen(cs), stdout);
                    ++printed;
                }
            }
            if (cs) JS_FreeCString(ctx, cs);
            JS_FreeValue(ctx, txt);
            JS_FreeValue(ctx, obj);
        }
        if (printed == 0 && fltPtr) {
            std::printf("// No functions matching filter \"%s\" found across %zu module(s).\n",
                        fltPtr, bcFiles.size());
        }
        JS_FreeContext(ctx);
        JS_FreeRuntime(rt);
        return 0;
    }

    std::string inspectBcFile = !disasmFile.empty() ? disasmFile : stringsFile;
    if (!inspectBcFile.empty()) {
        const bool stringsOnly = disasmFile.empty();
        std::vector<uint8_t> buf;
        if (!readBinaryFile(inspectBcFile, buf) || buf.empty()) {
            std::fprintf(stderr, "Cannot read file: %s\n", inspectBcFile.c_str());
            JS_FreeContext(ctx);
            JS_FreeRuntime(rt);
            return 1;
        }
        bool isBc = endsWith(inspectBcFile, ".bin") || buf[0] == 0x01 || buf[0] == 0x81 || buf[0] == 0x0c;
        JSValue obj = JS_UNDEFINED;
        if (isBc) {
            obj = JS_ReadObject(ctx, buf.data(), buf.size(), JS_READ_OBJ_BYTECODE);
        } else {
            std::vector<char> src(buf.begin(), buf.end());
            src.push_back('\0');
            obj = JS_Eval(ctx, src.data(), buf.size(), inspectBcFile.c_str(),
                          JS_EVAL_TYPE_MODULE | JS_EVAL_FLAG_COMPILE_ONLY);
        }
        if (JS_IsException(obj)) {
            JSValue exc = JS_GetException(ctx);
            const char *es = JS_ToCString(ctx, exc);
            std::fprintf(stderr, "Failed loading %s: %s\n", inspectBcFile.c_str(), es ? es : "?");
            if (es) JS_FreeCString(ctx, es);
            JS_FreeValue(ctx, exc);
            JS_FreeContext(ctx);
            JS_FreeRuntime(rt);
            return 1;
        }

        printModuleMetadataHeader(ctx, obj);

        JSValue txt = JS_DumpFunctionBytecodeToString(ctx, obj, /*recursive=*/1);
        const char *cs = JS_ToCString(ctx, txt);
        std::string rawDisasm = cs ? cs : "";
        if (cs) JS_FreeCString(ctx, cs);
        JS_FreeValue(ctx, txt);

        std::vector<ObfDecodedTable> tables;
        std::map<int, std::string> indexMap;
        extractObfuscatorTables(rawDisasm, tables, indexMap);

        if (!tables.empty()) {
            std::printf("=== Decoded Obfuscator String Tables (%zu) ===\n", tables.size());
            for (const auto &t : tables) {
                std::printf("  decoder=%s base=%d rotations=%zu target=%lld entries=%zu\n",
                            t.funcName.c_str(), t.baseOffset, t.rotations,
                            t.targetChecksum, t.strings.size());
                for (size_t k = 0; k < t.strings.size(); ++k) {
                    std::printf("    [%d] (arr[%zu]) = \"%s\"\n",
                                t.baseOffset + static_cast<int>(k), k, jsonEsc(t.strings[k]).c_str());
                }
            }
        }

        if (stringsOnly) {
            JSValue meta = JS_InspectBytecodeMetadata(ctx, obj);
            JSValue slObj = JS_IsObject(meta) ? JS_GetPropertyStr(ctx, meta, "stringLiterals") : JS_UNDEFINED;
            std::map<std::string, int> lits;
            collectMapKeysAndCounts(ctx, slObj, lits);
            JS_FreeValue(ctx, slObj);
            JS_FreeValue(ctx, meta);
            if (!lits.empty()) {
                std::printf("=== Raw String Literals (%zu) ===\n", lits.size());
                for (const auto &kv : lits) {
                    std::printf("  [%d] \"%s\"\n", kv.second, jsonEsc(kv.first).c_str());
                }
            }
        } else {
            std::printf("=== Disassembly ===\n");
            if (indexMap.empty()) {
                std::fwrite(rawDisasm.data(), 1, rawDisasm.size(), stdout);
            } else {
                std::vector<std::string> dlines = splitLines(rawDisasm);
                for (size_t i = 0; i < dlines.size(); ++i) {
                    long long iv = 0;
                    if (i + 1 < dlines.size() &&
                        (parseTrailingInt(dlines[i], "push_i16", iv) || parseTrailingInt(dlines[i], "push_i8", iv)) &&
                        dlines[i + 1].find("call1 1") != std::string::npos) {
                        auto it = indexMap.find(static_cast<int>(iv));
                        if (it != indexMap.end()) {
                            std::printf("%s   ; [deobf] \"%s\"\n",
                                        dlines[i].c_str(), jsonEsc(it->second).c_str());
                            continue;
                        }
                    }
                    std::printf("%s\n", dlines[i].c_str());
                }
            }
        }
        JS_FreeValue(ctx, obj);
        JS_FreeContext(ctx);
        JS_FreeRuntime(rt);
        return 0;
    }

    HostExportSets hostExports;
    for (const auto &ed : exportDirs) {
        loadHostExportsFromDir(ed, hostExports);
    }

    if (!verifyStockAbiDir.empty()) {
        std::string targetExportsDir = exportDirs.back();
        StockAbiCheckResult abi = runVerifyStockAbi(verifyStockAbiDir, targetExportsDir, hostExports);
        if (jsonMode) {
            auto emitVec = [](const std::vector<std::string> &v) -> std::string {
                std::string o = "[";
                for (size_t i = 0; i < v.size(); ++i) {
                    if (i > 0) o += ",";
                    o += "\"" + jsonEsc(v[i]) + "\"";
                }
                o += "]";
                return o;
            };
            std::printf("{\"passed\":%s,\"stockDir\":\"%s\",\"exportsDir\":\"%s\","
                        "\"checkedLibs\":%d,\"comparedObjects\":%d,\"comparedVtables\":%d,"
                        "\"checkedExportLibs\":%d,\"sizeMismatches\":%s,"
                        "\"vtableSlotMismatches\":%s,\"missingExportSymbols\":%s}\n",
                        abi.passed() ? "true" : "false",
                        jsonEsc(verifyStockAbiDir).c_str(),
                        jsonEsc(targetExportsDir).c_str(),
                        abi.checkedLibs, abi.comparedObjects, abi.comparedVtables,
                        abi.checkedExportLibs,
                        emitVec(abi.sizeMismatches).c_str(),
                        emitVec(abi.vtableSlotMismatches).c_str(),
                        emitVec(abi.missingExportSymbols).c_str());
        } else {
            std::printf("=== OpenFalcon Stock Binary ABI Verification ===\n");
            std::printf("  Stock syslibs : %s\n", verifyStockAbiDir.c_str());
            std::printf("  OpenFalcon dir: %s\n", targetExportsDir.c_str());
            std::printf("  Checked libs  : %d (objects=%d, vtables=%d, export/plugin libs=%d)\n",
                        abi.checkedLibs, abi.comparedObjects, abi.comparedVtables, abi.checkedExportLibs);
            for (const auto &m : abi.sizeMismatches) {
                std::printf("  [SIZE MISMATCH] %s\n", m.c_str());
            }
            for (const auto &m : abi.vtableSlotMismatches) {
                std::printf("  [VTABLE MISMATCH] %s\n", m.c_str());
            }
            for (const auto &m : abi.missingExportSymbols) {
                std::printf("  [MISSING EXPORT] %s\n", m.c_str());
            }
            if (abi.passed()) {
                std::printf("  Result: PASS (0 ABI mismatches)\n");
            } else {
                std::printf("  Result: FAIL (sizes=%zu, vtables=%zu, missingExports=%zu)\n",
                            abi.sizeMismatches.size(),
                            abi.vtableSlotMismatches.size(),
                            abi.missingExportSymbols.size());
            }
        }
        JS_FreeContext(ctx);
        JS_FreeRuntime(rt);
        return abi.passed() ? 0 : 2;
    }

    if (inputPaths.empty()) {
        printUsage();
        JS_FreeContext(ctx);
        JS_FreeRuntime(rt);
        return 1;
    }

    std::vector<std::pair<std::string, bool>> targets;
    for (const auto &ip : inputPaths) {
        discoverTargets(ip, targets);
    }

    std::vector<PackageReport> reports;
    for (const auto &t : targets) {
        VirtualFileMap vmap;
        vmap.sourceLabel = t.first;
        if (t.second) {
            std::string err;
            if (!loadZipInMemory(t.first, vmap, err)) {
                PackageReport errRep;
                errRep.sourcePath = t.first;
                errRep.appId = baseNameOf(t.first);
                errRep.parseErrors.insert(err);
                reports.push_back(std::move(errRep));
                continue;
            }
        } else {
            struct stat st{};
            if (stat(t.first.c_str(), &st) == 0 && S_ISREG(st.st_mode)) {
                std::vector<uint8_t> buf;
                if (readBinaryFile(t.first, buf)) {
                    vmap.files[baseNameOf(t.first)] = std::move(buf);
                }
            } else {
                collectDirFilesRec(t.first, "", vmap);
            }
        }
        reports.push_back(analyzeVirtualPackage(ctx, vmap, hostExports));
    }

    // Aggregate ecosystem statistics across all scanned packages
    std::map<std::string, int> aggMissingMods;
    std::map<std::string, int> aggStubbedMods;
    std::map<std::string, int> aggUnimplTags;
    std::map<std::string, int> aggUnsupportedCss;
    std::map<std::string, int> aggUnresolvedSyms;

    for (const auto &r : reports) {
        for (const auto &s : r.missingExternalMods) aggMissingMods[s]++;
        for (const auto &s : r.usedStubbedMods) aggStubbedMods[s]++;
        for (const auto &s : r.unimplementedDomTags) aggUnimplTags[s]++;
        for (const auto &s : r.unsupportedCssProps) aggUnsupportedCss[s]++;
        for (const auto &s : r.unresolvedAbiSymbols) aggUnresolvedSyms[s]++;
    }

    if (jsonMode) {
        auto emitSet = [](const std::set<std::string> &s) -> std::string {
            std::string o = "[";
            bool first = true;
            for (const auto &v : s) {
                if (!first) o += ",";
                first = false;
                o += "\"" + jsonEsc(v) + "\"";
            }
            o += "]";
            return o;
        };
        auto emitFreqMap = [](const std::map<std::string, int> &m) -> std::string {
            std::string o = "{";
            bool first = true;
            for (const auto &kv : m) {
                if (!first) o += ",";
                first = false;
                o += "\"" + jsonEsc(kv.first) + "\":" + std::to_string(kv.second);
            }
            o += "}";
            return o;
        };

        std::string out = "{\"scannedPackages\":" + std::to_string(reports.size());
        out += ",\"hostExportsLoaded\":{\"lp64\":" + std::to_string(hostExports.exports64.size()) +
               ",\"ilp32\":" + std::to_string(hostExports.exports32.size()) + "}";
        out += ",\"aggregateGaps\":{";
        out += "\"missingModules\":" + emitFreqMap(aggMissingMods) + ",";
        out += "\"stubbedModulesUsed\":" + emitFreqMap(aggStubbedMods) + ",";
        out += "\"unimplementedDomTags\":" + emitFreqMap(aggUnimplTags) + ",";
        out += "\"unsupportedCssProps\":" + emitFreqMap(aggUnsupportedCss) + ",";
        out += "\"unresolvedAbiSymbols\":" + emitFreqMap(aggUnresolvedSyms) + "}";
        out += ",\"packages\":[";
        for (size_t i = 0; i < reports.size(); ++i) {
            if (i > 0) out += ",";
            const auto &r = reports[i];
            out += "{\"source\":\"" + jsonEsc(r.sourcePath) +
                   "\",\"appId\":\"" + jsonEsc(r.appId) +
                   "\",\"appName\":\"" + jsonEsc(r.appName) +
                   "\",\"version\":\"" + jsonEsc(r.version) +
                   "\",\"openfalconEntry\":\"" + jsonEsc(r.ofEntry) +
                   "\",\"jsModules\":" + std::to_string(r.jsModuleCount) +
                   ",\"bcVersion1Files\":" + std::to_string(r.bcV1FileCount) +
                   ",\"functions\":" + std::to_string(r.totalFunctions) +
                   ",\"bytecodeBytes\":" + std::to_string(r.totalBytecodeBytes) +
                   ",\"nativePlugins\":" + std::to_string(r.nativePlugins.size()) +
                   ",\"nativePluginSummaries\":" + emitSet(r.nativePluginSummaries) +
                   ",\"archWarnings\":" + emitSet(r.archWarnings) +
                   ",\"implementedModules\":" + emitSet(r.usedImplementedMods) +
                   ",\"bundledModules\":" + emitSet(r.usedBundledMods) +
                   ",\"stubbedModules\":" + emitSet(r.usedStubbedMods) +
                   ",\"missingModules\":" + emitSet(r.missingExternalMods) +
                   ",\"unimplementedDomTags\":" + emitSet(r.unimplementedDomTags) +
                   ",\"unsupportedCssProps\":" + emitSet(r.unsupportedCssProps) +
                   ",\"unimplementedFalconApis\":" + emitSet(r.unimplementedFalconApis) +
                   ",\"undeclaredGlobals\":" + emitSet(r.undeclaredGlobals) +
                   ",\"securityHazards\":" + emitSet(r.securityHazards) +
                   ",\"riskySystemLibs\":" + emitSet(r.riskySystemLibs) +
                   ",\"unresolvedAbiSymbols\":" + emitSet(r.unresolvedAbiSymbols) +
                   ",\"parseErrors\":" + emitSet(r.parseErrors) + "}";
        }
        out += "]}\n";
        std::fwrite(out.data(), 1, out.size(), stdout);
    } else {
        std::printf("=== OpenFalcon Static Compatibility Scan (%zu target(s), LP64 exports=%zu, ILP32 exports=%zu) ===\n",
                    reports.size(), hostExports.exports64.size(), hostExports.exports32.size());
        for (const auto &r : reports) {
            std::printf("\n[%s] %s%s (source: %s)\n",
                        r.appId.c_str(),
                        r.appName.empty() ? "" : (r.appName + " ").c_str(),
                        r.version.empty() ? "" : ("v" + r.version + " ").c_str(),
                        r.sourcePath.c_str());
            std::printf("  Modules: %d JS/bytecode (%d BC_VERSION=1), %d functions, %lld bytes bytecode, %zu ELF .so\n",
                        r.jsModuleCount, r.bcV1FileCount, r.totalFunctions,
                        static_cast<long long>(r.totalBytecodeBytes), r.nativePlugins.size());
            auto printSetLine = [](const char *label, const std::set<std::string> &s) {
                if (s.empty()) return;
                std::printf("  %s:", label);
                for (const auto &v : s) std::printf(" %s", v.c_str());
                std::printf("\n");
            };
            printSetLine("Supported C modules", r.usedImplementedMods);
            printSetLine("Bundled .so modules", r.usedBundledMods);
            printSetLine("Native ELF plugins", r.nativePluginSummaries);
            printSetLine("[ARCH] Platform ABI constraints", r.archWarnings);
            printSetLine("[WARN] Stub-only C modules", r.usedStubbedMods);
            printSetLine("[GAP]  Missing external modules", r.missingExternalMods);
            printSetLine("[GAP]  Unimplemented DOM tags", r.unimplementedDomTags);
            printSetLine("[WARN] Unsupported CSS props", r.unsupportedCssProps);
            printSetLine("[GAP]  Unimplemented $falcon APIs", r.unimplementedFalconApis);
            printSetLine("[BUG]  Undeclared globals (strict ES module)", r.undeclaredGlobals);
            printSetLine("[RISK] Runtime/bricking hazards", r.securityHazards);
            printSetLine("[WARN] Non-standard DT_NEEDED", r.riskySystemLibs);
            printSetLine("[GAP]  Unresolved JQuick/QJS ABI symbols", r.unresolvedAbiSymbols);
            printSetLine("[ERR]  Parse/Read errors", r.parseErrors);
        }

        if (reports.size() > 1 || !aggMissingMods.empty() || !aggStubbedMods.empty() ||
            !aggUnimplTags.empty() || !aggUnsupportedCss.empty() || !aggUnresolvedSyms.empty()) {
            std::printf("\n=== Ecosystem Gap Summary ===\n");
            auto printFreq = [](const char *title, const std::map<std::string, int> &m) {
                if (m.empty()) return;
                std::printf("  %s:\n", title);
                for (const auto &kv : m) {
                    std::printf("    - %-32s (%d pkg(s))\n", kv.first.c_str(), kv.second);
                }
            };
            printFreq("Missing External Modules", aggMissingMods);
            printFreq("Stub-Only Modules Referenced", aggStubbedMods);
            printFreq("Unimplemented DOM Tags", aggUnimplTags);
            printFreq("Unsupported CSS Properties", aggUnsupportedCss);
            printFreq("Unresolved Native ABI Symbols", aggUnresolvedSyms);
            if (aggMissingMods.empty() && aggStubbedMods.empty() && aggUnimplTags.empty() &&
                aggUnsupportedCss.empty() && aggUnresolvedSyms.empty()) {
                std::printf("  No missing modules, unimplemented tags, unsupported CSS, or unresolved ABI symbols detected.\n");
            }
        }
    }

    JS_FreeContext(ctx);
    JS_FreeRuntime(rt);
    return 0;
}
