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
static uint64_t g_httpReqSeq = 1;
// ======================= "http" / "$http" / "fetch" module =======================
static std::mutex g_httpCancelMutex;
static std::unordered_map<std::string, std::shared_ptr<std::atomic<bool>>> g_httpCancelFlags;

static std::shared_ptr<std::atomic<bool>> registerHttpCancelFlag(const std::string &reqId) {
    auto flag = std::make_shared<std::atomic<bool>>(false);
    std::lock_guard<std::mutex> lk(g_httpCancelMutex);
    g_httpCancelFlags[reqId] = flag;
    return flag;
}

static void unregisterHttpCancelFlag(const std::string &reqId) {
    std::lock_guard<std::mutex> lk(g_httpCancelMutex);
    g_httpCancelFlags.erase(reqId);
}

static bool abortHttpRequestById(const std::string &reqId) {
    std::shared_ptr<std::atomic<bool>> flag;
    {
        std::lock_guard<std::mutex> lk(g_httpCancelMutex);
        auto it = g_httpCancelFlags.find(reqId);
        if (it == g_httpCancelFlags.end()) return false;
        flag = it->second;
    }
    if (flag) {
        flag->store(true, std::memory_order_release);
        return true;
    }
    return false;
}

struct ScopedHttpCancelGuard {
    std::string reqId;
    ~ScopedHttpCancelGuard() {
        if (!reqId.empty()) unregisterHttpCancelFlag(reqId);
    }
};

struct HttpRequestSpec {
    std::string url;
    std::string method = "GET";
    std::string body;
    std::vector<std::pair<std::string, std::string>> headers;
    long timeoutMs = 12000;
    long connectTimeoutMs = 6000;
    long idleTimeoutSec = 0;
    size_t maxBytes = 8 * 1024 * 1024;
    bool parseJsonData = false;
    bool responseBinary = false;
    std::shared_ptr<std::atomic<bool>> cancelFlag;
};

struct HttpResponseData {
    bool netOk = false;
    bool aborted = false;
    int statusCode = 0;
    std::string body;
    std::string errorMsg;
    std::vector<std::pair<std::string, std::string>> headers;
};

class HttpCurlApi {
public:
    static HttpCurlApi &instance() {
        static HttpCurlApi inst;
        return inst;
    }

    bool ready() const { return mReady; }
    bool supportsWebSocket() const { return mReady && mEasySend && mEasyRecv; }

    void *easyInit() const { return mEasyInit ? mEasyInit() : nullptr; }
    int easySetoptRaw(void *curl, int opt, long v) const { return mEasySetopt ? mEasySetopt(curl, opt, v) : -1; }
    int easySetoptPtr(void *curl, int opt, const void *p) const { return mEasySetopt ? mEasySetopt(curl, opt, p) : -1; }
    int easyPerform(void *curl) const { return mEasyPerform ? mEasyPerform(curl) : -1; }
    int easyGetinfoLong(void *curl, int info, long *out) const { return mEasyGetinfo ? mEasyGetinfo(curl, info, out) : -1; }
    int easyGetinfoSocket(void *curl, int info, int *out) const {
        if (!mEasyGetinfo || !out) return -1;
        return mEasyGetinfo(curl, info, out);
    }
    int easySend(void *curl, const void *buf, size_t len, size_t *sent) const {
        return mEasySend ? mEasySend(curl, buf, len, sent) : -1;
    }
    int easyRecv(void *curl, void *buf, size_t len, size_t *recvd) const {
        return mEasyRecv ? mEasyRecv(curl, buf, len, recvd) : -1;
    }
    void easyCleanup(void *curl) const { if (mEasyCleanup && curl) mEasyCleanup(curl); }
    const char *easyStrerror(int rc) const { return mEasyStrerror ? mEasyStrerror(rc) : "curl error"; }
    void *slistAppend(void *l, const char *s) const { return mSlistAppend ? mSlistAppend(l, s) : nullptr; }
    void slistFreeAll(void *l) const { if (mSlistFreeAll && l) mSlistFreeAll(l); }

    HttpResponseData perform(const HttpRequestSpec &req) {
        if (!mReady) return performCliFallback(req);

        HttpResponseData out;
        void *curl = mEasyInit();
        if (!curl) {
            out.errorMsg = "curl_easy_init failed";
            return out;
        }

        void *slist = nullptr;
        for (const auto &kv : req.headers) {
            if (kv.first.empty()) continue;
            std::string line = kv.first + ": " + kv.second;
            slist = mSlistAppend(slist, line.c_str());
        }

        struct WriteState {
            std::string *buf = nullptr;
            size_t maxBytes = 8 * 1024 * 1024;
            std::atomic<bool> *cancelFlag = nullptr;
        } writeState{&out.body, req.maxBytes > 0 ? req.maxBytes : (16u * 1024u * 1024u), req.cancelFlag.get()};

        mEasySetopt(curl, 10002 /*CURLOPT_URL*/, req.url.c_str());
        mEasySetopt(curl, 52 /*CURLOPT_FOLLOWLOCATION*/, 1L);
        mEasySetopt(curl, 68 /*CURLOPT_MAXREDIRS*/, 5L);
        mEasySetopt(curl, 99 /*CURLOPT_NOSIGNAL*/, 1L);
        mEasySetopt(curl, 156 /*CURLOPT_CONNECTTIMEOUT_MS*/,
                    req.connectTimeoutMs > 0 ? req.connectTimeoutMs : std::min<long>(req.timeoutMs, 6000L));
        mEasySetopt(curl, 155 /*CURLOPT_TIMEOUT_MS*/, req.timeoutMs);
        mEasySetopt(curl, 10018 /*CURLOPT_USERAGENT*/, "OpenFalcon/1.0 (Linux; aarch64; X3S)");
        mEasySetopt(curl, 10102 /*CURLOPT_ACCEPT_ENCODING*/, "");
        if (slist) {
            mEasySetopt(curl, 10023 /*CURLOPT_HTTPHEADER*/, slist);
        }
        if (req.method != "GET") {
            mEasySetopt(curl, 10036 /*CURLOPT_CUSTOMREQUEST*/, req.method.c_str());
        }
        if (!req.body.empty() || req.method == "POST" || req.method == "PUT" || req.method == "PATCH") {
            mEasySetopt(curl, 10015 /*CURLOPT_POSTFIELDS*/, req.body.data());
            mEasySetopt(curl, 60 /*CURLOPT_POSTFIELDSIZE*/, static_cast<long>(req.body.size()));
        }

        mEasySetopt(curl, 20011 /*CURLOPT_WRITEFUNCTION*/, &HttpCurlApi::writeBodyCb);
        mEasySetopt(curl, 10001 /*CURLOPT_WRITEDATA*/, &writeState);
        mEasySetopt(curl, 20079 /*CURLOPT_HEADERFUNCTION*/, &HttpCurlApi::writeHeaderCb);
        mEasySetopt(curl, 10029 /*CURLOPT_HEADERDATA*/, &out.headers);
        if (req.cancelFlag) {
            mEasySetopt(curl, 43 /*CURLOPT_NOPROGRESS*/, 0L);
            mEasySetopt(curl, 20056 /*CURLOPT_PROGRESSFUNCTION*/, &HttpCurlApi::progressAbortCb);
            mEasySetopt(curl, 10057 /*CURLOPT_PROGRESSDATA*/, req.cancelFlag.get());
        }

        int rc = mEasyPerform(curl);
        long httpCode = 0;
        mEasyGetinfo(curl, 0x200002 /*CURLINFO_RESPONSE_CODE*/, &httpCode);
        if (slist) mSlistFreeAll(slist);
        mEasyCleanup(curl);

        out.statusCode = static_cast<int>(httpCode);
        if (req.cancelFlag && req.cancelFlag->load(std::memory_order_acquire)) {
            out.netOk = false;
            out.aborted = true;
            out.errorMsg = "aborted";
        } else if (rc == 0) {
            out.netOk = true;
        } else {
            out.netOk = false;
            const char *es = mEasyStrerror ? mEasyStrerror(rc) : nullptr;
            out.errorMsg = es ? es : ("curl error " + std::to_string(rc));
        }
        return out;
    }

    using StreamHeadersFn = std::function<void(int statusCode, const std::vector<std::pair<std::string, std::string>> &headers)>;
    using StreamChunkFn = std::function<bool(const char *data, size_t len, double dltotal, double dlnow)>;

    HttpResponseData performStream(const HttpRequestSpec &req,
                                   const StreamHeadersFn &onHeaders,
                                   const StreamChunkFn &onChunk) {
        HttpResponseData out;
        if (!mReady) {
            HttpResponseData fb = performCliFallback(req);
            if (fb.netOk) {
                if (onHeaders) onHeaders(fb.statusCode, fb.headers);
                if (onChunk && !fb.body.empty()) (void)onChunk(fb.body.data(), fb.body.size(), fb.body.size(), fb.body.size());
                fb.body.clear();
            }
            return fb;
        }

        void *curl = mEasyInit();
        if (!curl) {
            out.errorMsg = "curl_easy_init failed";
            return out;
        }

        void *slist = nullptr;
        for (const auto &kv : req.headers) {
            if (kv.first.empty()) continue;
            std::string line = kv.first + ": " + kv.second;
            slist = mSlistAppend(slist, line.c_str());
        }

        struct StreamState {
            void *curl = nullptr;
            EasyGetinfoFn getinfo = nullptr;
            std::vector<std::pair<std::string, std::string>> headers;
            int statusCode = 0;
            bool headersEmitted = false;
            size_t totalBytes = 0;
            size_t maxBytes = 0;
            double contentLength = -1.0;
            std::atomic<bool> *cancelFlag = nullptr;
            StreamHeadersFn onHeaders;
            StreamChunkFn onChunk;
            bool chunkCallbackFailed = false;
        };
        StreamState st;
        st.curl = curl;
        st.getinfo = mEasyGetinfo;
        st.maxBytes = req.maxBytes;
        st.cancelFlag = req.cancelFlag.get();
        st.onHeaders = onHeaders;
        st.onChunk = onChunk;

        auto streamHdrCb = +[](char *ptr, size_t size, size_t nmemb, void *userdata) -> size_t {
            size_t total = size * nmemb;
            auto *s = static_cast<StreamState *>(userdata);
            if (s->cancelFlag && s->cancelFlag->load(std::memory_order_acquire)) return 0;
            std::string line(ptr, total);
            while (!line.empty() && (line.back() == '\r' || line.back() == '\n')) line.pop_back();
            if (line.rfind("HTTP/", 0) == 0) {
                s->headers.clear();
                s->statusCode = 0;
                s->contentLength = -1.0;
                size_t sp = line.find(' ');
                if (sp != std::string::npos) {
                    s->statusCode = std::atoi(line.c_str() + sp + 1);
                }
                return total;
            }
            if (line.empty()) {
                if (!s->headersEmitted && s->statusCode >= 200 && !(s->statusCode >= 300 && s->statusCode < 400)) {
                    s->headersEmitted = true;
                    if (s->onHeaders) s->onHeaders(s->statusCode, s->headers);
                }
                return total;
            }
            size_t colon = line.find(':');
            if (colon != std::string::npos && colon > 0) {
                std::string k = line.substr(0, colon);
                std::string v = line.substr(colon + 1);
                size_t b = 0;
                while (b < v.size() && (v[b] == ' ' || v[b] == '\t')) ++b;
                v.erase(0, b);
                std::string low = k;
                for (char &ch : low) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
                if (low == "content-length") {
                    s->contentLength = std::strtod(v.c_str(), nullptr);
                }
                s->headers.emplace_back(std::move(k), std::move(v));
            }
            return total;
        };

        auto streamBodyCb = +[](char *ptr, size_t size, size_t nmemb, void *userdata) -> size_t {
            size_t total = size * nmemb;
            auto *s = static_cast<StreamState *>(userdata);
            if (s->cancelFlag && s->cancelFlag->load(std::memory_order_acquire)) return 0;
            if (!s->headersEmitted) {
                long code = 0;
                if (s->getinfo) s->getinfo(s->curl, 0x200002 /*CURLINFO_RESPONSE_CODE*/, &code);
                s->statusCode = static_cast<int>(code);
                s->headersEmitted = true;
                if (s->onHeaders) s->onHeaders(s->statusCode, s->headers);
            }
            if (s->maxBytes > 0 && s->totalBytes + total > s->maxBytes) {
                s->chunkCallbackFailed = true;
                return 0;
            }
            s->totalBytes += total;
            if (s->onChunk && total > 0) {
                if (!s->onChunk(ptr, total, s->contentLength, static_cast<double>(s->totalBytes))) {
                    s->chunkCallbackFailed = true;
                    return 0;
                }
            }
            return total;
        };

        mEasySetopt(curl, 10002 /*CURLOPT_URL*/, req.url.c_str());
        mEasySetopt(curl, 52 /*CURLOPT_FOLLOWLOCATION*/, 1L);
        mEasySetopt(curl, 68 /*CURLOPT_MAXREDIRS*/, 5L);
        mEasySetopt(curl, 99 /*CURLOPT_NOSIGNAL*/, 1L);
        mEasySetopt(curl, 156 /*CURLOPT_CONNECTTIMEOUT_MS*/,
                    req.connectTimeoutMs > 0 ? req.connectTimeoutMs : 10000L);
        mEasySetopt(curl, 155 /*CURLOPT_TIMEOUT_MS*/, req.timeoutMs);
        if (req.idleTimeoutSec > 0) {
            mEasySetopt(curl, 19 /*CURLOPT_LOW_SPEED_LIMIT*/, 1L);
            mEasySetopt(curl, 20 /*CURLOPT_LOW_SPEED_TIME*/, req.idleTimeoutSec);
        }
        mEasySetopt(curl, 10018 /*CURLOPT_USERAGENT*/, "OpenFalcon/1.0 (Linux; aarch64; X3S)");
        mEasySetopt(curl, 10102 /*CURLOPT_ACCEPT_ENCODING*/, "");
        if (slist) {
            mEasySetopt(curl, 10023 /*CURLOPT_HTTPHEADER*/, slist);
        }
        if (req.method != "GET") {
            mEasySetopt(curl, 10036 /*CURLOPT_CUSTOMREQUEST*/, req.method.c_str());
        }
        if (!req.body.empty() || req.method == "POST" || req.method == "PUT" || req.method == "PATCH") {
            mEasySetopt(curl, 10015 /*CURLOPT_POSTFIELDS*/, req.body.data());
            mEasySetopt(curl, 60 /*CURLOPT_POSTFIELDSIZE*/, static_cast<long>(req.body.size()));
        }

        mEasySetopt(curl, 20011 /*CURLOPT_WRITEFUNCTION*/, static_cast<size_t(*)(char*,size_t,size_t,void*)>(streamBodyCb));
        mEasySetopt(curl, 10001 /*CURLOPT_WRITEDATA*/, &st);
        mEasySetopt(curl, 20079 /*CURLOPT_HEADERFUNCTION*/, static_cast<size_t(*)(char*,size_t,size_t,void*)>(streamHdrCb));
        mEasySetopt(curl, 10029 /*CURLOPT_HEADERDATA*/, &st);
        if (req.cancelFlag) {
            mEasySetopt(curl, 43 /*CURLOPT_NOPROGRESS*/, 0L);
            mEasySetopt(curl, 20056 /*CURLOPT_PROGRESSFUNCTION*/, &HttpCurlApi::progressAbortCb);
            mEasySetopt(curl, 10057 /*CURLOPT_PROGRESSDATA*/, req.cancelFlag.get());
        }

        int rc = mEasyPerform(curl);
        long httpCode = 0;
        mEasyGetinfo(curl, 0x200002 /*CURLINFO_RESPONSE_CODE*/, &httpCode);
        if (slist) mSlistFreeAll(slist);
        mEasyCleanup(curl);

        out.statusCode = static_cast<int>(httpCode != 0 ? httpCode : st.statusCode);
        out.headers = std::move(st.headers);
        if (!st.headersEmitted && rc == 0 && !(req.cancelFlag && req.cancelFlag->load(std::memory_order_acquire))) {
            st.headersEmitted = true;
            if (onHeaders) onHeaders(out.statusCode, out.headers);
        }

        if (req.cancelFlag && req.cancelFlag->load(std::memory_order_acquire)) {
            out.netOk = false;
            out.aborted = true;
            out.errorMsg = "aborted";
        } else if (rc == 0 && !st.chunkCallbackFailed) {
            out.netOk = true;
        } else {
            out.netOk = false;
            const char *es = mEasyStrerror ? mEasyStrerror(rc) : nullptr;
            out.errorMsg = st.chunkCallbackFailed ? "stream write limit or handler error"
                                                  : (es ? es : ("curl error " + std::to_string(rc)));
        }
        return out;
    }

private:
    using EasyInitFn = void *(*)();
    using EasySetoptFn = int (*)(void *, int, ...);
    using EasyPerformFn = int (*)(void *);
    using EasyGetinfoFn = int (*)(void *, int, ...);
    using EasyCleanupFn = void (*)(void *);
    using EasyStrerrorFn = const char *(*)(int);
    using EasySendFn = int (*)(void *, const void *, size_t, size_t *);
    using EasyRecvFn = int (*)(void *, void *, size_t, size_t *);
    using SlistAppendFn = void *(*)(void *, const char *);
    using SlistFreeAllFn = void (*)(void *);

