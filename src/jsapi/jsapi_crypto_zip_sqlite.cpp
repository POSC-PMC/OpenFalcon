// SPDX-License-Identifier: MIT
#include "jsapi_internal.h"
#include "jquick/jquick_abi.h"
#include "openfalcon/dom_bridge.h"
#include "openfalcon/guardrail.h"
#include "openfalcon/pkg_manager.h"
#include "openfalcon/platform_config.h"
#include "openfalcon/renderer.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <deque>
#include <dirent.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <fstream>
#include <iomanip>
#include <memory>
#include <mutex>
#include <poll.h>
#include <sstream>
#include <string>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/types.h>
#include <thread>
#include <unistd.h>
#include <unordered_map>
#include <vector>
#include <zlib.h>

namespace openfalcon::jsapi_internal {
// ======================= "crypto" module (RFC 1321 MD5 + Hash class) =======================
struct Md5Ctx {
    uint32_t state[4];
    uint64_t countBytes;
    uint8_t buffer[64];

    void init() {
        state[0] = 0x67452301U;
        state[1] = 0xefcdab89U;
        state[2] = 0x98badcfeU;
        state[3] = 0x10325476U;
        countBytes = 0;
        memset(buffer, 0, sizeof(buffer));
    }

    static uint32_t rotl(uint32_t x, uint32_t n) { return (x << n) | (x >> (32U - n)); }

    void transform(const uint8_t block[64]) {
        static const uint32_t kS[64] = {
            7,12,17,22,7,12,17,22,7,12,17,22,7,12,17,22,
            5, 9,14,20,5, 9,14,20,5, 9,14,20,5, 9,14,20,
            4,11,16,23,4,11,16,23,4,11,16,23,4,11,16,23,
            6,10,15,21,6,10,15,21,6,10,15,21,6,10,15,21
        };
        static const uint32_t kT[64] = {
            0xd76aa478U,0xe8c7b756U,0x242070dbU,0xc1bdceeeU,0xf57c0fafU,0x4787c62aU,0xa8304613U,0xfd469501U,
            0x698098d8U,0x8b44f7afU,0xffff5bb1U,0x895cd7beU,0x6b901122U,0xfd987193U,0xa679438eU,0x49b40821U,
            0xf61e2562U,0xc040b340U,0x265e5a51U,0xe9b6c7aaU,0xd62f105dU,0x02441453U,0xd8a1e681U,0xe7d3fbc8U,
            0x21e1cde6U,0xc33707d6U,0xf4d50d87U,0x455a14edU,0xa9e3e905U,0xfcefa3f8U,0x676f02d9U,0x8d2a4c8aU,
            0xfffa3942U,0x8771f681U,0x6d9d6122U,0xfde5380cU,0xa4beea44U,0x4bdecfa9U,0xf6bb4b60U,0xbebfbc70U,
            0x289b7ec6U,0xeaa127faU,0xd4ef3085U,0x04881d05U,0xd9d4d039U,0xe6db99e5U,0x1fa27cf8U,0xc4ac5665U,
            0xf4292244U,0x432aff97U,0xab9423a7U,0xfc93a039U,0x655b59c3U,0x8f0ccc92U,0xffeff47dU,0x85845dd1U,
            0x6fa87e4fU,0xfe2ce6e0U,0xa3014314U,0x4e0811a1U,0xf7537e82U,0xbd3af235U,0x2ad7d2bbU,0xeb86d391U
        };
        uint32_t m[16];
        for (int i = 0; i < 16; ++i) {
            m[i] = static_cast<uint32_t>(block[i * 4]) |
                   (static_cast<uint32_t>(block[i * 4 + 1]) << 8) |
                   (static_cast<uint32_t>(block[i * 4 + 2]) << 16) |
                   (static_cast<uint32_t>(block[i * 4 + 3]) << 24);
        }
        uint32_t a = state[0], b = state[1], c = state[2], d = state[3];
        for (uint32_t i = 0; i < 64; ++i) {
            uint32_t f = 0, g = 0;
            if (i < 16) {
                f = (b & c) | ((~b) & d);
                g = i;
            } else if (i < 32) {
                f = (d & b) | ((~d) & c);
                g = (5U * i + 1U) % 16U;
            } else if (i < 48) {
                f = b ^ c ^ d;
                g = (3U * i + 5U) % 16U;
            } else {
                f = c ^ (b | (~d));
                g = (7U * i) % 16U;
            }
            uint32_t nextD = d;
            d = c;
            c = b;
            b = b + rotl(a + f + kT[i] + m[g], kS[i]);
            a = nextD;
        }
        state[0] += a;
        state[1] += b;
        state[2] += c;
        state[3] += d;
    }

    void update(const uint8_t *data, size_t len) {
        size_t idx = static_cast<size_t>(countBytes & 63U);
        countBytes += len;
        size_t i = 0;
        if (idx > 0 && idx + len >= 64U) {
            size_t part = 64U - idx;
            memcpy(buffer + idx, data, part);
            transform(buffer);
            i = part;
            idx = 0;
        }
        while (i + 64U <= len) {
            transform(data + i);
            i += 64U;
        }
        if (i < len) {
            memcpy(buffer + idx, data + i, len - i);
        }
    }

    void finalRaw(uint8_t out[16]) {
        uint64_t totalBits = countBytes * 8ULL;
        uint8_t pad = 0x80;
        update(&pad, 1);
        uint8_t zero = 0x00;
        while ((countBytes & 63U) != 56U) update(&zero, 1);
        uint8_t lenBytes[8];
        for (int i = 0; i < 8; ++i) lenBytes[i] = static_cast<uint8_t>((totalBits >> (8 * i)) & 0xffU);
        update(lenBytes, 8);
        for (int i = 0; i < 4; ++i) {
            uint32_t w = state[i];
            for (int b = 0; b < 4; ++b) {
                out[i * 4 + b] = static_cast<uint8_t>((w >> (8 * b)) & 0xffU);
            }
        }
    }

    std::string finalHex() {
        uint8_t raw[16];
        finalRaw(raw);
        static const char kHex[] = "0123456789abcdef";
        std::string out(32, '0');
        for (int i = 0; i < 16; ++i) {
            out[i * 2] = kHex[(raw[i] >> 4) & 0xf];
            out[i * 2 + 1] = kHex[raw[i] & 0xf];
        }
        return out;
    }
};

struct Sha1Ctx {
    uint32_t state[5];
    uint64_t countBytes;
    uint8_t buffer[64];

    void init() {
        state[0] = 0x67452301U;
        state[1] = 0xEFCDAB89U;
        state[2] = 0x98BADCFEU;
        state[3] = 0x10325476U;
        state[4] = 0xC3D2E1F0U;
        countBytes = 0;
        memset(buffer, 0, sizeof(buffer));
    }

    static uint32_t rotl(uint32_t x, uint32_t n) { return (x << n) | (x >> (32U - n)); }

    void transform(const uint8_t block[64]) {
        uint32_t w[80];
        for (int i = 0; i < 16; ++i) {
            w[i] = (static_cast<uint32_t>(block[i * 4]) << 24) |
                   (static_cast<uint32_t>(block[i * 4 + 1]) << 16) |
                   (static_cast<uint32_t>(block[i * 4 + 2]) << 8) |
                   static_cast<uint32_t>(block[i * 4 + 3]);
        }
        for (int i = 16; i < 80; ++i) {
            w[i] = rotl(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);
        }
        uint32_t a = state[0], b = state[1], c = state[2], d = state[3], e = state[4];
        for (int i = 0; i < 80; ++i) {
            uint32_t f = 0, k = 0;
            if (i < 20) {
                f = (b & c) | ((~b) & d);
                k = 0x5A827999U;
            } else if (i < 40) {
                f = b ^ c ^ d;
                k = 0x6ED9EBA1U;
            } else if (i < 60) {
                f = (b & c) | (b & d) | (c & d);
                k = 0x8F1BBCDCU;
            } else {
                f = b ^ c ^ d;
                k = 0xCA62C1D6U;
            }
            uint32_t tmp = rotl(a, 5) + f + e + k + w[i];
            e = d;
            d = c;
            c = rotl(b, 30);
            b = a;
            a = tmp;
        }
        state[0] += a;
        state[1] += b;
        state[2] += c;
        state[3] += d;
        state[4] += e;
    }

