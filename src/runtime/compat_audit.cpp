// SPDX-License-Identifier: MIT
#include "openfalcon/compat_audit.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <mutex>
#include <tuple>
#include <vector>

namespace openfalcon {

std::atomic<uint8_t> g_compatAuditMode{0};

namespace {

struct CompatIssueEntry {
    std::string appId;
    std::string category;
    std::string item;
    std::string sampleDetail;
    std::string sampleStack;
    uint64_t count = 0;
    int64_t firstSeenMs = 0;
    int64_t lastSeenMs = 0;
};

std::mutex g_auditMutex;
std::string g_currentAppId;
std::string g_auditLogPath;
std::map<std::tuple<std::string, std::string, std::string>, CompatIssueEntry> g_issues;

int64_t nowMonotonicMs() {
    using namespace std::chrono;
    return duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
}

std::string toLowerAscii(std::string s) {
    for (char &c : s) {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    return s;
}

std::string jsonEscapeAudit(const std::string &s) {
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

std::string firstStackLine(const std::string &stack) {
    if (stack.empty()) return {};
    size_t pos = 0;
    while (pos < stack.size()) {
        size_t nl = stack.find('\n', pos);
        std::string line = (nl == std::string::npos) ? stack.substr(pos) : stack.substr(pos, nl - pos);
        size_t start = line.find_first_not_of(" \t\r");
        if (start != std::string::npos) {
            line = line.substr(start);
            if (!line.empty() &&
                line.find("__of_") == std::string::npos &&
                line.find("<pre_vue>") == std::string::npos &&
                line.find("<post_vue>") == std::string::npos) {
                return line;
            }
        }
        if (nl == std::string::npos) break;
        pos = nl + 1;
    }
    return {};
}

} // namespace

CompatAuditMode parseCompatAuditModeStr(const std::string &s) {
    std::string lv = toLowerAscii(s);
    if (lv.empty() || lv == "0" || lv == "off" || lv == "false" || lv == "no" || lv == "disable") {
        return CompatAuditMode::Off;
    }
    if (lv == "2" || lv == "mock" || lv == "stub" || lv == "auto") {
        return CompatAuditMode::Mock;
    }
    return CompatAuditMode::Warn;
}

const char *compatAuditModeName(CompatAuditMode mode) {
    switch (mode) {
        case CompatAuditMode::Warn: return "warn";
        case CompatAuditMode::Mock: return "mock";
        case CompatAuditMode::Off:
        default: return "off";
    }
}

void initCompatAuditFromEnv() {
    if (const char *envFile = std::getenv("OPENFALCON_COMPAT_AUDIT_FILE")) {
        if (envFile[0]) {
            std::lock_guard<std::mutex> lk(g_auditMutex);
            g_auditLogPath = envFile;
        }
    }
    if (const char *envMode = std::getenv("OPENFALCON_COMPAT_AUDIT")) {
        CompatAuditMode m = parseCompatAuditModeStr(envMode);
        g_compatAuditMode.store(static_cast<uint8_t>(m), std::memory_order_relaxed);
        if (m != CompatAuditMode::Off) {
            std::fprintf(stderr, "[CompatAudit] Enabled via OPENFALCON_COMPAT_AUDIT=%s (mode=%s)\n",
                         envMode, compatAuditModeName(m));
        }
    }
}

void setCompatAuditMode(CompatAuditMode mode) {
    g_compatAuditMode.store(static_cast<uint8_t>(mode), std::memory_order_relaxed);
}

void setCompatAuditCurrentApp(const std::string &appId) {
    std::lock_guard<std::mutex> lk(g_auditMutex);
    g_currentAppId = appId;
}

std::string compatAuditCurrentApp() {
    std::lock_guard<std::mutex> lk(g_auditMutex);
    return g_currentAppId;
}

void recordCompatIssue(const std::string &category,
                       const std::string &item,
                       const std::string &detail,
                       const std::string &appId,
                       const std::string &stack) {
    if (!isCompatAuditEnabled() || category.empty() || item.empty()) return;

    int64_t ts = nowMonotonicMs();
    bool isFirst = false;
    std::string resolvedApp;
    std::string logPath;

    {
        std::lock_guard<std::mutex> lk(g_auditMutex);
        resolvedApp = !appId.empty() ? appId : (g_currentAppId.empty() ? "<global>" : g_currentAppId);
        auto key = std::make_tuple(resolvedApp, category, item);
        auto it = g_issues.find(key);
        if (it == g_issues.end()) {
            CompatIssueEntry entry;
            entry.appId = resolvedApp;
            entry.category = category;
            entry.item = item;
            entry.sampleDetail = detail.size() > 240 ? detail.substr(0, 240) : detail;
            entry.sampleStack = stack.size() > 512 ? stack.substr(0, 512) : stack;
            entry.count = 1;
            entry.firstSeenMs = ts;
            entry.lastSeenMs = ts;
            g_issues.emplace(std::move(key), std::move(entry));
            isFirst = true;
            logPath = g_auditLogPath;
        } else {
            it->second.count++;
            it->second.lastSeenMs = ts;
            if (it->second.sampleDetail.empty() && !detail.empty()) {
                it->second.sampleDetail = detail.size() > 240 ? detail.substr(0, 240) : detail;
            }
            if (it->second.sampleStack.empty() && !stack.empty()) {
                it->second.sampleStack = stack.size() > 512 ? stack.substr(0, 512) : stack;
            }
        }
    }

    if (isFirst) {
        std::string topFrame = firstStackLine(stack);
        std::fprintf(stderr, "[CompatAudit][%s][%s] %s%s%s%s%s\n",
                     resolvedApp.c_str(),
                     category.c_str(),
                     item.c_str(),
                     detail.empty() ? "" : " (",
                     detail.empty() ? "" : detail.substr(0, 120).c_str(),
                     detail.empty() ? "" : ")",
                     topFrame.empty() ? "" : (" <- " + topFrame).c_str());

        if (!logPath.empty()) {
            if (FILE *fp = std::fopen(logPath.c_str(), "ab")) {
                std::string line = "{\"tsMs\":" + std::to_string(ts) +
                                   ",\"app\":\"" + jsonEscapeAudit(resolvedApp) +
                                   "\",\"category\":\"" + jsonEscapeAudit(category) +
                                   "\",\"item\":\"" + jsonEscapeAudit(item) + "\"";
                if (!detail.empty()) {
                    line += ",\"detail\":\"" + jsonEscapeAudit(detail.substr(0, 240)) + "\"";
                }
                if (!stack.empty()) {
                    line += ",\"stack\":\"" + jsonEscapeAudit(stack.substr(0, 512)) + "\"";
                }
                line += "}\n";
                std::fwrite(line.data(), 1, line.size(), fp);
                std::fclose(fp);
            }
        }
    }
}

void clearCompatIssues() {
    std::lock_guard<std::mutex> lk(g_auditMutex);
    g_issues.clear();
}

std::string exportCompatReportJson(const std::string &filterAppId) {
    std::vector<CompatIssueEntry> list;
    std::string activeApp;
    {
        std::lock_guard<std::mutex> lk(g_auditMutex);
        activeApp = g_currentAppId;
        list.reserve(g_issues.size());
        for (const auto &kv : g_issues) {
            if (!filterAppId.empty() && kv.second.appId != filterAppId) continue;
            list.push_back(kv.second);
        }
    }

    std::sort(list.begin(), list.end(), [](const CompatIssueEntry &a, const CompatIssueEntry &b) {
        if (a.category != b.category) return a.category < b.category;
        if (a.count != b.count) return a.count > b.count;
        return a.item < b.item;
    });

    std::map<std::string, size_t> byCategory;
    for (const auto &e : list) {
        byCategory[e.category]++;
    }

    std::string out = "{\"ret\":0,\"code\":0,\"mode\":\"";
    out += compatAuditModeName(compatAuditMode());
    out += "\",\"currentApp\":\"" + jsonEscapeAudit(activeApp) + "\"";
    out += ",\"uniqueIssueCount\":" + std::to_string(list.size());
    out += ",\"summaryByCategory\":{";
    bool firstCat = true;
    for (const auto &ckv : byCategory) {
        if (!firstCat) out += ",";
        firstCat = false;
        out += "\"" + jsonEscapeAudit(ckv.first) + "\":" + std::to_string(ckv.second);
    }
    out += "},\"issues\":[";
    for (size_t i = 0; i < list.size(); ++i) {
        if (i > 0) out += ",";
        const auto &e = list[i];
        out += "{\"app\":\"" + jsonEscapeAudit(e.appId) +
               "\",\"category\":\"" + jsonEscapeAudit(e.category) +
               "\",\"item\":\"" + jsonEscapeAudit(e.item) +
               "\",\"count\":" + std::to_string(e.count);
        if (!e.sampleDetail.empty()) {
            out += ",\"detail\":\"" + jsonEscapeAudit(e.sampleDetail) + "\"";
        }
        if (!e.sampleStack.empty()) {
            out += ",\"stack\":\"" + jsonEscapeAudit(e.sampleStack) + "\"";
        }
        out += "}";
    }
    out += "]}";
    return out;
}

void attachCompatAuditProto(JSContext *ctx, JSValueConst obj, const char *scopeLabel) {
    if (!isCompatAuditEnabled() || !ctx || !JS_IsObject(obj) || JS_IsFunction(ctx, obj)) {
        return;
    }
    JSValue global = JS_GetGlobalObject(ctx);
    JSValue fn = JS_GetPropertyStr(ctx, global, "__of_attach_audit_proto");
    if (JS_IsFunction(ctx, fn)) {
        JSValue args[2] = {
            JS_DupValue(ctx, obj),
            JS_NewString(ctx, scopeLabel ? scopeLabel : "module")
        };
        JSValue r = JS_Call(ctx, fn, global, 2, args);
        if (JS_IsException(r) && JS_HasException(ctx)) {
            JS_FreeValue(ctx, JS_GetException(ctx));
        }
        JS_FreeValue(ctx, r);
        JS_FreeValue(ctx, args[0]);
        JS_FreeValue(ctx, args[1]);
    }
    JS_FreeValue(ctx, fn);
    JS_FreeValue(ctx, global);
}

} // namespace openfalcon