    EasyInitFn mEasyInit = nullptr;
    EasySetoptFn mEasySetopt = nullptr;
    EasyPerformFn mEasyPerform = nullptr;
    EasyGetinfoFn mEasyGetinfo = nullptr;
    EasyCleanupFn mEasyCleanup = nullptr;
    EasyStrerrorFn mEasyStrerror = nullptr;
    EasySendFn mEasySend = nullptr;
    EasyRecvFn mEasyRecv = nullptr;
    SlistAppendFn mSlistAppend = nullptr;
    SlistFreeAllFn mSlistFreeAll = nullptr;
    bool mReady = false;

    HttpCurlApi() {
        void *h = RTLD_DEFAULT;
        if (!dlsym(h, "curl_easy_init")) {
            h = dlopen("libcurl.so.4", RTLD_LAZY | RTLD_GLOBAL);
        }
        if (!h) return;
        mEasyInit = reinterpret_cast<EasyInitFn>(dlsym(h, "curl_easy_init"));
        mEasySetopt = reinterpret_cast<EasySetoptFn>(dlsym(h, "curl_easy_setopt"));
        mEasyPerform = reinterpret_cast<EasyPerformFn>(dlsym(h, "curl_easy_perform"));
        mEasyGetinfo = reinterpret_cast<EasyGetinfoFn>(dlsym(h, "curl_easy_getinfo"));
        mEasyCleanup = reinterpret_cast<EasyCleanupFn>(dlsym(h, "curl_easy_cleanup"));
        mEasyStrerror = reinterpret_cast<EasyStrerrorFn>(dlsym(h, "curl_easy_strerror"));
        mEasySend = reinterpret_cast<EasySendFn>(dlsym(h, "curl_easy_send"));
        mEasyRecv = reinterpret_cast<EasyRecvFn>(dlsym(h, "curl_easy_recv"));
        mSlistAppend = reinterpret_cast<SlistAppendFn>(dlsym(h, "curl_slist_append"));
        mSlistFreeAll = reinterpret_cast<SlistFreeAllFn>(dlsym(h, "curl_slist_free_all"));
        mReady = mEasyInit && mEasySetopt && mEasyPerform && mEasyGetinfo &&
                 mEasyCleanup && mSlistAppend && mSlistFreeAll;
    }

    static int progressAbortCb(void *userdata, double, double, double, double) {
        auto *flag = static_cast<std::atomic<bool> *>(userdata);
        return (flag && flag->load(std::memory_order_acquire)) ? 1 : 0;
    }

    static size_t writeBodyCb(char *ptr, size_t size, size_t nmemb, void *userdata) {
        size_t total = size * nmemb;
        struct WriteState {
            std::string *buf;
            size_t maxBytes;
            std::atomic<bool> *cancelFlag;
        };
        auto *ws = static_cast<WriteState *>(userdata);
        if (ws->cancelFlag && ws->cancelFlag->load(std::memory_order_acquire)) {
            return 0;
        }
        if (ws->buf->size() + total > ws->maxBytes) {
            return 0;
        }
        ws->buf->append(ptr, total);
        return total;
    }

    static size_t writeHeaderCb(char *ptr, size_t size, size_t nmemb, void *userdata) {
        size_t total = size * nmemb;
        auto *hdrs = static_cast<std::vector<std::pair<std::string, std::string>> *>(userdata);
        std::string line(ptr, total);
        while (!line.empty() && (line.back() == '\r' || line.back() == '\n')) line.pop_back();
        if (line.rfind("HTTP/", 0) == 0) {
            hdrs->clear();
            return total;
        }
        size_t colon = line.find(':');
        if (colon != std::string::npos && colon > 0) {
            std::string k = line.substr(0, colon);
            std::string v = line.substr(colon + 1);
            size_t b = 0;
            while (b < v.size() && (v[b] == ' ' || v[b] == '\t')) ++b;
            v.erase(0, b);
            hdrs->emplace_back(std::move(k), std::move(v));
        }
        return total;
    }

    static std::string shellQuoteSingle(const std::string &s) {
        std::string out = "'";
        for (char c : s) {
            if (c == '\'') out += "'\\''";
            else out.push_back(c);
        }
        out.push_back('\'');
        return out;
    }

    static HttpResponseData performCliFallback(const HttpRequestSpec &req) {
        HttpResponseData out;
        long sec = std::max<long>(2, (req.timeoutMs + 999) / 1000);
        std::string cmd = "curl -sS -L -m " + std::to_string(sec) + " -X " + shellQuoteSingle(req.method);
        for (const auto &kv : req.headers) {
            if (!kv.first.empty()) {
                cmd += " -H " + shellQuoteSingle(kv.first + ": " + kv.second);
            }
        }
        if (!req.body.empty()) {
            cmd += " --data-raw " + shellQuoteSingle(req.body);
        }
        cmd += " -w '\\n__OF_HTTP_STATUS__:%{http_code}' " + shellQuoteSingle(req.url) + " 2>&1";
        std::string raw = runCmdCapture(cmd);
        const std::string marker = "\n__OF_HTTP_STATUS__:";
        size_t pos = raw.rfind(marker);
        if (pos == std::string::npos) {
            out.errorMsg = raw.empty() ? "curl execution failed" : raw;
            return out;
        }
        std::string codeStr = raw.substr(pos + marker.size());
        out.statusCode = std::atoi(codeStr.c_str());
        out.body = raw.substr(0, pos);
        if (out.statusCode > 0) {
            out.netOk = true;
        } else {
            out.netOk = false;
            out.errorMsg = out.body.empty() ? "network request failed" : out.body;
            out.body.clear();
        }
        return out;
    }
};

std::string urlEncodeComponent(const std::string &s) {
    static const char kHex[] = "0123456789ABCDEF";
    std::string out;
    out.reserve(s.size() * 2);
    for (unsigned char c : s) {
        if (std::isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~') {
            out.push_back(static_cast<char>(c));
        } else {
            out.push_back('%');
            out.push_back(kHex[(c >> 4) & 0xF]);
            out.push_back(kHex[c & 0xF]);
        }
    }
    return out;
}

static bool tryExtractRawBytes(JSContext *ctx, JSValueConst v, std::string &out) {
    if (!JS_IsObject(v)) return false;
    size_t sz = 0;
    uint8_t *ab = JS_GetArrayBuffer(ctx, &sz, v);
    if (ab) {
        out.assign(reinterpret_cast<const char *>(ab), sz);
        return true;
    }
    JS_FreeValue(ctx, JS_GetException(ctx));

    size_t byteOff = 0, byteLen = 0, bytesPerEl = 0;
    JSValue backed = JS_GetTypedArrayBuffer(ctx, v, &byteOff, &byteLen, &bytesPerEl);
    if (!JS_IsException(backed)) {
        size_t fullSz = 0;
        uint8_t *buf = JS_GetArrayBuffer(ctx, &fullSz, backed);
        if (!buf) JS_FreeValue(ctx, JS_GetException(ctx));
        if (buf && byteOff + byteLen <= fullSz) {
            out.assign(reinterpret_cast<const char *>(buf + byteOff), byteLen);
            JS_FreeValue(ctx, backed);
            return true;
        }
        JS_FreeValue(ctx, backed);
    } else {
        JS_FreeValue(ctx, JS_GetException(ctx));
    }
    return false;
}