    void update(const uint8_t *data, size_t len) {
        size_t idx = static_cast<size_t>(countBytes & 63U);
        countBytes += len;
        size_t i = 0;
        if (idx > 0 && idx + len >= 64U) {
            size_t part = 64U - idx;
            memcpy(buffer + idx, data, part);
            transform(buffer);
            i = part;
            idx = 0;
        }
        while (i + 64U <= len) {
            transform(data + i);
            i += 64U;
        }
        if (i < len) {
            memcpy(buffer + idx, data + i, len - i);
        }
    }

    void finalRaw(uint8_t out[20]) {
        uint64_t totalBits = countBytes * 8ULL;
        uint8_t pad = 0x80;
        update(&pad, 1);
        uint8_t zero = 0x00;
        while ((countBytes & 63U) != 56U) update(&zero, 1);
        uint8_t lenBytes[8];
        for (int i = 0; i < 8; ++i) lenBytes[i] = static_cast<uint8_t>((totalBits >> (56 - 8 * i)) & 0xffU);
        update(lenBytes, 8);
        for (int i = 0; i < 5; ++i) {
            out[i * 4] = static_cast<uint8_t>((state[i] >> 24) & 0xffU);
            out[i * 4 + 1] = static_cast<uint8_t>((state[i] >> 16) & 0xffU);
            out[i * 4 + 2] = static_cast<uint8_t>((state[i] >> 8) & 0xffU);
            out[i * 4 + 3] = static_cast<uint8_t>(state[i] & 0xffU);
        }
    }
};

struct Sha256Ctx {
    uint32_t state[8];
    uint64_t countBytes;
    uint8_t buffer[64];

    void init() {
        state[0] = 0x6a09e667U; state[1] = 0xbb67ae85U;
        state[2] = 0x3c6ef372U; state[3] = 0xa54ff53aU;
        state[4] = 0x510e527fU; state[5] = 0x9b05688cU;
        state[6] = 0x1f83d9abU; state[7] = 0x5be0cd19U;
        countBytes = 0;
        memset(buffer, 0, sizeof(buffer));
    }

    static uint32_t rotr(uint32_t x, uint32_t n) { return (x >> n) | (x << (32U - n)); }

    void transform(const uint8_t block[64]) {
        static const uint32_t kK[64] = {
            0x428a2f98U,0x71374491U,0xb5c0fbcfU,0xe9b5dba5U,0x3956c25bU,0x59f111f1U,0x923f82a4U,0xab1c5ed5U,
            0xd807aa98U,0x12835b01U,0x243185beU,0x550c7dc3U,0x72be5d74U,0x80deb1feU,0x9bdc06a7U,0xc19bf174U,
            0xe49b69c1U,0xefbe4786U,0x0fc19dc6U,0x240ca1ccU,0x2de92c6fU,0x4a7484aaU,0x5cb0a9dcU,0x76f988daU,
            0x983e5152U,0xa831c66dU,0xb00327c8U,0xbf597fc7U,0xc6e00bf3U,0xd5a79147U,0x06ca6351U,0x14292967U,
            0x27b70a85U,0x2e1b2138U,0x4d2c6dfcU,0x53380d13U,0x650a7354U,0x766a0abbU,0x81c2c92eU,0x92722c85U,
            0xa2bfe8a1U,0xa81a664bU,0xc24b8b70U,0xc76c51a3U,0xd192e819U,0xd6990624U,0xf40e3585U,0x106aa070U,
            0x19a4c116U,0x1e376c08U,0x2748774cU,0x34b0bcb5U,0x391c0cb3U,0x4ed8aa4aU,0x5b9cca4fU,0x682e6ff3U,
            0x748f82eeU,0x78a5636fU,0x84c87814U,0x8cc70208U,0x90befffaU,0xa4506cebU,0xbef9a3f7U,0xc67178f2U,
        };
        uint32_t w[64];
        for (int i = 0; i < 16; ++i) {
            w[i] = (static_cast<uint32_t>(block[i * 4]) << 24) |
                   (static_cast<uint32_t>(block[i * 4 + 1]) << 16) |
                   (static_cast<uint32_t>(block[i * 4 + 2]) << 8) |
                   static_cast<uint32_t>(block[i * 4 + 3]);
        }
        for (int i = 16; i < 64; ++i) {
            uint32_t s0 = rotr(w[i - 15], 7) ^ rotr(w[i - 15], 18) ^ (w[i - 15] >> 3);
            uint32_t s1 = rotr(w[i - 2], 17) ^ rotr(w[i - 2], 19) ^ (w[i - 2] >> 10);
            w[i] = w[i - 16] + s0 + w[i - 7] + s1;
        }
        uint32_t a = state[0], b = state[1], c = state[2], d = state[3];
        uint32_t e = state[4], f = state[5], g = state[6], h = state[7];
        for (int i = 0; i < 64; ++i) {
            uint32_t S1 = rotr(e, 6) ^ rotr(e, 11) ^ rotr(e, 25);
            uint32_t ch = (e & f) ^ ((~e) & g);
            uint32_t temp1 = h + S1 + ch + kK[i] + w[i];
            uint32_t S0 = rotr(a, 2) ^ rotr(a, 13) ^ rotr(a, 22);
            uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
            uint32_t temp2 = S0 + maj;
            h = g; g = f; f = e; e = d + temp1;
            d = c; c = b; b = a; a = temp1 + temp2;
        }
        state[0] += a; state[1] += b; state[2] += c; state[3] += d;
        state[4] += e; state[5] += f; state[6] += g; state[7] += h;
    }

    void update(const uint8_t *data, size_t len) {
        size_t idx = static_cast<size_t>(countBytes & 63U);
        countBytes += len;
        size_t i = 0;
        if (idx > 0 && idx + len >= 64U) {
            size_t part = 64U - idx;
            memcpy(buffer + idx, data, part);
            transform(buffer);
            i = part;
            idx = 0;
        }
        while (i + 64U <= len) {
            transform(data + i);
            i += 64U;
        }
        if (i < len) {
            memcpy(buffer + idx, data + i, len - i);
        }
    }

