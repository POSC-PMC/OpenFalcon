// SPDX-License-Identifier: MIT
#pragma once

#include <atomic>
#include <csignal>
#include <cstdint>
#include <string>

namespace openfalcon::runtime_internal {

struct CrashBreadcrumbs {
    char appId[64];
    char phase[24];
    char detail[96];
};

extern volatile sig_atomic_t g_quitSignal;
extern int g_quitWakeFd;
extern std::atomic<uintptr_t> g_breadcrumbMainTid;
extern char g_crashLogPath[256];

void trimProcessHeap();
void setSelfOomScoreAdj(int score);
void scrubStartupInheritedFds(bool hasLdPreload);
void terminateOrphanAppProcesses(const std::string &workspaceDir);
void onSignal(int);
void onCrashSignal(int sig, siginfo_t *info, void *ucontextVoid);
int64_t monotonicNowMs();
void setCrashBreadcrumb(const char *appId, const char *phase, const char *detail = nullptr);
void readMainBreadcrumbSnapshot(CrashBreadcrumbs &out, int64_t &outAgeMs);

} // namespace openfalcon::runtime_internal