static void parseHttpRequestOptions(JSContext *ctx,
                                    int argc,
                                    JSValueConst *argv,
                                    const char *forcedMethod,
                                    bool isStreamDefault,
                                    HttpRequestSpec &spec,
                                    JSValue &optsVal,
                                    JSValue &cbVal,
                                    JSValue &errCbVal,
                                    std::string &customReqId) {
    optsVal = JS_UNDEFINED;
    cbVal = JS_UNDEFINED;
    errCbVal = JS_UNDEFINED;
    customReqId.clear();
    if (forcedMethod) spec.method = forcedMethod;
    if (isStreamDefault) {
        spec.timeoutMs = 0;
        spec.connectTimeoutMs = 10000L;
        spec.idleTimeoutSec = 60L;
        spec.maxBytes = 16u * 1024u * 1024u;
    }

    if (argc >= 1 && JS_IsString(argv[0])) {
        const char *u = JS_ToCString(ctx, argv[0]);
        if (u) { spec.url = u; JS_FreeCString(ctx, u); }
        if (argc >= 2 && JS_IsFunction(ctx, argv[1])) {
            cbVal = argv[1];
        } else if (argc >= 2 && JS_IsObject(argv[1])) {
            optsVal = argv[1];
            if (argc >= 3 && JS_IsFunction(ctx, argv[2])) cbVal = argv[2];
        } else if (argc >= 2 && forcedMethod && strcmp(forcedMethod, "POST") == 0 && JS_IsString(argv[1])) {
            const char *b = JS_ToCString(ctx, argv[1]);
            if (b) { spec.body = b; JS_FreeCString(ctx, b); }
            if (argc >= 3 && JS_IsFunction(ctx, argv[2])) cbVal = argv[2];
        }
    } else if (argc >= 1 && JS_IsObject(argv[0])) {
        optsVal = argv[0];
        if (argc >= 3 && JS_IsFunction(ctx, argv[1]) && JS_IsFunction(ctx, argv[2])) {
            cbVal = argv[1];
            errCbVal = argv[2];
        } else if (argc >= 2 && JS_IsFunction(ctx, argv[1])) {
            cbVal = argv[1];
        }
    }

    bool hasContentType = false;
    if (JS_IsObject(optsVal)) {
        std::string optUrl = extractOptStrProp(ctx, optsVal, "url", "");
        if (!optUrl.empty()) spec.url = optUrl;

        customReqId = extractOptStrProp(ctx, optsVal, "requestId", "");

        if (!forcedMethod) {
            std::string m = extractOptStrProp(ctx, optsVal, "method", "");
            if (!m.empty()) {
                for (char &ch : m) ch = static_cast<char>(std::toupper(static_cast<unsigned char>(ch)));
                spec.method = std::move(m);
            }
        }

        JSValue tv = JS_GetPropertyStr(ctx, optsVal, "timeout");
        double tnum = 0;
        if (JS_IsNumber(tv) && JS_ToFloat64(ctx, &tnum, tv) == 0) {
            if (tnum > 0) {
                long ms = (tnum <= 120.0) ? static_cast<long>(tnum * 1000.0) : static_cast<long>(tnum);
                spec.timeoutMs = std::clamp<long>(ms, 1000L, 600000L);
            } else if (tnum == 0 && isStreamDefault) {
                spec.timeoutMs = 0;
            }
        }
        JS_FreeValue(ctx, tv);

        JSValue ctv = JS_GetPropertyStr(ctx, optsVal, "connectTimeout");
        double ctnum = 0;
        if (JS_IsNumber(ctv) && JS_ToFloat64(ctx, &ctnum, ctv) == 0 && ctnum > 0) {
            long ms = (ctnum <= 120.0) ? static_cast<long>(ctnum * 1000.0) : static_cast<long>(ctnum);
            spec.connectTimeoutMs = std::clamp<long>(ms, 500L, 60000L);
        }
        JS_FreeValue(ctx, ctv);

        JSValue itv = JS_GetPropertyStr(ctx, optsVal, "idleTimeout");
        double itnum = 0;
        if (JS_IsNumber(itv) && JS_ToFloat64(ctx, &itnum, itv) == 0 && itnum >= 0) {
            long sec = (itnum > 1000.0) ? static_cast<long>(itnum / 1000.0) : static_cast<long>(itnum);
            spec.idleTimeoutSec = std::clamp<long>(sec, 0L, 600L);
        }
        JS_FreeValue(ctx, itv);

        JSValue mbv = JS_GetPropertyStr(ctx, optsVal, "maxBytes");
        double mbnum = 0;
        if (JS_IsNumber(mbv) && JS_ToFloat64(ctx, &mbnum, mbv) == 0 && mbnum >= 0) {
            spec.maxBytes = (mbnum == 0) ? (64u * 1024u * 1024u)
                                         : static_cast<size_t>(std::min<double>(mbnum, 64.0 * 1024.0 * 1024.0));
        }
        JS_FreeValue(ctx, mbv);

        for (const char *hk : {"headers", "header"}) {
            JSValue hv = JS_GetPropertyStr(ctx, optsVal, hk);
            if (JS_IsObject(hv)) {
                JSPropertyEnum *tab = nullptr;
                uint32_t len = 0;
                if (JS_GetOwnPropertyNames(ctx, &tab, &len, hv, JS_GPN_STRING_MASK | JS_GPN_ENUM_ONLY) == 0) {
                    for (uint32_t i = 0; i < len; ++i) {
                        const char *k = JS_AtomToCString(ctx, tab[i].atom);
                        JSValue vv = JS_GetProperty(ctx, hv, tab[i].atom);
                        const char *vs = JS_ToCString(ctx, vv);
                        if (k && vs) {
                            std::string ks(k);
                            std::string low = ks;
                            for (char &ch : low) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
                            if (low == "content-type") hasContentType = true;
                            spec.headers.emplace_back(std::move(ks), std::string(vs));
                        }
                        if (vs) JS_FreeCString(ctx, vs);
                        if (k) JS_FreeCString(ctx, k);
                        JS_FreeValue(ctx, vv);
                        JS_FreeAtom(ctx, tab[i].atom);
                    }
                    js_free(ctx, tab);
                }
            }
            JS_FreeValue(ctx, hv);
        }

        JSValue dv = JS_GetPropertyStr(ctx, optsVal, "body");
        if (JS_IsUndefined(dv)) {
            JS_FreeValue(ctx, dv);
            dv = JS_GetPropertyStr(ctx, optsVal, "data");
        }
        if (!JS_IsUndefined(dv) && !JS_IsNull(dv)) {
            if (JS_IsString(dv)) {
                const char *s = JS_ToCString(ctx, dv);
                if (s) { spec.body = s; JS_FreeCString(ctx, s); }
            } else if (tryExtractRawBytes(ctx, dv, spec.body)) {
                // Binary body copied directly into spec.body
            } else if (JS_IsObject(dv)) {
                if (spec.method == "GET" || spec.method == "HEAD") {
                    JSPropertyEnum *tab = nullptr;
                    uint32_t len = 0;
                    if (JS_GetOwnPropertyNames(ctx, &tab, &len, dv, JS_GPN_STRING_MASK | JS_GPN_ENUM_ONLY) == 0) {
                        std::string qs;
                        for (uint32_t i = 0; i < len; ++i) {
                            const char *k = JS_AtomToCString(ctx, tab[i].atom);
                            JSValue vv = JS_GetProperty(ctx, dv, tab[i].atom);
                            if (!JS_IsUndefined(vv) && !JS_IsNull(vv)) {
                                const char *vs = JS_ToCString(ctx, vv);
                                if (k && vs) {
                                    if (!qs.empty()) qs.push_back('&');
                                    qs += urlEncodeComponent(k) + "=" + urlEncodeComponent(vs);
                                }
                                if (vs) JS_FreeCString(ctx, vs);
                            }
                            if (k) JS_FreeCString(ctx, k);
                            JS_FreeValue(ctx, vv);
                            JS_FreeAtom(ctx, tab[i].atom);
                        }
                        js_free(ctx, tab);
                        if (!qs.empty()) {
                            spec.url += (spec.url.find('?') == std::string::npos ? "?" : "&") + qs;
                        }
                    }
                } else {
                    JSValue jsonStr = JS_JSONStringify(ctx, dv, JS_UNDEFINED, JS_UNDEFINED);
                    if (JS_IsString(jsonStr)) {
                        const char *s = JS_ToCString(ctx, jsonStr);
                        if (s) { spec.body = s; JS_FreeCString(ctx, s); }
                    }
                    JS_FreeValue(ctx, jsonStr);
                    if (!hasContentType) {
                        spec.headers.emplace_back("Content-Type", "application/json");
                    }
                }
            }
        }
        JS_FreeValue(ctx, dv);

        for (const char *rk : {"dataType", "responseType"}) {
            JSValue rv = JS_GetPropertyStr(ctx, optsVal, rk);
            if (JS_IsString(rv)) {
                const char *s = JS_ToCString(ctx, rv);
                if (s) {
                    if (strcmp(s, "json") == 0) spec.parseJsonData = true;
                    else if (strcmp(s, "arraybuffer") == 0 || strcmp(s, "binary") == 0 || strcmp(s, "buffer") == 0) {
                        spec.responseBinary = true;
                    }
                    JS_FreeCString(ctx, s);
                }
            }
            JS_FreeValue(ctx, rv);
        }
    }
}

static JSValue buildHeadersJsObj(JSContext *ctx, const std::vector<std::pair<std::string, std::string>> &headers) {
    JSValue hdrObj = JS_NewObject(ctx);
    for (const auto &kv : headers) {
        JS_SetPropertyStr(ctx, hdrObj, kv.first.c_str(), JS_NewString(ctx, kv.second.c_str()));
    }
    return hdrObj;
}

static JSValue js_http_abort_bound(JSContext *ctx, JSValueConst, int, JSValueConst *, int, JSValue *funcData) {
    const char *s = JS_ToCString(ctx, funcData[0]);
    bool ok = false;
    if (s) {
        ok = abortHttpRequestById(s);
        JS_FreeCString(ctx, s);
    }
    return JS_NewBool(ctx, ok);
}

JSValue js_http_abort(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    if (argc < 1 || !JS_IsString(argv[0])) return JS_FALSE;
    const char *s = JS_ToCString(ctx, argv[0]);
    bool ok = false;
    if (s) {
        ok = abortHttpRequestById(s);
        JS_FreeCString(ctx, s);
    }
    return JS_NewBool(ctx, ok);
}

JSValue js_http_request_impl(JSContext *ctx, int argc, JSValueConst *argv, const char *forcedMethod) {
    JSValue resolvingFuncs[2] = {JS_UNDEFINED, JS_UNDEFINED};
    JSValue promise = JS_NewPromiseCapability(ctx, resolvingFuncs);

    HttpRequestSpec spec;
    JSValue optsVal = JS_UNDEFINED;
    JSValue cbVal = JS_UNDEFINED;
    JSValue errCbVal = JS_UNDEFINED;
    std::string customReqId;
    parseHttpRequestOptions(ctx, argc, argv, forcedMethod, false, spec, optsVal, cbVal, errCbVal, customReqId);

    auto looper = JQuick::getJSLooper(JS_GetRuntime(ctx));
    if (spec.url.empty() || !looper.get()) {
        JSValue errObj = JS_NewObject(ctx);
        JS_SetPropertyStr(ctx, errObj, "statusCode", JS_NewInt32(ctx, 0));
        JS_SetPropertyStr(ctx, errObj, "status", JS_NewInt32(ctx, 0));
        JS_SetPropertyStr(ctx, errObj, "ok", JS_FALSE);
        JS_SetPropertyStr(ctx, errObj, "aborted", JS_FALSE);
        JS_SetPropertyStr(ctx, errObj, "error", JS_NewString(ctx, "invalid url"));
        JS_SetPropertyStr(ctx, errObj, "message", JS_NewString(ctx, "invalid url"));
        if (JS_IsObject(optsVal)) {
            JSValue failFn = JS_GetPropertyStr(ctx, optsVal, "fail");
            if (JS_IsFunction(ctx, failFn)) {
                JSValue r = JS_Call(ctx, failFn, optsVal, 1, &errObj);
                JS_FreeValue(ctx, r);
            }
            JS_FreeValue(ctx, failFn);
            JSValue compFn = JS_GetPropertyStr(ctx, optsVal, "complete");
            if (JS_IsFunction(ctx, compFn)) {
                JSValue r = JS_Call(ctx, compFn, optsVal, 1, &errObj);
                JS_FreeValue(ctx, r);
            }
            JS_FreeValue(ctx, compFn);
        }
        if (JS_IsFunction(ctx, errCbVal)) {
            JSValue r = JS_Call(ctx, errCbVal, JS_UNDEFINED, 1, &errObj);
            JS_FreeValue(ctx, r);
        } else if (JS_IsFunction(ctx, cbVal)) {
            JSValue r = JS_Call(ctx, cbVal, JS_UNDEFINED, 1, &errObj);
            JS_FreeValue(ctx, r);
        }
        if (JS_IsFunction(ctx, resolvingFuncs[1])) {
            JSValue r = JS_Call(ctx, resolvingFuncs[1], JS_UNDEFINED, 1, &errObj);
            JS_FreeValue(ctx, r);
        }
        JS_FreeValue(ctx, errObj);
        JS_FreeValue(ctx, resolvingFuncs[0]);
        JS_FreeValue(ctx, resolvingFuncs[1]);
        return promise;
    }

    std::string reqKey = customReqId.empty() ? ("h" + std::to_string(g_httpReqSeq++)) : customReqId;
    spec.cancelFlag = registerHttpCancelFlag(reqKey);
    DomBridge *domNow = DomBridge::fromContext(ctx);
    const uint64_t ctxGen = domNow ? domNow->contextGeneration() : 0;

    JS_SetPropertyStr(ctx, promise, "reqId", JS_NewString(ctx, reqKey.c_str()));

    JSValue global = JS_GetGlobalObject(ctx);
    JSValue map = JS_GetPropertyStr(ctx, global, "__of_http_cbs");
    if (!JS_IsObject(map)) {
        JS_FreeValue(ctx, map);
        map = JS_NewObject(ctx);
        JS_SetPropertyStr(ctx, global, "__of_http_cbs", JS_DupValue(ctx, map));
    }
    JSValue slot = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, slot, "opts", JS_DupValue(ctx, optsVal));
    JS_SetPropertyStr(ctx, slot, "cb", JS_DupValue(ctx, cbVal));
    JS_SetPropertyStr(ctx, slot, "errCb", JS_DupValue(ctx, errCbVal));
    JS_SetPropertyStr(ctx, slot, "resolve", resolvingFuncs[0]);
    JS_SetPropertyStr(ctx, slot, "reject", resolvingFuncs[1]);
    JS_SetPropertyStr(ctx, slot, "parseJson", JS_NewBool(ctx, spec.parseJsonData));
    JS_SetPropertyStr(ctx, slot, "responseBinary", JS_NewBool(ctx, spec.responseBinary));
    JS_SetPropertyStr(ctx, map, reqKey.c_str(), slot);
    JS_FreeValue(ctx, map);
    JS_FreeValue(ctx, global);

    std::thread([looper, ctx, ctxGen, reqKey, spec = std::move(spec)]() mutable {
        ScopedHttpCancelGuard cancelGuard{reqKey};
        HttpResponseData resp = HttpCurlApi::instance().perform(spec);

        class HttpDoneTask : public JQuick::Task {
        public:
            JSContext *mCtx;
            uint64_t mCtxGen;
            std::string mKey;
            HttpResponseData mResp;
            HttpDoneTask(JSContext *c, uint64_t cg, std::string k, HttpResponseData &&r)
                : mCtx(c), mCtxGen(cg), mKey(std::move(k)), mResp(std::move(r)) {}

            void run() override {
                DomBridge *dom = DomBridge::fromContext(mCtx);
                if (!dom || dom->contextGeneration() != mCtxGen) return;

                JSValue global = JS_GetGlobalObject(mCtx);
                JSValue map = JS_GetPropertyStr(mCtx, global, "__of_http_cbs");
                if (JS_IsObject(map)) {
                    JSValue slot = JS_GetPropertyStr(mCtx, map, mKey.c_str());
                    JSAtom prop = JS_NewAtom(mCtx, mKey.c_str());
                    JS_DeleteProperty(mCtx, map, prop, 0);
                    JS_FreeAtom(mCtx, prop);

                    if (JS_IsObject(slot)) {
                        JSValue opts = JS_GetPropertyStr(mCtx, slot, "opts");
                        JSValue cb = JS_GetPropertyStr(mCtx, slot, "cb");
                        JSValue errCb = JS_GetPropertyStr(mCtx, slot, "errCb");
                        JSValue resolveFn = JS_GetPropertyStr(mCtx, slot, "resolve");
                        JSValue rejectFn = JS_GetPropertyStr(mCtx, slot, "reject");
                        JSValue pjVal = JS_GetPropertyStr(mCtx, slot, "parseJson");
                        bool parseJson = JS_ToBool(mCtx, pjVal) > 0;
                        JS_FreeValue(mCtx, pjVal);
                        JSValue binVal = JS_GetPropertyStr(mCtx, slot, "responseBinary");
                        bool responseBinary = JS_ToBool(mCtx, binVal) > 0;
                        JS_FreeValue(mCtx, binVal);

                        JSValue resObj = JS_NewObject(mCtx);
                        JS_SetPropertyStr(mCtx, resObj, "statusCode", JS_NewInt32(mCtx, mResp.statusCode));
                        JS_SetPropertyStr(mCtx, resObj, "status", JS_NewInt32(mCtx, mResp.statusCode));
                        JS_SetPropertyStr(mCtx, resObj, "ok",
                                          JS_NewBool(mCtx, mResp.netOk && mResp.statusCode >= 200 && mResp.statusCode < 300));
                        JS_SetPropertyStr(mCtx, resObj, "aborted", JS_NewBool(mCtx, mResp.aborted));

                        JSValue hdrObj = buildHeadersJsObj(mCtx, mResp.headers);
                        JS_SetPropertyStr(mCtx, resObj, "headers", JS_DupValue(mCtx, hdrObj));
                        JS_SetPropertyStr(mCtx, resObj, "header", hdrObj);

                        if (mResp.netOk) {
                            if (responseBinary) {
                                JSValue ab = JS_NewArrayBufferCopy(
                                    mCtx, reinterpret_cast<const uint8_t *>(mResp.body.data()), mResp.body.size());
                                JS_SetPropertyStr(mCtx, resObj, "body", JS_DupValue(mCtx, ab));
                                JS_SetPropertyStr(mCtx, resObj, "data", ab);
                            } else {
                                JSValue bodyVal = JS_NewStringLen(mCtx, mResp.body.data(), mResp.body.size());
                                JS_SetPropertyStr(mCtx, resObj, "body", JS_DupValue(mCtx, bodyVal));
                                JS_SetPropertyStr(mCtx, resObj, "result", JS_DupValue(mCtx, bodyVal));
                                if (parseJson && !mResp.body.empty()) {
                                    JSValue parsed = JS_ParseJSON(mCtx, mResp.body.c_str(), mResp.body.size(), "<http_json>");
                                    if (JS_IsException(parsed)) {
                                        JS_FreeValue(mCtx, JS_GetException(mCtx));
                                        JS_SetPropertyStr(mCtx, resObj, "data", bodyVal);
                                    } else {
                                        JS_SetPropertyStr(mCtx, resObj, "data", parsed);
                                        JS_FreeValue(mCtx, bodyVal);
                                    }
                                } else {
                                    JS_SetPropertyStr(mCtx, resObj, "data", bodyVal);
                                }
                            }

                            if (JS_IsObject(opts)) {
                                JSValue sucFn = JS_GetPropertyStr(mCtx, opts, "success");
                                if (JS_IsFunction(mCtx, sucFn)) {
                                    JSValue r = JS_Call(mCtx, sucFn, opts, 1, &resObj);
                                    JS_FreeValue(mCtx, r);
                                }
                                JS_FreeValue(mCtx, sucFn);
                            }
                        } else {
                            JS_SetPropertyStr(mCtx, resObj, "error", JS_NewString(mCtx, mResp.errorMsg.c_str()));
                            JS_SetPropertyStr(mCtx, resObj, "errMsg", JS_NewString(mCtx, mResp.errorMsg.c_str()));
                            JS_SetPropertyStr(mCtx, resObj, "message", JS_NewString(mCtx, mResp.errorMsg.c_str()));

                            if (JS_IsObject(opts)) {
                                JSValue failFn = JS_GetPropertyStr(mCtx, opts, "fail");
                                if (!JS_IsFunction(mCtx, failFn)) {
                                    JS_FreeValue(mCtx, failFn);
                                    failFn = JS_GetPropertyStr(mCtx, opts, "error");
                                }
                                if (JS_IsFunction(mCtx, failFn)) {
                                    JSValue r = JS_Call(mCtx, failFn, opts, 1, &resObj);
                                    JS_FreeValue(mCtx, r);
                                }
                                JS_FreeValue(mCtx, failFn);
                            }
                        }

                        if (JS_IsObject(opts)) {
                            JSValue compFn = JS_GetPropertyStr(mCtx, opts, "complete");
                            if (JS_IsFunction(mCtx, compFn)) {
                                JSValue r = JS_Call(mCtx, compFn, opts, 1, &resObj);
                                JS_FreeValue(mCtx, r);
                            }
                            JS_FreeValue(mCtx, compFn);
                        }

                        if (JS_IsFunction(mCtx, errCb)) {
                            JSValue targetCb = mResp.netOk ? cb : errCb;
                            if (JS_IsFunction(mCtx, targetCb)) {
                                JSValue r = JS_Call(mCtx, targetCb, JS_UNDEFINED, 1, &resObj);
                                JS_FreeValue(mCtx, r);
                            }
                        } else if (JS_IsFunction(mCtx, cb)) {
                            JSValue r = JS_Call(mCtx, cb, JS_UNDEFINED, 1, &resObj);
                            JS_FreeValue(mCtx, r);
                        }

                        JSValue settleFn = mResp.netOk ? resolveFn : rejectFn;
                        if (JS_IsFunction(mCtx, settleFn)) {
                            JSValue r = JS_Call(mCtx, settleFn, JS_UNDEFINED, 1, &resObj);
                            JS_FreeValue(mCtx, r);
                        }

                        JS_FreeValue(mCtx, resObj);
                        JS_FreeValue(mCtx, opts);
                        JS_FreeValue(mCtx, cb);
                        JS_FreeValue(mCtx, errCb);
                        JS_FreeValue(mCtx, resolveFn);
                        JS_FreeValue(mCtx, rejectFn);
                    }
                    JS_FreeValue(mCtx, slot);
                }
                JS_FreeValue(mCtx, map);
                JS_FreeValue(mCtx, global);

                JSContext *c1 = nullptr;
                while (JS_ExecutePendingJob(JS_GetRuntime(mCtx), &c1) > 0) {}
                dom->markWindowDirty();
            }
        };

        looper->enqueueAt(new HttpDoneTask(ctx, ctxGen, reqKey, std::move(resp)),
                          jquick_get_current_time(), 0);
    }).detach();

    return promise;
}