    void finalRaw(uint8_t out[32]) {
        uint64_t totalBits = countBytes * 8ULL;
        uint8_t pad = 0x80;
        update(&pad, 1);
        uint8_t zero = 0x00;
        while ((countBytes & 63U) != 56U) update(&zero, 1);
        uint8_t lenBytes[8];
        for (int i = 0; i < 8; ++i) lenBytes[i] = static_cast<uint8_t>((totalBits >> (56 - 8 * i)) & 0xffU);
        update(lenBytes, 8);
        for (int i = 0; i < 8; ++i) {
            out[i * 4] = static_cast<uint8_t>((state[i] >> 24) & 0xffU);
            out[i * 4 + 1] = static_cast<uint8_t>((state[i] >> 16) & 0xffU);
            out[i * 4 + 2] = static_cast<uint8_t>((state[i] >> 8) & 0xffU);
            out[i * 4 + 3] = static_cast<uint8_t>(state[i] & 0xffU);
        }
    }
};

static std::string bytesToHex(const uint8_t *data, size_t len) {
    static const char kHex[] = "0123456789abcdef";
    std::string out(len * 2, '0');
    for (size_t i = 0; i < len; ++i) {
        out[i * 2] = kHex[(data[i] >> 4) & 0xf];
        out[i * 2 + 1] = kHex[data[i] & 0xf];
    }
    return out;
}

static std::string bytesToBase64(const uint8_t *data, size_t len) {
    static const char kB64[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    out.reserve(((len + 2) / 3) * 4);
    for (size_t i = 0; i < len; i += 3) {
        uint32_t b0 = data[i];
        bool has1 = (i + 1) < len;
        bool has2 = (i + 2) < len;
        uint32_t b1 = has1 ? data[i + 1] : 0;
        uint32_t b2 = has2 ? data[i + 2] : 0;
        uint32_t t = (b0 << 16) | (b1 << 8) | b2;
        out.push_back(kB64[(t >> 18) & 0x3f]);
        out.push_back(kB64[(t >> 12) & 0x3f]);
        out.push_back(has1 ? kB64[(t >> 6) & 0x3f] : '=');
        out.push_back(has2 ? kB64[t & 0x3f] : '=');
    }
    return out;
}

static JSValue encodeDigestValue(JSContext *ctx, const uint8_t *raw, size_t len, const std::string &enc) {
    if (enc == "buffer" || enc == "arraybuffer" || enc == "binary") {
        return JS_NewArrayBufferCopy(ctx, raw, len);
    }
    if (enc == "base64") {
        std::string b64 = bytesToBase64(raw, len);
        return JS_NewStringLen(ctx, b64.data(), b64.size());
    }
    std::string hex = bytesToHex(raw, len);
    return JS_NewStringLen(ctx, hex.data(), hex.size());
}

static std::string normalizeHashAlg(const std::string &raw) {
    std::string out;
    for (unsigned char ch : raw) {
        if (ch == '-' || ch == '_') continue;
        out.push_back(static_cast<char>(std::tolower(ch)));
    }
    if (out == "sha1" || out == "sha256" || out == "md5") return out;
    return "md5";
}

static JSClassID g_hashClassId = 0;
struct HashWrap {
    std::string alg = "md5";
    Md5Ctx md5;
    Sha1Ctx sha1;
    Sha256Ctx sha256;

    void init(const std::string &a) {
        alg = normalizeHashAlg(a);
        md5.init();
        sha1.init();
        sha256.init();
    }

    void update(const uint8_t *data, size_t len) {
        if (alg == "sha256") sha256.update(data, len);
        else if (alg == "sha1") sha1.update(data, len);
        else md5.update(data, len);
    }

    size_t finishCopy(uint8_t out[32]) const {
        if (alg == "sha256") {
            Sha256Ctx c = sha256;
            c.finalRaw(out);
            return 32;
        }
        if (alg == "sha1") {
            Sha1Ctx c = sha1;
            c.finalRaw(out);
            return 20;
        }
        Md5Ctx c = md5;
        c.finalRaw(out);
        return 16;
    }
};
static void hashFinalizer(JSRuntime *, JSValue val) {
    if (auto *hw = static_cast<HashWrap *>(JS_GetOpaque(val, g_hashClassId))) delete hw;
}
static JSClassDef g_hashClassDef = {"Hash", hashFinalizer, nullptr, nullptr, nullptr};

static void ensureHashClassRegistered(JSContext *ctx) {
    if (g_hashClassId == 0) JS_NewClassID(&g_hashClassId);
    JSRuntime *rt = JS_GetRuntime(ctx);
    if (!JS_IsRegisteredClass(rt, g_hashClassId)) {
        JS_NewClass(rt, g_hashClassId, &g_hashClassDef);
    }
}

static bool computeFileHashRaw(const std::string &path, const std::string &alg, uint8_t out[32], size_t &outLen) {
    std::ifstream ifs(path, std::ios::binary);
    if (!ifs) return false;
    HashWrap hw;
    hw.init(alg);
    uint8_t buf[16384];
    while (ifs) {
        ifs.read(reinterpret_cast<char *>(buf), sizeof(buf));
        std::streamsize n = ifs.gcount();
        if (n > 0) hw.update(buf, static_cast<size_t>(n));
    }
    outLen = hw.finishCopy(out);
    return true;
}

static void hmacSha256Raw(const uint8_t *key, size_t keyLen, const uint8_t *data, size_t dataLen, uint8_t out[32]) {
    uint8_t kBlock[64];
    memset(kBlock, 0, sizeof(kBlock));
    if (keyLen > 64) {
        Sha256Ctx kc;
        kc.init();
        kc.update(key, keyLen);
        kc.finalRaw(kBlock);
    } else if (keyLen > 0) {
        memcpy(kBlock, key, keyLen);
    }
    uint8_t iPad[64], oPad[64];
    for (int i = 0; i < 64; ++i) {
        iPad[i] = static_cast<uint8_t>(kBlock[i] ^ 0x36U);
        oPad[i] = static_cast<uint8_t>(kBlock[i] ^ 0x5cU);
    }
    uint8_t inner[32];
    Sha256Ctx ic;
    ic.init();
    ic.update(iPad, 64);
    if (dataLen > 0) ic.update(data, dataLen);
    ic.finalRaw(inner);

    Sha256Ctx oc;
    oc.init();
    oc.update(oPad, 64);
    oc.update(inner, 32);
    oc.finalRaw(out);
}

static JSValue hashOneShotImpl(JSContext *ctx, const std::string &alg, int argc, JSValueConst *argv) {
    HashWrap hw;
    hw.init(alg);
    if (argc >= 1 && !JS_IsUndefined(argv[0]) && !JS_IsNull(argv[0])) {
        const uint8_t *ptr = nullptr;
        size_t len = 0;
        std::string tmp;
        const char *cstr = nullptr;
        if (extractBinaryData(ctx, argv[0], &ptr, &len, tmp, cstr)) {
            if (len > 0) hw.update(ptr, len);
            if (cstr) JS_FreeCString(ctx, cstr);
        }
    }
    std::string enc = "hex";
    if (argc >= 2 && JS_IsString(argv[1])) {
        const char *es = JS_ToCString(ctx, argv[1]);
        if (es) { enc = es; JS_FreeCString(ctx, es); }
    }
    uint8_t raw[32];
    size_t rawLen = hw.finishCopy(raw);
    return encodeDigestValue(ctx, raw, rawLen, enc);
}

JSValue js_crypto_md5(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    return hashOneShotImpl(ctx, "md5", argc, argv);
}

JSValue js_crypto_sha1(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    return hashOneShotImpl(ctx, "sha1", argc, argv);
}

JSValue js_crypto_sha256(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    return hashOneShotImpl(ctx, "sha256", argc, argv);
}

JSValue js_crypto_hmacSha256(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    if (argc < 2) return JS_NewString(ctx, "");
    const uint8_t *kPtr = nullptr, *dPtr = nullptr;
    size_t kLen = 0, dLen = 0;
    std::string kTmp, dTmp;
    const char *kCstr = nullptr, *dCstr = nullptr;
    if (!extractBinaryData(ctx, argv[0], &kPtr, &kLen, kTmp, kCstr)) {
        return JS_NewString(ctx, "");
    }
    if (!extractBinaryData(ctx, argv[1], &dPtr, &dLen, dTmp, dCstr)) {
        if (kCstr) JS_FreeCString(ctx, kCstr);
        return JS_NewString(ctx, "");
    }
    uint8_t out[32];
    hmacSha256Raw(kPtr, kLen, dPtr, dLen, out);
    if (kCstr) JS_FreeCString(ctx, kCstr);
    if (dCstr) JS_FreeCString(ctx, dCstr);

    std::string enc = "hex";
    if (argc >= 3 && JS_IsString(argv[2])) {
        const char *es = JS_ToCString(ctx, argv[2]);
        if (es) { enc = es; JS_FreeCString(ctx, es); }
    }
    return encodeDigestValue(ctx, out, 32, enc);
}

JSValue js_crypto_randomBytes(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    int32_t n = 16;
    if (argc >= 1) JS_ToInt32(ctx, &n, argv[0]);
    n = std::clamp<int32_t>(n, 0, 65536);
    std::vector<uint8_t> buf(static_cast<size_t>(n), 0);
    if (n > 0) {
        int fd = ::open("/dev/urandom", O_RDONLY | O_CLOEXEC);
        size_t got = 0;
        if (fd >= 0) {
            while (got < buf.size()) {
                ssize_t r = ::read(fd, buf.data() + got, buf.size() - got);
                if (r <= 0) break;
                got += static_cast<size_t>(r);
            }
            ::close(fd);
        }
        if (got < buf.size()) {
            uint64_t seed = static_cast<uint64_t>(std::time(nullptr)) ^
                            static_cast<uint64_t>(reinterpret_cast<uintptr_t>(ctx));
            for (size_t i = got; i < buf.size(); ++i) {
                seed = seed * 6364136223846793005ULL + 1442695040888963407ULL;
                buf[i] = static_cast<uint8_t>((seed >> 32) & 0xffU);
            }
        }
    }
    return JS_NewArrayBufferCopy(ctx, buf.data(), buf.size());
}

JSValue js_crypto_randomUUID(JSContext *ctx, JSValueConst, int, JSValueConst *) {
    uint8_t b[16] = {};
    int fd = ::open("/dev/urandom", O_RDONLY | O_CLOEXEC);
    if (fd >= 0) {
        size_t got = 0;
        while (got < sizeof(b)) {
            ssize_t r = ::read(fd, b + got, sizeof(b) - got);
            if (r <= 0) break;
            got += static_cast<size_t>(r);
        }
        ::close(fd);
    }
    b[6] = static_cast<uint8_t>((b[6] & 0x0fU) | 0x40U);
    b[8] = static_cast<uint8_t>((b[8] & 0x3fU) | 0x80U);
    char out[40];
    snprintf(out, sizeof(out),
             "%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x",
             b[0], b[1], b[2], b[3], b[4], b[5], b[6], b[7],
             b[8], b[9], b[10], b[11], b[12], b[13], b[14], b[15]);
    return JS_NewString(ctx, out);
}

JSValue js_crypto_hashFile(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    if (argc < 1) return makeRejectedPromise(ctx, "hashFile: missing path");
    std::string raw = extractFsPathArg(ctx, argv[0]);
    std::string p = resolveFsPath(ctx, raw, false);
    std::string alg = "md5";
    if (argc >= 2 && JS_IsString(argv[1])) {
        const char *as = JS_ToCString(ctx, argv[1]);
        if (as) { alg = as; JS_FreeCString(ctx, as); }
    }
    uint8_t rawHash[32];
    size_t rawLen = 0;
    if (!computeFileHashRaw(p, alg, rawHash, rawLen)) {
        return makeRejectedPromise(ctx, "ENOENT: cannot hash file: " + raw);
    }
    std::string hex = bytesToHex(rawHash, rawLen);
    return makeResolvedPromise(ctx, JS_NewString(ctx, hex.c_str()));
}

JSValue js_hash_update(JSContext *ctx, JSValueConst thisVal, int argc, JSValueConst *argv) {
    auto *hw = static_cast<HashWrap *>(JS_GetOpaque(thisVal, g_hashClassId));
    if (hw && argc >= 1 && !JS_IsUndefined(argv[0]) && !JS_IsNull(argv[0])) {
        const uint8_t *ptr = nullptr;
        size_t len = 0;
        std::string tmp;
        const char *cstr = nullptr;
        if (extractBinaryData(ctx, argv[0], &ptr, &len, tmp, cstr)) {
            if (len > 0) hw->update(ptr, len);
            if (cstr) JS_FreeCString(ctx, cstr);
        }
    }
    return JS_DupValue(ctx, thisVal);
}

JSValue js_hash_digest(JSContext *ctx, JSValueConst thisVal, int argc, JSValueConst *argv) {
    auto *hw = static_cast<HashWrap *>(JS_GetOpaque(thisVal, g_hashClassId));
    if (!hw) return JS_NewString(ctx, "");
    std::string enc = "hex";
    if (argc >= 1 && JS_IsString(argv[0])) {
        const char *es = JS_ToCString(ctx, argv[0]);
        if (es) { enc = es; JS_FreeCString(ctx, es); }
    }
    uint8_t raw[32];
    size_t rawLen = hw->finishCopy(raw);
    return encodeDigestValue(ctx, raw, rawLen, enc);
}

JSValue js_hash_ctor(JSContext *ctx, JSValueConst newTarget, int argc, JSValueConst *argv) {
    ensureHashClassRegistered(ctx);
    JSValue proto = JS_IsUndefined(newTarget) ? JS_UNDEFINED : JS_GetPropertyStr(ctx, newTarget, "prototype");
    JSValue obj = JS_IsObject(proto)
        ? JS_NewObjectProtoClass(ctx, proto, g_hashClassId)
        : JS_NewObjectClass(ctx, g_hashClassId);
    JS_FreeValue(ctx, proto);
    if (JS_IsException(obj)) return obj;
    std::string alg = "md5";
    if (argc >= 1 && JS_IsString(argv[0])) {
        const char *as = JS_ToCString(ctx, argv[0]);
        if (as) { alg = as; JS_FreeCString(ctx, as); }
    }
    auto *hw = new HashWrap();
    hw->init(alg);
    JS_SetOpaque(obj, hw);
    JS_SetPropertyStr(ctx, obj, "update", JS_NewCFunction(ctx, js_hash_update, "update", 1));
    JS_SetPropertyStr(ctx, obj, "digest", JS_NewCFunction(ctx, js_hash_digest, "digest", 1));
    JS_SetPropertyStr(ctx, obj, "hashFile", JS_NewCFunction(ctx, js_crypto_hashFile, "hashFile", 2));
    return obj;
}

JSValue js_crypto_createHash(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    return js_hash_ctor(ctx, JS_UNDEFINED, argc, argv);
}

// ======================= "zip" module (ZipFile + unzip) =======================
static JSClassID g_zipClassId = 0;
struct ZipWrap { std::string path; };
static void zipFinalizer(JSRuntime *, JSValue val) {
    if (auto *zw = static_cast<ZipWrap *>(JS_GetOpaque(val, g_zipClassId))) delete zw;
}
static JSClassDef g_zipClassDef = {"ZipFile", zipFinalizer, nullptr, nullptr, nullptr};

static void ensureZipClassRegistered(JSContext *ctx) {
    if (g_zipClassId == 0) JS_NewClassID(&g_zipClassId);
    JSRuntime *rt = JS_GetRuntime(ctx);
    if (!JS_IsRegisteredClass(rt, g_zipClassId)) {
        JS_NewClass(rt, g_zipClassId, &g_zipClassDef);
    }
}

static JSValue extractZipPromise(JSContext *ctx, const std::string &rawZip, const std::string &rawDest) {
    std::string zipPath = resolveFsPath(ctx, rawZip, false);
    std::string destDir = resolveFsPath(ctx, rawDest, true);
    if (zipPath.empty() || destDir.empty()) return makeRejectedPromise(ctx, "zip: invalid path");
    mkdirRecursivePosix(destDir);
    std::string err;
    if (!PackageManager::extractZipArchive(zipPath, destDir, err)) {
        return makeRejectedPromise(ctx, err.empty() ? "zip: extract failed" : err);
    }
    return makeResolvedPromise(ctx, JS_TRUE);
}

JSValue js_zip_extractall(JSContext *ctx, JSValueConst thisVal, int argc, JSValueConst *argv) {
    auto *zw = static_cast<ZipWrap *>(JS_GetOpaque(thisVal, g_zipClassId));
    if (!zw) return makeRejectedPromise(ctx, "ZipFile: invalid handle");
    std::string dest = (argc >= 1) ? extractFsPathArg(ctx, argv[0]) : "";
    return extractZipPromise(ctx, zw->path, dest);
}

JSValue js_zip_ctor(JSContext *ctx, JSValueConst newTarget, int argc, JSValueConst *argv) {
    ensureZipClassRegistered(ctx);
    JSValue proto = JS_IsUndefined(newTarget) ? JS_UNDEFINED : JS_GetPropertyStr(ctx, newTarget, "prototype");
    JSValue obj = JS_IsObject(proto)
        ? JS_NewObjectProtoClass(ctx, proto, g_zipClassId)
        : JS_NewObjectClass(ctx, g_zipClassId);
    JS_FreeValue(ctx, proto);
    if (JS_IsException(obj)) return obj;
    auto *zw = new ZipWrap();
    if (argc >= 1) zw->path = extractFsPathArg(ctx, argv[0]);
    JS_SetOpaque(obj, zw);
    JS_SetPropertyStr(ctx, obj, "extractall", JS_NewCFunction(ctx, js_zip_extractall, "extractall", 1));
    JS_SetPropertyStr(ctx, obj, "extractAll", JS_NewCFunction(ctx, js_zip_extractall, "extractAll", 1));
    return obj;
}

JSValue js_zip_unzip(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    if (argc < 2) return makeRejectedPromise(ctx, "unzip: missing zipPath or destDir");
    return extractZipPromise(ctx, extractFsPathArg(ctx, argv[0]), extractFsPathArg(ctx, argv[1]));
}

JSValue js_zip_packDir(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    if (argc < 2) return makeRejectedPromise(ctx, "packDir: missing srcDir or outZipPath");
    std::string srcDir = resolveFsPath(ctx, extractFsPathArg(ctx, argv[0]), false);
    std::string outZip = resolveFsPath(ctx, extractFsPathArg(ctx, argv[1]), true);
    if (srcDir.empty() || outZip.empty()) {
        return makeRejectedPromise(ctx, "EACCES: invalid packDir path");
    }
    int fileCount = 0;
    size_t byteSize = 0;
    std::string err;
    if (!PackageManager::packDirectoryToZip(srcDir, outZip, fileCount, byteSize, err)) {
        return makeRejectedPromise(ctx, err.empty() ? "zip: packDir failed" : err);
    }
    JSValue res = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, res, "ok", JS_TRUE);
    JS_SetPropertyStr(ctx, res, "fileCount", JS_NewInt32(ctx, fileCount));
    JS_SetPropertyStr(ctx, res, "byteSize", JS_NewFloat64(ctx, static_cast<double>(byteSize)));
    return makeResolvedPromise(ctx, res);
}

JSValue js_zip_list(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    if (argc < 1) return makeRejectedPromise(ctx, "zip.list: missing zipPath");
    std::string zipPath = resolveFsPath(ctx, extractFsPathArg(ctx, argv[0]), false);
    if (zipPath.empty()) return makeRejectedPromise(ctx, "zip.list: invalid path");
    std::vector<PackageManager::ZipEntrySummary> entries;
    std::string err;
    if (!PackageManager::listZipEntries(zipPath, entries, err)) {
        return makeRejectedPromise(ctx, err.empty() ? "zip.list failed" : err);
    }
    JSValue arr = JS_NewArray(ctx);
    for (uint32_t i = 0; i < entries.size(); ++i) {
        const auto &e = entries[i];
        JSValue item = JS_NewObject(ctx);
        JS_SetPropertyStr(ctx, item, "name", JS_NewString(ctx, e.name.c_str()));
        JS_SetPropertyStr(ctx, item, "size", JS_NewFloat64(ctx, static_cast<double>(e.uncompressedSize)));
        JS_SetPropertyStr(ctx, item, "compressedSize", JS_NewFloat64(ctx, static_cast<double>(e.compressedSize)));
        JS_SetPropertyStr(ctx, item, "isDirectory", JS_NewBool(ctx, e.isDirectory));
        JS_SetPropertyUint32(ctx, arr, i, item);
    }
    return makeResolvedPromise(ctx, arr);
}

// ======================= "sqlite3" module (dlopen libsqlite3.so.0) =======================
struct SqliteApi {
    bool loaded = false;
    void *handle = nullptr;
    int (*open_v2)(const char *, void **, int, const char *) = nullptr;
    int (*close_v2)(void *) = nullptr;
    const char *(*errmsg)(void *) = nullptr;
    int (*prepare_v2)(void *, const char *, int, void **, const char **) = nullptr;
    int (*finalize)(void *) = nullptr;
    int (*step)(void *) = nullptr;
    int (*reset)(void *) = nullptr;
    int (*clear_bindings)(void *) = nullptr;
    int (*column_count)(void *) = nullptr;
    const char *(*column_name)(void *, int) = nullptr;
    int (*column_type)(void *, int) = nullptr;
    int64_t (*column_int64)(void *, int) = nullptr;
    double (*column_double)(void *, int) = nullptr;
    const unsigned char *(*column_text)(void *, int) = nullptr;
    const void *(*column_blob)(void *, int) = nullptr;
    int (*column_bytes)(void *, int) = nullptr;
    int (*bind_parameter_count)(void *) = nullptr;
    const char *(*bind_parameter_name)(void *, int) = nullptr;
    int (*bind_parameter_index)(void *, const char *) = nullptr;
    int (*bind_null)(void *, int) = nullptr;
    int (*bind_int64)(void *, int, int64_t) = nullptr;
    int (*bind_double)(void *, int, double) = nullptr;
    int (*bind_text)(void *, int, const char *, int, void (*)(void *)) = nullptr;
    int (*bind_blob)(void *, int, const void *, int, void (*)(void *)) = nullptr;
    int (*changes)(void *) = nullptr;
    int64_t (*last_insert_rowid)(void *) = nullptr;
};

static SqliteApi &getSqliteApi() {
    static SqliteApi api;
    static std::once_flag once;
    std::call_once(once, []() {
        void *h = dlopen("libsqlite3.so.0", RTLD_LAZY | RTLD_LOCAL);
        if (!h) h = dlopen("libsqlite3.so", RTLD_LAZY | RTLD_LOCAL);
        if (!h) {
            fprintf(stderr, "[OpenFalcon] sqlite3 dlopen failed: %s\n", dlerror());
            return;
        }
        api.handle = h;
        auto sym = [h](const char *n) { return dlsym(h, n); };
        api.open_v2 = reinterpret_cast<decltype(api.open_v2)>(sym("sqlite3_open_v2"));
        api.close_v2 = reinterpret_cast<decltype(api.close_v2)>(sym("sqlite3_close_v2"));
        api.errmsg = reinterpret_cast<decltype(api.errmsg)>(sym("sqlite3_errmsg"));
        api.prepare_v2 = reinterpret_cast<decltype(api.prepare_v2)>(sym("sqlite3_prepare_v2"));
        api.finalize = reinterpret_cast<decltype(api.finalize)>(sym("sqlite3_finalize"));
        api.step = reinterpret_cast<decltype(api.step)>(sym("sqlite3_step"));
        api.reset = reinterpret_cast<decltype(api.reset)>(sym("sqlite3_reset"));
        api.clear_bindings = reinterpret_cast<decltype(api.clear_bindings)>(sym("sqlite3_clear_bindings"));
        api.column_count = reinterpret_cast<decltype(api.column_count)>(sym("sqlite3_column_count"));
        api.column_name = reinterpret_cast<decltype(api.column_name)>(sym("sqlite3_column_name"));
        api.column_type = reinterpret_cast<decltype(api.column_type)>(sym("sqlite3_column_type"));
        api.column_int64 = reinterpret_cast<decltype(api.column_int64)>(sym("sqlite3_column_int64"));
        api.column_double = reinterpret_cast<decltype(api.column_double)>(sym("sqlite3_column_double"));
        api.column_text = reinterpret_cast<decltype(api.column_text)>(sym("sqlite3_column_text"));
        api.column_blob = reinterpret_cast<decltype(api.column_blob)>(sym("sqlite3_column_blob"));
        api.column_bytes = reinterpret_cast<decltype(api.column_bytes)>(sym("sqlite3_column_bytes"));
        api.bind_parameter_count = reinterpret_cast<decltype(api.bind_parameter_count)>(sym("sqlite3_bind_parameter_count"));
        api.bind_parameter_name = reinterpret_cast<decltype(api.bind_parameter_name)>(sym("sqlite3_bind_parameter_name"));
        api.bind_parameter_index = reinterpret_cast<decltype(api.bind_parameter_index)>(sym("sqlite3_bind_parameter_index"));
        api.bind_null = reinterpret_cast<decltype(api.bind_null)>(sym("sqlite3_bind_null"));
        api.bind_int64 = reinterpret_cast<decltype(api.bind_int64)>(sym("sqlite3_bind_int64"));
        api.bind_double = reinterpret_cast<decltype(api.bind_double)>(sym("sqlite3_bind_double"));
        api.bind_text = reinterpret_cast<decltype(api.bind_text)>(sym("sqlite3_bind_text"));
        api.bind_blob = reinterpret_cast<decltype(api.bind_blob)>(sym("sqlite3_bind_blob"));
        api.changes = reinterpret_cast<decltype(api.changes)>(sym("sqlite3_changes"));
        api.last_insert_rowid = reinterpret_cast<decltype(api.last_insert_rowid)>(sym("sqlite3_last_insert_rowid"));
        api.loaded = api.open_v2 && api.close_v2 && api.prepare_v2 && api.finalize && api.step && api.reset;
    });
    return api;
}

static JSClassID g_sqliteDbClassId = 0;
static JSClassID g_sqliteStmtClassId = 0;
struct SqliteStmtWrap;
struct SqliteDbWrap {
    void *db = nullptr;
    std::vector<SqliteStmtWrap *> stmts;
};
struct SqliteStmtWrap {
    SqliteDbWrap *owner = nullptr;
    void *stmt = nullptr;
    void *db = nullptr;
};

static void sqliteDbFinalizer(JSRuntime *, JSValue val) {
    auto *dw = static_cast<SqliteDbWrap *>(JS_GetOpaque(val, g_sqliteDbClassId));
    if (!dw) return;
    auto &api = getSqliteApi();
    for (auto *sw : dw->stmts) {
        if (sw) {
            if (sw->stmt && api.finalize) api.finalize(sw->stmt);
            sw->stmt = nullptr;
            sw->owner = nullptr;
            sw->db = nullptr;
        }
    }
    dw->stmts.clear();
    if (dw->db && api.close_v2) api.close_v2(dw->db);
    dw->db = nullptr;
    delete dw;
}

static void sqliteStmtFinalizer(JSRuntime *, JSValue val) {
    auto *sw = static_cast<SqliteStmtWrap *>(JS_GetOpaque(val, g_sqliteStmtClassId));
    if (!sw) return;
    auto &api = getSqliteApi();
    if (sw->stmt && api.finalize) api.finalize(sw->stmt);
    if (sw->owner) {
        auto &v = sw->owner->stmts;
        v.erase(std::remove(v.begin(), v.end(), sw), v.end());
    }
    delete sw;
}

static JSClassDef g_sqliteDbClassDef = {"Database", sqliteDbFinalizer, nullptr, nullptr, nullptr};
static JSClassDef g_sqliteStmtClassDef = {"Statement", sqliteStmtFinalizer, nullptr, nullptr, nullptr};

static void ensureSqliteClassesRegistered(JSContext *ctx) {
    if (g_sqliteDbClassId == 0) JS_NewClassID(&g_sqliteDbClassId);
    if (g_sqliteStmtClassId == 0) JS_NewClassID(&g_sqliteStmtClassId);
    JSRuntime *rt = JS_GetRuntime(ctx);
    if (!JS_IsRegisteredClass(rt, g_sqliteDbClassId)) JS_NewClass(rt, g_sqliteDbClassId, &g_sqliteDbClassDef);
    if (!JS_IsRegisteredClass(rt, g_sqliteStmtClassId)) JS_NewClass(rt, g_sqliteStmtClassId, &g_sqliteStmtClassDef);
}

static int bindOneSqliteParam(JSContext *ctx, const SqliteApi &api, void *stmt, int idx, JSValueConst v) {
    if (idx <= 0) return 0;
    auto transient = reinterpret_cast<void (*)(void *)>(-1);
    if (JS_IsNull(v) || JS_IsUndefined(v)) {
        return api.bind_null ? api.bind_null(stmt, idx) : 0;
    }
    if (JS_IsBool(v)) {
        return api.bind_int64 ? api.bind_int64(stmt, idx, JS_ToBool(ctx, v) ? 1 : 0) : 0;
    }
    if (JS_IsNumber(v)) {
        double d = 0.0;
        JS_ToFloat64(ctx, &d, v);
        double ip = 0.0;
        if (std::modf(d, &ip) == 0.0 && d >= -9007199254740991.0 && d <= 9007199254740991.0 && api.bind_int64) {
            return api.bind_int64(stmt, idx, static_cast<int64_t>(d));
        }
        return api.bind_double ? api.bind_double(stmt, idx, d) : 0;
    }
    if (JS_IsObject(v)) {
        size_t sz = 0;
        if (uint8_t *ab = JS_GetArrayBuffer(ctx, &sz, v)) {
            return api.bind_blob ? api.bind_blob(stmt, idx, ab, static_cast<int>(sz), transient) : 0;
        }
        JS_FreeValue(ctx, JS_GetException(ctx));
    }
    size_t slen = 0;
    const char *cs = JS_ToCStringLen(ctx, &slen, v);
    int rc = api.bind_text ? api.bind_text(stmt, idx, cs ? cs : "", static_cast<int>(slen), transient) : 0;
    if (cs) JS_FreeCString(ctx, cs);
    return rc;
}

static bool bindSqliteArgs(JSContext *ctx, const SqliteApi &api, void *stmt, int argc, JSValueConst *argv) {
    if (argc <= 0) return true;
    if (argc == 1 && JS_IsArray(ctx, argv[0])) {
        uint32_t len = 0;
        JSValue lv = JS_GetPropertyStr(ctx, argv[0], "length");
        JS_ToUint32(ctx, &len, lv);
        JS_FreeValue(ctx, lv);
        for (uint32_t i = 0; i < len; ++i) {
            JSValue item = JS_GetPropertyUint32(ctx, argv[0], i);
            bindOneSqliteParam(ctx, api, stmt, static_cast<int>(i + 1), item);
            JS_FreeValue(ctx, item);
        }
        return true;
    }
    if (argc == 1 && JS_IsObject(argv[0])) {
        JSPropertyEnum *tab = nullptr;
        uint32_t len = 0;
        if (JS_GetOwnPropertyNames(ctx, &tab, &len, argv[0], JS_GPN_STRING_MASK | JS_GPN_ENUM_ONLY) == 0) {
            for (uint32_t i = 0; i < len; ++i) {
                const char *k = JS_AtomToCString(ctx, tab[i].atom);
                JSValue val = JS_GetProperty(ctx, argv[0], tab[i].atom);
                if (k) {
                    int idx = api.bind_parameter_index ? api.bind_parameter_index(stmt, k) : 0;
                    if (idx == 0 && api.bind_parameter_index) {
                        for (const char *pfx : {":", "@", "$"}) {
                            std::string alt = std::string(pfx) + k;
                            idx = api.bind_parameter_index(stmt, alt.c_str());
                            if (idx > 0) break;
                        }
                    }
                    if (idx == 0) {
                        char *ep = nullptr;
                        long n = strtol(k, &ep, 10);
                        if (ep && *ep == '\0' && n > 0) idx = static_cast<int>(n);
                    }
                    if (idx > 0) bindOneSqliteParam(ctx, api, stmt, idx, val);
                    JS_FreeCString(ctx, k);
                }
                JS_FreeValue(ctx, val);
                JS_FreeAtom(ctx, tab[i].atom);
            }
            js_free(ctx, tab);
        }
        return true;
    }
    for (int i = 0; i < argc; ++i) {
        bindOneSqliteParam(ctx, api, stmt, i + 1, argv[i]);
    }
    return true;
}

static JSValue buildSqliteRow(JSContext *ctx, const SqliteApi &api, void *stmt) {
    JSValue row = JS_NewObject(ctx);
    int ncols = api.column_count ? api.column_count(stmt) : 0;
    for (int c = 0; c < ncols; ++c) {
        const char *cname = api.column_name ? api.column_name(stmt, c) : nullptr;
        if (!cname) continue;
        int ctype = api.column_type ? api.column_type(stmt, c) : 5;
        JSValue val = JS_NULL;
        if (ctype == 1 && api.column_int64) { // SQLITE_INTEGER
            val = JS_NewInt64(ctx, api.column_int64(stmt, c));
        } else if (ctype == 2 && api.column_double) { // SQLITE_FLOAT
            val = JS_NewFloat64(ctx, api.column_double(stmt, c));
        } else if (ctype == 3 && api.column_text) { // SQLITE_TEXT
            const unsigned char *t = api.column_text(stmt, c);
            int n = api.column_bytes ? api.column_bytes(stmt, c) : 0;
            val = t ? JS_NewStringLen(ctx, reinterpret_cast<const char *>(t), static_cast<size_t>(n)) : JS_NewString(ctx, "");
        } else if (ctype == 4 && api.column_blob) { // SQLITE_BLOB
            const void *b = api.column_blob(stmt, c);
            int n = api.column_bytes ? api.column_bytes(stmt, c) : 0;
            val = JS_NewArrayBufferCopy(ctx, static_cast<const uint8_t *>(b), static_cast<size_t>(std::max(0, n)));
        }
        JS_SetPropertyStr(ctx, row, cname, val);
    }
    return row;
}

JSValue js_stmt_bind(JSContext *ctx, JSValueConst thisVal, int argc, JSValueConst *argv) {
    auto *sw = static_cast<SqliteStmtWrap *>(JS_GetOpaque(thisVal, g_sqliteStmtClassId));
    auto &api = getSqliteApi();
    if (!sw || !sw->stmt || !api.loaded) return JS_ThrowInternalError(ctx, "Statement finalized");
    api.reset(sw->stmt);
    if (api.clear_bindings) api.clear_bindings(sw->stmt);
    bindSqliteArgs(ctx, api, sw->stmt, argc, argv);
    return JS_DupValue(ctx, thisVal);
}

JSValue js_stmt_step(JSContext *ctx, JSValueConst thisVal, int, JSValueConst *) {
    auto *sw = static_cast<SqliteStmtWrap *>(JS_GetOpaque(thisVal, g_sqliteStmtClassId));
    auto &api = getSqliteApi();
    if (!sw || !sw->stmt || !api.loaded) return JS_FALSE;
    int rc = api.step(sw->stmt);
    if (rc == 100) return JS_TRUE; // SQLITE_ROW
    if (rc == 101) return JS_FALSE; // SQLITE_DONE
    const char *msg = (sw->db && api.errmsg) ? api.errmsg(sw->db) : "sqlite step error";
    return JS_ThrowInternalError(ctx, "%s", msg ? msg : "sqlite step error");
}

JSValue js_stmt_row(JSContext *ctx, JSValueConst thisVal, int argc, JSValueConst *argv) {
    auto *sw = static_cast<SqliteStmtWrap *>(JS_GetOpaque(thisVal, g_sqliteStmtClassId));
    auto &api = getSqliteApi();
    if (!sw || !sw->stmt || !api.loaded) return JS_UNDEFINED;
    if (argc > 0) {
        api.reset(sw->stmt);
        if (api.clear_bindings) api.clear_bindings(sw->stmt);
        bindSqliteArgs(ctx, api, sw->stmt, argc, argv);
        int rc = api.step(sw->stmt);
        if (rc != 100) return JS_UNDEFINED;
    }
    return buildSqliteRow(ctx, api, sw->stmt);
}

JSValue js_stmt_all(JSContext *ctx, JSValueConst thisVal, int argc, JSValueConst *argv) {
    auto *sw = static_cast<SqliteStmtWrap *>(JS_GetOpaque(thisVal, g_sqliteStmtClassId));
    auto &api = getSqliteApi();
    if (!sw || !sw->stmt || !api.loaded) return JS_NewArray(ctx);
    api.reset(sw->stmt);
    if (argc > 0) {
        if (api.clear_bindings) api.clear_bindings(sw->stmt);
        bindSqliteArgs(ctx, api, sw->stmt, argc, argv);
    }
    JSValue arr = JS_NewArray(ctx);
    uint32_t idx = 0;
    while (true) {
        int rc = api.step(sw->stmt);
        if (rc == 100) {
            JS_SetPropertyUint32(ctx, arr, idx++, buildSqliteRow(ctx, api, sw->stmt));
        } else if (rc == 101) {
            break;
        } else {
            JS_FreeValue(ctx, arr);
            const char *msg = (sw->db && api.errmsg) ? api.errmsg(sw->db) : "sqlite step error";
            return JS_ThrowInternalError(ctx, "%s", msg ? msg : "sqlite step error");
        }
    }
    api.reset(sw->stmt);
    return arr;
}

JSValue js_stmt_run(JSContext *ctx, JSValueConst thisVal, int argc, JSValueConst *argv) {
    auto *sw = static_cast<SqliteStmtWrap *>(JS_GetOpaque(thisVal, g_sqliteStmtClassId));
    auto &api = getSqliteApi();
    if (!sw || !sw->stmt || !api.loaded) return JS_ThrowInternalError(ctx, "Statement finalized");
    api.reset(sw->stmt);
    if (argc > 0) {
        if (api.clear_bindings) api.clear_bindings(sw->stmt);
        bindSqliteArgs(ctx, api, sw->stmt, argc, argv);
    }
    int rc = 101;
    do {
        rc = api.step(sw->stmt);
    } while (rc == 100);
    api.reset(sw->stmt);
    if (rc != 101) {
        const char *msg = (sw->db && api.errmsg) ? api.errmsg(sw->db) : "sqlite run error";
        return JS_ThrowInternalError(ctx, "%s", msg ? msg : "sqlite run error");
    }
    JSValue res = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, res, "changes", JS_NewInt32(ctx, (sw->db && api.changes) ? api.changes(sw->db) : 0));
    JS_SetPropertyStr(ctx, res, "lastInsertRowid", JS_NewInt64(ctx, (sw->db && api.last_insert_rowid) ? api.last_insert_rowid(sw->db) : 0));
    return res;
}

