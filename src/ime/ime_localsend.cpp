// SPDX-License-Identifier: MIT
#include "openfalcon/ime/ime_localsend.h"

#include <algorithm>
#include <arpa/inet.h>
#include <cctype>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <fcntl.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#ifndef MSG_NOSIGNAL
#define MSG_NOSIGNAL 0
#endif

namespace openfalcon {
namespace ime {

namespace {

constexpr size_t kMaxHeaderBytes = 16 * 1024;
constexpr size_t kMaxBodyBytes = 64 * 1024;
constexpr size_t kMaxTextBytes = 32 * 1024;
constexpr size_t kMaxClients = 16;
constexpr int64_t kPromptTimeoutMs = 60000;
constexpr int64_t kStagedUploadTimeoutMs = 15000;
constexpr int64_t kClientIdleTimeoutMs = 15000;
constexpr int64_t kAnnounceThrottleMs = 1200;
constexpr int64_t kHeartbeatIntervalMs = 6000;
constexpr int64_t kIfRefreshIntervalMs = 3000;

int64_t monotonicNowMs() {
    struct timespec ts{};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<int64_t>(ts.tv_sec) * 1000LL + ts.tv_nsec / 1000000LL;
}

void setFdNonBlockAndCloexec(int fd) {
    if (fd < 0) return;
    int fl = fcntl(fd, F_GETFL, 0);
    if (fl >= 0) {
        fcntl(fd, F_SETFL, fl | O_NONBLOCK);
    }
    int fdfl = fcntl(fd, F_GETFD, 0);
    if (fdfl >= 0) {
        fcntl(fd, F_SETFD, fdfl | FD_CLOEXEC);
    }
}

void ensureParentDir(const std::string &filePath) {
    size_t slash = filePath.rfind('/');
    if (slash == std::string::npos || slash == 0) return;
    std::string dir = filePath.substr(0, slash);
    std::string cur;
    size_t pos = 0;
    if (dir[0] == '/') {
        cur = "/";
        pos = 1;
    }
    while (pos <= dir.size()) {
        size_t next = dir.find('/', pos);
        std::string part = (next == std::string::npos) ? dir.substr(pos) : dir.substr(pos, next - pos);
        if (!part.empty()) {
            if (cur.size() > 1 || cur != "/") cur += "/";
            cur += part;
            mkdir(cur.c_str(), 0755);
        }
        if (next == std::string::npos) break;
        pos = next + 1;
    }
}

std::string randomHex(size_t bytesLen) {
    std::vector<uint8_t> buf(bytesLen, 0);
    int fd = open("/dev/urandom", O_RDONLY);
    bool got = false;
    if (fd >= 0) {
        size_t off = 0;
        while (off < bytesLen) {
            ssize_t n = read(fd, buf.data() + off, bytesLen - off);
            if (n <= 0) break;
            off += static_cast<size_t>(n);
        }
        close(fd);
        got = (off == bytesLen);
    }
    if (!got) {
        uint64_t seed = static_cast<uint64_t>(monotonicNowMs()) ^
                        (static_cast<uint64_t>(getpid()) << 24);
        for (size_t i = 0; i < bytesLen; ++i) {
            seed = seed * 6364136223846793005ULL + 1442695040888963407ULL;
            buf[i] = static_cast<uint8_t>((seed >> 32) & 0xFFu);
        }
    }
    static const char kHex[] = "0123456789abcdef";
    std::string out;
    out.reserve(bytesLen * 2);
    for (uint8_t b : buf) {
        out.push_back(kHex[(b >> 4) & 0xF]);
        out.push_back(kHex[b & 0xF]);
    }
    return out;
}

std::string resolveFingerprintPath() {
    if (access("/userdisk/openfalcon", W_OK) == 0 || access("/userdisk", W_OK) == 0) {
        return "/userdisk/openfalcon/ime_localsend_id";
    }
    if (const char *home = std::getenv("HOME")) {
        if (home[0]) {
            return std::string(home) + "/.cache/openfalcon/ime_localsend_id";
        }
    }
    return "/tmp/openfalcon_ime_localsend_id";
}

std::string loadOrCreateFingerprint() {
    std::string path = resolveFingerprintPath();
    if (FILE *fp = std::fopen(path.c_str(), "r")) {
        char buf[128]{};
        if (std::fgets(buf, sizeof(buf), fp)) {
            std::fclose(fp);
            std::string s(buf);
            while (!s.empty() && (s.back() == '\n' || s.back() == '\r' || s.back() == ' ')) {
                s.pop_back();
            }
            bool valid = (s.size() >= 16 && s.size() <= 64);
            for (char c : s) {
                if (!std::isxdigit(static_cast<unsigned char>(c))) {
                    valid = false;
                    break;
                }
            }
            if (valid) return s;
        } else {
            std::fclose(fp);
        }
    }
    std::string id = randomHex(16); // 32 lowercase hex chars
    ensureParentDir(path);
    std::string tmp = path + ".tmp";
    if (FILE *fp = std::fopen(tmp.c_str(), "w")) {
        std::fprintf(fp, "%s\n", id.c_str());
        std::fclose(fp);
        std::rename(tmp.c_str(), path.c_str());
    }
    return id;
}

std::string asciiLower(const std::string &s) {
    std::string out = s;
    for (char &c : out) {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    return out;
}

std::string jsonEscape(const std::string &s) {
    std::string out;
    out.reserve(s.size() + 16);
    for (unsigned char c : s) {
        switch (c) {
            case '"': out += "\\\""; break;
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

std::string htmlEscape(const std::string &s) {
    std::string out;
    out.reserve(s.size() + 16);
    for (char c : s) {
        switch (c) {
            case '&': out += "&amp;"; break;
            case '<': out += "&lt;"; break;
            case '>': out += "&gt;"; break;
            case '"': out += "&quot;"; break;
            case '\'': out += "&#39;"; break;
            default: out.push_back(c); break;
        }
    }
    return out;
}

// =========================================================================
// Self-contained RFC 8259 JSON parser
// =========================================================================

struct JsonVal {
    enum Type { Null, Bool, Number, String, Array, Object };
    Type type = Null;
    bool boolVal = false;
    double numVal = 0.0;
    std::string strVal;
    std::vector<JsonVal> arrVal;
    std::vector<std::pair<std::string, JsonVal>> objVal;

    const JsonVal *get(const std::string &k) const {
        if (type != Object) return nullptr;
        for (const auto &kv : objVal) {
            if (kv.first == k) return &kv.second;
        }
        return nullptr;
    }

    std::string getString(const std::string &k, const std::string &def = "") const {
        const JsonVal *v = get(k);
        return (v && v->type == String) ? v->strVal : def;
    }

    bool getBool(const std::string &k, bool def = false) const {
        const JsonVal *v = get(k);
        return (v && v->type == Bool) ? v->boolVal : def;
    }

    int64_t getInt(const std::string &k, int64_t def = 0) const {
        const JsonVal *v = get(k);
        return (v && v->type == Number) ? static_cast<int64_t>(v->numVal) : def;
    }
};

class JsonParser {
public:
    explicit JsonParser(const std::string &src) : mSrc(src) {}

    bool parse(JsonVal &out) {
        skipWs();
        if (!parseValue(out)) return false;
        skipWs();
        return mPos == mSrc.size();
    }

private:
    const std::string &mSrc;
    size_t mPos = 0;

    void skipWs() {
        while (mPos < mSrc.size()) {
            char c = mSrc[mPos];
            if (c == ' ' || c == '\t' || c == '\n' || c == '\r') ++mPos;
            else break;
        }
    }

    static void appendUtf8(std::string &out, uint32_t cp) {
        if (cp <= 0x7F) {
            out.push_back(static_cast<char>(cp));
        } else if (cp <= 0x7FF) {
            out.push_back(static_cast<char>(0xC0 | ((cp >> 6) & 0x1F)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        } else if (cp <= 0xFFFF) {
            out.push_back(static_cast<char>(0xE0 | ((cp >> 12) & 0x0F)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        } else if (cp <= 0x10FFFF) {
            out.push_back(static_cast<char>(0xF0 | ((cp >> 18) & 0x07)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        }
    }

    bool parseHex4(uint32_t &out) {
        if (mPos + 4 > mSrc.size()) return false;
        uint32_t v = 0;
        for (int i = 0; i < 4; ++i) {
            char c = mSrc[mPos++];
            v <<= 4;
            if (c >= '0' && c <= '9') v |= static_cast<uint32_t>(c - '0');
            else if (c >= 'a' && c <= 'f') v |= static_cast<uint32_t>(c - 'a' + 10);
            else if (c >= 'A' && c <= 'F') v |= static_cast<uint32_t>(c - 'A' + 10);
            else return false;
        }
        out = v;
        return true;
    }

    bool parseString(std::string &out) {
        if (mPos >= mSrc.size() || mSrc[mPos] != '"') return false;
        ++mPos;
        out.clear();
        while (mPos < mSrc.size()) {
            char c = mSrc[mPos++];
            if (c == '"') return true;
            if (static_cast<unsigned char>(c) < 0x20) return false;
            if (c != '\\') {
                out.push_back(c);
                continue;
            }
            if (mPos >= mSrc.size()) return false;
            char esc = mSrc[mPos++];
            switch (esc) {
                case '"': out.push_back('"'); break;
                case '\\': out.push_back('\\'); break;
                case '/': out.push_back('/'); break;
                case 'b': out.push_back('\b'); break;
                case 'f': out.push_back('\f'); break;
                case 'n': out.push_back('\n'); break;
                case 'r': out.push_back('\r'); break;
                case 't': out.push_back('\t'); break;
                case 'u': {
                    uint32_t cp = 0;
                    if (!parseHex4(cp)) return false;
                    if (cp >= 0xD800 && cp <= 0xDBFF) {
                        if (mPos + 2 <= mSrc.size() && mSrc[mPos] == '\\' && mSrc[mPos + 1] == 'u') {
                            mPos += 2;
                            uint32_t low = 0;
                            if (!parseHex4(low)) return false;
                            if (low >= 0xDC00 && low <= 0xDFFF) {
                                cp = 0x10000 + (((cp - 0xD800) << 10) | (low - 0xDC00));
                            }
                        }
                    }
                    appendUtf8(out, cp);
                    break;
                }
                default: return false;
            }
        }
        return false;
    }

    bool parseNumber(double &out) {
        size_t start = mPos;
        if (mPos < mSrc.size() && mSrc[mPos] == '-') ++mPos;
        if (mPos >= mSrc.size()) return false;
        if (mSrc[mPos] == '0') {
            ++mPos;
        } else if (mSrc[mPos] >= '1' && mSrc[mPos] <= '9') {
            while (mPos < mSrc.size() && std::isdigit(static_cast<unsigned char>(mSrc[mPos]))) ++mPos;
        } else {
            return false;
        }
        if (mPos < mSrc.size() && mSrc[mPos] == '.') {
            ++mPos;
            if (mPos >= mSrc.size() || !std::isdigit(static_cast<unsigned char>(mSrc[mPos]))) return false;
            while (mPos < mSrc.size() && std::isdigit(static_cast<unsigned char>(mSrc[mPos]))) ++mPos;
        }
        if (mPos < mSrc.size() && (mSrc[mPos] == 'e' || mSrc[mPos] == 'E')) {
            ++mPos;
            if (mPos < mSrc.size() && (mSrc[mPos] == '+' || mSrc[mPos] == '-')) ++mPos;
            if (mPos >= mSrc.size() || !std::isdigit(static_cast<unsigned char>(mSrc[mPos]))) return false;
            while (mPos < mSrc.size() && std::isdigit(static_cast<unsigned char>(mSrc[mPos]))) ++mPos;
        }
        std::string sub = mSrc.substr(start, mPos - start);
        char *endp = nullptr;
        out = std::strtod(sub.c_str(), &endp);
        return endp != sub.c_str();
    }

    bool parseValue(JsonVal &out, int depth = 0) {
        if (depth > 32) return false;
        skipWs();
        if (mPos >= mSrc.size()) return false;
        char c = mSrc[mPos];
        if (c == '"') {
            out = JsonVal{};
            out.type = JsonVal::String;
            return parseString(out.strVal);
        }
        if (c == '{') {
            out = JsonVal{};
            out.type = JsonVal::Object;
            ++mPos;
            skipWs();
            if (mPos < mSrc.size() && mSrc[mPos] == '}') {
                ++mPos;
                return true;
            }
            for (;;) {
                skipWs();
                std::string key;
                if (!parseString(key)) return false;
                skipWs();
                if (mPos >= mSrc.size() || mSrc[mPos] != ':') return false;
                ++mPos;
                JsonVal val;
                if (!parseValue(val, depth + 1)) return false;
                out.objVal.emplace_back(std::move(key), std::move(val));
                skipWs();
                if (mPos >= mSrc.size()) return false;
                if (mSrc[mPos] == '}') {
                    ++mPos;
                    return true;
                }
                if (mSrc[mPos] != ',') return false;
                ++mPos;
            }
        }
        if (c == '[') {
            out = JsonVal{};
            out.type = JsonVal::Array;
            ++mPos;
            skipWs();
            if (mPos < mSrc.size() && mSrc[mPos] == ']') {
                ++mPos;
                return true;
            }
            for (;;) {
                JsonVal item;
                if (!parseValue(item, depth + 1)) return false;
                out.arrVal.push_back(std::move(item));
                skipWs();
                if (mPos >= mSrc.size()) return false;
                if (mSrc[mPos] == ']') {
                    ++mPos;
                    return true;
                }
                if (mSrc[mPos] != ',') return false;
                ++mPos;
            }
        }
        if (mSrc.compare(mPos, 4, "true") == 0) {
            out = JsonVal{};
            out.type = JsonVal::Bool;
            out.boolVal = true;
            mPos += 4;
            return true;
        }
        if (mSrc.compare(mPos, 5, "false") == 0) {
            out = JsonVal{};
            out.type = JsonVal::Bool;
            out.boolVal = false;
            mPos += 5;
            return true;
        }
        if (mSrc.compare(mPos, 4, "null") == 0) {
            out = JsonVal{};
            out.type = JsonVal::Null;
            mPos += 4;
            return true;
        }
        if (c == '-' || (c >= '0' && c <= '9')) {
            out = JsonVal{};
            out.type = JsonVal::Number;
            return parseNumber(out.numVal);
        }
        return false;
    }
};

// =========================================================================
// HTTP & URL helpers
// =========================================================================

std::string urlDecode(const std::string &in, bool plusAsSpace) {
    std::string out;
    out.reserve(in.size());
    for (size_t i = 0; i < in.size(); ++i) {
        char c = in[i];
        if (plusAsSpace && c == '+') {
            out.push_back(' ');
        } else if (c == '%' && i + 2 < in.size()) {
            auto hexVal = [](char h) -> int {
                if (h >= '0' && h <= '9') return h - '0';
                if (h >= 'a' && h <= 'f') return h - 'a' + 10;
                if (h >= 'A' && h <= 'F') return h - 'A' + 10;
                return -1;
            };
            int hi = hexVal(in[i + 1]);
            int lo = hexVal(in[i + 2]);
            if (hi >= 0 && lo >= 0) {
                out.push_back(static_cast<char>((hi << 4) | lo));
                i += 2;
                continue;
            }
            out.push_back(c);
        } else {
            out.push_back(c);
        }
    }
    return out;
}

std::string getQueryParam(const std::string &query, const std::string &key) {
    size_t pos = 0;
    while (pos <= query.size()) {
        size_t amp = query.find('&', pos);
        std::string pair = (amp == std::string::npos) ? query.substr(pos) : query.substr(pos, amp - pos);
        size_t eq = pair.find('=');
        std::string k = (eq == std::string::npos) ? pair : pair.substr(0, eq);
        if (urlDecode(k, true) == key) {
            return (eq == std::string::npos) ? std::string() : urlDecode(pair.substr(eq + 1), true);
        }
        if (amp == std::string::npos) break;
        pos = amp + 1;
    }
    return "";
}

bool isValidUtf8Text(const std::string &s, bool allowControlChars) {
    size_t i = 0;
    const size_t n = s.size();
    while (i < n) {
        unsigned char c = static_cast<unsigned char>(s[i]);
        if (c < 0x80) {
            if (!allowControlChars && c < 0x20 && c != '\t' && c != '\n' && c != '\r') {
                return false;
            }
            ++i;
            continue;
        }
        size_t extra = 0;
        uint32_t cp = 0;
        if ((c & 0xE0) == 0xC0) {
            extra = 1;
            cp = c & 0x1F;
            if (cp < 2) return false; // overlong
        } else if ((c & 0xF0) == 0xE0) {
            extra = 2;
            cp = c & 0x0F;
        } else if ((c & 0xF8) == 0xF0) {
            extra = 3;
            cp = c & 0x07;
        } else {
            return false;
        }
        if (i + extra >= n) return false;
        for (size_t j = 1; j <= extra; ++j) {
            unsigned char cc = static_cast<unsigned char>(s[i + j]);
            if ((cc & 0xC0) != 0x80) return false;
            cp = (cp << 6) | (cc & 0x3F);
        }
        if (extra == 2 && cp < 0x800) return false;
        if (extra == 3 && (cp < 0x10000 || cp > 0x10FFFF)) return false;
        if (cp >= 0xD800 && cp <= 0xDFFF) return false;
        i += 1 + extra;
    }
    return true;
}

bool isTextLikeFile(const std::string &fileType, const std::string &fileName) {
    std::string ft = asciiLower(fileType);
    if (ft.rfind("text/", 0) == 0 ||
        ft == "application/json" ||
        ft == "application/xml" ||
        ft == "application/x-yaml") {
        return true;
    }
    std::string fn = asciiLower(fileName);
    static const char *kExts[] = {
        ".txt", ".env", ".key", ".pem", ".pub", ".json", ".md",
        ".yaml", ".yml", ".toml", ".ini", ".conf", ".csv", ".js",
        ".ts", ".sh", ".py"
    };
    for (const char *ext : kExts) {
        size_t elen = std::strlen(ext);
        if (fn.size() >= elen && fn.compare(fn.size() - elen, elen, ext) == 0) {
            return true;
        }
    }
    return false;
}

bool tryDecodeChunkedBody(const std::string &raw, size_t maxBytes, std::string &outBody, bool &outTooLarge) {
    outTooLarge = false;
    outBody.clear();
    size_t pos = 0;
    for (;;) {
        size_t lineEnd = raw.find("\r\n", pos);
        if (lineEnd == std::string::npos) return false;
        std::string sizeLine = raw.substr(pos, lineEnd - pos);
        size_t semi = sizeLine.find(';');
        if (semi != std::string::npos) sizeLine.resize(semi);
        while (!sizeLine.empty() && (sizeLine.back() == ' ' || sizeLine.back() == '\t')) sizeLine.pop_back();
        if (sizeLine.empty()) return false;
        char *endp = nullptr;
        unsigned long chunkLen = std::strtoul(sizeLine.c_str(), &endp, 16);
        if (endp == sizeLine.c_str() || *endp != '\0') return false;
        pos = lineEnd + 2;
        if (chunkLen == 0) {
            // Require trailing CRLF after 0-length chunk (ignoring optional trailer headers)
            if (raw.compare(pos, 2, "\r\n") == 0) return true;
            size_t endTrailers = raw.find("\r\n\r\n", pos);
            return endTrailers != std::string::npos;
        }
        if (outBody.size() + chunkLen > maxBytes) {
            outTooLarge = true;
            return false;
        }
        if (pos + chunkLen + 2 > raw.size()) return false;
        outBody.append(raw, pos, chunkLen);
        pos += chunkLen;
        if (raw.compare(pos, 2, "\r\n") != 0) return false;
        pos += 2;
    }
}

struct IfaceAddrInfo {
    std::string ifName;
    std::string ipStr;
    struct in_addr addr{};
    int priority = 99;
};

int ifacePriority(const std::string &name) {
    if (name.rfind("wlan", 0) == 0 || name.rfind("wlp", 0) == 0 || name.rfind("wl", 0) == 0) return 0;
    if (name.rfind("eth", 0) == 0 || name.rfind("en", 0) == 0) return 1;
    if (name.rfind("usb", 0) == 0 || name.rfind("rndis", 0) == 0) return 2;
    return 3;
}

std::vector<IfaceAddrInfo> enumerateIpv4Interfaces() {
    std::vector<IfaceAddrInfo> out;
    struct ifaddrs *ifap = nullptr;
    if (getifaddrs(&ifap) != 0 || !ifap) return out;
    for (struct ifaddrs *ifa = ifap; ifa; ifa = ifa->ifa_next) {
        if (!ifa->ifa_addr || ifa->ifa_addr->sa_family != AF_INET) continue;
        if (!(ifa->ifa_flags & IFF_UP) || (ifa->ifa_flags & IFF_LOOPBACK)) continue;
        const auto *sin = reinterpret_cast<const struct sockaddr_in *>(ifa->ifa_addr);
        char ipBuf[INET_ADDRSTRLEN]{};
        if (!inet_ntop(AF_INET, &sin->sin_addr, ipBuf, sizeof(ipBuf))) continue;
        if (sin->sin_addr.s_addr == htonl(INADDR_LOOPBACK) || sin->sin_addr.s_addr == 0) continue;
        IfaceAddrInfo info;
        info.ifName = ifa->ifa_name ? ifa->ifa_name : "";
        info.ipStr = ipBuf;
        info.addr = sin->sin_addr;
        info.priority = ifacePriority(info.ifName);
        out.push_back(std::move(info));
    }
    freeifaddrs(ifap);
    std::sort(out.begin(), out.end(), [](const IfaceAddrInfo &a, const IfaceAddrInfo &b) {
        if (a.priority != b.priority) return a.priority < b.priority;
        return a.ifName < b.ifName;
    });
    return out;
}

std::string buildHttpResponse(int statusCode, const char *statusText,
                              const std::string &contentType,
                              const std::string &body) {
    std::string hdr = "HTTP/1.1 " + std::to_string(statusCode) + " " + statusText + "\r\n";
    if (!contentType.empty()) {
        hdr += "Content-Type: " + contentType + "\r\n";
    }
    hdr += "Content-Length: " + std::to_string(body.size()) + "\r\n"
           "Cache-Control: no-store\r\n"
           "Connection: close\r\n\r\n";
    hdr += body;
    return hdr;
}

std::string buildWebFallbackHtml(const std::string &alias) {
    std::string safeAlias = htmlEscape(alias);
    return
        "<!doctype html><html lang=\"zh-CN\"><head><meta charset=\"utf-8\">"
        "<meta name=\"viewport\" content=\"width=device-width,initial-scale=1\">"
        "<title>OpenFalcon 输入法快传 · " + safeAlias + "</title>"
        "<style>"
        "*{box-sizing:border-box}body{margin:0;padding:20px;background:#0a0b0e;color:#eef1f6;"
        "font-family:-apple-system,BlinkMacSystemFont,'Segoe UI',Roboto,sans-serif;}"
        ".card{max-width:520px;margin:20px auto;padding:20px;background:#13161d;border:1px solid #262c3a;border-radius:14px;}"
        "h1{margin:0 0 6px;font-size:18px;color:#fff}.sub{font-size:13px;color:#8e99ad;margin-bottom:14px}"
        "textarea{width:100%;min-height:130px;padding:12px;border-radius:10px;border:1px solid #2f384a;"
        "background:#0a0c10;color:#f5f7fb;font-family:ui-monospace,SFMono-Regular,Consolas,monospace;font-size:14px;resize:vertical;}"
        "textarea:focus{outline:none;border-color:#2b8eff}"
        "button{width:100%;margin-top:12px;padding:12px 16px;border:none;border-radius:10px;"
        "background:#1677ff;color:#fff;font-size:15px;font-weight:600;cursor:pointer;}"
        "button:disabled{opacity:.55;cursor:not-allowed}"
        "#st{margin-top:12px;font-size:13px;min-height:20px;color:#8e99ad}"
        "</style></head><body><div class=\"card\">"
        "<h1>发送到「" + safeAlias + "」</h1>"
        "<div class=\"sub\">OpenFalcon 输入法快传 · 纯内存传输，不落盘</div>"
        "<textarea id=\"t\" autofocus placeholder=\"粘贴 API Key 或文本，发送后在词典笔屏幕点确认即可填入...\"></textarea>"
        "<button id=\"b\" onclick=\"go()\">发送到词典笔</button>"
        "<div id=\"st\"></div></div>"
        "<script>"
        "async function go(){"
        "const t=document.getElementById('t').value,b=document.getElementById('b'),st=document.getElementById('st');"
        "if(!t){st.style.color='#f59e0b';st.textContent='请先输入或粘贴文本';return;}"
        "b.disabled=true;st.style.color='#60a5fa';st.textContent='等待词典笔屏幕确认…';"
        "try{const r=await fetch('/api/web-send',{method:'POST',headers:{'Content-Type':'application/json'},"
        "body:JSON.stringify({text:t,sender:(navigator.platform||'浏览器')})});"
        "if(r.ok){st.style.color='#34d399';st.textContent='已填入词典笔输入框 ✓';}"
        "else if(r.status===409){st.style.color='#f59e0b';st.textContent='当前有另一条待确认文本，请稍候';}"
        "else if(r.status===403){st.style.color='#f87171';st.textContent='词典笔端已拒绝';}"
        "else{st.style.color='#f87171';st.textContent='发送失败 (HTTP '+r.status+')';}"
        "}catch(e){st.style.color='#f87171';st.textContent='连接已断开或超时';}"
        "b.disabled=false;}"
        "</script></body></html>";
}

void writeAllBestEffort(int fd, const std::string &data) {
    size_t sent = 0;
    while (sent < data.size()) {
        ssize_t n = send(fd, data.data() + sent, data.size() - sent, MSG_NOSIGNAL);
        if (n > 0) {
            sent += static_cast<size_t>(n);
        } else if (n < 0 && errno == EINTR) {
            continue;
        } else if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            struct pollfd pfd{fd, POLLOUT, 0};
            if (poll(&pfd, 1, 150) <= 0) break;
        } else {
            break;
        }
    }
    shutdown(fd, SHUT_WR);
}

void sendRegisterProbeHttp(const std::string &peerIp, uint16_t peerPort, const std::string &jsonBody) {
    if (peerIp.empty() || peerPort == 0) return;
    struct in_addr ina{};
    if (inet_pton(AF_INET, peerIp.c_str(), &ina) != 1) return;

    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return;
    setFdNonBlockAndCloexec(fd);

    struct sockaddr_in sa{};
    sa.sin_family = AF_INET;
    sa.sin_port = htons(peerPort);
    sa.sin_addr = ina;

    int rc = connect(fd, reinterpret_cast<struct sockaddr *>(&sa), sizeof(sa));
    if (rc < 0 && errno != EINPROGRESS) {
        close(fd);
        return;
    }

    if (rc < 0) {
        struct pollfd pfd{fd, POLLOUT, 0};
        if (poll(&pfd, 1, 250) <= 0) {
            close(fd);
            return;
        }
        int err = 0;
        socklen_t len = sizeof(err);
        if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &len) != 0 || err != 0) {
            close(fd);
            return;
        }
    }

    std::string req =
        "POST /api/localsend/v2/register HTTP/1.1\r\n"
        "Host: " + peerIp + ":" + std::to_string(peerPort) + "\r\n"
        "Content-Type: application/json\r\n"
        "Connection: close\r\n"
        "Content-Length: " + std::to_string(jsonBody.size()) + "\r\n\r\n" +
        jsonBody;

    size_t sent = 0;
    int64_t deadline = monotonicNowMs() + 250;
    while (sent < req.size()) {
        ssize_t n = send(fd, req.data() + sent, req.size() - sent, MSG_NOSIGNAL);
        if (n > 0) {
            sent += static_cast<size_t>(n);
        } else if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) {
            int64_t rem = deadline - monotonicNowMs();
            if (rem <= 0) break;
            struct pollfd pfd{fd, POLLOUT, 0};
            if (poll(&pfd, 1, static_cast<int>(rem)) <= 0) break;
        } else {
            break;
        }
    }
    // Wait briefly so peer HTTP server completes reading before close
    int64_t rem = deadline - monotonicNowMs();
    if (rem > 0) {
        struct pollfd pfd{fd, POLLIN, 0};
        if (poll(&pfd, 1, static_cast<int>(std::min<int64_t>(rem, 120))) > 0) {
            char tmp[256];
            (void)recv(fd, tmp, sizeof(tmp), 0);
        }
    }
    close(fd);
}

enum class ClientState : uint8_t {
    ReadingRequest = 0,
    AwaitingDecision = 1,
    WritingResponse = 2
};

enum class PromptResponseKind : uint8_t {
    LocalSend204 = 0,
    LocalSend200Empty = 1,
    WebJson200 = 2
};

struct ClientConn {
    int fd = -1;
    std::string peerIp;
    ClientState state = ClientState::ReadingRequest;
    std::string readBuf;
    bool headerParsed = false;
    std::string method;
    std::string path;
    std::string query;
    std::string contentType;
    bool chunked = false;
    size_t contentLength = 0;
    size_t bodyStartOffset = 0;

    std::string writeBuf;
    size_t writeOffset = 0;

    uint64_t requestId = 0;
    PromptResponseKind respKind = PromptResponseKind::LocalSend204;
    std::string sessionId;

    int64_t deadlineMs = 0;
};

struct StagedSession {
    bool active = false;
    std::string sessionId;
    std::string fileId;
    std::string token;
    std::string senderAlias;
    std::string fileName;
    uint64_t expectedSize = 0;
    int64_t expireMs = 0;
};

} // namespace

std::string normalizeRemoteText(const std::string &raw) {
    std::string s = raw;
    // Strip UTF-8 BOM if present
    if (s.size() >= 3 &&
        static_cast<unsigned char>(s[0]) == 0xEF &&
        static_cast<unsigned char>(s[1]) == 0xBB &&
        static_cast<unsigned char>(s[2]) == 0xBF) {
        s.erase(0, 3);
    }
    // Strip NUL bytes
    s.erase(std::remove(s.begin(), s.end(), '\0'), s.end());

    // Strip at most ONE trailing line ending (\r\n, else \n, else \r)
    if (s.size() >= 2 && s[s.size() - 2] == '\r' && s[s.size() - 1] == '\n') {
        s.resize(s.size() - 2);
    } else if (!s.empty() && (s.back() == '\n' || s.back() == '\r')) {
        s.pop_back();
    }

    // Normalize internal \r\n and lone \r to \n while preserving internal line breaks
    std::string out;
    out.reserve(s.size());
    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] == '\r') {
            if (i + 1 < s.size() && s[i + 1] == '\n') {
                ++i;
            }
            out.push_back('\n');
        } else {
            out.push_back(s[i]);
        }
    }
    return out;
}

ImeLocalSendReceiver::~ImeLocalSendReceiver() {
    stop();
}

std::string ImeLocalSendReceiver::addressHint() const {
    std::lock_guard<std::mutex> lk(mMutex);
    return mAddrHint;
}

void ImeLocalSendReceiver::wakeWorker() {
    if (mWakePipe[1] >= 0) {
        char b = 1;
        ssize_t n = write(mWakePipe[1], &b, 1);
        (void)n;
    }
}

bool ImeLocalSendReceiver::start(const ImeLocalSendConfig &cfg,
                                 OnHintChanged onHint,
                                 OnPromptRequest onPrompt,
                                 OnPromptCancel onCancel) {
    stop();

    if (pipe(mWakePipe) != 0) {
        mWakePipe[0] = mWakePipe[1] = -1;
        return false;
    }
    setFdNonBlockAndCloexec(mWakePipe[0]);
    setFdNonBlockAndCloexec(mWakePipe[1]);

    int tcpFd = socket(AF_INET, SOCK_STREAM, 0);
    if (tcpFd < 0) {
        close(mWakePipe[0]);
        close(mWakePipe[1]);
        mWakePipe[0] = mWakePipe[1] = -1;
        return false;
    }
    setFdNonBlockAndCloexec(tcpFd);
    int yes = 1;
    setsockopt(tcpFd, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));

    struct sockaddr_in tcpAddr{};
    tcpAddr.sin_family = AF_INET;
    tcpAddr.sin_addr.s_addr = htonl(INADDR_ANY);
    tcpAddr.sin_port = htons(cfg.port);

    if (bind(tcpFd, reinterpret_cast<struct sockaddr *>(&tcpAddr), sizeof(tcpAddr)) != 0 ||
        listen(tcpFd, 16) != 0) {
        close(tcpFd);
        close(mWakePipe[0]);
        close(mWakePipe[1]);
        mWakePipe[0] = mWakePipe[1] = -1;
        return false;
    }

    struct sockaddr_in boundAddr{};
    socklen_t boundLen = sizeof(boundAddr);
    uint16_t actualPort = cfg.port;
    if (getsockname(tcpFd, reinterpret_cast<struct sockaddr *>(&boundAddr), &boundLen) == 0) {
        actualPort = ntohs(boundAddr.sin_port);
    }

    int udpFd = -1;
    if (cfg.enableMulticast && actualPort > 0) {
        udpFd = socket(AF_INET, SOCK_DGRAM, 0);
        if (udpFd >= 0) {
            setFdNonBlockAndCloexec(udpFd);
            setsockopt(udpFd, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));
#ifdef SO_REUSEPORT
            setsockopt(udpFd, SOL_SOCKET, SO_REUSEPORT, &yes, sizeof(yes));
#endif
            struct sockaddr_in udpAddr{};
            udpAddr.sin_family = AF_INET;
            udpAddr.sin_addr.s_addr = htonl(INADDR_ANY);
            udpAddr.sin_port = htons(actualPort);
            if (bind(udpFd, reinterpret_cast<struct sockaddr *>(&udpAddr), sizeof(udpAddr)) != 0) {
                close(udpFd);
                udpFd = -1;
            } else {
                unsigned char loop = 0;
                setsockopt(udpFd, IPPROTO_IP, IP_MULTICAST_LOOP, &loop, sizeof(loop));

                auto ifaces = enumerateIpv4Interfaces();
                struct ip_mreq mreq{};
                inet_pton(AF_INET, "224.0.0.167", &mreq.imr_multiaddr);
                if (ifaces.empty()) {
                    mreq.imr_interface.s_addr = htonl(INADDR_ANY);
                    setsockopt(udpFd, IPPROTO_IP, IP_ADD_MEMBERSHIP, &mreq, sizeof(mreq));
                } else {
                    for (const auto &iface : ifaces) {
                        mreq.imr_interface = iface.addr;
                        setsockopt(udpFd, IPPROTO_IP, IP_ADD_MEMBERSHIP, &mreq, sizeof(mreq));
                    }
                }
            }
        }
    }

    mCfg = cfg;
    mOnHint = std::move(onHint);
    mOnPrompt = std::move(onPrompt);
    mOnCancel = std::move(onCancel);
    mTcpListenFd = tcpFd;
    mUdpFd = udpFd;
    mBoundPort.store(actualPort, std::memory_order_release);
    if (mFingerprint.empty()) {
        mFingerprint = loadOrCreateFingerprint();
    }
    {
        std::lock_guard<std::mutex> lk(mMutex);
        mDecisionQueue.clear();
        mAddrHint.clear();
    }

    mStopRequested.store(false, std::memory_order_release);
    mRunning.store(true, std::memory_order_release);
    mThread = std::thread([this]() { runLoop(); });
    return true;
}

void ImeLocalSendReceiver::resolvePrompt(uint64_t requestId, bool accepted) {
    if (!mRunning.load(std::memory_order_acquire) || requestId == 0) return;
    {
        std::lock_guard<std::mutex> lk(mMutex);
        mDecisionQueue.push_back(PendingDecision{requestId, accepted});
    }
    wakeWorker();
}

void ImeLocalSendReceiver::stop() {
    mStopRequested.store(true, std::memory_order_release);
    wakeWorker();
    if (mThread.joinable()) {
        mThread.join();
    }
    mRunning.store(false, std::memory_order_release);
    mBoundPort.store(0, std::memory_order_release);

    if (mTcpListenFd >= 0) {
        close(mTcpListenFd);
        mTcpListenFd = -1;
    }
    if (mUdpFd >= 0) {
        close(mUdpFd);
        mUdpFd = -1;
    }
    if (mWakePipe[0] >= 0) {
        close(mWakePipe[0]);
        mWakePipe[0] = -1;
    }
    if (mWakePipe[1] >= 0) {
        close(mWakePipe[1]);
        mWakePipe[1] = -1;
    }
    {
        std::lock_guard<std::mutex> lk(mMutex);
        mDecisionQueue.clear();
        mAddrHint.clear();
    }
}

void ImeLocalSendReceiver::runLoop() {
    const uint16_t port = mBoundPort.load(std::memory_order_acquire);
    std::vector<ClientConn> clients;
    StagedSession staged;
    uint64_t activePromptId = 0;
    std::string activePromptSessionId;
    uint64_t nextReqId = 1;

    std::vector<IfaceAddrInfo> ifaces = enumerateIpv4Interfaces();
    auto computeHint = [&](const std::vector<IfaceAddrInfo> &list) -> std::string {
        if (list.empty()) return "";
        std::string h = list.front().ipStr;
        if (port != 53317) h += ":" + std::to_string(port);
        return h;
    };
    {
        std::string initialHint = computeHint(ifaces);
        {
            std::lock_guard<std::mutex> lk(mMutex);
            mAddrHint = initialHint;
        }
        if (mOnHint) mOnHint(initialHint);
    }

    auto buildInfoJson = [&](bool forMulticast) -> std::string {
        std::string s =
            "{\"alias\":\"" + jsonEscape(mCfg.alias) +
            "\",\"version\":\"2.1\""
            ",\"deviceModel\":\"" + jsonEscape(mCfg.deviceModel) +
            "\",\"deviceType\":\"mobile\""
            ",\"fingerprint\":\"" + jsonEscape(mFingerprint) + "\"";
        if (forMulticast) {
            s += ",\"port\":" + std::to_string(port) +
                 ",\"protocol\":\"http\""
                 ",\"download\":false"
                 ",\"announce\":true"
                 ",\"announcement\":true}";
        } else {
            s += ",\"download\":false}";
        }
        return s;
    };

    auto buildRegisterJson = [&]() -> std::string {
        return "{\"alias\":\"" + jsonEscape(mCfg.alias) +
               "\",\"version\":\"2.1\""
               ",\"deviceModel\":\"" + jsonEscape(mCfg.deviceModel) +
               "\",\"deviceType\":\"mobile\""
               ",\"fingerprint\":\"" + jsonEscape(mFingerprint) + "\""
               ",\"port\":" + std::to_string(port) +
               ",\"protocol\":\"http\""
               ",\"download\":false}";
    };

    auto sendMulticastAnnounce = [&]() {
        if (mUdpFd < 0 || port == 0) return;
        std::string payload = buildInfoJson(true);
        struct sockaddr_in mcast{};
        mcast.sin_family = AF_INET;
        mcast.sin_port = htons(port);
        inet_pton(AF_INET, "224.0.0.167", &mcast.sin_addr);

        if (ifaces.empty()) {
            struct in_addr anyAddr{};
            anyAddr.s_addr = htonl(INADDR_ANY);
            setsockopt(mUdpFd, IPPROTO_IP, IP_MULTICAST_IF, &anyAddr, sizeof(anyAddr));
            sendto(mUdpFd, payload.data(), payload.size(), MSG_NOSIGNAL,
                   reinterpret_cast<struct sockaddr *>(&mcast), sizeof(mcast));
        } else {
            for (const auto &iface : ifaces) {
                setsockopt(mUdpFd, IPPROTO_IP, IP_MULTICAST_IF, &iface.addr, sizeof(iface.addr));
                sendto(mUdpFd, payload.data(), payload.size(), MSG_NOSIGNAL,
                       reinterpret_cast<struct sockaddr *>(&mcast), sizeof(mcast));
            }
        }
    };

    int64_t nowMs = monotonicNowMs();
    int64_t lastAnnounceMs = -100000;
    int64_t lastIfRefreshMs = nowMs;
    std::vector<int64_t> pendingAnnounceTimes;
    if (mUdpFd >= 0) {
        pendingAnnounceTimes.push_back(nowMs);
        pendingAnnounceTimes.push_back(nowMs + 250);
        pendingAnnounceTimes.push_back(nowMs + 1200);
    }
    int64_t nextHeartbeatMs = (mUdpFd >= 0) ? (nowMs + kHeartbeatIntervalMs) : -1;

    auto startResponse = [&](ClientConn &c, const std::string &resp) {
        c.state = ClientState::WritingResponse;
        c.writeBuf = resp;
        c.writeOffset = 0;
        c.deadlineMs = monotonicNowMs() + kClientIdleTimeoutMs;
    };

    auto applyDecision = [&](uint64_t reqId, bool accepted, bool synchronousFlush) {
        for (size_t i = 0; i < clients.size(); ++i) {
            ClientConn &c = clients[i];
            if (c.state == ClientState::AwaitingDecision && c.requestId == reqId) {
                std::string resp;
                if (c.respKind == PromptResponseKind::LocalSend204) {
                    resp = accepted
                               ? buildHttpResponse(204, "No Content", "", "")
                               : buildHttpResponse(403, "Forbidden", "", "");
                } else if (c.respKind == PromptResponseKind::LocalSend200Empty) {
                    resp = accepted
                               ? buildHttpResponse(200, "OK", "", "")
                               : buildHttpResponse(403, "Forbidden", "", "");
                } else {
                    resp = accepted
                               ? buildHttpResponse(200, "OK", "application/json; charset=utf-8",
                                                   "{\"ok\":true}")
                               : buildHttpResponse(403, "Forbidden", "application/json; charset=utf-8",
                                                   "{\"ok\":false,\"error\":\"rejected\"}");
                }
                if (activePromptId == reqId) {
                    activePromptId = 0;
                    activePromptSessionId.clear();
                }
                if (synchronousFlush) {
                    writeAllBestEffort(c.fd, resp);
                    close(c.fd);
                    clients.erase(clients.begin() + static_cast<ptrdiff_t>(i));
                } else {
                    startResponse(c, resp);
                }
                return;
            }
        }
    };

    auto processDecisions = [&](bool synchronousFlush) {
        std::vector<PendingDecision> batch;
        {
            std::lock_guard<std::mutex> lk(mMutex);
            if (!mDecisionQueue.empty()) {
                batch.swap(mDecisionQueue);
            }
        }
        for (const auto &d : batch) {
            applyDecision(d.requestId, d.accepted, synchronousFlush);
        }
    };

    auto hasBusySession = [&]() -> bool {
        if (activePromptId != 0) return true;
        if (staged.active && monotonicNowMs() < staged.expireMs) return true;
        staged.active = false;
        return false;
    };

    auto handleCompleteRequest = [&](ClientConn &c, const std::string &body) {
        std::string route = c.path;
        if (route.rfind("/api/localsend/v2/", 0) == 0) {
            route = "/ls/" + route.substr(18);
        } else if (route.rfind("/api/localsend/v1/", 0) == 0) {
            route = "/ls/" + route.substr(18);
        }

        if ((c.method == "GET" && route == "/ls/info") ||
            (c.method == "POST" && route == "/ls/register")) {
            startResponse(c, buildHttpResponse(200, "OK", "application/json; charset=utf-8",
                                               buildInfoJson(false)));
            return;
        }

        if (c.method == "POST" && route == "/ls/prepare-upload") {
            if (hasBusySession()) {
                startResponse(c, buildHttpResponse(409, "Conflict", "application/json; charset=utf-8",
                                                   "{\"message\":\"Blocked by another session\"}"));
                return;
            }
            JsonVal root;
            if (!JsonParser(body).parse(root) || root.type != JsonVal::Object) {
                startResponse(c, buildHttpResponse(400, "Bad Request", "application/json; charset=utf-8",
                                                   "{\"message\":\"Invalid body\"}"));
                return;
            }
            std::string senderAlias = c.peerIp;
            if (const JsonVal *info = root.get("info"); info && info->type == JsonVal::Object) {
                std::string al = info->getString("alias");
                std::string dm = info->getString("deviceModel");
                if (!al.empty()) senderAlias = al;
                else if (!dm.empty()) senderAlias = dm;
            }
            const JsonVal *files = root.get("files");
            if (!files || files->type != JsonVal::Object || files->objVal.size() != 1) {
                startResponse(c, buildHttpResponse(403, "Forbidden", "", ""));
                return;
            }
            const std::string &fileKey = files->objVal[0].first;
            const JsonVal &fobj = files->objVal[0].second;
            if (fobj.type != JsonVal::Object) {
                startResponse(c, buildHttpResponse(400, "Bad Request", "", ""));
                return;
            }
            std::string fileId = fobj.getString("id", fileKey);
            if (fileId.empty()) fileId = fileKey;
            std::string fileName = fobj.getString("fileName");
            std::string fileType = fobj.getString("fileType");
            int64_t rawSize = fobj.getInt("size", 0);
            uint64_t sizeVal = (rawSize > 0) ? static_cast<uint64_t>(rawSize) : 0ULL;
            const JsonVal *prevNode = fobj.get("preview");
            bool hasPreview = (prevNode && prevNode->type == JsonVal::String);
            std::string previewStr = hasPreview ? prevNode->strVal : std::string();

            // Path A: Inline text message
            if (hasPreview && !previewStr.empty() && previewStr.size() <= kMaxTextBytes &&
                (sizeVal == 0 || previewStr.size() >= sizeVal)) {
                if (!isValidUtf8Text(previewStr, true)) {
                    startResponse(c, buildHttpResponse(403, "Forbidden", "", ""));
                    return;
                }
                std::string norm = normalizeRemoteText(previewStr);
                if (norm.empty()) {
                    startResponse(c, buildHttpResponse(204, "No Content", "", ""));
                    return;
                }
                uint64_t reqId = nextReqId++;
                std::string sessId = randomHex(8);
                c.state = ClientState::AwaitingDecision;
                c.requestId = reqId;
                c.respKind = PromptResponseKind::LocalSend204;
                c.sessionId = sessId;
                c.deadlineMs = monotonicNowMs() + kPromptTimeoutMs;
                activePromptId = reqId;
                activePromptSessionId = sessId;

                RemoteTextPrompt prompt;
                prompt.requestId = reqId;
                prompt.source = "LocalSend";
                prompt.senderAlias = senderAlias;
                prompt.fileName = fileName;
                prompt.text = std::move(norm);
                if (mOnPrompt) mOnPrompt(prompt);
                return;
            }

            // Path B: Small text file upload
            if (sizeVal > 0 && sizeVal <= kMaxTextBytes && isTextLikeFile(fileType, fileName)) {
                staged.active = true;
                staged.sessionId = randomHex(8);
                staged.fileId = fileId;
                staged.token = randomHex(12);
                staged.senderAlias = senderAlias;
                staged.fileName = fileName;
                staged.expectedSize = sizeVal;
                staged.expireMs = monotonicNowMs() + kStagedUploadTimeoutMs;

                std::string respBody =
                    "{\"sessionId\":\"" + jsonEscape(staged.sessionId) +
                    "\",\"files\":{\"" + jsonEscape(staged.fileId) + "\":\"" +
                    jsonEscape(staged.token) + "\"}}";
                startResponse(c, buildHttpResponse(200, "OK", "application/json; charset=utf-8", respBody));
                return;
            }

            startResponse(c, buildHttpResponse(403, "Forbidden", "", ""));
            return;
        }

        if (c.method == "POST" && route == "/ls/upload") {
            std::string sessId = getQueryParam(c.query, "sessionId");
            std::string fileId = getQueryParam(c.query, "fileId");
            std::string token = getQueryParam(c.query, "token");
            int64_t tNow = monotonicNowMs();
            if (!staged.active || tNow >= staged.expireMs ||
                sessId != staged.sessionId || fileId != staged.fileId || token != staged.token) {
                startResponse(c, buildHttpResponse(403, "Forbidden", "", ""));
                return;
            }
            std::string senderAlias = staged.senderAlias;
            std::string fileName = staged.fileName;
            // Single-use token
            staged.active = false;
            staged.token.clear();

            if (body.size() > kMaxTextBytes || !isValidUtf8Text(body, false)) {
                startResponse(c, buildHttpResponse(403, "Forbidden", "", ""));
                return;
            }
            std::string norm = normalizeRemoteText(body);
            if (norm.empty()) {
                startResponse(c, buildHttpResponse(200, "OK", "", ""));
                return;
            }
            if (activePromptId != 0) {
                startResponse(c, buildHttpResponse(409, "Conflict", "", ""));
                return;
            }

            uint64_t reqId = nextReqId++;
            c.state = ClientState::AwaitingDecision;
            c.requestId = reqId;
            c.respKind = PromptResponseKind::LocalSend200Empty;
            c.sessionId = sessId;
            c.deadlineMs = tNow + kPromptTimeoutMs;
            activePromptId = reqId;
            activePromptSessionId = sessId;

            RemoteTextPrompt prompt;
            prompt.requestId = reqId;
            prompt.source = "LocalSend";
            prompt.senderAlias = senderAlias;
            prompt.fileName = fileName;
            prompt.text = std::move(norm);
            if (mOnPrompt) mOnPrompt(prompt);
            return;
        }

        if (c.method == "POST" && route == "/ls/cancel") {
            std::string sessId = getQueryParam(c.query, "sessionId");
            if (staged.active && (sessId.empty() || sessId == staged.sessionId)) {
                staged.active = false;
                staged.token.clear();
            }
            if (activePromptId != 0 && (sessId.empty() || sessId == activePromptSessionId)) {
                uint64_t cancelledId = activePromptId;
                applyDecision(cancelledId, false, false);
                if (mOnCancel) mOnCancel(cancelledId);
            }
            startResponse(c, buildHttpResponse(200, "OK", "", ""));
            return;
        }

        if (c.method == "GET" && (c.path == "/" || c.path == "/index.html")) {
            startResponse(c, buildHttpResponse(200, "OK", "text/html; charset=utf-8",
                                               buildWebFallbackHtml(mCfg.alias)));
            return;
        }

        if (c.method == "POST" && c.path == "/api/web-send") {
            if (hasBusySession()) {
                startResponse(c, buildHttpResponse(409, "Conflict", "application/json; charset=utf-8",
                                                   "{\"ok\":false,\"error\":\"busy\"}"));
                return;
            }
            std::string rawText;
            std::string senderAlias = c.peerIp;
            std::string ctLower = asciiLower(c.contentType);
            if (ctLower.find("application/x-www-form-urlencoded") != std::string::npos) {
                rawText = getQueryParam(body, "text");
                std::string s = getQueryParam(body, "sender");
                if (!s.empty()) senderAlias = s;
            } else {
                JsonVal root;
                if (JsonParser(body).parse(root) && root.type == JsonVal::Object) {
                    rawText = root.getString("text");
                    std::string s = root.getString("sender");
                    if (!s.empty()) senderAlias = s;
                } else {
                    startResponse(c, buildHttpResponse(400, "Bad Request", "application/json; charset=utf-8",
                                                       "{\"ok\":false,\"error\":\"invalid_json\"}"));
                    return;
                }
            }
            if (rawText.size() > kMaxTextBytes || !isValidUtf8Text(rawText, true)) {
                startResponse(c, buildHttpResponse(400, "Bad Request", "application/json; charset=utf-8",
                                                   "{\"ok\":false,\"error\":\"invalid_text\"}"));
                return;
            }
            std::string norm = normalizeRemoteText(rawText);
            if (norm.empty()) {
                startResponse(c, buildHttpResponse(400, "Bad Request", "application/json; charset=utf-8",
                                                   "{\"ok\":false,\"error\":\"empty_text\"}"));
                return;
            }
            uint64_t reqId = nextReqId++;
            std::string sessId = randomHex(8);
            c.state = ClientState::AwaitingDecision;
            c.requestId = reqId;
            c.respKind = PromptResponseKind::WebJson200;
            c.sessionId = sessId;
            c.deadlineMs = monotonicNowMs() + kPromptTimeoutMs;
            activePromptId = reqId;
            activePromptSessionId = sessId;

            RemoteTextPrompt prompt;
            prompt.requestId = reqId;
            prompt.source = "网页快传";
            prompt.senderAlias = senderAlias;
            prompt.text = std::move(norm);
            if (mOnPrompt) mOnPrompt(prompt);
            return;
        }

        startResponse(c, buildHttpResponse(404, "Not Found", "application/json; charset=utf-8",
                                           "{\"error\":\"not_found\"}"));
    };

    while (!mStopRequested.load(std::memory_order_acquire)) {
        nowMs = monotonicNowMs();

        // Drain user accept/reject decisions first
        processDecisions(false);
        if (mStopRequested.load(std::memory_order_acquire)) break;

        // Refresh active network interface list periodically and on multicast announce
        if (nowMs - lastIfRefreshMs >= kIfRefreshIntervalMs) {
            lastIfRefreshMs = nowMs;
            auto updated = enumerateIpv4Interfaces();
            ifaces.swap(updated);
            std::string newHint = computeHint(ifaces);
            bool changed = false;
            {
                std::lock_guard<std::mutex> lk(mMutex);
                if (mAddrHint != newHint) {
                    mAddrHint = newHint;
                    changed = true;
                }
            }
            if (changed && mOnHint) mOnHint(newHint);
        }

        // Fire due multicast announcements
        if (mUdpFd >= 0) {
            bool shouldAnnounce = false;
            for (auto it = pendingAnnounceTimes.begin(); it != pendingAnnounceTimes.end();) {
                if (nowMs >= *it) {
                    shouldAnnounce = true;
                    it = pendingAnnounceTimes.erase(it);
                } else {
                    ++it;
                }
            }
            if (nextHeartbeatMs >= 0 && nowMs >= nextHeartbeatMs) {
                shouldAnnounce = true;
                nextHeartbeatMs = nowMs + kHeartbeatIntervalMs;
            }
            if (shouldAnnounce && (nowMs - lastAnnounceMs >= kAnnounceThrottleMs || lastAnnounceMs < 0)) {
                sendMulticastAnnounce();
                lastAnnounceMs = nowMs;
            } else if (shouldAnnounce) {
                int64_t nextDue = lastAnnounceMs + kAnnounceThrottleMs;
                if (std::find(pendingAnnounceTimes.begin(), pendingAnnounceTimes.end(), nextDue) ==
                    pendingAnnounceTimes.end()) {
                    pendingAnnounceTimes.push_back(nextDue);
                }
            }
        }

        if (staged.active && nowMs >= staged.expireMs) {
            staged.active = false;
            staged.token.clear();
        }

        // Compute nearest timeout for poll()
        int pollTimeoutMs = 1000;
        auto clampWait = [&](int64_t targetMs) {
            if (targetMs < 0) return;
            int64_t diff = std::max<int64_t>(0, targetMs - nowMs);
            if (diff < pollTimeoutMs) pollTimeoutMs = static_cast<int>(diff);
        };
        for (int64_t t : pendingAnnounceTimes) clampWait(t);
        clampWait(nextHeartbeatMs);
        if (staged.active) clampWait(staged.expireMs);
        for (const auto &c : clients) clampWait(c.deadlineMs);

        std::vector<struct pollfd> pfds;
        pfds.reserve(3 + clients.size());
        size_t wakeIdx = pfds.size();
        pfds.push_back(pollfd{mWakePipe[0], POLLIN, 0});
        size_t tcpIdx = pfds.size();
        pfds.push_back(pollfd{mTcpListenFd, POLLIN, 0});
        size_t udpIdx = static_cast<size_t>(-1);
        if (mUdpFd >= 0) {
            udpIdx = pfds.size();
            pfds.push_back(pollfd{mUdpFd, POLLIN, 0});
        }
        size_t clientBaseIdx = pfds.size();
        for (const auto &c : clients) {
            short ev = POLLERR | POLLHUP;
            if (c.state == ClientState::ReadingRequest || c.state == ClientState::AwaitingDecision) {
                ev |= POLLIN;
            } else if (c.state == ClientState::WritingResponse) {
                ev |= POLLOUT;
            }
            pfds.push_back(pollfd{c.fd, ev, 0});
        }

        int prc = poll(pfds.data(), static_cast<nfds_t>(pfds.size()), pollTimeoutMs);
        if (prc < 0) {
            if (errno == EINTR) continue;
            break;
        }

        if (pfds[wakeIdx].revents & POLLIN) {
            char drain[64];
            while (read(mWakePipe[0], drain, sizeof(drain)) > 0) {}
        }

        // Drain queued decisions right after wakeup before closing on stop
        processDecisions(false);
        if (mStopRequested.load(std::memory_order_acquire)) break;

        // Accept incoming TCP connections
        if (pfds[tcpIdx].revents & POLLIN) {
            for (;;) {
                struct sockaddr_in caddr{};
                socklen_t clen = sizeof(caddr);
                int cfd = accept(mTcpListenFd, reinterpret_cast<struct sockaddr *>(&caddr), &clen);
                if (cfd < 0) break;
                if (clients.size() >= kMaxClients) {
                    close(cfd);
                    continue;
                }
                setFdNonBlockAndCloexec(cfd);
                char ipBuf[INET_ADDRSTRLEN]{};
                inet_ntop(AF_INET, &caddr.sin_addr, ipBuf, sizeof(ipBuf));
                ClientConn cc;
                cc.fd = cfd;
                cc.peerIp = ipBuf;
                cc.state = ClientState::ReadingRequest;
                cc.deadlineMs = monotonicNowMs() + kClientIdleTimeoutMs;
                clients.push_back(std::move(cc));
            }
        }

        // Process UDP multicast discovery packets
        if (udpIdx != static_cast<size_t>(-1) && (pfds[udpIdx].revents & POLLIN)) {
            for (;;) {
                char ubuf[4096];
                struct sockaddr_in uaddr{};
                socklen_t ulen = sizeof(uaddr);
                ssize_t n = recvfrom(mUdpFd, ubuf, sizeof(ubuf), 0,
                                     reinterpret_cast<struct sockaddr *>(&uaddr), &ulen);
                if (n <= 0) break;
                std::string rawMsg(ubuf, static_cast<size_t>(n));
                JsonVal jv;
                if (!JsonParser(rawMsg).parse(jv) || jv.type != JsonVal::Object) continue;
                std::string fp = jv.getString("fingerprint");
                if (fp.empty() || fp == mFingerprint) continue;

                // Ignore only explicit boolean false; modern LocalSend v2.2 omits announce field.
                if (const JsonVal *ann = jv.get("announce"); ann && ann->type == JsonVal::Bool && !ann->boolVal) {
                    continue;
                }
                if (const JsonVal *ann2 = jv.get("announcement"); ann2 && ann2->type == JsonVal::Bool && !ann2->boolVal) {
                    continue;
                }

                // Refresh interface list if peer arrived before periodic refresh
                int64_t tNow = monotonicNowMs();
                int64_t targetAnn = (tNow - lastAnnounceMs >= kAnnounceThrottleMs)
                                        ? tNow
                                        : (lastAnnounceMs + kAnnounceThrottleMs);
                if (std::find(pendingAnnounceTimes.begin(), pendingAnnounceTimes.end(), targetAnn) ==
                    pendingAnnounceTimes.end()) {
                    pendingAnnounceTimes.push_back(targetAnn);
                }

                std::string peerProto = asciiLower(jv.getString("protocol"));
                int64_t peerPort = jv.getInt("port", 0);
                if (peerProto == "http" && peerPort > 0 && peerPort <= 65535) {
                    char pIp[INET_ADDRSTRLEN]{};
                    if (inet_ntop(AF_INET, &uaddr.sin_addr, pIp, sizeof(pIp))) {
                        sendRegisterProbeHttp(pIp, static_cast<uint16_t>(peerPort), buildRegisterJson());
                    }
                }
            }
        }

        // Process existing clients (only up to pre-accept clientBaseIdx + size)
        nowMs = monotonicNowMs();
        for (size_t i = 0; i < clients.size();) {
            bool polled = (clientBaseIdx + i < pfds.size() && pfds[clientBaseIdx + i].fd == clients[i].fd);
            short rev = polled ? pfds[clientBaseIdx + i].revents : 0;
            ClientConn &c = clients[i];
            bool closeClient = false;

            if (nowMs >= c.deadlineMs) {
                if (c.state == ClientState::AwaitingDecision) {
                    uint64_t timedOutId = c.requestId;
                    if (activePromptId == timedOutId) {
                        activePromptId = 0;
                        activePromptSessionId.clear();
                    }
                    if (mOnCancel) mOnCancel(timedOutId);
                }
                closeClient = true;
            } else if (c.state == ClientState::AwaitingDecision) {
                if (rev & (POLLHUP | POLLERR)) {
                    closeClient = true;
                } else if (rev & POLLIN) {
                    char tmp = 0;
                    ssize_t r = recv(c.fd, &tmp, 1, MSG_PEEK);
                    if (r == 0 || (r < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)) {
                        closeClient = true;
                    }
                }
                if (closeClient) {
                    uint64_t droppedId = c.requestId;
                    if (activePromptId == droppedId) {
                        activePromptId = 0;
                        activePromptSessionId.clear();
                    }
                    if (mOnCancel) mOnCancel(droppedId);
                }
            } else if (c.state == ClientState::ReadingRequest && (rev & (POLLIN | POLLHUP | POLLERR))) {
                char buf[4096];
                bool eof = false;
                for (;;) {
                    ssize_t n = recv(c.fd, buf, sizeof(buf), 0);
                    if (n > 0) {
                        c.readBuf.append(buf, static_cast<size_t>(n));
                        if (c.readBuf.size() > kMaxHeaderBytes + kMaxBodyBytes) {
                            startResponse(c, buildHttpResponse(413, "Payload Too Large", "", ""));
                            break;
                        }
                    } else if (n == 0) {
                        eof = true;
                        break;
                    } else {
                        if (errno == EINTR) continue;
                        if (errno != EAGAIN && errno != EWOULDBLOCK) eof = true;
                        break;
                    }
                }

                if (c.state == ClientState::ReadingRequest) {
                    if (!c.headerParsed) {
                        size_t sep = c.readBuf.find("\r\n\r\n");
                        if (sep == std::string::npos) {
                            if (c.readBuf.size() > kMaxHeaderBytes) {
                                startResponse(c, buildHttpResponse(431, "Request Header Fields Too Large", "", ""));
                            } else if (eof) {
                                closeClient = true;
                            }
                        } else {
                            c.headerParsed = true;
                            c.bodyStartOffset = sep + 4;
                            std::string hdrStr = c.readBuf.substr(0, sep);
                            size_t lineEnd = hdrStr.find("\r\n");
                            std::string reqLine = (lineEnd == std::string::npos) ? hdrStr : hdrStr.substr(0, lineEnd);
                            size_t sp1 = reqLine.find(' ');
                            size_t sp2 = (sp1 == std::string::npos) ? std::string::npos : reqLine.find(' ', sp1 + 1);
                            if (sp1 == std::string::npos || sp2 == std::string::npos) {
                                startResponse(c, buildHttpResponse(400, "Bad Request", "", ""));
                            } else {
                                c.method = reqLine.substr(0, sp1);
                                std::string rawTarget = reqLine.substr(sp1 + 1, sp2 - sp1 - 1);
                                size_t qPos = rawTarget.find('?');
                                c.path = (qPos == std::string::npos) ? rawTarget : rawTarget.substr(0, qPos);
                                c.query = (qPos == std::string::npos) ? std::string() : rawTarget.substr(qPos + 1);

                                size_t hpos = (lineEnd == std::string::npos) ? hdrStr.size() : (lineEnd + 2);
                                while (hpos < hdrStr.size()) {
                                    size_t nextL = hdrStr.find("\r\n", hpos);
                                    std::string hl = (nextL == std::string::npos) ? hdrStr.substr(hpos) : hdrStr.substr(hpos, nextL - hpos);
                                    size_t col = hl.find(':');
                                    if (col != std::string::npos) {
                                        std::string hn = asciiLower(hl.substr(0, col));
                                        std::string hv = hl.substr(col + 1);
                                        size_t firstNonWs = hv.find_first_not_of(" \t");
                                        if (firstNonWs != std::string::npos) hv.erase(0, firstNonWs);
                                        if (hn == "content-length") {
                                            c.contentLength = static_cast<size_t>(std::strtoull(hv.c_str(), nullptr, 10));
                                        } else if (hn == "transfer-encoding" && asciiLower(hv).find("chunked") != std::string::npos) {
                                            c.chunked = true;
                                        } else if (hn == "content-type") {
                                            c.contentType = hv;
                                        }
                                    }
                                    if (nextL == std::string::npos) break;
                                    hpos = nextL + 2;
                                }

                                if (c.contentLength > kMaxBodyBytes) {
                                    startResponse(c, buildHttpResponse(413, "Payload Too Large", "", ""));
                                }
                            }
                        }
                    }

                    if (c.state == ClientState::ReadingRequest && c.headerParsed) {
                        std::string rawTail = c.readBuf.substr(c.bodyStartOffset);
                        if (c.chunked) {
                            std::string decoded;
                            bool tooLarge = false;
                            if (tryDecodeChunkedBody(rawTail, kMaxBodyBytes, decoded, tooLarge)) {
                                handleCompleteRequest(c, decoded);
                            } else if (tooLarge) {
                                startResponse(c, buildHttpResponse(413, "Payload Too Large", "", ""));
                            } else if (eof) {
                                startResponse(c, buildHttpResponse(400, "Bad Request", "", ""));
                            }
                        } else {
                            if (rawTail.size() >= c.contentLength) {
                                handleCompleteRequest(c, rawTail.substr(0, c.contentLength));
                            } else if (eof) {
                                closeClient = true;
                            }
                        }
                    }
                }
            }

            if (!closeClient && c.state == ClientState::WritingResponse) {
                while (c.writeOffset < c.writeBuf.size()) {
                    ssize_t n = send(c.fd, c.writeBuf.data() + c.writeOffset,
                                     c.writeBuf.size() - c.writeOffset, MSG_NOSIGNAL);
                    if (n > 0) {
                        c.writeOffset += static_cast<size_t>(n);
                    } else if (n < 0 && errno == EINTR) {
                        continue;
                    } else if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
                        break;
                    } else {
                        closeClient = true;
                        break;
                    }
                }
                if (!closeClient && c.writeOffset >= c.writeBuf.size()) {
                    shutdown(c.fd, SHUT_WR);
                    closeClient = true;
                }
            }

            if (closeClient) {
                close(c.fd);
                clients.erase(clients.begin() + static_cast<ptrdiff_t>(i));
            } else {
                ++i;
            }
        }
    }

    // Critical race prevention: flush all queued accept/reject decisions synchronously
    // (e.g. when [填入并确定] closes IME and immediately stops the receiver) before closing fds.
    processDecisions(true);
    for (auto &c : clients) {
        if (c.state == ClientState::AwaitingDecision) {
            std::string rejectResp =
                (c.respKind == PromptResponseKind::WebJson200)
                    ? buildHttpResponse(403, "Forbidden", "application/json; charset=utf-8",
                                        "{\"ok\":false,\"error\":\"closed\"}")
                    : buildHttpResponse(403, "Forbidden", "", "");
            writeAllBestEffort(c.fd, rejectResp);
        } else if (c.state == ClientState::WritingResponse && c.writeOffset < c.writeBuf.size()) {
            writeAllBestEffort(c.fd, c.writeBuf.substr(c.writeOffset));
        }
        close(c.fd);
    }
    clients.clear();
}

} // namespace ime
} // namespace openfalcon