JSValue js_http_requestStream(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    JSValue resolvingFuncs[2] = {JS_UNDEFINED, JS_UNDEFINED};
    JSValue promise = JS_NewPromiseCapability(ctx, resolvingFuncs);

    HttpRequestSpec spec;
    JSValue optsVal = JS_UNDEFINED;
    JSValue cbVal = JS_UNDEFINED;
    JSValue errCbVal = JS_UNDEFINED;
    std::string customReqId;
    parseHttpRequestOptions(ctx, argc, argv, nullptr, true, spec, optsVal, cbVal, errCbVal, customReqId);

    bool binaryChunks = true;
    JSValue cbsObj = (argc >= 2 && JS_IsObject(argv[1]) && JS_IsObject(argv[0])) ? argv[1] : optsVal;
    auto pickFn = [&](const char *name) -> JSValue {
        if (JS_IsObject(cbsObj)) {
            JSValue f = JS_GetPropertyStr(ctx, cbsObj, name);
            if (JS_IsFunction(ctx, f)) return f;
            JS_FreeValue(ctx, f);
        }
        if (JS_IsObject(optsVal) && JS_VALUE_GET_PTR(cbsObj) != JS_VALUE_GET_PTR(optsVal)) {
            JSValue f = JS_GetPropertyStr(ctx, optsVal, name);
            if (JS_IsFunction(ctx, f)) return f;
            JS_FreeValue(ctx, f);
        }
        return JS_UNDEFINED;
    };
    if (JS_IsObject(optsVal)) {
        JSValue bv = JS_GetPropertyStr(ctx, optsVal, "binary");
        if (JS_IsBool(bv)) binaryChunks = JS_ToBool(ctx, bv) > 0;
        JS_FreeValue(ctx, bv);
    }

    JSValue onHeadersFn = pickFn("onHeaders");
    JSValue onChunkFn = pickFn("onChunk");
    JSValue onCompleteFn = pickFn("onComplete");
    JSValue onErrorFn = pickFn("onError");

    std::string reqKey = customReqId.empty() ? ("hs" + std::to_string(g_httpReqSeq++)) : customReqId;
    auto looper = JQuick::getJSLooper(JS_GetRuntime(ctx));
    if (spec.url.empty() || !looper.get()) {
        JSValue errObj = JS_NewObject(ctx);
        JS_SetPropertyStr(ctx, errObj, "statusCode", JS_NewInt32(ctx, 0));
        JS_SetPropertyStr(ctx, errObj, "status", JS_NewInt32(ctx, 0));
        JS_SetPropertyStr(ctx, errObj, "ok", JS_FALSE);
        JS_SetPropertyStr(ctx, errObj, "aborted", JS_FALSE);
        JS_SetPropertyStr(ctx, errObj, "error", JS_NewString(ctx, "invalid url"));
        JS_SetPropertyStr(ctx, errObj, "message", JS_NewString(ctx, "invalid url"));
        if (JS_IsFunction(ctx, onErrorFn)) {
            JSValue r = JS_Call(ctx, onErrorFn, JS_UNDEFINED, 1, &errObj);
            JS_FreeValue(ctx, r);
        }
        if (JS_IsFunction(ctx, resolvingFuncs[1])) {
            JSValue r = JS_Call(ctx, resolvingFuncs[1], JS_UNDEFINED, 1, &errObj);
            JS_FreeValue(ctx, r);
        }
        JS_FreeValue(ctx, errObj);
        JS_FreeValue(ctx, onHeadersFn);
        JS_FreeValue(ctx, onChunkFn);
        JS_FreeValue(ctx, onCompleteFn);
        JS_FreeValue(ctx, onErrorFn);
        JS_FreeValue(ctx, resolvingFuncs[0]);
        JS_FreeValue(ctx, resolvingFuncs[1]);

        JSValue handle = JS_NewObject(ctx);
        JS_SetPropertyStr(ctx, handle, "id", JS_NewString(ctx, reqKey.c_str()));
        JS_SetPropertyStr(ctx, handle, "promise", promise);
        JSValue keyVal = JS_NewString(ctx, reqKey.c_str());
        JS_SetPropertyStr(ctx, handle, "abort", JS_NewCFunctionData(ctx, js_http_abort_bound, 0, 0, 1, &keyVal));
        JS_FreeValue(ctx, keyVal);
        return handle;
    }

    spec.cancelFlag = registerHttpCancelFlag(reqKey);
    DomBridge *domNow = DomBridge::fromContext(ctx);
    const uint64_t ctxGen = domNow ? domNow->contextGeneration() : 0;

    JSValue global = JS_GetGlobalObject(ctx);
    JSValue map = JS_GetPropertyStr(ctx, global, "__of_http_stream_cbs");
    if (!JS_IsObject(map)) {
        JS_FreeValue(ctx, map);
        map = JS_NewObject(ctx);
        JS_SetPropertyStr(ctx, global, "__of_http_stream_cbs", JS_DupValue(ctx, map));
    }
    JSValue slot = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, slot, "onHeaders", onHeadersFn);
    JS_SetPropertyStr(ctx, slot, "onChunk", onChunkFn);
    JS_SetPropertyStr(ctx, slot, "onComplete", onCompleteFn);
    JS_SetPropertyStr(ctx, slot, "onError", onErrorFn);
    JS_SetPropertyStr(ctx, slot, "resolve", resolvingFuncs[0]);
    JS_SetPropertyStr(ctx, slot, "reject", resolvingFuncs[1]);
    JS_SetPropertyStr(ctx, slot, "binary", JS_NewBool(ctx, binaryChunks));
    JS_SetPropertyStr(ctx, map, reqKey.c_str(), slot);
    JS_FreeValue(ctx, map);
    JS_FreeValue(ctx, global);

    std::thread([looper, ctx, ctxGen, reqKey, spec = std::move(spec)]() mutable {
        ScopedHttpCancelGuard cancelGuard{reqKey};
        size_t totalBytes = 0;

        auto onHeaders = [&](int statusCode, const std::vector<std::pair<std::string, std::string>> &hdrs) {
            class StreamHdrTask : public JQuick::Task {
            public:
                JSContext *mCtx;
                uint64_t mCtxGen;
                std::string mKey;
                int mStatus;
                std::vector<std::pair<std::string, std::string>> mHdrs;
                StreamHdrTask(JSContext *c, uint64_t cg, std::string k, int st,
                              std::vector<std::pair<std::string, std::string>> h)
                    : mCtx(c), mCtxGen(cg), mKey(std::move(k)), mStatus(st), mHdrs(std::move(h)) {}
                void run() override {
                    DomBridge *dom = DomBridge::fromContext(mCtx);
                    if (!dom || dom->contextGeneration() != mCtxGen) return;
                    JSValue global = JS_GetGlobalObject(mCtx);
                    JSValue map = JS_GetPropertyStr(mCtx, global, "__of_http_stream_cbs");
                    if (JS_IsObject(map)) {
                        JSValue slot = JS_GetPropertyStr(mCtx, map, mKey.c_str());
                        if (JS_IsObject(slot)) {
                            JSValue fn = JS_GetPropertyStr(mCtx, slot, "onHeaders");
                            if (JS_IsFunction(mCtx, fn)) {
                                JSValue info = JS_NewObject(mCtx);
                                JS_SetPropertyStr(mCtx, info, "status", JS_NewInt32(mCtx, mStatus));
                                JS_SetPropertyStr(mCtx, info, "statusCode", JS_NewInt32(mCtx, mStatus));
                                JS_SetPropertyStr(mCtx, info, "ok",
                                                  JS_NewBool(mCtx, mStatus >= 200 && mStatus < 300));
                                JS_SetPropertyStr(mCtx, info, "headers", buildHeadersJsObj(mCtx, mHdrs));
                                JSValue r = JS_Call(mCtx, fn, JS_UNDEFINED, 1, &info);
                                if (JS_IsException(r)) JS_FreeValue(mCtx, JS_GetException(mCtx));
                                JS_FreeValue(mCtx, r);
                                JS_FreeValue(mCtx, info);
                            }
                            JS_FreeValue(mCtx, fn);
                        }
                        JS_FreeValue(mCtx, slot);
                    }
                    JS_FreeValue(mCtx, map);
                    JS_FreeValue(mCtx, global);
                    JSContext *c1 = nullptr;
                    while (JS_ExecutePendingJob(JS_GetRuntime(mCtx), &c1) > 0) {}
                }
            };
            looper->enqueueAt(new StreamHdrTask(ctx, ctxGen, reqKey, statusCode, hdrs),
                              jquick_get_current_time(), 0);
        };

        auto onChunk = [&](const char *data, size_t len, double, double) -> bool {
            totalBytes += len;
            std::string chunk(data, len);
            class StreamChunkTask : public JQuick::Task {
            public:
                JSContext *mCtx;
                uint64_t mCtxGen;
                std::string mKey;
                std::string mChunk;
                StreamChunkTask(JSContext *c, uint64_t cg, std::string k, std::string ch)
                    : mCtx(c), mCtxGen(cg), mKey(std::move(k)), mChunk(std::move(ch)) {}
                void run() override {
                    DomBridge *dom = DomBridge::fromContext(mCtx);
                    if (!dom || dom->contextGeneration() != mCtxGen) return;
                    JSValue global = JS_GetGlobalObject(mCtx);
                    JSValue map = JS_GetPropertyStr(mCtx, global, "__of_http_stream_cbs");
                    if (JS_IsObject(map)) {
                        JSValue slot = JS_GetPropertyStr(mCtx, map, mKey.c_str());
                        if (JS_IsObject(slot)) {
                            JSValue fn = JS_GetPropertyStr(mCtx, slot, "onChunk");
                            JSValue bv = JS_GetPropertyStr(mCtx, slot, "binary");
                            bool isBin = JS_ToBool(mCtx, bv) > 0;
                            JS_FreeValue(mCtx, bv);
                            if (JS_IsFunction(mCtx, fn)) {
                                JSValue arg = isBin
                                    ? JS_NewArrayBufferCopy(mCtx, reinterpret_cast<const uint8_t *>(mChunk.data()), mChunk.size())
                                    : JS_NewStringLen(mCtx, mChunk.data(), mChunk.size());
                                JSValue r = JS_Call(mCtx, fn, JS_UNDEFINED, 1, &arg);
                                if (JS_IsException(r)) JS_FreeValue(mCtx, JS_GetException(mCtx));
                                JS_FreeValue(mCtx, r);
                                JS_FreeValue(mCtx, arg);
                            }
                            JS_FreeValue(mCtx, fn);
                        }
                        JS_FreeValue(mCtx, slot);
                    }
                    JS_FreeValue(mCtx, map);
                    JS_FreeValue(mCtx, global);
                    JSContext *c1 = nullptr;
                    while (JS_ExecutePendingJob(JS_GetRuntime(mCtx), &c1) > 0) {}
                    dom->markWindowDirty();
                }
            };
            looper->enqueueAt(new StreamChunkTask(ctx, ctxGen, reqKey, std::move(chunk)),
                              jquick_get_current_time(), 0);
            return true;
        };

        HttpResponseData resp = HttpCurlApi::instance().performStream(spec, onHeaders, onChunk);

        class StreamDoneTask : public JQuick::Task {
        public:
            JSContext *mCtx;
            uint64_t mCtxGen;
            std::string mKey;
            HttpResponseData mResp;
            size_t mTotalBytes;
            StreamDoneTask(JSContext *c, uint64_t cg, std::string k, HttpResponseData &&r, size_t tb)
                : mCtx(c), mCtxGen(cg), mKey(std::move(k)), mResp(std::move(r)), mTotalBytes(tb) {}
            void run() override {
                DomBridge *dom = DomBridge::fromContext(mCtx);
                if (!dom || dom->contextGeneration() != mCtxGen) return;
                JSValue global = JS_GetGlobalObject(mCtx);
                JSValue map = JS_GetPropertyStr(mCtx, global, "__of_http_stream_cbs");
                if (JS_IsObject(map)) {
                    JSValue slot = JS_GetPropertyStr(mCtx, map, mKey.c_str());
                    JSAtom prop = JS_NewAtom(mCtx, mKey.c_str());
                    JS_DeleteProperty(mCtx, map, prop, 0);
                    JS_FreeAtom(mCtx, prop);
                    if (JS_IsObject(slot)) {
                        JSValue onComp = JS_GetPropertyStr(mCtx, slot, "onComplete");
                        JSValue onErr = JS_GetPropertyStr(mCtx, slot, "onError");
                        JSValue resolveFn = JS_GetPropertyStr(mCtx, slot, "resolve");
                        JSValue rejectFn = JS_GetPropertyStr(mCtx, slot, "reject");

                        JSValue resObj = JS_NewObject(mCtx);
                        JS_SetPropertyStr(mCtx, resObj, "statusCode", JS_NewInt32(mCtx, mResp.statusCode));
                        JS_SetPropertyStr(mCtx, resObj, "status", JS_NewInt32(mCtx, mResp.statusCode));
                        JS_SetPropertyStr(mCtx, resObj, "ok",
                                          JS_NewBool(mCtx, mResp.netOk && mResp.statusCode >= 200 && mResp.statusCode < 300));
                        JS_SetPropertyStr(mCtx, resObj, "aborted", JS_NewBool(mCtx, mResp.aborted));
                        JS_SetPropertyStr(mCtx, resObj, "bytesReceived",
                                          JS_NewFloat64(mCtx, static_cast<double>(mTotalBytes)));
                        JS_SetPropertyStr(mCtx, resObj, "headers", buildHeadersJsObj(mCtx, mResp.headers));

                        if (mResp.netOk) {
                            if (JS_IsFunction(mCtx, onComp)) {
                                JSValue r = JS_Call(mCtx, onComp, JS_UNDEFINED, 1, &resObj);
                                if (JS_IsException(r)) JS_FreeValue(mCtx, JS_GetException(mCtx));
                                JS_FreeValue(mCtx, r);
                            }
                            if (JS_IsFunction(mCtx, resolveFn)) {
                                JSValue r = JS_Call(mCtx, resolveFn, JS_UNDEFINED, 1, &resObj);
                                JS_FreeValue(mCtx, r);
                            }
                        } else {
                            JS_SetPropertyStr(mCtx, resObj, "error", JS_NewString(mCtx, mResp.errorMsg.c_str()));
                            JS_SetPropertyStr(mCtx, resObj, "message", JS_NewString(mCtx, mResp.errorMsg.c_str()));
                            if (JS_IsFunction(mCtx, onErr)) {
                                JSValue r = JS_Call(mCtx, onErr, JS_UNDEFINED, 1, &resObj);
                                if (JS_IsException(r)) JS_FreeValue(mCtx, JS_GetException(mCtx));
                                JS_FreeValue(mCtx, r);
                            }
                            if (JS_IsFunction(mCtx, rejectFn)) {
                                JSValue r = JS_Call(mCtx, rejectFn, JS_UNDEFINED, 1, &resObj);
                                JS_FreeValue(mCtx, r);
                            }
                        }
                        JS_FreeValue(mCtx, resObj);
                        JS_FreeValue(mCtx, onComp);
                        JS_FreeValue(mCtx, onErr);
                        JS_FreeValue(mCtx, resolveFn);
                        JS_FreeValue(mCtx, rejectFn);
                    }
                    JS_FreeValue(mCtx, slot);
                }
                JS_FreeValue(mCtx, map);
                JS_FreeValue(mCtx, global);
                JSContext *c1 = nullptr;
                while (JS_ExecutePendingJob(JS_GetRuntime(mCtx), &c1) > 0) {}
                dom->markWindowDirty();
            }
        };
        looper->enqueueAt(new StreamDoneTask(ctx, ctxGen, reqKey, std::move(resp), totalBytes),
                          jquick_get_current_time(), 0);
    }).detach();

    JSValue handle = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, handle, "id", JS_NewString(ctx, reqKey.c_str()));
    JS_SetPropertyStr(ctx, handle, "promise", promise);
    JSValue keyVal = JS_NewString(ctx, reqKey.c_str());
    JS_SetPropertyStr(ctx, handle, "abort", JS_NewCFunctionData(ctx, js_http_abort_bound, 0, 0, 1, &keyVal));
    JS_FreeValue(ctx, keyVal);
    return handle;
}