JSValue js_stmt_reset(JSContext *ctx, JSValueConst thisVal, int, JSValueConst *) {
    auto *sw = static_cast<SqliteStmtWrap *>(JS_GetOpaque(thisVal, g_sqliteStmtClassId));
    auto &api = getSqliteApi();
    if (sw && sw->stmt && api.loaded) api.reset(sw->stmt);
    return JS_DupValue(ctx, thisVal);
}

JSValue js_stmt_clearBindings(JSContext *ctx, JSValueConst thisVal, int, JSValueConst *) {
    auto *sw = static_cast<SqliteStmtWrap *>(JS_GetOpaque(thisVal, g_sqliteStmtClassId));
    auto &api = getSqliteApi();
    if (sw && sw->stmt && api.clear_bindings) api.clear_bindings(sw->stmt);
    return JS_DupValue(ctx, thisVal);
}

JSValue js_stmt_finalize(JSContext *, JSValueConst thisVal, int, JSValueConst *) {
    auto *sw = static_cast<SqliteStmtWrap *>(JS_GetOpaque(thisVal, g_sqliteStmtClassId));
    auto &api = getSqliteApi();
    if (sw && sw->stmt && api.finalize) {
        api.finalize(sw->stmt);
        sw->stmt = nullptr;
    }
    return JS_UNDEFINED;
}

