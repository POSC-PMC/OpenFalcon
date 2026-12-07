// SPDX-License-Identifier: MIT
#pragma once

#include <atomic>
#include <cstdint>
#include <string>

extern "C" {
#include "quickjs.h"
}

namespace openfalcon {

// Modes:
//   Off  (0): Disabled, single relaxed atomic load fast-path (zero runtime overhead)
//   Warn (1): Audit & deduplicate missing modules/JSAPIs/DOM methods/CSS props/events
//   Mock (2): Audit + synthesize non-crashing dummy modules & callable/signal stubs
enum class CompatAuditMode : uint8_t {
    Off = 0,
    Warn = 1,
    Mock = 2,
};

extern std::atomic<uint8_t> g_compatAuditMode;

inline CompatAuditMode compatAuditMode() {
    return static_cast<CompatAuditMode>(g_compatAuditMode.load(std::memory_order_relaxed));
}

inline bool isCompatAuditEnabled() {
    return g_compatAuditMode.load(std::memory_order_relaxed) != 0;
}

inline bool isCompatAuditMockEnabled() {
    return g_compatAuditMode.load(std::memory_order_relaxed) == static_cast<uint8_t>(CompatAuditMode::Mock);
}

void initCompatAuditFromEnv();
void setCompatAuditMode(CompatAuditMode mode);
CompatAuditMode parseCompatAuditModeStr(const std::string &s);
const char *compatAuditModeName(CompatAuditMode mode);

void setCompatAuditCurrentApp(const std::string &appId);
std::string compatAuditCurrentApp();

void recordCompatIssue(const std::string &category,
                       const std::string &item,
                       const std::string &detail = "",
                       const std::string &appId = "",
                       const std::string &stack = "");

void clearCompatIssues();
std::string exportCompatReportJson(const std::string &filterAppId = "");

// Attaches the JS fallback audit prototype onto a module export or host object when audit is enabled.
void attachCompatAuditProto(JSContext *ctx, JSValueConst obj, const char *scopeLabel);

} // namespace openfalcon