JSValue js_http_downloadToFile(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    JSValue resolvingFuncs[2] = {JS_UNDEFINED, JS_UNDEFINED};
    JSValue promise = JS_NewPromiseCapability(ctx, resolvingFuncs);

    HttpRequestSpec spec;
    JSValue optsVal = JS_UNDEFINED;
    JSValue cbVal = JS_UNDEFINED;
    JSValue errCbVal = JS_UNDEFINED;
    std::string customReqId;
    parseHttpRequestOptions(ctx, argc, argv, nullptr, true, spec, optsVal, cbVal, errCbVal, customReqId);
    if (spec.timeoutMs == 0) spec.timeoutMs = 120000L;

    std::string rawDest;
    JSValue onProgressFn = JS_UNDEFINED;
    if (JS_IsObject(optsVal)) {
        rawDest = extractOptStrProp(ctx, optsVal, "dest",
                                    extractOptStrProp(ctx, optsVal, "path",
                                                      extractOptStrProp(ctx, optsVal, "filePath", "")));
        JSValue pf = JS_GetPropertyStr(ctx, optsVal, "onProgress");
        if (JS_IsFunction(ctx, pf)) onProgressFn = pf;
        else JS_FreeValue(ctx, pf);
    }

    std::string resolvedDest = resolveFsPath(ctx, rawDest, true);
    std::string reqKey = customReqId.empty() ? ("hd" + std::to_string(g_httpReqSeq++)) : customReqId;
    auto looper = JQuick::getJSLooper(JS_GetRuntime(ctx));

    if (spec.url.empty() || resolvedDest.empty() || !ensureParentDirPosix(resolvedDest) || !looper.get()) {
        std::string errMsg = spec.url.empty() ? "invalid url" : "EACCES: invalid destination path";
        JSValue errObj = JS_NewObject(ctx);
        JS_SetPropertyStr(ctx, errObj, "statusCode", JS_NewInt32(ctx, 0));
        JS_SetPropertyStr(ctx, errObj, "status", JS_NewInt32(ctx, 0));
        JS_SetPropertyStr(ctx, errObj, "ok", JS_FALSE);
        JS_SetPropertyStr(ctx, errObj, "aborted", JS_FALSE);
        JS_SetPropertyStr(ctx, errObj, "error", JS_NewString(ctx, errMsg.c_str()));
        JS_SetPropertyStr(ctx, errObj, "message", JS_NewString(ctx, errMsg.c_str()));
        if (JS_IsFunction(ctx, resolvingFuncs[1])) {
            JSValue r = JS_Call(ctx, resolvingFuncs[1], JS_UNDEFINED, 1, &errObj);
            JS_FreeValue(ctx, r);
        }
        JS_FreeValue(ctx, errObj);
        JS_FreeValue(ctx, onProgressFn);
        JS_FreeValue(ctx, resolvingFuncs[0]);
        JS_FreeValue(ctx, resolvingFuncs[1]);

        JSValue handle = JS_NewObject(ctx);
        JS_SetPropertyStr(ctx, handle, "id", JS_NewString(ctx, reqKey.c_str()));
        JS_SetPropertyStr(ctx, handle, "promise", promise);
        JSValue keyVal = JS_NewString(ctx, reqKey.c_str());
        JS_SetPropertyStr(ctx, handle, "abort", JS_NewCFunctionData(ctx, js_http_abort_bound, 0, 0, 1, &keyVal));
        JS_FreeValue(ctx, keyVal);
        return handle;
    }

    spec.cancelFlag = registerHttpCancelFlag(reqKey);
    DomBridge *domNow = DomBridge::fromContext(ctx);
    const uint64_t ctxGen = domNow ? domNow->contextGeneration() : 0;

    JSValue global = JS_GetGlobalObject(ctx);
    JSValue map = JS_GetPropertyStr(ctx, global, "__of_http_dl_cbs");
    if (!JS_IsObject(map)) {
        JS_FreeValue(ctx, map);
        map = JS_NewObject(ctx);
        JS_SetPropertyStr(ctx, global, "__of_http_dl_cbs", JS_DupValue(ctx, map));
    }
    JSValue slot = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, slot, "onProgress", onProgressFn);
    JS_SetPropertyStr(ctx, slot, "resolve", resolvingFuncs[0]);
    JS_SetPropertyStr(ctx, slot, "reject", resolvingFuncs[1]);
    JS_SetPropertyStr(ctx, map, reqKey.c_str(), slot);
    JS_FreeValue(ctx, map);
    JS_FreeValue(ctx, global);

    std::thread([looper, ctx, ctxGen, reqKey, rawDest, resolvedDest, spec = std::move(spec)]() mutable {
        ScopedHttpCancelGuard cancelGuard{reqKey};
        std::string partPath = resolvedDest + ".part." + std::to_string(getpid());
        FILE *fp = ::fopen(partPath.c_str(), "wb");
        size_t bytesWritten = 0;
        bool ioErr = (fp == nullptr);
        int64_t lastProgressMs = 0;

        auto postProgress = [&](double received, double total) {
            class DlProgTask : public JQuick::Task {
            public:
                JSContext *mCtx;
                uint64_t mCtxGen;
                std::string mKey;
                double mRecv;
                double mTotal;
                DlProgTask(JSContext *c, uint64_t cg, std::string k, double r, double t)
                    : mCtx(c), mCtxGen(cg), mKey(std::move(k)), mRecv(r), mTotal(t) {}
                void run() override {
                    DomBridge *dom = DomBridge::fromContext(mCtx);
                    if (!dom || dom->contextGeneration() != mCtxGen) return;
                    JSValue global = JS_GetGlobalObject(mCtx);
                    JSValue map = JS_GetPropertyStr(mCtx, global, "__of_http_dl_cbs");
                    if (JS_IsObject(map)) {
                        JSValue slot = JS_GetPropertyStr(mCtx, map, mKey.c_str());
                        if (JS_IsObject(slot)) {
                            JSValue fn = JS_GetPropertyStr(mCtx, slot, "onProgress");
                            if (JS_IsFunction(mCtx, fn)) {
                                JSValue ev = JS_NewObject(mCtx);
                                JS_SetPropertyStr(mCtx, ev, "received", JS_NewFloat64(mCtx, mRecv));
                                JS_SetPropertyStr(mCtx, ev, "total", JS_NewFloat64(mCtx, mTotal > 0 ? mTotal : 0));
                                double pct = (mTotal > 0) ? std::min(100.0, (mRecv * 100.0) / mTotal) : -1.0;
                                JS_SetPropertyStr(mCtx, ev, "percent", JS_NewFloat64(mCtx, pct));
                                JSValue r = JS_Call(mCtx, fn, JS_UNDEFINED, 1, &ev);
                                if (JS_IsException(r)) JS_FreeValue(mCtx, JS_GetException(mCtx));
                                JS_FreeValue(mCtx, r);
                                JS_FreeValue(mCtx, ev);
                            }
                            JS_FreeValue(mCtx, fn);
                        }
                        JS_FreeValue(mCtx, slot);
                    }
                    JS_FreeValue(mCtx, map);
                    JS_FreeValue(mCtx, global);
                    JSContext *c1 = nullptr;
                    while (JS_ExecutePendingJob(JS_GetRuntime(mCtx), &c1) > 0) {}
                }
            };
            looper->enqueueAt(new DlProgTask(ctx, ctxGen, reqKey, received, total),
                              jquick_get_current_time(), 0);
        };

        HttpResponseData resp;
        if (ioErr) {
            resp.errorMsg = "EIO: cannot open temporary download file";
        } else {
            spec.maxBytes = 0; // allow large downloads up to storage limit
            resp = HttpCurlApi::instance().performStream(
                spec,
                [](int, const std::vector<std::pair<std::string, std::string>> &) {},
                [&](const char *data, size_t len, double dltotal, double dlnow) -> bool {
                    if (len > 0 && ::fwrite(data, 1, len, fp) != len) {
                        ioErr = true;
                        return false;
                    }
                    bytesWritten += len;
                    struct timespec ts{};
                    clock_gettime(CLOCK_MONOTONIC, &ts);
                    int64_t nowMs = static_cast<int64_t>(ts.tv_sec) * 1000LL + ts.tv_nsec / 1000000LL;
                    if (lastProgressMs == 0 || (nowMs - lastProgressMs) >= 100) {
                        lastProgressMs = nowMs;
                        postProgress(dlnow > 0 ? dlnow : static_cast<double>(bytesWritten), dltotal);
                    }
                    return true;
                });
            ::fflush(fp);
            ::fsync(fileno(fp));
            ::fclose(fp);
            fp = nullptr;

            if (resp.netOk && !ioErr && resp.statusCode >= 200 && resp.statusCode < 300) {
                if (::rename(partPath.c_str(), resolvedDest.c_str()) != 0) {
                    resp.netOk = false;
                    resp.errorMsg = "EIO: failed moving downloaded file into place";
                    ::unlink(partPath.c_str());
                } else {
                    postProgress(static_cast<double>(bytesWritten), static_cast<double>(bytesWritten));
                }
            } else {
                ::unlink(partPath.c_str());
                if (ioErr && resp.errorMsg.empty()) resp.errorMsg = "EIO: disk write error";
            }
        }

        class DlDoneTask : public JQuick::Task {
        public:
            JSContext *mCtx;
            uint64_t mCtxGen;
            std::string mKey;
            std::string mRawDest;
            std::string mResolvedDest;
            HttpResponseData mResp;
            size_t mBytesWritten;
            DlDoneTask(JSContext *c, uint64_t cg, std::string k, std::string rd, std::string resd,
                       HttpResponseData &&r, size_t bw)
                : mCtx(c), mCtxGen(cg), mKey(std::move(k)), mRawDest(std::move(rd)),
                  mResolvedDest(std::move(resd)), mResp(std::move(r)), mBytesWritten(bw) {}
            void run() override {
                DomBridge *dom = DomBridge::fromContext(mCtx);
                if (!dom || dom->contextGeneration() != mCtxGen) return;
                JSValue global = JS_GetGlobalObject(mCtx);
                JSValue map = JS_GetPropertyStr(mCtx, global, "__of_http_dl_cbs");
                if (JS_IsObject(map)) {
                    JSValue slot = JS_GetPropertyStr(mCtx, map, mKey.c_str());
                    JSAtom prop = JS_NewAtom(mCtx, mKey.c_str());
                    JS_DeleteProperty(mCtx, map, prop, 0);
                    JS_FreeAtom(mCtx, prop);
                    if (JS_IsObject(slot)) {
                        JSValue resolveFn = JS_GetPropertyStr(mCtx, slot, "resolve");
                        JSValue rejectFn = JS_GetPropertyStr(mCtx, slot, "reject");
                        const bool httpOk = mResp.netOk && mResp.statusCode >= 200 && mResp.statusCode < 300;
                        JSValue resObj = JS_NewObject(mCtx);
                        JS_SetPropertyStr(mCtx, resObj, "statusCode", JS_NewInt32(mCtx, mResp.statusCode));
                        JS_SetPropertyStr(mCtx, resObj, "status", JS_NewInt32(mCtx, mResp.statusCode));
                        JS_SetPropertyStr(mCtx, resObj, "ok", JS_NewBool(mCtx, httpOk));
                        JS_SetPropertyStr(mCtx, resObj, "aborted", JS_NewBool(mCtx, mResp.aborted));
                        JS_SetPropertyStr(mCtx, resObj, "path",
                                          JS_NewString(mCtx, mRawDest.empty() ? mResolvedDest.c_str() : mRawDest.c_str()));
                        JS_SetPropertyStr(mCtx, resObj, "resolvedPath", JS_NewString(mCtx, mResolvedDest.c_str()));
                        JS_SetPropertyStr(mCtx, resObj, "bytesWritten",
                                          JS_NewFloat64(mCtx, static_cast<double>(mBytesWritten)));
                        JS_SetPropertyStr(mCtx, resObj, "headers", buildHeadersJsObj(mCtx, mResp.headers));
                        if (!mResp.netOk) {
                            JS_SetPropertyStr(mCtx, resObj, "error", JS_NewString(mCtx, mResp.errorMsg.c_str()));
                            JS_SetPropertyStr(mCtx, resObj, "message", JS_NewString(mCtx, mResp.errorMsg.c_str()));
                        }
                        JSValue settleFn = mResp.netOk ? resolveFn : rejectFn;
                        if (JS_IsFunction(mCtx, settleFn)) {
                            JSValue r = JS_Call(mCtx, settleFn, JS_UNDEFINED, 1, &resObj);
                            JS_FreeValue(mCtx, r);
                        }
                        JS_FreeValue(mCtx, resObj);
                        JS_FreeValue(mCtx, resolveFn);
                        JS_FreeValue(mCtx, rejectFn);
                    }
                    JS_FreeValue(mCtx, slot);
                }
                JS_FreeValue(mCtx, map);
                JS_FreeValue(mCtx, global);
                JSContext *c1 = nullptr;
                while (JS_ExecutePendingJob(JS_GetRuntime(mCtx), &c1) > 0) {}
                dom->markWindowDirty();
            }
        };
        looper->enqueueAt(new DlDoneTask(ctx, ctxGen, reqKey, rawDest, resolvedDest, std::move(resp), bytesWritten),
                          jquick_get_current_time(), 0);
    }).detach();

    JSValue handle = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, handle, "id", JS_NewString(ctx, reqKey.c_str()));
    JS_SetPropertyStr(ctx, handle, "promise", promise);
    JSValue keyVal = JS_NewString(ctx, reqKey.c_str());
    JS_SetPropertyStr(ctx, handle, "abort", JS_NewCFunctionData(ctx, js_http_abort_bound, 0, 0, 1, &keyVal));
    JS_FreeValue(ctx, keyVal);
    return handle;
}