JSValue js_stmt_columnNameList(JSContext *ctx, JSValueConst thisVal, int, JSValueConst *) {
    auto *sw = static_cast<SqliteStmtWrap *>(JS_GetOpaque(thisVal, g_sqliteStmtClassId));
    auto &api = getSqliteApi();
    JSValue arr = JS_NewArray(ctx);
    if (sw && sw->stmt && api.column_count && api.column_name) {
        int n = api.column_count(sw->stmt);
        for (int i = 0; i < n; ++i) {
            const char *c = api.column_name(sw->stmt, i);
            JS_SetPropertyUint32(ctx, arr, static_cast<uint32_t>(i), JS_NewString(ctx, c ? c : ""));
        }
    }
    return arr;
}

JSValue js_stmt_bindParameterList(JSContext *ctx, JSValueConst thisVal, int, JSValueConst *) {
    auto *sw = static_cast<SqliteStmtWrap *>(JS_GetOpaque(thisVal, g_sqliteStmtClassId));
    auto &api = getSqliteApi();
    JSValue arr = JS_NewArray(ctx);
    if (sw && sw->stmt && api.bind_parameter_count && api.bind_parameter_name) {
        int n = api.bind_parameter_count(sw->stmt);
        for (int i = 1; i <= n; ++i) {
            const char *p = api.bind_parameter_name(sw->stmt, i);
            JS_SetPropertyUint32(ctx, arr, static_cast<uint32_t>(i - 1), JS_NewString(ctx, p ? p : "?"));
        }
    }
    return arr;
}