JSValue js_http_request(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    return js_http_request_impl(ctx, argc, argv, nullptr);
}

JSValue js_http_get(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    return js_http_request_impl(ctx, argc, argv, "GET");
}

JSValue js_http_post(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    return js_http_request_impl(ctx, argc, argv, "POST");
}


// ======================= Clean-room RFC 6455 WebSocket client =======================

static std::string wsBase64Encode(const uint8_t *data, size_t len) {
    static const char kTbl[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    out.reserve(((len + 2) / 3) * 4);
    for (size_t i = 0; i < len; i += 3) {
        uint32_t v = (static_cast<uint32_t>(data[i]) << 16);
        if (i + 1 < len) v |= (static_cast<uint32_t>(data[i + 1]) << 8);
        if (i + 2 < len) v |= static_cast<uint32_t>(data[i + 2]);
        out.push_back(kTbl[(v >> 18) & 0x3F]);
        out.push_back(kTbl[(v >> 12) & 0x3F]);
        out.push_back((i + 1 < len) ? kTbl[(v >> 6) & 0x3F] : '=');
        out.push_back((i + 2 < len) ? kTbl[v & 0x3F] : '=');
    }
    return out;
}

static void wsFillRandomBytes(uint8_t *buf, size_t len) {
    int fd = ::open("/dev/urandom", O_RDONLY);
    if (fd >= 0) {
        size_t got = 0;
        while (got < len) {
            ssize_t n = ::read(fd, buf + got, len - got);
            if (n <= 0) break;
            got += static_cast<size_t>(n);
        }
        ::close(fd);
        if (got == len) return;
    }
    uint64_t seed = static_cast<uint64_t>(jquick_get_current_time()) ^
                    reinterpret_cast<uintptr_t>(buf);
    for (size_t i = 0; i < len; ++i) {
        seed = seed * 6364136223846793005ULL + 1442695040888963407ULL;
        buf[i] = static_cast<uint8_t>((seed >> 33) & 0xFF);
    }
}

struct WsParsedUrl {
    bool secure = false;
    std::string host;
    std::string hostHeader;
    std::string path = "/";
    int port = 80;
    std::string curlUrl;
};

static bool wsParseUrl(const std::string &raw, WsParsedUrl &out) {
    size_t schemeEnd = raw.find("://");
    if (schemeEnd == std::string::npos) return false;
    std::string scheme = raw.substr(0, schemeEnd);
    std::transform(scheme.begin(), scheme.end(), scheme.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    if (scheme == "wss" || scheme == "https") {
        out.secure = true;
        out.port = 443;
    } else if (scheme == "ws" || scheme == "http") {
        out.secure = false;
        out.port = 80;
    } else {
        return false;
    }

    size_t authStart = schemeEnd + 3;
    size_t pathStart = raw.find_first_of("/?#", authStart);
    std::string authority = (pathStart == std::string::npos)
                                ? raw.substr(authStart)
                                : raw.substr(authStart, pathStart - authStart);
    if (authority.empty()) return false;
    if (pathStart != std::string::npos) {
        out.path = raw.substr(pathStart);
        if (out.path.empty() || out.path[0] != '/') {
            out.path = "/" + out.path;
        }
        size_t hashPos = out.path.find('#');
        if (hashPos != std::string::npos) out.path.resize(hashPos);
    } else {
        out.path = "/";
    }

    out.hostHeader = authority;
    if (authority[0] == '[') {
        size_t br = authority.find(']');
        if (br == std::string::npos) return false;
        out.host = authority.substr(1, br - 1);
        if (br + 1 < authority.size() && authority[br + 1] == ':') {
            out.port = std::atoi(authority.substr(br + 2).c_str());
        }
    } else {
        size_t colon = authority.rfind(':');
        if (colon != std::string::npos) {
            out.host = authority.substr(0, colon);
            out.port = std::atoi(authority.substr(colon + 1).c_str());
        } else {
            out.host = authority;
        }
    }
    if (out.host.empty() || out.port <= 0 || out.port > 65535) return false;
    out.curlUrl = (out.secure ? "https://" : "http://") + authority + out.path;
    return true;
}

struct WsOutboundFrame {
    uint8_t opcode = 1;
    std::string payload;
    bool isClose = false;
};

struct WsSessionState {
    std::string id;
    std::string appId;
    std::string url;
    std::vector<std::string> protocols;
    std::vector<std::pair<std::string, std::string>> headers;
    bool verifySSL = true;
    int timeoutMs = 15000;

    std::atomic<int> readyState{0}; // 0=CONNECTING, 1=OPEN, 2=CLOSING, 3=CLOSED
    std::atomic<bool> stopRequested{false};
    std::atomic<int> closeCode{1000};
    std::string closeReason;

    std::mutex sendMtx;
    std::deque<WsOutboundFrame> sendQueue;

    std::mutex cbMtx;
    JSContext *ctx = nullptr;
    uint64_t ctxGen = 0;
    JQuick::sp<JQuick::Looper> looper;
    std::string cbMapKey;

    std::thread worker;
};

static std::mutex g_wsRegistryMtx;
static std::unordered_map<std::string, std::shared_ptr<WsSessionState>> g_wsRegistry;
static std::atomic<uint64_t> g_wsSeq{1};

static void dispatchWsEvent(const std::shared_ptr<WsSessionState> &st,
                            const std::string &type,
                            const std::string &textData = "",
                            const std::vector<uint8_t> &binData = {},
                            bool isBinary = false,
                            int code = 0,
                            const std::string &reason = "") {
    JSContext *ctx = nullptr;
    uint64_t ctxGen = 0;
    JQuick::sp<JQuick::Looper> looper;
    std::string key;
    {
        std::lock_guard<std::mutex> lk(st->cbMtx);
        ctx = st->ctx;
        ctxGen = st->ctxGen;
        looper = st->looper;
        key = st->cbMapKey;
    }
    if (!ctx || !looper.get() || key.empty()) return;

    class WsEventTask : public JQuick::Task {
    public:
        JSContext *mCtx;
        uint64_t mCtxGen;
        std::string mKey;
        std::string mType;
        std::string mText;
        std::vector<uint8_t> mBin;
        bool mIsBin;
        int mCode;
        std::string mReason;
        bool mRemoveCb;

        WsEventTask(JSContext *c, uint64_t cg, std::string k, std::string t,
                    std::string txt, std::vector<uint8_t> b, bool ib, int cd,
                    std::string rs, bool rm)
            : mCtx(c), mCtxGen(cg), mKey(std::move(k)), mType(std::move(t)),
              mText(std::move(txt)), mBin(std::move(b)), mIsBin(ib),
              mCode(cd), mReason(std::move(rs)), mRemoveCb(rm) {}

        void run() override {
            DomBridge *dom = DomBridge::fromContext(mCtx);
            if (!dom || dom->contextGeneration() != mCtxGen) return;

            JSValue global = JS_GetGlobalObject(mCtx);
            JSValue map = JS_GetPropertyStr(mCtx, global, "__of_ws_cbs");
            if (JS_IsObject(map)) {
                JSValue fn = JS_GetPropertyStr(mCtx, map, mKey.c_str());
                if (JS_IsFunction(mCtx, fn)) {
                    JSValue ev = JS_NewObject(mCtx);
                    JS_SetPropertyStr(mCtx, ev, "type", JS_NewString(mCtx, mType.c_str()));
                    if (mType == "message") {
                        if (mIsBin) {
                            JS_SetPropertyStr(mCtx, ev, "data",
                                              JS_NewArrayBufferCopy(mCtx, mBin.data(), mBin.size()));
                            JS_SetPropertyStr(mCtx, ev, "isBinary", JS_TRUE);
                        } else {
                            JS_SetPropertyStr(mCtx, ev, "data",
                                              JS_NewStringLen(mCtx, mText.data(), mText.size()));
                            JS_SetPropertyStr(mCtx, ev, "isBinary", JS_FALSE);
                        }
                    } else if (mType == "close") {
                        JS_SetPropertyStr(mCtx, ev, "code", JS_NewInt32(mCtx, mCode));
                        JS_SetPropertyStr(mCtx, ev, "reason", JS_NewString(mCtx, mReason.c_str()));
                    } else if (mType == "error") {
                        JS_SetPropertyStr(mCtx, ev, "message", JS_NewString(mCtx, mReason.c_str()));
                    }
                    JSValue ret = JS_Call(mCtx, fn, JS_UNDEFINED, 1, &ev);
                    if (JS_IsException(ret)) {
                        JSValue ex = JS_GetException(mCtx);
                        JS_FreeValue(mCtx, ex);
                    }
                    JS_FreeValue(mCtx, ret);
                    JS_FreeValue(mCtx, ev);
                }
                JS_FreeValue(mCtx, fn);
                if (mRemoveCb) {
                    JSAtom atom = JS_NewAtom(mCtx, mKey.c_str());
                    JS_DeleteProperty(mCtx, map, atom, 0);
                    JS_FreeAtom(mCtx, atom);
                }
            }
            JS_FreeValue(mCtx, map);
            JS_FreeValue(mCtx, global);

            JSContext *c1 = nullptr;
            while (JS_ExecutePendingJob(JS_GetRuntime(mCtx), &c1) > 0) {}
            dom->markWindowDirty();
        }
    };

    looper->enqueueAt(
        new WsEventTask(ctx, ctxGen, key, type, textData, binData, isBinary, code, reason, type == "close"),
        jquick_get_current_time(), 0);
}

static bool wsSendAll(const HttpCurlApi &api, void *curl, int sockfd,
                      const uint8_t *data, size_t len,
                      std::atomic<bool> &stopFlag, int timeoutMs = 10000) {
    size_t sentTotal = 0;
    const int64_t deadline = jquick_get_current_time() + timeoutMs;
    while (sentTotal < len && !stopFlag.load(std::memory_order_acquire)) {
        size_t sent = 0;
        int rc = api.easySend(curl, data + sentTotal, len - sentTotal, &sent);
        if (rc == 0) {
            sentTotal += sent;
            continue;
        }
        if (rc == 81 /*CURLE_AGAIN*/) {
            if (jquick_get_current_time() >= deadline) return false;
            struct pollfd pfd{sockfd, POLLOUT, 0};
            ::poll(&pfd, 1, 50);
            continue;
        }
        return false;
    }
    return sentTotal == len;
}

static bool wsSendFrame(const HttpCurlApi &api, void *curl, int sockfd,
                        uint8_t opcode, const uint8_t *payload, size_t len,
                        std::atomic<bool> &stopFlag) {
    std::vector<uint8_t> frame;
    frame.reserve(14 + len);
    frame.push_back(static_cast<uint8_t>(0x80 | (opcode & 0x0F))); // FIN=1
    if (len < 126) {
        frame.push_back(static_cast<uint8_t>(0x80 | len)); // MASK=1
    } else if (len <= 0xFFFF) {
        frame.push_back(0x80 | 126);
        frame.push_back(static_cast<uint8_t>((len >> 8) & 0xFF));
        frame.push_back(static_cast<uint8_t>(len & 0xFF));
    } else {
        frame.push_back(0x80 | 127);
        for (int i = 7; i >= 0; --i) {
            frame.push_back(static_cast<uint8_t>((static_cast<uint64_t>(len) >> (i * 8)) & 0xFF));
        }
    }
    uint8_t mask[4] = {};
    wsFillRandomBytes(mask, 4);
    frame.insert(frame.end(), mask, mask + 4);
    for (size_t i = 0; i < len; ++i) {
        frame.push_back(static_cast<uint8_t>(payload[i] ^ mask[i & 3]));
    }
    return wsSendAll(api, curl, sockfd, frame.data(), frame.size(), stopFlag);
}

static void runWsSessionThread(std::shared_ptr<WsSessionState> st) {
    const auto &api = HttpCurlApi::instance();
    WsParsedUrl parsed;
    if (!wsParseUrl(st->url, parsed)) {
        st->readyState.store(3, std::memory_order_release);
        dispatchWsEvent(st, "error", "", {}, false, 0, "Invalid WebSocket URL");
        dispatchWsEvent(st, "close", "", {}, false, 1002, "Invalid URL");
        std::lock_guard<std::mutex> lk(g_wsRegistryMtx);
        g_wsRegistry.erase(st->id);
        return;
    }

    if (!api.supportsWebSocket()) {
        st->readyState.store(3, std::memory_order_release);
        dispatchWsEvent(st, "error", "", {}, false, 0, "libcurl send/recv unavailable");
        dispatchWsEvent(st, "close", "", {}, false, 1006, "WebSocket transport unavailable");
        std::lock_guard<std::mutex> lk(g_wsRegistryMtx);
        g_wsRegistry.erase(st->id);
        return;
    }

    void *curl = api.easyInit();
    if (!curl) {
        st->readyState.store(3, std::memory_order_release);
        dispatchWsEvent(st, "error", "", {}, false, 0, "curl_easy_init failed");
        dispatchWsEvent(st, "close", "", {}, false, 1006, "init failed");
        std::lock_guard<std::mutex> lk(g_wsRegistryMtx);
        g_wsRegistry.erase(st->id);
        return;
    }

    api.easySetoptPtr(curl, 10002 /*CURLOPT_URL*/, parsed.curlUrl.c_str());
    api.easySetoptRaw(curl, 141 /*CURLOPT_CONNECT_ONLY*/, 1L);
    api.easySetoptRaw(curl, 99 /*CURLOPT_NOSIGNAL*/, 1L);
    api.easySetoptRaw(curl, 156 /*CURLOPT_CONNECTTIMEOUT_MS*/, static_cast<long>(std::max(1000, st->timeoutMs)));
    api.easySetoptRaw(curl, 64 /*CURLOPT_SSL_VERIFYPEER*/, st->verifySSL ? 1L : 0L);
    api.easySetoptRaw(curl, 81 /*CURLOPT_SSL_VERIFYHOST*/, st->verifySSL ? 2L : 0L);
    // Force HTTP/1.1 for RFC 6455 Upgrade handshake
    api.easySetoptRaw(curl, 84 /*CURLOPT_HTTP_VERSION*/, 2L /*CURL_HTTP_VERSION_1_1*/);

    int rc = api.easyPerform(curl);
    if (rc != 0 || st->stopRequested.load(std::memory_order_acquire)) {
        std::string errMsg = st->stopRequested.load(std::memory_order_acquire) ? "closed" : api.easyStrerror(rc);
        api.easyCleanup(curl);
        st->readyState.store(3, std::memory_order_release);
        if (!st->stopRequested.load(std::memory_order_acquire)) {
            dispatchWsEvent(st, "error", "", {}, false, 0, errMsg);
        }
        dispatchWsEvent(st, "close", "", {}, false, 1006, errMsg);
        std::lock_guard<std::mutex> lk(g_wsRegistryMtx);
        g_wsRegistry.erase(st->id);
        return;
    }

    int sockfd = -1;
    if (api.easyGetinfoSocket(curl, 0x500000 + 44 /*CURLINFO_ACTIVESOCKET*/, &sockfd) != 0 || sockfd < 0) {
        long lastSock = -1;
        if (api.easyGetinfoLong(curl, 0x200000 + 29 /*CURLINFO_LASTSOCKET*/, &lastSock) == 0 && lastSock >= 0) {
            sockfd = static_cast<int>(lastSock);
        }
    }
    if (sockfd < 0) {
        api.easyCleanup(curl);
        st->readyState.store(3, std::memory_order_release);
        dispatchWsEvent(st, "error", "", {}, false, 0, "Failed to obtain active socket");
        dispatchWsEvent(st, "close", "", {}, false, 1006, "no socket");
        std::lock_guard<std::mutex> lk(g_wsRegistryMtx);
        g_wsRegistry.erase(st->id);
        return;
    }

    uint8_t keyRaw[16] = {};
    wsFillRandomBytes(keyRaw, sizeof(keyRaw));
    std::string wsKey = wsBase64Encode(keyRaw, sizeof(keyRaw));

    std::string req = "GET " + parsed.path + " HTTP/1.1\r\n";
    req += "Host: " + parsed.hostHeader + "\r\n";
    req += "Upgrade: websocket\r\n";
    req += "Connection: Upgrade\r\n";
    req += "Sec-WebSocket-Key: " + wsKey + "\r\n";
    req += "Sec-WebSocket-Version: 13\r\n";
    if (!st->protocols.empty()) {
        req += "Sec-WebSocket-Protocol: ";
        for (size_t i = 0; i < st->protocols.size(); ++i) {
            if (i > 0) req += ", ";
            req += st->protocols[i];
        }
        req += "\r\n";
    }
    for (const auto &kv : st->headers) {
        if (kv.first.empty()) continue;
        req += kv.first + ": " + kv.second + "\r\n";
    }
    req += "\r\n";

    if (!wsSendAll(api, curl, sockfd,
                   reinterpret_cast<const uint8_t *>(req.data()), req.size(),
                   st->stopRequested, std::max(5000, st->timeoutMs))) {
        api.easyCleanup(curl);
        st->readyState.store(3, std::memory_order_release);
        dispatchWsEvent(st, "error", "", {}, false, 0, "WebSocket handshake send failed");
        dispatchWsEvent(st, "close", "", {}, false, 1006, "handshake send failed");
        std::lock_guard<std::mutex> lk(g_wsRegistryMtx);
        g_wsRegistry.erase(st->id);
        return;
    }

    std::string rxBuf;
    const int64_t hsDeadline = jquick_get_current_time() + std::max(5000, st->timeoutMs);
    size_t hdrEnd = std::string::npos;
    while (hdrEnd == std::string::npos && !st->stopRequested.load(std::memory_order_acquire)) {
        uint8_t tmp[4096];
        size_t recvd = 0;
        int rrc = api.easyRecv(curl, tmp, sizeof(tmp), &recvd);
        if (rrc == 0) {
            if (recvd == 0) break;
            rxBuf.append(reinterpret_cast<const char *>(tmp), recvd);
            hdrEnd = rxBuf.find("\r\n\r\n");
            if (rxBuf.size() > 65536) break;
        } else if (rrc == 81 /*CURLE_AGAIN*/) {
            if (jquick_get_current_time() >= hsDeadline) break;
            struct pollfd pfd{sockfd, POLLIN, 0};
            ::poll(&pfd, 1, 50);
        } else {
            break;
        }
    }

    if (hdrEnd == std::string::npos || rxBuf.find(" 101") == std::string::npos ||
        rxBuf.find(" 101") > rxBuf.find("\r\n")) {
        api.easyCleanup(curl);
        st->readyState.store(3, std::memory_order_release);
        if (!st->stopRequested.load(std::memory_order_acquire)) {
            dispatchWsEvent(st, "error", "", {}, false, 0, "WebSocket upgrade rejected");
        }
        dispatchWsEvent(st, "close", "", {}, false, 1006, "upgrade rejected");
        std::lock_guard<std::mutex> lk(g_wsRegistryMtx);
        g_wsRegistry.erase(st->id);
        return;
    }

    std::vector<uint8_t> inBuf(rxBuf.begin() + static_cast<ptrdiff_t>(hdrEnd + 4), rxBuf.end());
    st->readyState.store(1, std::memory_order_release);
    dispatchWsEvent(st, "open");

    int finalCode = 1006;
    std::string finalReason;
    bool fragActive = false;
    uint8_t fragOpcode = 0;
    std::vector<uint8_t> fragBuf;
    bool sentCloseFrame = false;

    while (!st->stopRequested.load(std::memory_order_acquire)) {
        // Drain outbound queue
        std::deque<WsOutboundFrame> batch;
        {
            std::lock_guard<std::mutex> lk(st->sendMtx);
            batch.swap(st->sendQueue);
        }
        bool sendFailed = false;
        for (const auto &fr : batch) {
            if (!wsSendFrame(api, curl, sockfd, fr.opcode,
                             reinterpret_cast<const uint8_t *>(fr.payload.data()),
                             fr.payload.size(), st->stopRequested)) {
                sendFailed = true;
                break;
            }
            if (fr.isClose) {
                sentCloseFrame = true;
                st->stopRequested.store(true, std::memory_order_release);
                finalCode = st->closeCode.load(std::memory_order_acquire);
                finalReason = st->closeReason;
                break;
            }
        }
        if (sendFailed || sentCloseFrame) break;

        // Read available bytes
        uint8_t tmp[4096];
        size_t recvd = 0;
        int rrc = api.easyRecv(curl, tmp, sizeof(tmp), &recvd);
        if (rrc == 0) {
            if (recvd == 0) {
                finalCode = 1006;
                break;
            }
            inBuf.insert(inBuf.end(), tmp, tmp + recvd);
        } else if (rrc == 81 /*CURLE_AGAIN*/) {
            struct pollfd pfd{sockfd, POLLIN, 0};
            ::poll(&pfd, 1, 25);
        } else {
            finalCode = 1006;
            finalReason = api.easyStrerror(rrc);
            break;
        }

        // Parse RFC 6455 frames from inBuf
        while (inBuf.size() >= 2) {
            uint8_t b0 = inBuf[0];
            uint8_t b1 = inBuf[1];
            bool fin = (b0 & 0x80) != 0;
            uint8_t opcode = b0 & 0x0F;
            bool masked = (b1 & 0x80) != 0;
            uint64_t payloadLen = b1 & 0x7F;
            size_t off = 2;
            if (payloadLen == 126) {
                if (inBuf.size() < 4) break;
                payloadLen = (static_cast<uint64_t>(inBuf[2]) << 8) | inBuf[3];
                off = 4;
            } else if (payloadLen == 127) {
                if (inBuf.size() < 10) break;
                payloadLen = 0;
                for (int i = 0; i < 8; ++i) {
                    payloadLen = (payloadLen << 8) | inBuf[2 + i];
                }
                off = 10;
            }
            if (payloadLen > 16ULL * 1024ULL * 1024ULL) {
                st->stopRequested.store(true, std::memory_order_release);
                finalCode = 1009;
                finalReason = "Frame too large";
                break;
            }
            uint8_t maskKey[4] = {};
            if (masked) {
                if (inBuf.size() < off + 4) break;
                std::memcpy(maskKey, inBuf.data() + off, 4);
                off += 4;
            }
            if (inBuf.size() < off + payloadLen) break;

            std::vector<uint8_t> payload(inBuf.begin() + static_cast<ptrdiff_t>(off),
                                         inBuf.begin() + static_cast<ptrdiff_t>(off + payloadLen));
            if (masked) {
                for (size_t i = 0; i < payload.size(); ++i) {
                    payload[i] ^= maskKey[i & 3];
                }
            }
            inBuf.erase(inBuf.begin(), inBuf.begin() + static_cast<ptrdiff_t>(off + payloadLen));

            if (opcode == 0x09 /*PING*/) {
                wsSendFrame(api, curl, sockfd, 0x0A /*PONG*/, payload.data(), payload.size(), st->stopRequested);
            } else if (opcode == 0x0A /*PONG*/) {
                // Ignore unsolicited pong
            } else if (opcode == 0x08 /*CLOSE*/) {
                finalCode = 1000;
                finalReason.clear();
                if (payload.size() >= 2) {
                    finalCode = (static_cast<int>(payload[0]) << 8) | payload[1];
                    if (payload.size() > 2) {
                        finalReason.assign(reinterpret_cast<const char *>(payload.data() + 2), payload.size() - 2);
                    }
                }
                if (!sentCloseFrame) {
                    wsSendFrame(api, curl, sockfd, 0x08, payload.data(), payload.size(), st->stopRequested);
                    sentCloseFrame = true;
                }
                st->stopRequested.store(true, std::memory_order_release);
                break;
            } else if (opcode == 0x01 || opcode == 0x02) {
                if (fin) {
                    if (opcode == 0x01) {
                        dispatchWsEvent(st, "message",
                                        std::string(reinterpret_cast<const char *>(payload.data()), payload.size()),
                                        {}, false);
                    } else {
                        dispatchWsEvent(st, "message", "", payload, true);
                    }
                } else {
                    fragActive = true;
                    fragOpcode = opcode;
                    fragBuf = std::move(payload);
                }
            } else if (opcode == 0x00 && fragActive) {
                fragBuf.insert(fragBuf.end(), payload.begin(), payload.end());
                if (fin) {
                    if (fragOpcode == 0x01) {
                        dispatchWsEvent(st, "message",
                                        std::string(reinterpret_cast<const char *>(fragBuf.data()), fragBuf.size()),
                                        {}, false);
                    } else {
                        dispatchWsEvent(st, "message", "", fragBuf, true);
                    }
                    fragActive = false;
                    fragBuf.clear();
                }
            }
        }
    }

    api.easyCleanup(curl);
    st->readyState.store(3, std::memory_order_release);
    dispatchWsEvent(st, "close", "", {}, false, finalCode, finalReason);
    std::lock_guard<std::mutex> lk(g_wsRegistryMtx);
    g_wsRegistry.erase(st->id);
}

JSValue js_http_wsConnect(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    if (argc < 1) return JS_NewString(ctx, "");
    auto st = std::make_shared<WsSessionState>();
    st->appId = JQuick::getAppid(ctx);
    uint64_t seq = g_wsSeq.fetch_add(1, std::memory_order_relaxed);
    st->id = "ws-" + std::to_string(seq);

    if (JS_IsString(argv[0])) {
        const char *u = JS_ToCString(ctx, argv[0]);
        if (u) { st->url = u; JS_FreeCString(ctx, u); }
    } else if (JS_IsObject(argv[0])) {
        st->url = extractOptStrProp(ctx, argv[0], "url", "");
        JSValue protV = JS_GetPropertyStr(ctx, argv[0], "protocols");
        if (JS_IsArray(ctx, protV)) {
            JSValue lenV = JS_GetPropertyStr(ctx, protV, "length");
            uint32_t len = 0;
            JS_ToUint32(ctx, &len, lenV);
            JS_FreeValue(ctx, lenV);
            for (uint32_t i = 0; i < len; ++i) {
                JSValue iv = JS_GetPropertyUint32(ctx, protV, i);
                const char *ps = JS_ToCString(ctx, iv);
                if (ps && ps[0]) st->protocols.emplace_back(ps);
                if (ps) JS_FreeCString(ctx, ps);
                JS_FreeValue(ctx, iv);
            }
        } else if (JS_IsString(protV)) {
            const char *ps = JS_ToCString(ctx, protV);
            if (ps && ps[0]) st->protocols.emplace_back(ps);
            if (ps) JS_FreeCString(ctx, ps);
        }
        JS_FreeValue(ctx, protV);

        JSValue hv = JS_GetPropertyStr(ctx, argv[0], "headers");
        if (JS_IsObject(hv)) {
            JSPropertyEnum *props = nullptr;
            uint32_t propLen = 0;
            if (JS_GetOwnPropertyNames(ctx, &props, &propLen, hv, JS_GPN_STRING_MASK | JS_GPN_ENUM_ONLY) == 0 && props) {
                for (uint32_t pi = 0; pi < propLen; ++pi) {
                    const char *pk = JS_AtomToCString(ctx, props[pi].atom);
                    if (pk) {
                        JSValue pv = JS_GetProperty(ctx, hv, props[pi].atom);
                        const char *pvs = JS_ToCString(ctx, pv);
                        if (pvs && pvs[0]) st->headers.emplace_back(pk, pvs);
                        if (pvs) JS_FreeCString(ctx, pvs);
                        JS_FreeValue(ctx, pv);
                        JS_FreeCString(ctx, pk);
                    }
                    JS_FreeAtom(ctx, props[pi].atom);
                }
                js_free(ctx, props);
            }
        }
        JS_FreeValue(ctx, hv);

        JSValue vsV = JS_GetPropertyStr(ctx, argv[0], "verifySSL");
        if (JS_IsBool(vsV)) st->verifySSL = JS_ToBool(ctx, vsV) > 0;
        JS_FreeValue(ctx, vsV);

        JSValue tmV = JS_GetPropertyStr(ctx, argv[0], "timeout");
        if (JS_IsNumber(tmV)) {
            int32_t t = 15000;
            if (JS_ToInt32(ctx, &t, tmV) == 0 && t > 0) st->timeoutMs = t;
        }
        JS_FreeValue(ctx, tmV);
    }

    if (st->url.empty()) return JS_NewString(ctx, "");

    if (argc >= 2 && JS_IsFunction(ctx, argv[1])) {
        JSValue global = JS_GetGlobalObject(ctx);
        JSValue map = JS_GetPropertyStr(ctx, global, "__of_ws_cbs");
        if (!JS_IsObject(map)) {
            JS_FreeValue(ctx, map);
            map = JS_NewObject(ctx);
            JS_SetPropertyStr(ctx, global, "__of_ws_cbs", JS_DupValue(ctx, map));
        }
        JS_SetPropertyStr(ctx, map, st->id.c_str(), JS_DupValue(ctx, argv[1]));
        JS_FreeValue(ctx, map);
        JS_FreeValue(ctx, global);

        DomBridge *dom = DomBridge::fromContext(ctx);
        std::lock_guard<std::mutex> clk(st->cbMtx);
        st->ctx = ctx;
        st->ctxGen = dom ? dom->contextGeneration() : 0;
        st->looper = JQuick::getJSLooper(JS_GetRuntime(ctx));
        st->cbMapKey = st->id;
    }

    {
        std::lock_guard<std::mutex> lk(g_wsRegistryMtx);
        g_wsRegistry[st->id] = st;
    }
    st->worker = std::thread(runWsSessionThread, st);
    st->worker.detach();
    return JS_NewString(ctx, st->id.c_str());
}

JSValue js_http_wsSend(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    if (argc < 2 || !JS_IsString(argv[0])) return JS_FALSE;
    const char *idStr = JS_ToCString(ctx, argv[0]);
    if (!idStr) return JS_FALSE;
    std::string id(idStr);
    JS_FreeCString(ctx, idStr);

    std::shared_ptr<WsSessionState> st;
    {
        std::lock_guard<std::mutex> lk(g_wsRegistryMtx);
        auto it = g_wsRegistry.find(id);
        if (it != g_wsRegistry.end()) st = it->second;
    }
    if (!st || st->readyState.load(std::memory_order_acquire) != 1) return JS_FALSE;

    bool isBinary = (argc >= 3 && JS_IsBool(argv[2]) && JS_ToBool(ctx, argv[2]) > 0);
    const uint8_t *ptr = nullptr;
    size_t len = 0;
    std::string tmpStr;
    const char *cstrToFree = nullptr;
    if (!extractBinaryData(ctx, argv[1], &ptr, &len, tmpStr, cstrToFree)) {
        return JS_FALSE;
    }

    WsOutboundFrame fr;
    fr.opcode = isBinary ? 0x02 : 0x01;
    if (ptr && len > 0) fr.payload.assign(reinterpret_cast<const char *>(ptr), len);
    if (cstrToFree) JS_FreeCString(ctx, cstrToFree);

    std::lock_guard<std::mutex> lk(st->sendMtx);
    if (st->sendQueue.size() > 512) return JS_FALSE;
    st->sendQueue.push_back(std::move(fr));
    return JS_TRUE;
}

JSValue js_http_wsClose(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    if (argc < 1 || !JS_IsString(argv[0])) return JS_FALSE;
    const char *idStr = JS_ToCString(ctx, argv[0]);
    if (!idStr) return JS_FALSE;
    std::string id(idStr);
    JS_FreeCString(ctx, idStr);

    std::shared_ptr<WsSessionState> st;
    {
        std::lock_guard<std::mutex> lk(g_wsRegistryMtx);
        auto it = g_wsRegistry.find(id);
        if (it != g_wsRegistry.end()) st = it->second;
    }
    if (!st) return JS_FALSE;

    int32_t code = 1000;
    if (argc >= 2 && JS_IsNumber(argv[1])) JS_ToInt32(ctx, &code, argv[1]);
    std::string reason;
    if (argc >= 3 && JS_IsString(argv[2])) {
        const char *rs = JS_ToCString(ctx, argv[2]);
        if (rs) { reason = rs; JS_FreeCString(ctx, rs); }
    }

    int cur = st->readyState.load(std::memory_order_acquire);
    if (cur == 3) return JS_TRUE;
    st->readyState.store(2, std::memory_order_release);
    st->closeCode.store(code, std::memory_order_release);
    st->closeReason = reason;

    WsOutboundFrame fr;
    fr.opcode = 0x08;
    fr.isClose = true;
    fr.payload.push_back(static_cast<char>((code >> 8) & 0xFF));
    fr.payload.push_back(static_cast<char>(code & 0xFF));
    fr.payload.append(reason);
    {
        std::lock_guard<std::mutex> lk(st->sendMtx);
        st->sendQueue.push_back(std::move(fr));
    }
    return JS_TRUE;
}

JSValue js_http_wsGetReadyState(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    if (argc < 1 || !JS_IsString(argv[0])) return JS_NewInt32(ctx, 3);
    const char *idStr = JS_ToCString(ctx, argv[0]);
    if (!idStr) return JS_NewInt32(ctx, 3);
    std::string id(idStr);
    JS_FreeCString(ctx, idStr);

    std::lock_guard<std::mutex> lk(g_wsRegistryMtx);
    auto it = g_wsRegistry.find(id);
    if (it == g_wsRegistry.end() || !it->second) return JS_NewInt32(ctx, 3);
    return JS_NewInt32(ctx, it->second->readyState.load(std::memory_order_acquire));
}

JSModuleDef *loadHttpModule(JSContext *ctx, const char *name) {
    static const ExportEntry kEntries[] = {
        {"request", js_http_request, 2},
        {"fetch", js_http_request, 2},
        {"get", js_http_get, 2},
        {"post", js_http_post, 3},
        {"requestStream", js_http_requestStream, 2},
        {"downloadToFile", js_http_downloadToFile, 1},
        {"abort", js_http_abort, 1},
        {"wsConnect", js_http_wsConnect, 2},
        {"wsSend", js_http_wsSend, 3},
        {"wsClose", js_http_wsClose, 3},
        {"wsGetReadyState", js_http_wsGetReadyState, 1},
        {"on", js_noop_stub, 2},
        {"off", js_noop_stub, 2},
    };
    return buildSimpleCModule(ctx, name, kEntries, "Http");
}


void closeWebSocketsForAppImpl(const std::string &appId) {
    if (appId.empty()) return;
    std::vector<std::shared_ptr<WsSessionState>> matched;
    {
        std::lock_guard<std::mutex> lk(g_wsRegistryMtx);
        for (auto &kv : g_wsRegistry) {
            if (kv.second && kv.second->appId == appId) {
                kv.second->stopRequested.store(true, std::memory_order_release);
                kv.second->readyState.store(2, std::memory_order_release);
                matched.push_back(kv.second);
            }
        }
    }
    for (auto &st : matched) {
        std::lock_guard<std::mutex> clk(st->cbMtx);
        st->ctx = nullptr;
        st->looper = nullptr;
    }
}

} // namespace openfalcon::jsapi_internal