JSValue js_sqlite_db_open(JSContext *ctx, JSValueConst thisVal, int argc, JSValueConst *argv) {
    auto *dw = static_cast<SqliteDbWrap *>(JS_GetOpaque(thisVal, g_sqliteDbClassId));
    auto &api = getSqliteApi();
    if (!dw || !api.loaded) return JS_FALSE;
    if (dw->db) { api.close_v2(dw->db); dw->db = nullptr; }
    std::string raw = (argc >= 1) ? extractFsPathArg(ctx, argv[0]) : ":memory:";
    int flags = 6; // SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE
    bool explicitFlags = false;
    if (argc >= 2 && JS_IsNumber(argv[1])) {
        JS_ToInt32(ctx, &flags, argv[1]);
        explicitFlags = true;
    }
    const bool isAppReadOnlyUri = (raw.rfind("app://", 0) == 0);
    if (isAppReadOnlyUri && !explicitFlags) {
        flags = 1; // SQLITE_OPEN_READONLY
    }
    const bool wantWrite = (flags & 6) != 0;
    std::string path = (raw == ":memory:" || raw.empty()) ? raw : resolveFsPath(ctx, raw, wantWrite);
    if (raw != ":memory:" && !raw.empty() && path.empty()) {
        return JS_ThrowInternalError(ctx, "sqlite cannot open read-only virtual URI '%s' for writing", raw.c_str());
    }
    if (!path.empty() && path != ":memory:" && wantWrite) ensureParentDirPosix(path);
    int rc = api.open_v2(path.empty() ? ":memory:" : path.c_str(), &dw->db, flags, nullptr);
    if (rc != 0) {
        const char *msg = (dw->db && api.errmsg) ? api.errmsg(dw->db) : "sqlite open failed";
        if (dw->db) { api.close_v2(dw->db); dw->db = nullptr; }
        return JS_ThrowInternalError(ctx, "%s", msg ? msg : "sqlite open failed");
    }
    return JS_TRUE;
}

JSValue js_sqlite_db_close(JSContext *, JSValueConst thisVal, int, JSValueConst *) {
    auto *dw = static_cast<SqliteDbWrap *>(JS_GetOpaque(thisVal, g_sqliteDbClassId));
    auto &api = getSqliteApi();
    if (dw && api.loaded) {
        for (auto *sw : dw->stmts) {
            if (sw && sw->stmt && api.finalize) {
                api.finalize(sw->stmt);
                sw->stmt = nullptr;
            }
            if (sw) { sw->owner = nullptr; sw->db = nullptr; }
        }
        dw->stmts.clear();
        if (dw->db) { api.close_v2(dw->db); dw->db = nullptr; }
    }
    return JS_TRUE;
}

JSValue js_sqlite_db_exec(JSContext *ctx, JSValueConst thisVal, int argc, JSValueConst *argv) {
    auto *dw = static_cast<SqliteDbWrap *>(JS_GetOpaque(thisVal, g_sqliteDbClassId));
    auto &api = getSqliteApi();
    if (!dw || !dw->db || !api.loaded || argc < 1) return JS_ThrowInternalError(ctx, "Database not open");
    const char *sql = JS_ToCString(ctx, argv[0]);
    if (!sql) return JS_FALSE;
    const char *tail = sql;
    while (tail && *tail) {
        while (*tail && (*tail == ' ' || *tail == '\t' || *tail == '\n' || *tail == '\r' || *tail == ';')) ++tail;
        if (!*tail) break;
        void *stmt = nullptr;
        const char *next = nullptr;
        int rc = api.prepare_v2(dw->db, tail, -1, &stmt, &next);
        if (rc != 0) {
            const char *msg = api.errmsg ? api.errmsg(dw->db) : "sqlite prepare error";
            JS_FreeCString(ctx, sql);
            return JS_ThrowInternalError(ctx, "%s", msg ? msg : "sqlite prepare error");
        }
        if (stmt) {
            int s = 101;
            do { s = api.step(stmt); } while (s == 100);
            api.finalize(stmt);
            if (s != 101) {
                const char *msg = api.errmsg ? api.errmsg(dw->db) : "sqlite exec error";
                JS_FreeCString(ctx, sql);
                return JS_ThrowInternalError(ctx, "%s", msg ? msg : "sqlite exec error");
            }
        }
        tail = (next && next > tail) ? next : nullptr;
    }
    JS_FreeCString(ctx, sql);
    return JS_TRUE;
}

JSValue js_sqlite_db_prepare(JSContext *ctx, JSValueConst thisVal, int argc, JSValueConst *argv) {
    auto *dw = static_cast<SqliteDbWrap *>(JS_GetOpaque(thisVal, g_sqliteDbClassId));
    auto &api = getSqliteApi();
    if (!dw || !dw->db || !api.loaded || argc < 1) return JS_ThrowInternalError(ctx, "Database not open");
    const char *sql = JS_ToCString(ctx, argv[0]);
    if (!sql) return JS_ThrowInternalError(ctx, "Invalid SQL");
    void *stmt = nullptr;
    int rc = api.prepare_v2(dw->db, sql, -1, &stmt, nullptr);
    JS_FreeCString(ctx, sql);
    if (rc != 0 || !stmt) {
        const char *msg = api.errmsg ? api.errmsg(dw->db) : "sqlite prepare error";
        return JS_ThrowInternalError(ctx, "%s", msg ? msg : "sqlite prepare error");
    }
    JSValue stObj = JS_NewObjectClass(ctx, g_sqliteStmtClassId);
    auto *sw = new SqliteStmtWrap{dw, stmt, dw->db};
    dw->stmts.push_back(sw);
    JS_SetOpaque(stObj, sw);
    JS_SetPropertyStr(ctx, stObj, "bind", JS_NewCFunction(ctx, js_stmt_bind, "bind", 1));
    JS_SetPropertyStr(ctx, stObj, "step", JS_NewCFunction(ctx, js_stmt_step, "step", 0));
    JS_SetPropertyStr(ctx, stObj, "row", JS_NewCFunction(ctx, js_stmt_row, "row", 0));
    JS_SetPropertyStr(ctx, stObj, "get", JS_NewCFunction(ctx, js_stmt_row, "get", 0));
    JS_SetPropertyStr(ctx, stObj, "all", JS_NewCFunction(ctx, js_stmt_all, "all", 0));
    JS_SetPropertyStr(ctx, stObj, "run", JS_NewCFunction(ctx, js_stmt_run, "run", 0));
    JS_SetPropertyStr(ctx, stObj, "reset", JS_NewCFunction(ctx, js_stmt_reset, "reset", 0));
    JS_SetPropertyStr(ctx, stObj, "clearBindings", JS_NewCFunction(ctx, js_stmt_clearBindings, "clearBindings", 0));
    JS_SetPropertyStr(ctx, stObj, "finalize", JS_NewCFunction(ctx, js_stmt_finalize, "finalize", 0));
    JS_SetPropertyStr(ctx, stObj, "columnNameList", JS_NewCFunction(ctx, js_stmt_columnNameList, "columnNameList", 0));
    JS_SetPropertyStr(ctx, stObj, "bindParameterList", JS_NewCFunction(ctx, js_stmt_bindParameterList, "bindParameterList", 0));
    return stObj;
}

JSValue js_sqlite_db_ctor(JSContext *ctx, JSValueConst newTarget, int argc, JSValueConst *argv) {
    ensureSqliteClassesRegistered(ctx);
    auto &api = getSqliteApi();
    if (!api.loaded) return JS_ThrowInternalError(ctx, "libsqlite3 unavailable");
    JSValue proto = JS_IsUndefined(newTarget) ? JS_UNDEFINED : JS_GetPropertyStr(ctx, newTarget, "prototype");
    JSValue obj = JS_IsObject(proto)
        ? JS_NewObjectProtoClass(ctx, proto, g_sqliteDbClassId)
        : JS_NewObjectClass(ctx, g_sqliteDbClassId);
    JS_FreeValue(ctx, proto);
    if (JS_IsException(obj)) return obj;
    auto *dw = new SqliteDbWrap();
    JS_SetOpaque(obj, dw);
    JS_SetPropertyStr(ctx, obj, "open", JS_NewCFunction(ctx, js_sqlite_db_open, "open", 2));
    JS_SetPropertyStr(ctx, obj, "close", JS_NewCFunction(ctx, js_sqlite_db_close, "close", 0));
    JS_SetPropertyStr(ctx, obj, "exec", JS_NewCFunction(ctx, js_sqlite_db_exec, "exec", 1));
    JS_SetPropertyStr(ctx, obj, "prepare", JS_NewCFunction(ctx, js_sqlite_db_prepare, "prepare", 1));
    if (argc >= 1 && !JS_IsUndefined(argv[0]) && !JS_IsNull(argv[0])) {
        JSValue openRet = js_sqlite_db_open(ctx, obj, argc, argv);
        if (JS_IsException(openRet)) {
            JS_FreeValue(ctx, obj);
            return openRet;
        }
        JS_FreeValue(ctx, openRet);
    }
    return obj;
}

JSValue js_sqlite_open_fn(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    return js_sqlite_db_ctor(ctx, JS_UNDEFINED, argc, argv);
}


JSModuleDef *loadCryptoModule(JSContext *ctx, const char *name) {
    static const ExportEntry kEntries[] = {
        {"md5", js_crypto_md5, 1},
        {"sha1", js_crypto_sha1, 2},
        {"sha256", js_crypto_sha256, 2},
        {"hmacSha256", js_crypto_hmacSha256, 3},
        {"randomBytes", js_crypto_randomBytes, 1},
        {"randomUUID", js_crypto_randomUUID, 0},
        {"hashFile", js_crypto_hashFile, 2},
        {"createHash", js_crypto_createHash, 1},
    };
    return buildSimpleCModule(ctx, name, kEntries, "Hash", js_hash_ctor, 1);
}

JSModuleDef *loadZipModule(JSContext *ctx, const char *name) {
    static const ExportEntry kEntries[] = {
        {"unzip", js_zip_unzip, 2},
        {"extract", js_zip_unzip, 2},
        {"packDir", js_zip_packDir, 2},
        {"zip", js_zip_packDir, 2},
        {"list", js_zip_list, 1},
    };
    return buildSimpleCModule(ctx, name, kEntries, "ZipFile", js_zip_ctor, 1);
}

JSModuleDef *loadSqlite3Module(JSContext *ctx, const char *name) {
    static const ExportEntry kEntries[] = {
        {"open", js_sqlite_open_fn, 2},
    };
    return buildSimpleCModule(ctx, name, kEntries, "Database", js_sqlite_db_ctor, 2);
}

} // namespace openfalcon::jsapi_internal
