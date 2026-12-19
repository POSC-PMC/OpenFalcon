// SPDX-License-Identifier: MIT
#include "jquick/jquick_abi.h"
#include "jquick/jquick_pkg_bridge.h"
#include "openfalcon/audio_player.h"
#include "openfalcon/compat_audit.h"
#include "openfalcon/device_hal.h"
#include "openfalcon/dom_bridge.h"
#include "openfalcon/font_manager.h"
#include "openfalcon/guardrail.h"
#include "openfalcon/host_audio_mixer.h"
#include "openfalcon/ime/ime_localsend.h"
#include "openfalcon/intent_broker.h"
#include "openfalcon/media_session.h"
#include "openfalcon/notification_center.h"
#include "openfalcon/pkg_manager.h"
#include "openfalcon/platform_backend.h"
#include "openfalcon/platform_config.h"
#include "openfalcon/renderer.h"
#if defined(OF_DISPLAY_SHM_PROXY)
#include "openfalcon/shm_proxy_display.h"
#endif
#if defined(OF_PLATFORM_YOUDAO_STOCK)
#include "openfalcon/stock_ocr_voice.h"
#endif
#include "openfalcon/subengine_ipc.h"
#include "openfalcon/system_jsapis.h"
#include "openfalcon/touch_filter.h"
#include "openfalcon/vhal.h"

#include <algorithm>
#include <arpa/inet.h>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <deque>
#include <dirent.h>
#include <dlfcn.h>
#if __has_include(<execinfo.h>)
#include <execinfo.h>
#define OF_HAS_EXECINFO 1
#else
#define OF_HAS_EXECINFO 0
#endif
#include <fcntl.h>
#include <fstream>
#include <memory>
#include <mutex>
#include <poll.h>
#include <pthread.h>
#include <set>
#include <string>
#include <sys/eventfd.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <ucontext.h>
#include <unistd.h>
#include <unordered_set>
#ifndef MFD_CLOEXEC
#define MFD_CLOEXEC 0x0001U
#endif
#include <unordered_map>
#include <vector>
#if defined(__GLIBC__) && !defined(__UCLIBC__)
#include <gnu/libc-version.h>
#include <malloc.h>
#endif
#include <sys/resource.h>

namespace {

inline void trimProcessHeap() {
#if defined(__GLIBC__) && !defined(__UCLIBC__)
    malloc_trim(0);
#endif
}

void setSelfOomScoreAdj(int score) {
    if (score < -1000) score = -1000;
    if (score > 1000) score = 1000;
    char buf[16];
    char tmp[12];
    int pos = 0;
    unsigned int val = 0;
    if (score < 0) {
        buf[pos++] = '-';
        val = static_cast<unsigned int>(-score);
    } else {
        val = static_cast<unsigned int>(score);
    }
    int tlen = 0;
    if (val == 0) {
        tmp[tlen++] = '0';
    } else {
        while (val > 0 && tlen < static_cast<int>(sizeof(tmp))) {
            tmp[tlen++] = static_cast<char>('0' + (val % 10));
            val /= 10;
        }
    }
    while (tlen > 0 && pos + 1 < static_cast<int>(sizeof(buf))) {
        buf[pos++] = tmp[--tlen];
    }
    buf[pos++] = '\n';
    int fd = ::open("/proc/self/oom_score_adj", O_WRONLY | O_CLOEXEC);
    if (fd >= 0) {
        ssize_t unused = ::write(fd, buf, static_cast<size_t>(pos));
        (void)unused;
        ::close(fd);
    }
}

void scrubStartupInheritedFds(bool hasLdPreload) {
    if (hasLdPreload) return;
    auto parseKeepFd = [](const char *envName) -> int {
        const char *v = std::getenv(envName);
        if (!v || !v[0]) return -1;
        char *end = nullptr;
        long val = std::strtol(v, &end, 10);
        if (end == v || *end != '\0' || val < 0 || val > 1048576) return -1;
        return static_cast<int>(val);
    };
    const int keepShm = parseKeepFd("OPENFALCON_SHM_FD");
    const int keepVfb = parseKeepFd("OPENFALCON_VFB_FD");
    const int keepAud = parseKeepFd("OPENFALCON_AUDIO_SHM_FD");
    const int keepIpc = parseKeepFd("OPENFALCON_IPC_FD");

    if (DIR *fdDir = ::opendir("/proc/self/fd")) {
        int dfd = dirfd(fdDir);
        std::vector<int> toClose;
        struct dirent *ent = nullptr;
        while ((ent = ::readdir(fdDir)) != nullptr) {
            if (ent->d_name[0] < '0' || ent->d_name[0] > '9') continue;
            int fd = std::atoi(ent->d_name);
            if (fd >= 3 && fd != dfd && fd != keepShm && fd != keepVfb &&
                fd != keepAud && fd != keepIpc) {
                toClose.push_back(fd);
            }
        }
        ::closedir(fdDir);
        for (int fd : toClose) {
            ::close(fd);
        }
    }
}

void terminateOrphanAppProcesses(const std::string &workspaceDir) {
    if (workspaceDir.size() < 12 || workspaceDir.find("/mini_app/pkg/") == std::string::npos) {
        return;
    }
    std::string prefix = workspaceDir;
    while (prefix.size() > 1 && prefix.back() == '/') prefix.pop_back();
    prefix.push_back('/');

    const pid_t selfPid = getpid();
    DIR *procDir = opendir("/proc");
    if (!procDir) return;
    struct dirent *ent = nullptr;
    while ((ent = readdir(procDir)) != nullptr) {
        if (ent->d_name[0] < '1' || ent->d_name[0] > '9') continue;
        pid_t pid = static_cast<pid_t>(std::atoi(ent->d_name));
        if (pid <= 1 || pid == selfPid) continue;

        char exeLink[64];
        snprintf(exeLink, sizeof(exeLink), "/proc/%d/exe", static_cast<int>(pid));
        char exeBuf[512];
        ssize_t n = readlink(exeLink, exeBuf, sizeof(exeBuf) - 1);
        if (n <= 0) continue;
        exeBuf[n] = '\0';
        if (strncmp(exeBuf, prefix.c_str(), prefix.size()) == 0) {
            fprintf(stderr, "[OpenFalcon] Reaping orphan app helper process pid=%d (%s)\n",
                    static_cast<int>(pid), exeBuf);
            kill(pid, SIGTERM);
        }
    }
    closedir(procDir);
}

volatile sig_atomic_t g_quitSignal = 0;
int g_quitWakeFd = -1;
class RuntimeHost;
RuntimeHost *g_activeHost = nullptr;

void onSignal(int) {
    g_quitSignal = 1;
    if (g_quitWakeFd >= 0) {
        uint64_t one = 1;
        ssize_t r = write(g_quitWakeFd, &one, sizeof(one));
        (void)r;
    }
}

int64_t monotonicNowMs() {
    struct timespec ts{};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<int64_t>(ts.tv_sec) * 1000LL + ts.tv_nsec / 1000000LL;
}

struct CrashBreadcrumbs {
    char appId[64];
    char phase[24];
    char detail[96];
};
CrashBreadcrumbs g_crashBreadcrumbs{};
CrashBreadcrumbs g_ipcBreadcrumbs{};
std::atomic<uintptr_t> g_breadcrumbMainTid{0};
std::atomic<int64_t> g_mainBreadcrumbTsMs{0};
std::atomic<uint64_t> g_breadcrumbSeq{0};

void copyBoundedStr(char *dst, size_t dstCap, const char *src) {
    if (!dst || dstCap == 0) return;
    if (!src) {
        dst[0] = '\0';
        return;
    }
    size_t i = 0;
    while (i + 1 < dstCap && src[i] != '\0') {
        dst[i] = src[i];
        ++i;
    }
    dst[i] = '\0';
}

void setCrashBreadcrumb(const char *appId, const char *phase, const char *detail = "") {
    uintptr_t mainTid = g_breadcrumbMainTid.load(std::memory_order_relaxed);
    if (mainTid != 0 && jquick_thread_get_current() != mainTid) {
        copyBoundedStr(g_ipcBreadcrumbs.appId, sizeof(g_ipcBreadcrumbs.appId), appId ? appId : "");
        copyBoundedStr(g_ipcBreadcrumbs.phase, sizeof(g_ipcBreadcrumbs.phase), phase ? phase : "");
        copyBoundedStr(g_ipcBreadcrumbs.detail, sizeof(g_ipcBreadcrumbs.detail), detail ? detail : "");
        std::atomic_signal_fence(std::memory_order_seq_cst);
        return;
    }
    g_breadcrumbSeq.fetch_add(1, std::memory_order_release);
    copyBoundedStr(g_crashBreadcrumbs.appId, sizeof(g_crashBreadcrumbs.appId), appId ? appId : "");
    copyBoundedStr(g_crashBreadcrumbs.phase, sizeof(g_crashBreadcrumbs.phase), phase ? phase : "");
    copyBoundedStr(g_crashBreadcrumbs.detail, sizeof(g_crashBreadcrumbs.detail), detail ? detail : "");
    g_mainBreadcrumbTsMs.store(monotonicNowMs(), std::memory_order_release);
    g_breadcrumbSeq.fetch_add(1, std::memory_order_release);
    std::atomic_signal_fence(std::memory_order_seq_cst);
}

void readMainBreadcrumbSnapshot(CrashBreadcrumbs &out, int64_t &outAgeMs) {
    memset(&out, 0, sizeof(out));
    int64_t ts = 0;
    for (int spin = 0; spin < 4; ++spin) {
        uint64_t seq1 = g_breadcrumbSeq.load(std::memory_order_acquire);
        if (seq1 & 1ULL) continue;
        memcpy(&out, &g_crashBreadcrumbs, sizeof(out));
        ts = g_mainBreadcrumbTsMs.load(std::memory_order_acquire);
        std::atomic_thread_fence(std::memory_order_acquire);
        uint64_t seq2 = g_breadcrumbSeq.load(std::memory_order_acquire);
        if (seq1 == seq2) break;
    }
    out.appId[sizeof(out.appId) - 1] = '\0';
    out.phase[sizeof(out.phase) - 1] = '\0';
    out.detail[sizeof(out.detail) - 1] = '\0';
    outAgeMs = (ts > 0) ? (monotonicNowMs() - ts) : -1;
}

void writeAllFd(int fd, const char *data, size_t len) {
    if (fd < 0 || !data || len == 0) return;
    size_t off = 0;
    while (off < len) {
        ssize_t n = ::write(fd, data + off, len - off);
        if (n <= 0) break;
        off += static_cast<size_t>(n);
    }
}

struct CrashSink {
    int logFd = -1;

    void writeRaw(const char *s, size_t len) const {
        writeAllFd(STDERR_FILENO, s, len);
        if (logFd >= 0) writeAllFd(logFd, s, len);
    }
    void writeStr(const char *s) const {
        if (!s) return;
        size_t len = 0;
        while (s[len] != '\0') ++len;
        writeRaw(s, len);
    }
    void writeChar(char c) const {
        writeRaw(&c, 1);
    }
    void writeHex(uintptr_t v) const {
        char buf[2 + sizeof(uintptr_t) * 2];
        buf[0] = '0';
        buf[1] = 'x';
        static constexpr char kHex[] = "0123456789abcdef";
        constexpr int digits = static_cast<int>(sizeof(uintptr_t) * 2);
        int firstNonZero = digits - 1;
        for (int i = 0; i < digits; ++i) {
            unsigned nib = static_cast<unsigned>((v >> ((digits - 1 - i) * 4)) & 0xFU);
            buf[2 + i] = kHex[nib];
            if (nib != 0 && firstNonZero == digits - 1) firstNonZero = i;
        }
        size_t outLen = 2 + static_cast<size_t>(digits - firstNonZero);
        char compact[2 + sizeof(uintptr_t) * 2];
        compact[0] = '0';
        compact[1] = 'x';
        for (int i = firstNonZero; i < digits; ++i) {
            compact[2 + (i - firstNonZero)] = buf[2 + i];
        }
        writeRaw(compact, outLen);
    }
    void writeDec(int64_t v) const {
        char buf[32];
        if (v < 0) {
            writeChar('-');
            uint64_t uv = static_cast<uint64_t>(-(v + 1)) + 1ULL;
            int pos = sizeof(buf);
            do {
                buf[--pos] = static_cast<char>('0' + (uv % 10ULL));
                uv /= 10ULL;
            } while (uv > 0 && pos > 0);
            writeRaw(buf + pos, sizeof(buf) - static_cast<size_t>(pos));
            return;
        }
        uint64_t uv = static_cast<uint64_t>(v);
        int pos = sizeof(buf);
        do {
            buf[--pos] = static_cast<char>('0' + (uv % 10ULL));
            uv /= 10ULL;
        } while (uv > 0 && pos > 0);
        writeRaw(buf + pos, sizeof(buf) - static_cast<size_t>(pos));
    }
    void writeHexReg(const char *name, uintptr_t val) const {
        writeStr(name);
        writeChar('=');
        writeHex(val);
    }
};

bool parseHexSpan(const char *s, size_t len, uintptr_t &outVal, size_t &outConsumed) {
    uintptr_t val = 0;
    size_t i = 0;
    while (i < len) {
        char c = s[i];
        uintptr_t d = 0;
        if (c >= '0' && c <= '9') d = static_cast<uintptr_t>(c - '0');
        else if (c >= 'a' && c <= 'f') d = static_cast<uintptr_t>(10 + (c - 'a'));
        else if (c >= 'A' && c <= 'F') d = static_cast<uintptr_t>(10 + (c - 'A'));
        else break;
        val = (val << 4) | d;
        ++i;
    }
    if (i == 0) return false;
    outVal = val;
    outConsumed = i;
    return true;
}

void dumpProcMapsForCrashAddrs(const CrashSink &sink, const uintptr_t *addrs, size_t addrCount) {
    int fd = ::open("/proc/self/maps", O_RDONLY | O_CLOEXEC);
    if (fd < 0) return;
    sink.writeStr("  maps:\n");
    char buf[2048];
    char line[512];
    size_t lineLen = 0;
    ssize_t n = 0;
    while ((n = ::read(fd, buf, sizeof(buf))) > 0) {
        for (ssize_t i = 0; i < n; ++i) {
            char c = buf[i];
            if (c == '\n') {
                uintptr_t start = 0, end = 0;
                size_t c1 = 0, c2 = 0;
                if (parseHexSpan(line, lineLen, start, c1) &&
                    c1 + 1 < lineLen && line[c1] == '-' &&
                    parseHexSpan(line + c1 + 1, lineLen - c1 - 1, end, c2)) {
                    bool match = false;
                    for (size_t a = 0; a < addrCount; ++a) {
                        if (addrs[a] != 0 && addrs[a] >= start && addrs[a] < end) {
                            match = true;
                            break;
                        }
                    }
                    if (match) {
                        sink.writeStr("    ");
                        sink.writeRaw(line, lineLen);
                        sink.writeChar('\n');
                    }
                }
                lineLen = 0;
            } else if (lineLen < sizeof(line) - 1) {
                line[lineLen++] = c;
            }
        }
    }
    if (lineLen > 0) {
        uintptr_t start = 0, end = 0;
        size_t c1 = 0, c2 = 0;
        if (parseHexSpan(line, lineLen, start, c1) &&
            c1 + 1 < lineLen && line[c1] == '-' &&
            parseHexSpan(line + c1 + 1, lineLen - c1 - 1, end, c2)) {
            for (size_t a = 0; a < addrCount; ++a) {
                if (addrs[a] != 0 && addrs[a] >= start && addrs[a] < end) {
                    sink.writeStr("    ");
                    sink.writeRaw(line, lineLen);
                    sink.writeChar('\n');
                    break;
                }
            }
        }
    }
    ::close(fd);
}

void printSymAddrSafe(const CrashSink &sink, const char *prefix, const void *addr) {
    Dl_info info{};
    sink.writeStr("  ");
    sink.writeStr(prefix);
    sink.writeChar(' ');
    sink.writeHex(reinterpret_cast<uintptr_t>(addr));
    if (addr && dladdr(addr, &info) && info.dli_fname) {
        uintptr_t off = reinterpret_cast<uintptr_t>(addr) - reinterpret_cast<uintptr_t>(info.dli_fbase);
        sink.writeStr(" (");
        sink.writeStr(info.dli_fname);
        sink.writeStr(" + ");
        sink.writeHex(off);
        sink.writeStr(") [");
        sink.writeStr(info.dli_sname ? info.dli_sname : "?");
        sink.writeChar(']');
    }
    sink.writeChar('\n');
}

char g_crashLogPath[256] = "/userdisk/openfalcon/last_crash.log";

void onCrashSignal(int sig, siginfo_t *si, void *ucontext) {
    std::atomic_signal_fence(std::memory_order_seq_cst);
    CrashSink sink;
    sink.logFd = ::open(g_crashLogPath,
                        O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (sink.logFd < 0) {
        sink.logFd = ::open("/tmp/openfalcon_last_crash.log",
                            O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    }

    char tname[32] = {0};
    pthread_getname_np(pthread_self(), tname, sizeof(tname));

    sink.writeStr("\n[OpenFalcon] CRASH signal ");
    sink.writeDec(sig);
    sink.writeStr(" code=");
    sink.writeDec(si ? si->si_code : 0);
    sink.writeStr(" addr=");
    sink.writeHex(reinterpret_cast<uintptr_t>(si ? si->si_addr : nullptr));
    sink.writeStr(" thread='");
    sink.writeStr(tname);
    sink.writeStr("'\n");

    sink.writeStr("  breadcrumb: app='");
    sink.writeStr(g_crashBreadcrumbs.appId);
    sink.writeStr("' phase='");
    sink.writeStr(g_crashBreadcrumbs.phase);
    sink.writeStr("' detail='");
    sink.writeStr(g_crashBreadcrumbs.detail);
    sink.writeStr("'\n");

    uintptr_t pc = 0, lr = 0, sp = 0, fp = 0;
#if defined(__aarch64__)
    if (ucontext) {
        auto *uc = static_cast<ucontext_t *>(ucontext);
        pc = uc->uc_mcontext.pc;
        lr = uc->uc_mcontext.regs[30];
        fp = uc->uc_mcontext.regs[29];
        sp = uc->uc_mcontext.sp;
        sink.writeStr("  regs: ");
        sink.writeHexReg("pc", pc); sink.writeChar(' ');
        sink.writeHexReg("lr", lr); sink.writeChar(' ');
        sink.writeHexReg("sp", sp); sink.writeChar(' ');
        sink.writeHexReg("fp", fp); sink.writeChar(' ');
        sink.writeHexReg("x0", uc->uc_mcontext.regs[0]); sink.writeChar(' ');
        sink.writeHexReg("x1", uc->uc_mcontext.regs[1]); sink.writeChar(' ');
        sink.writeHexReg("x2", uc->uc_mcontext.regs[2]); sink.writeChar(' ');
        sink.writeHexReg("x19", uc->uc_mcontext.regs[19]); sink.writeChar(' ');
        sink.writeHexReg("x20", uc->uc_mcontext.regs[20]);
        sink.writeChar('\n');
    }
#elif defined(__arm__)
    if (ucontext) {
        auto *uc = static_cast<ucontext_t *>(ucontext);
        pc = uc->uc_mcontext.arm_pc;
        lr = uc->uc_mcontext.arm_lr;
        sp = uc->uc_mcontext.arm_sp;
        fp = uc->uc_mcontext.arm_fp;
        sink.writeStr("  regs: ");
        sink.writeHexReg("pc", pc); sink.writeChar(' ');
        sink.writeHexReg("lr", lr); sink.writeChar(' ');
        sink.writeHexReg("sp", sp); sink.writeChar(' ');
        sink.writeHexReg("fp", fp); sink.writeChar(' ');
        sink.writeHexReg("ip", uc->uc_mcontext.arm_ip); sink.writeChar(' ');
        sink.writeHexReg("cpsr", uc->uc_mcontext.arm_cpsr); sink.writeChar(' ');
        sink.writeHexReg("fault", uc->uc_mcontext.fault_address);
        sink.writeStr("\n        ");
        sink.writeHexReg("r0", uc->uc_mcontext.arm_r0); sink.writeChar(' ');
        sink.writeHexReg("r1", uc->uc_mcontext.arm_r1); sink.writeChar(' ');
        sink.writeHexReg("r2", uc->uc_mcontext.arm_r2); sink.writeChar(' ');
        sink.writeHexReg("r3", uc->uc_mcontext.arm_r3); sink.writeChar(' ');
        sink.writeHexReg("r4", uc->uc_mcontext.arm_r4); sink.writeChar(' ');
        sink.writeHexReg("r5", uc->uc_mcontext.arm_r5);
        sink.writeStr("\n        ");
        sink.writeHexReg("r6", uc->uc_mcontext.arm_r6); sink.writeChar(' ');
        sink.writeHexReg("r7", uc->uc_mcontext.arm_r7); sink.writeChar(' ');
        sink.writeHexReg("r8", uc->uc_mcontext.arm_r8); sink.writeChar(' ');
        sink.writeHexReg("r9", uc->uc_mcontext.arm_r9); sink.writeChar(' ');
        sink.writeHexReg("r10", uc->uc_mcontext.arm_r10);
        sink.writeChar('\n');
    }
#endif

    // Write /proc/self/maps match BEFORE dladdr in case dynamic linker lock is contended
    uintptr_t crashAddrs[4] = {
        pc, lr, sp, reinterpret_cast<uintptr_t>(si ? si->si_addr : nullptr)
    };
    dumpProcMapsForCrashAddrs(sink, crashAddrs, 4);

    if (pc) printSymAddrSafe(sink, "PC", reinterpret_cast<const void *>(pc));
    if (lr) printSymAddrSafe(sink, "LR", reinterpret_cast<const void *>(lr));

#if defined(__aarch64__)
    for (int depth = 0; depth < 24 && fp >= sp && fp < sp + (8UL << 20) && (fp & 0x7) == 0; ++depth) {
        auto *frame = reinterpret_cast<const uintptr_t *>(fp);
        uintptr_t nextFp = frame[0];
        uintptr_t retPc = frame[1];
        char tag[10] = {'F', 'P', '#',
                        static_cast<char>('0' + (depth / 10)),
                        static_cast<char>('0' + (depth % 10)), '\0'};
        printSymAddrSafe(sink, tag, reinterpret_cast<const void *>(retPc));
        if (nextFp <= fp) break;
        fp = nextFp;
    }
#elif defined(__arm__)
    // Heuristic scan of ARM stack words [sp, sp + 256) that resolve inside a loaded shared object
    if (sp != 0 && (sp & 0x3) == 0) {
        auto *words = reinterpret_cast<const uintptr_t *>(sp);
        int printed = 0;
        for (int i = 0; i < 64 && printed < 16; ++i) {
            uintptr_t w = words[i];
            if (w < 0x10000U) continue;
            Dl_info info{};
            if (dladdr(reinterpret_cast<const void *>(w), &info) && info.dli_fname && w >= reinterpret_cast<uintptr_t>(info.dli_fbase)) {
                char tag[10] = {'S', 'T', '#',
                                static_cast<char>('0' + (printed / 10)),
                                static_cast<char>('0' + (printed % 10)), '\0'};
                printSymAddrSafe(sink, tag, reinterpret_cast<const void *>(w));
                ++printed;
            }
        }
    }
#endif
#if OF_HAS_EXECINFO
    void *frames[32];
    int n = backtrace(frames, 32);
    for (int i = 0; i < n; ++i) {
        char tag[10] = {'B', 'T', '#',
                        static_cast<char>('0' + (i / 10)),
                        static_cast<char>('0' + (i % 10)), '\0'};
        printSymAddrSafe(sink, tag, frames[i]);
    }
#endif
    if (sink.logFd >= 0) ::close(sink.logFd);
    _exit(128 + sig);
}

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

struct HostAbiCaps {
    int glibcMinor = 29;
    int glibcxxPatch = 28;
    int cxxabiMinor = 11;
};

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

struct FailedPluginDiag {
    std::string fileName;
    std::string elfArch;
    int elfBits = 0;
    std::string libcKind;
    std::vector<std::string> dtNeeded;
    int maxGlibcMinor = 0;
    int maxGlibcxxPatch = 0;
    int maxCxxabiMinor = 0;
    std::string dlError;
    std::string summary;
    std::string uiTitle;
    std::string uiDetail;
};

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

#if !defined(OF_DISPLAY_SHM_PROXY)
enum class SubEngineKind : uint8_t {
    None = 0,
    Compat32Uclibc = 1,
    Compat32Glibc = 2,
    FlutterV1 = 3,
    StockFalcon = 4,
    Compat64Glibc = 5,
    NativeGameV1 = 6,
};

struct SubEngineCandidate {
    bool needed = false;
    SubEngineKind kind = SubEngineKind::None;
    std::string libcKind;
    std::string compatBaseDir;
    std::string binPath;
    std::string libDir;
    std::string ldLinuxPath;
    std::string guardTitle;
    std::string guardDetail;
};

std::string readSmallTextFile(const std::string &path) {
    std::ifstream ifs(path, std::ios::binary);
    if (!ifs.is_open()) return {};
    return std::string((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
}

SubEngineCandidate detectSubEngineForApp(const std::string &workspaceDir,
                                         const openfalcon::AppOpenFalconManifest &ofManifest,
                                         const std::string &appNameForUi,
                                         const openfalcon::RuntimePlatformProfile &profile) {
    SubEngineCandidate cand;

    const std::string flutterDir = workspaceDir + "/of_flutter";
    const bool isFlutterApp =
        (ofManifest.runtime == "flutter-v1") ||
        (::access((flutterDir + "/libapp.so").c_str(), R_OK) == 0) ||
        (::access((flutterDir + "/libapp_x64.so").c_str(), R_OK) == 0);

    if (isFlutterApp) {
        cand.needed = true;
        cand.kind = SubEngineKind::FlutterV1;
        cand.libcKind = "flutter-v1";

        if (openfalcon::runtimeDeviceTier(profile) != "pro") {
            cand.guardTitle = "当前机型不支持此应用";
            cand.guardDetail = "「" + appNameForUi + "」基于 Flutter v1 构建，需要高配 64 位机型，无法在 " +
                               profile.shortModel + " 上运行";
            return cand;
        }

        std::string baseDir = openfalcon::resolveFlutterV1AddonDir();
        if (baseDir.empty()) {
            cand.guardTitle = "缺少 Flutter 扩展引擎";
            cand.guardDetail = "「" + appNameForUi + "」需要 Flutter 扩展引擎 v1（可在 OpenFalcon Hub 更新页安装 compat-flutter-v1）";
            return cand;
        }

        const bool needsMpv =
            std::find(ofManifest.requiresCapabilities.begin(),
                      ofManifest.requiresCapabilities.end(),
                      "addon.media.mpv.v1") != ofManifest.requiresCapabilities.end();
        if (needsMpv && !openfalcon::isMediaMpvV1AddonInstalled()) {
            cand.guardTitle = "缺少媒体扩展包";
            cand.guardDetail = "「" + appNameForUi + "」需要缺少媒体扩展包 (media-mpv-v1)，请先安装";
            return cand;
        }

        std::string appAbiPath = flutterDir + "/abi.json";
        std::string engAbiPath = baseDir + "/engine-abi.json";
        std::string appAbiTxt = readSmallTextFile(appAbiPath);
        std::string engAbiTxt = readSmallTextFile(engAbiPath);
        if (!appAbiTxt.empty() && !engAbiTxt.empty()) {
            std::string appRev = jsonExtractFieldStr(appAbiTxt, "engineRevision");
            std::string engRev = jsonExtractFieldStr(engAbiTxt, "engineRevision");
            if (!appRev.empty() && !engRev.empty() && appRev != engRev) {
                cand.guardTitle = "Flutter 引擎版本不匹配";
                cand.guardDetail = "「" + appNameForUi + "」要求引擎 " + appRev.substr(0, 10) +
                                   "，当前已安装 " + engRev.substr(0, 10) + "，请更新应用或扩展引擎";
                return cand;
            }
        }

        cand.compatBaseDir = baseDir;
        cand.binPath = baseDir + "/bin/flutter_subengine";
        cand.libDir = baseDir + "/lib";
        std::string ldCand = cand.libDir + "/ld-linux-aarch64.so.1";
        if (::access(ldCand.c_str(), F_OK) == 0) {
            if (::access(ldCand.c_str(), X_OK) != 0) {
                (void)::chmod(ldCand.c_str(), 0755);
            }
            if (::access(ldCand.c_str(), X_OK) == 0) {
                cand.ldLinuxPath = ldCand;
            }
        }
        return cand;
    }

    const std::string gameDir = workspaceDir + "/of_game";
    const bool isNativeGame =
        (ofManifest.runtime == "native-game-v1") ||
        (::access((gameDir + "/bin").c_str(), F_OK) == 0);
    if (isNativeGame) {
        cand.needed = true;
        cand.kind = SubEngineKind::NativeGameV1;
        cand.libcKind = "native-game-v1";

        if (!openfalcon::hasRuntimeCapability("runtime.native_game.v1", false, profile)) {
            cand.guardTitle = "当前机型不支持此原生游戏";
            cand.guardDetail = "「" + appNameForUi + "」需要至少 256MB 内存机型（不支持 uClibc），无法在 " +
                               profile.shortModel + " 上运行";
            return cand;
        }

        std::string gameBin;
#if defined(__x86_64__)
        gameBin = gameDir + "/bin/game_x64";
#elif defined(__aarch64__)
        gameBin = gameDir + "/bin/game_arm64";
#elif defined(__arm__)
#if defined(__UCLIBC__)
        gameBin = gameDir + "/bin/game_arm32_uclibc";
#else
        gameBin = findFirstExisting({
            gameDir + "/bin/game_arm32",
            gameDir + "/bin/game_arm32_uclibc",
        });
#endif
#endif
        if (gameBin.empty() || ::access(gameBin.c_str(), F_OK) != 0) {
            cand.guardTitle = "缺少当前架构游戏二进制";
            cand.guardDetail = "「" + appNameForUi + "」未包含适配当前架构的原生游戏执行文件";
            return cand;
        }
        if (::access(gameBin.c_str(), X_OK) != 0) {
            (void)::chmod(gameBin.c_str(), 0755);
        }
        if (::access(gameBin.c_str(), X_OK) != 0) {
            cand.guardTitle = "游戏二进制不可执行";
            cand.guardDetail = "无法为「" + appNameForUi + "」授予执行权限";
            return cand;
        }

        cand.binPath = gameBin;
        cand.libDir = gameDir + "/lib";

#if defined(__aarch64__)
        const HostAbiCaps &caps = getHostAbiCaps();
        auto exceedsHostAbi = [&](const FailedPluginDiag &dg) -> bool {
            return (dg.maxGlibcMinor > caps.glibcMinor) ||
                   (dg.maxGlibcxxPatch > caps.glibcxxPatch) ||
                   (dg.maxCxxabiMinor > caps.cxxabiMinor);
        };
        bool needsCompatLoader = false;
        int reqGlibc = 0;
        int reqGlibcxx = 0;
        FailedPluginDiag binDiag = inspectFailedPluginElf(gameBin, "", "");
        if (exceedsHostAbi(binDiag)) {
            needsCompatLoader = true;
            reqGlibc = binDiag.maxGlibcMinor;
            reqGlibcxx = binDiag.maxGlibcxxPatch;
        } else if (DIR *gd = ::opendir(cand.libDir.c_str())) {
            struct dirent *ge = nullptr;
            while ((ge = ::readdir(gd)) != nullptr) {
                std::string fn = ge->d_name;
                if (fn.size() <= 3 || fn.find(".so") == std::string::npos) continue;
                std::string full = cand.libDir + "/" + fn;
                struct stat st{};
                if (::stat(full.c_str(), &st) != 0 || !S_ISREG(st.st_mode)) continue;
                FailedPluginDiag ldDiag = inspectFailedPluginElf(full, "", "");
                if (exceedsHostAbi(ldDiag)) {
                    needsCompatLoader = true;
                    reqGlibc = ldDiag.maxGlibcMinor;
                    reqGlibcxx = ldDiag.maxGlibcxxPatch;
                    break;
                }
            }
            ::closedir(gd);
        }
        if (needsCompatLoader) {
            std::string bwDir = openfalcon::resolveFlutterV1AddonDir();
            std::string ldCand = !bwDir.empty() ? (bwDir + "/lib/ld-linux-aarch64.so.1") : std::string();
            if (!ldCand.empty() && ::access(ldCand.c_str(), F_OK) == 0 && ::access(ldCand.c_str(), X_OK) != 0) {
                (void)::chmod(ldCand.c_str(), 0755);
            }
            if (bwDir.empty() || ldCand.empty() || ::access(ldCand.c_str(), X_OK) != 0) {
                cand.guardTitle = "缺少高版本运行库扩展";
                cand.guardDetail = "「" + appNameForUi + "」需要 GLIBC_2." + std::to_string(reqGlibc) +
                                   " / GLIBCXX_3.4." + std::to_string(reqGlibcxx) +
                                   "，请在 OpenFalcon Hub 安装 compat-flutter-v1 扩展包";
                cand.binPath.clear();
                return cand;
            }
            cand.compatBaseDir = bwDir;
            cand.ldLinuxPath = ldCand;
        }
#endif
        return cand;
    }

#if INTPTR_MAX == INT64_MAX
    std::string libsDir = workspaceDir + "/libs";
    DIR *d = ::opendir(libsDir.c_str());
    if (!d) return cand;

    bool hasElf64 = false;
    bool hasElf32Arm = false;
    bool hasUclibc = false;

    auto scanDir = [&](const std::string &dirPath) {
        DIR *sub = ::opendir(dirPath.c_str());
        if (!sub) return;
        struct dirent *ent = nullptr;
        while ((ent = ::readdir(sub)) != nullptr) {
            std::string fn = ent->d_name;
            if (fn.size() <= 3 || fn.find(".so") == std::string::npos) continue;
            std::string full = dirPath + "/" + fn;
            struct stat st{};
            if (::stat(full.c_str(), &st) != 0 || !S_ISREG(st.st_mode)) continue;
            FailedPluginDiag diag = inspectFailedPluginElf(full, "", "");
            if (diag.elfBits == 64) {
                hasElf64 = true;
            } else if (diag.elfBits == 32 && (diag.elfArch == "ARM" || diag.elfArch == "armv7")) {
                hasElf32Arm = true;
                if (diag.libcKind == "uClibc") hasUclibc = true;
            }
        }
        ::closedir(sub);
    };

    scanDir(libsDir);
    struct dirent *ent = nullptr;
    while ((ent = ::readdir(d)) != nullptr) {
        std::string dn = ent->d_name;
        if (dn == "." || dn == "..") continue;
        std::string subPath = libsDir + "/" + dn;
        struct stat st{};
        if (::stat(subPath.c_str(), &st) == 0 && S_ISDIR(st.st_mode)) {
            scanDir(subPath);
        }
    }
    ::closedir(d);

#if defined(__aarch64__)
    if (hasElf64) {
        std::vector<std::string> archSearchDirs;
        {
            std::string platStem = profile.platformId;
            if (platStem.size() > 9 && platStem.compare(platStem.size() - 9, 9, "_platform") == 0) {
                platStem.erase(platStem.size() - 9);
            }
            if (!platStem.empty()) archSearchDirs.push_back(libsDir + "/arm64-" + platStem);
        }
        archSearchDirs.push_back(libsDir + "/arm64");
        archSearchDirs.push_back(libsDir + "/arm64-v8a");
        if (DIR *ld2 = ::opendir(libsDir.c_str())) {
            std::vector<std::string> extraArmDirs;
            struct dirent *e2 = nullptr;
            while ((e2 = ::readdir(ld2)) != nullptr) {
                std::string dn = e2->d_name;
                if (dn.rfind("arm64-", 0) == 0 && dn != "arm64-v8a") {
                    std::string full = libsDir + "/" + dn;
                    if (std::find(archSearchDirs.begin(), archSearchDirs.end(), full) == archSearchDirs.end()) {
                        extraArmDirs.push_back(full);
                    }
                }
            }
            ::closedir(ld2);
            std::sort(extraArmDirs.begin(), extraArmDirs.end());
            archSearchDirs.insert(archSearchDirs.end(), extraArmDirs.begin(), extraArmDirs.end());
        }
        archSearchDirs.push_back(libsDir);

        std::set<std::string> seenNames;
        std::vector<std::pair<std::string, FailedPluginDiag>> jsapi64;
        std::unordered_map<std::string, FailedPluginDiag> helper64;
        for (const auto &dirPath : archSearchDirs) {
            DIR *sd = ::opendir(dirPath.c_str());
            if (!sd) continue;
            std::vector<std::string> entries;
            struct dirent *se = nullptr;
            while ((se = ::readdir(sd)) != nullptr) {
                std::string fn = se->d_name;
                if (fn.size() <= 3 || fn.find(".so") == std::string::npos) continue;
                entries.push_back(fn);
            }
            ::closedir(sd);
            std::sort(entries.begin(), entries.end());
            for (const auto &fn : entries) {
                if (!seenNames.insert(fn).second) continue;
                std::string full = dirPath + "/" + fn;
                struct stat st{};
                if (::stat(full.c_str(), &st) != 0 || !S_ISREG(st.st_mode)) continue;
                FailedPluginDiag diag = inspectFailedPluginElf(full, "", "");
                if (diag.elfBits != 64) continue;
                if (fn.rfind("libjsapi_", 0) == 0) {
                    jsapi64.emplace_back(fn, std::move(diag));
                } else {
                    helper64[fn] = std::move(diag);
                }
            }
        }

        const HostAbiCaps &caps = getHostAbiCaps();
        auto exceedsHostAbi = [&](const FailedPluginDiag &dg) -> bool {
            return (dg.maxGlibcMinor > caps.glibcMinor) ||
                   (dg.maxGlibcxxPatch > caps.glibcxxPatch) ||
                   (dg.maxCxxabiMinor > caps.cxxabiMinor);
        };
        std::string triggerPlugin;
        int reqGlibc = 0;
        int reqGlibcxx = 0;
        for (const auto &kv : jsapi64) {
            if (exceedsHostAbi(kv.second)) {
                triggerPlugin = kv.first;
                reqGlibc = kv.second.maxGlibcMinor;
                reqGlibcxx = kv.second.maxGlibcxxPatch;
                break;
            }
            for (const auto &dep : kv.second.dtNeeded) {
                auto hit = helper64.find(dep);
                if (hit != helper64.end() && exceedsHostAbi(hit->second)) {
                    triggerPlugin = kv.first + "->" + dep;
                    reqGlibc = hit->second.maxGlibcMinor;
                    reqGlibcxx = hit->second.maxGlibcxxPatch;
                    break;
                }
            }
            if (!triggerPlugin.empty()) break;
        }

        if (!triggerPlugin.empty()) {
            cand.needed = true;
            cand.kind = SubEngineKind::Compat64Glibc;
            cand.libcKind = "compat64-glibc236";

            const std::string modDir = runtimeModuleDir();
            const std::string exeDir = executableDir();
            std::string bin64;
            if (const char *eb = std::getenv("OPENFALCON_COMPAT64_GLIBC_BIN"); eb && eb[0]) {
                if (::access(eb, X_OK) == 0) bin64 = eb;
            }
            if (bin64.empty()) {
                bin64 = findFirstExisting({
                    exeDir + "/miniapp64",
                    modDir + "/../bin/miniapp64",
                    modDir + "/miniapp64",
                    "/userdisk/openfalcon/current/bin/miniapp64",
                    "/userdata/openfalcon/current/bin/miniapp64",
                });
            }
            std::string bwDir = openfalcon::resolveFlutterV1AddonDir();
            std::string ldCand = !bwDir.empty() ? (bwDir + "/lib/ld-linux-aarch64.so.1") : std::string();
            if (!ldCand.empty() && ::access(ldCand.c_str(), F_OK) == 0 && ::access(ldCand.c_str(), X_OK) != 0) {
                (void)::chmod(ldCand.c_str(), 0755);
            }
            if (bin64.empty() || ldCand.empty() || ::access(bin64.c_str(), X_OK) != 0 ||
                ::access(ldCand.c_str(), X_OK) != 0) {
                cand.guardTitle = "缺少 64 位高版本运行库扩展";
                cand.guardDetail = "「" + appNameForUi + "」的原生插件（" + triggerPlugin +
                                   "）需要 GLIBC_2." + std::to_string(reqGlibc) +
                                   " / GLIBCXX_3.4." + std::to_string(reqGlibcxx) +
                                   "，请在 OpenFalcon Hub 更新或安装 compat-flutter-v1 扩展包";
                cand.binPath.clear();
                return cand;
            }
            cand.binPath = bin64;
            cand.libDir = bwDir + "/lib";
            cand.ldLinuxPath = ldCand;
            cand.compatBaseDir = modDir + "/..";
            return cand;
        }
    }
#endif

    if (hasElf64 || !hasElf32Arm) {
        return cand;
    }

    cand.needed = true;
    cand.kind = hasUclibc ? SubEngineKind::Compat32Uclibc : SubEngineKind::Compat32Glibc;
    cand.libcKind = hasUclibc ? "uClibc" : "glibc";

    std::string bin;
    if (hasUclibc) {
        if (const char *eb = std::getenv("OPENFALCON_COMPAT32_UCLIBC_BIN")) {
            if (eb[0]) bin = eb;
        }
        if (bin.empty()) {
            const char *kCands[] = {
                "/userdisk/openfalcon/compat32-uclibc/bin/miniapp32",
                "/userdata/openfalcon/compat32-uclibc/bin/miniapp32",
            };
            for (const char *c : kCands) {
                if (::access(c, X_OK) == 0) {
                    bin = c;
                    break;
                }
            }
            if (bin.empty()) bin = kCands[0];
        }
    } else {
        if (const char *eb = std::getenv("OPENFALCON_COMPAT32_GLIBC_BIN")) {
            if (eb[0]) bin = eb;
        }
        if (bin.empty()) {
            const char *kCands[] = {
                "/userdisk/openfalcon/compat32-glibc/bin/miniapp32",
                "/userdata/openfalcon/compat32-glibc/bin/miniapp32",
            };
            for (const char *c : kCands) {
                if (::access(c, X_OK) == 0) {
                    bin = c;
                    break;
                }
            }
            if (bin.empty()) bin = kCands[0];
        }
    }

    if (::access(bin.c_str(), X_OK) != 0) {
        cand.binPath.clear();
        return cand;
    }

    cand.binPath = bin;
    size_t sl = bin.rfind('/');
    std::string binDir = (sl == std::string::npos) ? std::string(".") : bin.substr(0, sl);
    size_t sl2 = binDir.rfind('/');
    cand.compatBaseDir = (sl2 == std::string::npos) ? binDir : binDir.substr(0, sl2);
    cand.libDir = cand.compatBaseDir + "/lib";
#endif
    return cand;
}

class SubEngineHostController {
public:
    struct ImeOpenReq {
        std::string uuid;
        std::string text;
        std::string placeholder;
        int maxLen = 256;
        int initialPage = 0;
    };
    struct ImeCloseReq {
        std::string uuid;
        bool invokeCancel = false;
    };
    struct ChannelRpcReqItem {
        uint32_t reqId = 0;
        std::string method;
        std::string argsJson;
    };

    SubEngineHostController() = default;
    ~SubEngineHostController() { shutdown(); }

    bool start(const SubEngineCandidate &cand,
               const std::string &appId,
               const std::string &workspaceDir,
               const std::string &dataDir,
               const std::string &entryPage,
               const std::string &profilePath,
               const openfalcon::AppOpenFalconManifest &ofManifest,
               const openfalcon::RuntimePlatformProfile &profile,
               openfalcon::DomBridge *domBridge,
               int logicalW,
               int logicalH,
               bool initialRotate180,
               std::string &outStartupToast) {
        shutdown();
        if (cand.binPath.empty() || !domBridge || logicalW <= 0 || logicalH <= 0) {
            return false;
        }

        mKind = cand.kind;
        mDom = domBridge;
        mAppId = appId;
        mLogicalW = logicalW;
        mLogicalH = logicalH;
        mImmersiveMode = ofManifest.immersive;

        const size_t stride = static_cast<size_t>(logicalW) * 4ULL;
        const size_t frameBytes = stride * static_cast<size_t>(logicalH);
        mUiShmSize = openfalcon::kOfSubEngineShmPageAlign + frameBytes * 2ULL;
        const size_t vfbSize = frameBytes * 2ULL;

        mUiShmFd = static_cast<int>(::syscall(SYS_memfd_create, "of-sub-ui", MFD_CLOEXEC));
        if (mKind != SubEngineKind::FlutterV1 && mKind != SubEngineKind::NativeGameV1) {
            mVfbShmFd = static_cast<int>(::syscall(SYS_memfd_create, "of-sub-vfb", MFD_CLOEXEC));
        }
        if (mUiShmFd < 0 ||
            (mKind != SubEngineKind::FlutterV1 && mKind != SubEngineKind::NativeGameV1 && mVfbShmFd < 0) ||
            ::ftruncate(mUiShmFd, static_cast<off_t>(mUiShmSize)) != 0 ||
            (mVfbShmFd >= 0 && ::ftruncate(mVfbShmFd, static_cast<off_t>(vfbSize)) != 0)) {
            shutdown();
            return false;
        }

        void *uiMap = ::mmap(nullptr, mUiShmSize, PROT_READ | PROT_WRITE, MAP_SHARED, mUiShmFd, 0);
        if (uiMap == MAP_FAILED) {
            shutdown();
            return false;
        }
        mUiShmMap = static_cast<uint8_t *>(uiMap);
        std::memset(mUiShmMap, 0, openfalcon::kOfSubEngineShmPageAlign);

        mHdr = reinterpret_cast<openfalcon::OfSubEngineShmHeader *>(mUiShmMap);
        mHdr->magic = openfalcon::kOfSubEngineShmMagic;
        mHdr->version = openfalcon::kOfSubEngineShmVersion;
        mHdr->width = static_cast<uint32_t>(logicalW);
        mHdr->height = static_cast<uint32_t>(logicalH);
        mHdr->stride = static_cast<uint32_t>(stride);
        mHdr->frameBytes = static_cast<uint32_t>(frameBytes);
        mHdr->uiOffset[0] = openfalcon::kOfSubEngineShmPageAlign;
        mHdr->uiOffset[1] = static_cast<uint32_t>(openfalcon::kOfSubEngineShmPageAlign + frameBytes);
        __atomic_store_n(&mHdr->rotate180, initialRotate180 ? 1u : 0u, __ATOMIC_RELEASE);

        mSlotRenderW[0] = mSlotRenderW[1] = logicalW;
        mSlotRenderH[0] = mSlotRenderH[1] = logicalH;
        mSlotNearest[0] = mSlotNearest[1] = false;
        for (int i = 0; i < 2; ++i) {
            mSlotSurfaces[i] = cairo_image_surface_create_for_data(
                mUiShmMap + mHdr->uiOffset[i],
                CAIRO_FORMAT_ARGB32, logicalW, logicalH, static_cast<int>(stride));
            if (!mSlotSurfaces[i] || cairo_surface_status(mSlotSurfaces[i]) != CAIRO_STATUS_SUCCESS) {
                shutdown();
                return false;
            }
        }

        std::string mediaMpvDir;
        std::string mediaMpvAlsaDir;
        bool enableOfAudioShm = false;
        if (mKind == SubEngineKind::FlutterV1 || mKind == SubEngineKind::Compat64Glibc) {
            mediaMpvDir = openfalcon::resolveAddonDir("media-mpv-v1");
            const std::string baseAlsaDir =
                !mediaMpvDir.empty() ? (mediaMpvDir + "/lib/alsa-lib") : std::string();
            const std::string ofshmSo =
                openfalcon::resolveOfShmAlsaPluginSo(runtimeModuleDir(), executableDir(), baseAlsaDir);
            if (!ofshmSo.empty() &&
                openfalcon::buildMergedAlsaPluginDir("/tmp/of-flutter-alsa-plugins", baseAlsaDir, ofshmSo)) {
                mediaMpvAlsaDir = "/tmp/of-flutter-alsa-plugins";
                enableOfAudioShm = true;
            } else if (!baseAlsaDir.empty() && ::access(baseAlsaDir.c_str(), F_OK) == 0) {
                mediaMpvAlsaDir = baseAlsaDir;
                enableOfAudioShm =
                    (::access((baseAlsaDir + "/libasound_module_pcm_ofshm.so").c_str(), R_OK) == 0);
            }
            if (enableOfAudioShm) {
                mAudioShmFd = static_cast<int>(::syscall(SYS_memfd_create, "of-sub-audio", MFD_CLOEXEC));
                if (mAudioShmFd >= 0 &&
                    ::ftruncate(mAudioShmFd, static_cast<off_t>(sizeof(openfalcon::OfAudioShmRing))) == 0) {
                    void *amap = ::mmap(nullptr, sizeof(openfalcon::OfAudioShmRing),
                                        PROT_READ | PROT_WRITE, MAP_SHARED, mAudioShmFd, 0);
                    if (amap != MAP_FAILED) {
                        std::memset(amap, 0, sizeof(openfalcon::OfAudioShmRing));
                        auto *ring = static_cast<openfalcon::OfAudioShmRing *>(amap);
                        ring->magic = openfalcon::kOfAudioShmMagic;
                        ring->version = openfalcon::kOfAudioShmVersion;
                        ring->sampleRate = openfalcon::kOfAudioSampleRate;
                        ring->channels = openfalcon::kOfAudioChannels;
                        ring->capacityFrames = openfalcon::kOfAudioRingFrames;
                        ::munmap(amap, sizeof(openfalcon::OfAudioShmRing));
                        if (!openfalcon::writeOfShmAlsaConf("/tmp/of-flutter-alsa.conf")) {
                            ::close(mAudioShmFd);
                            mAudioShmFd = -1;
                            enableOfAudioShm = false;
                        }
                    } else {
                        ::close(mAudioShmFd);
                        mAudioShmFd = -1;
                        enableOfAudioShm = false;
                    }
                } else {
                    if (mAudioShmFd >= 0) {
                        ::close(mAudioShmFd);
                        mAudioShmFd = -1;
                    }
                    enableOfAudioShm = false;
                }
            }
        } else if (mKind == SubEngineKind::NativeGameV1) {
            mAudioShmFd = static_cast<int>(::syscall(SYS_memfd_create, "of-sub-audio", MFD_CLOEXEC));
            if (mAudioShmFd >= 0 &&
                ::ftruncate(mAudioShmFd, static_cast<off_t>(sizeof(openfalcon::OfAudioShmRing))) == 0) {
                void *amap = ::mmap(nullptr, sizeof(openfalcon::OfAudioShmRing),
                                    PROT_READ | PROT_WRITE, MAP_SHARED, mAudioShmFd, 0);
                if (amap != MAP_FAILED) {
                    std::memset(amap, 0, sizeof(openfalcon::OfAudioShmRing));
                    auto *ring = static_cast<openfalcon::OfAudioShmRing *>(amap);
                    ring->magic = openfalcon::kOfAudioShmMagic;
                    ring->version = openfalcon::kOfAudioShmVersion;
                    ring->sampleRate = openfalcon::kOfAudioSampleRate;
                    ring->channels = openfalcon::kOfAudioChannels;
                    ring->capacityFrames = openfalcon::kOfAudioRingFrames;
                    ::munmap(amap, sizeof(openfalcon::OfAudioShmRing));
                } else {
                    ::close(mAudioShmFd);
                    mAudioShmFd = -1;
                }
            } else if (mAudioShmFd >= 0) {
                ::close(mAudioShmFd);
                mAudioShmFd = -1;
            }
        }

        int sv[2] = {-1, -1};
        if (::socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, sv) != 0) {
            shutdown();
            return false;
        }

        static std::atomic<uint64_t> sSeq{1};
        uint64_t seq = sSeq.fetch_add(1, std::memory_order_relaxed);
        mSockPath = "/tmp/of-sub32-" + std::to_string(static_cast<int>(::getpid())) +
                    "-" + std::to_string(seq) + ".sock";
        ::unlink(mSockPath.c_str());

        std::string shmFdEnv = std::to_string(mUiShmFd);
        std::string vfbFdEnv = (mVfbShmFd >= 0) ? std::to_string(mVfbShmFd) : std::string("-1");
        std::string audioFdEnv = (mAudioShmFd >= 0) ? std::to_string(mAudioShmFd) : std::string("-1");
        std::string ipcFdEnv = std::to_string(sv[1]);
        std::string ldLibPath;
        std::string childSafeLdLibPath;
        const std::vector<std::string> extraLibsDirs = resolveExtraLibsDirs();
        if (mKind == SubEngineKind::FlutterV1) {
            std::vector<std::string> libDirs;
            std::string appLibDir = workspaceDir + "/of_flutter/lib";
            if (::access(appLibDir.c_str(), F_OK) == 0) libDirs.push_back(appLibDir);
            if (!mediaMpvDir.empty()) {
                std::string mpvLib = mediaMpvDir + "/lib";
                if (::access(mpvLib.c_str(), F_OK) == 0) libDirs.push_back(mpvLib);
            }
            libDirs.push_back(cand.libDir);
            libDirs.push_back(workspaceDir + "/of_flutter");
            // Append host GPU driver dirs at tail so Bookworm sidecar libs take precedence
            // while vendor libEGL/libGLESv2/libmali resolve for headless Impeller GLES.
            if (::access("/usr/lib/aarch64-linux-gnu", F_OK) == 0) {
                libDirs.push_back("/usr/lib/aarch64-linux-gnu");
            }
            if (::access("/usr/lib", F_OK) == 0) {
                libDirs.push_back("/usr/lib");
            }
            if (::access("/usr/lib/libEGL.so.1", R_OK) != 0) {
                const char* gpuRuntimeEnv = std::getenv("OPENFALCON_GPU_RUNTIME");
                const std::string hostBinDir = executableDir();
                const std::string hostModDir = runtimeModuleDir();
                std::vector<std::string> gpuCandidates;
                if (gpuRuntimeEnv && *gpuRuntimeEnv) {
                    gpuCandidates.emplace_back(gpuRuntimeEnv);
                }
                if (!hostBinDir.empty()) {
                    gpuCandidates.push_back(hostBinDir + "/../gpu-runtime");
                    gpuCandidates.push_back(hostBinDir + "/gpu-runtime");
                }
                if (!hostModDir.empty()) {
                    gpuCandidates.push_back(hostModDir + "/../gpu-runtime");
                    gpuCandidates.push_back(hostModDir + "/gpu-runtime");
                }
                gpuCandidates.emplace_back("/userdisk/openfalcon/gpu-runtime");
                gpuCandidates.emplace_back("/userdata/openfalcon/gpu-runtime");
                for (const auto& gpuRoot : gpuCandidates) {
                    const std::string maliDir = gpuRoot + "/mali/lib";
                    if (::access(maliDir.c_str(), F_OK) == 0) {
                        libDirs.push_back(maliDir);
                        const std::string gpuLibDir = gpuRoot + "/lib";
                        if (::access(gpuLibDir.c_str(), F_OK) == 0) {
                            libDirs.push_back(gpuLibDir);
                        }
                        break;
                    }
                }
            }
            if (!mediaMpvDir.empty()) {
                std::string mpvFallback = mediaMpvDir + "/lib/fallback";
                if (::access(mpvFallback.c_str(), F_OK) == 0) {
                    libDirs.push_back(mpvFallback);
                }
            }
            for (size_t i = 0; i < libDirs.size(); ++i) {
                if (i > 0) ldLibPath.push_back(':');
                ldLibPath += libDirs[i];
            }
        } else if (mKind == SubEngineKind::Compat64Glibc) {
            std::vector<std::string> libDirs;
            const std::string modDir = runtimeModuleDir();
            auto pushIfExists = [&](const std::string &d) {
                if (!d.empty() && ::access(d.c_str(), F_OK) == 0 &&
                    std::find(libDirs.begin(), libDirs.end(), d) == libDirs.end()) {
                    libDirs.push_back(d);
                }
            };
            pushIfExists(modDir);
            pushIfExists(cand.compatBaseDir + "/lib");
            pushIfExists(cand.libDir);
            pushIfExists(modDir + "/bookworm-stubs");
            pushIfExists(cand.compatBaseDir + "/lib/bookworm-stubs");
            if (!mediaMpvDir.empty()) {
                pushIfExists(mediaMpvDir + "/lib");
            }
            pushIfExists("/usr/lib/aarch64-linux-gnu");
            pushIfExists("/usr/lib");
            pushIfExists("/oem/YoudaoDictPen/output/libs");
            for (const auto &d : extraLibsDirs) {
                pushIfExists(d);
            }
            pushIfExists(workspaceDir + "/libs/arm64");
            pushIfExists(workspaceDir + "/libs/arm64-v8a");
            pushIfExists(workspaceDir + "/libs");
            for (size_t i = 0; i < libDirs.size(); ++i) {
                if (i > 0) ldLibPath.push_back(':');
                ldLibPath += libDirs[i];
            }
            // Keep Bookworm glibc 2.36 out of child process environ LD_LIBRARY_PATH
            // so system()/popen() invoking /bin/sh (glibc 2.29) never clashes.
            for (const auto &d : extraLibsDirs) {
                appendColonPathUnique(childSafeLdLibPath, d);
            }
            appendColonPathUnique(childSafeLdLibPath, "/oem/YoudaoDictPen/output/libs");
        } else if (mKind == SubEngineKind::NativeGameV1) {
            std::vector<std::string> libDirs;
            auto pushIfExists = [&](const std::string &d) {
                if (!d.empty() && ::access(d.c_str(), F_OK) == 0 &&
                    std::find(libDirs.begin(), libDirs.end(), d) == libDirs.end()) {
                    libDirs.push_back(d);
                }
            };
            pushIfExists(workspaceDir + "/of_game/lib");
            if (!cand.compatBaseDir.empty()) {
                pushIfExists(cand.compatBaseDir + "/lib");
            }
            pushIfExists("/usr/lib/aarch64-linux-gnu");
            pushIfExists("/usr/lib/arm-linux-gnueabihf");
            pushIfExists("/usr/lib/x86_64-linux-gnu");
            pushIfExists("/usr/lib");
            if (::access("/usr/lib/libEGL.so.1", R_OK) != 0) {
                const char *gpuRuntimeEnv = std::getenv("OPENFALCON_GPU_RUNTIME");
                const std::string hostBinDir = executableDir();
                const std::string hostModDir = runtimeModuleDir();
                std::vector<std::string> gpuCandidates;
                if (gpuRuntimeEnv && *gpuRuntimeEnv) gpuCandidates.emplace_back(gpuRuntimeEnv);
                if (!hostBinDir.empty()) {
                    gpuCandidates.push_back(hostBinDir + "/../gpu-runtime");
                    gpuCandidates.push_back(hostBinDir + "/gpu-runtime");
                }
                if (!hostModDir.empty()) {
                    gpuCandidates.push_back(hostModDir + "/../gpu-runtime");
                    gpuCandidates.push_back(hostModDir + "/gpu-runtime");
                }
                gpuCandidates.emplace_back("/userdisk/openfalcon/gpu-runtime");
                gpuCandidates.emplace_back("/userdata/openfalcon/gpu-runtime");
                for (const auto &gpuRoot : gpuCandidates) {
                    const std::string maliDir = gpuRoot + "/mali/lib";
                    if (::access(maliDir.c_str(), F_OK) == 0) {
                        pushIfExists(maliDir);
                        pushIfExists(gpuRoot + "/lib");
                        break;
                    }
                }
            }
            for (const auto &d : extraLibsDirs) {
                pushIfExists(d);
                appendColonPathUnique(childSafeLdLibPath, d);
            }
            for (size_t i = 0; i < libDirs.size(); ++i) {
                if (i > 0) ldLibPath.push_back(':');
                ldLibPath += libDirs[i];
            }
        } else {
            ldLibPath = cand.libDir + ":" + workspaceDir + "/libs:" +
                        workspaceDir + "/libs/armeabi-v7a:" + workspaceDir + "/libs/arm";
        }
        std::string vuePath = findFirstExisting({
            cand.compatBaseDir + "/vue.runtime.common.prod.js",
            cand.compatBaseDir + "/lib/vue.runtime.common.prod.js",
            runtimeModuleDir() + "/vue.runtime.common.prod.js",
        });
        std::string effectivePage = entryPage.empty() ? std::string("index") : entryPage;
        std::string tmpDirEnv = openfalcon::resolveAppTempDirectory(appId, profile);
        std::string sharedDirEnv = openfalcon::resolveSharedStorageDirectory(profile);
        std::string designHeightStr = std::to_string(
            static_cast<int>(ofManifest.designHeight >= 60.0f ? ofManifest.designHeight : 240.0f));

        pid_t pid = ::fork();
        if (pid < 0) {
            ::close(sv[0]);
            ::close(sv[1]);
            shutdown();
            return false;
        }

        if (pid == 0) {
            ::setpgid(0, 0);
            setSelfOomScoreAdj((mKind == SubEngineKind::FlutterV1 || mKind == SubEngineKind::NativeGameV1) ? 600 : 400);
            ::close(sv[0]);
            ::fcntl(mUiShmFd, F_SETFD, 0);
            if (mVfbShmFd >= 0) ::fcntl(mVfbShmFd, F_SETFD, 0);
            if (mAudioShmFd >= 0) ::fcntl(mAudioShmFd, F_SETFD, 0);
            ::fcntl(sv[1], F_SETFD, 0);

            // Close all inherited FDs except stdio + our IPC descriptors
            if (DIR *fdDir = ::opendir("/proc/self/fd")) {
                int dfd = dirfd(fdDir);
                std::vector<int> toClose;
                struct dirent *ent = nullptr;
                while ((ent = ::readdir(fdDir)) != nullptr) {
                    if (ent->d_name[0] < '0' || ent->d_name[0] > '9') continue;
                    int fd = std::atoi(ent->d_name);
                    if (fd >= 3 && fd != dfd && fd != mUiShmFd && fd != mVfbShmFd &&
                        fd != mAudioShmFd && fd != sv[1]) {
                        toClose.push_back(fd);
                    }
                }
                ::closedir(fdDir);
                for (int fd : toClose) ::close(fd);
            }

            ::unsetenv("LD_PRELOAD");
            ::unsetenv("OPENFALCON_EXTRA_SOCKET");
            ::setenv("OPENFALCON_SHM_FD", shmFdEnv.c_str(), 1);
            if (mVfbShmFd >= 0) {
                ::setenv("OPENFALCON_VFB_FD", vfbFdEnv.c_str(), 1);
            } else {
                ::unsetenv("OPENFALCON_VFB_FD");
            }
            if (mAudioShmFd >= 0) {
                ::setenv("OPENFALCON_AUDIO_SHM_FD", audioFdEnv.c_str(), 1);
            } else {
                ::unsetenv("OPENFALCON_AUDIO_SHM_FD");
            }
            ::setenv("OPENFALCON_IPC_FD", ipcFdEnv.c_str(), 1);
            if (!cand.ldLinuxPath.empty()) {
                if (!childSafeLdLibPath.empty()) {
                    ::setenv("LD_LIBRARY_PATH", childSafeLdLibPath.c_str(), 1);
                } else {
                    ::unsetenv("LD_LIBRARY_PATH");
                }
            } else {
                ::setenv("LD_LIBRARY_PATH", ldLibPath.c_str(), 1);
            }
            for (const auto &d : extraLibsDirs) {
                const std::string gstExtraDir = d + "/gstreamer-1.0";
                if (::access(gstExtraDir.c_str(), F_OK) == 0) {
                    appendColonEnvUnique("GST_PLUGIN_PATH_1_0", gstExtraDir);
                    appendColonEnvUnique("GST_PLUGIN_PATH", gstExtraDir);
                }
            }
            ::setenv("CURL_CA_BUNDLE", "/etc/ssl/certs/ca-certificates.crt", 1);
            ::setenv("SSL_CERT_FILE", "/etc/ssl/certs/ca-certificates.crt", 1);
            ::setenv("OPENFALCON_SOCKET", mSockPath.c_str(), 1);
            {
                const std::string polPath = openfalcon::runtimeGuardrailPolicyPath();
                const auto gMode = openfalcon::resolveEffectiveGuardrailMode(appId);
                ::setenv("OPENFALCON_POLICY_PATH", polPath.c_str(), 1);
                ::setenv("OPENFALCON_GUARDRAIL", openfalcon::guardrailModeName(gMode), 1);
            }

            if (mKind == SubEngineKind::FlutterV1 || mKind == SubEngineKind::NativeGameV1) {
                if (!cand.compatBaseDir.empty()) {
                    ::setenv("OPENFALCON_COMPAT_DIR", cand.compatBaseDir.c_str(), 1);
                }
                ::setenv("OPENFALCON_DIR_APP", workspaceDir.c_str(), 1);
                ::setenv("OPENFALCON_DIR_DATA", dataDir.c_str(), 1);
                ::setenv("OF_SUBENGINE_DATA_DIR", dataDir.c_str(), 1);
                ::setenv("OPENFALCON_DIR_TMP", tmpDirEnv.c_str(), 1);
                ::setenv("OPENFALCON_DIR_SHARED", sharedDirEnv.c_str(), 1);
                ::setenv("OPENFALCON_DESIGN_HEIGHT", designHeightStr.c_str(), 1);
                ::setenv("OPENFALCON_BOARD_ID", profile.boardId.c_str(), 1);
                ::setenv("OPENFALCON_PLATFORM_ID", profile.platformId.c_str(), 1);
                ::setenv("OPENFALCON_DEVICE_MODEL", profile.deviceModel.c_str(), 1);
                ::setenv("OPENFALCON_SHORT_MODEL", profile.shortModel.c_str(), 1);
                if (mKind == SubEngineKind::NativeGameV1) {
                    ::setenv("HOME", dataDir.c_str(), 1);
                    (void)::chdir(workspaceDir.c_str());
                } else {
                    if (!mediaMpvDir.empty()) {
                        ::setenv("OPENFALCON_ADDON_MPV_DIR", mediaMpvDir.c_str(), 1);
                    }
                    if (!mediaMpvAlsaDir.empty()) {
                        ::setenv("ALSA_PLUGIN_DIR", mediaMpvAlsaDir.c_str(), 1);
                    }
                    if (enableOfAudioShm && mAudioShmFd >= 0) {
                        ::setenv("ALSA_CONFIG_PATH", "/tmp/of-flutter-alsa.conf", 1);
                    } else if (::access("/tmp/openfalcon_asound.conf", R_OK) == 0) {
                        ::setenv("ALSA_CONFIG_PATH", "/tmp/openfalcon_asound.conf", 1);
                    }
                }
            } else {
                if (mKind == SubEngineKind::Compat64Glibc) {
                    if (!mediaMpvAlsaDir.empty()) {
                        ::setenv("ALSA_PLUGIN_DIR", mediaMpvAlsaDir.c_str(), 1);
                    }
                    if (enableOfAudioShm && mAudioShmFd >= 0) {
                        ::setenv("ALSA_CONFIG_PATH", "/tmp/of-flutter-alsa.conf", 1);
                    }
                }
                if (!vuePath.empty() && ::access(vuePath.c_str(), R_OK) == 0) {
                    ::setenv("OPENFALCON_VUE_RUNTIME", vuePath.c_str(), 1);
                }
            }

            std::vector<const char *> argv;
            if (!cand.ldLinuxPath.empty()) {
                argv.push_back("ld-linux-aarch64.so.1");
                argv.push_back("--inhibit-cache");
                argv.push_back("--library-path");
                argv.push_back(ldLibPath.c_str());
            }
            argv.push_back(cand.binPath.c_str());
            argv.push_back("--subengine");
            if (!profilePath.empty() && ::access(profilePath.c_str(), R_OK) == 0) {
                argv.push_back("--profile");
                argv.push_back(profilePath.c_str());
            }
            argv.push_back("--socket");
            argv.push_back(mSockPath.c_str());
            argv.push_back("--app");
            argv.push_back(appId.c_str());
            if (mKind == SubEngineKind::FlutterV1 || mKind == SubEngineKind::NativeGameV1) {
                argv.push_back("--app-dir");
                argv.push_back(workspaceDir.c_str());
            }
            argv.push_back("--page");
            argv.push_back(effectivePage.c_str());
            argv.push_back(nullptr);

            const char *execTarget = cand.ldLinuxPath.empty() ? cand.binPath.c_str() : cand.ldLinuxPath.c_str();
            ::execv(execTarget, const_cast<char *const *>(argv.data()));
            _exit(127);
        }

        ::close(sv[1]);
        mPid = pid;
        mIpcFd = sv[0];
        int fl = ::fcntl(mIpcFd, F_GETFL, 0);
        if (fl >= 0) (void)::fcntl(mIpcFd, F_SETFL, fl | O_NONBLOCK);
        mLastRotate180 = initialRotate180;
        if (mAudioShmFd >= 0) {
            openfalcon::HostAudioMixer::instance().registerSubEngineRing(appId, mAudioShmFd);
        }

        mCanvasNodeId = mDom->createNode("canvas");
        if (openfalcon::DomNode *root = mDom->getNode(mCanvasNodeId)) {
            root->style.width = openfalcon::CssLength{openfalcon::UnitType::Px, static_cast<float>(logicalW)};
            root->style.height = openfalcon::CssLength{openfalcon::UnitType::Px, static_cast<float>(logicalH)};
            root->layout.x = 0.0f;
            root->layout.y = 0.0f;
            root->layout.w = static_cast<float>(logicalW);
            root->layout.h = static_cast<float>(logicalH);
            mDom->setActiveRoot(mCanvasNodeId);
        }

        // Wait briefly for the first rendered frame so launch transition renders Frame 0 seamlessly
        const int waitMs = (mKind == SubEngineKind::FlutterV1 || mKind == SubEngineKind::NativeGameV1) ? 3500 : 1500;
        auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(waitMs);
        bool gotFrame = false;
        while (!gotFrame && std::chrono::steady_clock::now() < deadline) {
            struct pollfd pfd{mIpcFd, POLLIN, 0};
            int prc = ::poll(&pfd, 1, 50);
            if (prc > 0) {
                bool dirty = false;
                bool wantNav = false;
                std::string nApp, nPage, toast;
                bool nForce = false;
                pollEvents(dirty, toast, wantNav, nApp, nPage, nForce);
                if (!toast.empty()) outStartupToast = toast;
                if (mLastFrameSeq > 0) gotFrame = true;
                if (mExited) break;
            }
            if (mHdr && __atomic_load_n(&mHdr->bootDone, __ATOMIC_ACQUIRE) != 0 && mLastFrameSeq > 0) {
                gotFrame = true;
            }
        }

        if (mExited && mLastFrameSeq == 0) {
            shutdown();
            return false;
        }
        if (!gotFrame && mHdr && mSlotSurfaces[0]) {
            bindFrameSlot(__atomic_load_n(&mHdr->uiReadySlot, __ATOMIC_ACQUIRE) & 1u);
        }
        return true;
    }

    bool startStockSidecar(const openfalcon::RuntimePlatformProfile &profile,
                           const std::string &modDir,
                           const std::string &exeDir,
                           int logicalW,
                           int logicalH,
                           bool initialRotate180,
                           bool waitFirstFrame) {
        shutdown();
        if (logicalW <= 0 || logicalH <= 0 || ::access("/usr/bin/miniapp", X_OK) != 0) {
            return false;
        }

        auto findExisting = [](std::initializer_list<std::string> cands) -> std::string {
            for (const auto &c : cands) {
                if (!c.empty() && ::access(c.c_str(), R_OK) == 0) return c;
            }
            return {};
        };

        std::string preloadSo = findExisting({
            modDir + "/libof_stock_sidecar.so",
            exeDir + "/../lib/libof_stock_sidecar.so",
            exeDir + "/libof_stock_sidecar.so",
            "/userdisk/openfalcon/current/lib/libof_stock_sidecar.so",
            "/userdisk/openfalcon/lib/libof_stock_sidecar.so",
        });
        if (preloadSo.empty()) {
            std::fprintf(stderr, "[OpenFalcon] libof_stock_sidecar.so not found; cannot start StockFalcon sidecar\n");
            return false;
        }

        std::string ofshmSo = openfalcon::resolveOfShmAlsaPluginSo(modDir, exeDir);
        std::string alsaPlugDir;
        if (!ofshmSo.empty()) {
            size_t sl = ofshmSo.rfind('/');
            alsaPlugDir = (sl != std::string::npos) ? ofshmSo.substr(0, sl) : std::string();
        }

        mKind = SubEngineKind::StockFalcon;
        mDom = nullptr;
        mAppId = "stock-falcon";
        mLogicalW = logicalW;
        mLogicalH = logicalH;

        const size_t stride = static_cast<size_t>(logicalW) * 4ULL;
        const size_t frameBytes = stride * static_cast<size_t>(logicalH);
        mUiShmSize = openfalcon::kOfSubEngineShmPageAlign + frameBytes * 2ULL;

        mUiShmFd = static_cast<int>(::syscall(SYS_memfd_create, "of-stock-ui", MFD_CLOEXEC));
        if (mUiShmFd < 0 || ::ftruncate(mUiShmFd, static_cast<off_t>(mUiShmSize)) != 0) {
            shutdown();
            return false;
        }
        void *uiMap = ::mmap(nullptr, mUiShmSize, PROT_READ | PROT_WRITE, MAP_SHARED, mUiShmFd, 0);
        if (uiMap == MAP_FAILED) {
            shutdown();
            return false;
        }
        mUiShmMap = static_cast<uint8_t *>(uiMap);
        std::memset(mUiShmMap, 0, openfalcon::kOfSubEngineShmPageAlign);

        mHdr = reinterpret_cast<openfalcon::OfSubEngineShmHeader *>(mUiShmMap);
        mHdr->magic = openfalcon::kOfSubEngineShmMagic;
        mHdr->version = openfalcon::kOfSubEngineShmVersion;
        mHdr->width = static_cast<uint32_t>(logicalW);
        mHdr->height = static_cast<uint32_t>(logicalH);
        mHdr->stride = static_cast<uint32_t>(stride);
        mHdr->frameBytes = static_cast<uint32_t>(frameBytes);
        mHdr->uiOffset[0] = openfalcon::kOfSubEngineShmPageAlign;
        mHdr->uiOffset[1] = static_cast<uint32_t>(openfalcon::kOfSubEngineShmPageAlign + frameBytes);
        __atomic_store_n(&mHdr->rotate180, initialRotate180 ? 1u : 0u, __ATOMIC_RELEASE);

        // Pre-fill both slots with opaque black so any early composite shows dark instead of transparent 0
        for (int s = 0; s < 2; ++s) {
            auto *px = reinterpret_cast<uint32_t *>(mUiShmMap + mHdr->uiOffset[s]);
            const size_t cnt = static_cast<size_t>(logicalW) * static_cast<size_t>(logicalH);
            for (size_t i = 0; i < cnt; ++i) px[i] = 0xFF000000u;
            mSlotSurfaces[s] = cairo_image_surface_create_for_data(
                mUiShmMap + mHdr->uiOffset[s],
                CAIRO_FORMAT_ARGB32, logicalW, logicalH, static_cast<int>(stride));
            if (!mSlotSurfaces[s] || cairo_surface_status(mSlotSurfaces[s]) != CAIRO_STATUS_SUCCESS) {
                shutdown();
                return false;
            }
        }

        bool enableOfAudioShm = false;
        if (!alsaPlugDir.empty()) {
            mAudioShmFd = static_cast<int>(::syscall(SYS_memfd_create, "of-stock-audio", MFD_CLOEXEC));
            if (mAudioShmFd >= 0 &&
                ::ftruncate(mAudioShmFd, static_cast<off_t>(sizeof(openfalcon::OfAudioShmRing))) == 0) {
                void *amap = ::mmap(nullptr, sizeof(openfalcon::OfAudioShmRing),
                                    PROT_READ | PROT_WRITE, MAP_SHARED, mAudioShmFd, 0);
                if (amap != MAP_FAILED) {
                    std::memset(amap, 0, sizeof(openfalcon::OfAudioShmRing));
                    auto *ring = static_cast<openfalcon::OfAudioShmRing *>(amap);
                    ring->magic = openfalcon::kOfAudioShmMagic;
                    ring->version = openfalcon::kOfAudioShmVersion;
                    ring->sampleRate = openfalcon::kOfAudioSampleRate;
                    ring->channels = openfalcon::kOfAudioChannels;
                    ring->capacityFrames = openfalcon::kOfAudioRingFrames;
                    ::munmap(amap, sizeof(openfalcon::OfAudioShmRing));
                    std::string mergedPlugDir = "/tmp/of-stock-alsa-plugins";
                    if (openfalcon::buildMergedAlsaPluginDir(mergedPlugDir, "/usr/lib/alsa-lib", ofshmSo)) {
                        alsaPlugDir = mergedPlugDir;
                    }
                    if (FILE *afp = ::fopen("/tmp/of-stock-sidecar-alsa.conf", "w")) {
                        if (::access("/usr/share/alsa/alsa.conf", R_OK) == 0) {
                            std::fprintf(afp, "</usr/share/alsa/alsa.conf>\n");
                        }
                        if (::access("/etc/asound.conf", R_OK) == 0) {
                            std::fprintf(afp, "</etc/asound.conf>\n");
                        }
                        if (::access("/etc/alsa/conf.d/20-bluealsa.conf", R_OK) == 0) {
                            std::fprintf(afp, "</etc/alsa/conf.d/20-bluealsa.conf>\n");
                        }
                        const std::string capPcm =
                            openfalcon::DeviceHalHub::resolveAlsaCapturePcmForProfile(profile);
                        if (!capPcm.empty()) {
                            std::fprintf(afp,
                                         "pcm.ofshm_raw {\n"
                                         "    type ofshm\n"
                                         "}\n"
                                         "pcm.!default {\n"
                                         "    type asym\n"
                                         "    playback.pcm {\n"
                                         "        type plug\n"
                                         "        slave.pcm \"ofshm_raw\"\n"
                                         "    }\n"
                                         "    capture.pcm \"%s\"\n"
                                         "}\n"
                                         "pcm.!speaker {\n"
                                         "    type plug\n"
                                         "    slave.pcm \"ofshm_raw\"\n"
                                         "}\n",
                                         capPcm.c_str());
                        } else {
                            std::fprintf(afp,
                                         "pcm.ofshm_raw {\n"
                                         "    type ofshm\n"
                                         "}\n"
                                         "pcm.!default {\n"
                                         "    type plug\n"
                                         "    slave.pcm \"ofshm_raw\"\n"
                                         "}\n"
                                         "pcm.!speaker {\n"
                                         "    type plug\n"
                                         "    slave.pcm \"ofshm_raw\"\n"
                                         "}\n");
                        }
                        ::fclose(afp);
                        enableOfAudioShm = true;
                    }
                } else {
                    ::close(mAudioShmFd);
                    mAudioShmFd = -1;
                }
            } else if (mAudioShmFd >= 0) {
                ::close(mAudioShmFd);
                mAudioShmFd = -1;
            }
        }

        int sv[2] = {-1, -1};
        if (::socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, sv) != 0) {
            shutdown();
            return false;
        }

        const int surfW = profile.surfaceWidth > 0 ? profile.surfaceWidth : logicalW;
        const int surfH = profile.surfaceHeight > 0 ? profile.surfaceHeight : logicalH;
        const std::string shmFdStr = std::to_string(mUiShmFd);
        const std::string ipcFdStr = std::to_string(sv[1]);
        const std::string audioFdStr = (mAudioShmFd >= 0) ? std::to_string(mAudioShmFd) : std::string("-1");
        const std::string xOffStr = std::to_string(profile.xOffset);
        const std::string yOffStr = std::to_string(profile.yOffset);
        const std::string surfWStr = std::to_string(surfW);
        const std::string surfHStr = std::to_string(surfH);
        std::string ldPreload = preloadSo;
        if (::access("/userdisk/.cache_sys/bin/libyd_bridge.so", R_OK) == 0) {
            ldPreload += ":/userdisk/.cache_sys/bin/libyd_bridge.so";
        }
        const std::string sidecarLogsDir = openfalcon::resolveOpenFalconRootDir() + "/logs";
        std::string logPath = (::access(sidecarLogsDir.c_str(), W_OK) == 0)
                                  ? (sidecarLogsDir + "/stock-sidecar.log")
                                  : ((profile.storage.tempDir.empty() ? std::string("/tmp") : profile.storage.tempDir) +
                                     "/stock-sidecar.log");

        pid_t pid = ::fork();
        if (pid < 0) {
            ::close(sv[0]);
            ::close(sv[1]);
            shutdown();
            return false;
        }
        if (pid == 0) {
            ::setpgid(0, 0);
            setSelfOomScoreAdj(300);
            ::close(sv[0]);
            ::fcntl(mUiShmFd, F_SETFD, 0);
            if (mAudioShmFd >= 0) ::fcntl(mAudioShmFd, F_SETFD, 0);
            ::fcntl(sv[1], F_SETFD, 0);

            if (DIR *fdDir = ::opendir("/proc/self/fd")) {
                int dfd = dirfd(fdDir);
                std::vector<int> toClose;
                struct dirent *ent = nullptr;
                while ((ent = ::readdir(fdDir)) != nullptr) {
                    if (ent->d_name[0] < '0' || ent->d_name[0] > '9') continue;
                    int fd = std::atoi(ent->d_name);
                    if (fd >= 3 && fd != dfd && fd != mUiShmFd && fd != mAudioShmFd && fd != sv[1]) {
                        toClose.push_back(fd);
                    }
                }
                ::closedir(fdDir);
                for (int fd : toClose) ::close(fd);
            }

            int logFd = ::open(logPath.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
            if (logFd >= 0) {
                ::dup2(logFd, STDOUT_FILENO);
                ::dup2(logFd, STDERR_FILENO);
                if (logFd > STDERR_FILENO) ::close(logFd);
            }

            if (::access("/oem/YoudaoDictPen/output", X_OK) == 0) {
                (void)::chdir("/oem/YoudaoDictPen/output");
            }

            ::unsetenv("OPENFALCON_SOCKET");
            ::unsetenv("OPENFALCON_EXTRA_SOCKET");
            ::unsetenv("OPENFALCON_PROFILE");
            ::unsetenv("OPENFALCON_VUE_RUNTIME");
            ::unsetenv("QT_QPA_PLATFORM");

            // Load ONLY genuine stock /usr/lib/libfalcon.so (never modDir), plus extra-libs if deployed
            {
                std::string sidecarLd =
                    "/oem/YoudaoDictPen/output/libs:/etc/miniapp/jsapis:/oem/secondary/etc/miniapp/jsapis:/etc/miniapp/messageknife:/usr/lib:/lib";
                const std::vector<std::string> extraLibsDirs = resolveExtraLibsDirs();
                for (const auto &d : extraLibsDirs) {
                    appendColonPathUnique(sidecarLd, d);
                    const std::string gstExtraDir = d + "/gstreamer-1.0";
                    if (::access(gstExtraDir.c_str(), F_OK) == 0) {
                        appendColonEnvUnique("GST_PLUGIN_PATH_1_0", gstExtraDir);
                        appendColonEnvUnique("GST_PLUGIN_PATH", gstExtraDir);
                    }
                }
                ::setenv("LD_LIBRARY_PATH", sidecarLd.c_str(), 1);
            }
            ::setenv("LD_PRELOAD", ldPreload.c_str(), 1);
            ::setenv("LC_ALL", "zh_CN.utf8", 1);
            ::setenv("OPENFALCON_STOCK_SIDECAR", "1", 1);
            ::setenv("OPENFALCON_SHM_FD", shmFdStr.c_str(), 1);
            ::setenv("OPENFALCON_IPC_FD", ipcFdStr.c_str(), 1);
            if (mAudioShmFd >= 0) {
                ::setenv("OPENFALCON_AUDIO_SHM_FD", audioFdStr.c_str(), 1);
            } else {
                ::unsetenv("OPENFALCON_AUDIO_SHM_FD");
            }
            const std::string allowHomeStr =
                (openfalcon::loadShellModePref(profile) == "stock") ? "1" : "0";
            ::setenv("OPENFALCON_STOCK_ALLOW_HOME", allowHomeStr.c_str(), 1);
            {
                const auto pol = openfalcon::getRuntimeGuardrailPolicy();
                const std::string gmStr = std::to_string(static_cast<int>(pol.globalMode));
                const std::string gfStr = std::to_string(pol.categoryFlags);
                ::setenv("OPENFALCON_GUARDRAIL_MODE", gmStr.c_str(), 1);
                ::setenv("OPENFALCON_GUARDRAIL_FLAGS", gfStr.c_str(), 1);
            }
            ::setenv("OPENFALCON_STOCK_XOFFSET", xOffStr.c_str(), 1);
            ::setenv("OPENFALCON_STOCK_YOFFSET", yOffStr.c_str(), 1);
            ::setenv("OPENFALCON_STOCK_SURFACE_W", surfWStr.c_str(), 1);
            ::setenv("OPENFALCON_STOCK_SURFACE_H", surfHStr.c_str(), 1);
            {
                const std::string rotStr = std::to_string(profile.display.panelRotation);
                const std::string tpDirStr = std::to_string(profile.display.tpDirection);
                const std::string tpXStr = std::to_string(profile.display.tpXOffset);
                const std::string tpYStr = std::to_string(profile.display.tpYOffset);
                ::setenv("OPENFALCON_STOCK_ROTATION", rotStr.c_str(), 1);
                ::setenv("OPENFALCON_STOCK_TP_DIRECTION", tpDirStr.c_str(), 1);
                ::setenv("OPENFALCON_STOCK_TP_XOFFSET", tpXStr.c_str(), 1);
                ::setenv("OPENFALCON_STOCK_TP_YOFFSET", tpYStr.c_str(), 1);
                if (!profile.display.touchDevice.empty()) {
                    ::setenv("OPENFALCON_STOCK_TOUCH_DEV", profile.display.touchDevice.c_str(), 1);
                }
                if (!profile.display.drmDevice.empty()) {
                    ::setenv("OPENFALCON_STOCK_DRM_DEV", profile.display.drmDevice.c_str(), 1);
                }
            }
            if (!profile.stockHomeAppId.empty()) {
                ::setenv("OPENFALCON_STOCK_HOME_ID", profile.stockHomeAppId.c_str(), 1);
            }
            if (!profile.platformId.empty()) {
                ::setenv("OPENFALCON_STOCK_PLATFORM_ID", profile.platformId.c_str(), 1);
            }
            ::setenv("OPENFALCON_WESTON_HANDLES_SPIN",
                     profile.quirks.westonHandlesSpinRotation ? "1" : "0", 1);
            if (!profile.stockTopPanelAppId.empty()) {
                ::setenv("OPENFALCON_STOCK_PANEL_ID", profile.stockTopPanelAppId.c_str(), 1);
            }
            if (!alsaPlugDir.empty()) {
                ::setenv("ALSA_PLUGIN_DIR", alsaPlugDir.c_str(), 1);
            }
            if (enableOfAudioShm && mAudioShmFd >= 0) {
                ::setenv("ALSA_CONFIG_PATH", "/tmp/of-stock-sidecar-alsa.conf", 1);
            } else if (::access("/tmp/openfalcon_asound.conf", R_OK) == 0) {
                ::setenv("ALSA_CONFIG_PATH", "/tmp/openfalcon_asound.conf", 1);
            }

            ::execl("/usr/bin/miniapp", "/usr/bin/miniapp", nullptr);
            _exit(127);
        }

        ::close(sv[1]);
        mPid = pid;
        mIpcFd = sv[0];
        int fl = ::fcntl(mIpcFd, F_GETFL, 0);
        if (fl >= 0) (void)::fcntl(mIpcFd, F_SETFL, fl | O_NONBLOCK);
        mLastRotate180 = initialRotate180;
        if (mAudioShmFd >= 0) {
            openfalcon::HostAudioMixer::instance().registerSubEngineRing("stock-falcon", mAudioShmFd);
        }
        std::fprintf(stderr, "[OpenFalcon] Started persistent StockFalcon sidecar (pid=%d, log=%s)\n",
                     static_cast<int>(mPid), logPath.c_str());

        if (waitFirstFrame) {
            (void)waitFirstFrameReady(2000);
        }
        return checkAlive();
    }

    bool waitFirstFrameReady(int timeoutMs) {
        if (mLastFrameSeq > 0) return true;
        if (mIpcFd < 0 || mExited) return false;
        auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(std::max(50, timeoutMs));
        while (mLastFrameSeq == 0 && !mExited && std::chrono::steady_clock::now() < deadline) {
            struct pollfd pfd{mIpcFd, POLLIN, 0};
            if (::poll(&pfd, 1, 50) > 0) {
                bool dirty = false, wantNav = false, nForce = false;
                std::string nApp, nPage, toast;
                pollEvents(dirty, toast, wantNav, nApp, nPage, nForce);
            }
            if (mHdr && __atomic_load_n(&mHdr->bootDone, __ATOMIC_ACQUIRE) != 0 && mLastFrameSeq > 0) {
                return true;
            }
        }
        return mLastFrameSeq > 0;
    }

    cairo_surface_t *currentSlotSurface() const {
        if (!mHdr) return mSlotSurfaces[0];
        uint32_t slot = __atomic_load_n(&mHdr->uiReadySlot, __ATOMIC_ACQUIRE) & 1u;
        return mSlotSurfaces[slot] ? mSlotSurfaces[slot] : mSlotSurfaces[0];
    }

    bool sendLaunchStockApp(const std::string &appId,
                            const std::string &page,
                            bool allowStockHome,
                            uint32_t policyBits = 0) {
        if (mIpcFd < 0 || mExited || appId.empty()) return false;
        openfalcon::OfSubEngineMsg msg{};
        msg.type = static_cast<uint32_t>(openfalcon::OfSubMsgType::LaunchStockApp);
        msg.param0 = allowStockHome ? 1u : 0u;
        msg.param1 = policyBits;
        std::snprintf(msg.appId, sizeof(msg.appId), "%s", appId.c_str());
        std::snprintf(msg.text, sizeof(msg.text), "%s", page.empty() ? "index" : page.c_str());
        return ::send(mIpcFd, &msg, sizeof(msg), MSG_NOSIGNAL) == static_cast<ssize_t>(sizeof(msg));
    }

    bool sendSetGuardrailPolicy(uint32_t globalMode, uint32_t categoryFlags, const std::string &jsonTable) {
        if (mIpcFd < 0 || mExited) return false;
        openfalcon::OfSubEngineMsg msg{};
        msg.type = static_cast<uint32_t>(openfalcon::OfSubMsgType::SetGuardrailPolicy);
        msg.param0 = globalMode;
        msg.param1 = categoryFlags;
        if (!jsonTable.empty()) {
            std::snprintf(msg.text, sizeof(msg.text), "%s", jsonTable.c_str());
        }
        return ::send(mIpcFd, &msg, sizeof(msg), MSG_NOSIGNAL) == static_cast<ssize_t>(sizeof(msg));
    }

    bool sendCloseStockApp(const std::string &appId, bool force) {
        if (mIpcFd < 0 || mExited || appId.empty()) return false;
        openfalcon::OfSubEngineMsg msg{};
        msg.type = static_cast<uint32_t>(openfalcon::OfSubMsgType::CloseStockApp);
        msg.param0 = force ? 1u : 0u;
        std::snprintf(msg.appId, sizeof(msg.appId), "%s", appId.c_str());
        return ::send(mIpcFd, &msg, sizeof(msg), MSG_NOSIGNAL) == static_cast<ssize_t>(sizeof(msg));
    }

    bool sendSetShellMode(bool allowStockHome) {
        if (mIpcFd < 0 || mExited) return false;
        openfalcon::OfSubEngineMsg msg{};
        msg.type = static_cast<uint32_t>(openfalcon::OfSubMsgType::SetShellMode);
        msg.param0 = allowStockHome ? 1u : 0u;
        return ::send(mIpcFd, &msg, sizeof(msg), MSG_NOSIGNAL) == static_cast<ssize_t>(sizeof(msg));
    }

    void detachDomBeforeDestroy() {
        mDom = nullptr;
        mCanvasNodeId = 0;
    }

    void shutdown() {
        if (mIpcFd >= 0 && !mExited && mPid > 0) {
            openfalcon::OfSubEngineMsg msg{};
            msg.type = static_cast<uint32_t>(openfalcon::OfSubMsgType::Shutdown);
            (void)::send(mIpcFd, &msg, sizeof(msg), MSG_NOSIGNAL);
        }
        if (mPid > 0 && !mExited) {
            ::kill(-mPid, SIGTERM);
            for (int i = 0; i < 12; ++i) {
                int st = 0;
                pid_t r = ::waitpid(mPid, &st, WNOHANG);
                if (r == mPid) {
                    mExited = true;
                    break;
                }
                ::usleep(10000);
            }
            if (!mExited) {
                ::kill(-mPid, SIGKILL);
                int st = 0;
                while (::waitpid(mPid, &st, 0) < 0 && errno == EINTR) {}
                mExited = true;
            }
        } else if (mPid > 0) {
            int st = 0;
            (void)::waitpid(mPid, &st, WNOHANG);
        }
        mPid = -1;

        if (mDom && mCanvasNodeId > 0) {
            if (openfalcon::DomNode *n = mDom->getNode(mCanvasNodeId)) {
                if (n->canvasSurface) {
                    cairo_surface_destroy(n->canvasSurface);
                    n->canvasSurface = nullptr;
                }
            }
        }
        mDom = nullptr;
        mCanvasNodeId = 0;

        for (int i = 0; i < 2; ++i) {
            if (mSlotSurfaces[i]) {
                cairo_surface_destroy(mSlotSurfaces[i]);
                mSlotSurfaces[i] = nullptr;
            }
            mSlotRenderW[i] = 0;
            mSlotRenderH[i] = 0;
            mSlotNearest[i] = false;
        }
        if (mUiShmMap && mUiShmSize > 0) {
            ::munmap(mUiShmMap, mUiShmSize);
            mUiShmMap = nullptr;
            mUiShmSize = 0;
        }
        mHdr = nullptr;
        if (!mAppId.empty()) {
            openfalcon::HostAudioMixer::instance().unregisterSubEngineRing(mAppId);
        }
        if (mIpcFd >= 0) { ::close(mIpcFd); mIpcFd = -1; }
        if (mUiShmFd >= 0) { ::close(mUiShmFd); mUiShmFd = -1; }
        if (mVfbShmFd >= 0) { ::close(mVfbShmFd); mVfbShmFd = -1; }
        if (mAudioShmFd >= 0) { ::close(mAudioShmFd); mAudioShmFd = -1; }
        if (!mSockPath.empty()) {
            ::unlink(mSockPath.c_str());
            mSockPath.clear();
        }
        mHasActiveTextClient = false;
        mImmersiveMode = false;
        mRequestedTouchProfile = 0;
    }

    SubEngineKind kind() const { return mKind; }
    bool immersiveMode() const { return mImmersiveMode; }
    uint32_t requestedTouchProfile() const { return mRequestedTouchProfile; }
    bool hasActiveTextClient() const { return mHasActiveTextClient && !mExited; }
    int ipcFd() const { return mIpcFd; }
    pid_t pid() const { return mPid; }
    const std::string &sockPath() const { return mSockPath; }
    bool hasExited() const { return mExited; }
    bool checkAlive() {
        if (mExited) return false;
        if (mPid > 0) {
            int st = 0;
            pid_t r = ::waitpid(mPid, &st, WNOHANG);
            if (r == mPid) {
                mExited = true;
                mLastExitStatus = st;
            }
        }
        return !mExited;
    }
    bool requestedNavExit() const { return mRequestedNavExit; }
    int lastExitStatus() const { return mLastExitStatus; }
    uint32_t lastFrameSeq() const { return mLastFrameSeq; }

    bool sendTouch(openfalcon::TouchPhase phase, float lx, float ly, int64_t eventTimeMs, uint32_t pointerSlot = 0) {
        if (mIpcFd < 0 || mExited) return false;
        openfalcon::OfSubEngineMsg msg{};
        msg.type = static_cast<uint32_t>(openfalcon::OfSubMsgType::TouchEvent);
        msg.param0 = static_cast<uint32_t>(phase);
        msg.param1 = pointerSlot;
        msg.x = lx;
        msg.y = ly;
        msg.timestampMs = eventTimeMs;
        return ::send(mIpcFd, &msg, sizeof(msg), MSG_NOSIGNAL) == static_cast<ssize_t>(sizeof(msg));
    }

    bool sendKeyEvent(const std::string &keyName, bool down, uint32_t rawCode) {
        if (mIpcFd < 0 || mExited) return false;
        openfalcon::OfSubEngineMsg msg{};
        msg.type = static_cast<uint32_t>(openfalcon::OfSubMsgType::KeyEvent);
        msg.param0 = down ? 1u : 0u;
        msg.param1 = rawCode;
        std::snprintf(msg.appId, sizeof(msg.appId), "%s", keyName.c_str());
        return ::send(mIpcFd, &msg, sizeof(msg), MSG_NOSIGNAL) == static_cast<ssize_t>(sizeof(msg));
    }

    bool sendNavigateBack() {
        if (mIpcFd < 0 || mExited) return false;
        openfalcon::OfSubEngineMsg msg{};
        msg.type = static_cast<uint32_t>(openfalcon::OfSubMsgType::NavigateBack);
        return ::send(mIpcFd, &msg, sizeof(msg), MSG_NOSIGNAL) == static_cast<ssize_t>(sizeof(msg));
    }

    void syncRotate180(bool rotate180) {
        if (rotate180 == mLastRotate180) return;
        sendRotate180(rotate180);
    }

    void sendRotate180(bool rotate180) {
        mLastRotate180 = rotate180;
        if (mIpcFd < 0 || mExited) return;
        openfalcon::OfSubEngineMsg msg{};
        msg.type = static_cast<uint32_t>(openfalcon::OfSubMsgType::SetRotate180);
        msg.param0 = rotate180 ? 1u : 0u;
        (void)::send(mIpcFd, &msg, sizeof(msg), MSG_NOSIGNAL);
    }

    void sendLifecycleShow(bool visible) {
        if (mIpcFd < 0 || mExited) return;
        openfalcon::OfSubEngineMsg msg{};
        msg.type = static_cast<uint32_t>(openfalcon::OfSubMsgType::LifecycleShow);
        msg.param0 = visible ? 1u : 0u;
        (void)::send(mIpcFd, &msg, sizeof(msg), MSG_NOSIGNAL);
    }

    void sendFrameAckIfPending(int64_t nowMs) {
        if (!mFrameAckPending || mIpcFd < 0 || mExited) return;
        mFrameAckPending = false;
        openfalcon::OfSubEngineMsg msg{};
        msg.type = static_cast<uint32_t>(openfalcon::OfSubMsgType::FrameAck);
        msg.param0 = mLastFrameSeq;
        msg.timestampMs = nowMs;
        (void)::send(mIpcFd, &msg, sizeof(msg), MSG_NOSIGNAL);
    }

    void sendImeResult(const std::string &uuid, const std::string &text, bool confirmed) {
        if (mIpcFd < 0 || mExited) return;
        openfalcon::OfSubEngineMsg msg{};
        msg.type = static_cast<uint32_t>(openfalcon::OfSubMsgType::ImeResult);
        msg.param0 = confirmed ? 1u : 0u;
        std::snprintf(msg.appId, sizeof(msg.appId), "%s", uuid.c_str());
        std::snprintf(msg.text, sizeof(msg.text), "%s", text.c_str());
        (void)::send(mIpcFd, &msg, sizeof(msg), MSG_NOSIGNAL);
    }

    void sendChannelRpcResp(uint32_t reqId, bool ok, const std::string &payloadJson) {
        if (mIpcFd < 0 || mExited) return;
        openfalcon::OfSubEngineMsg msg{};
        msg.type = static_cast<uint32_t>(openfalcon::OfSubMsgType::ChannelRpcResp);
        msg.param0 = reqId;
        msg.param1 = ok ? 1u : 0u;
        std::snprintf(msg.text, sizeof(msg.text), "%s", payloadJson.c_str());
        (void)::send(mIpcFd, &msg, sizeof(msg), MSG_NOSIGNAL);
    }

    void sendAidEvent(const std::string &evType, const std::string &rawJson) {
        if (mIpcFd < 0 || mExited) return;
        openfalcon::OfSubEngineMsg msg{};
        msg.type = static_cast<uint32_t>(openfalcon::OfSubMsgType::AidEvent);
        std::snprintf(msg.appId, sizeof(msg.appId), "%s", evType.c_str());
        std::snprintf(msg.text, sizeof(msg.text), "%s", rawJson.c_str());
        (void)::send(mIpcFd, &msg, sizeof(msg), MSG_NOSIGNAL);
    }

    void sendSetImeCapture(bool active) {
        if (mIpcFd < 0 || mExited) return;
        openfalcon::OfSubEngineMsg msg{};
        msg.type = static_cast<uint32_t>(openfalcon::OfSubMsgType::SetImeCapture);
        msg.param0 = active ? 1u : 0u;
        (void)::send(mIpcFd, &msg, sizeof(msg), MSG_NOSIGNAL);
    }

    void sendVoiceControl(uint32_t action, const std::string &text = "") {
        if (mIpcFd < 0 || mExited) return;
        openfalcon::OfSubEngineMsg msg{};
        msg.type = static_cast<uint32_t>(openfalcon::OfSubMsgType::VoiceControl);
        msg.param0 = action;
        if (!text.empty()) {
            std::snprintf(msg.text, sizeof(msg.text), "%s", text.c_str());
        }
        (void)::send(mIpcFd, &msg, sizeof(msg), MSG_NOSIGNAL);
    }

    void sendSetAudioRoute(uint32_t stockType, const std::string &btMac, const std::string &devName) {
        if (mIpcFd < 0 || mExited) return;
        openfalcon::OfSubEngineMsg msg{};
        msg.type = static_cast<uint32_t>(openfalcon::OfSubMsgType::SetAudioRoute);
        msg.param0 = stockType;
        if (!btMac.empty()) {
            std::snprintf(msg.appId, sizeof(msg.appId), "%s", btMac.c_str());
        }
        if (!devName.empty()) {
            std::snprintf(msg.text, sizeof(msg.text), "%s", devName.c_str());
        }
        (void)::send(mIpcFd, &msg, sizeof(msg), MSG_NOSIGNAL);
    }

    std::vector<std::pair<std::string, std::string>> takePendingAidEvents() {
        std::vector<std::pair<std::string, std::string>> out;
        out.swap(mPendingAidEvents);
        return out;
    }

    std::vector<ImeOpenReq> takePendingImeOpens() {
        std::vector<ImeOpenReq> out;
        out.swap(mPendingImeOpens);
        return out;
    }

    std::vector<ImeCloseReq> takePendingImeCloses() {
        std::vector<ImeCloseReq> out;
        out.swap(mPendingImeCloses);
        return out;
    }

    std::vector<ChannelRpcReqItem> takePendingRpcs() {
        std::vector<ChannelRpcReqItem> out;
        out.swap(mPendingRpcs);
        return out;
    }

    void pollEvents(bool &outDirty,
                    std::string &outToast,
                    bool &outNavRequested,
                    std::string &outNavAppId,
                    std::string &outNavPage,
                    bool &outNavForceClose) {
        if (mIpcFd < 0) return;
        for (;;) {
            openfalcon::OfSubEngineMsg msg{};
            ssize_t n = ::recv(mIpcFd, &msg, sizeof(msg), MSG_DONTWAIT);
            if (n <= 0) {
                if (n == 0) {
                    mExited = true;
                } else if (errno == EINTR) {
                    continue;
                }
                break;
            }
            if (static_cast<size_t>(n) < sizeof(openfalcon::OfSubEngineMsg)) continue;
            switch (static_cast<openfalcon::OfSubMsgType>(msg.type)) {
                case openfalcon::OfSubMsgType::FramePresented:
                    mLastFrameSeq = msg.param0;
                    mFrameAckPending = true;
                    bindFrameSlot(msg.param1, msg.reserved, msg.x >= 0.5f);
                    outDirty = true;
                    break;
                case openfalcon::OfSubMsgType::ToastRequest:
                    outToast = std::string(msg.text, strnlen(msg.text, sizeof(msg.text)));
                    break;
                case openfalcon::OfSubMsgType::NavRequest:
                    outNavRequested = true;
                    outNavForceClose = (msg.param0 != 0);
                    outNavAppId = std::string(msg.appId, strnlen(msg.appId, sizeof(msg.appId)));
                    outNavPage = std::string(msg.text, strnlen(msg.text, sizeof(msg.text)));
                    mRequestedNavExit = (outNavForceClose || outNavAppId.empty());
                    break;
                case openfalcon::OfSubMsgType::ImeOpenRequest: {
                    std::string payload(msg.text, strnlen(msg.text, sizeof(msg.text)));
                    ImeOpenReq req;
                    req.uuid = std::string(msg.appId, strnlen(msg.appId, sizeof(msg.appId)));
                    req.text = jsonExtractFieldStr(payload, "text");
                    req.placeholder = jsonExtractFieldStr(payload, "placeholder");
                    req.maxLen = std::max(1, static_cast<int>(msg.param0));
                    req.initialPage = static_cast<int>(msg.param1);
                    mHasActiveTextClient = true;
                    mPendingImeOpens.push_back(std::move(req));
                    break;
                }
                case openfalcon::OfSubMsgType::ImeCloseRequest: {
                    ImeCloseReq req;
                    req.uuid = std::string(msg.appId, strnlen(msg.appId, sizeof(msg.appId)));
                    req.invokeCancel = (msg.param0 != 0);
                    if (req.invokeCancel) {
                        mHasActiveTextClient = false;
                    }
                    mPendingImeCloses.push_back(std::move(req));
                    break;
                }
                case openfalcon::OfSubMsgType::ChannelRpcReq: {
                    ChannelRpcReqItem item;
                    item.reqId = msg.param0;
                    item.method = std::string(msg.appId, strnlen(msg.appId, sizeof(msg.appId)));
                    item.argsJson = std::string(msg.text, strnlen(msg.text, sizeof(msg.text)));
                    mPendingRpcs.push_back(std::move(item));
                    break;
                }
                case openfalcon::OfSubMsgType::AidEvent: {
                    std::string evType(msg.appId, strnlen(msg.appId, sizeof(msg.appId)));
                    std::string rawJson(msg.text, strnlen(msg.text, sizeof(msg.text)));
                    mPendingAidEvents.emplace_back(std::move(evType), std::move(rawJson));
                    break;
                }
                case openfalcon::OfSubMsgType::GuardrailEvent: {
                    std::string evApp(msg.appId, strnlen(msg.appId, sizeof(msg.appId)));
                    std::string raw(msg.text, strnlen(msg.text, sizeof(msg.text)));
                    size_t p1 = raw.find('|');
                    size_t p2 = (p1 != std::string::npos) ? raw.find('|', p1 + 1) : std::string::npos;
                    size_t p3 = (p2 != std::string::npos) ? raw.find('|', p2 + 1) : std::string::npos;
                    std::string cat = (p1 != std::string::npos) ? raw.substr(0, p1) : std::string("sidecar");
                    std::string api = (p1 != std::string::npos && p2 != std::string::npos)
                                          ? raw.substr(p1 + 1, p2 - p1 - 1)
                                          : std::string("libc");
                    std::string target = (p2 != std::string::npos && p3 != std::string::npos)
                                             ? raw.substr(p2 + 1, p3 - p2 - 1)
                                             : std::string("");
                    std::string reason = (p3 != std::string::npos) ? raw.substr(p3 + 1) : raw;
                    const char *act = (msg.param0 == 0u) ? "blocked"
                                    : (msg.param0 == 1u) ? "sanitized"
                                                         : "warned";
                    openfalcon::recordGuardrailEvent(evApp, cat, api, act, target, reason, "stock");
                    break;
                }
                case openfalcon::OfSubMsgType::SetImmersiveMode: {
                    mImmersiveMode = (msg.param0 != 0);
                    if (mDom) mDom->setImmersiveMode(mImmersiveMode);
                    break;
                }
                case openfalcon::OfSubMsgType::SetTouchProfile: {
                    mRequestedTouchProfile = msg.param0;
                    break;
                }
                default:
                    break;
            }
            if (outNavRequested) break;
        }
        if (mPid > 0 && !mExited) {
            int st = 0;
            pid_t r = ::waitpid(mPid, &st, WNOHANG);
            if (r == mPid) {
                mExited = true;
                mLastExitStatus = st;
            }
        }
    }

private:
    void bindFrameSlot(uint32_t slot, uint32_t packedRenderSize = 0, bool nearest = false) {
        if (!mDom || mCanvasNodeId <= 0 || !mHdr || !mUiShmMap) return;
        const uint32_t idx = slot & 1u;
        int rw = mLogicalW;
        int rh = mLogicalH;
        if (packedRenderSize != 0) {
            const int cw = static_cast<int>((packedRenderSize >> 16) & 0xFFFFu);
            const int ch = static_cast<int>(packedRenderSize & 0xFFFFu);
            if (cw >= 16 && cw <= mLogicalW && ch >= 16 && ch <= mLogicalH) {
                rw = cw;
                rh = ch;
            }
        }
        const int rStride = rw * 4;
        if (static_cast<size_t>(rStride) * static_cast<size_t>(rh) > mHdr->frameBytes) {
            rw = mLogicalW;
            rh = mLogicalH;
        }
        if (!mSlotSurfaces[idx] || mSlotRenderW[idx] != rw || mSlotRenderH[idx] != rh) {
            if (mSlotSurfaces[idx]) {
                cairo_surface_destroy(mSlotSurfaces[idx]);
                mSlotSurfaces[idx] = nullptr;
            }
            mSlotSurfaces[idx] = cairo_image_surface_create_for_data(
                mUiShmMap + mHdr->uiOffset[idx],
                CAIRO_FORMAT_ARGB32, rw, rh, rw * 4);
            mSlotRenderW[idx] = rw;
            mSlotRenderH[idx] = rh;
        }
        mSlotNearest[idx] = nearest;
        openfalcon::DomNode *node = mDom->getNode(mCanvasNodeId);
        cairo_surface_t *surf = mSlotSurfaces[idx];
        if (!node || !surf || cairo_surface_status(surf) != CAIRO_STATUS_SUCCESS) return;
        if (packedRenderSize != 0 && nearest && (rw != mLogicalW || rh != mLogicalH)) {
            node->attrs["imageRendering"] = "pixelated";
        } else {
            node->attrs.erase("imageRendering");
        }
        cairo_surface_t *old = node->canvasSurface;
        node->canvasSurface = cairo_surface_reference(surf);
        ++node->canvasGen;
        if (old) cairo_surface_destroy(old);
    }

    SubEngineKind mKind = SubEngineKind::None;
    pid_t mPid = -1;
    int mUiShmFd = -1;
    int mVfbShmFd = -1;
    int mAudioShmFd = -1;
    int mIpcFd = -1;
    uint8_t *mUiShmMap = nullptr;
    size_t mUiShmSize = 0;
    openfalcon::OfSubEngineShmHeader *mHdr = nullptr;
    cairo_surface_t *mSlotSurfaces[2] = {nullptr, nullptr};
    int mSlotRenderW[2] = {0, 0};
    int mSlotRenderH[2] = {0, 0};
    bool mSlotNearest[2] = {false, false};
    openfalcon::DomBridge *mDom = nullptr;
    int mCanvasNodeId = 0;
    int mLogicalW = 0;
    int mLogicalH = 0;
    std::string mSockPath;
    std::string mAppId;
    bool mLastRotate180 = false;
    bool mExited = false;
    bool mHasActiveTextClient = false;
    bool mRequestedNavExit = false;
    bool mFrameAckPending = false;
    bool mImmersiveMode = false;
    uint32_t mRequestedTouchProfile = 0;
    int mLastExitStatus = 0;
    uint32_t mLastFrameSeq = 0;
    std::vector<ImeOpenReq> mPendingImeOpens;
    std::vector<ImeCloseReq> mPendingImeCloses;
    std::vector<ChannelRpcReqItem> mPendingRpcs;
    std::vector<std::pair<std::string, std::string>> mPendingAidEvents;
};
#endif

class RuntimeHost {
public:
    bool init(bool stripMode,
              const std::string &sockPath,
              const std::string &profilePath = "",
              int stripOverride = -1,
              const std::string &initialAppOverride = "",
              const std::string &initialPageOverride = "index",
              bool isSubEngine = false) {
        mIsSubEngine = isSubEngine;
#if defined(OF_DISPLAY_SHM_PROXY)
        mIsSubEngine = true;
#endif
        if (mIsSubEngine) {
            openfalcon::vhalSetSubEngineMode(true);
        }
        mActiveProfilePath = profilePath;
        if (mActiveProfilePath.empty() && ::access("/userdisk/openfalcon/current/device_profile.json", R_OK) == 0) {
            mActiveProfilePath = "/userdisk/openfalcon/current/device_profile.json";
        }
        openfalcon::initCompatAuditFromEnv();
        openfalcon::initGuardrailFromEnv();
        mMainThread = pthread_self();
        openfalcon::setGuardrailToastCallback([this](const std::string &msg) {
            if (pthread_equal(pthread_self(), mMainThread)) {
                mWindow.showToast(msg, 2600);
            } else {
                postMainCallback([this, msg]() { mWindow.showToast(msg, 2600); });
            }
        });
        if (!mIsSubEngine) {
            (void)openfalcon::reapStrayInputGrabs("startup");
        }
        JQuick::initJsapiTraceFromEnv();
        mProfile = openfalcon::detectPlatformProfile(stripMode, profilePath, stripOverride);
        if (mIsSubEngine) {
            mHomeAppId = "__host_home__";
            mProfile.defaultHomeAppId = "__host_home__";
            mProfile.quirks.useStockJsapiExport = false;
            mProfile.quirks.enableStockEdgeGestures = false;
            mProfile.bootServices.clear();
            mProfile.topPanelAppId.clear();
            mProfile.protectedResidentAppIds.clear();
            mProfile.memory.maxIdleBackgroundApps = 0;
            openfalcon::setActiveDeviceProfile(mProfile);
        } else {
            mHomeAppId = (initialAppOverride == "openpen-home") ? std::string("openpen-home")
                                                                : mProfile.defaultHomeAppId;
        }
        mPkgMgr.setReadOnlyStockMode(mIsSubEngine ? true : mProfile.quirks.readOnlyStockFs);
        {
            std::lock_guard<std::mutex> lk(mControlMutex);
            mPinnedKeepAliveApps = openfalcon::loadShellPrefs(mProfile).pinnedApps;
        }
        mTouchModePref = openfalcon::parseTouchModePref(openfalcon::loadTouchModePref(mProfile).c_str(),
                                                        openfalcon::TouchModePref::Auto);

        std::string resolvedSockPath = sockPath;
        if (!mIsSubEngine && !mProfile.storage.tempDir.empty() && mProfile.storage.tempDir != "/tmp") {
            std::string cur;
            for (size_t pos = 0; pos < mProfile.storage.tempDir.size();) {
                size_t sl = mProfile.storage.tempDir.find('/', pos + 1);
                if (sl == std::string::npos) {
                    cur = mProfile.storage.tempDir;
                    mkdir(cur.c_str(), 0755);
                    break;
                }
                cur = mProfile.storage.tempDir.substr(0, sl);
                if (!cur.empty()) mkdir(cur.c_str(), 0755);
                pos = sl;
            }
            if (resolvedSockPath == "/var/run/miniapp-dbg.socket") {
                std::string dir = mProfile.storage.tempDir;
                while (dir.size() > 1 && dir.back() == '/') dir.pop_back();
                resolvedSockPath = dir + "/miniapp-dbg.socket";
            }
        }

        mExeDir = executableDir();
        mModDir = runtimeModuleDir();
        std::vector<std::string> vueCandidates;
        if (const char *envVue = std::getenv("OPENFALCON_VUE_RUNTIME")) {
            if (envVue[0]) vueCandidates.emplace_back(envVue);
        }
        vueCandidates.insert(vueCandidates.end(), {
            mModDir + "/vue.runtime.common.prod.js",
            mModDir + "/../vue.runtime.common.prod.js",
            "/userdisk/openfalcon/current/vue.runtime.common.prod.js",
            "/userdisk/openfalcon/vue.runtime.common.prod.js",
            "/usr/share/openfalcon/vue.runtime.common.prod.js",
            "/etc/miniapp/resources/vue.runtime.common.prod.js",
            mExeDir + "/../third_party/vue2/vue.runtime.common.prod.js",
            mExeDir + "/../../third_party/vue2/vue.runtime.common.prod.js",
            "./third_party/vue2/vue.runtime.common.prod.js"
        });
        std::string vuePath = findFirstExisting(vueCandidates);
        if (vuePath.empty()) {
            fprintf(stderr, "[OpenFalcon] Cannot find vue.runtime.common.prod.js\n");
            return false;
        }
        mVueRuntimeJs = readTextFile(vuePath);

        mHomeAppDir = resolveBuiltinAppDir("openpen-home");
        if (mHomeAppId == "openpen-home" && mHomeAppDir.empty()) {
            if (!mProfile.stockHomeAppId.empty()) {
                fprintf(stderr, "[OpenFalcon] Built-in openpen-home missing; falling back to stock home %s\n",
                        mProfile.stockHomeAppId.c_str());
                mHomeAppId = mProfile.stockHomeAppId;
                mProfile.defaultHomeAppId = mProfile.stockHomeAppId;
            } else {
                fprintf(stderr, "[OpenFalcon] Cannot find built-in apps/openpen-home\n");
                return false;
            }
        }
        if (mProfile.topPanelAppId == "openfalcon-sysui" && resolveBuiltinAppDir("openfalcon-sysui").empty()) {
            mProfile.topPanelAppId = mProfile.stockTopPanelAppId;
            openfalcon::setActiveDeviceProfile(mProfile);
        }

        if (!mWindow.init(mProfile.stripMode, mProfile.screenWidth, mProfile.screenHeight,
                          mProfile.yOffset, !mIsSubEngine && !mProfile.quirks.readOnlyStockFs)) {
            return false;
        }
        openfalcon::setActiveWindowRotated180(mWindow.isRotated180());

#if defined(OF_DISPLAY_SHM_PROXY)
        if (auto *shm = mWindow.shmProxyBackend()) {
            shm->setBackCallback([this]() {
                requestHardwareBackFromPlugin();
            });
            shm->setRotateCallback([](bool rot180) {
                openfalcon::setActiveWindowRotated180(rot180);
            });
            shm->setLifecycleShowCallback([this](bool vis) {
                if (auto *s = mWindow.shmProxyBackend()) {
                    s->setVisible(vis);
                }
                if (mSession && mSession->domBridge) {
                    mSession->domBridge->setForeground(vis);
                    mSession->domBridge->dispatchLifecycleAppShow(vis);
                }
                if (!mCurrentAppId.empty()) {
                    JQuick::notifyAppLifecycle(vis ? JQuick::LifecycleOnShow : JQuick::LifecycleOnHide, mCurrentAppId);
                }
                if (vis) mWindow.markDirty();
            });
            shm->setShutdownCallback([this]() {
                g_quitSignal = 1;
                wakeMainLooper();
            });
        }
#endif

        mBackend = openfalcon::createPlatformBackend(mProfile);

        mWindow.setTouchCallback([this](openfalcon::TouchPhase phase, float lx, float ly, int64_t eventTimeMs, uint32_t pointerSlot) {
            if (pointerSlot == 0 && phase == openfalcon::TouchPhase::Down) {
                mAutoIntentChainDepth = 0;
            }
            if (mBackend && mBackend->isScreenOff()) {
                cancelActiveSubEngineTouches(eventTimeMs);
                if (mPanelSlide.active) {
                    cancelPanelSlide();
                }
                return;
            }
            if (pointerSlot == 0 && phase == openfalcon::TouchPhase::Down && mPanelSlide.active && mPanelSlide.settling) {
                commitPanelSlideFinish();
            }
            if (pointerSlot == 0) {
                openfalcon::vhalNotifyLogicalTouch(static_cast<int>(phase),
                                                 static_cast<int>(std::lround(lx)),
                                                 static_cast<int>(std::lround(ly)),
                                                 mWindow.logicalWidth(),
                                                 mWindow.logicalHeight());
            }
            auto *dom = activeDom();
            const bool stockSidecarActive = (mSession && mSession->isStockSidecarProxy);
            bool immersiveActive = (dom && dom->isImmersiveMode());
#if !defined(OF_DISPLAY_SHM_PROXY)
            if (mSession && mSession->subEngine && mSession->subEngine->immersiveMode()) {
                immersiveActive = true;
            }
#endif
            if (pointerSlot == 0 && mBackend &&
                mBackend->onTouchIntercept(phase, lx, ly, eventTimeMs,
                                           mCurrentAppId, mHomeAppId, dom,
                                           /*allowLeftSwipeBack=*/!stockSidecarActive,
                                           immersiveActive)) {
                cancelActiveSubEngineTouches(eventTimeMs);
#if !defined(OF_DISPLAY_SHM_PROXY)
                if (stockSidecarActive && mStockSidecar && mStockSidecarForwardedDown) {
                    mStockSidecar->sendTouch(openfalcon::TouchPhase::Cancel, lx, ly, eventTimeMs);
                }
                mStockSidecarTouchHold = false;
                mStockSidecarForwardedDown = false;
#endif
                return;
            }
#if !defined(OF_DISPLAY_SHM_PROXY)
            if (stockSidecarActive && mStockSidecar) {
                if (pointerSlot > 0) return;
                const bool trackingPanel = (mBackend && mBackend->isTrackingPanelGesture());
                if (phase == openfalcon::TouchPhase::Down) {
                    if (trackingPanel) {
                        mStockSidecarTouchHold = true;
                        mStockSidecarHoldDownLx = lx;
                        mStockSidecarHoldDownLy = ly;
                        mStockSidecarHoldDownMs = eventTimeMs;
                        mStockSidecarForwardedDown = false;
                        return;
                    }
                    mStockSidecarTouchHold = false;
                    mStockSidecarForwardedDown = true;
                    mStockSidecar->sendTouch(phase, lx, ly, eventTimeMs);
                    return;
                }
                if (mStockSidecarTouchHold) {
                    if (phase == openfalcon::TouchPhase::Move) {
                        if (trackingPanel) {
                            return;
                        }
                        mStockSidecarTouchHold = false;
                        mStockSidecarForwardedDown = true;
                        mStockSidecar->sendTouch(openfalcon::TouchPhase::Down,
                                                 mStockSidecarHoldDownLx,
                                                 mStockSidecarHoldDownLy,
                                                 mStockSidecarHoldDownMs);
                        mStockSidecar->sendTouch(phase, lx, ly, eventTimeMs);
                        return;
                    }
                    if (phase == openfalcon::TouchPhase::Up) {
                        mStockSidecarTouchHold = false;
                        mStockSidecarForwardedDown = false;
                        mStockSidecar->sendTouch(openfalcon::TouchPhase::Down,
                                                 mStockSidecarHoldDownLx,
                                                 mStockSidecarHoldDownLy,
                                                 mStockSidecarHoldDownMs);
                        mStockSidecar->sendTouch(openfalcon::TouchPhase::Up, lx, ly, eventTimeMs);
                        return;
                    }
                    mStockSidecarTouchHold = false;
                    mStockSidecarForwardedDown = false;
                    return;
                }
                if (phase == openfalcon::TouchPhase::Up || phase == openfalcon::TouchPhase::Cancel) {
                    mStockSidecarForwardedDown = false;
                }
                mStockSidecar->sendTouch(phase, lx, ly, eventTimeMs);
                return;
            }
            mStockSidecarTouchHold = false;
            mStockSidecarForwardedDown = false;
            if (mSession && mSession->subEngine) {
                mSubTouchPipe.setViewport(mWindow.logicalWidth(), mWindow.logicalHeight());
                mSubTouchPipe.setProfile(resolveEffectiveTouchProfile());
                mSubTouchPipe.process(phase, lx, ly, eventTimeMs, pointerSlot,
                    [this](openfalcon::TouchPhase ph, float fx, float fy, int64_t ts, uint32_t slot) {
                        if (mSession && mSession->subEngine) {
                            mSession->subEngine->sendTouch(ph, fx, fy, ts, slot);
                        }
                    });
                return;
            }
#endif
            if (dom) {
                dom->setTouchModePref(mTouchModePref);
                dom->onTouch(phase, lx, ly, eventTimeMs, pointerSlot);
            }
        });

        mWindow.setAsyncWakeCallback([this]() {
            mWindow.markDirty();
            wakeMainLooper();
        });

        // Ensure main thread has a valid Looper before any native JSAPI plugin or IPC thread initializes
        mMainThreadId = jquick_thread_get_current();
        g_breadcrumbMainTid.store(mMainThreadId, std::memory_order_release);
        JQuick::Looper::prepareMainLooper();
        mBootstrapLooper = JQuick::Looper::myLooper();
        {
            JQuick::sp<JQuick::Looper> oldActiveLooper;
            {
                std::lock_guard<std::mutex> lk(mControlMutex);
                oldActiveLooper = std::move(mActiveLooper);
                mActiveLooper = mBootstrapLooper;
                mAcceptingControlTasks = true;
            }
        }

        if (!mControlServer.start(resolvedSockPath, [this](const std::string &m, const std::string &p, const std::string &b) {
                return handleControlCommand(m, p, b);
            })) {
            fprintf(stderr, "[OpenFalcon] Warning: could not bind debug socket %s\n", resolvedSockPath.c_str());
        }
        if (!mIsSubEngine) {
            if (const char *extraSock = getenv("OPENFALCON_EXTRA_SOCKET")) {
                if (extraSock[0] && resolvedSockPath != extraSock) {
                    if (!mExtraControlServer.start(extraSock, [this](const std::string &m, const std::string &p, const std::string &b) {
                            return handleControlCommand(m, p, b);
                        })) {
                        fprintf(stderr, "[OpenFalcon] Warning: could not bind extra debug socket %s\n", extraSock);
                    }
                }
            }
        }

        if ((mProfile.quirks.resolveHomeAliasFromRegistry && (mHomeAppId.empty() || mHomeAppId == "HOME")) ||
            mHomeAppId.empty() || !mProfile.quirks.readOnlyStockFs ||
            !mPkgMgr.registryFilePath().empty()) {
            // Bootstrap temporary parser runtime to initialize, normalize & warm package registry cache once
            JSRuntime *tmpRt = JS_NewRuntime();
            JSContext *tmpCtx = JS_NewContext(tmpRt);
            mPkgMgr.ensureDirectoriesAndRegistry(tmpCtx);
            refreshAppLookupCaches(tmpCtx);
            if (mProfile.quirks.resolveHomeAliasFromRegistry) {
                std::string resolvedHome = mPkgMgr.resolveAppIdAlias(tmpCtx, "HOME");
                if (!resolvedHome.empty() && resolvedHome != "HOME") {
                    if (mProfile.stockHomeAppId.empty()) {
                        mProfile.stockHomeAppId = resolvedHome;
                        openfalcon::setActiveDeviceProfile(mProfile);
                    }
                    if (openfalcon::loadShellModePref(mProfile) == "stock") {
                        std::lock_guard<std::mutex> lk(mControlMutex);
                        mHomeAppId = resolvedHome;
                    }
                }
            }
            JS_FreeContext(tmpCtx);
            JS_FreeRuntime(tmpRt);
        } else {
            mPkgMgr.ensureDirectoriesAndRegistry(nullptr);
            refreshAppLookupCaches(nullptr);
        }
        if (!mIsSubEngine) {
            validateAndSyncShellPrefs(/*toastOnFallback=*/false);
            if (!initialAppOverride.empty()) {
                // Keep explicit --app override for startup if requested, while profile remains synced.
            }
        }

        g_activeHost = this;
        JQuick::registerGetAppDataDirFunc([](const std::string &appid) -> std::string {
            if (appid.empty()) return {};
            if (g_activeHost) {
                return g_activeHost->resolveAppDataDir(appid);
            }
            return openfalcon::resolveAppDataDirectory(appid);
        });
        JQuick::registerExchangeAppidFunc([](const std::string &appid) -> std::string {
            if (!g_activeHost || appid.empty()) return appid;
            return g_activeHost->resolveAppAlias(appid);
        });
        auto onJQuickStartApp = [](const std::string &appid, const std::string &page,
                                   const std::map<std::string, std::string> &params) {
            if (!g_activeHost || appid.empty()) return;
            std::string resolvedId = g_activeHost->resolveAppAlias(appid);
            if (!g_activeHost->mProfile.stockHomeAppId.empty() &&
                resolvedId == g_activeHost->mProfile.stockHomeAppId &&
                (page.empty() || page == "index") && params.empty()) {
                resolvedId = g_activeHost->currentHomeAppId();
            }
            std::string targetPage = page.empty() ? "index" : page;
            if (!params.empty()) {
                bool first = (targetPage.find('?') == std::string::npos);
                for (const auto &kv : params) {
                    targetPage.push_back(first ? '?' : '&');
                    first = false;
                    targetPage += urlEncodeComponent(kv.first) + "=" + urlEncodeComponent(kv.second);
                }
            }
            g_activeHost->requestLaunchFromPlugin(resolvedId, targetPage);
        };
        JQuick::registerStartAppFunc(onJQuickStartApp);
        JQuick::registerStartAppServiceFunc([](const std::string &appid, const std::string &page,
                                               const std::map<std::string, std::string> & /*params*/) {
            if (!g_activeHost || appid.empty()) return;
            std::string resolvedId = g_activeHost->resolveAppAlias(appid);
            std::string svcName = page.empty() ? "index" : page;
            size_t sl = svcName.rfind('/');
            if (sl != std::string::npos) svcName = svcName.substr(sl + 1);
            size_t q = svcName.find('?');
            if (q != std::string::npos) svcName = svcName.substr(0, q);
            if (!resolvedId.empty() && !svcName.empty()) {
                g_activeHost->enqueueStartService("falcon://" + resolvedId + "/" + svcName);
            }
        });
        JQuick::registerCloseAppFunc([](const std::string &appid, bool force) {
            if (!g_activeHost || appid.empty()) return;
            g_activeHost->requestCloseFromPlugin(appid, force);
        });
        falcon::setPostMessageFunction([](void (*cb)(void *, int, char **), void *opaque,
                                            int argc, char **argv) -> bool {
            return g_activeHost && g_activeHost->enqueueHostJsMessage(cb, opaque, argc, argv);
        });
        mNormalizedBootServices.clear();
        for (const auto &bs : mProfile.bootServices) {
            if (!bs.empty()) {
                mNormalizedBootServices.insert(bs);
                std::string norm = normalizeServiceUrl(bs);
                if (!norm.empty()) mNormalizedBootServices.insert(norm);
            }
        }
        JQuick::addCustomEnvChangeListener(&RuntimeHost::onNativeCustomEnvChanged);

        openfalcon::PlatformHostCallbacks hostCbs;
        hostCbs.goHome = [this]() {
            {
                std::lock_guard<std::mutex> lk(mControlMutex);
                mPendingLaunchApp = mHomeAppId;
                mPendingLaunchPage = "index";
                mPendingForceCloseCurrent = false;
            }
            wakeMainLooper();
        };
        hostCbs.navigateBack = [this]() { requestHardwareBackFromPlugin(); };
        hostCbs.launchApp = [this](const std::string &appid, const std::string &page) {
            requestLaunchFromPlugin(appid, page);
        };
        hostCbs.wakeMainLooper = [this]() { wakeMainLooper(); };
        hostCbs.enqueueAidEvent = [this](const std::string &evType, const std::string &rawJson) {
            {
                std::lock_guard<std::mutex> lk(mControlMutex);
                mPendingAidEvents.emplace_back(evType, rawJson);
            }
            wakeMainLooper();
        };
        hostCbs.onSystemJsapisUpdated = [this](const std::map<std::string, JQuickCModuleLoaderFn> &loaders) {
            if (mSession && mSession->domBridge) {
                mSession->domBridge->mergeCModuleLoaders(loaders);
            }
            for (const auto &bg : mBackgroundSessions) {
                if (bg && bg->domBridge) {
                    bg->domBridge->mergeCModuleLoaders(loaders);
                }
            }
        };
        hostCbs.onFontsReloaded = [this]() {
            openfalcon::clearLayoutFontCaches();
            if (mSession && mSession->domBridge) {
                mSession->domBridge->invalidateAllLayouts();
            }
            for (const auto &bg : mBackgroundSessions) {
                if (bg && bg->domBridge) {
                    bg->domBridge->invalidateAllLayouts();
                }
            }
            mWindow.invalidateFontCaches();
        };
        hostCbs.onPanelPullMove = [this](bool pullingToShow, float ly, int64_t eventTimeMs) {
            handlePanelPullMove(pullingToShow, ly, eventTimeMs);
        };
        hostCbs.onRawKey = [this](const std::string &keyName, bool down, uint32_t rawCode) {
#if !defined(OF_DISPLAY_SHM_PROXY)
            if (mSession && mSession->subEngine) {
                mSession->subEngine->sendKeyEvent(keyName, down, rawCode);
            }
#else
            (void)keyName; (void)down; (void)rawCode;
#endif
        };
        hostCbs.onPanelPullRelease = [this](bool pullingToShow, float ly, float vyPxPerSec,
                                            bool cancelled, int64_t eventTimeMs) {
            handlePanelPullRelease(pullingToShow, ly, vyPxPerSec, cancelled, eventTimeMs);
        };
        if (mBackend) {
            mBackend->init(mProfile, &mWindow, &mPkgMgr, hostCbs);
        }
        mWindow.setImeActiveChangedCallback([this](bool active) {
            syncImeCaptureState();
            syncImeLocalSendState(active);
        });
#if !defined(OF_DISPLAY_SHM_PROXY)
        if (!mIsSubEngine && mProfile.quirks.useStockFalconSidecar) {
            mWindow.setImeVoiceCallback([this](bool cancelOnly) {
                if (cancelOnly) {
                    if (mStockSidecar) mStockSidecar->sendVoiceControl(3u /*Cancel*/);
                } else {
                    if ((mStockSidecar || ensureStockSidecarAlive(/*waitFirstFrame=*/false)) && mStockSidecar) {
                        mStockSidecar->sendVoiceControl(0u /*Toggle*/);
                    } else {
                        mWindow.showToast("原厂语音子引擎未就绪", 1800);
                    }
                }
            });
        }
#endif
        if (!mIsSubEngine) {
            auto &hal = openfalcon::DeviceHalHub::instance();
#if defined(OF_PLATFORM_YOUDAO_STOCK)
            const bool enableHalKeyMonitor =
                mProfile.quirks.useStockFalconSidecar || !mProfile.quirks.useStockJsapiExport;
#else
            constexpr bool enableHalKeyMonitor = false;
#endif
            hal.init(mProfile, &mWindow, enableHalKeyMonitor);
            if (enableHalKeyMonitor) {
                hal.setHomeLongPressHandler([this]() {
                    postMainCallback([this]() {
                        if (mWindow.isImeActive()) {
                            mWindow.triggerImeVoiceToggle();
                        }
                    });
                });
                hal.setHomeKeyHandler([this]() {
                    postMainCallback([this]() {
                        mAutoIntentChainDepth = 0;
                        if (mWindow.isPowerMenuActive()) {
                            mWindow.closePowerMenu();
                            mWindow.markDirty();
                            return;
                        }
                        if (mWindow.isIntentChooserActive()) {
                            mWindow.closeIntentChooser(/*invokeCancel=*/true);
                            mWindow.markDirty();
                            return;
                        }
                        if (mWindow.isImeActive() && mWindow.isImeVoiceRecording()) {
                            mWindow.triggerImeVoiceToggle();
                            return;
                        }
                        if (mWindow.isImeActive()) {
                            mWindow.closeIme("", false);
                        }
                        if (mPanelSlide.active) {
                            cancelPanelSlide(true);
                        }
                        const auto prefs = openfalcon::loadShellPrefs(mProfile);
                        const std::string customHome =
                            prefs.selectedHomeAppId.empty() ? std::string("openpen-home") : prefs.selectedHomeAppId;
                        const std::string homeTarget =
                            (prefs.shellMode == "stock" && !mProfile.stockHomeAppId.empty())
                                ? mProfile.stockHomeAppId
                                : customHome;
                        {
                            std::lock_guard<std::mutex> lk(mControlMutex);
                            mHomeAppId = homeTarget;
                        }
#if !defined(OF_DISPLAY_SHM_PROXY)
                        if (mStockSidecar && homeTarget != mProfile.stockHomeAppId) {
                            mStockSidecar->sendLifecycleShow(false);
                            if (mStockSidecarHiddenSinceMs == 0) {
                                mStockSidecarHiddenSinceMs = monotonicNowMs();
                            }
                        }
#endif
                        launchApp(homeTarget, "index", /*forceCloseCurrent=*/false, /*recordBackStack=*/false);
                    });
                });
                hal.setScreenWakeHandler([this]() {
                    postMainCallback([this]() {
                        mWindow.setScreenPower(true);
                        mWindow.markDirty();
                    });
                });
                hal.setPowerShortPressHandler([this]() {
                    postMainCallback([this]() {
                        mAutoIntentChainDepth = 0;
                        if (mWindow.isPowerMenuActive()) {
                            mWindow.closePowerMenu();
                            mWindow.markDirty();
                            return;
                        }
                        if (mWindow.isIntentChooserActive()) {
                            mWindow.closeIntentChooser(/*invokeCancel=*/true);
                            mWindow.markDirty();
                            return;
                        }
                        if (mPanelSlide.active) {
                            cancelPanelSlide();
                        }
                        if (mBackend) {
                            mBackend->setScreenOff(true);
                        } else {
                            mWindow.setScreenPower(false);
                            openfalcon::DeviceHalHub::instance().setScreenOff(true);
                        }
                    });
                });
                hal.setPowerMenuHandler([this]() {
                    postMainCallback([this]() {
                        if (mWindow.isPowerMenuActive()) return;
                        mWindow.openPowerMenu([this](openfalcon::PowerAction act) {
                            switch (act) {
                                case openfalcon::PowerAction::ScreenOff:
                                    if (mPanelSlide.active) {
                                        cancelPanelSlide();
                                    }
                                    if (mBackend) {
                                        mBackend->setScreenOff(true);
                                    } else {
                                        mWindow.setScreenPower(false);
                                        openfalcon::DeviceHalHub::instance().setScreenOff(true);
                                    }
                                    break;
                                case openfalcon::PowerAction::SwitchStock: {
                                    const std::string agentBin = openfalcon::resolveOpenFalconRootDir() + "/bin/of-agent";
                                    if (::access(agentBin.c_str(), X_OK) == 0) {
                                        const std::string cmd = agentBin + " restore >/dev/null 2>&1 &";
                                        (void)::system(cmd.c_str());
                                    }
                                    break;
                                }
                                case openfalcon::PowerAction::Reboot:
                                    ::sync();
                                    (void)::system("reboot");
                                    break;
                                case openfalcon::PowerAction::PowerOff:
                                    ::sync();
                                    (void)::system("poweroff");
                                    break;
                                case openfalcon::PowerAction::Cancel:
                                default:
                                    break;
                            }
                        });
                    });
                });
                hal.setMediaKeyHandler([this](const char *action) {
                    if (!action) return;
                    openfalcon::MediaControlAction act = openfalcon::MediaControlAction::Toggle;
                    if (std::strcmp(action, "play") == 0) {
                        act = openfalcon::MediaControlAction::Play;
                    } else if (std::strcmp(action, "pause") == 0) {
                        act = openfalcon::MediaControlAction::Pause;
                    } else if (std::strcmp(action, "stop") == 0) {
                        act = openfalcon::MediaControlAction::Stop;
                    } else if (std::strcmp(action, "next") == 0) {
                        act = openfalcon::MediaControlAction::Next;
                    } else if (std::strcmp(action, "prev") == 0) {
                        act = openfalcon::MediaControlAction::Previous;
                    }
                    openfalcon::MediaSessionManager::instance().dispatchControl(act);
                });
            }
#if defined(OF_PLATFORM_YOUDAO_STOCK)
            if (!mProfile.quirks.enableStockEdgeGestures && mProfile.quirks.useStockFalconSidecar) {
                // Keep sidecar raw key handler active on stock firmware as well
            }
            hal.setRawKeyHandler([this](const std::string &keyName, bool down, uint32_t rawCode) {
                postMainCallback([this, keyName, down, rawCode]() {
                    if (auto *dom = activeDom()) {
                        dom->dispatchHardwareKey(keyName, down ? 1 : 0);
                    }
#if !defined(OF_DISPLAY_SHM_PROXY)
                    if (mSession && mSession->subEngine) {
                        mSession->subEngine->sendKeyEvent(keyName, down, rawCode);
                    }
#else
                    (void)rawCode;
#endif
                });
            });
#endif
            hal.setRouteChangedCallback([this](const openfalcon::AudioRouteState &prev,
                                               const openfalcon::AudioRouteState &curr,
                                               bool hardwareDisconnect) {
                openfalcon::HostAudioMixer::instance().notifyRouteChanged();
                if (hardwareDisconnect) {
                    openfalcon::MediaSessionManager::instance().handleBecomingNoisy();
                }
                if (prev.btConnected != curr.btConnected) {
                    openfalcon::NotificationPostOptions nopts;
                    nopts.appId = mProfile.topPanelAppId.empty() ? std::string("openfalcon-sysui") : mProfile.topPanelAppId;
                    nopts.appName = "音频";
                    nopts.tag = "audio_route";
                    nopts.title = curr.btConnected ? "蓝牙音频已连接" : "音频输出已切换";
                    nopts.body = curr.btConnected ? ("当前输出: " + curr.deviceName)
                                                  : "蓝牙已断开，已切回设备扬声器";
                    nopts.priority = openfalcon::NotificationPriority::Default;
                    openfalcon::NotificationCenter::instance().post(nopts);
                }
                postMainCallback([this]() { mWindow.markDirty(); });
            });
            hal.setStockRouteSyncCallback([this](int stockType,
                                                 const std::string &btMac,
                                                 const std::string &devName) {
#if !defined(OF_DISPLAY_SHM_PROXY)
                if (mProfile.quirks.useStockFalconSidecar) {
                    mCachedStockAudioRoute.valid = true;
                    mCachedStockAudioRoute.stockType = stockType;
                    mCachedStockAudioRoute.btMac = btMac;
                    mCachedStockAudioRoute.devName = devName;
                    if (mStockSidecar && mStockSidecar->checkAlive()) {
                        mStockSidecar->sendSetAudioRoute(static_cast<uint32_t>(stockType), btMac, devName);
                    }
                    return;
                }
#endif
#if defined(OF_PLATFORM_YOUDAO_STOCK)
                (void)openfalcon::StockOcrVoiceBridge::instance().selectStockAudioOutput(
                    stockType, btMac, devName);
#else
                (void)stockType;
                (void)btMac;
                (void)devName;
#endif
            });
            auto &mixer = openfalcon::HostAudioMixer::instance();
            mixer.start();
            mixer.setActivityCallback([this](const std::string &appId, bool outputting) {
                openfalcon::MediaSessionManager::instance().reportImplicitActivity(appId, outputting, false);
                postMainCallback([this]() { mWindow.markDirty(); });
            });
            auto &media = openfalcon::MediaSessionManager::instance();
            media.setMetadataResolver([this](const std::string &appId, std::string &outName, std::string &outIcon) {
                std::lock_guard<std::mutex> lk(mControlMutex);
                auto it = mAppMetaCache.find(appId);
                if (it != mAppMetaCache.end()) {
                    outName = it->second.first;
                    outIcon = it->second.second;
                }
            });
            media.setActionDispatcher([this](const std::string &appId,
                                             openfalcon::MediaControlAction action,
                                             int64_t seekMs) {
                postMainCallback([this, appId, action, seekMs]() {
                    dispatchMediaControlOnMain(appId, action, seekMs);
                });
            });
            media.setChangeCallback([this]() {
                postMainCallback([this]() {
                    updateKeepScreenOnState();
                    mWindow.markDirty();
                });
            });
            auto &nc = openfalcon::NotificationCenter::instance();
            nc.setHeadsUpCallback([this](const openfalcon::NotificationItem &item) {
                postMainCallback([this, item]() {
                    if (!mProfile.topPanelAppId.empty() && mCurrentAppId == mProfile.topPanelAppId) {
                        return;
                    }
                    std::string appName = item.appName;
                    if (appName.empty() && !item.appId.empty()) {
                        std::lock_guard<std::mutex> lk(mControlMutex);
                        auto it = mAppMetaCache.find(item.appId);
                        if (it != mAppMetaCache.end()) appName = it->second.first;
                    }
                    mWindow.showHeadsUpBanner(item.id, appName, item.title, item.body, item.actionUrl, 3200);
                });
            });
            nc.setChangeCallback([this]() {
                postMainCallback([this]() { mWindow.markDirty(); });
            });
            mWindow.setHeadsUpActionCallback([this](const std::string &actionUrl) {
                if (actionUrl.empty()) return;
                std::string rest = actionUrl;
                if (rest.rfind("falcon://", 0) == 0) rest = rest.substr(9);
                while (!rest.empty() && rest[0] == '/') rest.erase(0, 1);
                size_t sl = rest.find('/');
                std::string appPart = (sl != std::string::npos) ? rest.substr(0, sl) : rest;
                std::string pagePart = (sl != std::string::npos) ? rest.substr(sl + 1) : std::string("index");
                if (pagePart.empty()) pagePart = "index";
                std::string targetId = resolveAppAlias(appPart);
                if (!targetId.empty()) {
                    launchApp(targetId, pagePart, false, true);
                }
            });
        }

        if (mStockPkgObsId == 0) {
            mStockPkgObsId = JQuick::PackageManager::instance()->addObserver(
                [this](JQuick::ObserverType type, const JQuick::PackageInfo &info) {
                    dispatchPackageBridgeEventToSessions(type, info);
                });
        }

        std::string bootApp = initialAppOverride.empty() ? mHomeAppId : initialAppOverride;
        std::string bootPage = initialPageOverride.empty() ? std::string("index") : initialPageOverride;
        bool homeOk = launchApp(bootApp, bootPage);
        if (homeOk && mSession && mSession->bootFailed &&
            (!mSession->domBridge || !mSession->domBridge->activeRoot())) {
            homeOk = false;
        }
        if (!mIsSubEngine && !homeOk && bootApp != "openpen-home" && !mHomeAppDir.empty()) {
            homeOk = fallbackToBuiltinOpenpenHome(bootApp, /*forceCloseCurrent=*/true);
        }
#if defined(OF_DISPLAY_SHM_PROXY)
        if (auto *shm = mWindow.shmProxyBackend()) {
            shm->notifyBootResult(mSession ? mSession->bootFailed : !homeOk);
        }
#endif
        if (homeOk && mSession && mSession->bootFailed &&
            (!mSession->domBridge || !mSession->domBridge->activeRoot())) {
            homeOk = false;
        }
        if (!homeOk) {
            fprintf(stderr, "[OpenFalcon] Fatal: initial home app failed to boot; aborting startup\n");
            shutdown();
            return false;
        }
        if (!mIsSubEngine && mProfile.quirks.useStockFalconSidecar) {
#if !defined(OF_DISPLAY_SHM_PROXY)
            const bool stockShell = (openfalcon::loadShellModePref(mProfile) == "stock");
            if (stockShell && !(mSession && mSession->isStockSidecarProxy)) {
                mStockSidecarPrewarmPending = true;
                mStockSidecarPrewarmDueMs = monotonicNowMs() + 300;
            }
#endif
            if (!mProfile.topPanelAppId.empty() && mProfile.topPanelAppId != mCurrentAppId &&
                mProfile.memory.maxIdleBackgroundApps > 0) {
                mTopPanelPrewarmPending = true;
                mTopPanelPrewarmDueMs = monotonicNowMs() + 1200;
            }
        } else if (!mIsSubEngine && initialAppOverride != "openpen-home") {
            for (const auto &svc : mProfile.bootServices) {
                enqueueStartService(svc);
            }
            if (!mProfile.topPanelAppId.empty() && mProfile.topPanelAppId != mCurrentAppId &&
                mProfile.memory.maxIdleBackgroundApps > 0) {
                mTopPanelPrewarmPending = true;
                mTopPanelPrewarmDueMs = monotonicNowMs() + 1200;
            }
        }
        return homeOk;
    }

    void requestPkgRegistrySyncFromJs(const std::string & /*appId*/, bool /*hidden*/) {
        mPendingPkgSync.store(true, std::memory_order_release);
        wakeMainLooper();
    }

    void dispatchPackageBridgeEventToSessions(JQuick::ObserverType type, const JQuick::PackageInfo &info) {
        std::vector<JsSession *> targets;
        if (mSession && mSession->ctx) targets.push_back(mSession.get());
        for (const auto &bg : mBackgroundSessions) {
            if (bg && bg->ctx) targets.push_back(bg.get());
        }
        const std::string prevApp = mCurrentAppId;
        for (JsSession *sess : targets) {
            if (!isLiveSession(sess) || !sess->ctx) continue;
            withSessionLooperScope(sess, [&]() {
                if (!sess->appId.empty()) falcon::setJSModuleContext(sess->appId);
                int fired = openfalcon::dispatchStockPackageEventToJs(sess->ctx, type, info);
                if (fired > 0 && isLiveSession(sess)) {
                    if (sess->rtOpaque.mainLooper.get()) {
                        (void)sess->rtOpaque.mainLooper->drainDueTasks();
                    }
                    if (isLiveSession(sess) && sess->rt) {
                        drainRuntimeJobs(sess->rt);
                    }
                }
                falcon::setJSModuleContext(prevApp);
            });
        }
        mWindow.markDirty();
    }

    void syncPackagesAndNotifyHome(openfalcon::StockPkgReloadSummary *outSummary = nullptr) {
        TempJsParser parser;
        if (parser.ctx) {
            mPkgMgr.reload(parser.ctx);
            refreshAppLookupCaches(parser.ctx);
            const auto protectedSet = mPkgMgr.collectProtectedPackageIds(parser.ctx);
            std::vector<std::string> protectedList(protectedSet.begin(), protectedSet.end());
            openfalcon::setGuardrailProtectedPackageIds(protectedList);
        } else {
            mPkgMgr.invalidateCache();
        }
        JsSession *homeSess = findLiveSession(mHomeAppId);
        if (homeSess) {
            withSessionLooperScope(homeSess, [&]() {
                openfalcon::reloadStockPackageBridge(outSummary);
                if (homeSess->rtOpaque.mainLooper.get()) {
                    (void)homeSess->rtOpaque.mainLooper->drainDueTasks();
                }
                if (homeSess->rt) {
                    drainRuntimeJobs(homeSess->rt);
                }
            });
        } else {
            openfalcon::reloadStockPackageBridge(outSummary);
        }
#if !defined(OF_DISPLAY_SHM_PROXY)
        auto notifySubPkgChanged = [](JsSession *s) {
            if (s && s->subEngine && s->subEngine->kind() == SubEngineKind::FlutterV1) {
                s->subEngine->sendAidEvent("package_changed", "{}");
            }
        };
        notifySubPkgChanged(mSession.get());
        for (const auto &bg : mBackgroundSessions) {
            notifySubPkgChanged(bg.get());
        }
        syncGuardrailPolicyToSidecar();
#endif
        if (!mIsSubEngine) {
            validateAndSyncShellPrefs(/*toastOnFallback=*/true);
        }
        mWindow.markDirty();
    }

    static void registerRuntimeGlobalHooks(JSContext *ctx) {
        if (!ctx) return;
        JSValue g = JS_GetGlobalObject(ctx);
        JSValue fn = JS_NewCFunction(
            ctx,
            [](JSContext *c, JSValueConst, int argc, JSValueConst *argv) -> JSValue {
                std::string appId;
                bool hidden = false;
                if (argc >= 1 && JS_IsString(argv[0])) {
                    const char *s = JS_ToCString(c, argv[0]);
                    if (s) {
                        appId = s;
                        JS_FreeCString(c, s);
                    }
                }
                if (argc >= 2) {
                    hidden = (JS_ToBool(c, argv[1]) > 0);
                }
                if (g_activeHost) {
                    g_activeHost->requestPkgRegistrySyncFromJs(appId, hidden);
                }
                return JS_UNDEFINED;
            },
            "__of_notify_pkg_registry_changed", 2);
        JS_SetPropertyStr(ctx, g, "__of_notify_pkg_registry_changed", fn);
        JS_FreeValue(ctx, g);
    }

    void refreshAppLookupCaches(JSContext *parseCtx) {
        auto apps = mPkgMgr.listInstalledApps(parseCtx, true);
        std::unordered_map<std::string, std::string> dirCache;
        std::unordered_map<std::string, std::string> aliasCache;
        std::unordered_map<std::string, std::pair<std::string, std::string>> metaCache;
        for (const auto &a : apps) {
            if (a.appid.empty()) continue;
            metaCache[a.appid] = {a.appName, a.iconPath};
            if (!a.pkgDir.empty()) {
                dirCache[a.appid] = openfalcon::resolveAppDataDirectory(a.appid, a.pkgDir);
            }
            aliasCache[a.appid] = a.appid;
            if (!a.category.empty() && aliasCache.find(a.category) == aliasCache.end()) {
                aliasCache[a.category] = a.appid;
            }
            for (const auto &alias : a.bootupAliases) {
                if (!alias.empty() && aliasCache.find(alias) == aliasCache.end()) {
                    aliasCache[alias] = a.appid;
                }
            }
        }
        if (mSession && !mSession->appId.empty()) {
            if (!mSession->dataDir.empty()) dirCache[mSession->appId] = mSession->dataDir;
            aliasCache[mSession->appId] = mSession->appId;
        }
        for (const auto &bg : mBackgroundSessions) {
            if (bg && !bg->appId.empty()) {
                if (!bg->dataDir.empty()) dirCache[bg->appId] = bg->dataDir;
                aliasCache[bg->appId] = bg->appId;
            }
        }
        std::lock_guard<std::mutex> lk(mControlMutex);
        mAppDataDirCache.swap(dirCache);
        mAppAliasCache.swap(aliasCache);
        mAppMetaCache.swap(metaCache);
    }

    bool findAppFast(const std::string &idOrAlias, openfalcon::MiniAppInfo &outInfo) {
        if (idOrAlias.empty()) return false;
        if (mPkgMgr.findApp(nullptr, idOrAlias, outInfo)) {
            return true;
        }
        TempJsParser parser;
        if (!parser.ctx) return false;
        return mPkgMgr.findApp(parser.ctx, idOrAlias, outInfo);
    }

    std::string resolveAppDataDir(const std::string &appId) {
        if (appId.empty()) return {};
        if (mMainThreadId != 0 && jquick_thread_get_current() != mMainThreadId) {
            {
                std::lock_guard<std::mutex> lk(mControlMutex);
                auto it = mAppDataDirCache.find(appId);
                if (it != mAppDataDirCache.end()) return it->second;
            }
            return openfalcon::resolveAppDataDirectory(appId);
        }
        if (JsSession *live = findLiveSession(appId)) {
            if (!live->dataDir.empty()) return live->dataDir;
            return openfalcon::resolveAppDataDirectory(appId, live->workspaceDir);
        }
        openfalcon::MiniAppInfo info;
        if (findAppFast(appId, info) && !info.pkgDir.empty()) {
            return openfalcon::resolveAppDataDirectory(info.appid, info.pkgDir);
        }
        return openfalcon::resolveAppDataDirectory(appId);
    }

    std::string resolveBuiltinAppDir(const std::string &appId) const {
        if (appId.empty()) return {};
        return findFirstExisting({
            mModDir + "/../apps/" + appId,
            mModDir + "/apps/" + appId,
            "/userdisk/openfalcon/current/apps/" + appId,
            "/userdisk/openfalcon/apps/" + appId,
            "/usr/share/openfalcon/apps/" + appId,
            mExeDir + "/../apps/" + appId,
            mExeDir + "/../../apps/" + appId,
            "./apps/" + appId
        });
    }

    bool isValidShellProviderDir(const std::string &pkgDir,
                                 const openfalcon::AppOpenFalconManifest &ofm,
                                 const std::string &expectedRole) const {
        if (pkgDir.empty()) return false;
        if (expectedRole == "launcher" && !ofm.isLauncherRole()) return false;
        if (expectedRole == "sysui" && !ofm.isSysUiRole()) return false;
        if (ofm.runtime == "flutter-v1" && !openfalcon::isFlutterV1AddonInstalled()) {
            return false;
        }
        return true;
    }

    openfalcon::AppOpenFalconManifest loadManifestForApp(const std::string &appId, std::string *outPkgDir = nullptr) {
        if (outPkgDir) outPkgDir->clear();
        if (appId.empty()) return {};
        if (appId == "openpen-home" || appId == "openfalcon-sysui" || appId == "openfalcon-video") {
            std::string bdir = resolveBuiltinAppDir(appId);
            if (outPkgDir) *outPkgDir = bdir;
            return bdir.empty() ? openfalcon::AppOpenFalconManifest{} : openfalcon::parseAppOpenFalconManifest(bdir);
        }
        if (JsSession *live = findLiveSession(appId)) {
            if (outPkgDir) *outPkgDir = live->workspaceDir;
            if (live->ofManifest.present) return live->ofManifest;
            if (!live->workspaceDir.empty()) return openfalcon::parseAppOpenFalconManifest(live->workspaceDir);
        }
        openfalcon::MiniAppInfo info;
        if (findAppFast(appId, info) && !info.pkgDir.empty()) {
            if (outPkgDir) *outPkgDir = info.pkgDir;
            return openfalcon::parseAppOpenFalconManifest(info.pkgDir);
        }
        return {};
    }

    std::string builtinSysUiAppId() const {
        if (!resolveBuiltinAppDir("openfalcon-sysui").empty()) {
            return "openfalcon-sysui";
        }
        return !mProfile.stockTopPanelAppId.empty() ? mProfile.stockTopPanelAppId : std::string("openfalcon-sysui");
    }

    bool resolveSysUiTarget(const std::string &surface,
                            bool forceBuiltin,
                            std::string &outAppId,
                            std::string &outPage) {
        const std::string builtinId = builtinSysUiAppId();
        const std::string defaultPage =
            (surface == "tasks") ? std::string("tasks")
          : (surface == "settings") ? std::string("settings")
                                    : std::string("index");

        if (forceBuiltin) {
            outAppId = builtinId;
            outPage = defaultPage;
            return !outAppId.empty();
        }

        const auto prefs = openfalcon::loadShellPrefs(mProfile);
        if (prefs.shellMode == "stock" && !mProfile.quirks.useStockFalconSidecar &&
            !mProfile.stockTopPanelAppId.empty()) {
            outAppId = mProfile.stockTopPanelAppId;
            outPage = defaultPage;
            return true;
        }

        const std::string selSysUi =
            prefs.selectedSysUiAppId.empty() ? std::string("openfalcon-sysui") : prefs.selectedSysUiAppId;
        if (selSysUi == "openfalcon-sysui") {
            outAppId = builtinId;
            outPage = defaultPage;
            return !outAppId.empty();
        }

        std::string pkgDir;
        const auto ofm = loadManifestForApp(selSysUi, &pkgDir);
        if (!isValidShellProviderDir(pkgDir, ofm, "sysui")) {
            outAppId = builtinId;
            outPage = defaultPage;
            return !outAppId.empty();
        }

        if (surface == "tasks") {
            if (!ofm.sysui.tasks.empty()) {
                outAppId = selSysUi;
                outPage = ofm.sysui.tasks;
            } else {
                outAppId = builtinId;
                outPage = "tasks";
            }
            return !outAppId.empty();
        }
        if (surface == "settings") {
            if (!ofm.sysui.settings.empty()) {
                outAppId = selSysUi;
                outPage = ofm.sysui.settings;
            } else {
                outAppId = builtinId;
                outPage = "settings";
            }
            return !outAppId.empty();
        }

        outAppId = selSysUi;
        outPage = ofm.sysui.shade.empty() ? std::string("index") : ofm.sysui.shade;
        return !outAppId.empty();
    }

    void validateAndSyncShellPrefs(bool toastOnFallback) {
        if (mIsSubEngine) return;
        openfalcon::ShellPreferences prefs = openfalcon::loadShellPrefs(mProfile);
        bool dirty = false;
        std::string fallbackMsg;

        if (prefs.selectedHomeAppId.empty()) {
            prefs.selectedHomeAppId = "openpen-home";
            dirty = true;
        } else if (prefs.selectedHomeAppId != "openpen-home") {
            std::string pkgDir;
            const auto ofm = loadManifestForApp(prefs.selectedHomeAppId, &pkgDir);
            if (!isValidShellProviderDir(pkgDir, ofm, "launcher")) {
                if (!resolveBuiltinAppDir("openpen-home").empty()) {
                    prefs.selectedHomeAppId = "openpen-home";
                    dirty = true;
                    fallbackMsg = "三方桌面不可用，已恢复默认桌面";
                }
            }
        }
        if (prefs.selectedHomeAppId == "openpen-home" && resolveBuiltinAppDir("openpen-home").empty() &&
            !mProfile.stockHomeAppId.empty()) {
            prefs.shellMode = "stock";
        }

        if (prefs.selectedSysUiAppId.empty()) {
            prefs.selectedSysUiAppId = "openfalcon-sysui";
            dirty = true;
        } else if (prefs.selectedSysUiAppId != "openfalcon-sysui") {
            std::string pkgDir;
            const auto ofm = loadManifestForApp(prefs.selectedSysUiAppId, &pkgDir);
            if (!isValidShellProviderDir(pkgDir, ofm, "sysui")) {
                prefs.selectedSysUiAppId = "openfalcon-sysui";
                dirty = true;
                if (fallbackMsg.empty()) {
                    fallbackMsg = "三方 SysUI 不可用，已恢复默认控制中心";
                }
            }
        }

        if (dirty) {
            openfalcon::saveShellPrefs(prefs, mProfile);
        }
        openfalcon::applyShellPrefsToProfile(mProfile, prefs);
        if (mProfile.topPanelAppId == "openfalcon-sysui" && resolveBuiltinAppDir("openfalcon-sysui").empty() &&
            !mProfile.stockTopPanelAppId.empty()) {
            mProfile.topPanelAppId = mProfile.stockTopPanelAppId;
        }
        openfalcon::setActiveDeviceProfile(mProfile);
        {
            std::lock_guard<std::mutex> lk(mControlMutex);
            mHomeAppId = mProfile.defaultHomeAppId;
        }
        if (toastOnFallback && !fallbackMsg.empty()) {
            mWindow.showToast(fallbackMsg, 2400);
        }
    }

    openfalcon::ShellConfigSnapshot buildShellConfigSnapshot() {
        openfalcon::ShellConfigSnapshot snap;
        const auto prefs = openfalcon::loadShellPrefs(mProfile);
        snap.shellMode = (prefs.shellMode == "stock" && !mProfile.stockHomeAppId.empty())
                             ? std::string("stock")
                             : std::string("openfalcon");
        snap.stockShellAvailable = !mProfile.stockHomeAppId.empty();
        snap.activeHomeAppId = currentHomeAppId();
        snap.selectedHomeAppId =
            prefs.selectedHomeAppId.empty() ? std::string("openpen-home") : prefs.selectedHomeAppId;
        snap.activeSysUiAppId = mProfile.topPanelAppId;
        snap.selectedSysUiAppId =
            prefs.selectedSysUiAppId.empty() ? std::string("openfalcon-sysui") : prefs.selectedSysUiAppId;
        snap.stockHomeAppId = mProfile.stockHomeAppId;

        if (!resolveBuiltinAppDir("openpen-home").empty()) {
            openfalcon::ShellProviderInfo bi;
            bi.appid = "openpen-home";
            bi.appName = "OpenFalcon 桌面";
            bi.version = "2.0.0";
            bi.pkgDir = resolveBuiltinAppDir("openpen-home");
            bi.role = "launcher";
            bi.runtime = "quickjs";
            bi.isBuiltin = true;
            snap.launchers.push_back(std::move(bi));
        }
        if (!resolveBuiltinAppDir("openfalcon-sysui").empty()) {
            openfalcon::ShellProviderInfo bi;
            bi.appid = "openfalcon-sysui";
            bi.appName = "控制与通知中心";
            bi.version = "1.0.0";
            bi.pkgDir = resolveBuiltinAppDir("openfalcon-sysui");
            bi.role = "sysui";
            bi.runtime = "quickjs";
            bi.isBuiltin = true;
            bi.shadePage = "index";
            bi.tasksPage = "tasks";
            bi.settingsPage = "settings";
            snap.sysuis.push_back(std::move(bi));
        }

        std::vector<openfalcon::ShellProviderInfo> installed;
        {
            TempJsParser parser;
            installed = mPkgMgr.listInstalledShellProviders(parser.ctx);
        }
        for (auto &sp : installed) {
            if (sp.runtime == "flutter-v1" && !openfalcon::isFlutterV1AddonInstalled()) {
                continue;
            }
            if (sp.role == "launcher") {
                snap.launchers.push_back(std::move(sp));
            } else if (sp.role == "sysui") {
                snap.sysuis.push_back(std::move(sp));
            }
        }

        snap.selectedHomeAppName = snap.selectedHomeAppId;
        for (const auto &l : snap.launchers) {
            if (l.appid == snap.selectedHomeAppId) {
                snap.selectedHomeAppName = l.appName;
                break;
            }
        }
        snap.selectedSysUiAppName = snap.selectedSysUiAppId;
        for (const auto &s : snap.sysuis) {
            if (s.appid == snap.selectedSysUiAppId) {
                snap.selectedSysUiAppName = s.appName;
                break;
            }
        }
        return snap;
    }

    bool checkCallerShellPermission(const std::string &callerAppId,
                                    const std::string &permSpec,
                                    const std::string &apiName) {
        if (permSpec.empty()) return true;
        if (callerAppId.empty() || callerAppId == "openpen-home" ||
            callerAppId == "openfalcon-sysui" || callerAppId == "8080261207849201" ||
            (!mProfile.stockHomeAppId.empty() && callerAppId == mProfile.stockHomeAppId) ||
            (!mProfile.stockTopPanelAppId.empty() && callerAppId == mProfile.stockTopPanelAppId)) {
            return true;
        }
        const auto prefs = openfalcon::loadShellPrefs(mProfile);
        const auto ofm = loadManifestForApp(callerAppId);

        auto hasSinglePerm = [&](const std::string &p) -> bool {
            if (p.empty()) return true;
            if (p == "shell.launcher" && callerAppId == prefs.selectedHomeAppId) return true;
            if (p == "shell.sysui" && callerAppId == prefs.selectedSysUiAppId) return true;
            return ofm.hasPermission(p);
        };

        bool granted = false;
        size_t pos = 0;
        while (pos <= permSpec.size()) {
            size_t bar = permSpec.find('|', pos);
            std::string tok = (bar == std::string::npos) ? permSpec.substr(pos)
                                                         : permSpec.substr(pos, bar - pos);
            if (hasSinglePerm(tok)) {
                granted = true;
                break;
            }
            if (bar == std::string::npos) break;
            pos = bar + 1;
        }
        if (granted) return true;

        const auto effGuard = openfalcon::resolveEffectiveGuardrailMode(callerAppId);
        if (effGuard == openfalcon::GuardrailMode::Off) {
            return true;
        }
        // Empty apiName indicates a silent capability check (e.g. branching app-local
        // stop vs global stop, or checking shell privilege alongside self-session ownership).
        if (apiName.empty()) {
            return false;
        }
        const bool block = (effGuard == openfalcon::GuardrailMode::Enforce);
        openfalcon::recordGuardrailEvent(
            callerAppId, "shell_permission", apiName,
            block ? "blocked" : "warned", permSpec,
            "Missing manifest permission: " + permSpec, "openfalcon");
        return !block;
    }

    void setShellModeOnMain(const std::string &mode) {
        openfalcon::ShellPreferences prefs = openfalcon::loadShellPrefs(mProfile);
        std::string req = mode;
        if (req == "custom") req = "openfalcon";
        if (req == "toggle") {
            req = (prefs.shellMode == "stock") ? "openfalcon" : "stock";
        }
        const std::string norm = (req == "stock" && !mProfile.stockHomeAppId.empty()) ? "stock" : "openfalcon";
        prefs.shellMode = norm;
        if (norm == "openfalcon") {
            if (prefs.selectedHomeAppId != "openpen-home") {
                std::string pkgDir;
                const auto ofm = loadManifestForApp(prefs.selectedHomeAppId, &pkgDir);
                if (!isValidShellProviderDir(pkgDir, ofm, "launcher")) {
                    prefs.selectedHomeAppId = "openpen-home";
                }
            }
            if (prefs.selectedHomeAppId == "openpen-home" && resolveBuiltinAppDir("openpen-home").empty()) {
                mWindow.showToast("未安装 OpenFalcon 桌面资源", 2200);
                return;
            }
        }
        openfalcon::saveShellPrefs(prefs, mProfile);
        openfalcon::applyShellPrefsToProfile(mProfile, prefs);
        if (mProfile.topPanelAppId == "openfalcon-sysui" && resolveBuiltinAppDir("openfalcon-sysui").empty()) {
            mProfile.topPanelAppId = mProfile.stockTopPanelAppId;
        }
        openfalcon::setActiveDeviceProfile(mProfile);
        {
            std::lock_guard<std::mutex> lk(mControlMutex);
            mHomeAppId = mProfile.defaultHomeAppId;
        }
        mAppBackStack.clear();
        syncPackagesAndNotifyHome();
#if !defined(OF_DISPLAY_SHM_PROXY)
        if (norm != "stock") {
            mStockSidecarPrewarmPending = false;
            if (mStockSidecar && mStockSidecarHiddenSinceMs == 0) {
                mStockSidecarHiddenSinceMs = monotonicNowMs();
            }
        } else {
            mStockSidecarHiddenSinceMs = 0;
        }
        if (mStockSidecar) {
            mStockSidecar->sendSetShellMode(norm == "stock");
        }
#endif
        if (!mProfile.topPanelAppId.empty() && mProfile.memory.maxIdleBackgroundApps > 0) {
            mTopPanelPrewarmPending = true;
            mTopPanelPrewarmDueMs = monotonicNowMs() + 500;
        }
        launchApp(mHomeAppId, "index", /*forceCloseCurrent=*/true, /*recordBackStack=*/false);
    }

    bool selectHomeAppOnMain(const std::string &appId, bool activateNow) {
        if (appId.empty()) return false;
        if (appId == "openpen-home") {
            if (resolveBuiltinAppDir("openpen-home").empty()) {
                mWindow.showToast("未找到内置 OpenFalcon 桌面", 2200);
                return false;
            }
        } else {
            std::string pkgDir;
            const auto ofm = loadManifestForApp(appId, &pkgDir);
            if (!isValidShellProviderDir(pkgDir, ofm, "launcher")) {
                mWindow.showToast("该应用未声明有效 launcher 桌面角色", 2200);
                return false;
            }
        }

        openfalcon::ShellPreferences prefs = openfalcon::loadShellPrefs(mProfile);
        const std::string prevSelected = prefs.selectedHomeAppId;
        prefs.selectedHomeAppId = appId;
        if (activateNow) {
            prefs.shellMode = "openfalcon";
        }
        openfalcon::saveShellPrefs(prefs, mProfile);
        openfalcon::applyShellPrefsToProfile(mProfile, prefs);
        openfalcon::setActiveDeviceProfile(mProfile);
        {
            std::lock_guard<std::mutex> lk(mControlMutex);
            mHomeAppId = mProfile.defaultHomeAppId;
        }
        if (prevSelected != appId && !prevSelected.empty() &&
            !(mSession && mSession->appId == prevSelected)) {
            stopAppById(prevSelected);
        }
        syncPackagesAndNotifyHome();
#if !defined(OF_DISPLAY_SHM_PROXY)
        if (activateNow) {
            mStockSidecarPrewarmPending = false;
            if (mStockSidecar) {
                mStockSidecar->sendSetShellMode(false);
                if (mStockSidecarHiddenSinceMs == 0) {
                    mStockSidecarHiddenSinceMs = monotonicNowMs();
                }
            }
        }
#endif
        if (activateNow) {
            mAppBackStack.clear();
            launchApp(mHomeAppId, "index", /*forceCloseCurrent=*/true, /*recordBackStack=*/false);
        }
        return true;
    }

    bool selectSysUiAppOnMain(const std::string &appId) {
        if (appId.empty()) return false;
        if (appId == "openfalcon-sysui") {
            if (resolveBuiltinAppDir("openfalcon-sysui").empty()) {
                mWindow.showToast("未找到内置控制中心", 2200);
                return false;
            }
        } else {
            std::string pkgDir;
            const auto ofm = loadManifestForApp(appId, &pkgDir);
            if (!isValidShellProviderDir(pkgDir, ofm, "sysui")) {
                mWindow.showToast("该应用未声明有效 sysui 角色", 2200);
                return false;
            }
        }

        openfalcon::ShellPreferences prefs = openfalcon::loadShellPrefs(mProfile);
        const std::string prevSysUi = prefs.selectedSysUiAppId;
        prefs.selectedSysUiAppId = appId;
        openfalcon::saveShellPrefs(prefs, mProfile);
        openfalcon::applyShellPrefsToProfile(mProfile, prefs);
        openfalcon::setActiveDeviceProfile(mProfile);
        if (prevSysUi != appId && !prevSysUi.empty()) {
            for (size_t i = 0; i < mBackgroundSessions.size(); ++i) {
                if (mBackgroundSessions[i] && mBackgroundSessions[i]->appId == prevSysUi &&
                    !mBackgroundSessions[i]->hasActiveServices) {
                    auto dead = std::move(mBackgroundSessions[i]);
                    mBackgroundSessions.erase(mBackgroundSessions.begin() + static_cast<std::ptrdiff_t>(i));
                    destroySession(std::move(dead));
                    break;
                }
            }
        }
        syncPackagesAndNotifyHome();
        if (!mProfile.topPanelAppId.empty() && mProfile.memory.maxIdleBackgroundApps > 0) {
            mTopPanelPrewarmPending = true;
            mTopPanelPrewarmDueMs = monotonicNowMs() + 250;
        }
        return true;
    }

    std::string resolveStockSettingsAppId() {
        std::string resolved = resolveAppAlias("SETTING");
        if (!resolved.empty() && resolved != "SETTING") return resolved;
        return "8080272425914438";
    }

    std::string currentHomeAppId() const {
        std::lock_guard<std::mutex> lk(mControlMutex);
        return mHomeAppId;
    }

    bool isStockShellModeActive() const {
        return !mProfile.stockHomeAppId.empty() && currentHomeAppId() == mProfile.stockHomeAppId;
    }

    std::string resolveAppAlias(const std::string &idOrAlias) {
        if (idOrAlias.empty()) return idOrAlias;
        if (idOrAlias == "HOME" || idOrAlias == "home") return currentHomeAppId();
        if (idOrAlias == "CUSTOM_HOME") {
            return openfalcon::loadShellPrefs(mProfile).selectedHomeAppId;
        }
        if (idOrAlias == "BUILTIN_SYSUI") {
            return builtinSysUiAppId();
        }
        if (idOrAlias == "SYSTEM_UI" || idOrAlias == "TOP_PANEL" || idOrAlias == "sysui") {
            return !mProfile.topPanelAppId.empty() ? mProfile.topPanelAppId : builtinSysUiAppId();
        }
        if (idOrAlias == "STOCK_HOME") {
            return !mProfile.stockHomeAppId.empty() ? mProfile.stockHomeAppId : std::string("8080222437664451");
        }
        if (idOrAlias == "STOCK_SETTINGS") {
            return resolveStockSettingsAppId();
        }
        if (mMainThreadId != 0 && jquick_thread_get_current() != mMainThreadId) {
            std::lock_guard<std::mutex> lk(mControlMutex);
            if (idOrAlias == mHomeAppId) return idOrAlias;
            auto it = mAppAliasCache.find(idOrAlias);
            if (it != mAppAliasCache.end()) return it->second;
            return idOrAlias;
        }
        if (idOrAlias == mHomeAppId) return idOrAlias;
        if (findLiveSession(idOrAlias) != nullptr) return idOrAlias;
        openfalcon::MiniAppInfo info;
        if (findAppFast(idOrAlias, info) && !info.appid.empty()) {
            return info.appid;
        }
        return idOrAlias;
    }

    void enqueueStartService(const std::string &serviceKey) {
        if (serviceKey.empty()) return;
        {
            std::lock_guard<std::mutex> lk(mControlMutex);
            if (std::find(mPendingServices.begin(), mPendingServices.end(), serviceKey) == mPendingServices.end()) {
                mPendingServices.push_back(serviceKey);
            }
        }
        wakeMainLooper();
    }

    std::string normalizeServiceUrl(const std::string &rawUrl) {
        if (rawUrl.empty()) return {};
        std::string s = rawUrl;
        if (s.rfind("falcon://", 0) == 0) s = s.substr(9);
        while (!s.empty() && s[0] == '/') s.erase(0, 1);
        size_t sl = s.find('/');
        if (sl == std::string::npos) return {};
        std::string appPart = s.substr(0, sl);
        std::string svcPart = s.substr(sl + 1);
        size_t q = svcPart.find('?');
        if (q != std::string::npos) svcPart = svcPart.substr(0, q);
        while (!svcPart.empty() && svcPart[0] == '/') svcPart.erase(0, 1);
        if (appPart.empty() || svcPart.empty()) return {};
        std::string resolvedApp = resolveAppAlias(appPart);
        if (resolvedApp.empty()) return {};
        return "falcon://" + resolvedApp + "/" + svcPart;
    }

    static bool parseServiceKey(const std::string &serviceKey, std::string &outAppId, std::string &outSvcName) {
        if (serviceKey.rfind("falcon://", 0) != 0) return false;
        std::string rest = serviceKey.substr(9);
        size_t sl = rest.find('/');
        if (sl == std::string::npos) return false;
        outAppId = rest.substr(0, sl);
        outSvcName = rest.substr(sl + 1);
        return !outAppId.empty() && !outSvcName.empty();
    }

    void requestHardwareBackFromPlugin() {
        {
            std::lock_guard<std::mutex> lk(mControlMutex);
            mPendingBackKey = true;
        }
        wakeMainLooper();
    }

    void requestLaunchFromPlugin(const std::string &appid, const std::string &page) {
        {
            std::lock_guard<std::mutex> lk(mControlMutex);
            mPendingLaunchApp = appid;
            mPendingLaunchPage = page.empty() ? "index" : page;
            mWakeScreenOnLaunch = true;
            mPendingForceCloseCurrent = false;
        }
        wakeMainLooper();
    }

    void requestCloseFromPlugin(const std::string &appid, bool force) {
        {
            std::lock_guard<std::mutex> lk(mControlMutex);
            mPendingCloseApps.emplace_back(appid, force);
        }
        wakeMainLooper();
    }

    void shutdown() {
        if (mStockPkgObsId != 0) {
            JQuick::PackageManager::instance()->removeObserver(mStockPkgObsId);
            mStockPkgObsId = 0;
        }
        JQuick::removeCustomEnvChangeListener(&RuntimeHost::onNativeCustomEnvChanged);
        falcon::setPostMessageFunction(nullptr);
        g_activeHost = nullptr;
        JQuick::registerStartAppFunc(nullptr);
        JQuick::registerStartAppServiceFunc(nullptr);
        JQuick::registerCloseAppFunc(nullptr);
        JQuick::registerExchangeAppidFunc(nullptr);
        JQuick::setTopApp("");
        JQuick::Looper::setMainLooper(JQuick::sp<JQuick::Looper>());
        mExtraControlServer.stop();
        mControlServer.stop();
        mKeepScreenOnApps.clear();
        updateKeepScreenOnState();
        {
            std::deque<std::shared_ptr<ControlSyncTask>> leftover;
            JQuick::sp<JQuick::Looper> oldActiveLooper;
            {
                std::lock_guard<std::mutex> lk(mControlMutex);
                mAcceptingControlTasks = false;
                leftover.swap(mPendingControlTasks);
                mPendingMainCallbacks.clear();
                oldActiveLooper = std::move(mActiveLooper);
            }
            for (auto &task : leftover) {
                if (!task) continue;
                {
                    std::lock_guard<std::mutex> lk(task->mtx);
                    task->canceled = true;
                    task->done = true;
                }
                task->cv.notify_all();
            }
        }
        if (mSession) {
            destroySession(std::move(mSession));
        }
        mRt = nullptr;
        mCtx = nullptr;
        while (!mBackgroundSessions.empty()) {
            auto bg = std::move(mBackgroundSessions.back());
            mBackgroundSessions.pop_back();
            destroySession(std::move(bg));
        }
        openfalcon::forceReleasePluginMediaPipelines();
#if !defined(OF_DISPLAY_SHM_PROXY)
        if (mStockSidecar) {
            mStockSidecar->shutdown();
            mStockSidecar.reset();
        }
#endif
        reapRetiredSessions(true);
        if (mBootstrapLooper.get()) {
            mBootstrapLooper->stop();
            mBootstrapLooper->clearPendingTasks();
            mBootstrapLooper = JQuick::sp<JQuick::Looper>();
        }
        if (!mIsSubEngine) {
            mWindow.setImeActiveChangedCallback(nullptr);
            mImeLocalSend.stop();
            mWindow.setImeLocalSendHint("");
            mWindow.setImeVoiceCallback(nullptr);
            mWindow.setHeadsUpActionCallback(nullptr);
            openfalcon::NotificationCenter::instance().setHeadsUpCallback(nullptr);
            openfalcon::NotificationCenter::instance().setChangeCallback(nullptr);
            openfalcon::MediaSessionManager::instance().setMetadataResolver(nullptr);
            openfalcon::MediaSessionManager::instance().setActionDispatcher(nullptr);
            openfalcon::MediaSessionManager::instance().setChangeCallback(nullptr);
            openfalcon::HostAudioMixer::instance().setActivityCallback(nullptr);
            openfalcon::HostAudioMixer::instance().shutdown();
            openfalcon::DeviceHalHub::instance().setStockRouteSyncCallback(nullptr);
            openfalcon::DeviceHalHub::instance().setRouteChangedCallback(nullptr);
            openfalcon::DeviceHalHub::instance().shutdown();
        }
        if (mBackend) {
            mBackend->shutdown();
            mBackend.reset();
        }
        mWindow.shutdown();
        openfalcon::shutdownFontManager();
    }

    void eraseFromBackStack(const std::string &appId) {
        if (appId.empty()) return;
        mAppBackStack.erase(std::remove(mAppBackStack.begin(), mAppBackStack.end(), appId),
                            mAppBackStack.end());
    }

    std::string popPreviousAppOrHome() {
        while (!mAppBackStack.empty()) {
            std::string prev = std::move(mAppBackStack.back());
            mAppBackStack.pop_back();
            if (!prev.empty() && prev != mCurrentAppId &&
                (prev == mHomeAppId || hasLiveSession(prev))) {
                return prev;
            }
        }
        return mHomeAppId;
    }

    void showMissingAppToastThrottled(const std::string &appId) {
        const int64_t nowMs = monotonicNowMs();
        if (appId == mLastMissingToastAppId &&
            mLastMissingToastMs > 0 &&
            (nowMs - mLastMissingToastMs) < 10000) {
            return;
        }
        mLastMissingToastAppId = appId;
        mLastMissingToastMs = nowMs;
        mWindow.showToast("未找到应用: " + appId);
    }

    bool isStockVideoPlayerAppId(const std::string &id) const {
        if (id.empty()) return false;
        if (id == "8001661999525016") return true;
        openfalcon::MiniAppInfo info;
        return const_cast<openfalcon::PackageManager &>(mPkgMgr).findApp(nullptr, id, info) &&
               info.category == "VIDEOPLAYER";
    }

    bool isBackgroundOrOverlayStockApp(const std::string &id) {
        if (id.empty()) return false;
        if (id == "8001671616562847" ||
            id == "8080282263329158" ||
            id == "8080282888534774" ||
            id == "8001666679481944" ||
            id == "8080272540443923") {
            return true;
        }
        openfalcon::MiniAppInfo info;
        return findAppFast(id, info) && openfalcon::isBackgroundOrOverlayStockCategory(info.category);
    }

    bool canResolveLaunchTarget(const std::string &rawAppId, const std::string &entryPage = "") {
        std::string appId = resolveAppAlias(rawAppId);
        if (appId.empty()) return false;
        if (mIsSubEngine && (appId == mCurrentAppId || rawAppId == "__host_home__")) {
            return true;
        }
        if (appId == "openpen-home") {
            size_t qPos = entryPage.find('?');
            std::string basePage = (qPos == std::string::npos) ? entryPage : entryPage.substr(0, qPos);
            while (!basePage.empty() && basePage[0] == '/') basePage.erase(0, 1);
            if (basePage == "settings" || basePage == "tasks") {
                std::string targetSysUi, targetPage;
                if (resolveSysUiTarget(basePage, false, targetSysUi, targetPage)) {
                    appId = targetSysUi;
                }
            }
        }
        if (appId == mCurrentAppId || hasLiveSession(appId)) {
            return true;
        }
        if (appId == "openpen-home" || appId == "openfalcon-sysui" || appId == "openfalcon-video") {
            if (!resolveBuiltinAppDir(appId).empty()) return true;
        }
        if (openfalcon::hasStockPackageBridgeChangedOnDisk()) {
            mPkgMgr.invalidateCache();
            openfalcon::reloadStockPackageBridge();
        }
        openfalcon::MiniAppInfo info;
        if (findAppFast(appId, info) && !info.pkgDir.empty()) {
            return true;
        }
        if (isStockVideoPlayerAppId(appId) && !resolveBuiltinAppDir("openfalcon-video").empty()) {
            return true;
        }
        return false;
    }

    bool fallbackToBuiltinOpenpenHome(const std::string &failedAppId, bool forceCloseCurrent) {
        if (mIsSubEngine || failedAppId == "openpen-home" || mHomeAppDir.empty()) {
            return false;
        }
        fprintf(stderr, "[OpenFalcon] Home app '%s' failed or missing; falling back to built-in openpen-home\n",
                failedAppId.c_str());
        auto prefs = openfalcon::loadShellPrefs(mProfile);
        if (prefs.selectedHomeAppId == failedAppId) {
            prefs.selectedHomeAppId = "openpen-home";
        }
        prefs.shellMode = "openfalcon";
        openfalcon::saveShellPrefs(prefs, mProfile);
        openfalcon::applyShellPrefsToProfile(mProfile, prefs);
        openfalcon::setActiveDeviceProfile(mProfile);
        {
            std::lock_guard<std::mutex> lk(mControlMutex);
            mHomeAppId = "openpen-home";
        }
        return launchApp(mHomeAppId, "index", forceCloseCurrent, /*recordBackStack=*/false);
    }

    bool launchApp(const std::string &rawAppId, const std::string &entryPage,
                   bool forceCloseCurrent = false, bool recordBackStack = true) {
        const int64_t launchT0Ms = monotonicNowMs();
        std::string appId = resolveAppAlias(rawAppId);
        if (!canResolveLaunchTarget(appId, entryPage)) {
            fprintf(stderr, "[OpenFalcon] App not found: %s\n", appId.c_str());
            showMissingAppToastThrottled(appId);
            return false;
        }
        std::string effectiveEntryPage = entryPage;
        size_t qPos = effectiveEntryPage.find('?');
        std::string basePage = (qPos == std::string::npos) ? effectiveEntryPage : effectiveEntryPage.substr(0, qPos);
        while (!basePage.empty() && basePage[0] == '/') basePage.erase(0, 1);
        if (basePage.empty()) basePage = "index";
        if (appId == "openpen-home" && (basePage == "settings" || basePage == "tasks")) {
            std::string targetSysUi, targetPage;
            if (resolveSysUiTarget(basePage, false, targetSysUi, targetPage)) {
                appId = targetSysUi;
                if (qPos != std::string::npos) {
                    effectiveEntryPage = targetPage + effectiveEntryPage.substr(qPos);
                } else {
                    effectiveEntryPage = targetPage;
                }
                basePage = targetPage;
            }
        }
        if (appId != mCurrentAppId && !mCurrentAppId.empty()) {
            const std::string leavingApp = mCurrentAppId;
            cancelActiveSubEngineTouches(launchT0Ms);
            if (mWindow.isIntentChooserActive()) {
                mWindow.closeIntentChooser(/*invokeCancel=*/true);
            }
            cancelPendingIntentResultsForExitedApp(leavingApp);
        }
        if (mPanelSlide.active && appId != mCurrentAppId) {
            cancelPanelSlide(/*hideBackgroundPanelIfNotified=*/appId != mProfile.topPanelAppId);
        }
        if (appId == mHomeAppId) {
            mAppBackStack.clear();
        } else if (recordBackStack && !mCurrentAppId.empty() &&
                   mCurrentAppId != appId &&
                   (mProfile.topPanelAppId.empty() || mCurrentAppId != mProfile.topPanelAppId)) {
            eraseFromBackStack(appId);
            if (mAppBackStack.empty() || mAppBackStack.back() != mCurrentAppId) {
                mAppBackStack.push_back(mCurrentAppId);
            }
        }
        std::string bp = jsonEscapeStr(basePage);
        std::string ep = jsonEscapeStr(entryPage.empty() ? "index" : entryPage);

#if !defined(OF_DISPLAY_SHM_PROXY)
        if (mSession && mSession->subEngine && appId == mCurrentAppId) {
            if (!entryPage.empty()) {
                std::string reqBody = "{\"appID\":\"" + jsonEscapeStr(appId) +
                                      "\",\"page\":\"" + jsonEscapeStr(entryPage) + "\"}";
                std::string dummy;
                (void)forwardHttpUnixCommand(mSession->subEngine->sockPath(), "POST", "/start", reqBody, dummy);
            }
            mWindow.markDirty();
            return true;
        }
        if (mSession && mSession->isStockSidecarProxy && appId == mCurrentAppId) {
            if (mStockSidecar) {
                mStockSidecar->sendLifecycleShow(true);
                mStockSidecarHiddenSinceMs = 0;
                if (entryPage != "__stock_resumed__" && !entryPage.empty()) {
                    mStockSidecar->sendLaunchStockApp(
                        appId, entryPage, (!mProfile.stockHomeAppId.empty() && appId == mProfile.stockHomeAppId),
                        buildStockAppPolicyBits(appId));
                }
            }
            mWindow.markDirty();
            return true;
        }
#endif

        if (mCtx && appId == mCurrentAppId) {
            if (!entryPage.empty()) {
                std::string navCall =
                    "(function(){ var ps = $falcon.getCurrentPages();"
                    " var topP = ps.length ? ps[ps.length-1] : null;"
                    " var top = topP ? topP.pageName : '';"
                    " if (top === '" + bp + "') {"
                    "   if ('" + ep + "'.indexOf('?') >= 0 && topP) {"
                    "     var _dec = function(s){ try { return decodeURIComponent(s); } catch(_){ try { return decodeURIComponent(String(s).replace(/%(?![0-9A-Fa-f]{2})[0-9A-Fa-f]?/g, '%25')); } catch(__){ return s; } } };"
                    "     var q = {}; '" + ep + "'.split('?')[1].split('&').forEach(function(kv){"
                    "       if (!kv) return; var eq = kv.indexOf('=');"
                    "       if (eq >= 0) q[_dec(kv.slice(0,eq))] = _dec(kv.slice(eq+1));"
                    "       else q[_dec(kv)] = '';"
                    "     });"
                    "     topP.options = q; topP.loadOptions = q; topP.$options = q;"
                    "     try { if (typeof topP.onNewOptions === 'function') topP.onNewOptions(q); } catch(_){}"
                    "     try { if (topP.$vm && typeof topP.$vm.onNewOptions === 'function') topP.$vm.onNewOptions(q); } catch(_){}"
                    "   }"
                    "   return;"
                    " }"
                    " if ('" + bp + "' === 'index') {"
                    "   while ($falcon.getCurrentPages().length > 1) $falcon.finish();"
                    "   var rem = $falcon.getCurrentPages();"
                    "   if (!rem.length || rem[rem.length-1].pageName !== 'index' || rem[rem.length-1]._aborted) $falcon.redirectTo('" + ep + "');"
                    " } else if (" + std::string((appId == "openfalcon-sysui" || (!mProfile.topPanelAppId.empty() && appId == mProfile.topPanelAppId)) ? "true" : "false") + ") {"
                    "   $falcon.redirectTo('" + ep + "');"
                    " } else {"
                    "   $falcon.navTo('" + ep + "');"
                    " }"
                    "})();";
                JSValue nr = JS_Eval(mCtx, navCall.c_str(), navCall.size(), "<nav>", JS_EVAL_TYPE_GLOBAL);
                JS_FreeValue(mCtx, nr);
            }
            drainJobs();
            mWindow.markDirty();
            return true;
        }

        // Check if target app is already resident in mBackgroundSessions
        for (size_t i = 0; i < mBackgroundSessions.size(); ++i) {
            if (mBackgroundSessions[i] && mBackgroundSessions[i]->appId == appId) {
#if !defined(OF_DISPLAY_SHM_PROXY)
                if (mBackgroundSessions[i]->subEngine && !mBackgroundSessions[i]->subEngine->checkAlive()) {
                    auto deadSess = std::move(mBackgroundSessions[i]);
                    mBackgroundSessions.erase(mBackgroundSessions.begin() + static_cast<std::ptrdiff_t>(i));
                    destroySession(std::move(deadSess));
                    break;
                }
#endif
                std::unique_ptr<JsSession> target = std::move(mBackgroundSessions[i]);
                mBackgroundSessions.erase(mBackgroundSessions.begin() + static_cast<std::ptrdiff_t>(i));

                if (mWindow.isImeActive()) mWindow.closeIme("", false);
        if (!mProfile.topPanelAppId.empty() && appId == mProfile.topPanelAppId) {
            mWindow.dismissHeadsUpBanner();
        }
                presentPendingPressBeforeTransition();
                if (mSession) {
                    if (forceCloseCurrent && !isProtectedResidentApp(mSession->appId)) {
                        if (mSession->hasActiveServices) {
                            closeUiPagesKeepServices(mSession.get());
                            mSession->lastActiveMs = monotonicNowMs();
                            mBackgroundSessions.push_back(std::move(mSession));
                            mRt = nullptr;
                            mCtx = nullptr;
                            pruneBackgroundSessions();
                        } else {
                            destroySession(std::move(mSession));
                        }
                    } else {
                        suspendCurrentSession();
                    }
                }

                mSession = std::move(target);
                setCrashBreadcrumb(mSession->appId.c_str(), "resume", entryPage.c_str());
                mSession->lastActiveMs = monotonicNowMs();
#if !defined(OF_DISPLAY_SHM_PROXY)
                if (mSession->isStockSidecarProxy) {
                    const bool sidecarColdSpawned = !(mStockSidecar && mStockSidecar->checkAlive());
                    if (!ensureStockSidecarAlive(/*waitFirstFrame=*/true)) {
                        destroySession(std::move(mSession));
                        mRt = nullptr;
                        mCtx = nullptr;
                        mCurrentAppId.clear();
                        mWindow.showToast("原厂引擎未就绪", 2200);
                        if (appId != mHomeAppId) {
                            launchApp(popPreviousAppOrHome(), "index", false, false);
                        }
                        return false;
                    }
                    mRt = nullptr;
                    mCtx = nullptr;
                    mCurrentAppId = mSession->appId;
                    mCurrentWorkspace = mSession->workspaceDir;
                    {
                        JQuick::sp<JQuick::Looper> oldActiveLooper;
                        {
                            std::lock_guard<std::mutex> lk(mControlMutex);
                            mCurrentAppIdCopy = mCurrentAppId;
                            mActiveSubEnginePid = mStockSidecar->pid();
                            mActiveSubEngineSockPath.clear();
                            oldActiveLooper = std::move(mActiveLooper);
                            mActiveLooper = mBootstrapLooper;
                        }
                    }
                    JQuick::setTopApp(mCurrentAppId);
                    JQuick::Looper::setMainLooper(mBootstrapLooper);
                    openfalcon::vhalSetCurrentAppId(mCurrentAppId);
                    openfalcon::vhalSetForegroundAppId(mCurrentAppId);
                    if (mBackend) mBackend->onActiveDomChanged(mSession->domBridge.get());
                    updateKeepScreenOnState();
                    mSession->domBridge->setForeground(true);
                mSession->backgroundSinceMs = 0;
                    syncStockSidecarCanvas();
                    mStockSidecar->sendLifecycleShow(true);
                    mStockSidecarHiddenSinceMs = 0;
                    if (sidecarColdSpawned || entryPage != "__stock_resumed__") {
                        const std::string targetPage =
                            (entryPage == "__stock_resumed__" || entryPage.empty()) ? std::string("index") : entryPage;
                        mStockSidecar->sendLaunchStockApp(
                            mCurrentAppId, targetPage,
                            (!mProfile.stockHomeAppId.empty() && mCurrentAppId == mProfile.stockHomeAppId),
                            buildStockAppPolicyBits(mCurrentAppId));
                    }
                    updateLastLaunchSnapshot();
                    mWindow.markDirty();
                    return true;
                }
                if (mSession->subEngine) {
                    if (mSession->subEngine->kind() == SubEngineKind::FlutterV1 ||
                        mSession->subEngine->kind() == SubEngineKind::NativeGameV1) {
                        (void)hibernateStockSidecar("heavy-subengine-resume", /*forceForHeavySubEngine=*/true);
                        mWindow.trimImageCache();
                    }
                    mRt = nullptr;
                    mCtx = nullptr;
                    mCurrentAppId = mSession->appId;
                    mCurrentWorkspace = mSession->workspaceDir;
                    {
                        JQuick::sp<JQuick::Looper> oldActiveLooper;
                        {
                            std::lock_guard<std::mutex> lk(mControlMutex);
                            mCurrentAppIdCopy = mCurrentAppId;
                            mActiveSubEnginePid = mSession->subEngine->pid();
                            mActiveSubEngineSockPath = mSession->subEngine->sockPath();
                            oldActiveLooper = std::move(mActiveLooper);
                            mActiveLooper = mBootstrapLooper;
                        }
                    }
                    JQuick::setTopApp(mCurrentAppId);
                    JQuick::Looper::setMainLooper(mBootstrapLooper);
                    openfalcon::vhalSetCurrentAppId(mCurrentAppId);
                    openfalcon::vhalSetForegroundAppId(mCurrentAppId);
                    if (mBackend) mBackend->onActiveDomChanged(mSession->domBridge.get());
                    updateKeepScreenOnState();
                    mSession->domBridge->setForeground(true);
                mSession->backgroundSinceMs = 0;
                    mSession->subEngine->sendRotate180(mWindow.isRotated180());
                    {
                        bool dDirty = false, dNavReq = false, dNavForce = false;
                        std::string dToast, dNavApp, dNavPage;
                        mSession->subEngine->pollEvents(dDirty, dToast, dNavReq, dNavApp, dNavPage, dNavForce);
                    }
                    mSession->subEngine->sendLifecycleShow(true);
                    if (!entryPage.empty() && basePage != "index") {
                        std::string reqBody = "{\"appID\":\"" + jsonEscapeStr(appId) +
                                              "\",\"page\":\"" + jsonEscapeStr(entryPage) + "\"}";
                        std::string dummy;
                        (void)forwardHttpUnixCommand(mSession->subEngine->sockPath(), "POST", "/start", reqBody, dummy);
                    }
                    updateLastLaunchSnapshot();
                    mWindow.markDirty();
                    return true;
                }
#endif
                mRt = mSession->rt;
                mCtx = mSession->ctx;
                mCurrentAppId = mSession->appId;
                mCurrentWorkspace = mSession->workspaceDir;

                {
                    JQuick::sp<JQuick::Looper> oldActiveLooper;
                    {
                        std::lock_guard<std::mutex> lk(mControlMutex);
                        mCurrentAppIdCopy = mCurrentAppId;
                        mActiveSubEnginePid = 0;
                        mActiveSubEngineSockPath.clear();
                        oldActiveLooper = std::move(mActiveLooper);
                        mActiveLooper = mSession->rtOpaque.mainLooper;
                    }
                }
                JQuick::setTopApp(mCurrentAppId);
                JQuick::Looper::setMainLooper(mSession->rtOpaque.mainLooper);
                openfalcon::vhalSetCurrentAppId(mCurrentAppId);
                openfalcon::setActiveGuardrailAppContext(
                    mCurrentAppId,
                    openfalcon::resolveEffectiveGuardrailMode(mCurrentAppId),
                    openfalcon::getRuntimeGuardrailPolicy().categoryFlags);
                if (mBackend) mBackend->onActiveDomChanged(mSession->domBridge.get());
                updateKeepScreenOnState();
                mSession->domBridge->setForeground(true);
                mSession->backgroundSinceMs = 0;
                if (mCtx) {
                    openfalcon::flushDeferredServiceMessagesForContext(mCtx);
                }
                if (mSession->hasNativeJsapi) {
                    mLastNativePluginAppId = mCurrentAppId;
                }

                if (mCtx) {
                    const bool isSysUiApp =
                        (appId == "openfalcon-sysui" ||
                         (!mProfile.topPanelAppId.empty() && appId == mProfile.topPanelAppId));
                    std::string navCall;
                    if ((appId == mHomeAppId || isSysUiApp) && basePage == "index") {
                        navCall =
                            "(function(){ while ($falcon.getCurrentPages().length > 1) $falcon.finish();"
                            " var rem = $falcon.getCurrentPages();"
                            " if (!rem.length || rem[rem.length-1].pageName !== 'index' || rem[rem.length-1]._aborted) $falcon.redirectTo('" + ep + "');"
                            "})();";
                    } else if (basePage != "index") {
                        const char *openFn = isSysUiApp ? "$falcon.redirectTo" : "$falcon.navTo";
                        navCall =
                            "(function(){ var ps = $falcon.getCurrentPages();"
                            " if (!ps.length) { $falcon.redirectTo('" + ep + "'); return; }"
                            " var topP = ps[ps.length-1];"
                            " var top = topP ? topP.pageName : '';"
                            " if (top !== '" + bp + "' || topP._aborted) { " + std::string(openFn) + "('" + ep + "'); }"
                            " else if ('" + ep + "'.indexOf('?') >= 0 && topP) {"
                            "   var _dec = function(s){ try { return decodeURIComponent(s); } catch(_){ try { return decodeURIComponent(String(s).replace(/%(?![0-9A-Fa-f]{2})[0-9A-Fa-f]?/g, '%25')); } catch(__){ return s; } } };"
                            "   var q = {}; '" + ep + "'.split('?')[1].split('&').forEach(function(kv){"
                            "     if (!kv) return; var eq = kv.indexOf('=');"
                            "     if (eq >= 0) q[_dec(kv.slice(0,eq))] = _dec(kv.slice(eq+1));"
                            "     else q[_dec(kv)] = '';"
                            "   });"
                            "   topP.options = q; topP.loadOptions = q; topP.$options = q;"
                            "   try { if (typeof topP.onNewOptions === 'function') topP.onNewOptions(q); } catch(_){}"
                            "   try { if (topP.$vm && typeof topP.$vm.onNewOptions === 'function') topP.$vm.onNewOptions(q); } catch(_){}"
                            " }"
                            "})();";
                    } else {
                        navCall =
                            "(function(){ var ps = $falcon.getCurrentPages();"
                            " if (!ps.length) { $falcon.redirectTo('" + ep + "'); return; }"
                            " var topP = ps[ps.length-1];"
                            " if (topP && topP.pageName === '" + bp + "' && '" + ep + "'.indexOf('?') >= 0) {"
                            "   var _dec = function(s){ try { return decodeURIComponent(s); } catch(_){ try { return decodeURIComponent(String(s).replace(/%(?![0-9A-Fa-f]{2})[0-9A-Fa-f]?/g, '%25')); } catch(__){ return s; } } };"
                            "   var q = {}; '" + ep + "'.split('?')[1].split('&').forEach(function(kv){"
                            "     if (!kv) return; var eq = kv.indexOf('=');"
                            "     if (eq >= 0) q[_dec(kv.slice(0,eq))] = _dec(kv.slice(eq+1));"
                            "     else q[_dec(kv)] = '';"
                            "   });"
                            "   topP.options = q; topP.loadOptions = q; topP.$options = q;"
                            "   try { if (typeof topP.onNewOptions === 'function') topP.onNewOptions(q); } catch(_){}"
                            "   try { if (topP.$vm && typeof topP.$vm.onNewOptions === 'function') topP.$vm.onNewOptions(q); } catch(_){}"
                            " }"
                            "})();";
                    }
                    JSValue nr = JS_Eval(mCtx, navCall.c_str(), navCall.size(), "<resume_nav>", JS_EVAL_TYPE_GLOBAL);
                    JS_FreeValue(mCtx, nr);
                    drainForegroundJobs();
                }

                // Present Frame 0 of already-mounted resident apps (e.g. TOP_PANEL / HOME)
                // immediately before synchronous onShow hardware UBUS queries run.
                if (appId == mHomeAppId &&
                    (mPendingPkgSync.exchange(false, std::memory_order_acq_rel) ||
                     openfalcon::hasStockPackageBridgeChangedOnDisk())) {
                    syncPackagesAndNotifyHome();
                } else if (mPendingPkgSync.exchange(false, std::memory_order_acq_rel)) {
                    syncPackagesAndNotifyHome();
                }
                const bool screenOffNow = mBackend && mBackend->isScreenOff();
                if (!screenOffNow && mSession->domBridge->activeRoot() &&
                    mWindow.canPresentFrame(monotonicNowMs())) {
                    mSession->domBridge->ensureLayout();
                    mWindow.renderAndPresent(mSession->domBridge->activeRoot());
                    mSession->domBridge->flushPostRenderEvents();
                }

                JQuick::notifyAppLifecycle(JQuick::LifecycleOnShow, mCurrentAppId);
                mSession->domBridge->dispatchLifecycleAppShow(true);

                drainAllLoopersAndJobs();
                fprintf(stderr, "[OpenFalcon] Resumed resident '%s' in %lld ms (bg_count=%zu)\n",
                        appId.c_str(), static_cast<long long>(monotonicNowMs() - launchT0Ms),
                        mBackgroundSessions.size());
                return true;
            }
        }

        std::string workspaceDir;
        if (openfalcon::hasStockPackageBridgeChangedOnDisk()) {
            mPkgMgr.invalidateCache();
            openfalcon::reloadStockPackageBridge();
        }
        std::string builtinDir;
        if (appId == "openpen-home" || appId == "openfalcon-sysui" || appId == "openfalcon-video") {
            builtinDir = resolveBuiltinAppDir(appId);
        }
        if (!builtinDir.empty()) {
            workspaceDir = builtinDir;
        } else {
            openfalcon::MiniAppInfo info;
            if (!findAppFast(appId, info) || info.pkgDir.empty()) {
                if (isStockVideoPlayerAppId(appId)) {
                    std::string fallbackVideoDir = resolveBuiltinAppDir("openfalcon-video");
                    if (!fallbackVideoDir.empty()) {
                        fprintf(stderr,
                                "[OpenFalcon] Stock system player '%s' missing on disk; falling back to 'openfalcon-video'\n",
                                appId.c_str());
                        appId = "openfalcon-video";
                        workspaceDir = fallbackVideoDir;
                    }
                }
                if (workspaceDir.empty()) {
                    fprintf(stderr, "[OpenFalcon] App not found: %s\n", appId.c_str());
                    showMissingAppToastThrottled(appId);
                    return false;
                }
            } else {
                appId = info.appid;
                workspaceDir = info.pkgDir;
            }
        }

        if (mWindow.isImeActive()) mWindow.closeIme("", false);
        if (!mProfile.topPanelAppId.empty() && appId == mProfile.topPanelAppId) {
            mWindow.dismissHeadsUpBanner();
        }
        presentPendingPressBeforeTransition();
        if (mSession) {
            if (forceCloseCurrent && !isProtectedResidentApp(mSession->appId)) {
                if (mSession->hasActiveServices) {
                    closeUiPagesKeepServices(mSession.get());
                    mSession->lastActiveMs = monotonicNowMs();
                    mBackgroundSessions.push_back(std::move(mSession));
                    mRt = nullptr;
                    mCtx = nullptr;
                    pruneBackgroundSessions();
                } else {
                    destroySession(std::move(mSession));
                }
            } else {
                suspendCurrentSession();
            }
        }
        reapRetiredSessions(false);

        std::string appNameForUi = appId;
        openfalcon::AppOpenFalconManifest ofManifest =
            openfalcon::parseAppOpenFalconManifest(workspaceDir, &appNameForUi);

        mCurrentAppId = appId;
        mCurrentWorkspace = workspaceDir;
        setCrashBreadcrumb(appId.c_str(), "launch", entryPage.c_str());
        std::string dataDir = openfalcon::resolveAppDataDirectory(appId, workspaceDir);
        openfalcon::vhalSetCurrentAppId(appId);
        openfalcon::vhalSetForegroundAppId(appId);
        openfalcon::setActiveGuardrailAppContext(
            appId,
            openfalcon::resolveEffectiveGuardrailMode(appId),
            openfalcon::getRuntimeGuardrailPolicy().categoryFlags);

        std::string precomputedGuardTitle;
        std::string precomputedGuardDetail;
#if !defined(OF_DISPLAY_SHM_PROXY)
        (void)detectExclusiveDrmConflict(appId, workspaceDir, appNameForUi, ofManifest,
                                         precomputedGuardTitle, precomputedGuardDetail);
        if (precomputedGuardTitle.empty() && shouldRouteAppToStockSidecar(appId, workspaceDir, ofManifest)) {
            if (ensureStockSidecarAlive(/*waitFirstFrame=*/true)) {
                mRt = nullptr;
                mCtx = nullptr;
                mSession = std::make_unique<JsSession>();
                mSession->appId = appId;
                mSession->workspaceDir = workspaceDir;
                mSession->dataDir = dataDir;
                mSession->ofManifest = ofManifest;
                mSession->lastActiveMs = monotonicNowMs();
                mSession->isStockSidecarProxy = true;
                mSession->domBridge = std::make_unique<openfalcon::DomBridge>(&mWindow);
                mSession->domBridge->setTouchModePref(mTouchModePref);
                mSession->domBridge->attachProxyMetadata(appId, workspaceDir, dataDir, true);
                mSession->stockCanvasNodeId = mSession->domBridge->createNode("canvas");
                if (openfalcon::DomNode *root = mSession->domBridge->getNode(mSession->stockCanvasNodeId)) {
                    root->style.width = openfalcon::CssLength{
                        openfalcon::UnitType::Px, static_cast<float>(mWindow.logicalWidth())};
                    root->style.height = openfalcon::CssLength{
                        openfalcon::UnitType::Px, static_cast<float>(mWindow.logicalHeight())};
                    root->layout.x = 0.0f;
                    root->layout.y = 0.0f;
                    root->layout.w = static_cast<float>(mWindow.logicalWidth());
                    root->layout.h = static_cast<float>(mWindow.logicalHeight());
                    if (cairo_surface_t *surf = mStockSidecar->currentSlotSurface()) {
                        root->canvasSurface = cairo_surface_reference(surf);
                        ++root->canvasGen;
                    }
                    mSession->domBridge->setActiveRoot(mSession->stockCanvasNodeId);
                }
                {
                    JQuick::sp<JQuick::Looper> oldActiveLooper;
                    {
                        std::lock_guard<std::mutex> lk(mControlMutex);
                        mCurrentAppIdCopy = appId;
                        mActiveSubEnginePid = mStockSidecar->pid();
                        mActiveSubEngineSockPath.clear();
                        mAppDataDirCache[appId] = dataDir;
                        mAppAliasCache[appId] = appId;
                        oldActiveLooper = std::move(mActiveLooper);
                        mActiveLooper = mBootstrapLooper;
                    }
                }
                JQuick::setTopApp(appId);
                JQuick::Looper::setMainLooper(mBootstrapLooper);
                if (mBackend) mBackend->onActiveDomChanged(mSession->domBridge.get());
                updateKeepScreenOnState();
                mStockSidecar->sendLifecycleShow(true);
                mStockSidecarHiddenSinceMs = 0;
                if (entryPage != "__stock_resumed__") {
                    mStockSidecar->sendLaunchStockApp(
                        appId, entryPage,
                        (!mProfile.stockHomeAppId.empty() && appId == mProfile.stockHomeAppId),
                        buildStockAppPolicyBits(appId));
                }
                updateLastLaunchSnapshot();
                const bool screenOffAtLaunch = mBackend && mBackend->isScreenOff();
                if (!screenOffAtLaunch && mSession->domBridge->activeRoot() &&
                    mWindow.canPresentFrame(monotonicNowMs())) {
                    mSession->domBridge->ensureLayout();
                    mWindow.renderAndPresent(mSession->domBridge->activeRoot());
                    mWindow.flush();
                } else {
                    mWindow.markDirty();
                }
                fprintf(stderr,
                        "[OpenFalcon] Routed '%s' to StockFalcon sidecar (pid=%d) in %lld ms\n",
                        appId.c_str(), static_cast<int>(mStockSidecar->pid()),
                        static_cast<long long>(monotonicNowMs() - launchT0Ms));
                syncImeCaptureState();
                return true;
            }
            mWindow.showToast("原厂子引擎启动失败", 2200);
            if (appId != mHomeAppId) {
                launchApp(popPreviousAppOrHome(), "index", false, false);
            } else {
                (void)fallbackToBuiltinOpenpenHome(appId, /*forceCloseCurrent=*/false);
            }
            return false;
        }
        if (effectiveEntryPage == "__stock_resumed__") {
            effectiveEntryPage = "index";
            basePage = "index";
        }
        {
            if (ofManifest.minApiLevel > openfalcon::kOpenFalconApiLevel) {
                precomputedGuardTitle = "请升级 OpenFalcon";
                precomputedGuardDetail = "「" + appNameForUi + "」需要 OpenFalcon API Level " +
                                       std::to_string(ofManifest.minApiLevel) + "（当前为 Level " +
                                       std::to_string(openfalcon::kOpenFalconApiLevel) + "）";
            } else {
                const bool gpuOk = mWindow.isGpuAccelerated();
                for (const std::string &reqCap : ofManifest.requiresCapabilities) {
                    if (!openfalcon::hasRuntimeCapability(reqCap, gpuOk, mProfile)) {
                        precomputedGuardTitle = "当前机型不支持此应用";
                        precomputedGuardDetail = "「" + appNameForUi + "」依赖能力 [" + reqCap + "]，无法在 " +
                                               mProfile.shortModel + " 上运行";
                        break;
                    }
                }
            }
            SubEngineCandidate subCand;
            if (precomputedGuardTitle.empty()) {
                subCand = detectSubEngineForApp(workspaceDir, ofManifest, appNameForUi, mProfile);
            }
            if (subCand.needed && subCand.binPath.empty() && !subCand.guardTitle.empty()) {
                precomputedGuardTitle = subCand.guardTitle;
                precomputedGuardDetail = subCand.guardDetail;
            } else if (subCand.needed && !subCand.binPath.empty()) {
                if (subCand.kind == SubEngineKind::FlutterV1 ||
                    subCand.kind == SubEngineKind::NativeGameV1) {
                    evictIdleUnpinnedHeavySubEngines();
                    (void)hibernateStockSidecar("heavy-subengine-launch", /*forceForHeavySubEngine=*/true);
                    mWindow.trimImageCache();
                    runGcAcrossAllSessions();
                    trimProcessHeap();
                }
                mRt = nullptr;
                mCtx = nullptr;
                mSession = std::make_unique<JsSession>();
                mSession->appId = appId;
                mSession->workspaceDir = workspaceDir;
                mSession->dataDir = dataDir;
                mSession->ofManifest = ofManifest;
                mSession->lastActiveMs = monotonicNowMs();
                mSession->hasNativeJsapi = (subCand.kind != SubEngineKind::FlutterV1 &&
                                            subCand.kind != SubEngineKind::NativeGameV1);
                mSession->domBridge = std::make_unique<openfalcon::DomBridge>(&mWindow);
                mSession->domBridge->setTouchModePref(mTouchModePref);
                mSession->domBridge->attachProxyMetadata(appId, workspaceDir, dataDir, true);
                mSession->domBridge->setImmersiveMode(ofManifest.immersive);

                auto subCtrl = std::make_unique<SubEngineHostController>();
                std::string startupToast;
                if (subCtrl->start(subCand, appId, workspaceDir, dataDir, effectiveEntryPage, mActiveProfilePath,
                                   ofManifest, mProfile,
                                   mSession->domBridge.get(),
                                   mWindow.logicalWidth(), mWindow.logicalHeight(),
                                   mWindow.isRotated180(), startupToast)) {
                    mSession->subEngine = std::move(subCtrl);
                    {
                        JQuick::sp<JQuick::Looper> oldActiveLooper;
                        {
                            std::lock_guard<std::mutex> lk(mControlMutex);
                            mCurrentAppIdCopy = appId;
                            mActiveSubEnginePid = mSession->subEngine->pid();
                            mActiveSubEngineSockPath = mSession->subEngine->sockPath();
                            mAppDataDirCache[appId] = dataDir;
                            mAppAliasCache[appId] = appId;
                            oldActiveLooper = std::move(mActiveLooper);
                            mActiveLooper = mBootstrapLooper;
                        }
                    }
                    JQuick::setTopApp(appId);
                    JQuick::Looper::setMainLooper(mBootstrapLooper);
                    if (mBackend) mBackend->onActiveDomChanged(mSession->domBridge.get());
                    updateKeepScreenOnState();
                    if (!startupToast.empty()) mWindow.showToast(startupToast, 2600);
                    updateLastLaunchSnapshot();
                    const bool screenOffAtLaunch = mBackend && mBackend->isScreenOff();
                    if (!screenOffAtLaunch && mSession->domBridge->activeRoot() &&
                        mWindow.canPresentFrame(monotonicNowMs())) {
                        mSession->domBridge->ensureLayout();
                        mWindow.renderAndPresent(mSession->domBridge->activeRoot());
                        mWindow.flush();
                    } else {
                        mWindow.markDirty();
                    }
                    fprintf(stderr,
                            "[OpenFalcon] Launched '%s' in %s sub-engine (pid=%d) in %lld ms\n",
                            appId.c_str(), subCand.libcKind.c_str(),
                            static_cast<int>(mSession->subEngine->pid()),
                            static_cast<long long>(monotonicNowMs() - launchT0Ms));
                    syncImeCaptureState();
                    return true;
                }
                // Sub-engine failed immediately before rendering Frame 0: clean up & restore previous app/home
                mSession->domBridge.reset();
                mSession.reset();
                mCurrentAppId.clear();
                mCurrentWorkspace.clear();
                {
                    std::lock_guard<std::mutex> lk(mControlMutex);
                    mCurrentAppIdCopy.clear();
                    mActiveSubEnginePid = 0;
                    mActiveSubEngineSockPath.clear();
                }
                mWindow.showToast(subCand.kind == SubEngineKind::FlutterV1
                                      ? "Flutter子引擎启动失败"
                                      : (subCand.kind == SubEngineKind::NativeGameV1
                                             ? "原生游戏引擎启动失败"
                                             : (subCand.kind == SubEngineKind::Compat64Glibc
                                                    ? "64位兼容子引擎启动失败"
                                                    : "32位子引擎启动失败")),
                                  2400);
                if (appId != mHomeAppId) {
                    launchApp(popPreviousAppOrHome(), "index", false, false);
                }
                return false;
            }
        }
#endif

        mSession = std::make_unique<JsSession>();
        mSession->appId = appId;
        mSession->workspaceDir = workspaceDir;
        mSession->dataDir = dataDir;
        mSession->ofManifest = ofManifest;
        mSession->lastActiveMs = monotonicNowMs();
        mSession->domBridge = std::make_unique<openfalcon::DomBridge>(&mWindow);
        mSession->domBridge->setTouchModePref(mTouchModePref);
        if (ofManifest.designWidth > 0.0f) {
            mSession->domBridge->setDesignViewportWidth(ofManifest.designWidth);
        }
        if (ofManifest.present) {
            mSession->domBridge->setDesignViewportHeight(
                ofManifest.designHeight,
                ofManifest.scaleMode == "fixed-height");
            mSession->domBridge->setImmersiveMode(ofManifest.immersive);
        }

        mRt = JS_NewRuntime();
        mSession->rt = mRt;
        JS_SetMaxStackSize(mRt, mProfile.memory.jsStackLimitBytes);
        JS_SetMemoryLimit(mRt, mProfile.memory.jsHeapLimitBytes);

        mSession->rtOpaque.mainLooper = JQuick::sp<JQuick::Looper>(new JQuick::Looper());
        mSession->rtOpaque.mainHandlerSp = JQuick::sp<JQuick::Handler>(new JQuick::Handler(mSession->rtOpaque.mainLooper));
        mSession->rtOpaque.mainHandler = mSession->rtOpaque.mainHandlerSp.get();
        JS_SetRuntimeOpaque(mRt, &mSession->rtOpaque);
        JS_SetModuleLoaderFunc(mRt, moduleNormalize, moduleLoader, this);
        JS_SetCModulePostInitFunc(mRt, openfalcon::onCModuleInitialized, nullptr);

        mCtx = JS_NewContext(mRt);
        mSession->ctx = mCtx;
        mSession->ctxOpaque.appid = appId;
        mSession->ctxOpaque.workspace = workspaceDir;
        mSession->ctxOpaque.dataDir = dataDir;
        JS_SetContextOpaque(mCtx, &mSession->ctxOpaque);

        {
            JQuick::sp<JQuick::Looper> oldActiveLooper;
            {
                std::lock_guard<std::mutex> lk(mControlMutex);
                mCurrentAppIdCopy = appId;
                mActiveSubEnginePid = 0;
                mActiveSubEngineSockPath.clear();
                oldActiveLooper = std::move(mActiveLooper);
                mActiveLooper = mSession->rtOpaque.mainLooper;
                mAppDataDirCache[appId] = dataDir;
                mAppAliasCache[appId] = appId;
            }
        }
        JQuick::setTopApp(appId);
        JQuick::Looper::setMainLooper(mSession->rtOpaque.mainLooper);
        if (mBackend) mBackend->onActiveDomChanged(mSession->domBridge.get());
        updateKeepScreenOnState();

        // Register system JSAPIs + app's native libs/libjsapi_*.so plugins
        JQuick::clearCModuleLoaders();
        falcon::setJSModuleContext(appId);
        openfalcon::registerCoreSystemJsapis(&mWindow, &mPkgMgr, makeSessionHooks());
        mSession->domBridge->setCoreCModuleLoaders(JQuick::snapshotCModuleLoaders());
        if (mBackend) {
            mBackend->registerSessionJsapis(&mWindow, &mPkgMgr, makeSessionHooks());
        }
        if (precomputedGuardTitle.empty()) {
            mSession->hasNativeJsapi = loadAppNativeLibraries(
                workspaceDir + "/libs", &mSession->loadedPlugins, &mSession->failedPlugins,
                &mSession->failedPluginDiags);
        }
        falcon::setJSModuleContext("");
        if (mSession->hasNativeJsapi) {
            mLastNativePluginAppId = appId;
        }
        auto loadersSnap = JQuick::snapshotCModuleLoaders();
        for (const auto &lkv : loadersSnap) {
            mSession->cmoduleNames.push_back(lkv.first);
        }
        mSession->domBridge->setCModuleLoaders(std::move(loadersSnap));

        JQuick::notifyAppLifecycle(JQuick::LifecycleOnCreate, appId);
        JQuick::notifyAppLifecycle(JQuick::LifecycleOnLaunch, appId);
        JQuick::notifyAppLifecycle(JQuick::LifecycleOnShow, appId);

        mSession->domBridge->attachContext(mCtx, mVueRuntimeJs, appId, workspaceDir, dataDir);
        openfalcon::registerServiceRuntimeGlobals(mCtx);
        registerRuntimeGlobalHooks(mCtx);
        configureSessionEntryGlobals(mCtx, ofManifest);
        if (appId == "8001687764241400" || appId == "8001687764241342") {
            static const char kCalcShuntingShim[] = R"JS(
(function(g) {
  var kPrec = { "+": 1, "-": 1, "*": 2, "/": 2, "u-": 3, "^": 4 };
  if (typeof g.prec !== "function") {
    Object.defineProperty(g, "prec", {
      value: function(op) { return Object.prototype.hasOwnProperty.call(kPrec, op) ? kPrec[op] : 0; },
      writable: true, enumerable: false, configurable: true
    });
  }
  if (typeof g.isRightAssoc !== "function") {
    Object.defineProperty(g, "isRightAssoc", {
      value: function(op) { return op === "^" || op === "u-"; },
      writable: true, enumerable: false, configurable: true
    });
  }
})(globalThis);
)JS";
            JSValue sr = JS_Eval(mCtx, kCalcShuntingShim, sizeof(kCalcShuntingShim) - 1,
                                 "<calc_shunting_shim>", JS_EVAL_TYPE_GLOBAL);
            if (JS_IsException(sr)) {
                JS_FreeValue(mCtx, JS_GetException(mCtx));
            } else {
                mSession->activeShims.push_back("calculator_shunting_yard_shim");
            }
            JS_FreeValue(mCtx, sr);
        }

        // Enforce openfalcon.minApiLevel & openfalcon.requires before executing app bundle
        std::string guardTitle = precomputedGuardTitle;
        std::string guardDetail = precomputedGuardDetail;
        if (!guardTitle.empty()) {
            // Precomputed by sub-engine probe (e.g., missing compat-flutter-v1 or ABI mismatch)
        } else if (ofManifest.minApiLevel > openfalcon::kOpenFalconApiLevel) {
            guardTitle = "请升级 OpenFalcon";
            guardDetail = "「" + appNameForUi + "」需要 OpenFalcon API Level " +
                          std::to_string(ofManifest.minApiLevel) + "（当前为 Level " +
                          std::to_string(openfalcon::kOpenFalconApiLevel) + "）";
        } else {
            const bool gpuOk = mWindow.isGpuAccelerated();
            for (const std::string &reqCap : ofManifest.requiresCapabilities) {
                if (!openfalcon::hasRuntimeCapability(reqCap, gpuOk, mProfile)) {
                    guardTitle = "当前机型不支持此应用";
                    guardDetail = "「" + appNameForUi + "」依赖能力 [" + reqCap + "]，无法在 " +
                                  mProfile.shortModel + " 上运行";
                    break;
                }
            }
        }

        if (!guardTitle.empty()) {
            fprintf(stderr, "[OpenFalcon] Blocked '%s': %s — %s\n",
                    appId.c_str(), guardTitle.c_str(), guardDetail.c_str());
            if (mSession) {
                mSession->bootFailed = true;
                mSession->guardReason = guardTitle + ": " + guardDetail;
            }
            updateLastLaunchSnapshot();
            std::string guardCall =
                "__of_mount_guard_page(\"" + jsonEscapeStr(guardTitle) + "\", \"" +
                jsonEscapeStr(guardDetail) + "\", \"返回桌面\");";
            JSValue gr = JS_Eval(mCtx, guardCall.c_str(), guardCall.size(), "<guard>", JS_EVAL_TYPE_GLOBAL);
            JS_FreeValue(mCtx, gr);
            drainAllLoopersAndJobs();
            mWindow.markDirty();
            syncImeCaptureState();
            return true;
        }

        // Boot app entry
        setCrashBreadcrumb(appId.c_str(), "boot_js", effectiveEntryPage.c_str());
        bool bootExc = false;
        std::string bootCall =
            "__of_boot_app(\"" + jsonEscapeStr(effectiveEntryPage.empty() ? "index" : effectiveEntryPage) + "\");";
        JSValue r = JS_Eval(mCtx, bootCall.c_str(), bootCall.size(), "<boot>", JS_EVAL_TYPE_GLOBAL);
        if (JS_IsException(r)) {
            bootExc = true;
            JSValue exc = JS_GetException(mCtx);
            const char *es = JS_ToCString(mCtx, exc);
            fprintf(stderr, "[OpenFalcon] Boot exception: %s\n", es ? es : "?");
            if (es) JS_FreeCString(mCtx, es);
            JS_FreeValue(mCtx, exc);
        }
        JS_FreeValue(mCtx, r);
        drainAllLoopersAndJobs();
        std::string lastPageErr;
        if (mSession && mCtx) {
            JSValue g = JS_GetGlobalObject(mCtx);
            JSValue bf = JS_GetPropertyStr(mCtx, g, "__of_boot_failed");
            if (bootExc || JS_ToBool(mCtx, bf) > 0) {
                mSession->bootFailed = true;
            }
            JS_FreeValue(mCtx, bf);
            JSValue pe = JS_GetPropertyStr(mCtx, g, "__of_last_page_error");
            if (JS_IsString(pe)) {
                const char *ps = JS_ToCString(mCtx, pe);
                if (ps) { lastPageErr = ps; JS_FreeCString(mCtx, ps); }
            }
            JS_FreeValue(mCtx, pe);
            JS_FreeValue(mCtx, g);
        }
        if (!mIsSubEngine && mSession && mCtx && appId == mHomeAppId &&
            appId != "openpen-home" && appId != mProfile.stockHomeAppId &&
            (mSession->bootFailed || !mSession->domBridge || !mSession->domBridge->activeRoot()) &&
            !resolveBuiltinAppDir("openpen-home").empty()) {
            fprintf(stderr, "[OpenFalcon] Custom launcher '%s' failed to boot; falling back to openpen-home\n",
                    appId.c_str());
            auto prefs = openfalcon::loadShellPrefs(mProfile);
            prefs.selectedHomeAppId = "openpen-home";
            prefs.shellMode = "openfalcon";
            openfalcon::saveShellPrefs(prefs, mProfile);
            openfalcon::applyShellPrefsToProfile(mProfile, prefs);
            openfalcon::setActiveDeviceProfile(mProfile);
            {
                std::lock_guard<std::mutex> lk(mControlMutex);
                mHomeAppId = "openpen-home";
            }
            mWindow.showToast("三方桌面启动异常，已回退默认桌面", 2400);
            return launchApp("openpen-home", "index", /*forceCloseCurrent=*/true, /*recordBackStack=*/false);
        }
        if (!mIsSubEngine && mSession && mCtx && appId == mProfile.topPanelAppId &&
            appId != "openfalcon-sysui" && appId != mProfile.stockTopPanelAppId &&
            (mSession->bootFailed || !mSession->domBridge || !mSession->domBridge->activeRoot()) &&
            !resolveBuiltinAppDir("openfalcon-sysui").empty()) {
            fprintf(stderr, "[OpenFalcon] Custom SysUI '%s' failed to boot; falling back to openfalcon-sysui\n",
                    appId.c_str());
            auto prefs = openfalcon::loadShellPrefs(mProfile);
            prefs.selectedSysUiAppId = "openfalcon-sysui";
            openfalcon::saveShellPrefs(prefs, mProfile);
            openfalcon::applyShellPrefsToProfile(mProfile, prefs);
            openfalcon::setActiveDeviceProfile(mProfile);
            mWindow.showToast("三方 SysUI 启动异常，已回退默认控制中心", 2400);
            return launchApp("openfalcon-sysui", effectiveEntryPage, /*forceCloseCurrent=*/true, /*recordBackStack=*/false);
        }
        if (mSession && mCtx && appId != mHomeAppId &&
            (mSession->bootFailed || !mSession->domBridge || !mSession->domBridge->activeRoot())) {
            std::string fbTitle;
            std::string fbDetail;
            if (!mSession->failedPluginDiags.empty()) {
                fbTitle = mSession->failedPluginDiags.front().uiTitle;
                fbDetail = mSession->failedPluginDiags.front().uiDetail;
            } else {
                fbTitle = "应用启动失败";
                fbDetail = "入口页面 (" + basePage + ") 加载失败" +
                           (lastPageErr.empty() ? std::string("") : (": " + lastPageErr));
            }
            mSession->bootFailed = true;
            mSession->guardReason = fbTitle + ": " + fbDetail;
            fprintf(stderr, "[OpenFalcon] Mounting boot-failure guard for '%s': %s — %s\n",
                    appId.c_str(), fbTitle.c_str(), fbDetail.c_str());
            std::string guardCall =
                "__of_mount_guard_page(\"" + jsonEscapeStr(fbTitle) + "\", \"" +
                jsonEscapeStr(fbDetail) + "\", \"返回桌面\");";
            JSValue gr = JS_Eval(mCtx, guardCall.c_str(), guardCall.size(), "<guard_boot>", JS_EVAL_TYPE_GLOBAL);
            JS_FreeValue(mCtx, gr);
            drainAllLoopersAndJobs();
        }
        updateLastLaunchSnapshot();
        scheduleDeferredLaunchCleanup();
        const bool screenOffAtLaunch = mBackend && mBackend->isScreenOff();
        if (!screenOffAtLaunch && mSession && mSession->domBridge &&
            mSession->domBridge->activeRoot() && mWindow.canPresentFrame(monotonicNowMs())) {
            mSession->domBridge->ensureLayout();
            mWindow.renderAndPresent(mSession->domBridge->activeRoot());
            mWindow.flush();
            mSession->domBridge->flushPostRenderEvents();
            drainForegroundJobs();
        } else {
            mWindow.markDirty();
        }
        for (int svcRound = 0; svcRound < 4 && hasPendingServiceWork(); ++svcRound) {
            checkPendingServicesAndCommands();
            drainAllLoopersAndJobs();
        }
        syncImeCaptureState();
        fprintf(stderr, "[OpenFalcon] Launched '%s' (page='%s') in %lld ms from %s\n",
                appId.c_str(), entryPage.c_str(),
                static_cast<long long>(monotonicNowMs() - launchT0Ms), workspaceDir.c_str());
        return true;
    }

    void runLoop() {
        while (!g_quitSignal) {
            int64_t nextReapMs = reapRetiredSessions(false);
            if (mPendingPkgSync.exchange(false, std::memory_order_acq_rel)) {
                syncPackagesAndNotifyHome();
            }
            drainCustomEnvUpdates();
            drainMainCallbacks();
            drainAidEvents();
            drainPendingHostJsMsgs();
            drainJobs();
            checkPendingServicesAndCommands();
            checkPendingNavigation();

            int64_t now = monotonicNowMs();
            int64_t nextLooperMs = drainAllLoopersAndJobs();
            drainCustomEnvUpdates();
            drainMainCallbacks();
            drainAidEvents();
            drainPendingHostJsMsgs();
            drainJobs();
            checkPendingServicesAndCommands();
            checkPendingNavigation();

            int64_t nextToastMs = mWindow.checkTimers(now);
            int64_t nextPowerMs = mBackend ? mBackend->checkTimers(now) : -1;
            drainCustomEnvUpdates();
            const bool screenOff = mBackend && mBackend->isScreenOff();
            if (screenOff && !mWasScreenOff) {
                mWindow.clearToast();
            } else if (!screenOff && mWasScreenOff) {
                mWindow.markDirty();
            }
            mWasScreenOff = screenOff;
            if (screenOff && mPanelSlide.active) {
                cancelPanelSlide();
            }

            openfalcon::DomBridge *fgDom = activeDom();
            int64_t nextPanelSlideMs = (!screenOff) ? tickPanelSlide(now) : -1;
            fgDom = activeDom();
            int64_t nextAnimMs = (!screenOff && fgDom) ? fgDom->tickAnimations(now) : -1;
            if (!screenOff && fgDom) {
                drainForegroundJobs();
                checkPendingNavigation();
                fgDom = activeDom();
            }

            now = monotonicNowMs();
            if (!screenOff && fgDom &&
                (fgDom->hasPendingPreRenderEvents() || mWindow.isDirty()) &&
                mWindow.canPresentFrame(now)) {
                if (fgDom->hasPendingPreRenderEvents()) {
                    fgDom->flushPreRenderEvents(false);
                    drainForegroundJobs();
                    checkPendingNavigation();
                    fgDom = activeDom();
                }
                if (fgDom) {
                    fgDom->ensureLayout();
                    fgDom->flushPostRenderEvents();
                    drainForegroundJobs();
                    checkPendingNavigation();
                    fgDom = activeDom();
                }

                now = monotonicNowMs();
                if (!screenOff && mWindow.isDirty() && fgDom && mWindow.canPresentFrame(now)) {
                    renderOrCaptureScene(nullptr);
#if !defined(OF_DISPLAY_SHM_PROXY)
                    if (mSession && mSession->subEngine &&
                        mSession->subEngine->kind() == SubEngineKind::FlutterV1) {
                        mSession->subEngine->sendFrameAckIfPending(now);
                    }
#endif
                    fgDom->flushPostRenderEvents();
                    drainForegroundJobs();
                    checkPendingNavigation();
                }
            }
            mWindow.flush();

#if !defined(OF_DISPLAY_SHM_PROXY)
            if (mStockSidecarPrewarmPending) {
                now = monotonicNowMs();
                if (now >= mStockSidecarPrewarmDueMs) {
                    fgDom = activeDom();
                    const bool userBusy = mPanelSlide.active ||
                                          (fgDom && (fgDom->isDraggingHorizontalScroller() ||
                                                     fgDom->isDraggingVerticalScroller() ||
                                                     fgDom->isDraggingSeekbar() ||
                                                     fgDom->hasActiveAnimation()));
                    if (userBusy) {
                        mStockSidecarPrewarmDueMs = now + 350;
                    } else {
                        mStockSidecarPrewarmPending = false;
                        if (ensureStockSidecarAlive(/*waitFirstFrame=*/false) &&
                            mStockSidecar && !(mSession && mSession->isStockSidecarProxy) &&
                            mStockSidecarHiddenSinceMs == 0) {
                            mStockSidecarHiddenSinceMs = now;
                        }
                    }
                }
            }
#endif
            if (mTopPanelPrewarmPending) {
                now = monotonicNowMs();
                if (now >= mTopPanelPrewarmDueMs) {
                    bool servicesIdle = !hasPendingServiceWork();
                    fgDom = activeDom();
                    const bool userBusy = mPanelSlide.active ||
                                          (fgDom && (fgDom->isDraggingHorizontalScroller() ||
                                                     fgDom->isDraggingVerticalScroller() ||
                                                     fgDom->isDraggingSeekbar() ||
                                                     fgDom->hasActiveAnimation()));
                    if (!servicesIdle || userBusy) {
                        mTopPanelPrewarmDueMs = now + 350;
                    } else {
                        mTopPanelPrewarmPending = false;
                        prewarmResidentApp(mProfile.topPanelAppId);
                    }
                }
            }

            if (mDeferredLaunchCleanupPending) {
                now = monotonicNowMs();
                if (now >= mDeferredLaunchCleanupDueMs) {
                    fgDom = activeDom();
                    const bool userBusy = mPanelSlide.active || mWindow.isDirty() ||
                                          hasPendingServiceWork() ||
                                          (fgDom && (fgDom->isDraggingHorizontalScroller() ||
                                                     fgDom->isDraggingVerticalScroller() ||
                                                     fgDom->isDraggingSeekbar() ||
                                                     fgDom->hasActiveAnimation()));
                    if (userBusy) {
                        mDeferredLaunchCleanupDueMs = now + 600;
                    } else {
                        mDeferredLaunchCleanupPending = false;
                        pruneIdleHeadlessServiceSessions(now);
                        mLastIdleMemTrimMs = now;
                        runGcAcrossAllSessions();
                        if (mRt) {
                            JSMemoryUsage imu{};
                            JS_ComputeMemoryUsage(mRt, &imu);
                            mLastIdleGcMallocSize = imu.malloc_size;
                        }
                        trimProcessHeap();
                    }
                }
            }

            now = monotonicNowMs();
            int64_t nextIdleSvcMs = nextIdleHeadlessServiceReapMs(now);
            int timeoutMs = -1;
            auto mergeTimeout = [&](int64_t t) {
                if (t < 0) return;
                int ti = static_cast<int>(std::min<int64_t>(t, 60000));
                if (timeoutMs < 0 || ti < timeoutMs) timeoutMs = ti;
            };
            mergeTimeout(nextLooperMs);
            mergeTimeout(nextPanelSlideMs);
            mergeTimeout(nextAnimMs);
            mergeTimeout(nextToastMs);
            mergeTimeout(nextPowerMs);
            mergeTimeout(nextReapMs);
            mergeTimeout(nextIdleSvcMs);
            if (!mIsSubEngine) {
                mergeTimeout(openfalcon::DeviceHalHub::instance().checkTimers(now));
            }
            mergeTimeout(mWindow.checkTouchTimers(now));
#if !defined(OF_DISPLAY_SHM_PROXY)
            mSubTouchPipe.flushDue(now, [this](openfalcon::TouchPhase ph, float fx, float fy, int64_t ts, uint32_t slot) {
                if (mSession && mSession->subEngine) {
                    mSession->subEngine->sendTouch(ph, fx, fy, ts, slot);
                }
            });
            mergeTimeout(mSubTouchPipe.nextDeadlineMs(now));
#endif
            if (mTopPanelPrewarmPending) {
                mergeTimeout(std::max<int64_t>(0, mTopPanelPrewarmDueMs - now));
            }
#if !defined(OF_DISPLAY_SHM_PROXY)
            if (mStockSidecarPrewarmPending) {
                mergeTimeout(std::max<int64_t>(0, mStockSidecarPrewarmDueMs - now));
            }
            if (mStockSidecar && !(mSession && mSession->isStockSidecarProxy) &&
                !isStockShellModeActive()) {
                if (mStockSidecarHiddenSinceMs == 0) {
                    mStockSidecarHiddenSinceMs = now;
                }
                const int64_t elapsed = now - mStockSidecarHiddenSinceMs;
                if (elapsed >= 45000) {
                    (void)hibernateStockSidecar("openfalcon-shell-idle");
                } else {
                    mergeTimeout(45000 - elapsed);
                }
            }
#endif
            if (mDeferredLaunchCleanupPending) {
                mergeTimeout(std::max<int64_t>(0, mDeferredLaunchCleanupDueMs - now));
            }
            fgDom = activeDom();
            if (!screenOff &&
                (mWindow.isDirty() || (fgDom && fgDom->hasPendingPreRenderEvents()))) {
                mergeTimeout(mWindow.canPresentFrame(now) ? 0 : mWindow.nextFrameWaitMs(now));
            } else if (screenOff && mWindow.isDirty()) {
                mergeTimeout(250);
            }

            std::vector<struct pollfd> pfds;
            int wlFd = mWindow.getDisplayFd();
            if (wlFd >= 0) pfds.push_back(pollfd{wlFd, POLLIN, 0});

            size_t looperFdCount = 0;
            if (mBootstrapLooper.get() &&
                (!mSession || mSession->rtOpaque.mainLooper.get() != mBootstrapLooper.get())) {
                int fd = mBootstrapLooper->getWakeFd();
                if (fd >= 0) {
                    pfds.push_back(pollfd{fd, POLLIN, 0});
                    ++looperFdCount;
                }
            }
            if (mSession && mSession->rtOpaque.mainLooper.get()) {
                int fd = mSession->rtOpaque.mainLooper->getWakeFd();
                if (fd >= 0) {
                    pfds.push_back(pollfd{fd, POLLIN, 0});
                    ++looperFdCount;
                }
            }
            for (const auto &bg : mBackgroundSessions) {
                if (bg && bg->rtOpaque.mainLooper.get()) {
                    int fd = bg->rtOpaque.mainLooper->getWakeFd();
                    if (fd >= 0) {
                        pfds.push_back(pollfd{fd, POLLIN, 0});
                        ++looperFdCount;
                    }
                }
            }

            if (g_quitWakeFd >= 0) pfds.push_back(pollfd{g_quitWakeFd, POLLIN, 0});
            size_t winStartIdx = pfds.size();
            mWindow.appendPollFds(pfds);
            size_t evStartIdx = pfds.size();
            if (mBackend) mBackend->appendPollFds(pfds);
            size_t halStartIdx = pfds.size();
            if (!mIsSubEngine) openfalcon::DeviceHalHub::instance().appendPollFds(pfds);
#if !defined(OF_DISPLAY_SHM_PROXY)
            size_t subEngineIdx = pfds.size();
            int subEngineFd = -1;
            if (mSession && mSession->subEngine) {
                mSession->subEngine->syncRotate180(mWindow.isRotated180());
                if (mSession->subEngine->ipcFd() >= 0) {
                    subEngineFd = mSession->subEngine->ipcFd();
                    pfds.push_back(pollfd{subEngineFd, POLLIN, 0});
                }
            }
            size_t stockSidecarIdx = pfds.size();
            int stockSidecarFd = -1;
            if (mStockSidecar) {
                mStockSidecar->syncRotate180(mWindow.isRotated180());
                if (mStockSidecar->ipcFd() >= 0) {
                    stockSidecarFd = mStockSidecar->ipcFd();
                    pfds.push_back(pollfd{stockSidecarFd, POLLIN, 0});
                }
            }
#endif

            bool preparedWlRead = false;
            if (wlFd >= 0) {
                if (!mWindow.tryPrepareRead()) {
                    if (!mWindow.dispatchPendingOnly()) {
                        fprintf(stderr, "[OpenFalcon] Wayland dispatch error\n");
                        break;
                    }
                    continue;
                }
                preparedWlRead = true;
            }
            int prc = poll(pfds.data(), pfds.size(), timeoutMs);
            if (prc < 0) {
                if (preparedWlRead) mWindow.finishRead(false);
                continue;
            }
            if (prc == 0) {
                if (preparedWlRead) {
                    if (!mWindow.finishRead(false)) {
                        fprintf(stderr, "[OpenFalcon] Wayland dispatch error\n");
                        break;
                    }
                }
                int64_t idleNow = monotonicNowMs();
                (void)mWindow.checkTouchTimers(idleNow);
#if !defined(OF_DISPLAY_SHM_PROXY)
                mSubTouchPipe.flushDue(idleNow, [this](openfalcon::TouchPhase ph, float fx, float fy, int64_t ts, uint32_t slot) {
                    if (mSession && mSession->subEngine) {
                        mSession->subEngine->sendTouch(ph, fx, fy, ts, slot);
                    }
                });
#endif
                fgDom = activeDom();
                const bool idleBusy = fgDom && (fgDom->isDraggingHorizontalScroller() ||
                                                fgDom->isDraggingVerticalScroller() ||
                                                fgDom->isDraggingSeekbar() ||
                                                fgDom->hasActiveAnimation());
                if (!idleBusy && !mWindow.isDirty() && (idleNow - mLastIdleMemTrimMs) >= 15000) {
                    mLastIdleMemTrimMs = idleNow;
#if !defined(OF_DISPLAY_SHM_PROXY)
                    if (mStockSidecar && !(mSession && mSession->isStockSidecarProxy)) {
                        if (!isStockShellModeActive()) {
                            if (mStockSidecarHiddenSinceMs == 0) {
                                mStockSidecarHiddenSinceMs = idleNow;
                            } else if ((idleNow - mStockSidecarHiddenSinceMs) >= 45000) {
                                (void)hibernateStockSidecar("openfalcon-shell-idle");
                            }
                        }
                        const long availKb = readMemAvailableKB();
                        if (mStockSidecar && availKb >= 0 && availKb < 200 * 1024) {
                            (void)hibernateStockSidecar("idle-low-memory");
                        }
                    }
#endif
                    bool reapedSvc = pruneIdleHeadlessServiceSessions(idleNow);
                    if (mRt) {
                        JSMemoryUsage imu{};
                        JS_ComputeMemoryUsage(mRt, &imu);
                        if (reapedSvc || imu.malloc_size != mLastIdleGcMallocSize) {
                            JS_RunGC(mRt);
                            JS_ComputeMemoryUsage(mRt, &imu);
                            mLastIdleGcMallocSize = imu.malloc_size;
                            trimProcessHeap();
                        }
                    } else if (reapedSvc) {
                        trimProcessHeap();
                    }
                }
                continue;
            }

            size_t idx = 0;
            if (wlFd >= 0) {
                if (pfds[idx].revents & (POLLERR | POLLHUP)) {
                    if (preparedWlRead) mWindow.finishRead(false);
                    fprintf(stderr, "[OpenFalcon] Wayland connection closed\n");
                    break;
                }
                if (preparedWlRead) {
                    if (!mWindow.finishRead((pfds[idx].revents & POLLIN) != 0)) {
                        fprintf(stderr, "[OpenFalcon] Wayland dispatch error\n");
                        break;
                    }
                }
                ++idx;
            }
            idx += looperFdCount; // drained at top of loop via drainAllLoopersAndJobs()
            if (g_quitWakeFd >= 0) {
                ++idx;
            }
            mWindow.processPollEvents(pfds, winStartIdx);
            if (mBackend) mBackend->processPollEvents(pfds, evStartIdx);
            if (!mIsSubEngine) openfalcon::DeviceHalHub::instance().processPollEvents(pfds, halStartIdx);
#if !defined(OF_DISPLAY_SHM_PROXY)
            if (mSession && mSession->subEngine) {
                SubEngineHostController *activeSub = mSession->subEngine.get();
                const bool hasSubEv = (subEngineFd >= 0 && subEngineIdx < pfds.size() &&
                                       (pfds[subEngineIdx].revents & (POLLIN | POLLHUP | POLLERR)) != 0);
                if (hasSubEv || activeSub->hasExited()) {
                    bool dirty = false;
                    bool navReq = false;
                    bool navForce = false;
                    std::string toastMsg, navApp, navPage;
                    activeSub->pollEvents(dirty, toastMsg, navReq, navApp, navPage, navForce);
                    if (dirty) mWindow.markDirty();
                    if (!toastMsg.empty()) mWindow.showToast(toastMsg, 2400);

                    auto imeOpens = activeSub->takePendingImeOpens();
                    for (const auto &ireq : imeOpens) {
                        if (!mSession || mSession->subEngine.get() != activeSub) break;
                        cancelActiveSubEngineTouches(monotonicNowMs());
                        mWindow.openIme(
                            ireq.uuid, ireq.text, ireq.placeholder, ireq.maxLen,
                            [this, activeSub](const std::string &id, const std::string &finalText, bool confirmed) {
                                if (mSession && mSession->subEngine && mSession->subEngine.get() == activeSub) {
                                    mSession->subEngine->sendImeResult(id, finalText, confirmed);
                                }
                            },
                            ireq.initialPage);
                    }
                    if (mSession && mSession->subEngine.get() == activeSub) {
                        auto imeCloses = activeSub->takePendingImeCloses();
                        for (const auto &creq : imeCloses) {
                            mWindow.closeIme(creq.uuid, creq.invokeCancel);
                        }
                        if (!imeOpens.empty() || !imeCloses.empty()) {
                            syncImeCaptureState();
                        }
                    }

                    if (mSession && mSession->subEngine.get() == activeSub) {
                        auto rpcs = activeSub->takePendingRpcs();
                        for (const auto &rpc : rpcs) {
                            if (!mSession || mSession->subEngine.get() != activeSub) break;
                            handleSubEngineRpc(activeSub, rpc);
                        }
                    }

                    if (mSession && mSession->subEngine.get() == activeSub) {
                        if (navReq) {
                            std::string nextApp = navApp.empty() ? popPreviousAppOrHome() : navApp;
                            std::string nextPage = navPage.empty() ? "index" : navPage;
                            const bool closeSub = navForce || navApp.empty();
                            launchApp(nextApp, nextPage, /*forceCloseCurrent=*/closeSub, /*recordBackStack=*/!closeSub);
                        } else if (activeSub->hasExited()) {
                            const bool isFlutter = (activeSub->kind() == SubEngineKind::FlutterV1);
                            const bool isNativeGame = (activeSub->kind() == SubEngineKind::NativeGameV1);
                            fprintf(stderr, "[OpenFalcon] %s sub-engine for '%s' exited unexpectedly (status=%d)\n",
                                    isFlutter ? "flutter-v1" : (isNativeGame ? "native-game-v1" : "32-bit"),
                                    mSession->appId.c_str(), activeSub->lastExitStatus());
                            mWindow.showToast(isFlutter ? "Flutter应用已退出"
                                                        : (isNativeGame ? "游戏已退出" : "32位应用已退出"),
                                              2200);
                            launchApp(popPreviousAppOrHome(), "index", /*forceCloseCurrent=*/true, /*recordBackStack=*/false);
                        }
                    }
                }
            }
            if (mStockSidecar) {
                const bool hasStockEv = (stockSidecarFd >= 0 && stockSidecarIdx < pfds.size() &&
                                         (pfds[stockSidecarIdx].revents & (POLLIN | POLLHUP | POLLERR)) != 0);
                if (hasStockEv || mStockSidecar->hasExited()) {
                    bool dirty = false, navReq = false, navForce = false;
                    std::string toastMsg, navApp, navPage;
                    mStockSidecar->pollEvents(dirty, toastMsg, navReq, navApp, navPage, navForce);
                    auto aidEvs = mStockSidecar->takePendingAidEvents();
                    if (!aidEvs.empty()) {
                        {
                            std::lock_guard<std::mutex> lk(mControlMutex);
                            for (auto &it : aidEvs) {
                                mPendingAidEvents.push_back(std::move(it));
                            }
                        }
                        wakeMainLooper();
                    }
                    if (dirty && mSession && mSession->isStockSidecarProxy) {
                        syncStockSidecarCanvas();
                        mWindow.markDirty();
                    }
                    if (!toastMsg.empty()) {
                        mWindow.showToast(toastMsg, 2400);
                    }
                    if (navReq) {
                        if (navPage == "__stock_destroyed__") {
                            if (!navApp.empty() && navApp != mProfile.stockHomeAppId) {
                                eraseFromBackStack(navApp);
                                for (size_t i = 0; i < mBackgroundSessions.size(); ++i) {
                                    if (mBackgroundSessions[i] &&
                                        mBackgroundSessions[i]->isStockSidecarProxy &&
                                        mBackgroundSessions[i]->appId == navApp) {
                                        auto deadBg = std::move(mBackgroundSessions[i]);
                                        mBackgroundSessions.erase(
                                            mBackgroundSessions.begin() + static_cast<std::ptrdiff_t>(i));
                                        destroySession(std::move(deadBg), /*skipRemoteClose=*/true);
                                        break;
                                    }
                                }
                                if (mSession && mSession->isStockSidecarProxy && mSession->appId == navApp) {
                                    mSession->stockSidecarDestroyed = true;
                                }
                            }
                        } else {
                            if (mBackend && mBackend->isScreenOff()) {
                                mBackend->setScreenOff(false);
                            }
                            if (navPage == "__stock_resumed__") {
                                const bool isBgStockDaemon = isBackgroundOrOverlayStockApp(navApp);
                                const bool withinBgCloseWindow =
                                    !(mSession && mSession->isStockSidecarProxy) &&
                                    mLastBgStockCloseMs > 0 &&
                                    (monotonicNowMs() - mLastBgStockCloseMs) < 1500;
                                if ((isBgStockDaemon || withinBgCloseWindow) &&
                                    !(mSession && mSession->isStockSidecarProxy && mCurrentAppId == navApp)) {
                                    if (!(mSession && mSession->isStockSidecarProxy) && mStockSidecar) {
                                        mStockSidecar->sendLifecycleShow(false);
                                        if (mStockSidecarHiddenSinceMs == 0) {
                                            mStockSidecarHiddenSinceMs = monotonicNowMs();
                                        }
                                    }
                                } else if (!navApp.empty() && shouldCaptureImeOcr()) {
                                    if (mStockSidecar) {
                                        mStockSidecar->sendLifecycleShow(false);
                                        if (mStockSidecarHiddenSinceMs == 0) {
                                            mStockSidecarHiddenSinceMs = monotonicNowMs();
                                        }
                                        mStockSidecar->sendSetImeCapture(true);
                                    }
                                } else if (!navApp.empty() &&
                                           !(mSession && mSession->isStockSidecarProxy && mCurrentAppId == navApp)) {
                                    bool wantStock = false;
                                    openfalcon::MiniAppInfo inf;
                                    if (findAppFast(navApp, inf) && !inf.pkgDir.empty()) {
                                        wantStock = shouldRouteAppToStockSidecar(
                                            navApp, inf.pkgDir, openfalcon::parseAppOpenFalconManifest(inf.pkgDir));
                                    } else {
                                        wantStock = shouldRouteAppToStockSidecar(
                                            navApp, "", openfalcon::AppOpenFalconManifest{});
                                    }
                                    if (!mProfile.stockHomeAppId.empty() && navApp == mProfile.stockHomeAppId &&
                                        mSession && mSession->isStockSidecarProxy &&
                                        mCurrentAppId != mProfile.stockHomeAppId &&
                                        !mAppBackStack.empty() && mAppBackStack.back() != mProfile.stockHomeAppId) {
                                        if (mStockSidecar) {
                                            mStockSidecar->sendLifecycleShow(false);
                                            if (mStockSidecarHiddenSinceMs == 0) {
                                                mStockSidecarHiddenSinceMs = monotonicNowMs();
                                            }
                                        }
                                        std::string prevApp = popPreviousAppOrHome();
                                        fprintf(stderr,
                                                "[OpenFalcon] Stock app '%s' finished to stock home; returning to '%s'\n",
                                                mCurrentAppId.c_str(), prevApp.c_str());
                                        launchApp(prevApp, "index",
                                                  /*forceCloseCurrent=*/true,
                                                  /*recordBackStack=*/false);
                                    } else if (!wantStock) {
                                        if (mStockSidecar) {
                                            mStockSidecar->sendCloseStockApp(navApp, true);
                                            mStockSidecar->sendLifecycleShow(false);
                                            if (mStockSidecarHiddenSinceMs == 0) {
                                                mStockSidecarHiddenSinceMs = monotonicNowMs();
                                            }
                                        }
                                        launchApp(navApp, "index",
                                                  /*forceCloseCurrent=*/false,
                                                  /*recordBackStack=*/(mCurrentAppId == mHomeAppId));
                                    } else {
                                        launchApp(navApp, "__stock_resumed__",
                                                  /*forceCloseCurrent=*/false,
                                                  /*recordBackStack=*/(mCurrentAppId == mHomeAppId));
                                    }
                                }
                            } else {
                                std::string target = navApp.empty() ? popPreviousAppOrHome() : navApp;
                                std::string pg = navPage.empty() ? std::string("index") : navPage;
                                const bool isSysUiTarget =
                                    (target == "openfalcon-sysui" ||
                                     (!mProfile.topPanelAppId.empty() && target == mProfile.topPanelAppId));
                                const bool stockInFg = (mSession && mSession->isStockSidecarProxy);
                                if (isSysUiTarget && !stockInFg) {
                                    fprintf(stderr,
                                            "[OpenFalcon] Ignored unsolicited stock sidecar panel nav '%s' while '%s' is foreground\n",
                                            target.c_str(), mCurrentAppId.c_str());
                                } else {
                                    launchApp(target, pg, /*forceCloseCurrent=*/navForce, /*recordBackStack=*/!navForce);
                                }
                            }
                        }
                    } else if (mStockSidecar->hasExited()) {
                        fprintf(stderr, "[OpenFalcon] StockFalcon sidecar exited unexpectedly (status=%d)\n",
                                mStockSidecar->lastExitStatus());
                        mStockSidecarHiddenSinceMs = 0;
                        detachAllStockSidecarSurfaces(/*markNonHomeDestroyed=*/true);
                        mStockSidecar->shutdown();
                        mStockSidecar.reset();
                        if (mSession && mSession->isStockSidecarProxy) {
                            mWindow.showToast("原厂引擎已重启", 2000);
                            launchApp(popPreviousAppOrHome(), "index",
                                      /*forceCloseCurrent=*/true, /*recordBackStack=*/false);
                        }
                        const bool heavyFg =
                            mSession && mSession->subEngine &&
                            (mSession->subEngine->kind() == SubEngineKind::FlutterV1 ||
                             mSession->subEngine->kind() == SubEngineKind::NativeGameV1);
                        if (!mIsSubEngine && mProfile.quirks.useStockFalconSidecar &&
                            isStockShellModeActive() && !heavyFg) {
                            mStockSidecarPrewarmPending = true;
                            mStockSidecarPrewarmDueMs = monotonicNowMs() + 1500;
                        }
                    }
                }
            }
#endif
        }
    }

private:
    struct JsSession {
        std::string appId;
        std::string workspaceDir;
        std::string dataDir;
        openfalcon::AppOpenFalconManifest ofManifest;
        JSRuntime *rt = nullptr;
        JSContext *ctx = nullptr;
        JQuick::RuntimeOpaque rtOpaque;
        JQuick::AppContextOpaque ctxOpaque;
        std::unique_ptr<openfalcon::DomBridge> domBridge;
        int64_t lastActiveMs = 0;
        int64_t backgroundSinceMs = 0;
        int reapAttempts = 0;
        int64_t nextReapMs = 0;
        bool hasNativeJsapi = false;
        bool keepContextShell = false;
        bool shellCompacted = false;
        bool bootFailed = false;
        bool hasActiveServices = false;
        bool isStockSidecarProxy = false;
        bool stockSidecarDestroyed = false;
        int stockCanvasNodeId = 0;
        std::set<std::string> activeServices;
        std::vector<std::string> loadedPlugins;
        std::vector<std::string> failedPlugins;
        std::vector<FailedPluginDiag> failedPluginDiags;
        std::string guardReason;
        std::vector<std::string> activeShims;
        std::vector<std::string> cmoduleNames;
#if !defined(OF_DISPLAY_SHM_PROXY)
        std::unique_ptr<SubEngineHostController> subEngine;
#endif
    };

    static void configureSessionEntryGlobals(JSContext *ctx,
                                             const openfalcon::AppOpenFalconManifest &ofManifest) {
        if (!ctx) return;
        std::string entrySpec = "./app.js";
        std::string baseDir = "./";
        if (!ofManifest.entry.empty()) {
            entrySpec = "./" + ofManifest.entry;
            size_t sl = ofManifest.entry.rfind('/');
            if (sl != std::string::npos) {
                baseDir = "./" + ofManifest.entry.substr(0, sl + 1);
            }
        }
        JSValue g = JS_GetGlobalObject(ctx);
        JS_SetPropertyStr(ctx, g, "__of_app_entry", JS_NewString(ctx, entrySpec.c_str()));
        JS_SetPropertyStr(ctx, g, "__of_entry_base_dir", JS_NewString(ctx, baseDir.c_str()));
        JS_FreeValue(ctx, g);
    }

    static bool isProcessAlsaPlaybackRunning() {
        const pid_t selfPid = getpid();
        for (const char *p : {"/proc/asound/card0/pcm0p/sub0/status",
                              "/proc/asound/card1/pcm0p/sub0/status"}) {
            std::ifstream ifs(p);
            if (!ifs) continue;
            bool running = false;
            pid_t ownerPid = -1;
            std::string line;
            while (std::getline(ifs, line)) {
                if (line.find("state:") != std::string::npos &&
                    line.find("RUNNING") != std::string::npos) {
                    running = true;
                } else if (line.find("owner_pid") != std::string::npos) {
                    size_t col = line.find(':');
                    if (col != std::string::npos) {
                        ownerPid = static_cast<pid_t>(std::atoi(line.c_str() + col + 1));
                    }
                }
            }
            if (running && (ownerPid <= 0 || ownerPid == selfPid)) {
                return true;
            }
        }
        return false;
    }

    bool isProtectedResidentApp(const std::string &appId) const {
        if (appId.empty()) return false;
        if (appId == mHomeAppId) return true;
        if (appId == "openpen-home" && !mHomeAppDir.empty()) return true;
        const auto prefs = openfalcon::loadShellPrefs(mProfile);
        if (appId == prefs.selectedHomeAppId || appId == prefs.selectedSysUiAppId) return true;
        return mProfile.isProtectedResidentApp(appId);
    }

    bool isShellOrOverlayApp(const std::string &appId) const {
        if (appId.empty()) return true;
        const auto prefs = openfalcon::loadShellPrefs(mProfile);
        if (appId == mHomeAppId || appId == "openpen-home" || appId == "openfalcon-sysui" ||
            appId == prefs.selectedHomeAppId || appId == prefs.selectedSysUiAppId ||
            (!mProfile.stockHomeAppId.empty() && appId == mProfile.stockHomeAppId) ||
            (!mProfile.stockTopPanelAppId.empty() && appId == mProfile.stockTopPanelAppId) ||
            appId == "8080222437664451" || appId == "8080222501178405" ||
            appId == "8080282888534774" || appId == "8001666679481944") {
            return true;
        }
        if (const JsSession *live = findLiveSession(appId)) {
            if (live->ofManifest.isShellProviderRole()) return true;
        }
        return mProfile.isProtectedResidentApp(appId);
    }

    template <typename Fn>
    void withSessionLooperScope(JsSession *sess, Fn &&fn) {
        JQuick::sp<JQuick::Looper> prevLooper = JQuick::Looper::getMainLooper();
        if (sess && sess->rtOpaque.mainLooper.get()) {
            JQuick::Looper::setMainLooper(sess->rtOpaque.mainLooper);
        }
        fn();
        JQuick::sp<JQuick::Looper> restoreLooper =
            (mSession && mSession->rtOpaque.mainLooper.get()) ? mSession->rtOpaque.mainLooper : prevLooper;
        JQuick::Looper::setMainLooper(restoreLooper);
    }

    void closeUiPagesKeepServices(JsSession *s) {
        if (!s) return;
        if (mWindow.isImeActive() && s == mSession.get()) {
            mWindow.closeIme("", false);
        }
        if (mBackend) mBackend->onSessionClosing(s->domBridge.get(), s->appId);
        if (s->ctx) {
            withSessionLooperScope(s, [&]() {
                const char *closeJs =
                    "if (typeof __of_close_all_pages_keep_services === 'function') "
                    "__of_close_all_pages_keep_services();";
                JSValue r = JS_Eval(s->ctx, closeJs, strlen(closeJs), "<close_pages>", JS_EVAL_TYPE_GLOBAL);
                JS_FreeValue(s->ctx, r);
                drainRuntimeJobs(s->rt);
            });
        }
        if (s->domBridge) {
            s->domBridge->setActiveRoot(0);
            s->domBridge->setForeground(false);
            s->domBridge->flushKvStoreNow();
        }
        if (!s->appId.empty()) {
            JQuick::notifyAppLifecycle(JQuick::LifecycleOnHide, s->appId);
        }
        if (s->rt) JS_RunGC(s->rt);
        trimProcessHeap();
    }

    bool hasLiveSession(const std::string &appId) const {
        if (appId.empty()) return false;
        if (mSession && mSession->appId == appId) return true;
        for (const auto &bg : mBackgroundSessions) {
            if (bg && bg->appId == appId) return true;
        }
        return false;
    }

    bool isAppPlayingAudio(const std::string &appId) const {
        if (appId.empty() || appId == mHomeAppId) return false;
        if (openfalcon::MediaSessionManager::instance().isAppPlaying(appId)) {
            return true;
        }
        if (openfalcon::HostAudioMixer::instance().isAppOutputtingAudio(appId)) {
            return true;
        }
        if (mBackend) {
            auto st = mBackend->queryAudioStatus();
            if (st.playing) {
                return st.appId == appId;
            }
        }
        if (appId == mLastNativePluginAppId && hasLiveSession(appId)) {
            return isProcessAlsaPlaybackRunning();
        }
        return false;
    }

    openfalcon::DomBridge *activeDom() const {
        return mSession ? mSession->domBridge.get() : nullptr;
    }

    int maxPinnedKeepAliveApps() const {
        if (mProfile.memory.maxIdleBackgroundApps >= 2) return 4;
        if (mProfile.memory.maxIdleBackgroundApps == 1) return 2;
        return 1;
    }

    bool isUserKeepAlivePinned(const std::string &appId) const {
        if (appId.empty()) return false;
        std::lock_guard<std::mutex> lk(mControlMutex);
        return std::find(mPinnedKeepAliveApps.begin(), mPinnedKeepAliveApps.end(), appId) != mPinnedKeepAliveApps.end();
    }

    std::vector<std::string> listUserKeepAlivePinned() const {
        std::lock_guard<std::mutex> lk(mControlMutex);
        return mPinnedKeepAliveApps;
    }

    bool setUserKeepAlivePinned(const std::string &appId, bool pinned, std::string &outErr) {
        if (appId.empty()) {
            outErr = "empty_appid";
            return false;
        }
        if (pinned && isShellOrOverlayApp(appId)) {
            outErr = "cannot_pin_system_shell";
            return false;
        }
        std::vector<std::string> snapshot;
        {
            std::lock_guard<std::mutex> lk(mControlMutex);
            auto it = std::find(mPinnedKeepAliveApps.begin(), mPinnedKeepAliveApps.end(), appId);
            if (pinned) {
                if (it == mPinnedKeepAliveApps.end()) {
                    const int limit = maxPinnedKeepAliveApps();
                    if (static_cast<int>(mPinnedKeepAliveApps.size()) >= limit) {
                        outErr = "max_pinned_reached";
                        return false;
                    }
                    mPinnedKeepAliveApps.push_back(appId);
                }
            } else {
                if (it != mPinnedKeepAliveApps.end()) {
                    mPinnedKeepAliveApps.erase(it);
                }
            }
            snapshot = mPinnedKeepAliveApps;
        }
        auto prefs = openfalcon::loadShellPrefs(mProfile);
        prefs.pinnedApps = snapshot;
        (void)openfalcon::saveShellPrefs(prefs, mProfile);
        return true;
    }

    openfalcon::SystemSessionHooks makeSessionHooks() {
        openfalcon::SystemSessionHooks hooks;
        hooks.listRunningApps = [this]() {
            std::vector<openfalcon::RunningAppStatus> out;
            const auto ms = openfalcon::MediaSessionManager::instance().currentSession();
            auto fill = [&](const JsSession *s, bool fg) {
                openfalcon::RunningAppStatus st;
                st.appId = s->appId;
                st.foreground = fg;
                st.playingAudio = isAppPlayingAudio(s->appId);
                st.pausedAudio = !st.playingAudio && ms.active && ms.paused && ms.appId == s->appId;
                st.pinned = isUserKeepAlivePinned(s->appId);
                st.hasActiveServices = s->hasActiveServices;
                st.backgroundSinceMs = fg ? 0 : s->backgroundSinceMs;
                if (s->rt) {
                    JSMemoryUsage mu{};
                    JS_ComputeMemoryUsage(s->rt, &mu);
                    st.jsHeapBytes = mu.memory_used_size;
                }
                return st;
            };
            if (mSession && !mSession->appId.empty() && !isShellOrOverlayApp(mSession->appId)) {
                out.push_back(fill(mSession.get(), true));
            }
            for (auto it = mBackgroundSessions.rbegin(); it != mBackgroundSessions.rend(); ++it) {
                const auto &bg = *it;
                if (!bg || bg->appId.empty() || isShellOrOverlayApp(bg->appId)) continue;
                if (!bg->domBridge || !bg->domBridge->activeRoot()) continue;
                out.push_back(fill(bg.get(), false));
            }
            return out;
        };
        hooks.listPinnedApps = [this]() {
            return listUserKeepAlivePinned();
        };
        hooks.isAppPinned = [this](const std::string &targetAppId) {
            return isUserKeepAlivePinned(targetAppId);
        };
        hooks.setAppPinned = [this](const std::string &targetAppId, bool pinned, std::string &outErr) {
            return setUserKeepAlivePinned(targetAppId, pinned, outErr);
        };
        hooks.getMaxPinnedApps = [this]() {
            return maxPinnedKeepAliveApps();
        };
        hooks.stopApp = [this](const std::string &targetAppId) {
            return stopAppById(targetAppId);
        };
        hooks.stopAudioForApp = [this](const std::string &targetAppId) {
            if (mBackend) mBackend->stopAudioForApp(targetAppId);
            openfalcon::AudioPlayerEngine::instance().stopForApp(targetAppId);
            openfalcon::closeWebSocketsForApp(targetAppId);
            openfalcon::MediaSessionManager::instance().clearSession(targetAppId);
        };
        hooks.queryAudioStatus = [this]() {
            openfalcon::SessionAudioSnapshot snap;
            auto ms = openfalcon::MediaSessionManager::instance().currentSession();
            if (ms.active) {
                snap.active = true;
                snap.playing = ms.playing;
                snap.paused = ms.paused;
                snap.appId = ms.appId;
                snap.positionMs = ms.estimatedPositionMs();
                snap.rate = ms.rate;
                return snap;
            }
            if (mBackend) {
                auto st = mBackend->queryAudioStatus();
                snap.active = st.active;
                snap.playing = st.playing;
                snap.paused = st.paused;
                snap.appId = st.appId;
                snap.uuid = st.uuid;
                snap.positionMs = st.positionMs;
                snap.rate = st.rate;
            }
            return snap;
        };
        hooks.normalizeServiceUrl = [this](const std::string &rawUrl) {
            return normalizeServiceUrl(rawUrl);
        };
        hooks.requestStartService = [this](const std::string &serviceKey) {
            enqueueStartService(serviceKey);
        };
        hooks.requestStopService = [this](const std::string &serviceKey) {
            if (serviceKey.empty()) return;
            {
                std::lock_guard<std::mutex> lk(mControlMutex);
                if (std::find(mPendingFinishedServices.begin(), mPendingFinishedServices.end(), serviceKey) ==
                    mPendingFinishedServices.end()) {
                    mPendingFinishedServices.push_back(serviceKey);
                }
            }
            wakeMainLooper();
        };
        hooks.scheduleProxyConnected = [this](uint64_t proxyId) {
            {
                std::lock_guard<std::mutex> lk(mControlMutex);
                mPendingProxyConnects.push_back(proxyId);
            }
            wakeMainLooper();
        };
        hooks.dispatchServiceCommand = [this](const std::string &serviceKey, int32_t reqId,
                                              const std::string &action, const std::string &paramsJson) {
            {
                std::lock_guard<std::mutex> lk(mControlMutex);
                mPendingServiceCommands.push_back({serviceKey, reqId, action, paramsJson});
            }
            wakeMainLooper();
        };
        hooks.notifyServiceLinkState = [this](const std::string &serviceKey, bool connected) {
            std::string appId, svcName;
            if (!parseServiceKey(serviceKey, appId, svcName)) return;
            JsSession *sess = findLiveSession(appId);
            if (!sess || !sess->ctx || sess->activeServices.count(serviceKey) == 0) return;
            sess->lastActiveMs = monotonicNowMs();
            setCrashBreadcrumb(appId.c_str(), "svc_link", connected ? "connect" : "disconnect");
            withSessionLooperScope(sess, [&]() {
                std::string js = "__of_dispatch_service_link('" + jsonEscapeStr(serviceKey) + "'," +
                                 (connected ? "true" : "false") + ");";
                JSValue r = JS_Eval(sess->ctx, js.c_str(), js.size(), "<svc_link>", JS_EVAL_TYPE_GLOBAL);
                JS_FreeValue(sess->ctx, r);
                if (sess->rt) drainRuntimeJobs(sess->rt);
            });
        };
        hooks.getShellMode = [this]() {
            if (!mProfile.stockHomeAppId.empty() && mHomeAppId == mProfile.stockHomeAppId) {
                return std::string("stock");
            }
            const auto prefs = openfalcon::loadShellPrefs(mProfile);
            return (prefs.shellMode == "stock" && !mProfile.stockHomeAppId.empty())
                       ? std::string("stock")
                       : std::string("openfalcon");
        };
        hooks.setShellMode = [this](const std::string &mode) {
            postMainCallback([this, mode]() { setShellModeOnMain(mode); });
            return true;
        };
        hooks.getTouchMode = [this]() {
            return std::string(openfalcon::touchModePrefToString(mTouchModePref));
        };
        hooks.setTouchMode = [this](const std::string &mode) {
            postMainCallback([this, mode]() { setTouchModeOnMain(mode); });
            return true;
        };
        hooks.getEffectiveTouchProfile = [this]() {
            return std::string(openfalcon::touchProfileKindToString(resolveEffectiveTouchProfile()));
        };
        hooks.getShellConfig = [this]() {
            return buildShellConfigSnapshot();
        };
        hooks.selectHomeApp = [this](const std::string &appId, bool activateNow) {
            postMainCallback([this, appId, activateNow]() { (void)selectHomeAppOnMain(appId, activateNow); });
            return true;
        };
        hooks.selectSysUiApp = [this](const std::string &appId) {
            postMainCallback([this, appId]() { (void)selectSysUiAppOnMain(appId); });
            return true;
        };
        hooks.openControlShade = [this]() {
            std::string sysUiId, shadePage;
            if (!resolveSysUiTarget("shade", false, sysUiId, shadePage)) return false;
            postMainCallback([this, sysUiId, shadePage]() {
                if (!sysUiId.empty() && mCurrentAppId != sysUiId) {
                    launchApp(sysUiId, shadePage, false, true);
                }
            });
            return true;
        };
        hooks.closeControlShade = [this]() {
            if (mProfile.topPanelAppId.empty()) return false;
            postMainCallback([this]() { startAutoCloseTopPanel(); });
            return true;
        };
        hooks.getHomeAppId = [this]() {
            std::lock_guard<std::mutex> lk(mControlMutex);
            return mHomeAppId;
        };
        hooks.getTopPanelAppId = [this]() {
            return mProfile.topPanelAppId;
        };
        hooks.getStockSettingsAppId = [this]() {
            return resolveStockSettingsAppId();
        };
        hooks.goHome = [this]() {
            postMainCallback([this]() {
                std::string homeTarget;
                {
                    std::lock_guard<std::mutex> lk(mControlMutex);
                    homeTarget = mHomeAppId;
                }
                if (homeTarget.empty()) {
                    homeTarget = openfalcon::loadShellPrefs(mProfile).selectedHomeAppId;
                }
                if (homeTarget.empty()) homeTarget = "openpen-home";
                launchApp(homeTarget, "index", /*forceCloseCurrent=*/false, /*recordBackStack=*/false);
            });
            return true;
        };
        hooks.openMultitasking = [this]() {
            postMainCallback([this]() {
                std::string sysUiId, tasksPage;
                if (resolveSysUiTarget("tasks", false, sysUiId, tasksPage)) {
                    launchApp(sysUiId, tasksPage, /*forceCloseCurrent=*/false, /*recordBackStack=*/true);
                }
            });
            return true;
        };
        hooks.openSystemSettings = [this](const std::string &tab) {
            postMainCallback([this, tab]() {
                std::string sysUiId, settingsPage;
                if (resolveSysUiTarget("settings", false, sysUiId, settingsPage)) {
                    std::string page = tab.empty() ? settingsPage : (settingsPage + "?tab=" + tab);
                    launchApp(sysUiId, page, /*forceCloseCurrent=*/false, /*recordBackStack=*/true);
                }
            });
            return true;
        };
        hooks.openBuiltinSystemSettings = [this](const std::string &tab) {
            postMainCallback([this, tab]() {
                std::string sysUiId, settingsPage;
                if (resolveSysUiTarget("settings", true, sysUiId, settingsPage)) {
                    std::string page = tab.empty() ? settingsPage : (settingsPage + "?tab=" + tab);
                    launchApp(sysUiId, page, /*forceCloseCurrent=*/false, /*recordBackStack=*/true);
                }
            });
            return true;
        };
        hooks.checkShellPermission = [this](const std::string &callerAppId,
                                            const std::string &perm,
                                            const std::string &apiName) {
            return checkCallerShellPermission(callerAppId, perm, apiName);
        };
        hooks.openStockSettings = [this](const std::string &page) {
            std::string normPage = (page.empty() || page == "index") ? std::string("index?explicit=1") : page;
            postMainCallback([this, normPage]() {
                std::string sid = resolveStockSettingsAppId();
                if (!sid.empty()) {
                    launchApp(sid, normPage, /*forceCloseCurrent=*/false, /*recordBackStack=*/true);
                }
            });
            return true;
        };
        hooks.isStockSidecarAvailable = [this]() {
            return !mIsSubEngine && mProfile.quirks.useStockFalconSidecar;
        };
        hooks.onAppRuntimePolicyChanged = [this](const std::string &changedAppId) {
            postMainCallback([this, changedAppId]() {
                openfalcon::setActiveGuardrailAppContext(
                    mCurrentAppId,
                    openfalcon::resolveEffectiveGuardrailMode(mCurrentAppId),
                    openfalcon::getRuntimeGuardrailPolicy().categoryFlags);
#if !defined(OF_DISPLAY_SHM_PROXY)
                syncGuardrailPolicyToSidecar();
                if (!changedAppId.empty()) {
                    openfalcon::MiniAppInfo info;
                    if (findAppFast(changedAppId, info) && !info.pkgDir.empty()) {
                        auto ofm = openfalcon::parseAppOpenFalconManifest(info.pkgDir);
                        const bool wantStock = shouldRouteAppToStockSidecar(changedAppId, info.pkgDir, ofm);
                        if (JsSession *live = findLiveSession(changedAppId)) {
                            if (live->isStockSidecarProxy != wantStock) {
                                if (live->isStockSidecarProxy && mStockSidecar) {
                                    if (!(mSession && mSession->isStockSidecarProxy)) {
                                        mLastBgStockCloseMs = monotonicNowMs();
                                    }
                                    mStockSidecar->sendCloseStockApp(changedAppId, true);
                                }
                                stopAppById(changedAppId);
                            }
                        } else if (!wantStock && mStockSidecar) {
                            if (!(mSession && mSession->isStockSidecarProxy)) {
                                mLastBgStockCloseMs = monotonicNowMs();
                            }
                            mStockSidecar->sendCloseStockApp(changedAppId, true);
                        }
                    }
                }
#else
                (void)changedAppId;
#endif
            });
        };
        hooks.setKeepScreenOn = [this](const std::string &callerAppId, bool keepOn) {
            std::string app = callerAppId.empty() ? mCurrentAppId : callerAppId;
            if (app.empty()) return false;
            if (keepOn) mKeepScreenOnApps.insert(app);
            else mKeepScreenOnApps.erase(app);
            updateKeepScreenOnState();
            return true;
        };
        hooks.isKeepScreenOn = [this](const std::string &callerAppId) {
            std::string app = callerAppId.empty() ? mCurrentAppId : callerAppId;
            return !app.empty() && mKeepScreenOnApps.count(app) > 0;
        };
        hooks.inspectAppDom = [this](const std::string &targetAppId) -> std::string {
            std::string resp;
            runOnMainThreadTimed([&]() {
                openfalcon::DomBridge *dom = nullptr;
                std::string resolvedApp = targetAppId.empty() ? mCurrentAppId : resolveAppAlias(targetAppId);
                if (targetAppId.empty() || (mSession && mSession->appId == resolvedApp)) {
                    dom = activeDom();
                    if (mSession) resolvedApp = mSession->appId;
                } else if (JsSession *sess = findLiveSession(resolvedApp)) {
                    dom = sess->domBridge.get();
                }
                resp = serializeDomTreeJson(dom, resolvedApp, true);
            });
            return resp.empty() ? "{\"ret\":0,\"code\":0,\"root\":null,\"overflowNodes\":[]}" : resp;
        };
        hooks.captureViewport = [this](const std::string &outPath) -> bool {
            if (outPath.empty()) return false;
            bool ok = false;
            runOnMainThreadTimed([&]() {
                ok = renderOrCaptureScene(&outPath);
            });
            return ok;
        };
        hooks.setVerboseJsLogs = [this](bool enabled) {
            openfalcon::setVerboseJsLogEnabled(enabled);
            runOnMainThreadTimed([&]() {
                auto syncCtx = [&](JSContext *c) {
                    if (!c) return;
                    JSValue g = JS_GetGlobalObject(c);
                    JS_SetPropertyStr(c, g, "__of_js_log_verbose", JS_NewBool(c, enabled));
                    JS_FreeValue(c, g);
                };
                if (mSession) syncCtx(mSession->ctx);
                for (const auto &bg : mBackgroundSessions) {
                    if (bg) syncCtx(bg->ctx);
                }
            });
        };
        hooks.emitBroadcast = [this](const std::string &senderAppId,
                                     const std::string &action,
                                     const std::string &payloadJson) {
            if (action.empty()) return;
            postMainCallback([this, senderAppId, action, payloadJson]() {
                std::vector<JsSession *> targets;
                if (mSession && mSession->ctx) targets.push_back(mSession.get());
                for (const auto &bg : mBackgroundSessions) {
                    if (bg && bg->ctx) targets.push_back(bg.get());
                }
                for (JsSession *sess : targets) {
                    if (!isLiveSession(sess) || !sess->ctx) continue;
                    withSessionLooperScope(sess, [&]() {
                        (void)openfalcon::dispatchBroadcastToJs(sess->ctx, senderAppId, action, payloadJson);
                        if (isLiveSession(sess) && sess->rt) drainRuntimeJobs(sess->rt);
                    });
                }
            });
        };
        hooks.queryIntentHandlersJson = [this](const std::string &callerAppId,
                                               const std::string &reqJson) -> std::string {
            std::string callersWs, callersData;
            if (JsSession *cs = findLiveSession(callerAppId)) {
                callersWs = cs->workspaceDir;
                callersData = cs->dataDir;
            }
            openfalcon::IntentRequestSpec req;
            std::string err;
            if (!openfalcon::IntentBroker::parseIntentRequestJson(
                    callerAppId, callersWs, callersData, reqJson, req, err)) {
                return "[]";
            }
            if (openfalcon::hasStockPackageBridgeChangedOnDisk()) {
                mPkgMgr.invalidateCache();
                openfalcon::reloadStockPackageBridge();
            }
            TempJsParser tmpParser;
            JSContext *parseCtx = mCtx ? mCtx : tmpParser.ctx;
            auto installed = mPkgMgr.listInstalledApps(parseCtx, true);
            auto cands = openfalcon::IntentBroker::instance().queryMatchingHandlers(req, installed);
            return openfalcon::IntentBroker::candidatesToJson(cands);
        };
        hooks.startIntentAsync = [this](const std::string &callerAppId,
                                        const std::string &reqJson,
                                        int64_t promiseTicket) {
            postMainCallback([this, callerAppId, reqJson, promiseTicket]() {
                handleStartIntentOnMain(callerAppId, reqJson, promiseTicket);
            });
        };
        hooks.finishIntentResult = [this](const std::string &calleeAppId,
                                          const std::string &resultJson) -> bool {
            openfalcon::PendingIntentResultCall call;
            if (!openfalcon::IntentBroker::instance().takePendingResultForCallee(calleeAppId, call)) {
                return false;
            }
            std::string calleeWs, calleeData;
            if (JsSession *cs = findLiveSession(calleeAppId)) {
                calleeWs = cs->workspaceDir;
                calleeData = cs->dataDir;
            }
            std::string finalJson;
            (void)openfalcon::IntentBroker::instance().prepareResultUriForCaller(
                calleeAppId, calleeWs, calleeData, call.callerAppId, resultJson,
                /*grantWrite=*/true, /*allowPersist=*/true, finalJson);
            postMainCallback([this, call, finalJson]() {
                if (mCurrentAppId == call.targetAppId && !call.callerAppId.empty() &&
                    call.callerAppId != mCurrentAppId) {
                    std::string backTarget = popPreviousAppOrHome();
                    if (backTarget != call.callerAppId && hasLiveSession(call.callerAppId)) {
                        backTarget = call.callerAppId;
                    }
                    launchApp(backTarget, "index", /*forceCloseCurrent=*/false, /*recordBackStack=*/false);
                }
                resolveIntentTicketForApp(call.callerAppId, call.promiseTicket, finalJson);
            });
            return true;
        };
        return hooks;
    }

    void resolveIntentTicketForApp(const std::string &callerAppId,
                                   int64_t promiseTicket,
                                   const std::string &resultJson) {
        if (promiseTicket <= 0) return;
        JsSession *callerSess = findLiveSession(callerAppId);
        if (!callerSess || !callerSess->ctx) return;
        withSessionLooperScope(callerSess, [&]() {
            openfalcon::resolveIntentPromiseTicket(promiseTicket, resultJson);
            if (isLiveSession(callerSess) && callerSess->rt) {
                drainRuntimeJobs(callerSess->rt);
            }
        });
        mWindow.markDirty();
    }

    void cancelPendingIntentResultsForExitedApp(const std::string &exitedAppId) {
        auto canceled = openfalcon::IntentBroker::instance().takeCanceledResultsForTargetExit(exitedAppId);
        if (canceled.empty()) return;
        for (const auto &call : canceled) {
            const int64_t t = call.promiseTicket;
            const std::string caller = call.callerAppId;
            postMainCallback([this, caller, t]() {
                resolveIntentTicketForApp(
                    caller, t, "{\"ok\":false,\"canceled\":true,\"code\":\"CANCELED\"}");
            });
        }
    }

    void executeResolvedIntentLaunch(const std::string &callerAppId,
                                     const openfalcon::IntentMatchCandidate &cand,
                                     const openfalcon::IntentRequestSpec &req,
                                     int64_t promiseTicket) {
        std::string outUri, outScope, outName, outMime, pErr;
        bool writableGrant = false;
        if (!openfalcon::IntentBroker::instance().prepareOutgoingUri(
                req, cand.appId, outUri, outScope, outName, outMime, writableGrant, pErr)) {
            resolveIntentTicketForApp(
                callerAppId, promiseTicket,
                "{\"ok\":false,\"code\":\"URI_DENIED\",\"message\":\"" + jsonEscapeStr(pErr) + "\"}");
            return;
        }

        openfalcon::IntentPayloadSpec payload;
        payload.requestId = "intent-" + std::to_string(promiseTicket);
        payload.callerAppId = callerAppId;
        payload.targetAppId = cand.appId;
        payload.targetPage = cand.page.empty() ? "index" : cand.page;
        payload.action = req.action;
        payload.uri = outUri;
        payload.uriScope = outScope;
        payload.fileName = outName;
        payload.mimeType = outMime;
        payload.title = !req.title.empty() ? req.title : outName;
        payload.extrasJson = req.extrasJson;
        payload.expectResult = req.expectResult;
        payload.writableGrant = writableGrant;
        payload.timestampMs = monotonicNowMs();

        if (req.expectResult) {
            openfalcon::PendingIntentResultCall call;
            call.requestId = payload.requestId;
            call.promiseTicket = promiseTicket;
            call.callerAppId = callerAppId;
            call.targetAppId = cand.appId;
            call.createdAtMs = payload.timestampMs;
            openfalcon::IntentBroker::instance().registerPendingResultCall(call);
        }

        openfalcon::IntentBroker::instance().pushPendingIntentForTarget(cand.appId, payload);
        const std::string payloadJson = openfalcon::IntentBroker::payloadToJson(payload);

        const bool wasAlreadyResident = (findLiveSession(cand.appId) != nullptr);
        ++mAutoIntentChainDepth;
        bool launched = launchApp(cand.appId, payload.targetPage,
                                  /*forceCloseCurrent=*/false, /*recordBackStack=*/true);
        if (!launched) {
            if (req.expectResult) {
                openfalcon::PendingIntentResultCall dummy;
                openfalcon::IntentBroker::instance().takePendingResultForCallee(cand.appId, dummy);
            }
            resolveIntentTicketForApp(
                callerAppId, promiseTicket,
                "{\"ok\":false,\"code\":\"LAUNCH_FAILED\",\"message\":\"Failed to launch target app\"}");
            return;
        }

        // For already-resident QuickJS apps (or self-launch), dispatch immediately to registered onIntent listeners
        if (wasAlreadyResident) {
            if (JsSession *targetSess = findLiveSession(cand.appId)) {
                if (targetSess->ctx) {
                    withSessionLooperScope(targetSess, [&]() {
                        (void)openfalcon::dispatchIntentToJs(targetSess->ctx, payloadJson);
                        if (isLiveSession(targetSess) && targetSess->rt) {
                            drainRuntimeJobs(targetSess->rt);
                        }
                    });
                }
            }
        }

        if (!req.expectResult) {
            std::string okJson =
                "{\"ok\":true,\"targetAppId\":\"" + jsonEscapeStr(cand.appId) +
                "\",\"uri\":\"" + jsonEscapeStr(outUri) +
                "\",\"uriScope\":\"" + jsonEscapeStr(outScope) + "\"}";
            resolveIntentTicketForApp(callerAppId, promiseTicket, okJson);
        }
    }

    void handleStartIntentOnMain(const std::string &callerAppId,
                                 const std::string &reqJson,
                                 int64_t promiseTicket) {
        const bool isTrustedShell =
            (!mHomeAppId.empty() && callerAppId == mHomeAppId) ||
            (!mProfile.topPanelAppId.empty() && callerAppId == mProfile.topPanelAppId) ||
            callerAppId == "openpen-home" || callerAppId == "openfalcon-sysui";
        if (!callerAppId.empty() && callerAppId != mCurrentAppId && !isTrustedShell) {
            resolveIntentTicketForApp(
                callerAppId, promiseTicket,
                "{\"ok\":false,\"code\":\"BACKGROUND_DENIED\",\"message\":\"Background intent launch denied\"}");
            return;
        }
        if (mAutoIntentChainDepth >= 3 && !isTrustedShell) {
            resolveIntentTicketForApp(
                callerAppId, promiseTicket,
                "{\"ok\":false,\"code\":\"RATE_LIMITED\",\"message\":\"Intent chain depth limit exceeded\"}");
            return;
        }

        std::string callerWs, callerData;
        if (JsSession *cs = findLiveSession(callerAppId)) {
            callerWs = cs->workspaceDir;
            callerData = cs->dataDir;
        }
        openfalcon::IntentRequestSpec req;
        std::string parseErr;
        if (!openfalcon::IntentBroker::parseIntentRequestJson(
                callerAppId, callerWs, callerData, reqJson, req, parseErr)) {
            resolveIntentTicketForApp(
                callerAppId, promiseTicket,
                "{\"ok\":false,\"code\":\"INVALID_ARGUMENT\",\"message\":\"" + jsonEscapeStr(parseErr) + "\"}");
            return;
        }

        if (openfalcon::hasStockPackageBridgeChangedOnDisk()) {
            mPkgMgr.invalidateCache();
            openfalcon::reloadStockPackageBridge();
        }
        TempJsParser tmpParser;
        JSContext *parseCtx = mCtx ? mCtx : tmpParser.ctx;
        auto installed = mPkgMgr.listInstalledApps(parseCtx, true);
        std::string defaultAppId;
        auto cands = openfalcon::IntentBroker::instance().queryMatchingHandlers(req, installed, &defaultAppId);
        if (cands.empty()) {
            if (!req.silent) {
                mWindow.showToast("未找到可处理该内容的应用", 2000);
            }
            resolveIntentTicketForApp(
                callerAppId, promiseTicket,
                "{\"ok\":false,\"code\":\"NO_HANDLER\",\"message\":\"No matching handler installed\"}");
            return;
        }

        if (!req.preferChooser) {
            if (cands.size() == 1) {
                executeResolvedIntentLaunch(callerAppId, cands.front(), req, promiseTicket);
                return;
            }
            if (!defaultAppId.empty()) {
                for (const auto &c : cands) {
                    if (c.appId == defaultAppId) {
                        executeResolvedIntentLaunch(callerAppId, c, req, promiseTicket);
                        return;
                    }
                }
            }
        }

        std::vector<openfalcon::WlCairoWindow::IntentChooserItem> uiItems;
        uiItems.reserve(cands.size());
        for (const auto &c : cands) {
            openfalcon::WlCairoWindow::IntentChooserItem item;
            item.appId = c.appId;
            item.appName = c.appName;
            item.subtitle = !c.label.empty() ? c.label : c.appId;
            item.iconPath = c.iconPath;
            uiItems.push_back(std::move(item));
        }
        std::string fileTitle = !req.title.empty()
                                    ? req.title
                                    : openfalcon::IntentBroker::extractFileName(req.uri);
        std::string chooserTitle = fileTitle.empty() ? "打开方式" : ("打开方式 · " + fileTitle);
        const std::string defKey = openfalcon::IntentBroker::defaultKeyForRequest(req);

        mWindow.showIntentChooser(
            chooserTitle,
            uiItems,
            req.targetAppId.empty(),
            [this, callerAppId, cands, req, promiseTicket, defKey](int selectedIdx, bool setAsDefault) {
                mAutoIntentChainDepth = 0;
                if (selectedIdx < 0 || static_cast<size_t>(selectedIdx) >= cands.size()) {
                    resolveIntentTicketForApp(
                        callerAppId, promiseTicket,
                        "{\"ok\":false,\"canceled\":true,\"code\":\"CANCELED\"}");
                    return;
                }
                const auto &picked = cands[static_cast<size_t>(selectedIdx)];
                if (setAsDefault) {
                    openfalcon::IntentBroker::instance().setDefaultHandler(defKey, picked.appId);
                }
                executeResolvedIntentLaunch(callerAppId, picked, req, promiseTicket);
            });
    }

    bool isLiveSession(const JsSession *ptr) const {
        if (!ptr) return false;
        if (mSession.get() == ptr) return true;
        for (const auto &bg : mBackgroundSessions) {
            if (bg.get() == ptr) return true;
        }
        return false;
    }

    JsSession *findLiveSession(const std::string &appId) const {
        if (mSession && mSession->appId == appId) return mSession.get();
        for (const auto &bg : mBackgroundSessions) {
            if (bg && bg->appId == appId) return bg.get();
        }
        return nullptr;
    }

    JsSession *ensureBackgroundAppSessionForService(const std::string &rawAppId,
                                                     const std::string &serviceName) {
        std::string appId = resolveAppAlias(rawAppId);
        if (JsSession *existing = findLiveSession(appId)) {
            return existing;
        }

        std::string workspaceDir;
        if (openfalcon::hasStockPackageBridgeChangedOnDisk()) {
            mPkgMgr.invalidateCache();
            openfalcon::reloadStockPackageBridge();
        }
        std::string builtinDir;
        if (appId == "openpen-home" || appId == "openfalcon-sysui" || appId == "openfalcon-video") {
            builtinDir = resolveBuiltinAppDir(appId);
        }
        if (!builtinDir.empty()) {
            workspaceDir = builtinDir;
        } else {
            openfalcon::MiniAppInfo info;
            if (!findAppFast(appId, info) || info.pkgDir.empty()) return nullptr;
            appId = info.appid;
            workspaceDir = info.pkgDir;
        }

        openfalcon::AppOpenFalconManifest ofManifest =
            openfalcon::parseAppOpenFalconManifest(workspaceDir);
        std::string entryDirPrefix;
        if (!ofManifest.entry.empty()) {
            size_t sl = ofManifest.entry.rfind('/');
            if (sl != std::string::npos) {
                entryDirPrefix = ofManifest.entry.substr(0, sl + 1);
            }
        }

        struct stat st{};
        std::string svcBin = workspaceDir + "/services/" + serviceName + ".js.bin";
        std::string svcJs = workspaceDir + "/services/" + serviceName + ".js";
        bool hasEntryDirSvc = false;
        if (!entryDirPrefix.empty()) {
            std::string subBin = workspaceDir + "/" + entryDirPrefix + "services/" + serviceName + ".js.bin";
            std::string subJs = workspaceDir + "/" + entryDirPrefix + "services/" + serviceName + ".js";
            hasEntryDirSvc = (stat(subBin.c_str(), &st) == 0 || stat(subJs.c_str(), &st) == 0);
        }
        if (!hasEntryDirSvc && stat(svcBin.c_str(), &st) != 0 && stat(svcJs.c_str(), &st) != 0) {
            static std::set<std::string> sWarnedMissing;
            std::string mk = appId + "/" + serviceName;
            if (sWarnedMissing.insert(mk).second) {
                fprintf(stderr, "[OpenFalcon] Service script not found: %s/services/%s.js(.bin)\n",
                        workspaceDir.c_str(), serviceName.c_str());
            }
            return nullptr;
        }

        if (JsSession *existingResolved = findLiveSession(appId)) {
            return existingResolved;
        }

        // Preserve foreground context / looper / JQuick loader registry while instantiating headless session
        auto savedLoaders = JQuick::snapshotCModuleLoaders();
        std::string savedTopApp = JQuick::getTopApp();
        JQuick::sp<JQuick::Looper> savedMainLooper = JQuick::Looper::getMainLooper();

        auto sess = std::make_unique<JsSession>();
        sess->appId = appId;
        sess->workspaceDir = workspaceDir;
        sess->dataDir = openfalcon::resolveAppDataDirectory(appId, workspaceDir);
        sess->ofManifest = ofManifest;
        sess->lastActiveMs = monotonicNowMs();
        sess->hasActiveServices = true;
        sess->domBridge = std::make_unique<openfalcon::DomBridge>(&mWindow);
        sess->domBridge->setTouchModePref(mTouchModePref);
        sess->domBridge->setHasActiveServices(true);

        sess->rt = JS_NewRuntime();
        JS_SetMaxStackSize(sess->rt, mProfile.memory.jsStackLimitBytes);
        JS_SetMemoryLimit(sess->rt, mProfile.memory.jsHeapLimitBytes);
        sess->rtOpaque.mainLooper = JQuick::sp<JQuick::Looper>(new JQuick::Looper());
        sess->rtOpaque.mainHandlerSp = JQuick::sp<JQuick::Handler>(new JQuick::Handler(sess->rtOpaque.mainLooper));
        sess->rtOpaque.mainHandler = sess->rtOpaque.mainHandlerSp.get();
        JS_SetRuntimeOpaque(sess->rt, &sess->rtOpaque);
        JS_SetModuleLoaderFunc(sess->rt, moduleNormalize, moduleLoader, this);
        JS_SetCModulePostInitFunc(sess->rt, openfalcon::onCModuleInitialized, nullptr);

        sess->ctx = JS_NewContext(sess->rt);
        sess->ctxOpaque.appid = appId;
        sess->ctxOpaque.workspace = workspaceDir;
        sess->ctxOpaque.dataDir = sess->dataDir;
        JS_SetContextOpaque(sess->ctx, &sess->ctxOpaque);

        setCrashBreadcrumb(appId.c_str(), "svc_boot", serviceName.c_str());
        JQuick::setTopApp(appId);
        JQuick::Looper::setMainLooper(sess->rtOpaque.mainLooper);
        JQuick::clearCModuleLoaders();
        falcon::setJSModuleContext(appId);
        openfalcon::registerCoreSystemJsapis(&mWindow, &mPkgMgr, makeSessionHooks());
        sess->domBridge->setCoreCModuleLoaders(JQuick::snapshotCModuleLoaders());
        if (mBackend) {
            mBackend->registerSessionJsapis(&mWindow, &mPkgMgr, makeSessionHooks());
        }
        sess->hasNativeJsapi = loadAppNativeLibraries(workspaceDir + "/libs");
        falcon::setJSModuleContext("");
        if (sess->hasNativeJsapi && mLastNativePluginAppId.empty()) {
            mLastNativePluginAppId = appId;
        }
        sess->domBridge->setCModuleLoaders(JQuick::snapshotCModuleLoaders());

        JQuick::notifyAppLifecycle(JQuick::LifecycleOnCreate, appId);
        JQuick::notifyAppLifecycle(JQuick::LifecycleOnLaunch, appId);

        sess->domBridge->attachContext(sess->ctx, mVueRuntimeJs, appId, workspaceDir, sess->dataDir,
                                       /*foreground=*/false);
        openfalcon::registerServiceRuntimeGlobals(sess->ctx);
        configureSessionEntryGlobals(sess->ctx, ofManifest);

        const char *bootOnly = "__of_boot_app_only('');";
        JSValue r = JS_Eval(sess->ctx, bootOnly, strlen(bootOnly), "<boot_svc>", JS_EVAL_TYPE_GLOBAL);
        if (JS_IsException(r)) {
            JSValue exc = JS_GetException(sess->ctx);
            const char *es = JS_ToCString(sess->ctx, exc);
            fprintf(stderr, "[OpenFalcon] Service app boot error (%s): %s\n", appId.c_str(), es ? es : "?");
            if (es) JS_FreeCString(sess->ctx, es);
            JS_FreeValue(sess->ctx, exc);
        }
        JS_FreeValue(sess->ctx, r);
        drainRuntimeJobs(sess->rt);
        if (sess->rt) JS_RunGC(sess->rt);

        // Restore foreground JQuick globals after app boot / microtasks bind to this session's looper
        JQuick::restoreCModuleLoaders(savedLoaders);
        JQuick::setTopApp(savedTopApp);
        falcon::setJSModuleContext(savedTopApp);
        JQuick::Looper::setMainLooper(savedMainLooper);

        JsSession *rawPtr = sess.get();
        {
            std::lock_guard<std::mutex> lk(mControlMutex);
            mAppDataDirCache[sess->appId] = sess->dataDir;
            mAppAliasCache[sess->appId] = sess->appId;
        }
        mBackgroundSessions.push_back(std::move(sess));
        fprintf(stderr, "[OpenFalcon] Started headless service session '%s'\n", appId.c_str());
        return rawPtr;
    }

    void prewarmResidentApp(const std::string &rawAppId) {
        std::string appId = resolveAppAlias(rawAppId);
        if (appId.empty() || hasLiveSession(appId)) return;

        std::string pkgDir;
        if (appId == "openpen-home" && !mHomeAppDir.empty()) {
            pkgDir = mHomeAppDir;
        } else {
            pkgDir = resolveBuiltinAppDir(appId);
        }
        if (pkgDir.empty()) {
            openfalcon::MiniAppInfo info;
            if (!findAppFast(appId, info) || info.pkgDir.empty()) return;
            appId = info.appid;
            pkgDir = info.pkgDir;
        }
        if (hasLiveSession(appId)) return;

        std::string appNameForUi = appId;
        openfalcon::AppOpenFalconManifest ofManifest =
            openfalcon::parseAppOpenFalconManifest(pkgDir, &appNameForUi);
        const std::string shadePage =
            (ofManifest.isSysUiRole() && !ofManifest.sysui.shade.empty())
                ? ofManifest.sysui.shade
                : std::string("index");

        auto fallbackToBuiltinSysUi = [&](const char *reason) {
            if (appId == "openfalcon-sysui" || appId != mProfile.topPanelAppId ||
                resolveBuiltinAppDir("openfalcon-sysui").empty()) {
                return;
            }
            fprintf(stderr, "[OpenFalcon] Prewarm fallback for '%s' (%s) -> openfalcon-sysui\n",
                    appId.c_str(), reason ? reason : "error");
            auto prefs = openfalcon::loadShellPrefs(mProfile);
            prefs.selectedSysUiAppId = "openfalcon-sysui";
            openfalcon::saveShellPrefs(prefs, mProfile);
            openfalcon::applyShellPrefsToProfile(mProfile, prefs);
            openfalcon::setActiveDeviceProfile(mProfile);
            mWindow.showToast("三方 SysUI 预热失败，已回退默认控制中心", 2400);
            prewarmResidentApp("openfalcon-sysui");
        };

#if !defined(OF_DISPLAY_SHM_PROXY)
        {
            SubEngineCandidate subCand = detectSubEngineForApp(pkgDir, ofManifest, appNameForUi, mProfile);
            if (subCand.needed) {
                if (subCand.binPath.empty()) {
                    fallbackToBuiltinSysUi("missing_subengine");
                    return;
                }
                auto sess = std::make_unique<JsSession>();
                sess->appId = appId;
                sess->workspaceDir = pkgDir;
                sess->dataDir = openfalcon::resolveAppDataDirectory(appId, pkgDir);
                sess->ofManifest = ofManifest;
                sess->lastActiveMs = monotonicNowMs();
                sess->hasNativeJsapi = (subCand.kind != SubEngineKind::FlutterV1 &&
                                        subCand.kind != SubEngineKind::NativeGameV1);
                sess->domBridge = std::make_unique<openfalcon::DomBridge>(&mWindow);
                sess->domBridge->setTouchModePref(mTouchModePref);
                sess->domBridge->attachProxyMetadata(appId, pkgDir, sess->dataDir, true);
                sess->domBridge->setImmersiveMode(ofManifest.immersive);
                auto subCtrl = std::make_unique<SubEngineHostController>();
                std::string startupToast;
                if (subCtrl->start(subCand, appId, pkgDir, sess->dataDir, shadePage, mActiveProfilePath,
                                   ofManifest, mProfile, sess->domBridge.get(),
                                   mWindow.logicalWidth(), mWindow.logicalHeight(),
                                   mWindow.isRotated180(), startupToast)) {
                    subCtrl->sendLifecycleShow(false);
                    sess->subEngine = std::move(subCtrl);
                    {
                        std::lock_guard<std::mutex> lk(mControlMutex);
                        mAppDataDirCache[sess->appId] = sess->dataDir;
                        mAppAliasCache[sess->appId] = sess->appId;
                    }
                    mBackgroundSessions.push_back(std::move(sess));
                    fprintf(stderr, "[OpenFalcon] Prewarmed sub-engine resident panel '%s'\n", appId.c_str());
                } else {
                    fallbackToBuiltinSysUi("subengine_start_failed");
                }
                return;
            }
        }
#endif

        auto savedLoaders = JQuick::snapshotCModuleLoaders();
        std::string savedTopApp = JQuick::getTopApp();
        JQuick::sp<JQuick::Looper> savedMainLooper = JQuick::Looper::getMainLooper();

        auto sess = std::make_unique<JsSession>();
        sess->appId = appId;
        sess->workspaceDir = pkgDir;
        sess->dataDir = openfalcon::resolveAppDataDirectory(appId, pkgDir);
        sess->ofManifest = ofManifest;
        sess->lastActiveMs = monotonicNowMs();
        sess->domBridge = std::make_unique<openfalcon::DomBridge>(&mWindow);
        sess->domBridge->setTouchModePref(mTouchModePref);
        if (ofManifest.designWidth > 0.0f) {
            sess->domBridge->setDesignViewportWidth(ofManifest.designWidth);
        }
        if (ofManifest.present) {
            sess->domBridge->setDesignViewportHeight(
                ofManifest.designHeight,
                ofManifest.scaleMode == "fixed-height");
        }

        sess->rt = JS_NewRuntime();
        JS_SetMaxStackSize(sess->rt, mProfile.memory.jsStackLimitBytes);
        JS_SetMemoryLimit(sess->rt, mProfile.memory.jsHeapLimitBytes);
        sess->rtOpaque.mainLooper = JQuick::sp<JQuick::Looper>(new JQuick::Looper());
        sess->rtOpaque.mainHandlerSp = JQuick::sp<JQuick::Handler>(new JQuick::Handler(sess->rtOpaque.mainLooper));
        sess->rtOpaque.mainHandler = sess->rtOpaque.mainHandlerSp.get();
        JS_SetRuntimeOpaque(sess->rt, &sess->rtOpaque);
        JS_SetModuleLoaderFunc(sess->rt, moduleNormalize, moduleLoader, this);
        JS_SetCModulePostInitFunc(sess->rt, openfalcon::onCModuleInitialized, nullptr);

        sess->ctx = JS_NewContext(sess->rt);
        sess->ctxOpaque.appid = appId;
        sess->ctxOpaque.workspace = pkgDir;
        sess->ctxOpaque.dataDir = sess->dataDir;
        JS_SetContextOpaque(sess->ctx, &sess->ctxOpaque);

        JQuick::setTopApp(appId);
        JQuick::Looper::setMainLooper(sess->rtOpaque.mainLooper);
        JQuick::clearCModuleLoaders();
        falcon::setJSModuleContext(appId);
        openfalcon::registerCoreSystemJsapis(&mWindow, &mPkgMgr, makeSessionHooks());
        sess->domBridge->setCoreCModuleLoaders(JQuick::snapshotCModuleLoaders());
        if (mBackend) {
            mBackend->registerSessionJsapis(&mWindow, &mPkgMgr, makeSessionHooks());
        }
        sess->hasNativeJsapi = loadAppNativeLibraries(
            pkgDir + "/libs", &sess->loadedPlugins, &sess->failedPlugins);
        falcon::setJSModuleContext("");
        auto bgLoaders = JQuick::snapshotCModuleLoaders();
        for (const auto &lkv : bgLoaders) {
            sess->cmoduleNames.push_back(lkv.first);
        }
        sess->domBridge->setCModuleLoaders(std::move(bgLoaders));

        JQuick::notifyAppLifecycle(JQuick::LifecycleOnCreate, appId);
        JQuick::notifyAppLifecycle(JQuick::LifecycleOnLaunch, appId);

        sess->domBridge->attachContext(sess->ctx, mVueRuntimeJs, appId, pkgDir, sess->dataDir,
                                       /*foreground=*/false);
        openfalcon::registerServiceRuntimeGlobals(sess->ctx);
        registerRuntimeGlobalHooks(sess->ctx);
        configureSessionEntryGlobals(sess->ctx, ofManifest);

        bool bootExc = false;
        std::string bootCall = "__of_boot_app(\"" + jsonEscapeStr(shadePage) + "\");";
        JSValue r = JS_Eval(sess->ctx, bootCall.c_str(), bootCall.size(), "<prewarm>", JS_EVAL_TYPE_GLOBAL);
        if (JS_IsException(r)) {
            bootExc = true;
            JSValue exc = JS_GetException(sess->ctx);
            const char *es = JS_ToCString(sess->ctx, exc);
            fprintf(stderr, "[OpenFalcon] Prewarm exception (%s): %s\n", appId.c_str(), es ? es : "?");
            if (es) JS_FreeCString(sess->ctx, es);
            JS_FreeValue(sess->ctx, exc);
        }
        JS_FreeValue(sess->ctx, r);
        drainRuntimeJobs(sess->rt);
        if (sess->rtOpaque.mainLooper.get()) {
            (void)sess->rtOpaque.mainLooper->drainDueTasks();
            drainRuntimeJobs(sess->rt);
        }
        {
            JSValue g = JS_GetGlobalObject(sess->ctx);
            JSValue bf = JS_GetPropertyStr(sess->ctx, g, "__of_boot_failed");
            if (JS_ToBool(sess->ctx, bf) > 0) bootExc = true;
            JS_FreeValue(sess->ctx, bf);
            JS_FreeValue(sess->ctx, g);
        }
        if (sess->domBridge->activeRoot()) {
            sess->domBridge->ensureLayout();
        }
        sess->domBridge->dispatchLifecycleAppShow(false);
        JQuick::notifyAppLifecycle(JQuick::LifecycleOnHide, appId);
        drainRuntimeJobs(sess->rt);
        if (sess->rt) JS_RunGC(sess->rt);

        JQuick::restoreCModuleLoaders(savedLoaders);
        JQuick::setTopApp(savedTopApp);
        falcon::setJSModuleContext(savedTopApp);
        JQuick::Looper::setMainLooper(savedMainLooper);

        if (bootExc || !sess->domBridge->activeRoot()) {
            destroySession(std::move(sess));
            fallbackToBuiltinSysUi("boot_failed");
            return;
        }
        {
            std::lock_guard<std::mutex> lk(mControlMutex);
            mAppDataDirCache[sess->appId] = sess->dataDir;
            mAppAliasCache[sess->appId] = sess->appId;
        }
        mBackgroundSessions.push_back(std::move(sess));
        trimProcessHeap();
        fprintf(stderr, "[OpenFalcon] Prewarmed resident panel '%s' (page='%s') in background\n",
                appId.c_str(), shadePage.c_str());
    }

    void startAppServiceByKey(const std::string &serviceKey) {
        std::string appId, svcName;
        if (!parseServiceKey(serviceKey, appId, svcName)) return;
        JsSession *sess = ensureBackgroundAppSessionForService(appId, svcName);
        if (!sess || !sess->ctx) return;
        sess->lastActiveMs = monotonicNowMs();
        sess->hasActiveServices = true;
        if (sess->domBridge) sess->domBridge->setHasActiveServices(true);
        sess->activeServices.insert(serviceKey);
        withSessionLooperScope(sess, [&]() {
            setCrashBreadcrumb(appId.c_str(), "svc_start", svcName.c_str());
            if (!sess->appId.empty()) falcon::setJSModuleContext(sess->appId);
            std::string call = "__of_start_service('" + jsonEscapeStr(serviceKey) + "','" +
                               jsonEscapeStr(svcName) + "',{});";
            JSValue r = JS_Eval(sess->ctx, call.c_str(), call.size(), "<start_svc>", JS_EVAL_TYPE_GLOBAL);
            if (JS_IsException(r)) {
                JSValue exc = JS_GetException(sess->ctx);
                const char *es = JS_ToCString(sess->ctx, exc);
                fprintf(stderr, "[OpenFalcon] startService exception (%s): %s\n", serviceKey.c_str(), es ? es : "?");
                if (es) JS_FreeCString(sess->ctx, es);
                JS_FreeValue(sess->ctx, exc);
            }
            JS_FreeValue(sess->ctx, r);
            drainRuntimeJobs(sess->rt);
            if (sess->rt) JS_RunGC(sess->rt);
            falcon::setJSModuleContext(mCurrentAppId);
        });
    }

    static bool hasAnyServiceConnection(const JsSession *s) {
        if (!s) return false;
        for (const std::string &sk : s->activeServices) {
            if (openfalcon::serviceHasConnection(sk)) return true;
        }
        return false;
    }

    bool isProtectedServiceSession(const JsSession *s) const {
        if (!s) return false;
        for (const std::string &sk : s->activeServices) {
            if (openfalcon::isServicePersistent(sk)) return true;
            if (mNormalizedBootServices.count(sk) > 0) return true;
        }
        return false;
    }

    bool isIdleHeadlessServiceReapable(const JsSession *s) const {
        if (!s) return false;
        if (s->domBridge && s->domBridge->activeRoot()) return false;
        if (!s->hasActiveServices) return false;
        if (isProtectedResidentApp(s->appId) || isProtectedServiceSession(s) || isAppPlayingAudio(s->appId)) {
            return false;
        }
        if (hasAnyServiceConnection(s)) return false;
        return true;
    }

    int64_t nextIdleHeadlessServiceReapMs(int64_t nowMs) const {
        int64_t minWait = -1;
        for (const auto &s : mBackgroundSessions) {
            if (!isIdleHeadlessServiceReapable(s.get())) continue;
            int64_t age = std::max<int64_t>(0, nowMs - s->lastActiveMs);
            int64_t wait = (age >= 15000) ? 0 : (15000 - age);
            if (minWait < 0 || wait < minWait) minWait = wait;
        }
        return minWait;
    }

    bool pruneIdleHeadlessServiceSessions(int64_t nowMs) {
        bool reapedAny = false;
        for (size_t i = 0; i < mBackgroundSessions.size(); ) {
            JsSession *s = mBackgroundSessions[i].get();
            if (!isIdleHeadlessServiceReapable(s) || (nowMs - s->lastActiveMs) < 15000) {
                ++i;
                continue;
            }
            if (s->ctx) {
                withSessionLooperScope(s, [&]() {
                    const char *stopJs =
                        "if (typeof __of_stop_all_services === 'function') __of_stop_all_services();";
                    JSValue r = JS_Eval(s->ctx, stopJs, strlen(stopJs), "<stop_svcs>", JS_EVAL_TYPE_GLOBAL);
                    JS_FreeValue(s->ctx, r);
                    drainRuntimeJobs(s->rt);
                });
            }
            auto it = std::find_if(mBackgroundSessions.begin(), mBackgroundSessions.end(),
                                   [s](const std::unique_ptr<JsSession> &p) { return p.get() == s; });
            if (it == mBackgroundSessions.end()) {
                continue;
            }
            auto dead = std::move(*it);
            mBackgroundSessions.erase(it);
            fprintf(stderr, "[OpenFalcon] Reaping idle unconnected headless service '%s'\n",
                    dead->appId.c_str());
            destroySession(std::move(dead));
            reapedAny = true;
        }
        return reapedAny;
    }

    void checkPendingServicesAndCommands() {
        std::vector<std::string> finishedSvcs;
        std::vector<std::string> pendingSvcs;
        std::vector<uint64_t> pendingConns;
        std::vector<PendingSvcCmd> pendingCmds;
        {
            std::lock_guard<std::mutex> lk(mControlMutex);
            if (!mPendingFinishedServices.empty()) finishedSvcs.swap(mPendingFinishedServices);
            if (!mPendingServices.empty()) pendingSvcs.swap(mPendingServices);
            if (!mPendingProxyConnects.empty()) pendingConns.swap(mPendingProxyConnects);
            if (!mPendingServiceCommands.empty()) pendingCmds.swap(mPendingServiceCommands);
        }
        bool needPruneBg = false;
        for (const std::string &sk : finishedSvcs) {
            std::string appId, svcName;
            if (!parseServiceKey(sk, appId, svcName)) continue;
            JsSession *sess = findLiveSession(appId);
            if (!sess) continue;
            sess->activeServices.erase(sk);
            if (sess->activeServices.empty()) {
                sess->hasActiveServices = false;
                if (sess->domBridge) sess->domBridge->setHasActiveServices(false);
                if (sess != mSession.get()) {
                    const bool headless = (!sess->domBridge || !sess->domBridge->activeRoot());
                    if (headless && !isProtectedResidentApp(sess->appId) && !isAppPlayingAudio(sess->appId)) {
                        for (size_t bi = 0; bi < mBackgroundSessions.size(); ++bi) {
                            if (mBackgroundSessions[bi].get() == sess) {
                                auto dead = std::move(mBackgroundSessions[bi]);
                                mBackgroundSessions.erase(mBackgroundSessions.begin() + static_cast<std::ptrdiff_t>(bi));
                                fprintf(stderr, "[OpenFalcon] Destroying finished headless service '%s'\n",
                                        dead->appId.c_str());
                                destroySession(std::move(dead));
                                break;
                            }
                        }
                    } else {
                        needPruneBg = true;
                    }
                }
            }
        }
        if (needPruneBg) {
            pruneBackgroundSessions();
        }
        bool coldBooted = false;
        std::vector<std::string> deferredSvcs;
        for (const std::string &sk : pendingSvcs) {
            std::string appId, svcName;
            bool needColdBoot = parseServiceKey(sk, appId, svcName) &&
                                (findLiveSession(resolveAppAlias(appId)) == nullptr);
            if (needColdBoot && coldBooted) {
                deferredSvcs.push_back(sk);
                continue;
            }
            if (needColdBoot) coldBooted = true;
            startAppServiceByKey(sk);
        }

        for (uint64_t pid : pendingConns) {
            openfalcon::notifyProxyConnectedById(pid);
        }
        if (!pendingConns.empty() || !pendingSvcs.empty()) {
            drainAllLoopersAndJobs();
        }

        std::vector<PendingSvcCmd> deferredCmds;
        for (const auto &cmd : pendingCmds) {
            std::string appId, svcName;
            if (!parseServiceKey(cmd.serviceKey, appId, svcName)) continue;
            JsSession *sess = findLiveSession(appId);
            if (!sess || !sess->ctx || sess->activeServices.count(cmd.serviceKey) == 0) {
                bool deferredBySvc = (std::find(deferredSvcs.begin(), deferredSvcs.end(), cmd.serviceKey) != deferredSvcs.end());
                bool needColdBoot = (findLiveSession(resolveAppAlias(appId)) == nullptr);
                if (deferredBySvc || (needColdBoot && coldBooted)) {
                    deferredCmds.push_back(cmd);
                    continue;
                }
                if (needColdBoot) coldBooted = true;
                startAppServiceByKey(cmd.serviceKey);
                sess = findLiveSession(appId);
            }
            if (!sess || !sess->ctx || sess->activeServices.count(cmd.serviceKey) == 0) {
                openfalcon::deliverServiceCommandReply(cmd.reqId, 50, "");
                continue;
            }
            sess->lastActiveMs = monotonicNowMs();
            setCrashBreadcrumb(appId.c_str(), "svc_cmd", cmd.action.c_str());
            withSessionLooperScope(sess, [&]() {
                std::string js = "__of_dispatch_service_command('" + jsonEscapeStr(cmd.serviceKey) + "'," +
                                 std::to_string(cmd.reqId) + ",'" + jsonEscapeStr(cmd.action) + "','" +
                                 jsonEscapeStr(cmd.paramsJson) + "');";
                JSValue r = JS_Eval(sess->ctx, js.c_str(), js.size(), "<svc_cmd>", JS_EVAL_TYPE_GLOBAL);
                if (JS_IsException(r)) {
                    JSValue exc = JS_GetException(sess->ctx);
                    const char *es = JS_ToCString(sess->ctx, exc);
                    fprintf(stderr, "[OpenFalcon] Service cmd exception (%s/%s): %s\n",
                            cmd.serviceKey.c_str(), cmd.action.c_str(), es ? es : "?");
                    if (es) JS_FreeCString(sess->ctx, es);
                    JS_FreeValue(sess->ctx, exc);
                }
                JS_FreeValue(sess->ctx, r);
            });
            drainAllLoopersAndJobs();
            mWindow.markDirty();
        }

        if (!deferredSvcs.empty() || !deferredCmds.empty()) {
            {
                std::lock_guard<std::mutex> lk(mControlMutex);
                if (!deferredSvcs.empty()) {
                    std::vector<std::string> merged;
                    merged.reserve(deferredSvcs.size() + mPendingServices.size());
                    for (const std::string &sk : deferredSvcs) {
                        if (std::find(merged.begin(), merged.end(), sk) == merged.end()) {
                            merged.push_back(sk);
                        }
                    }
                    for (const std::string &sk : mPendingServices) {
                        if (std::find(merged.begin(), merged.end(), sk) == merged.end()) {
                            merged.push_back(sk);
                        }
                    }
                    mPendingServices.swap(merged);
                }
                if (!deferredCmds.empty()) {
                    mPendingServiceCommands.insert(mPendingServiceCommands.begin(),
                                                   deferredCmds.begin(), deferredCmds.end());
                }
            }
            wakeMainLooper();
        }
    }

    bool stopAppById(const std::string &targetAppId) {
        if (targetAppId.empty() || targetAppId == mHomeAppId) return false;
        eraseFromBackStack(targetAppId);
        if (mBackend) mBackend->stopAudioForApp(targetAppId);
        for (size_t i = 0; i < mBackgroundSessions.size(); ++i) {
            if (mBackgroundSessions[i] && mBackgroundSessions[i]->appId == targetAppId) {
                if (isProtectedResidentApp(targetAppId)) {
                    mWindow.markDirty();
                    return true;
                }
                if (mBackgroundSessions[i]->hasActiveServices) {
                    closeUiPagesKeepServices(mBackgroundSessions[i].get());
                    mWindow.markDirty();
                    return true;
                }
                auto dead = std::move(mBackgroundSessions[i]);
                mBackgroundSessions.erase(mBackgroundSessions.begin() + static_cast<std::ptrdiff_t>(i));
                destroySession(std::move(dead));
                mWindow.markDirty();
                return true;
            }
        }
        if (mSession && mSession->appId == targetAppId) {
            const bool keepAlive = mSession->hasActiveServices || isProtectedResidentApp(targetAppId);
            if (mSession->hasActiveServices && !isProtectedResidentApp(targetAppId)) {
                closeUiPagesKeepServices(mSession.get());
            }
            {
                std::lock_guard<std::mutex> lk(mControlMutex);
                mPendingLaunchApp = popPreviousAppOrHome();
                mPendingLaunchPage = "index";
                mPendingForceCloseCurrent = !keepAlive;
            }
            wakeMainLooper();
            return true;
        }
        return false;
    }

    struct TempJsParser {
        JSRuntime *rt = nullptr;
        JSContext *ctx = nullptr;
        TempJsParser() {
            rt = JS_NewRuntime();
            if (rt) ctx = JS_NewContext(rt);
        }
        ~TempJsParser() {
            if (ctx) JS_FreeContext(ctx);
            if (rt) JS_FreeRuntime(rt);
        }
    };

    void wakeMainLooper() {
        JQuick::sp<JQuick::Looper> looper;
        {
            std::lock_guard<std::mutex> lk(mControlMutex);
            looper = mActiveLooper.get() ? mActiveLooper : mBootstrapLooper;
        }
        if (looper.get()) {
            class MarkDirtyTask : public JQuick::Task {
            public:
                openfalcon::WlCairoWindow *w;
                explicit MarkDirtyTask(openfalcon::WlCairoWindow *win) : w(win) {}
                void run() override { if (w) w->markDirty(); }
            };
            looper->enqueueAt(new MarkDirtyTask(&mWindow), jquick_get_current_time(), 0);
        }
    }

    void drainPendingControlTasks() {
        for (;;) {
            std::shared_ptr<ControlSyncTask> task;
            {
                std::lock_guard<std::mutex> lk(mControlMutex);
                if (mPendingControlTasks.empty()) break;
                task = std::move(mPendingControlTasks.front());
                mPendingControlTasks.pop_front();
            }
            if (!task) continue;
            bool shouldRun = false;
            {
                std::lock_guard<std::mutex> lk(task->mtx);
                if (!task->canceled) {
                    task->started = true;
                    shouldRun = true;
                } else {
                    task->done = true;
                }
            }
            if (shouldRun && task->work) {
                task->work();
            }
            {
                std::lock_guard<std::mutex> lk(task->mtx);
                task->done = true;
            }
            task->cv.notify_all();
        }
    }

    bool runOnMainThreadTimed(const std::function<void()> &fn, int timeoutMs = 3000) {
        if (mMainThreadId != 0 && jquick_thread_get_current() == mMainThreadId) {
            fn();
            return true;
        }
        auto state = std::make_shared<ControlSyncTask>();
        state->work = fn;
        {
            std::lock_guard<std::mutex> lk(mControlMutex);
            if (!mAcceptingControlTasks) return false;
            mPendingControlTasks.push_back(state);
        }
        wakeMainLooper();
        std::unique_lock<std::mutex> lk(state->mtx);
        if (!state->cv.wait_for(lk, std::chrono::milliseconds(timeoutMs), [&]() { return state->done; })) {
            if (!state->started) {
                state->canceled = true;
                return false;
            }
            // Main thread already started executing state->work() with [&] stack references; wait to avoid UAF
            state->cv.wait(lk, [&]() { return state->done; });
            return true;
        }
        return true;
    }

    static void drainRuntimeJobs(JSRuntime *rt) {
        if (!rt) return;
        openfalcon::drainPendingMicrotasksAndRejections(rt);
    }

    void drainForegroundJobs() {
        if (mSession && mSession->rt) {
            if (JS_IsJobPending(mSession->rt)) {
                withSessionLooperScope(mSession.get(), [&]() {
                    drainRuntimeJobs(mSession->rt);
                });
            }
        } else if (mRt && JS_IsJobPending(mRt)) {
            drainRuntimeJobs(mRt);
        }
    }

    void drainJobs() {
        drainForegroundJobs();
        if (mBackgroundSessions.empty()) return;
        std::vector<JsSession *> bgList;
        for (const auto &bg : mBackgroundSessions) {
            if (bg && bg->rt && JS_IsJobPending(bg->rt)) {
                bgList.push_back(bg.get());
            }
        }
        for (JsSession *bg : bgList) {
            bool stillPresent = false;
            for (const auto &cur : mBackgroundSessions) {
                if (cur.get() == bg) { stillPresent = true; break; }
            }
            if (!stillPresent || !bg->rt || !JS_IsJobPending(bg->rt)) continue;
            withSessionLooperScope(bg, [&]() {
                drainRuntimeJobs(bg->rt);
            });
        }
    }

    int64_t drainAllLoopersAndJobs() {
        drainPendingControlTasks();
        int64_t nextWakeMs = -1;
        auto merge = [&](int64_t w) {
            if (w < 0) return;
            if (nextWakeMs < 0 || w < nextWakeMs) nextWakeMs = w;
        };

        if (mBootstrapLooper.get() &&
            (!mSession || mSession->rtOpaque.mainLooper.get() != mBootstrapLooper.get())) {
            int64_t peek = mBootstrapLooper->peekNextDelayMs();
            if (peek == 0) {
                merge(mBootstrapLooper->drainDueTasks());
            } else {
                merge(peek);
            }
        }

        if (mSession && mSession->rtOpaque.mainLooper.get()) {
            int64_t peek = mSession->rtOpaque.mainLooper->peekNextDelayMs();
            bool hasJob = mSession->rt && JS_IsJobPending(mSession->rt);
            if (peek == 0 || hasJob) {
                withSessionLooperScope(mSession.get(), [&]() {
                    merge(mSession->rtOpaque.mainLooper->drainDueTasks());
                    drainRuntimeJobs(mSession->rt);
                });
            } else {
                merge(peek);
            }
        }

        // Snapshot raw pointers only for background sessions that actually have due tasks or pending jobs
        std::vector<JsSession *> dueBgList;
        for (const auto &bg : mBackgroundSessions) {
            if (!bg) continue;
            int64_t peek = bg->rtOpaque.mainLooper.get() ? bg->rtOpaque.mainLooper->peekNextDelayMs() : -1;
            bool hasJob = bg->rt && JS_IsJobPending(bg->rt);
            if (peek == 0 || hasJob) {
                dueBgList.push_back(bg.get());
            } else {
                merge(peek);
            }
        }
        for (JsSession *bg : dueBgList) {
            bool stillPresent = false;
            for (const auto &cur : mBackgroundSessions) {
                if (cur.get() == bg) { stillPresent = true; break; }
            }
            if (!stillPresent) continue;
            withSessionLooperScope(bg, [&]() {
                if (bg->rtOpaque.mainLooper.get()) {
                    merge(bg->rtOpaque.mainLooper->drainDueTasks());
                }
                drainRuntimeJobs(bg->rt);
            });
        }
        return nextWakeMs;
    }

    static void onNativeCustomEnvChanged(const std::string &key) {
        if (!g_activeHost || key.empty()) return;
        g_activeHost->enqueueCustomEnvUpdate(key);
    }

    void enqueueCustomEnvUpdate(const std::string &key) {
        {
            std::lock_guard<std::mutex> lk(mControlMutex);
            if (std::find(mPendingCustomEnvKeys.begin(), mPendingCustomEnvKeys.end(), key) ==
                mPendingCustomEnvKeys.end()) {
                mPendingCustomEnvKeys.push_back(key);
            }
        }
        wakeMainLooper();
    }

    void drainCustomEnvUpdates() {
        std::vector<std::string> keys;
        {
            std::lock_guard<std::mutex> lk(mControlMutex);
            if (mPendingCustomEnvKeys.empty()) return;
            keys.swap(mPendingCustomEnvKeys);
        }

        for (const std::string &key : keys) {
            if (key == "IsRightHandMode" && mProfile.supportsLeftHandMode) {
                bool isRight = true;
                if (JQuick::getCustomEnvBool(key, isRight) == 0) {
                    mWindow.setGripHand(isRight ? openfalcon::PenGripHand::Right
                                                : openfalcon::PenGripHand::Left);
                    openfalcon::setActiveWindowRotated180(mWindow.isRotated180());
                }
            }
            std::string jsLit;
            if (!JQuick::formatCustomEnvJsValue(key, jsLit)) continue;
            std::string callJs = "if (typeof __of_on_native_custom_env === 'function') "
                                 "__of_on_native_custom_env('" + jsonEscapeStr(key) + "'," + jsLit + ");";

            auto pushToSession = [&](JsSession *sess) {
                if (!isLiveSession(sess) || !sess->ctx) return;
                withSessionLooperScope(sess, [&]() {
                    JSValue r = JS_Eval(sess->ctx, callJs.c_str(), callJs.size(),
                                        "<custom_env>", JS_EVAL_TYPE_GLOBAL);
                    JS_FreeValue(sess->ctx, r);
                    if (isLiveSession(sess) && sess->rt) drainRuntimeJobs(sess->rt);
                });
            };
            std::vector<JsSession *> targets;
            if (mSession) targets.push_back(mSession.get());
            for (const auto &bg : mBackgroundSessions) {
                if (bg) targets.push_back(bg.get());
            }
            for (JsSession *sess : targets) {
                pushToSession(sess);
            }
        }
    }

#if !defined(OF_DISPLAY_SHM_PROXY)
    void handleSubEngineRpc(SubEngineHostController *sub,
                            const SubEngineHostController::ChannelRpcReqItem &rpc) {
        if (!sub) return;
        const std::string &m = rpc.method;
        if (m == "device.getInfo") {
            auto &hal = openfalcon::DeviceHalHub::instance();
            const openfalcon::HalBatteryStatus bat = hal.getBatteryStatus();
            const int brightness = hal.getBacklightRaw();
            const openfalcon::PenGripHand grip = mWindow.gripHand();
            const std::string dataDir =
                mSession ? mSession->dataDir : openfalcon::resolveAppDataDirectory(mCurrentAppId, mCurrentWorkspace);
            const std::string tmpDir = openfalcon::resolveAppTempDirectory(mCurrentAppId, mProfile);
            const std::string sharedDir = openfalcon::resolveSharedStorageDirectory(mProfile);
            const int designH = (mSession && mSession->ofManifest.designHeight >= 60.0f)
                                    ? static_cast<int>(mSession->ofManifest.designHeight)
                                    : 240;
            char buf[1600];
            std::snprintf(
                buf, sizeof(buf),
                "{\"boardId\":\"%s\",\"platformId\":\"%s\",\"deviceModel\":\"%s\","
                "\"shortModel\":\"%s\",\"osName\":\"%s\",\"screenWidth\":%d,"
                "\"screenHeight\":%d,\"designHeight\":%d,\"gripHand\":\"%s\","
                "\"supportsLeftHandMode\":%s,\"screenRotation\":%d,"
                "\"batteryPercent\":%d,\"charging\":%s,\"brightness\":%d,"
                "\"backlightMax\":%d,\"memAvailableKB\":%ld,"
                "\"dirs\":{\"app\":\"%s\",\"data\":\"%s\",\"tmp\":\"%s\",\"shared\":\"%s\"}}",
                jsonEscapeStr(mProfile.boardId).c_str(),
                jsonEscapeStr(mProfile.platformId).c_str(),
                jsonEscapeStr(mProfile.deviceModel).c_str(),
                jsonEscapeStr(mProfile.shortModel).c_str(),
                jsonEscapeStr(mProfile.osName).c_str(),
                mWindow.logicalWidth(),
                mWindow.logicalHeight(),
                designH,
                openfalcon::gripHandToString(grip),
                mProfile.supportsLeftHandMode ? "true" : "false",
                mWindow.screenRotationDeg(),
                bat.level,
                bat.charging ? "true" : "false",
                brightness,
                std::max(1, mProfile.hal.backlightMax),
                readMemAvailableKB(),
                jsonEscapeStr(mCurrentWorkspace).c_str(),
                jsonEscapeStr(dataDir).c_str(),
                jsonEscapeStr(tmpDir).c_str(),
                jsonEscapeStr(sharedDir).c_str());
            sub->sendChannelRpcResp(rpc.reqId, true, buf);
            return;
        }
        if (m == "device.setBrightness") {
            auto &hal = openfalcon::DeviceHalHub::instance();
            int val = jsonExtractFieldInt(rpc.argsJson, "value", mProfile.hal.backlightDefault);
            bool wrote = hal.setBacklightRaw(val);
            sub->sendChannelRpcResp(rpc.reqId, true,
                                    std::string("{\"ok\":") + (wrote ? "true" : "false") +
                                        ",\"brightness\":" + std::to_string(hal.getBacklightRaw()) + "}");
            return;
        }
        if (m == "device.setGripHand") {
            std::string handStr = jsonExtractFieldStr(rpc.argsJson, "hand");
            openfalcon::PenGripHand grip = mWindow.gripHand();
            if (!handStr.empty()) {
                grip = mProfile.supportsLeftHandMode
                           ? openfalcon::parseGripHand(handStr, grip)
                           : openfalcon::PenGripHand::Right;
                openfalcon::DeviceHalHub::instance().setGripHand(grip);
                openfalcon::setActiveWindowRotated180(mWindow.isRotated180());
                sub->syncRotate180(mWindow.isRotated180());
                mWindow.markDirty();
            }
            sub->sendChannelRpcResp(
                rpc.reqId, true,
                std::string("{\"gripHand\":\"") + openfalcon::gripHandToString(grip) +
                    "\",\"screenRotation\":" + std::to_string(mWindow.screenRotationDeg()) + "}");
            return;
        }
        if (m == "device.showToast") {
            std::string text = jsonExtractFieldStr(rpc.argsJson, "text");
            int dur = std::clamp(jsonExtractFieldInt(rpc.argsJson, "durationMs", 2200), 500, 10000);
            if (!text.empty()) mWindow.showToast(text, dur);
            sub->sendChannelRpcResp(rpc.reqId, true, "{\"ok\":true}");
            return;
        }
        if (m == "audio.getVolume" || m == "audio.setVolume") {
            auto &hal = openfalcon::DeviceHalHub::instance();
            if (m == "audio.getVolume") {
                int pct = hal.getVolumePercent();
                char buf[96];
                std::snprintf(buf, sizeof(buf), "{\"percent\":%d,\"level\":%.4f}",
                              pct, static_cast<double>(pct) / 100.0);
                sub->sendChannelRpcResp(rpc.reqId, true, buf);
                return;
            }
            int pct = jsonExtractFieldInt(rpc.argsJson, "percent", -1);
            if (pct < 0) {
                std::string err;
                JQuick::Json parsed = JQuick::Json::parse(rpc.argsJson, err);
                if (err.empty() && parsed.is_object() && parsed["level"].is_number()) {
                    pct = static_cast<int>(std::lround(parsed["level"].number_value() * 100.0));
                }
            }
            if (pct < 0) pct = hal.getVolumePercent();
            bool okSet = hal.setVolumePercent(pct);
            int actualPct = hal.getVolumePercent();
            char buf[112];
            std::snprintf(buf, sizeof(buf), "{\"ok\":%s,\"percent\":%d,\"level\":%.4f}",
                          okSet ? "true" : "false", actualPct, static_cast<double>(actualPct) / 100.0);
            sub->sendChannelRpcResp(rpc.reqId, true, buf);
            return;
        }
        if (m == "audio.getRoute") {
            const auto rt = openfalcon::DeviceHalHub::instance().currentAudioRoute();
            char buf[512];
            std::snprintf(buf, sizeof(buf),
                          "{\"kind\":\"%s\",\"deviceName\":\"%s\",\"btMac\":\"%s\","
                          "\"btConnected\":%s,\"manualSpeakerOverride\":%s}",
                          openfalcon::audioOutputKindToString(rt.kind),
                          jsonEscapeStr(rt.deviceName).c_str(),
                          jsonEscapeStr(rt.btMac).c_str(),
                          rt.btConnected ? "true" : "false",
                          rt.manualSpeakerOverride ? "true" : "false");
            sub->sendChannelRpcResp(rpc.reqId, true, buf);
            return;
        }
        if (m == "audio.setManualSpeaker") {
            std::string err;
            JQuick::Json parsed = JQuick::Json::parse(rpc.argsJson, err);
            bool force = (err.empty() && parsed.is_object() && parsed["force"].is_bool())
                             ? parsed["force"].bool_value()
                             : false;
            bool ok = openfalcon::DeviceHalHub::instance().setManualSpeakerOverride(force);
            sub->sendChannelRpcResp(rpc.reqId, true, std::string("{\"ok\":") + (ok ? "true" : "false") + "}");
            return;
        }
        if (m == "media.updateSession") {
            if (!mCurrentAppId.empty()) {
                std::string err;
                JQuick::Json p = JQuick::Json::parse(rpc.argsJson, err);
                if (err.empty() && p.is_object()) {
                    openfalcon::MediaSessionUpdate upd;
                    if (p["title"].is_string()) { upd.hasTitle = true; upd.title = p["title"].string_value(); }
                    if (p["artist"].is_string()) { upd.hasArtist = true; upd.artist = p["artist"].string_value(); }
                    if (p["coverUri"].is_string()) { upd.hasCoverUri = true; upd.coverUri = p["coverUri"].string_value(); }
                    if (p["durationMs"].is_number()) { upd.hasDurationMs = true; upd.durationMs = static_cast<int64_t>(p["durationMs"].number_value()); }
                    if (p["positionMs"].is_number()) { upd.hasPositionMs = true; upd.positionMs = static_cast<int64_t>(p["positionMs"].number_value()); }
                    if (p["rate"].is_number()) { upd.hasRate = true; upd.rate = p["rate"].number_value(); }
                    if (p["playing"].is_bool()) { upd.hasPlaying = true; upd.playing = p["playing"].bool_value(); }
                    if (p["paused"].is_bool()) { upd.hasPaused = true; upd.paused = p["paused"].bool_value(); }
                    if (p["capabilitiesMask"].is_number()) {
                        upd.hasCapabilitiesMask = true;
                        upd.capabilitiesMask = static_cast<uint32_t>(p["capabilitiesMask"].int_value());
                    }
                    openfalcon::MediaSessionManager::instance().updateExplicitSession(mCurrentAppId, upd);
                }
            }
            sub->sendChannelRpcResp(rpc.reqId, true, "{\"ok\":true}");
            return;
        }
        if (m == "media.clearSession") {
            if (!mCurrentAppId.empty()) {
                openfalcon::MediaSessionManager::instance().clearSession(mCurrentAppId);
            }
            sub->sendChannelRpcResp(rpc.reqId, true, "{\"ok\":true}");
            return;
        }
        if (m == "notification.post") {
            std::string err;
            JQuick::Json p = JQuick::Json::parse(rpc.argsJson, err);
            uint64_t id = 0;
            if (err.empty() && p.is_object()) {
                openfalcon::NotificationPostOptions opts;
                opts.appId = mCurrentAppId;
                if (p["appName"].is_string()) opts.appName = p["appName"].string_value();
                if (p["tag"].is_string()) opts.tag = p["tag"].string_value();
                if (p["title"].is_string()) opts.title = p["title"].string_value();
                if (p["body"].is_string()) opts.body = p["body"].string_value();
                if (p["actionUrl"].is_string()) opts.actionUrl = p["actionUrl"].string_value();
                if (p["ongoing"].is_bool()) opts.ongoing = p["ongoing"].bool_value();
                if (p["headsUp"].is_bool()) opts.headsUp = p["headsUp"].bool_value();
                if (p["priority"].is_number()) {
                    int pv = p["priority"].int_value();
                    opts.priority = (pv <= 0) ? openfalcon::NotificationPriority::Low
                                  : (pv >= 2) ? openfalcon::NotificationPriority::High
                                              : openfalcon::NotificationPriority::Default;
                }
                id = openfalcon::NotificationCenter::instance().post(opts);
            }
            sub->sendChannelRpcResp(rpc.reqId, true, std::string("{\"id\":") + std::to_string(id) + "}");
            return;
        }
        if (m == "notification.dismiss") {
            std::string err;
            JQuick::Json p = JQuick::Json::parse(rpc.argsJson, err);
            uint64_t id = (err.empty() && p.is_object() && p["id"].is_number())
                              ? static_cast<uint64_t>(p["id"].number_value())
                              : 0ULL;
            if (!mCurrentAppId.empty()) {
                bool ownedByCaller = false;
                for (const auto &it : openfalcon::NotificationCenter::instance().list()) {
                    if (it.id == id) {
                        ownedByCaller = (it.appId == mCurrentAppId);
                        break;
                    }
                }
                if (!ownedByCaller &&
                    !checkCallerShellPermission(mCurrentAppId, "shell.sysui|shell.settings", m)) {
                    sub->sendChannelRpcResp(rpc.reqId, true, "{\"ok\":false}");
                    return;
                }
            }
            bool ok = openfalcon::NotificationCenter::instance().dismiss(id);
            sub->sendChannelRpcResp(rpc.reqId, true, std::string("{\"ok\":") + (ok ? "true" : "false") + "}");
            return;
        }
        if (m == "app.finish") {
            sub->sendChannelRpcResp(rpc.reqId, true, "{\"ok\":true}");
            std::string target = popPreviousAppOrHome();
            launchApp(target, "index", /*forceCloseCurrent=*/true, /*recordBackStack=*/false);
            return;
        }
        if (m == "app.launch") {
            std::string target = jsonExtractFieldStr(rpc.argsJson, "appId");
            std::string page = jsonExtractFieldStr(rpc.argsJson, "page");
            if (page.empty()) page = "index";
            if (target.empty()) {
                sub->sendChannelRpcResp(rpc.reqId, false, "\"missing appId\"");
                return;
            }
            sub->sendChannelRpcResp(rpc.reqId, true, "{\"ok\":true}");
            launchApp(target, page, /*forceCloseCurrent=*/false, /*recordBackStack=*/true);
            return;
        }
        if (m == "system.getSnapshot") {
            auto &hal = openfalcon::DeviceHalHub::instance();
            const auto bat = hal.getBatteryStatus();
            const auto wifi = hal.getWifiSummary(false);
            const auto bt = hal.getBluetoothSummary(false);
            const auto route = hal.currentAudioRoute();
            const auto ms = openfalcon::MediaSessionManager::instance().currentSession();
            const auto sc = buildShellConfigSnapshot();
            const openfalcon::PenGripHand grip = hal.getGripHand();
            const int curRot = openfalcon::gripHandScreenRotationDeg(
                grip, mProfile.gripRightRotates180, mProfile.supportsLeftHandMode);
            std::time_t now = std::time(nullptr);
            struct tm tmBuf{};
            localtime_r(&now, &tmBuf);
            char timeBuf[16];
            char dateBuf[16];
            std::snprintf(timeBuf, sizeof(timeBuf), "%02d:%02d", tmBuf.tm_hour, tmBuf.tm_min);
            std::snprintf(dateBuf, sizeof(dateBuf), "%02d-%02d", tmBuf.tm_mon + 1, tmBuf.tm_mday);

            std::string json = "{";
            json += "\"timeStr\":\"" + jsonEscapeStr(timeBuf) + "\"";
            json += ",\"dateStr\":\"" + jsonEscapeStr(dateBuf) + "\"";
            json += ",\"battery\":{\"level\":" + std::to_string(bat.level) +
                    ",\"charging\":" + (bat.charging ? "true" : "false") + "}";
            json += ",\"wifi\":{\"enabled\":" + std::string(wifi.enabled ? "true" : "false") +
                    ",\"connected\":" + (wifi.connected ? "true" : "false") +
                    ",\"ssid\":\"" + jsonEscapeStr(wifi.ssid) + "\"" +
                    ",\"ip\":\"" + jsonEscapeStr(wifi.ip) + "\"}";
            json += ",\"bluetooth\":{\"supported\":" + std::string(bt.supported ? "true" : "false") +
                    ",\"enabled\":" + (bt.enabled ? "true" : "false") +
                    ",\"connected\":" + (bt.connected ? "true" : "false") +
                    ",\"deviceName\":\"" + jsonEscapeStr(bt.deviceName) + "\"" +
                    ",\"deviceMac\":\"" + jsonEscapeStr(bt.deviceMac) + "\"}";
            json += ",\"audioRoute\":{\"kind\":\"" + jsonEscapeStr(openfalcon::audioOutputKindToString(route.kind)) +
                    "\",\"deviceName\":\"" + jsonEscapeStr(route.deviceName) + "\"" +
                    ",\"btMac\":\"" + jsonEscapeStr(route.btMac) + "\"" +
                    ",\"btConnected\":" + (route.btConnected ? "true" : "false") +
                    ",\"manualSpeakerOverride\":" + (route.manualSpeakerOverride ? "true" : "false") + "}";
            json += ",\"volume\":" + std::to_string(hal.getVolumePercent());
            json += ",\"brightness\":" + std::to_string(hal.getBrightnessPercent());
            json += ",\"gripHand\":\"" + jsonEscapeStr(openfalcon::gripHandToString(grip)) + "\"";
            json += ",\"supportsLeftHandMode\":" + std::string(mProfile.supportsLeftHandMode ? "true" : "false");
            json += ",\"gripRightRotates180\":" + std::string(mProfile.gripRightRotates180 ? "true" : "false");
            json += ",\"screenRotation\":" + std::to_string(curRot);
            json += ",\"homeAppId\":\"" + jsonEscapeStr(sc.activeHomeAppId) + "\"";
            json += ",\"topPanelAppId\":\"" + jsonEscapeStr(sc.activeSysUiAppId) + "\"";
            json += ",\"selectedHomeAppId\":\"" + jsonEscapeStr(sc.selectedHomeAppId) + "\"";
            json += ",\"selectedHomeAppName\":\"" + jsonEscapeStr(sc.selectedHomeAppName) + "\"";
            json += ",\"selectedSysUiAppId\":\"" + jsonEscapeStr(sc.selectedSysUiAppId) + "\"";
            json += ",\"selectedSysUiAppName\":\"" + jsonEscapeStr(sc.selectedSysUiAppName) + "\"";
            json += ",\"stockHomeAppId\":\"" + jsonEscapeStr(sc.stockHomeAppId) + "\"";
            json += ",\"shellMode\":\"" + jsonEscapeStr(sc.shellMode) + "\"";
            json += ",\"stockShellAvailable\":" + std::string(sc.stockShellAvailable ? "true" : "false");
            json += ",\"stockSidecarAvailable\":" +
                    std::string((!mIsSubEngine && mProfile.quirks.useStockFalconSidecar) ? "true" : "false");
            json += ",\"unreadNotifications\":" +
                    std::to_string(openfalcon::NotificationCenter::instance().unreadCount());
            json += ",\"mediaSession\":{\"active\":" + std::string(ms.active ? "true" : "false") +
                    ",\"playing\":" + (ms.playing ? "true" : "false") +
                    ",\"paused\":" + (ms.paused ? "true" : "false") +
                    ",\"appId\":\"" + jsonEscapeStr(ms.appId) + "\"" +
                    ",\"appName\":\"" + jsonEscapeStr(ms.appName) + "\"" +
                    ",\"title\":\"" + jsonEscapeStr(ms.title) + "\"" +
                    ",\"artist\":\"" + jsonEscapeStr(ms.artist) + "\"" +
                    ",\"coverUri\":\"" + jsonEscapeStr(ms.coverUri) + "\"" +
                    ",\"positionMs\":" + std::to_string(ms.estimatedPositionMs()) +
                    ",\"durationMs\":" + std::to_string(ms.durationMs) +
                    ",\"rate\":" + std::to_string(ms.rate) +
                    ",\"explicitSdk\":" + (ms.explicitSdk ? "true" : "false") +
                    ",\"capabilitiesMask\":" + std::to_string(ms.capabilitiesMask) + "}";
            json += "}";
            sub->sendChannelRpcResp(rpc.reqId, true, json);
            return;
        }
        if (m == "shell.getConfig") {
            const auto sc = buildShellConfigSnapshot();
            auto emitProviders = [&](const std::vector<openfalcon::ShellProviderInfo> &list) -> std::string {
                std::string arr = "[";
                for (size_t i = 0; i < list.size(); ++i) {
                    const auto &p = list[i];
                    if (i > 0) arr += ",";
                    arr += "{\"appid\":\"" + jsonEscapeStr(p.appid) +
                           "\",\"appName\":\"" + jsonEscapeStr(p.appName) +
                           "\",\"version\":\"" + jsonEscapeStr(p.version) +
                           "\",\"icon\":\"" + jsonEscapeStr(p.iconPath) +
                           "\",\"role\":\"" + jsonEscapeStr(p.role) +
                           "\",\"runtime\":\"" + jsonEscapeStr(p.runtime) +
                           "\",\"isBuiltin\":" + (p.isBuiltin ? "true" : "false") +
                           ",\"sysui\":{";
                    if (p.role == "sysui") {
                        arr += "\"shade\":\"" + jsonEscapeStr(p.shadePage) +
                               "\",\"tasks\":\"" + jsonEscapeStr(p.tasksPage) +
                               "\",\"settings\":\"" + jsonEscapeStr(p.settingsPage) + "\"";
                    }
                    arr += "}}";
                }
                arr += "]";
                return arr;
            };
            std::string json = "{";
            json += "\"shellMode\":\"" + jsonEscapeStr(sc.shellMode) + "\"";
            json += ",\"stockShellAvailable\":" + std::string(sc.stockShellAvailable ? "true" : "false");
            json += ",\"activeHomeAppId\":\"" + jsonEscapeStr(sc.activeHomeAppId) + "\"";
            json += ",\"selectedHomeAppId\":\"" + jsonEscapeStr(sc.selectedHomeAppId) + "\"";
            json += ",\"selectedHomeAppName\":\"" + jsonEscapeStr(sc.selectedHomeAppName) + "\"";
            json += ",\"activeSysUiAppId\":\"" + jsonEscapeStr(sc.activeSysUiAppId) + "\"";
            json += ",\"selectedSysUiAppId\":\"" + jsonEscapeStr(sc.selectedSysUiAppId) + "\"";
            json += ",\"selectedSysUiAppName\":\"" + jsonEscapeStr(sc.selectedSysUiAppName) + "\"";
            json += ",\"stockHomeAppId\":\"" + jsonEscapeStr(sc.stockHomeAppId) + "\"";
            json += ",\"launchers\":" + emitProviders(sc.launchers);
            json += ",\"sysuis\":" + emitProviders(sc.sysuis);
            json += "}";
            sub->sendChannelRpcResp(rpc.reqId, true, json);
            return;
        }
        if (m == "shell.switchDesktop" || m == "shell.setMode") {
            if (!checkCallerShellPermission(mCurrentAppId, "shell.launcher|shell.sysui", m)) {
                sub->sendChannelRpcResp(rpc.reqId, true, "{\"ok\":false}");
                return;
            }
            std::string mode = jsonExtractFieldStr(rpc.argsJson, "mode");
            if (mode.empty()) mode = "toggle";
            sub->sendChannelRpcResp(rpc.reqId, true, "{\"ok\":true}");
            postMainCallback([this, mode]() { setShellModeOnMain(mode); });
            return;
        }
        if (m == "shell.selectHome") {
            if (!checkCallerShellPermission(mCurrentAppId, "shell.settings", m)) {
                sub->sendChannelRpcResp(rpc.reqId, true, "{\"ok\":false}");
                return;
            }
            std::string appId = jsonExtractFieldStr(rpc.argsJson, "appId");
            if (appId.empty()) appId = jsonExtractFieldStr(rpc.argsJson, "appid");
            bool activateNow = true;
            std::string err;
            JQuick::Json p = JQuick::Json::parse(rpc.argsJson, err);
            if (err.empty() && p.is_object() && p["activateNow"].is_bool()) {
                activateNow = p["activateNow"].bool_value();
            }
            bool ok = selectHomeAppOnMain(appId, activateNow);
            sub->sendChannelRpcResp(rpc.reqId, true, std::string("{\"ok\":") + (ok ? "true" : "false") + "}");
            return;
        }
        if (m == "shell.selectSysUi") {
            if (!checkCallerShellPermission(mCurrentAppId, "shell.settings", m)) {
                sub->sendChannelRpcResp(rpc.reqId, true, "{\"ok\":false}");
                return;
            }
            std::string appId = jsonExtractFieldStr(rpc.argsJson, "appId");
            if (appId.empty()) appId = jsonExtractFieldStr(rpc.argsJson, "appid");
            bool ok = selectSysUiAppOnMain(appId);
            sub->sendChannelRpcResp(rpc.reqId, true, std::string("{\"ok\":") + (ok ? "true" : "false") + "}");
            return;
        }
        if (m == "shell.goHome") {
            sub->sendChannelRpcResp(rpc.reqId, true, "{\"ok\":true}");
            postMainCallback([this]() {
                std::string homeTarget = currentHomeAppId();
                if (homeTarget.empty()) homeTarget = openfalcon::loadShellPrefs(mProfile).selectedHomeAppId;
                if (homeTarget.empty()) homeTarget = "openpen-home";
                launchApp(homeTarget, "index", false, false);
            });
            return;
        }
        if (m == "shell.openControlShade") {
            std::string sysUiId, shadePage;
            bool ok = resolveSysUiTarget("shade", false, sysUiId, shadePage);
            sub->sendChannelRpcResp(rpc.reqId, true, std::string("{\"ok\":") + (ok ? "true" : "false") + "}");
            if (ok && mCurrentAppId != sysUiId) {
                postMainCallback([this, sysUiId, shadePage]() { launchApp(sysUiId, shadePage, false, true); });
            }
            return;
        }
        if (m == "shell.closeControlShade") {
            bool ok = !mProfile.topPanelAppId.empty();
            sub->sendChannelRpcResp(rpc.reqId, true, std::string("{\"ok\":") + (ok ? "true" : "false") + "}");
            if (ok) postMainCallback([this]() { startAutoCloseTopPanel(); });
            return;
        }
        if (m == "shell.openMultitasking") {
            std::string sysUiId, tasksPage;
            bool ok = resolveSysUiTarget("tasks", false, sysUiId, tasksPage);
            sub->sendChannelRpcResp(rpc.reqId, true, std::string("{\"ok\":") + (ok ? "true" : "false") + "}");
            if (ok) postMainCallback([this, sysUiId, tasksPage]() { launchApp(sysUiId, tasksPage, false, true); });
            return;
        }
        if (m == "shell.openSystemSettings") {
            std::string tab = jsonExtractFieldStr(rpc.argsJson, "tab");
            bool forceBuiltin = false;
            std::string err;
            JQuick::Json p = JQuick::Json::parse(rpc.argsJson, err);
            if (err.empty() && p.is_object() && p["forceBuiltin"].is_bool()) {
                forceBuiltin = p["forceBuiltin"].bool_value();
            }
            std::string sysUiId, settingsPage;
            bool ok = resolveSysUiTarget("settings", forceBuiltin, sysUiId, settingsPage);
            sub->sendChannelRpcResp(rpc.reqId, true, std::string("{\"ok\":") + (ok ? "true" : "false") + "}");
            if (ok) {
                std::string page = tab.empty() ? settingsPage : (settingsPage + "?tab=" + tab);
                postMainCallback([this, sysUiId, page]() { launchApp(sysUiId, page, false, true); });
            }
            return;
        }
        if (m == "shell.openStockSettings") {
            std::string page = jsonExtractFieldStr(rpc.argsJson, "page");
            if (page.empty() || page == "main") page = "index?explicit=1";
            else if (page == "index") page = "index?explicit=1";
            else if (page == "bluetooth") page = "bt";
            std::string sid = resolveStockSettingsAppId();
            bool ok = !sid.empty();
            sub->sendChannelRpcResp(rpc.reqId, true, std::string("{\"ok\":") + (ok ? "true" : "false") + "}");
            if (ok) postMainCallback([this, sid, page]() { launchApp(sid, page, false, true); });
            return;
        }
        if (m == "shell.switchToStockRuntime") {
            if (!checkCallerShellPermission(mCurrentAppId, "shell.settings", m)) {
                sub->sendChannelRpcResp(rpc.reqId, true, "{\"ok\":false}");
                return;
            }
            const char *sockEnv = std::getenv("OPENFALCON_AGENT_SOCKET");
            const char *sockPath = (sockEnv && sockEnv[0]) ? sockEnv : "/tmp/of-agent.sock";
            int fd = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
            bool sent = false;
            if (fd >= 0) {
                struct sockaddr_un addr{};
                addr.sun_family = AF_UNIX;
                std::snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", sockPath);
                if (::connect(fd, reinterpret_cast<struct sockaddr *>(&addr), sizeof(addr)) == 0) {
                    const char *cmd = "{\"cmd\":\"restore_stock\"}\n";
                    if (::write(fd, cmd, std::strlen(cmd)) > 0) sent = true;
                }
                ::close(fd);
            }
            sub->sendChannelRpcResp(rpc.reqId, true, std::string("{\"ok\":") + (sent ? "true" : "false") + "}");
            return;
        }
        if (m == "pm.listAppsWithVisibility") {
            TempJsParser parser;
            const auto list = mPkgMgr.listAppsWithVisibility(parser.ctx);
            const bool sidecarAvail = !mIsSubEngine && mProfile.quirks.useStockFalconSidecar;
            std::string json = "[";
            for (size_t i = 0; i < list.size(); ++i) {
                const auto &a = list[i];
                const auto ov = openfalcon::getAppRuntimePolicyOverride(a.appid);
                const bool onlyArm32Hint =
                    !a.pkgDir.empty() &&
                    ((::access((a.pkgDir + "/libs/armeabi-v7a").c_str(), F_OK) == 0 ||
                      ::access((a.pkgDir + "/libs/armeabi").c_str(), F_OK) == 0) &&
                     ::access((a.pkgDir + "/libs/arm64-v8a").c_str(), F_OK) != 0);
                const auto effEng = openfalcon::resolveEffectiveEngine(
                    a.appid, a.isSystemPreset, a.isOpenFalconExclusive, onlyArm32Hint, sidecarAvail);
                const auto effGuard = openfalcon::resolveEffectiveGuardrailMode(a.appid);
                std::string iconUri = a.iconPath;
                if (!iconUri.empty() && iconUri[0] == '/') iconUri = "file://" + iconUri;
                if (i > 0) json += ",";
                json += "{\"appid\":\"" + jsonEscapeStr(a.appid) +
                        "\",\"appName\":\"" + jsonEscapeStr(a.appName) +
                        "\",\"version\":\"" + jsonEscapeStr(a.version) +
                        "\",\"icon\":\"" + jsonEscapeStr(iconUri) +
                        "\",\"runtime\":\"" + jsonEscapeStr(a.runtime) +
                        "\",\"isOpenFalconExclusive\":" + (a.isOpenFalconExclusive ? "true" : "false") +
                        ",\"isSystemPreset\":" + (a.isSystemPreset ? "true" : "false") +
                        ",\"canToggleOpenFalcon\":" + (a.canToggleOpenFalcon ? "true" : "false") +
                        ",\"canToggleStock\":" + (a.canToggleStock ? "true" : "false") +
                        ",\"lockedOnStock\":" + (a.lockedOnStock ? "true" : "false") +
                        ",\"showOnOpenFalcon\":" + (a.showOnOpenFalcon ? "true" : "false") +
                        ",\"showOnStock\":" + (a.showOnStock ? "true" : "false") +
                        ",\"enginePolicy\":\"" + jsonEscapeStr(openfalcon::appEngineChoiceName(ov.engine)) +
                        "\",\"effectiveEngine\":\"" + jsonEscapeStr(openfalcon::appEngineChoiceName(effEng)) +
                        "\",\"guardrailPolicy\":\"" + jsonEscapeStr(openfalcon::appGuardrailChoiceName(ov.guardrail)) +
                        "\",\"effectiveGuardrail\":\"" + jsonEscapeStr(openfalcon::guardrailModeName(effGuard)) +
                        "\",\"stockSidecarAvailable\":" + (sidecarAvail ? "true" : "false") + "}";
            }
            json += "]";
            sub->sendChannelRpcResp(rpc.reqId, true, json);
            return;
        }
        if (m == "pm.setAppVisibility") {
            if (!checkCallerShellPermission(mCurrentAppId, "shell.settings", m)) {
                sub->sendChannelRpcResp(rpc.reqId, true, "{\"ok\":false}");
                return;
            }
            std::string err;
            JQuick::Json p = JQuick::Json::parse(rpc.argsJson, err);
            bool ok = false;
            if (err.empty() && p.is_object()) {
                std::string appId = p["appId"].is_string() ? p["appId"].string_value()
                                  : (p["appid"].is_string() ? p["appid"].string_value() : std::string());
                bool hasOf = p["showOnOpenFalcon"].is_bool();
                bool showOf = hasOf ? p["showOnOpenFalcon"].bool_value() : true;
                bool hasStock = p["showOnStock"].is_bool();
                bool showStock = hasStock ? p["showOnStock"].bool_value() : true;
                TempJsParser parser;
                ok = mPkgMgr.setAppVisibility(parser.ctx, appId, hasOf, showOf, hasStock, showStock);
                if (ok) postMainCallback([this]() { syncPackagesAndNotifyHome(); });
            }
            sub->sendChannelRpcResp(rpc.reqId, true, std::string("{\"ok\":") + (ok ? "true" : "false") + "}");
            return;
        }
        if (m == "pm.hideOpenFalconOnlyOnStock") {
            if (!checkCallerShellPermission(mCurrentAppId, "shell.settings", m)) {
                sub->sendChannelRpcResp(rpc.reqId, true, "{\"ok\":false}");
                return;
            }
            TempJsParser parser;
            bool ok = mPkgMgr.hideOpenFalconExclusiveOnStock(parser.ctx);
            if (ok) postMainCallback([this]() { syncPackagesAndNotifyHome(); });
            sub->sendChannelRpcResp(rpc.reqId, true, std::string("{\"ok\":") + (ok ? "true" : "false") + "}");
            return;
        }
        if (m == "pm.getRunningApps") {
            std::vector<openfalcon::RunningAppStatus> running;
            if (mSession && !mSession->appId.empty() && !isShellOrOverlayApp(mSession->appId)) {
                running.push_back({mSession->appId, true, isAppPlayingAudio(mSession->appId)});
            }
            for (auto it = mBackgroundSessions.rbegin(); it != mBackgroundSessions.rend(); ++it) {
                const auto &bg = *it;
                if (!bg || bg->appId.empty() || isShellOrOverlayApp(bg->appId)) continue;
                if (!bg->domBridge || !bg->domBridge->activeRoot()) continue;
                running.push_back({bg->appId, false, isAppPlayingAudio(bg->appId)});
            }
            std::string json = "[";
            for (size_t i = 0; i < running.size(); ++i) {
                if (i > 0) json += ",";
                json += "{\"appid\":\"" + jsonEscapeStr(running[i].appId) +
                        "\",\"foreground\":" + (running[i].foreground ? "true" : "false") +
                        ",\"playingAudio\":" + (running[i].playingAudio ? "true" : "false") + "}";
            }
            json += "]";
            sub->sendChannelRpcResp(rpc.reqId, true, json);
            return;
        }
        if (m == "pm.stopApp") {
            std::string target = jsonExtractFieldStr(rpc.argsJson, "appId");
            if (target.empty()) target = jsonExtractFieldStr(rpc.argsJson, "appid");
            if (!target.empty() && target != mCurrentAppId &&
                !checkCallerShellPermission(mCurrentAppId, "shell.launcher|shell.sysui", m)) {
                sub->sendChannelRpcResp(rpc.reqId, true, "{\"ok\":false}");
                return;
            }
            if (mBackend) mBackend->stopAudioForApp(target);
            openfalcon::AudioPlayerEngine::instance().stopForApp(target);
            openfalcon::MediaSessionManager::instance().clearSession(target);
            bool ok = stopAppById(target);
            sub->sendChannelRpcResp(rpc.reqId, true, std::string("{\"ok\":") + (ok ? "true" : "false") + "}");
            return;
        }
        if (m == "pm.uninstallApp") {
            if (!checkCallerShellPermission(mCurrentAppId, "shell.settings", m)) {
                sub->sendChannelRpcResp(rpc.reqId, true, "{\"ok\":false}");
                return;
            }
            std::string target = jsonExtractFieldStr(rpc.argsJson, "appId");
            if (target.empty()) target = jsonExtractFieldStr(rpc.argsJson, "appid");
            bool ok = false;
            std::string err;
            int stockCode = 0;
            if (!target.empty()) {
                TempJsParser parser;
                if (!mPkgMgr.canUninstallApp(parser.ctx, target, &err, &stockCode)) {
                    ok = false;
                } else {
                    if (mBackend) mBackend->stopAudioForApp(target);
                    stopAppById(target);
                    ok = mPkgMgr.uninstallApp(parser.ctx, target, err, &stockCode);
                    if (ok) {
                        std::string dummyErr;
                        if (isUserKeepAlivePinned(target)) (void)setUserKeepAlivePinned(target, false, dummyErr);
                        postMainCallback([this]() { syncPackagesAndNotifyHome(); });
                    }
                }
            }
            std::string resp = std::string("{\"ok\":") + (ok ? "true" : "false");
            if (!err.empty()) {
                resp += ",\"message\":\"" + jsonEscapeStr(err) + "\"";
            }
            if (stockCode != 0) {
                resp += ",\"code\":" + std::to_string(stockCode);
            }
            resp += "}";
            sub->sendChannelRpcResp(rpc.reqId, true, resp);
            return;
        }
        if (m == "device.setBrightnessPercent") {
            int pct = jsonExtractFieldInt(rpc.argsJson, "percent", -1);
            if (pct < 0) pct = jsonExtractFieldInt(rpc.argsJson, "value", 80);
            pct = std::clamp(pct, 1, 100);
            auto &hal = openfalcon::DeviceHalHub::instance();
            bool ok = hal.setBrightnessPercent(pct);
            sub->sendChannelRpcResp(rpc.reqId, true,
                                    std::string("{\"ok\":") + (ok ? "true" : "false") +
                                        ",\"brightness\":" + std::to_string(hal.getBrightnessPercent()) + "}");
            return;
        }
        if (m == "device.setWifiEnabled") {
            if (!checkCallerShellPermission(mCurrentAppId, "shell.sysui|shell.settings", m)) {
                sub->sendChannelRpcResp(rpc.reqId, true, "{\"ok\":false}");
                return;
            }
            std::string err;
            JQuick::Json p = JQuick::Json::parse(rpc.argsJson, err);
            bool en = (err.empty() && p.is_object() && p["enabled"].is_bool()) ? p["enabled"].bool_value() : true;
            bool ok = openfalcon::DeviceHalHub::instance().setWifiEnabled(en);
            sub->sendChannelRpcResp(rpc.reqId, true, std::string("{\"ok\":") + (ok ? "true" : "false") + "}");
            return;
        }
        if (m == "device.setBluetoothEnabled") {
            if (!checkCallerShellPermission(mCurrentAppId, "shell.sysui|shell.settings", m)) {
                sub->sendChannelRpcResp(rpc.reqId, true, "{\"ok\":false}");
                return;
            }
            std::string err;
            JQuick::Json p = JQuick::Json::parse(rpc.argsJson, err);
            bool en = (err.empty() && p.is_object() && p["enabled"].is_bool()) ? p["enabled"].bool_value() : true;
            bool ok = openfalcon::DeviceHalHub::instance().setBluetoothEnabled(en);
            sub->sendChannelRpcResp(rpc.reqId, true, std::string("{\"ok\":") + (ok ? "true" : "false") + "}");
            return;
        }
        if (m == "notification.list") {
            const auto items = openfalcon::NotificationCenter::instance().list();
            std::string json = "[";
            for (size_t i = 0; i < items.size(); ++i) {
                const auto &n = items[i];
                if (i > 0) json += ",";
                json += "{\"id\":" + std::to_string(n.id) +
                        ",\"appId\":\"" + jsonEscapeStr(n.appId) +
                        "\",\"appName\":\"" + jsonEscapeStr(n.appName) +
                        "\",\"tag\":\"" + jsonEscapeStr(n.tag) +
                        "\",\"title\":\"" + jsonEscapeStr(n.title) +
                        "\",\"body\":\"" + jsonEscapeStr(n.body) +
                        "\",\"actionUrl\":\"" + jsonEscapeStr(n.actionUrl) +
                        "\",\"priority\":" + std::to_string(static_cast<int>(n.priority)) +
                        ",\"ongoing\":" + (n.ongoing ? "true" : "false") +
                        ",\"read\":" + (n.read ? "true" : "false") +
                        ",\"timestampMs\":" + std::to_string(n.timestampMs) + "}";
            }
            json += "]";
            sub->sendChannelRpcResp(rpc.reqId, true, json);
            return;
        }
        if (m == "notification.clear") {
            if (!checkCallerShellPermission(mCurrentAppId, "shell.sysui|shell.settings", m)) {
                sub->sendChannelRpcResp(rpc.reqId, true, "{\"ok\":false}");
                return;
            }
            std::string err;
            JQuick::Json p = JQuick::Json::parse(rpc.argsJson, err);
            bool inc = (err.empty() && p.is_object() && p["includeOngoing"].is_bool())
                           ? p["includeOngoing"].bool_value()
                           : false;
            openfalcon::NotificationCenter::instance().clearAll(inc);
            sub->sendChannelRpcResp(rpc.reqId, true, "{\"ok\":true}");
            return;
        }
        if (m == "notification.markRead") {
            if (!checkCallerShellPermission(mCurrentAppId, "shell.sysui|shell.settings", m)) {
                sub->sendChannelRpcResp(rpc.reqId, true, "{\"ok\":false}");
                return;
            }
            openfalcon::NotificationCenter::instance().markAllRead();
            sub->sendChannelRpcResp(rpc.reqId, true, "{\"ok\":true}");
            return;
        }
        if (m == "media.getSession") {
            const auto ms = openfalcon::MediaSessionManager::instance().currentSession();
            std::string json = "{\"active\":" + std::string(ms.active ? "true" : "false") +
                               ",\"playing\":" + (ms.playing ? "true" : "false") +
                               ",\"paused\":" + (ms.paused ? "true" : "false") +
                               ",\"appId\":\"" + jsonEscapeStr(ms.appId) + "\"" +
                               ",\"appName\":\"" + jsonEscapeStr(ms.appName) + "\"" +
                               ",\"title\":\"" + jsonEscapeStr(ms.title) + "\"" +
                               ",\"artist\":\"" + jsonEscapeStr(ms.artist) + "\"" +
                               ",\"coverUri\":\"" + jsonEscapeStr(ms.coverUri) + "\"" +
                               ",\"positionMs\":" + std::to_string(ms.estimatedPositionMs()) +
                               ",\"durationMs\":" + std::to_string(ms.durationMs) +
                               ",\"rate\":" + std::to_string(ms.rate) +
                               ",\"explicitSdk\":" + (ms.explicitSdk ? "true" : "false") +
                               ",\"capabilitiesMask\":" + std::to_string(ms.capabilitiesMask) + "}";
            sub->sendChannelRpcResp(rpc.reqId, true, json);
            return;
        }
        if (m == "media.dispatchControl") {
            const auto curMs = openfalcon::MediaSessionManager::instance().currentSession();
            if (!curMs.active) {
                sub->sendChannelRpcResp(rpc.reqId, true, "{\"ok\":false}");
                return;
            }
            const bool ownsSession = !mCurrentAppId.empty() && curMs.appId == mCurrentAppId;
            const bool hasShellPerm = ownsSession
                ? checkCallerShellPermission(mCurrentAppId, "shell.launcher|shell.sysui", "")
                : checkCallerShellPermission(mCurrentAppId, "shell.launcher|shell.sysui", m);
            if (!ownsSession && !hasShellPerm) {
                sub->sendChannelRpcResp(rpc.reqId, true, "{\"ok\":false}");
                return;
            }
            std::string actStr = jsonExtractFieldStr(rpc.argsJson, "action");
            int64_t seekMs = jsonExtractFieldInt(rpc.argsJson, "seekMs", 0);
            bool ok = openfalcon::MediaSessionManager::instance().dispatchControl(
                openfalcon::parseMediaControlAction(actStr),
                seekMs,
                hasShellPerm ? std::string() : mCurrentAppId);
            sub->sendChannelRpcResp(rpc.reqId, true, std::string("{\"ok\":") + (ok ? "true" : "false") + "}");
            return;
        }
        sub->sendChannelRpcResp(rpc.reqId, false, "\"unknown method: " + jsonEscapeStr(m) + "\"");
    }
#endif

    void postMainCallback(std::function<void()> fn) {
        if (!fn) return;
        {
            std::lock_guard<std::mutex> lk(mControlMutex);
            mPendingMainCallbacks.push_back(std::move(fn));
        }
        wakeMainLooper();
    }

    void drainMainCallbacks() {
        std::vector<std::function<void()>> batch;
        {
            std::lock_guard<std::mutex> lk(mControlMutex);
            if (mPendingMainCallbacks.empty()) return;
            batch.swap(mPendingMainCallbacks);
        }
        for (auto &fn : batch) {
            if (fn) fn();
        }
    }

    void dispatchMediaControlOnMain(const std::string &appId,
                                    openfalcon::MediaControlAction action,
                                    int64_t seekMs) {
        auto &audio = openfalcon::AudioPlayerEngine::instance();
        const auto beforeAudio = audio.status();
        JsSession *target = appId.empty() ? mSession.get() : findLiveSession(appId);
        if (target) {
#if !defined(OF_DISPLAY_SHM_PROXY)
            if (target->subEngine && target->subEngine->kind() == SubEngineKind::FlutterV1) {
                std::string raw = std::string("{\"action\":\"") + openfalcon::mediaControlActionToString(action) +
                                  "\",\"seekMs\":" + std::to_string(seekMs) + "}";
                target->subEngine->sendAidEvent("media_action", raw);
                return;
            }
#endif
            if (target->ctx) {
                withSessionLooperScope(target, [&]() {
                    std::string js = std::string("if (typeof __of_dispatch_media_action === 'function') { "
                                                 "__of_dispatch_media_action('") +
                                     openfalcon::mediaControlActionToString(action) + "'," +
                                     std::to_string(seekMs) + "); }";
                    JSValue r = JS_Eval(target->ctx, js.c_str(), js.size(), "<media_action>", JS_EVAL_TYPE_GLOBAL);
                    JS_FreeValue(target->ctx, r);
                    if (target->rt) drainRuntimeJobs(target->rt);
                });
            }
        }

        const auto afterAudio = audio.status();
        const bool matchAudio = beforeAudio.active && (appId.empty() || beforeAudio.appId == appId);
        const bool jsHandledAudio =
            (beforeAudio.uuid != afterAudio.uuid) ||
            (beforeAudio.active != afterAudio.active) ||
            (beforeAudio.paused != afterAudio.paused) ||
            (action == openfalcon::MediaControlAction::Seek &&
             std::llabs(beforeAudio.positionMs - afterAudio.positionMs) > 250);

        if (matchAudio && !jsHandledAudio) {
            switch (action) {
                case openfalcon::MediaControlAction::Play:
                    audio.resume(afterAudio.uuid);
                    return;
                case openfalcon::MediaControlAction::Pause:
                    audio.pause(afterAudio.uuid);
                    return;
                case openfalcon::MediaControlAction::Toggle:
                    if (afterAudio.playing && !afterAudio.paused) audio.pause(afterAudio.uuid);
                    else audio.resume(afterAudio.uuid);
                    return;
                case openfalcon::MediaControlAction::Stop:
                    audio.stop(afterAudio.uuid);
                    return;
                case openfalcon::MediaControlAction::Seek:
                    audio.seek(seekMs, afterAudio.uuid);
                    return;
                default:
                    break;
            }
        }

        if (target && target->domBridge && target->domBridge->hasActiveVideoPlayer()) {
            (void)target->domBridge->dispatchVideoMediaControl(action, seekMs);
        }
    }

    void drainAidEvents() {
        std::vector<std::pair<std::string, std::string>> batch;
        {
            std::lock_guard<std::mutex> lk(mControlMutex);
            if (mPendingAidEvents.empty()) return;
            batch.swap(mPendingAidEvents);
        }

#if !defined(OF_DISPLAY_SHM_PROXY)
        auto forwardAidToFlutter = [&](const std::string &ev, const std::string &raw) -> bool {
            if (mSession && mSession->subEngine &&
                mSession->subEngine->kind() == SubEngineKind::FlutterV1) {
                mSession->subEngine->sendAidEvent(ev, raw);
                return true;
            }
            return false;
        };
#else
        auto forwardAidToFlutter = [&](const std::string &, const std::string &) -> bool { return false; };
#endif

        for (const auto &item : batch) {
            const std::string &ev = item.first;
            const std::string &raw = item.second;

            if (ev == "__toast__") {
                mWindow.showToast(raw, 2200);
                continue;
            }

            if (ev == "scan_start") {
                if (mBackend) {
                    if (mBackend->isScreenOff()) mBackend->setScreenOff(false);
                    mBackend->notifyUserActivity();
                }
                mWindow.setImeScanState(true);
                if (!mWindow.isImeActive()) {
                    if (!forwardAidToFlutter(ev, raw) && mCtx && mBackend) {
                        mBackend->dispatchAidEvent(mCtx, ev, raw);
                    }
                }
                continue;
            }

            if (ev == "scan_result") {
                mWindow.setImeScanState(false);
                bool ok = jsonExtractFieldBool(raw, "ok", false);
                std::string text = jsonExtractFieldStr(raw, "text");

                if (mWindow.isImeActive()) {
                    if (ok && !text.empty()) {
                        mWindow.appendImeText(text);
                    } else {
                        mWindow.showToast("未识别到扫描文字", 1400);
                    }
                } else if (!forwardAidToFlutter(ev, raw)) {
                    int n = (mCtx && mBackend) ? mBackend->dispatchAidEvent(mCtx, ev, raw) : 0;
                    if (n == 0 && ok && !text.empty()) {
                        mWindow.showToast("扫描: " + text, 2600);
                    }
                }
                continue;
            }

            if (ev == "ocr_result") {
                if (!forwardAidToFlutter(ev, raw) && mCtx && mBackend) {
                    mBackend->dispatchAidEvent(mCtx, ev, raw);
                }
                continue;
            }

            if (ev == "asr_start") {
                if (mBackend) {
                    if (mBackend->isScreenOff()) mBackend->setScreenOff(false);
                    mBackend->notifyUserActivity();
                }
                mWindow.setImeVoiceState(true, false);
                if (!mWindow.isImeActive() && !forwardAidToFlutter(ev, raw)) {
                    int n = (mCtx && mBackend) ? mBackend->dispatchAidEvent(mCtx, ev, raw) : 0;
                    if (n == 0) {
                        mWindow.showToast("● 正在聆听… 再按功能键结束", 15000);
                    }
                }
                continue;
            }

            if (ev == "asr_level") {
                if (mBackend) mBackend->notifyUserActivity();
                if (!mWindow.isImeActive() && !forwardAidToFlutter(ev, raw) && mCtx && mBackend) {
                    mBackend->dispatchAidEvent(mCtx, ev, raw);
                }
                continue;
            }

            if (ev == "asr_partial") {
                if (mBackend) mBackend->notifyUserActivity();
                std::string text = jsonExtractFieldStr(raw, "text");
                if (mWindow.isImeActive() && !text.empty()) {
                    mWindow.updateImeVoicePartialText(text);
                } else if (!mWindow.isImeActive() && !forwardAidToFlutter(ev, raw) && mCtx && mBackend) {
                    mBackend->dispatchAidEvent(mCtx, ev, raw);
                }
                continue;
            }

            if (ev == "asr_stop") {
                mWindow.setImeVoiceState(false, true);
                if (!mWindow.isImeActive() && !forwardAidToFlutter(ev, raw)) {
                    int n = (mCtx && mBackend) ? mBackend->dispatchAidEvent(mCtx, ev, raw) : 0;
                    if (n == 0) {
                        mWindow.showToast("正在识别语音…", 6000);
                    }
                }
                continue;
            }

            if (ev == "asr_cancel") {
                mWindow.setImeVoiceState(false, false);
                if (mWindow.isImeActive()) {
                    mWindow.cancelImeVoicePartialText();
                } else if (!forwardAidToFlutter(ev, raw) && mCtx && mBackend) {
                    mBackend->dispatchAidEvent(mCtx, ev, raw);
                }
                continue;
            }

            if (ev == "asr_result") {
                mWindow.setImeVoiceState(false, false);
                bool ok = jsonExtractFieldBool(raw, "ok", false);
                std::string text = jsonExtractFieldStr(raw, "text");
                std::string err = jsonExtractFieldStr(raw, "error");

                if (mWindow.isImeActive()) {
                    if (ok && !text.empty()) {
                        mWindow.commitImeVoiceFinalText(text);
                    } else if (ok && mWindow.hasImeVoicePartialSpan()) {
                        mWindow.commitImeVoiceFinalText("");
                    } else {
                        mWindow.cancelImeVoicePartialText();
                        mWindow.showToast(ok ? "未识别到语音" : ("语音错误: " + err), 1600);
                    }
                } else if (!forwardAidToFlutter(ev, raw)) {
                    int n = (mCtx && mBackend) ? mBackend->dispatchAidEvent(mCtx, ev, raw) : 0;
                    if (n == 0) {
                        if (ok && !text.empty()) {
                            mWindow.showToast("语音: " + text, 2800);
                        } else {
                            mWindow.showToast(ok ? "未识别到语音" : ("语音错误: " + err), 1800);
                        }
                    }
                }
                continue;
            }

            if (ev == "model_changed") {
                if (mCtx && mBackend) mBackend->dispatchAidEvent(mCtx, ev, raw);
                continue;
            }
        }
    }

    static void consumeSessionNavFlags(JsSession *s,
                                       std::string &outLaunchApp,
                                       std::string &outLaunchPage,
                                       bool &outWantClose,
                                       bool &outWantExit) {
        outLaunchApp.clear();
        outLaunchPage.clear();
        outWantClose = false;
        outWantExit = false;
        if (!s || !s->ctx || !s->domBridge || !s->domBridge->consumePendingNavFlag()) return;
        JSContext *ctx = s->ctx;
        JSValue global = JS_GetGlobalObject(ctx);

        JSValue req = JS_GetPropertyStr(ctx, global, "__of_pending_launch");
        if (JS_IsObject(req)) {
            JS_SetPropertyStr(ctx, global, "__of_pending_launch", JS_UNDEFINED);
            JSValue av = JS_GetPropertyStr(ctx, req, "appId");
            JSValue pv = JS_GetPropertyStr(ctx, req, "page");
            const char *as = JS_IsString(av) ? JS_ToCString(ctx, av) : nullptr;
            const char *ps = JS_IsString(pv) ? JS_ToCString(ctx, pv) : nullptr;
            if (as) {
                outLaunchApp = as;
                JS_FreeCString(ctx, as);
            }
            outLaunchPage = ps ? ps : "index";
            if (ps) JS_FreeCString(ctx, ps);
            JS_FreeValue(ctx, av);
            JS_FreeValue(ctx, pv);
        }
        JS_FreeValue(ctx, req);

        JSValue cl = JS_GetPropertyStr(ctx, global, "__of_pending_close");
        outWantClose = JS_ToBool(ctx, cl) > 0;
        if (outWantClose) {
            JS_SetPropertyStr(ctx, global, "__of_pending_close", JS_FALSE);
        }
        JS_FreeValue(ctx, cl);

        JSValue ex = JS_GetPropertyStr(ctx, global, "__of_pending_exit");
        outWantExit = JS_ToBool(ctx, ex) > 0;
        if (outWantExit) {
            JS_SetPropertyStr(ctx, global, "__of_pending_exit", JS_FALSE);
        }
        JS_FreeValue(ctx, ex);
        JS_FreeValue(ctx, global);
    }

    void checkPendingNavigation() {
        std::string pendingApp, pendingPage;
        bool wakeScreen = false;
        bool forceClose = false;
        bool recordBackStack = true;
        bool pendingBack = false;
        std::vector<std::pair<std::string, bool>> pendingCloses;
        {
            std::lock_guard<std::mutex> lk(mControlMutex);
            pendingBack = mPendingBackKey;
            mPendingBackKey = false;
            if (!mPendingCloseApps.empty()) {
                pendingCloses.swap(mPendingCloseApps);
            }
            if (!mPendingLaunchApp.empty()) {
                pendingApp = std::move(mPendingLaunchApp);
                pendingPage = std::move(mPendingLaunchPage);
                wakeScreen = mWakeScreenOnLaunch;
                forceClose = mPendingForceCloseCurrent;
                mPendingLaunchApp.clear();
                mPendingLaunchPage.clear();
                mWakeScreenOnLaunch = false;
                mPendingForceCloseCurrent = false;
            }
        }
        if (pendingBack) {
            mAutoIntentChainDepth = 0;
            if (mWindow.isIntentChooserActive()) {
                mWindow.closeIntentChooser(/*invokeCancel=*/true);
                mWindow.markDirty();
                return;
            }
            if (mWindow.isImeActive()) {
                mWindow.closeIme("", true);
                return;
            }
#if !defined(OF_DISPLAY_SHM_PROXY)
            if (mSession && mSession->isStockSidecarProxy) {
                if (mStockSidecar) {
                    (void)mStockSidecar->sendNavigateBack();
                } else {
                    launchApp(popPreviousAppOrHome(), "index", /*forceCloseCurrent=*/true, /*recordBackStack=*/false);
                }
                return;
            }
            if (mSession && mSession->subEngine) {
                if (!mSession->subEngine->sendNavigateBack()) {
                    launchApp(popPreviousAppOrHome(), "index", /*forceCloseCurrent=*/true, /*recordBackStack=*/false);
                }
                return;
            }
#endif
            if (auto *dom = activeDom()) {
                if (dom->dispatchNavigateBack()) {
                    drainJobs();
                    mWindow.markDirty();
                    return;
                }
            }
            if (mIsSubEngine) {
                if (mSession && mSession->domBridge) {
                    mSession->domBridge->flushKvStoreNow();
                }
#if defined(OF_DISPLAY_SHM_PROXY)
                if (auto *shm = mWindow.shmProxyBackend()) {
                    shm->sendNavRequest("", "index", true);
                }
#endif
                g_quitSignal = 1;
                return;
            }
            if (!mCurrentAppId.empty() && mCurrentAppId != mHomeAppId) {
                if (!mProfile.topPanelAppId.empty() && mCurrentAppId == mProfile.topPanelAppId &&
                    (!activeDom() || activeDom()->activePageName().empty() || activeDom()->activePageName() == "index") &&
                    !(mBackend && mBackend->isScreenOff())) {
                    startAutoCloseTopPanel();
                    return;
                }
                launchApp(popPreviousAppOrHome(), "index", /*forceCloseCurrent=*/false, /*recordBackStack=*/false);
                return;
            }
        }

        // Harvest pending JS navigation flags from background sessions (e.g. resident HOME handling physical Home key)
        for (const auto &bg : mBackgroundSessions) {
            if (!bg || !bg->ctx) continue;
            std::string bgLaunchApp, bgLaunchPage;
            bool bgWantClose = false, bgWantExit = false;
            consumeSessionNavFlags(bg.get(), bgLaunchApp, bgLaunchPage, bgWantClose, bgWantExit);
            if (bgWantExit && bg->appId != mHomeAppId) {
                eraseFromBackStack(bg->appId);
            }
            if (bgWantClose && bg->appId != mHomeAppId) {
                eraseFromBackStack(bg->appId);
                if (!isAppPlayingAudio(bg->appId)) {
                    pendingCloses.emplace_back(bg->appId, true);
                }
            }
            if (!bgLaunchApp.empty() && (pendingApp.empty() || bg->appId == mHomeAppId)) {
                pendingApp = std::move(bgLaunchApp);
                pendingPage = std::move(bgLaunchPage);
            }
        }

        // Harvest pending JS navigation flags from foreground session
        if (mSession && mSession->ctx) {
            std::string fgLaunchApp, fgLaunchPage;
            bool fgWantClose = false, fgWantExit = false;
            consumeSessionNavFlags(mSession.get(), fgLaunchApp, fgLaunchPage, fgWantClose, fgWantExit);
            if (!fgLaunchApp.empty()) {
                if (pendingApp.empty()) {
                    pendingApp = std::move(fgLaunchApp);
                    pendingPage = std::move(fgLaunchPage);
                    if (fgWantClose && mCurrentAppId != mHomeAppId && !isAppPlayingAudio(mCurrentAppId)) {
                        forceClose = true;
                    }
                    if (fgWantClose || fgWantExit) {
                        recordBackStack = false;
                    }
                }
            } else if ((fgWantClose || fgWantExit) && mCurrentAppId != mHomeAppId) {
                if (pendingApp.empty()) {
                    pendingApp = popPreviousAppOrHome();
                    pendingPage = "index";
                    forceClose = fgWantClose && !isAppPlayingAudio(mCurrentAppId);
                    recordBackStack = false;
                }
            }
        }

        for (const auto &clItem : pendingCloses) {
            const std::string &cid = clItem.first;
            bool cforce = clItem.second;
            if (cid.empty() || cid == mHomeAppId) continue;
            eraseFromBackStack(cid);
            if (mSession && mSession->appId == cid) {
                if (pendingApp.empty()) {
                    pendingApp = popPreviousAppOrHome();
                    pendingPage = "index";
                    recordBackStack = false;
                }
                if (pendingApp != cid) {
                    if (cforce && !isProtectedResidentApp(cid)) {
                        if (mSession->hasActiveServices) {
                            closeUiPagesKeepServices(mSession.get());
                            mSession->lastActiveMs = monotonicNowMs();
                            mBackgroundSessions.push_back(std::move(mSession));
                            pruneBackgroundSessions();
                        } else {
                            destroySession(std::move(mSession));
                        }
                    } else {
                        suspendCurrentSession();
                    }
                    mRt = nullptr;
                    mCtx = nullptr;
                    mCurrentAppId.clear();
                    JQuick::setTopApp("");
                }
            } else {
                stopAppById(cid);
            }
        }
        if (!pendingApp.empty()) {
            if (mIsSubEngine && pendingApp != mCurrentAppId) {
                if (mSession && mSession->domBridge) {
                    mSession->domBridge->flushKvStoreNow();
                }
                std::string targetApp = (pendingApp == "__host_home__") ? std::string("") : pendingApp;
#if defined(OF_DISPLAY_SHM_PROXY)
                if (auto *shm = mWindow.shmProxyBackend()) {
                    shm->sendNavRequest(targetApp, pendingPage, forceClose);
                }
#endif
                if (forceClose || targetApp.empty()) {
                    g_quitSignal = 1;
                }
                return;
            }
            if (!canResolveLaunchTarget(pendingApp, pendingPage)) {
                fprintf(stderr, "[OpenFalcon] Pending launch target not found: %s\n", pendingApp.c_str());
                showMissingAppToastThrottled(resolveAppAlias(pendingApp));
                return;
            }
            if (wakeScreen && mBackend && mBackend->isScreenOff()) {
                mBackend->setScreenOff(false);
            }
            launchApp(pendingApp, pendingPage, forceClose, recordBackStack);
            return;
        }
    }

    void suspendCurrentSession() {
        if (!mSession) return;
#if !defined(OF_DISPLAY_SHM_PROXY)
        if (mSession->isStockSidecarProxy) {
            if (mWindow.isImeActive()) mWindow.closeIme("", false);
            if (mBackend) mBackend->onSessionClosing(mSession->domBridge.get(), mSession->appId);
            if (mSession->domBridge) mSession->domBridge->setForeground(false);
            if (mStockSidecar) {
                mStockSidecar->sendLifecycleShow(false);
                if (mStockSidecarHiddenSinceMs == 0) {
                    mStockSidecarHiddenSinceMs = monotonicNowMs();
                }
            }
            {
                std::lock_guard<std::mutex> lk(mControlMutex);
                mActiveSubEnginePid = 0;
                mActiveSubEngineSockPath.clear();
            }
            if (mSession->stockSidecarDestroyed) {
                destroySession(std::move(mSession), /*skipRemoteClose=*/true);
                mRt = nullptr;
                mCtx = nullptr;
                return;
            }
            mSession->lastActiveMs = monotonicNowMs();
            mBackgroundSessions.push_back(std::move(mSession));
            mRt = nullptr;
            mCtx = nullptr;
            pruneBackgroundSessions();
            scheduleDeferredLaunchCleanup();
            return;
        }
        if (mSession->subEngine) {
            const bool isHeavySub =
                (mSession->subEngine->kind() == SubEngineKind::FlutterV1 ||
                 mSession->subEngine->kind() == SubEngineKind::NativeGameV1);
            if (mWindow.isImeActive()) mWindow.closeIme("", false);
            if (mBackend) mBackend->onSessionClosing(mSession->domBridge.get(), mSession->appId);
            if (mSession->domBridge) mSession->domBridge->setForeground(false);
            mSession->subEngine->sendLifecycleShow(false);
            {
                std::lock_guard<std::mutex> lk(mControlMutex);
                mActiveSubEnginePid = 0;
                mActiveSubEngineSockPath.clear();
            }
            if (isHeavySub) {
                evictIdleUnpinnedHeavySubEngines();
                if (!isSessionPinnedFromEviction(mSession->appId)) {
                    const long memAvailKb = readMemAvailableKB();
                    const bool lowMem = (memAvailKb >= 0 && memAvailKb < 220 * 1024);
                    if (lowMem || mProfile.memory.maxIdleBackgroundApps <= 1) {
                        fprintf(stderr,
                                "[OpenFalcon] Evicting idle heavy sub-engine session '%s' on suspend (MemAvailable=%ld KB)\n",
                                mSession->appId.c_str(), memAvailKb);
                        destroySession(std::move(mSession));
                        mRt = nullptr;
                        mCtx = nullptr;
                        syncImeCaptureState();
                        scheduleDeferredLaunchCleanup();
                        return;
                    }
                }
            }
            mSession->lastActiveMs = monotonicNowMs();
            mBackgroundSessions.push_back(std::move(mSession));
            mRt = nullptr;
            mCtx = nullptr;
            syncImeCaptureState();
            pruneBackgroundSessions();
            scheduleDeferredLaunchCleanup();
            return;
        }
#endif
        const bool keepServiceOnly = (!mSession->domBridge || !mSession->domBridge->activeRoot() || mSession->bootFailed)
                                     && mSession->hasActiveServices;
        if ((!mSession->domBridge || !mSession->domBridge->activeRoot() || mSession->bootFailed) && !keepServiceOnly) {
            fprintf(stderr, "[OpenFalcon] Not suspending broken/unmounted session '%s'\n",
                    mSession->appId.c_str());
            destroySession(std::move(mSession));
            mRt = nullptr;
            mCtx = nullptr;
            return;
        }
        if (mWindow.isImeActive()) mWindow.closeIme("", false);
        if (mBackend) mBackend->onSessionClosing(mSession->domBridge.get(), mSession->appId);
        if (mSession->domBridge && !keepServiceOnly) {
            if (!mProfile.topPanelAppId.empty() && mSession->appId == mProfile.topPanelAppId &&
                mSession->ctx && mSession->domBridge->activePageName() != "index") {
                withSessionLooperScope(mSession.get(), [&]() {
                    const char *resetJs = "$falcon.redirectTo('index');";
                    JSValue r = JS_Eval(mSession->ctx, resetJs, strlen(resetJs), "<reset_sysui>", JS_EVAL_TYPE_GLOBAL);
                    JS_FreeValue(mSession->ctx, r);
                    drainRuntimeJobs(mSession->rt);
                });
            }
            mSession->domBridge->clearActivePressImmediate();
            mSession->domBridge->setForeground(false);
            mSession->domBridge->dispatchLifecycleAppShow(false);
            mSession->domBridge->flushKvStoreNow();
        }
        if (!mSession->appId.empty() && !keepServiceOnly) {
            JQuick::notifyAppLifecycle(JQuick::LifecycleOnHide, mSession->appId);
        }
        drainRuntimeJobs(mSession->rt);
        if (mSession->rt) JS_RunGC(mSession->rt);
        mSession->lastActiveMs = monotonicNowMs();
        mSession->backgroundSinceMs = mSession->lastActiveMs;
        mBackgroundSessions.push_back(std::move(mSession));
        mRt = nullptr;
        mCtx = nullptr;
        pruneBackgroundSessions();
        scheduleDeferredLaunchCleanup();
    }

    bool isVideoProxyOwnerPinned(const std::string &id) const {
        if (id.empty() || mLastNativePluginAppId.empty() || id != mLastNativePluginAppId) return false;
        if (mCurrentAppId == "openfalcon-video" || isStockVideoPlayerAppId(mCurrentAppId)) return true;
        for (const auto &b : mAppBackStack) {
            if (b == "openfalcon-video" || isStockVideoPlayerAppId(b)) return true;
        }
        return false;
    }

    bool isSessionPinnedFromEviction(const std::string &id) const {
        if (id.empty()) return false;
        if (isProtectedResidentApp(id)) return true;
        if (isAppPlayingAudio(id)) return true;
        if (isVideoProxyOwnerPinned(id)) return true;
        return std::find(mAppBackStack.begin(), mAppBackStack.end(), id) != mAppBackStack.end();
    }

    void evictIdleUnpinnedHeavySubEngines() {
#if !defined(OF_DISPLAY_SHM_PROXY)
        const long availKb = readMemAvailableKB();
        const bool criticalOom = (availKb > 0 && availKb < 140 * 1024);
        for (size_t i = 0; i < mBackgroundSessions.size();) {
            const auto &bg = mBackgroundSessions[i];
            if (bg && bg->subEngine &&
                (bg->subEngine->kind() == SubEngineKind::FlutterV1 ||
                 bg->subEngine->kind() == SubEngineKind::NativeGameV1) &&
                !isSessionPinnedFromEviction(bg->appId) &&
                (criticalOom || !isUserKeepAlivePinned(bg->appId))) {
                fprintf(stderr, "[OpenFalcon] Reclaiming idle background sub-engine '%s'\n",
                        bg->appId.c_str());
                auto victim = std::move(mBackgroundSessions[i]);
                mBackgroundSessions.erase(mBackgroundSessions.begin() + static_cast<std::ptrdiff_t>(i));
                destroySession(std::move(victim));
                continue;
            }
            ++i;
        }
#endif
    }

    void pruneBackgroundSessions() {
#if !defined(OF_DISPLAY_SHM_PROXY)
        const long memAvailKb = readMemAvailableKB();
        if ((memAvailKb >= 0 && memAvailKb < 220 * 1024) || mProfile.memory.maxIdleBackgroundApps <= 1) {
            evictIdleUnpinnedHeavySubEngines();
        }
        if (memAvailKb >= 0 && memAvailKb < 200 * 1024) {
            (void)hibernateStockSidecar("low-memory");
        }
#endif
        const size_t kMaxIdleMiniApps = mProfile.memory.maxIdleBackgroundApps;
        for (;;) {
            size_t idleCount = 0;
            size_t oldestPureJsIdx = mBackgroundSessions.size();
            size_t oldestAnyIdx = mBackgroundSessions.size();
            for (size_t i = 0; i < mBackgroundSessions.size(); ++i) {
                const auto &s = mBackgroundSessions[i];
                if (!s) continue;
                if (isProtectedResidentApp(s->appId)) continue;
                if (isVideoProxyOwnerPinned(s->appId)) continue;
                if (std::find(mAppBackStack.begin(), mAppBackStack.end(), s->appId) != mAppBackStack.end()) {
                    continue;
                }
                const bool hasMountedUi = s->domBridge && (s->domBridge->activeRoot() != nullptr);
                if (s->hasActiveServices && !hasMountedUi) continue;
                if (isAppPlayingAudio(s->appId)) continue;
                if (isUserKeepAlivePinned(s->appId)) continue;
                ++idleCount;
                if (oldestAnyIdx == mBackgroundSessions.size()) {
                    oldestAnyIdx = i;
                }
                if (!s->hasNativeJsapi && !s->hasActiveServices && oldestPureJsIdx == mBackgroundSessions.size()) {
                    oldestPureJsIdx = i;
                }
            }
            size_t oldestIdleIdx = (oldestPureJsIdx < mBackgroundSessions.size())
                                       ? oldestPureJsIdx
                                       : oldestAnyIdx;
            if (idleCount <= kMaxIdleMiniApps || oldestIdleIdx >= mBackgroundSessions.size()) {
                break;
            }
            if (mBackgroundSessions[oldestIdleIdx]->hasActiveServices) {
                JsSession *svcSess = mBackgroundSessions[oldestIdleIdx].get();
                eraseFromBackStack(svcSess->appId);
                fprintf(stderr, "[OpenFalcon] Unmounting idle background UI of service session '%s'\n",
                        svcSess->appId.c_str());
                closeUiPagesKeepServices(svcSess);
                if (isLiveSession(svcSess) && svcSess->domBridge && svcSess->domBridge->activeRoot() != nullptr) {
                    svcSess->domBridge->setActiveRoot(0);
                }
                continue;
            }
            auto evicted = std::move(mBackgroundSessions[oldestIdleIdx]);
            mBackgroundSessions.erase(mBackgroundSessions.begin() + static_cast<std::ptrdiff_t>(oldestIdleIdx));
            eraseFromBackStack(evicted->appId);
            fprintf(stderr, "[OpenFalcon] Evicting idle background session '%s'\n", evicted->appId.c_str());
            destroySession(std::move(evicted));
        }

        for (;;) {
            const long totalRamKb = readMemTotalKB();
            const bool ultraLowRamDevice = (totalRamKb > 0 && totalRamKb < 256 * 1024);
            const long lowMemThreshKb = ultraLowRamDevice ? (32 * 1024) : (180 * 1024);
            const long critMemThreshKb = ultraLowRamDevice ? (18 * 1024) : (130 * 1024);
            const long nowAvailKb = readMemAvailableKB();
            const bool lowMem = (nowAvailKb > 0 && nowAvailKb < lowMemThreshKb);
            const bool criticalLowMem = (nowAvailKb > 0 && nowAvailKb < critMemThreshKb);
            const size_t pinnedCount = listUserKeepAlivePinned().size();
            const bool tooManyBg = (mBackgroundSessions.size() > kMaxIdleMiniApps + 3 + pinnedCount);
            if (!lowMem && !tooManyBg) break;

            size_t victimIdx = mBackgroundSessions.size();
            bool reclaimedPinned = false;
            for (size_t i = 0; i < mBackgroundSessions.size(); ++i) {
                const auto &s = mBackgroundSessions[i];
                if (!s) continue;
                if (isProtectedResidentApp(s->appId)) continue;
                if (isVideoProxyOwnerPinned(s->appId)) continue;
                if (!mHomeAppId.empty() && s->appId == mHomeAppId) continue;
                if (isAppPlayingAudio(s->appId)) continue;
                if (isUserKeepAlivePinned(s->appId)) continue;
                if (!mAppBackStack.empty() && s->appId == mAppBackStack.back()) continue;
                const bool hasMountedUi = s->domBridge && (s->domBridge->activeRoot() != nullptr);
                if (s->hasActiveServices && !hasMountedUi) continue;
                victimIdx = i;
                break;
            }
            if (victimIdx >= mBackgroundSessions.size() && criticalLowMem) {
                for (size_t i = 0; i < mBackgroundSessions.size(); ++i) {
                    const auto &s = mBackgroundSessions[i];
                    if (!s) continue;
                    if (isProtectedResidentApp(s->appId)) continue;
                    if (isVideoProxyOwnerPinned(s->appId)) continue;
                    if (!mHomeAppId.empty() && s->appId == mHomeAppId) continue;
                    if (isAppPlayingAudio(s->appId)) continue;
                    if (!mAppBackStack.empty() && s->appId == mAppBackStack.back()) continue;
                    const bool hasMountedUi = s->domBridge && (s->domBridge->activeRoot() != nullptr);
                    if (s->hasActiveServices && !hasMountedUi) continue;
                    victimIdx = i;
                    reclaimedPinned = true;
                    break;
                }
            }
            if (victimIdx >= mBackgroundSessions.size()) break;

            if (mBackgroundSessions[victimIdx]->hasActiveServices) {
                JsSession *svcSess = mBackgroundSessions[victimIdx].get();
                fprintf(stderr,
                        "[OpenFalcon] Low-memory unmounting deep back-stack UI of service session '%s' (MemAvailable=%ld KB)\n",
                        svcSess->appId.c_str(), nowAvailKb);
                closeUiPagesKeepServices(svcSess);
                if (isLiveSession(svcSess) && svcSess->domBridge && svcSess->domBridge->activeRoot() != nullptr) {
                    svcSess->domBridge->setActiveRoot(0);
                }
                continue;
            }
            auto victim = std::move(mBackgroundSessions[victimIdx]);
            mBackgroundSessions.erase(mBackgroundSessions.begin() + static_cast<std::ptrdiff_t>(victimIdx));
            if (reclaimedPinned) {
                fprintf(stderr,
                        "[OpenFalcon] Critical low-memory (<%ldMB) reclaiming pinned session '%s' (MemAvailable=%ld KB)\n",
                        critMemThreshKb / 1024, victim->appId.c_str(), nowAvailKb);
            } else {
                fprintf(stderr,
                        "[OpenFalcon] Evicting deep back-stack session '%s' (MemAvailable=%ld KB, preserving back-stack)\n",
                        victim->appId.c_str(), nowAvailKb);
            }
            destroySession(std::move(victim));
        }
    }

    void runGcAcrossAllSessions() {
        setCrashBreadcrumb(mCurrentAppId.c_str(), "gc");
        if (mRt) JS_RunGC(mRt);
        for (const auto &bg : mBackgroundSessions) {
            if (bg && bg->rt) JS_RunGC(bg->rt);
        }
    }

    void destroySession(std::unique_ptr<JsSession> s, bool skipRemoteClose = false) {
        if (!s) return;
        setCrashBreadcrumb(s->appId.c_str(), "destroy");
        if (mBackend) mBackend->onSessionClosing(s->domBridge.get(), s->appId);
        if (!s->appId.empty()) {
            mKeepScreenOnApps.erase(s->appId);
            updateKeepScreenOnState();
            if (mBackend) mBackend->stopAudioForApp(s->appId);
            openfalcon::AudioPlayerEngine::instance().stopForApp(s->appId);
            openfalcon::closeWebSocketsForApp(s->appId);
            openfalcon::MediaSessionManager::instance().clearSession(s->appId);
            openfalcon::vhalCleanupForSessionClosing(s->appId);
            cancelPendingIntentResultsForExitedApp(s->appId);
            openfalcon::IntentBroker::instance().onSessionDestroyed(s->appId);
            if (mLastNativePluginAppId == s->appId) {
                mLastNativePluginAppId.clear();
            }
            JQuick::notifyAppLifecycle(JQuick::LifecycleOnHide, s->appId);
            JQuick::notifyAppLifecycle(JQuick::LifecycleOnDestroy, s->appId);
        }
        terminateOrphanAppProcesses(s->workspaceDir);
        if (!s->appId.empty()) {
            openfalcon::forceReleasePluginMediaPipelinesForApp(s->appId);
        }
        (void)openfalcon::reapStrayInputGrabs("session_destroy");
        const bool usedExternalCMod = s->domBridge && s->domBridge->usedExternalCModule();
        if (s->domBridge) {
            s->domBridge->detachContext();
            s->domBridge.reset();
        }
#if !defined(OF_DISPLAY_SHM_PROXY)
        if (s->isStockSidecarProxy) {
            {
                std::lock_guard<std::mutex> lk(mControlMutex);
                if (mStockSidecar && mActiveSubEnginePid == mStockSidecar->pid()) {
                    mActiveSubEnginePid = 0;
                    mActiveSubEngineSockPath.clear();
                }
            }
            if (!skipRemoteClose && mStockSidecar && !s->appId.empty() && s->appId != mProfile.stockHomeAppId) {
                if (!(mSession && mSession->isStockSidecarProxy)) {
                    mLastBgStockCloseMs = monotonicNowMs();
                }
                mStockSidecar->sendCloseStockApp(s->appId, true);
            }
        }
        if (s->subEngine) {
            {
                std::lock_guard<std::mutex> lk(mControlMutex);
                if (mActiveSubEnginePid == s->subEngine->pid()) {
                    mActiveSubEnginePid = 0;
                    mActiveSubEngineSockPath.clear();
                }
            }
            s->subEngine->detachDomBeforeDestroy();
            s->subEngine->shutdown();
            s->subEngine.reset();
        }
#endif
        if (s->rtOpaque.mainLooper.get()) {
            s->rtOpaque.mainLooper->stop();
            s->rtOpaque.mainLooper->clearPendingTasks();
        }
        const bool hasExternalNativeRefs =
            s->hasNativeJsapi || (mProfile.quirks.useStockJsapiExport && usedExternalCMod);
        if (s->ctx) {
            openfalcon::cleanupPendingIntentPromisesForContext(s->ctx);
            openfalcon::cleanupServiceProxiesForContext(s->ctx);
            JQuick::pruneAriverContext(s->ctx);
            for (const std::string &sk : s->activeServices) {
                openfalcon::unregisterServiceKey(sk);
            }
            s->activeServices.clear();
            if (mCtx == s->ctx) mCtx = nullptr;
            if (hasExternalNativeRefs) {
                // Stock/native C++ singletons & worker threads (YWifiModule, YHttpManager,
                // YUserCenterManager, YLittlePManager) may retain raw (JSContext*, JSValue) pointers
                // briefly after close. Drop all heavy JS app/Vue/DOM globals and compact immediately,
                // then run a second delayed GC pass once in-flight worker tasks settle.
                JSValue g = JS_GetGlobalObject(s->ctx);
                for (const char *prop : {"$app", "$page", "$pages", "Vue", "$falcon",
                                         "__of_node_registry", "__of_vm_stack", "__of_global_styles",
                                         "__of_services", "__of_rt_state", "__of_cmod_cache", "__of_bridge",
                                         "document", "window"}) {
                    JS_SetPropertyStr(s->ctx, g, prop, JS_UNDEFINED);
                }
                JS_FreeValue(s->ctx, g);
                if (mRt == s->rt) mRt = nullptr;
                if (s->rt) JS_RunGC(s->rt);
                s->keepContextShell = true;
                s->shellCompacted = false;
                s->reapAttempts = 0;
                s->nextReapMs = monotonicNowMs() + 1500;
                mRetiredSessions.push_back(std::move(s));
                mWindow.trimImageCache();
                trimProcessHeap();
                return;
            }
            JS_FreeContext(s->ctx);
            s->ctx = nullptr;
        }

        if (s->rt) {
            if (mRt == s->rt) mRt = nullptr;
            JS_RunGC(s->rt);
            if (QJS_CanFreeRuntime(s->rt) != 0) {
                JS_FreeRuntime(s->rt);
                s->rt = nullptr;
            } else {
                // Detached native plugin worker threads still hold JSValue callbacks;
                // retire session until worker threads complete and release their refs.
                s->reapAttempts = 0;
                s->nextReapMs = monotonicNowMs() + 1500;
                mRetiredSessions.push_back(std::move(s));
            }
        }
        mWindow.trimImageCache();
        trimProcessHeap();
    }

    int64_t reapRetiredSessions(bool shuttingDown) {
        int64_t now = monotonicNowMs();
        int64_t nextWakeMs = -1;
        bool freedAny = false;
        for (auto it = mRetiredSessions.begin(); it != mRetiredSessions.end(); ) {
            JsSession *s = it->get();
            if (s->rtOpaque.mainLooper.get()) {
                s->rtOpaque.mainLooper->clearPendingTasks();
            }
            if (!s->rt) {
                it = mRetiredSessions.erase(it);
                continue;
            }
            if (s->keepContextShell) {
                if (shuttingDown) {
                    (void)it->release();
                    it = mRetiredSessions.erase(it);
                    continue;
                }
                if (!s->shellCompacted && now >= s->nextReapMs) {
                    JS_RunGC(s->rt);
                    s->shellCompacted = true;
                    s->reapAttempts = 99;
                    s->nextReapMs = INT64_MAX;
                    freedAny = true;
                }
                if (!s->shellCompacted) {
                    int64_t waitMs = std::max<int64_t>(50, s->nextReapMs - now);
                    if (nextWakeMs < 0 || waitMs < nextWakeMs) nextWakeMs = waitMs;
                }
                ++it;
                continue;
            }
            if (shuttingDown || (s->reapAttempts < 3 && now >= s->nextReapMs)) {
                JS_RunGC(s->rt);
                freedAny = true;
                if (QJS_CanFreeRuntime(s->rt) != 0) {
                    JS_FreeRuntime(s->rt);
                    s->rt = nullptr;
                    it = mRetiredSessions.erase(it);
                    continue;
                }
                if (shuttingDown) {
                    // Leave process exit to OS cleanup rather than tripping GC assert
                    (void)it->release();
                    it = mRetiredSessions.erase(it);
                    continue;
                }
                ++s->reapAttempts;
                if (s->reapAttempts < 3) {
                    s->nextReapMs = now + static_cast<int64_t>(s->reapAttempts) * 2000;
                }
            }
            if (s->reapAttempts < 3) {
                int64_t waitMs = std::max<int64_t>(50, s->nextReapMs - now);
                if (nextWakeMs < 0 || waitMs < nextWakeMs) nextWakeMs = waitMs;
            }
            ++it;
        }

        if (!shuttingDown) {
            const size_t maxCompactedShells =
                (openfalcon::runtimeDeviceTier(mProfile) == "lite" ||
                 mProfile.memory.maxIdleBackgroundApps <= 4) ? 2 : 8;
            size_t compactedCount = 0;
            for (const auto &rs : mRetiredSessions) {
                if (rs && rs->keepContextShell && rs->shellCompacted) {
                    ++compactedCount;
                }
            }
            for (auto it = mRetiredSessions.begin();
                 compactedCount > maxCompactedShells && it != mRetiredSessions.end(); ) {
                JsSession *s = it->get();
                if (!s || !s->keepContextShell || !s->shellCompacted) {
                    ++it;
                    continue;
                }
                --compactedCount;
                freedAny = true;
                if (s->ctx) {
                    JQuick::pruneAriverContext(s->ctx);
                    JS_FreeContext(s->ctx);
                    s->ctx = nullptr;
                }
                if (s->rt) {
                    JS_RunGC(s->rt);
                    if (QJS_CanFreeRuntime(s->rt) != 0) {
                        JS_FreeRuntime(s->rt);
                        s->rt = nullptr;
                        it = mRetiredSessions.erase(it);
                        continue;
                    }
                    // Native singleton still holds a live JSValue ref; context is freed, keep tiny rt shell
                    s->keepContextShell = false;
                    s->reapAttempts = 99;
                    s->nextReapMs = INT64_MAX;
                }
                ++it;
            }
            if (freedAny) {
                trimProcessHeap();
            }
        }
        return nextWakeMs;
    }

    static bool isSystemCoreHelperLib(const std::string &fn) {
        static const char *const kSkipPrefixes[] = {
            "libc.so", "libm.so", "libdl.so", "libpthread.so", "librt.so",
            "libstdc++.so", "libgcc_s.so", "libcurl.so", "libsqlite3.so", "libz.so"
        };
        for (const char *pfx : kSkipPrefixes) {
            if (fn.rfind(pfx, 0) == 0) return true;
        }
        return false;
    }

    bool loadAppNativeLibraries(const std::string &libsDir,
                                std::vector<std::string> *outLoaded = nullptr,
                                std::vector<std::string> *outFailed = nullptr,
                                std::vector<FailedPluginDiag> *outFailedDiags = nullptr) {
        std::vector<std::string> searchDirs;
#if defined(__aarch64__)
        {
            std::string platStem = mProfile.platformId;
            if (platStem.size() > 9 && platStem.compare(platStem.size() - 9, 9, "_platform") == 0) {
                platStem.erase(platStem.size() - 9);
            }
            if (!platStem.empty()) {
                searchDirs.push_back(libsDir + "/arm64-" + platStem);
            }
        }
        searchDirs.push_back(libsDir + "/arm64");
        searchDirs.push_back(libsDir + "/arm64-v8a");
        if (DIR *ld = opendir(libsDir.c_str())) {
            std::vector<std::string> extraArmDirs;
            struct dirent *ent;
            while ((ent = readdir(ld)) != nullptr) {
                std::string dn = ent->d_name;
                if (dn.rfind("arm64-", 0) == 0 && dn != "arm64-v8a") {
                    std::string full = libsDir + "/" + dn;
                    if (std::find(searchDirs.begin(), searchDirs.end(), full) == searchDirs.end()) {
                        extraArmDirs.push_back(full);
                    }
                }
            }
            closedir(ld);
            std::sort(extraArmDirs.begin(), extraArmDirs.end());
            searchDirs.insert(searchDirs.end(), extraArmDirs.begin(), extraArmDirs.end());
        }
#elif defined(__arm__)
        searchDirs.push_back(libsDir + "/armeabi-v7a");
        searchDirs.push_back(libsDir + "/arm");
        searchDirs.push_back(libsDir + "/armeabi");
#elif defined(__x86_64__)
        searchDirs.push_back(libsDir + "/x86_64");
#endif
        searchDirs.push_back(libsDir);

        std::set<std::string> seenBasenames;
        std::vector<std::string> helperLibs;
        std::vector<std::string> jsapiPlugins;

        for (const auto &dirPath : searchDirs) {
            DIR *d = opendir(dirPath.c_str());
            if (!d) continue;
            std::vector<std::string> dirEntries;
            struct dirent *ent;
            while ((ent = readdir(d)) != nullptr) {
                std::string fn = ent->d_name;
                if (fn.size() <= 3 || fn.find(".so") == std::string::npos) continue;
                dirEntries.push_back(fn);
            }
            closedir(d);
            std::sort(dirEntries.begin(), dirEntries.end());

            for (const auto &fn : dirEntries) {
                if (!seenBasenames.insert(fn).second) continue;
                std::string fullPath = dirPath + "/" + fn;
                if (fn.rfind("libjsapi_", 0) == 0) {
                    jsapiPlugins.push_back(fullPath);
                } else if (!isSystemCoreHelperLib(fn)) {
                    helperLibs.push_back(fullPath);
                }
            }
        }

        // Preload libcurl with RTLD_GLOBAL for plugins built without DT_NEEDED: libcurl.so.4
        // (avoid RTLD_GLOBAL on libsqlite3 so bundled app libsqlite3.so versions don't interpose).
        if (!jsapiPlugins.empty()) {
            static std::once_flag sSysDepsOnce;
            std::call_once(sSysDepsOnce, []() {
                dlopen("libcurl.so.4", RTLD_LAZY | RTLD_GLOBAL);
            });
        }

        // Load libjsapi_*.so plugins first so system libraries (libcurl.so.4, libsqlite3.so.0)
        // satisfy DT_NEEDED cleanly without RTLD_GLOBAL symbol interposition across apps.
        bool loadedAnyPlugin = false;
        std::vector<std::string> failedPlugins;
        std::unordered_map<std::string, std::string> lastErrors;
        auto baseOf = [](const std::string &p) -> std::string {
            size_t sl = p.rfind('/');
            return (sl == std::string::npos) ? p : p.substr(sl + 1);
        };
        for (const auto &pl : jsapiPlugins) {
            std::string err;
            if (JQuick::loadNativeJsapiPlugin(pl.c_str(), &err)) {
                openfalcon::installPluginMediaHooks(pl);
                loadedAnyPlugin = true;
                if (outLoaded) outLoaded->push_back(baseOf(pl));
            } else {
                lastErrors[pl] = err;
                failedPlugins.push_back(pl);
            }
        }

        std::vector<std::string> finalFailed = failedPlugins;
        if (!finalFailed.empty()) {
            const std::vector<std::string> extraDirs = resolveExtraLibsDirs();
            if (!extraDirs.empty() || ::access("/oem/YoudaoDictPen/output/libs", F_OK) == 0) {
                std::vector<std::string> retriedFailed;
                for (const auto &pl : finalFailed) {
                    FailedPluginDiag diag = inspectFailedPluginElf(pl, "", "");
                    for (const auto &dep : diag.dtNeeded) {
                        if (isSystemCoreHelperLib(dep) || dep.find('/') != std::string::npos) continue;
                        std::vector<std::string> depCandidates;
                        depCandidates.reserve(extraDirs.size() + 1);
                        for (const auto &d : extraDirs) {
                            depCandidates.push_back(d + "/" + dep);
                        }
                        depCandidates.push_back("/oem/YoudaoDictPen/output/libs/" + dep);
                        std::string candDep = findFirstExisting(depCandidates);
                        if (!candDep.empty()) {
                            (void)dlopen(candDep.c_str(), RTLD_LAZY | RTLD_LOCAL);
                        }
                    }
                    std::string err;
                    if (JQuick::loadNativeJsapiPlugin(pl.c_str(), &err)) {
                        openfalcon::installPluginMediaHooks(pl);
                        loadedAnyPlugin = true;
                        if (outLoaded) outLoaded->push_back(baseOf(pl));
                    } else {
                        lastErrors[pl] = err;
                        retriedFailed.push_back(pl);
                    }
                }
                finalFailed = std::move(retriedFailed);
            }
        }
        if (!finalFailed.empty() && !helperLibs.empty()) {
            std::vector<std::string> baseFailed = std::move(finalFailed);
            // Load bundled helper SONAMEs with RTLD_LOCAL first so DT_NEEDED resolves via SONAME
            // without exposing conflicting C++ template symbols (e.g. RapidJSON) into RTLD_GLOBAL.
            for (const auto &hl : helperLibs) {
                if (!dlopen(hl.c_str(), RTLD_LAZY | RTLD_LOCAL)) {
                    fprintf(stderr, "[OpenFalcon] Helper lib note (%s): %s\n", hl.c_str(), dlerror());
                }
            }
            std::vector<std::string> stillFailed;
            for (const auto &pl : baseFailed) {
                std::string err;
                if (JQuick::loadNativeJsapiPlugin(pl.c_str(), &err)) {
                    openfalcon::installPluginMediaHooks(pl);
                    loadedAnyPlugin = true;
                    if (outLoaded) outLoaded->push_back(baseOf(pl));
                } else {
                    lastErrors[pl] = err;
                    stillFailed.push_back(pl);
                }
            }
            finalFailed.clear();
            if (!stillFailed.empty()) {
                for (const auto &hl : helperLibs) {
                    (void)dlopen(hl.c_str(), RTLD_LAZY | RTLD_GLOBAL);
                }
                for (const auto &pl : stillFailed) {
                    std::string err;
                    if (JQuick::loadNativeJsapiPlugin(pl.c_str(), &err)) {
                        openfalcon::installPluginMediaHooks(pl);
                        loadedAnyPlugin = true;
                        if (outLoaded) outLoaded->push_back(baseOf(pl));
                    } else {
                        lastErrors[pl] = err;
                        finalFailed.push_back(pl);
                    }
                }
            }
        }
        if (outFailed) {
            for (const auto &pl : finalFailed) {
                outFailed->push_back(baseOf(pl));
            }
        }
        if (outFailedDiags) {
            for (const auto &pl : finalFailed) {
                outFailedDiags->push_back(
                    inspectFailedPluginElf(pl, lastErrors[pl], mProfile.shortModel));
            }
        }
        return loadedAnyPlugin;
    }

    void updateLastLaunchSnapshot() {
        LastLaunchSnapshot snap;
        if (mSession) {
            snap.appId = mSession->appId;
            snap.bootFailed = mSession->bootFailed;
            snap.guardReason = mSession->guardReason;
            snap.loadedPlugins = mSession->loadedPlugins;
            for (const auto &fd : mSession->failedPluginDiags) {
                snap.failedPluginReasons.push_back(fd.summary);
            }
        }
        std::lock_guard<std::mutex> lk(mControlMutex);
        mLastLaunchSnapshot = std::move(snap);
    }

    std::string buildBusyMainThreadJson(const std::string &uri) {
        CrashBreadcrumbs bc{};
        int64_t ageMs = -1;
        readMainBreadcrumbSnapshot(bc, ageMs);
        std::string activeApp;
        LastLaunchSnapshot snap;
        size_t pendingTasks = 0;
        uintptr_t mainTid = mMainThreadId;
        {
            std::unique_lock<std::mutex> lk(mControlMutex, std::try_to_lock);
            if (lk.owns_lock()) {
                activeApp = mCurrentAppIdCopy;
                snap = mLastLaunchSnapshot;
                pendingTasks = mPendingControlTasks.size();
            }
        }
        auto emitArr = [&](const std::vector<std::string> &v) {
            std::string s = "[";
            for (size_t i = 0; i < v.size(); ++i) {
                if (i > 0) s += ",";
                s += "\"" + jsonEscapeStr(v[i]) + "\"";
            }
            s += "]";
            return s;
        };
        std::string out = "{\"ret\":-1,\"code\":-1,\"message\":\"main thread busy\"";
        out += ",\"endpoint\":\"" + jsonEscapeStr(uri) +
               "\",\"activeApp\":\"" + jsonEscapeStr(activeApp) +
               "\",\"mainThreadTid\":" + std::to_string(static_cast<unsigned long long>(mainTid)) +
               ",\"pendingControlTasks\":" + std::to_string(pendingTasks) +
               ",\"breadcrumb\":{\"appId\":\"" + jsonEscapeStr(bc.appId) +
               "\",\"phase\":\"" + jsonEscapeStr(bc.phase) +
               "\",\"detail\":\"" + jsonEscapeStr(bc.detail) +
               "\",\"ageMs\":" + std::to_string(ageMs) + "}" +
               ",\"lastLaunch\":{\"appId\":\"" + jsonEscapeStr(snap.appId) +
               "\",\"bootFailed\":" + (snap.bootFailed ? "true" : "false") +
               ",\"guardReason\":\"" + jsonEscapeStr(snap.guardReason) +
               "\",\"loadedPlugins\":" + emitArr(snap.loadedPlugins) +
               ",\"failedPluginReasons\":" + emitArr(snap.failedPluginReasons) + "}}";
        return out;
    }

    std::string handleControlCommand(const std::string &method, const std::string &uri, const std::string &body) {
        if (uri == "/ping") {
            CrashBreadcrumbs bc{};
            int64_t ageMs = -1;
            readMainBreadcrumbSnapshot(bc, ageMs);
            std::string activeApp;
            LastLaunchSnapshot snap;
            size_t pendingTasks = 0;
            pid_t subPid = 0;
            {
                std::unique_lock<std::mutex> lk(mControlMutex, std::try_to_lock);
                if (lk.owns_lock()) {
                    activeApp = mCurrentAppIdCopy;
                    snap = mLastLaunchSnapshot;
                    pendingTasks = mPendingControlTasks.size();
                    subPid = mActiveSubEnginePid;
                }
            }
            return std::string("{\"ret\":0,\"code\":0,\"pong\":true,\"pid\":") +
                   std::to_string(static_cast<int>(getpid())) +
                   ",\"subEnginePid\":" + std::to_string(static_cast<int>(subPid)) +
                   ",\"activeApp\":\"" + jsonEscapeStr(activeApp) +
                   "\",\"pendingControlTasks\":" + std::to_string(pendingTasks) +
                   ",\"breadcrumb\":{\"appId\":\"" + jsonEscapeStr(bc.appId) +
                   "\",\"phase\":\"" + jsonEscapeStr(bc.phase) +
                   "\",\"detail\":\"" + jsonEscapeStr(bc.detail) +
                   "\",\"ageMs\":" + std::to_string(ageMs) + "}" +
                   ",\"lastLaunchApp\":\"" + jsonEscapeStr(snap.appId) +
                   "\",\"lastLaunchGuard\":\"" + jsonEscapeStr(snap.guardReason) + "\"}";
        }

        if (uri == "/dumpDom" || uri == "/compat" || uri == "/dumpVue" ||
            uri == "/eval" || uri == "/disasm" || uri == "/decompile" ||
            uri == "/trace" ||
            (uri == "/guardrail" && body.find("\"reload\"") == std::string::npos &&
             body.find("\"reap\"") == std::string::npos) ||
            uri == "/mod-diag" || uri == "/logs" || uri == "/net-diag") {
            std::string subSock;
            {
                std::lock_guard<std::mutex> lk(mControlMutex);
                subSock = mActiveSubEngineSockPath;
            }
            if (!subSock.empty()) {
                std::string fwdResp;
                if (forwardHttpUnixCommand(subSock, method, uri, body, fwdResp)) {
                    return fwdResp;
                }
                return "{\"ret\":-1,\"code\":-1,\"message\":\"sub-engine control socket unreachable\"}";
            }
        }

        std::string curApp;
        {
            std::lock_guard<std::mutex> lk(mControlMutex);
            curApp = mCurrentAppIdCopy;
        }
        setCrashBreadcrumb(curApp.c_str(), "ipc", uri.c_str());
        TempJsParser parser;
        if (!parser.ctx) {
            return "{\"ret\":-1,\"code\":-1,\"message\":\"parser init failed\"}";
        }

        auto parseField = [&](const char *k1, const char *k2 = nullptr) -> std::string {
            if (body.empty()) return {};
            JSValue b = JS_ParseJSON(parser.ctx, body.c_str(), body.size(), "<ipc>");
            std::string out;
            if (JS_IsObject(b)) {
                JSValue v = JS_GetPropertyStr(parser.ctx, b, k1);
                if (JS_IsUndefined(v) && k2) {
                    JS_FreeValue(parser.ctx, v);
                    v = JS_GetPropertyStr(parser.ctx, b, k2);
                }
                if (JS_IsString(v)) {
                    const char *s = JS_ToCString(parser.ctx, v);
                    if (s) { out = s; JS_FreeCString(parser.ctx, s); }
                }
                JS_FreeValue(parser.ctx, v);
            }
            JS_FreeValue(parser.ctx, b);
            return out;
        };

        auto parseNumField = [&](const char *k, double defVal = 0.0) -> double {
            if (body.empty()) return defVal;
            JSValue b = JS_ParseJSON(parser.ctx, body.c_str(), body.size(), "<ipc>");
            double out = defVal;
            if (JS_IsObject(b)) {
                JSValue v = JS_GetPropertyStr(parser.ctx, b, k);
                if (JS_IsNumber(v)) JS_ToFloat64(parser.ctx, &out, v);
                JS_FreeValue(parser.ctx, v);
            }
            JS_FreeValue(parser.ctx, b);
            return out;
        };

        if (uri == "/profile-diag" || uri == "/profileDiag") {
            return openfalcon::exportEffectiveProfileDiagJson(mProfile);
        }

        if (uri == "/touch") {
            std::string act = parseField("action");
            if (act == "down" || act == "move" || act == "up" || act == "cancel") {
                float x = static_cast<float>(parseNumField("x"));
                float y = static_cast<float>(parseNumField("y"));
                uint32_t slot = static_cast<uint32_t>(std::max(0, static_cast<int>(parseNumField("slot"))));
                openfalcon::TouchPhase ph = openfalcon::TouchPhase::Down;
                if (act == "move") ph = openfalcon::TouchPhase::Move;
                else if (act == "up") ph = openfalcon::TouchPhase::Up;
                else if (act == "cancel") ph = openfalcon::TouchPhase::Cancel;
                bool ran = runOnMainThreadTimed([&]() {
                    if (mBackend) mBackend->notifyUserActivity();
                    mWindow.injectLogicalTouch(ph, x, y, -1, slot);
                    drainJobs();
                    mWindow.markDirty();
                });
                return ran ? "{\"ret\":0,\"code\":0,\"success\":true}" : "{\"ret\":-1,\"code\":-1}";
            }
            if (act == "tap") {
                float x = static_cast<float>(parseNumField("x"));
                float y = static_cast<float>(parseNumField("y"));
                uint32_t slot = static_cast<uint32_t>(std::max(0, static_cast<int>(parseNumField("slot"))));
                bool ran = runOnMainThreadTimed([&]() {
                    if (mBackend) mBackend->notifyUserActivity();
                    mWindow.injectLogicalTouch(openfalcon::TouchPhase::Down, x, y, -1, slot);
                    mWindow.injectLogicalTouch(openfalcon::TouchPhase::Up, x, y, -1, slot);
                    drainJobs();
                    mWindow.markDirty();
                });
                return ran ? "{\"ret\":0,\"code\":0,\"success\":true}" : "{\"ret\":-1,\"code\":-1}";
            }
            if (act == "swipe") {
                float x1 = static_cast<float>(parseNumField("x1"));
                float y1 = static_cast<float>(parseNumField("y1"));
                float x2 = static_cast<float>(parseNumField("x2"));
                float y2 = static_cast<float>(parseNumField("y2"));
                int durMs = std::clamp(static_cast<int>(parseNumField("durationMs", 120.0)), 0, 2000);
                bool ran = runOnMainThreadTimed([&]() {
                    if (mBackend) mBackend->notifyUserActivity();
                    mWindow.injectLogicalTouch(openfalcon::TouchPhase::Down, x1, y1);
                    const int kSteps = 8;
                    const int stepUs = (durMs > 0) ? (durMs * 1000) / kSteps : 0;
                    for (int s = 1; s <= kSteps; ++s) {
                        if (stepUs > 0) usleep(static_cast<useconds_t>(stepUs));
                        float t = static_cast<float>(s) / static_cast<float>(kSteps);
                        mWindow.injectLogicalTouch(openfalcon::TouchPhase::Move,
                                                   x1 + (x2 - x1) * t, y1 + (y2 - y1) * t);
                    }
                    mWindow.injectLogicalTouch(openfalcon::TouchPhase::Up, x2, y2);
                    drainJobs();
                    mWindow.markDirty();
                });
                return ran ? "{\"ret\":0,\"code\":0,\"success\":true}" : "{\"ret\":-1,\"code\":-1}";
            }
        }

        if (uri == "/install") {
            std::string amrPath = parseField("path", "file");
            std::string appId, err;
            if (amrPath.empty() || !mPkgMgr.installAmr(parser.ctx, amrPath, appId, err)) {
                return "{\"ret\":-1,\"code\":-1,\"success\":false,\"message\":\"" + jsonEscapeStr(err) + "\"}";
            }
            (void)runOnMainThreadTimed([&]() {
                if (isUserKeepAlivePinned(appId)) {
                    std::string dummyErr;
                    (void)setUserKeepAlivePinned(appId, false, dummyErr);
                }
                syncPackagesAndNotifyHome();
            });
            mWindow.markDirty();
            wakeMainLooper();
            return "{\"ret\":0,\"code\":0,\"success\":true,\"status\":\"ok\",\"appID\":\"" +
                   jsonEscapeStr(appId) + "\",\"appid\":\"" + jsonEscapeStr(appId) + "\"}";
        }

        if (uri == "/uninstall") {
            std::string appId = parseField("appID", "appid");
            std::string err;
            int stockCode = 0;
            if (appId.empty()) {
                return "{\"ret\":-1,\"code\":-1,\"success\":false,\"message\":\"missing appID\"}";
            }
            if (!mPkgMgr.canUninstallApp(parser.ctx, appId, &err, &stockCode)) {
                const int errCode = (stockCode != 0) ? stockCode : -1;
                return "{\"ret\":-1,\"code\":" + std::to_string(errCode) +
                       ",\"success\":false,\"message\":\"" + jsonEscapeStr(err) + "\"}";
            }
            (void)runOnMainThreadTimed([&]() {
                if (mBackend) mBackend->stopAudioForApp(appId);
                stopAppById(appId);
            });
            if (!mPkgMgr.uninstallApp(parser.ctx, appId, err, &stockCode)) {
                const int errCode = (stockCode != 0) ? stockCode : -1;
                return "{\"ret\":-1,\"code\":" + std::to_string(errCode) +
                       ",\"success\":false,\"message\":\"" + jsonEscapeStr(err) + "\"}";
            }
            (void)runOnMainThreadTimed([&]() {
                if (isUserKeepAlivePinned(appId)) {
                    std::string dummyErr;
                    (void)setUserKeepAlivePinned(appId, false, dummyErr);
                }
                syncPackagesAndNotifyHome();
            });
            mWindow.markDirty();
            wakeMainLooper();
            return "{\"ret\":0,\"code\":0,\"success\":true,\"status\":\"ok\"}";
        }

        if (uri == "/start") {
            std::string appId = parseField("appID", "appid");
            std::string page = parseField("page");
            if (page.rfind("--", 0) == 0) page.erase(0, 2);
            if (appId.empty()) {
                return "{\"ret\":-1,\"code\":-1,\"message\":\"missing appID\"}";
            }
            const std::string resolvedPage = page.empty() ? std::string("index") : page;
            if (!mIsSubEngine) {
                bool exists = true;
                const bool checked = runOnMainThreadTimed([&]() {
                    exists = canResolveLaunchTarget(appId, resolvedPage);
                });
                if (checked && !exists) {
                    fprintf(stderr, "[OpenFalcon/IPC] Rejecting /start for missing app '%s'\n", appId.c_str());
                    return "{\"ret\":-1,\"code\":404,\"success\":false,\"message\":\"app not found: " +
                           jsonEscapeStr(appId) + "\"}";
                }
            }
            {
                std::lock_guard<std::mutex> lk(mControlMutex);
                mPendingLaunchApp = appId;
                mPendingLaunchPage = resolvedPage;
                mWakeScreenOnLaunch = true;
                mPendingForceCloseCurrent = false;
            }
            wakeMainLooper();
            return "{\"ret\":0,\"code\":0,\"success\":true,\"status\":\"ok\",\"appID\":\"" + jsonEscapeStr(appId) + "\"}";
        }

        if (uri == "/stop") {
            std::string targetApp = parseField("appID", "appid");
            bool killFlag = jsonExtractFieldBool(body, "kill", false) || jsonExtractFieldBool(body, "force", false);
            if (!targetApp.empty() && killFlag) {
                (void)runOnMainThreadTimed([&]() { stopAppById(targetApp); });
                return "{\"ret\":0,\"code\":0,\"success\":true,\"status\":\"ok\"}";
            }
            {
                std::lock_guard<std::mutex> lk(mControlMutex);
                mPendingLaunchApp = mHomeAppId;
                mPendingLaunchPage = "index";
                mPendingForceCloseCurrent = killFlag;
            }
            wakeMainLooper();
            return "{\"ret\":0,\"code\":0,\"success\":true,\"status\":\"ok\"}";
        }

        if (uri == "/list") {
            auto apps = mPkgMgr.listInstalledApps(parser.ctx, true);
            std::string out = "{\"ret\":0,\"code\":0,\"packages\":[";
            for (size_t i = 0; i < apps.size(); ++i) {
                if (i > 0) out += ",";
                out += "{\"appid\":\"" + jsonEscapeStr(apps[i].appid) +
                       "\",\"appName\":\"" + jsonEscapeStr(apps[i].appName) +
                       "\",\"version\":\"" + jsonEscapeStr(apps[i].version) +
                       "\",\"showOnDesktop\":" + (apps[i].showOnDesktop ? "true" : "false") + "}";
            }
            out += "]}";
            return out;
        }

        if (uri == "/running") {
            std::string resp;
            bool ran = runOnMainThreadTimed([&]() {
                struct Entry {
                    std::string appid;
                    std::string appName;
                    bool foreground;
                    bool playingAudio;
                };
                std::vector<Entry> items;
                auto addApp = [&](const std::string &id, bool fg) {
                    if (id.empty() || id == mHomeAppId) return;
                    Entry e;
                    e.appid = id;
                    e.foreground = fg;
                    e.playingAudio = isAppPlayingAudio(id);
                    openfalcon::MiniAppInfo info;
                    if (mPkgMgr.findApp(parser.ctx, id, info) && !info.appName.empty()) {
                        e.appName = info.appName;
                    } else {
                        e.appName = id;
                    }
                    items.push_back(std::move(e));
                };
                if (mSession) {
                    addApp(mSession->appId, true);
                }
                for (auto it = mBackgroundSessions.rbegin(); it != mBackgroundSessions.rend(); ++it) {
                    const auto &bg = *it;
                    if (!bg || isProtectedResidentApp(bg->appId)) continue;
                    if (!bg->domBridge || !bg->domBridge->activeRoot()) continue;
                    addApp(bg->appId, false);
                }
                size_t bgCount = 0;
                for (const auto &bg : mBackgroundSessions) {
                    if (bg && !isProtectedResidentApp(bg->appId) &&
                        bg->domBridge && bg->domBridge->activeRoot()) {
                        ++bgCount;
                    }
                }
                pid_t fgSubPid = 0;
#if !defined(OF_DISPLAY_SHM_PROXY)
                if (mSession && mSession->subEngine) fgSubPid = mSession->subEngine->pid();
#endif
                std::string out = "{\"ret\":0,\"code\":0,\"activeApp\":\"" + jsonEscapeStr(mCurrentAppId) +
                                  "\",\"subEnginePid\":" + std::to_string(static_cast<int>(fgSubPid)) +
                                  ",\"backgroundCount\":" + std::to_string(bgCount) + ",\"apps\":[";
                for (size_t i = 0; i < items.size(); ++i) {
                    if (i > 0) out += ",";
                    out += "{\"appid\":\"" + jsonEscapeStr(items[i].appid) +
                           "\",\"appName\":\"" + jsonEscapeStr(items[i].appName) +
                           "\",\"foreground\":" + (items[i].foreground ? "true" : "false") +
                           ",\"playingAudio\":" + (items[i].playingAudio ? "true" : "false") + "}";
                }
                out += "]}";
                resp = std::move(out);
            });
            if (!ran) return buildBusyMainThreadJson(uri);
            return resp;
        }

        if (uri == "/capture") {
            std::string outPath = parseField("path");
            bool rawFb = jsonExtractFieldBool(body, "rawFb", false);
            if (outPath.empty()) {
                const std::string &tmpDir = mProfile.storage.tempDir.empty()
                                                ? std::string("/tmp")
                                                : mProfile.storage.tempDir;
                outPath = tmpDir + "/miniapp_capture.png";
            }
            bool ok = false;
            bool ran = runOnMainThreadTimed([&]() {
                if (rawFb) {
                    openfalcon::DomBridge *fgDom = activeDom();
                    if (fgDom) fgDom->ensureLayout();
                    ok = mWindow.captureRawFramebufferPng(outPath, fgDom ? fgDom->activeRoot() : nullptr);
                } else {
                    ok = renderOrCaptureScene(&outPath);
                }
            });
            if (!ran) return buildBusyMainThreadJson(uri);
            if (!ok) return "{\"ret\":-1,\"code\":-1,\"message\":\"capture failed\"}";
            return "{\"ret\":0,\"code\":0,\"success\":true,\"rawFb\":" +
                   std::string(rawFb ? "true" : "false") +
                   ",\"path\":\"" + jsonEscapeStr(outPath) + "\"}";
        }

        if (uri == "/memoryUsage") {
            std::string resp;
            bool ran = runOnMainThreadTimed([&]() {
                JSMemoryUsage mu{};
                if (mRt) JS_ComputeMemoryUsage(mRt, &mu);
                int64_t totalJsMalloc = mu.malloc_size;
                int64_t totalJsUsed = mu.memory_used_size;
                for (const auto &bg : mBackgroundSessions) {
                    if (bg && bg->rt) {
                        JSMemoryUsage bmu{};
                        JS_ComputeMemoryUsage(bg->rt, &bmu);
                        totalJsMalloc += bmu.malloc_size;
                        totalJsUsed += bmu.memory_used_size;
                    }
                }
                for (const auto &rs : mRetiredSessions) {
                    if (rs && rs->rt) {
                        JSMemoryUsage rmu{};
                        JS_ComputeMemoryUsage(rs->rt, &rmu);
                        totalJsMalloc += rmu.malloc_size;
                        totalJsUsed += rmu.memory_used_size;
                    }
                }
                long rssPages = 0;
                FILE *fp = fopen("/proc/self/statm", "r");
                if (fp) {
                    long totalPages = 0;
                    (void)fscanf(fp, "%ld %ld", &totalPages, &rssPages);
                    fclose(fp);
                }
                long rssKb = rssPages * (sysconf(_SC_PAGESIZE) / 1024);
                long rssAnonKb = 0, rssFileKb = 0, rssShmemKb = 0;
                if (std::ifstream sifs("/proc/self/status"); sifs.is_open()) {
                    std::string line;
                    while (std::getline(sifs, line)) {
                        if (line.rfind("RssAnon:", 0) == 0) rssAnonKb = std::atol(line.c_str() + 8);
                        else if (line.rfind("RssFile:", 0) == 0) rssFileKb = std::atol(line.c_str() + 8);
                        else if (line.rfind("RssShmem:", 0) == 0) rssShmemKb = std::atol(line.c_str() + 9);
                    }
                }
                openfalcon::PenGripHand grip = mWindow.gripHand();
                std::string audioApp;
                bool audioPlaying = false;
                openfalcon::BackendAudioStatus audioSt = mBackend ? mBackend->queryAudioStatus() : openfalcon::BackendAudioStatus{};
                if (audioSt.playing) {
                    audioPlaying = true;
                    audioApp = audioSt.appId;
                } else if (!mLastNativePluginAppId.empty() && isAppPlayingAudio(mLastNativePluginAppId)) {
                    audioPlaying = true;
                    audioApp = mLastNativePluginAppId;
                }
                size_t domNodes = (mSession && mSession->domBridge) ? mSession->domBridge->nodeCount() : 0;
                char buf[1536];
                snprintf(buf, sizeof(buf),
                         "{\"ret\":0,\"code\":0,\"activeApp\":\"%s\",\"backgroundSessionCount\":%zu,"
                         "\"retiredSessionCount\":%zu,\"audioPlaying\":%s,\"audioApp\":\"%s\","
                         "\"rssKB\":%ld,\"rssAnonKB\":%ld,\"rssFileKB\":%ld,\"rssShmemKB\":%ld,"
                         "\"jsMallocSize\":%lld,\"jsMemoryUsedSize\":%lld,"
                         "\"totalJsMallocSize\":%lld,\"totalJsMemoryUsedSize\":%lld,"
                         "\"domNodeCount\":%zu,\"imageCacheCount\":%zu,\"imageCacheBytes\":%zu,"
                         "\"scaledSpriteCount\":%zu,\"scaledSpriteBytes\":%zu,\"gpuAccelerated\":%s,"
                         "\"renderer\":\"%s\",\"glTextureCacheCount\":%zu,\"lastFrameUs\":%lld,"
                         "\"gripHand\":\"%s\",\"screenRotation\":%d,\"ocrStitchDirection\":\"%s\"}",
                         jsonEscapeStr(mCurrentAppId).c_str(),
                         mBackgroundSessions.size(),
                         mRetiredSessions.size(),
                         audioPlaying ? "true" : "false",
                         jsonEscapeStr(audioApp).c_str(),
                         rssKb, rssAnonKb, rssFileKb, rssShmemKb,
                         static_cast<long long>(mu.malloc_size),
                         static_cast<long long>(mu.memory_used_size),
                         static_cast<long long>(totalJsMalloc),
                         static_cast<long long>(totalJsUsed),
                         domNodes,
                         mWindow.imageCacheCount(),
                         mWindow.imageCacheBytes(),
                         mWindow.scaledSpriteCount(),
                         mWindow.scaledSpriteBytes(),
                         mWindow.isGpuAccelerated() ? "true" : "false",
                         jsonEscapeStr(mWindow.rendererName()).c_str(),
                         mWindow.glTextureCacheCount(),
                         static_cast<long long>(mWindow.lastFrameUs()),
                         openfalcon::gripHandToString(grip),
                         mWindow.screenRotationDeg(),
                         openfalcon::ocrStitchDirectionToString(grip));
                resp = buf;
            });
            if (!ran) return buildBusyMainThreadJson(uri);
            return resp;
        }

        if (uri == "/grip") {
            std::string requested = parseField("gripHand", "hand");
            if (requested.empty()) requested = parseField("mode");
            std::string resp;
            bool ran = runOnMainThreadTimed([&]() {
                const auto &prof = openfalcon::activeDeviceProfile();
                openfalcon::PenGripHand grip = mWindow.gripHand();
                if (!requested.empty()) {
                    grip = prof.supportsLeftHandMode
                               ? openfalcon::parseGripHand(requested, grip)
                               : openfalcon::PenGripHand::Right;
                    openfalcon::DeviceHalHub::instance().setGripHand(grip);
                    mWindow.setGripHand(grip);
                    openfalcon::setActiveWindowRotated180(mWindow.isRotated180());
                    mWindow.markDirty();
                }
                char buf[320];
                snprintf(buf, sizeof(buf),
                         "{\"ret\":0,\"code\":0,\"success\":true,\"gripHand\":\"%s\","
                         "\"screenRotation\":%d,\"supportsLeftHandMode\":%s,\"ocrStitchDirection\":\"%s\"}",
                         openfalcon::gripHandToString(grip),
                         mWindow.screenRotationDeg(),
                         prof.supportsLeftHandMode ? "true" : "false",
                         openfalcon::ocrStitchDirectionToString(grip));
                resp = buf;
            });
            if (!ran) return buildBusyMainThreadJson(uri);
            return resp;
        }

        if (uri == "/touchMode" || uri == "/touch-mode") {
            std::string requested = parseField("mode", "touchMode");
            std::string resp;
            bool ran = runOnMainThreadTimed([&]() {
                if (!requested.empty()) {
                    setTouchModeOnMain(requested);
                }
                char buf[256];
                snprintf(buf, sizeof(buf),
                         "{\"ret\":0,\"code\":0,\"success\":true,\"touchMode\":\"%s\",\"effectiveTouchProfile\":\"%s\"}",
                         openfalcon::touchModePrefToString(mTouchModePref),
                         openfalcon::touchProfileKindToString(resolveEffectiveTouchProfile()));
                resp = buf;
            });
            if (!ran) return buildBusyMainThreadJson(uri);
            return resp;
        }

        if (uri == "/trimImageCache") {
            bool ran = runOnMainThreadTimed([&]() {
                mWindow.trimImageCache();
                runGcAcrossAllSessions();
                (void)reapRetiredSessions(false);
                trimProcessHeap();
                mWindow.markDirty();
            });
            if (!ran) return buildBusyMainThreadJson(uri);
            return "{\"ret\":0,\"code\":0,\"success\":true}";
        }

        if (uri == "/dumpDom") {
            std::string resp;
            bool ran = runOnMainThreadTimed([&]() {
                resp = serializeDomTreeJson(activeDom(), mCurrentAppId, true);
            });
            if (!ran) return buildBusyMainThreadJson(uri);
            return resp;
        }

        if (uri == "/compat") {
            std::string act = parseField("action");
            std::string modeStr = parseField("mode");
            std::string filterApp = parseField("appID", "appid");
            if (act == "clear") {
                openfalcon::clearCompatIssues();
            }
            if (!modeStr.empty()) {
                openfalcon::setCompatAuditMode(openfalcon::parseCompatAuditModeStr(modeStr));
            } else if (act == "on" || act == "warn") {
                openfalcon::setCompatAuditMode(openfalcon::CompatAuditMode::Warn);
            } else if (act == "mock") {
                openfalcon::setCompatAuditMode(openfalcon::CompatAuditMode::Mock);
            } else if (act == "off") {
                openfalcon::setCompatAuditMode(openfalcon::CompatAuditMode::Off);
            }
            return openfalcon::exportCompatReportJson(filterApp);
        }

        auto resolveInspectDom = [&](const std::string &reqAppId) -> openfalcon::DomBridge * {
            if (!reqAppId.empty()) {
                if (mSession && mSession->appId == reqAppId && mSession->domBridge) {
                    return mSession->domBridge.get();
                }
                for (const auto &bg : mBackgroundSessions) {
                    if (bg && bg->appId == reqAppId && bg->domBridge) {
                        return bg->domBridge.get();
                    }
                }
                return nullptr;
            }
            return activeDom();
        };

        if (uri == "/dumpVue") {
            std::string targetApp = parseField("appID", "appid");
            int maxDepth = std::clamp(static_cast<int>(parseNumField("maxDepth", 12.0)), 1, 32);
            std::string resp;
            bool ran = runOnMainThreadTimed([&]() {
                openfalcon::DomBridge *dom = resolveInspectDom(targetApp);
                JSContext *ctx = dom ? dom->context() : nullptr;
                if (!ctx) {
                    resp = "{\"ret\":-1,\"code\":-1,\"message\":\"no active JSContext\"}";
                    return;
                }
                JSValue global = JS_GetGlobalObject(ctx);
                JSValue fn = JS_GetPropertyStr(ctx, global, "__of_dump_vue_tree");
                if (JS_IsFunction(ctx, fn)) {
                    JSValue arg = JS_NewInt32(ctx, maxDepth);
                    JSValue r = JS_Call(ctx, fn, global, 1, &arg);
                    JS_FreeValue(ctx, arg);
                    if (JS_IsException(r)) {
                        JSValue exc = JS_GetException(ctx);
                        const char *es = JS_ToCString(ctx, exc);
                        resp = "{\"ret\":-1,\"code\":-1,\"message\":\"" + jsonEscapeStr(es ? es : "dumpVue error") + "\"}";
                        if (es) JS_FreeCString(ctx, es);
                        JS_FreeValue(ctx, exc);
                    } else {
                        const char *s = JS_ToCString(ctx, r);
                        resp = s ? s : "{\"ret\":-1,\"code\":-1,\"message\":\"empty dumpVue\"}";
                        if (s) JS_FreeCString(ctx, s);
                    }
                    JS_FreeValue(ctx, r);
                } else {
                    resp = "{\"ret\":-1,\"code\":-1,\"message\":\"__of_dump_vue_tree unavailable\"}";
                }
                JS_FreeValue(ctx, fn);
                JS_FreeValue(ctx, global);
            });
            if (!ran) return buildBusyMainThreadJson(uri);
            return resp;
        }

        if (uri == "/eval" || uri == "/disasm" || uri == "/decompile") {
            const bool isDisasm = (uri == "/disasm");
            const bool isDecompile = (uri == "/decompile");
            std::string expr = parseField("expr", "code");
            std::string targetApp = parseField("appID", "appid");
            std::string filterStr = parseField("filter");
            bool recursive = jsonExtractFieldBool(body, "recursive", false);
            if (expr.empty()) {
                return "{\"ret\":-1,\"code\":-1,\"message\":\"missing expr\"}";
            }
            std::string resp;
            bool ran = runOnMainThreadTimed([&]() {
                openfalcon::DomBridge *dom = resolveInspectDom(targetApp);
                JSContext *ctx = dom ? dom->context() : nullptr;
                if (!ctx) {
                    resp = "{\"ret\":-1,\"code\":-1,\"message\":\"no active JSContext\"}";
                    return;
                }
                JSValue val = JS_Eval(ctx, expr.c_str(), expr.size(), "<cli_eval>", JS_EVAL_TYPE_GLOBAL);
                drainJobs();
                if (dom) dom->markWindowDirty();
                if (JS_IsException(val)) {
                    JSValue exc = JS_GetException(ctx);
                    const char *es = JS_ToCString(ctx, exc);
                    std::string stackStr;
                    if (JS_IsObject(exc)) {
                        JSValue st = JS_GetPropertyStr(ctx, exc, "stack");
                        const char *ss = JS_IsUndefined(st) ? nullptr : JS_ToCString(ctx, st);
                        if (ss) {
                            stackStr = ss;
                            JS_FreeCString(ctx, ss);
                        }
                        JS_FreeValue(ctx, st);
                    }
                    resp = "{\"ret\":-1,\"code\":-1,\"error\":\"" +
                           jsonEscapeStr(es ? es : "EvalError") + "\",\"stack\":\"" +
                           jsonEscapeStr(stackStr) + "\"}";
                    if (es) JS_FreeCString(ctx, es);
                    JS_FreeValue(ctx, exc);
                    return;
                }
                if (isDisasm || isDecompile) {
                    JSValue bcStr = isDecompile
                        ? JS_DecompileFunctionBytecodeToString(
                              ctx, val, recursive ? 1 : 0,
                              filterStr.empty() ? nullptr : filterStr.c_str())
                        : JS_DumpFunctionBytecodeToString(ctx, val, recursive ? 1 : 0);
                    const char *bs = JS_ToCString(ctx, bcStr);
                    resp = "{\"ret\":0,\"code\":0,\"app\":\"" + jsonEscapeStr(dom->appId()) +
                           "\",\"expr\":\"" + jsonEscapeStr(expr) +
                           (isDecompile ? "\",\"source\":\"" : "\",\"bytecode\":\"") +
                           jsonEscapeStr(bs ? bs : "") + "\"}";
                    if (bs) JS_FreeCString(ctx, bs);
                    JS_FreeValue(ctx, bcStr);
                    JS_FreeValue(ctx, val);
                    return;
                }
                std::string resultField = "null";
                if (JS_IsUndefined(val)) {
                    resultField = "\"[undefined]\"";
                } else if (JS_IsFunction(ctx, val)) {
                    const char *fs = JS_ToCString(ctx, val);
                    resultField = "\"" + jsonEscapeStr(fs ? fs : "[Function]") + "\"";
                    if (fs) JS_FreeCString(ctx, fs);
                } else {
                    JSValue jstr = JS_JSONStringify(ctx, val, JS_UNDEFINED, JS_UNDEFINED);
                    if (!JS_IsException(jstr) && JS_IsString(jstr)) {
                        const char *js = JS_ToCString(ctx, jstr);
                        if (js) {
                            resultField = js;
                            JS_FreeCString(ctx, js);
                        }
                    } else {
                        if (JS_IsException(jstr)) JS_FreeValue(ctx, JS_GetException(ctx));
                        const char * fb = JS_ToCString(ctx, val);
                        resultField = "\"" + jsonEscapeStr(fb ? fb : "") + "\"";
                        if (fb) JS_FreeCString(ctx, fb);
                    }
                    JS_FreeValue(ctx, jstr);
                }
                resp = "{\"ret\":0,\"code\":0,\"app\":\"" + jsonEscapeStr(dom->appId()) +
                       "\",\"result\":" + resultField + "}";
                JS_FreeValue(ctx, val);
            });
            if (!ran) return buildBusyMainThreadJson(uri);
            return resp;
        }

        if (uri == "/trace") {
            std::string act = parseField("action");
            std::string path = parseField("path", "file");
            bool clearCmod = false;
            if (act == "record") {
                if (path.empty()) {
                    const std::string &tmpDir = mProfile.storage.tempDir.empty()
                                                    ? std::string("/tmp")
                                                    : mProfile.storage.tempDir;
                    path = tmpDir + "/openfalcon_jsapi_trace.jsonl";
                }
                if (!JQuick::startJsapiRecord(path)) {
                    return "{\"ret\":-1,\"code\":-1,\"message\":\"failed to open trace file\"}";
                }
                openfalcon::setCModuleTraceEnabled(true);
            } else if (act == "replay") {
                std::string err;
                if (path.empty() || !JQuick::startJsapiReplay(parser.ctx, path, err)) {
                    return "{\"ret\":-1,\"code\":-1,\"message\":\"" +
                           jsonEscapeStr(err.empty() ? "missing replay path" : err) + "\"}";
                }
            } else if (act == "off" || act == "stop") {
                JQuick::stopJsapiTrace();
                openfalcon::setCModuleTraceEnabled(false);
            } else if (act == "cmod-on" || act == "cmodOn") {
                openfalcon::setCModuleTraceEnabled(true);
            } else if (act == "cmod-off" || act == "cmodOff") {
                openfalcon::setCModuleTraceEnabled(false);
            } else if (act == "cmod-clear" || act == "cmodClear") {
                clearCmod = true;
            }
            std::string baseJson = JQuick::exportJsapiTraceStatusJson();
            if (!baseJson.empty() && baseJson.back() == '}') {
                baseJson.pop_back();
                baseJson += ",\"cmodTrace\":" + openfalcon::exportCModuleTraceJson(50, clearCmod) + "}";
            }
            return baseJson;
        }

        if (uri == "/guardrail") {
            std::string act = parseField("action");
            std::string changedAppId = parseField("appId");
            int tail = std::clamp(static_cast<int>(parseNumField("tail", 50.0)), 1, 256);
            int reaped = 0;
            if (act == "enforce" || act == "warn" || act == "off") {
                openfalcon::setGuardrailMode(openfalcon::parseGuardrailModeStr(act));
            } else if (act == "reload") {
                (void)openfalcon::reloadRuntimeGuardrailPolicyFromDisk(true);
                postMainCallback([this, changedAppId]() {
                    openfalcon::setActiveGuardrailAppContext(
                        mCurrentAppId,
                        openfalcon::resolveEffectiveGuardrailMode(mCurrentAppId),
                        openfalcon::getRuntimeGuardrailPolicy().categoryFlags);
#if !defined(OF_DISPLAY_SHM_PROXY)
                    syncGuardrailPolicyToSidecar();
                    if (!changedAppId.empty()) {
                        openfalcon::MiniAppInfo info;
                        if (findAppFast(changedAppId, info) && !info.pkgDir.empty()) {
                            auto ofm = openfalcon::parseAppOpenFalconManifest(info.pkgDir);
                            const bool wantStock = shouldRouteAppToStockSidecar(changedAppId, info.pkgDir, ofm);
                            if (JsSession *live = findLiveSession(changedAppId)) {
                                if (live->isStockSidecarProxy != wantStock) {
                                    if (live->isStockSidecarProxy && mStockSidecar) {
                                        if (!(mSession && mSession->isStockSidecarProxy)) {
                                            mLastBgStockCloseMs = monotonicNowMs();
                                        }
                                        mStockSidecar->sendCloseStockApp(changedAppId, true);
                                    }
                                    stopAppById(changedAppId);
                                }
                            } else if (!wantStock && mStockSidecar) {
                                if (!(mSession && mSession->isStockSidecarProxy)) {
                                    mLastBgStockCloseMs = monotonicNowMs();
                                }
                                mStockSidecar->sendCloseStockApp(changedAppId, true);
                            }
                        }
                    }
#else
                    (void)changedAppId;
#endif
                });
            } else if (act == "reap") {
                reaped = openfalcon::reapStrayInputGrabs("hub_ipc");
            }
            std::string diagJson = openfalcon::exportGuardrailDiagJson(static_cast<size_t>(tail), act == "clear");
            if (act == "reap" && !diagJson.empty() && diagJson.back() == '}') {
                diagJson.pop_back();
                diagJson += ",\"reaped\":" + std::to_string(reaped) + "}";
            }
            return diagJson;
        }

        if (uri == "/displayDiag") {
            std::string resp;
            bool ran = runOnMainThreadTimed([&]() {
                resp = "{\"ret\":0,\"code\":0,\"display\":" + mWindow.exportDisplayDiagJson() + "}";
            });
            if (!ran) return buildBusyMainThreadJson(uri);
            return resp;
        }

        if (uri == "/touchDiag") {
            std::string act = parseField("action");
            std::string resp;
            bool ran = runOnMainThreadTimed([&]() {
                if (act == "on") {
                    mWindow.setTouchDiagOverlay(true);
                    mWindow.markDirty();
                } else if (act == "off") {
                    mWindow.setTouchDiagOverlay(false);
                    mWindow.markDirty();
                } else if (act == "clear") {
                    mWindow.clearTouchDiag();
                    mWindow.markDirty();
                }
                resp = "{\"ret\":0,\"code\":0,\"overlay\":" +
                       std::string(mWindow.touchDiagOverlay() ? "true" : "false") +
                       ",\"touch\":" + mWindow.exportTouchDiagJson() + "}";
            });
            if (!ran) return buildBusyMainThreadJson(uri);
            return resp;
        }

        if (uri == "/services") {
            std::string resp;
            bool ran = runOnMainThreadTimed([&]() {
                int64_t nowMs = monotonicNowMs();
                std::string out = "{\"ret\":0,\"code\":0,\"pendingCommands\":" +
                                  std::to_string(openfalcon::countPendingServiceCommands());
                {
                    std::lock_guard<std::mutex> lk(mControlMutex);
                    out += ",\"pendingHostJsMsgs\":" + std::to_string(mPendingHostJsMsgs.size());
                }
                out += ",\"sessions\":[";
                bool firstSess = true;
                auto emitSess = [&](const JsSession *s, bool isFg) {
                    if (!s) return;
                    const bool hasMounted = s->domBridge && s->domBridge->activeRoot() != nullptr;
                    const bool protRes = isProtectedResidentApp(s->appId);
                    const bool protSvc = isProtectedServiceSession(s);
                    if (!isFg && !s->hasActiveServices && s->activeServices.empty() && !protRes) return;
                    if (!firstSess) out += ",";
                    firstSess = false;
                    int64_t idleAge = std::max<int64_t>(0, nowMs - s->lastActiveMs);
                    bool reapable = !isFg && isIdleHeadlessServiceReapable(s);
                    int64_t reapIn = reapable ? std::max<int64_t>(0, 15000 - idleAge) : -1;
                    out += "{\"appId\":\"" + jsonEscapeStr(s->appId) +
                           "\",\"foreground\":" + (isFg ? "true" : "false") +
                           ",\"hasMountedUi\":" + (hasMounted ? "true" : "false") +
                           ",\"protectedResident\":" + (protRes ? "true" : "false") +
                           ",\"protectedService\":" + (protSvc ? "true" : "false") +
                           ",\"idleAgeMs\":" + std::to_string(idleAge) +
                           ",\"reapable\":" + (reapable ? "true" : "false") +
                           ",\"reapInMs\":" + std::to_string(reapIn) +
                           ",\"deferredMessages\":" + std::to_string(openfalcon::countDeferredServiceMessages(s->ctx)) +
                           ",\"services\":[";
                    bool firstSvc = true;
                    for (const std::string &sk : s->activeServices) {
                        if (!firstSvc) out += ",";
                        firstSvc = false;
                        out += "{\"key\":\"" + jsonEscapeStr(sk) +
                               "\",\"persistent\":" + (openfalcon::isServicePersistent(sk) ? "true" : "false") +
                               ",\"bootService\":" + (mNormalizedBootServices.count(sk) ? "true" : "false") +
                               ",\"connections\":" + std::to_string(openfalcon::countServiceConnections(sk)) + "}";
                    }
                    out += "]}";
                };
                emitSess(mSession.get(), true);
                for (const auto &bg : mBackgroundSessions) {
                    emitSess(bg.get(), false);
                }
                out += "],\"ariver\":" + JQuick::exportAriverDiagJson() + "}";
                resp = std::move(out);
            });
            if (!ran) return buildBusyMainThreadJson(uri);
            return resp;
        }

        if (uri == "/logs") {
            std::string act = parseField("action");
            int tail = std::clamp(static_cast<int>(parseNumField("tail", 100.0)), 1, 500);
            if (act == "on" || act == "off") {
                const bool on = (act == "on");
                openfalcon::setVerboseJsLogEnabled(on);
                bool ran = runOnMainThreadTimed([&]() {
                    auto syncCtx = [&](JSContext *c) {
                        if (!c) return;
                        JSValue g = JS_GetGlobalObject(c);
                        JS_SetPropertyStr(c, g, "__of_js_log_verbose", JS_NewBool(c, on));
                        JS_FreeValue(c, g);
                    };
                    if (mSession) syncCtx(mSession->ctx);
                    for (const auto &bg : mBackgroundSessions) {
                        if (bg) syncCtx(bg->ctx);
                    }
                });
                if (!ran) return buildBusyMainThreadJson(uri);
            }
            return "{\"ret\":0,\"code\":0,\"logs\":" +
                   openfalcon::exportJsLogRingJson(static_cast<size_t>(tail), act == "clear") +
                   ",\"jsErrors\":" + openfalcon::exportJsErrorDiagJson(32, act == "clear") + "}";
        }

        if (uri == "/doctor") {
            std::string resp;
            bool ran = runOnMainThreadTimed([&]() {
                long vmSizeKb = 0, vmRssKb = 0, rssAnonKb = 0, rssFileKb = 0, vmStkKb = 0, threads = 0;
                if (std::ifstream sifs("/proc/self/status"); sifs.is_open()) {
                    std::string line;
                    while (std::getline(sifs, line)) {
                        if (line.rfind("VmSize:", 0) == 0) vmSizeKb = std::atol(line.c_str() + 7);
                        else if (line.rfind("VmRSS:", 0) == 0) vmRssKb = std::atol(line.c_str() + 6);
                        else if (line.rfind("RssAnon:", 0) == 0) rssAnonKb = std::atol(line.c_str() + 8);
                        else if (line.rfind("RssFile:", 0) == 0) rssFileKb = std::atol(line.c_str() + 8);
                        else if (line.rfind("VmStk:", 0) == 0) vmStkKb = std::atol(line.c_str() + 6);
                        else if (line.rfind("Threads:", 0) == 0) threads = std::atol(line.c_str() + 8);
                    }
                }
                long long stackLimitKb = -1;
                struct rlimit rl{};
                if (getrlimit(RLIMIT_STACK, &rl) == 0 && rl.rlim_cur != RLIM_INFINITY) {
                    stackLimitKb = static_cast<long long>(rl.rlim_cur / 1024);
                }
                int64_t totalJsMalloc = 0, totalJsUsed = 0;
                if (mRt) {
                    JSMemoryUsage mu{};
                    JS_ComputeMemoryUsage(mRt, &mu);
                    totalJsMalloc += mu.malloc_size;
                    totalJsUsed += mu.memory_used_size;
                }
                for (const auto &bg : mBackgroundSessions) {
                    if (bg && bg->rt) {
                        JSMemoryUsage bmu{};
                        JS_ComputeMemoryUsage(bg->rt, &bmu);
                        totalJsMalloc += bmu.malloc_size;
                        totalJsUsed += bmu.memory_used_size;
                    }
                }
                for (const auto &rs : mRetiredSessions) {
                    if (rs && rs->rt) {
                        JSMemoryUsage rmu{};
                        JS_ComputeMemoryUsage(rs->rt, &rmu);
                        totalJsMalloc += rmu.malloc_size;
                        totalJsUsed += rmu.memory_used_size;
                    }
                }
                long long arenaBytes = 0, uordblksBytes = 0, fordblksBytes = 0, hblkhdBytes = 0;
#if defined(__GLIBC__) && !defined(__UCLIBC__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wdeprecated-declarations"
                struct mallinfo mi = mallinfo();
                arenaBytes = static_cast<unsigned int>(mi.arena);
                uordblksBytes = static_cast<unsigned int>(mi.uordblks);
                fordblksBytes = static_cast<unsigned int>(mi.fordblks);
                hblkhdBytes = static_cast<unsigned int>(mi.hblkhd);
#pragma GCC diagnostic pop
#endif
                std::string lastCrashPath;
                struct stat cst{};
                if (stat(g_crashLogPath, &cst) == 0 && cst.st_size > 0) {
                    lastCrashPath = g_crashLogPath;
                } else if (stat("/userdisk/openfalcon/last_crash.log", &cst) == 0 && cst.st_size > 0) {
                    lastCrashPath = "/userdisk/openfalcon/last_crash.log";
                } else if (stat("/tmp/openfalcon_last_crash.log", &cst) == 0 && cst.st_size > 0) {
                    lastCrashPath = "/tmp/openfalcon_last_crash.log";
                }
                std::string out = "{\"ret\":0,\"code\":0";
                out += ",\"device\":{\"boardId\":\"" + jsonEscapeStr(mProfile.boardId) +
                       "\",\"shortModel\":\"" + jsonEscapeStr(mProfile.shortModel) +
                       "\",\"platformId\":\"" + jsonEscapeStr(mProfile.platformId) +
                       "\",\"bits\":" + std::to_string(static_cast<int>(sizeof(void *) * 8)) + "}";
                out += ",\"process\":{\"vmSizeKB\":" + std::to_string(vmSizeKb) +
                       ",\"vmRssKB\":" + std::to_string(vmRssKb) +
                       ",\"rssAnonKB\":" + std::to_string(rssAnonKb) +
                       ",\"rssFileKB\":" + std::to_string(rssFileKb) +
                       ",\"vmStkKB\":" + std::to_string(vmStkKb) +
                       ",\"stackLimitKB\":" + std::to_string(stackLimitKb) +
                       ",\"threads\":" + std::to_string(threads) +
                       ",\"glibcArenaBytes\":" + std::to_string(arenaBytes) +
                       ",\"glibcUsedBytes\":" + std::to_string(uordblksBytes) +
                       ",\"glibcFreeBytes\":" + std::to_string(fordblksBytes) +
                       ",\"glibcMmapBytes\":" + std::to_string(hblkhdBytes) + "}";
                out += ",\"sessions\":{\"activeApp\":\"" + jsonEscapeStr(mCurrentAppId) +
                       "\",\"backgroundCount\":" + std::to_string(mBackgroundSessions.size()) +
                       ",\"retiredCount\":" + std::to_string(mRetiredSessions.size()) +
                       ",\"totalJsMallocBytes\":" + std::to_string(totalJsMalloc) +
                       ",\"totalJsUsedBytes\":" + std::to_string(totalJsUsed) +
                       ",\"lastCrashLog\":\"" + jsonEscapeStr(lastCrashPath) + "\"}";
                out += ",\"fonts\":" + openfalcon::exportFontFallbackDiagJson();
                out += ",\"display\":" + mWindow.exportDisplayDiagJson();
                out += ",\"guardrail\":" + openfalcon::exportGuardrailSummaryJson();
                out += ",\"ariver\":" + JQuick::exportAriverDiagJson();
                out += "}";
                resp = std::move(out);
            });
            if (!ran) return buildBusyMainThreadJson(uri);
            return resp;
        }

        if (uri == "/pkg-diag") {
            std::string resp;
            bool ran = runOnMainThreadTimed([&]() {
                mPkgMgr.reloadIfChanged(parser.ctx);
                auto apps = mPkgMgr.listInstalledApps(parser.ctx, true);
                std::string out = "{\"ret\":0,\"code\":0";
                out += ",\"platformId\":\"" + jsonEscapeStr(mProfile.platformId) +
                       "\",\"theme\":\"" + jsonEscapeStr(mProfile.theme) +
                       "\",\"registryFile\":\"" + jsonEscapeStr(mPkgMgr.registryFilePath()) +
                       "\",\"openfalconPackageCount\":" + std::to_string(apps.size()) +
                       ",\"openfalconPackages\":[";
                for (size_t i = 0; i < apps.size(); ++i) {
                    const auto &a = apps[i];
                    if (i > 0) out += ",";
                    out += "{\"appid\":\"" + jsonEscapeStr(a.appid) +
                           "\",\"name\":\"" + jsonEscapeStr(a.appName) +
                           "\",\"version\":\"" + jsonEscapeStr(a.version) +
                           "\",\"flag\":" + std::to_string(a.flag) +
                           ",\"isThirdParty0x4000\":" + ((a.flag & 0x4000) ? "true" : "false") +
                           ",\"isSystem\":" + (a.isSystem ? "true" : "false") +
                           ",\"installPath\":\"" + jsonEscapeStr(a.installPath) +
                           "\",\"showOnDesktop\":" + (a.showOnDesktop ? "true" : "false") + "}";
                }
                out += "],\"stockBridge\":" + openfalcon::exportStockPackageBridgeDiagJson() + "}";
                resp = std::move(out);
            });
            if (!ran) return buildBusyMainThreadJson(uri);
            return resp;
        }

        if (uri == "/pkg-reload") {
            std::string resp;
            bool ran = runOnMainThreadTimed([&]() {
                openfalcon::StockPkgReloadSummary summary;
                syncPackagesAndNotifyHome(&summary);
                auto emitArr = [&](const std::vector<std::string> &v) {
                    std::string s = "[";
                    for (size_t i = 0; i < v.size(); ++i) {
                        if (i > 0) s += ",";
                        s += "\"" + jsonEscapeStr(v[i]) + "\"";
                    }
                    s += "]";
                    return s;
                };
                resp = std::string("{\"ret\":0,\"code\":0,\"changed\":") +
                       (summary.changed ? "true" : "false") +
                       ",\"installed\":" + emitArr(summary.installed) +
                       ",\"removed\":" + emitArr(summary.removed) +
                       ",\"updated\":" + emitArr(summary.updated) +
                       ",\"desktopShown\":" + emitArr(summary.desktopShown) +
                       ",\"desktopHidden\":" + emitArr(summary.desktopHidden) + "}";
            });
            if (!ran) return buildBusyMainThreadJson(uri);
            return resp;
        }

        if (uri == "/mod-diag") {
            std::string resp;
            bool ran = runOnMainThreadTimed([&]() {
                auto emitVec = [&](const std::vector<std::string> &v) {
                    std::string s = "[";
                    for (size_t i = 0; i < v.size(); ++i) {
                        if (i > 0) s += ",";
                        s += "\"" + jsonEscapeStr(v[i]) + "\"";
                    }
                    s += "]";
                    return s;
                };
                std::string out = "{\"ret\":0,\"code\":0,\"sessions\":[";
                bool first = true;
                auto emitSess = [&](const JsSession *s, bool fg) {
                    if (!s) return;
                    if (!first) out += ",";
                    first = false;
                    bool consoleOverridden = false;
                    if (s->ctx) {
                        JSValue r = JS_Eval(s->ctx,
                            "(typeof console==='object'&&console&&typeof console.log==='function'"
                            "&&String(console.log).indexOf('[native code]')>=0&&typeof __of_orig_console_log==='function'&&console.log!==__of_orig_console_log)",
                            157, "<mod_diag>", JS_EVAL_TYPE_GLOBAL);
                        if (JS_IsException(r)) {
                            JS_FreeValue(s->ctx, JS_GetException(s->ctx));
                        } else {
                            consoleOverridden = (JS_ToBool(s->ctx, r) > 0);
                            JS_FreeValue(s->ctx, r);
                        }
                    }
                    std::vector<std::string> failedReasons;
                    for (const auto &fd : s->failedPluginDiags) {
                        failedReasons.push_back(fd.summary);
                    }
                    out += "{\"appId\":\"" + jsonEscapeStr(s->appId) +
                           "\",\"foreground\":" + (fg ? "true" : "false") +
                           ",\"workspace\":\"" + jsonEscapeStr(s->workspaceDir) +
                           "\",\"hasNativeJsapi\":" + (s->hasNativeJsapi ? "true" : "false") +
                           ",\"usedExternalCModule\":" + ((s->domBridge && s->domBridge->usedExternalCModule()) ? "true" : "false") +
                           ",\"bootFailed\":" + (s->bootFailed ? "true" : "false") +
                           ",\"guardReason\":\"" + jsonEscapeStr(s->guardReason) +
                           "\",\"consoleOverriddenByPlugin\":" + (consoleOverridden ? "true" : "false") +
                           ",\"loadedPlugins\":" + emitVec(s->loadedPlugins) +
                           ",\"failedPlugins\":" + emitVec(s->failedPlugins) +
                           ",\"failedPluginReasons\":" + emitVec(failedReasons) +
                           ",\"cmodules\":" + emitVec(s->cmoduleNames) +
                           ",\"cmoduleExports\":" + openfalcon::exportCModuleSchemasJson(s->appId) +
                           ",\"activeShims\":" + emitVec(s->activeShims) +
                           ",\"pmPackageListeners\":" +
                           std::to_string(s->ctx ? openfalcon::countJsPackageListeners(s->ctx) : 0) +
                           ",\"compat\":" + openfalcon::exportCompatReportJson(s->appId) + "}";
                };
                emitSess(mSession.get(), true);
                for (const auto &bg : mBackgroundSessions) {
                    emitSess(bg.get(), false);
                }
                out += "],\"guardrail\":" + openfalcon::exportGuardrailSummaryJson() +
                       ",\"cmodTrace\":" + openfalcon::exportCModuleTraceJson(30, false) +
                       ",\"jsErrors\":" + openfalcon::exportJsErrorDiagJson(20, false) +
                       ",\"logsTail\":" + openfalcon::exportJsLogRingJson(20, false) + "}";
                resp = std::move(out);
            });
            if (!ran) return buildBusyMainThreadJson(uri);
            return resp;
        }

        if (uri == "/net-diag") {
            auto hexIpv4ToStr = [](const std::string &hex) -> std::string {
                if (hex.size() != 8) return hex;
                uint32_t v = 0;
                if (sscanf(hex.c_str(), "%8x", &v) != 1) return hex;
                struct in_addr ia{};
                ia.s_addr = v;
                char buf[INET_ADDRSTRLEN] = {};
                const char *s = inet_ntop(AF_INET, &ia, buf, sizeof(buf));
                return s ? std::string(s) : hex;
            };
            auto hexIpv6ToStr = [](const std::string &hex) -> std::string {
                if (hex.size() != 32) return hex;
                struct in6_addr ia{};
                for (int w = 0; w < 4; ++w) {
                    uint32_t word = 0;
                    if (sscanf(hex.c_str() + w * 8, "%8x", &word) != 1) return hex;
                    std::memcpy(&ia.s6_addr[w * 4], &word, 4);
                }
                char buf[INET6_ADDRSTRLEN] = {};
                const char *s = inet_ntop(AF_INET6, &ia, buf, sizeof(buf));
                return s ? std::string(s) : hex;
            };
            auto decodeAddrPort = [&](const std::string &tok, bool isV6) -> std::string {
                size_t col = tok.rfind(':');
                if (col == std::string::npos) return tok;
                std::string ipHex = tok.substr(0, col);
                unsigned int port = 0;
                sscanf(tok.substr(col + 1).c_str(), "%x", &port);
                std::string ip = isV6 ? hexIpv6ToStr(ipHex) : hexIpv4ToStr(ipHex);
                return isV6 ? ("[" + ip + "]:" + std::to_string(port))
                            : (ip + ":" + std::to_string(port));
            };
            auto tcpStateName = [](const std::string &stHex) -> const char * {
                unsigned int st = 0;
                sscanf(stHex.c_str(), "%x", &st);
                switch (st) {
                    case 1:  return "ESTABLISHED";
                    case 2:  return "SYN_SENT";
                    case 3:  return "SYN_RECV";
                    case 4:  return "FIN_WAIT1";
                    case 5:  return "FIN_WAIT2";
                    case 6:  return "TIME_WAIT";
                    case 7:  return "CLOSE";
                    case 8:  return "CLOSE_WAIT";
                    case 9:  return "LAST_ACK";
                    case 10: return "LISTEN";
                    case 11: return "CLOSING";
                    default: return "UNKNOWN";
                }
            };

            // 1. Loaded network / crypto / C-runtime libs from /proc/self/maps
            std::vector<std::string> netLibs;
            {
                std::unordered_set<std::string> seen;
                std::ifstream mifs("/proc/self/maps");
                std::string line;
                while (std::getline(mifs, line)) {
                    size_t sl = line.find('/');
                    if (sl == std::string::npos) continue;
                    std::string p = line.substr(sl);
                    while (!p.empty() && (p.back() == '\n' || p.back() == '\r' || p.back() == ' ')) {
                        p.pop_back();
                    }
                    if (p.empty() || !seen.insert(p).second) continue;
                    if (p.find("curl") != std::string::npos ||
                        p.find("ssl") != std::string::npos ||
                        p.find("crypto") != std::string::npos ||
                        p.find("mbed") != std::string::npos ||
                        p.find("sqlite") != std::string::npos ||
                        p.find("uClibc") != std::string::npos ||
                        p.find("/libc.") != std::string::npos ||
                        p.find("/libc-") != std::string::npos ||
                        p.find("resolv") != std::string::npos ||
                        p.find("nss_") != std::string::npos ||
                        p.find("jsapi_bridge") != std::string::npos ||
                        p.find("/libs/") != std::string::npos) {
                        netLibs.push_back(std::move(p));
                    }
                }
            }

            // 2. DNS nameservers & active IPv4 routes
            std::vector<std::string> nameservers;
            {
                std::ifstream rifs("/etc/resolv.conf");
                std::string line;
                while (std::getline(rifs, line)) {
                    if (line.rfind("nameserver", 0) != 0) continue;
                    size_t p = 10;
                    while (p < line.size() && (line[p] == ' ' || line[p] == '\t')) ++p;
                    size_t end = p;
                    while (end < line.size() && !std::isspace(static_cast<unsigned char>(line[end]))) ++end;
                    if (end > p) nameservers.push_back(line.substr(p, end - p));
                }
            }
            struct RouteInfo {
                std::string iface;
                std::string dest;
                std::string gateway;
                bool isDefault = false;
            };
            std::vector<RouteInfo> routes;
            {
                std::ifstream rtifs("/proc/net/route");
                std::string line;
                std::getline(rtifs, line); // header
                while (std::getline(rtifs, line) && routes.size() < 16) {
                    char iface[64] = {}, destHex[16] = {}, gwHex[16] = {};
                    if (sscanf(line.c_str(), "%63s %15s %15s", iface, destHex, gwHex) == 3) {
                        if (std::strcmp(iface, "lo") == 0) continue;
                        RouteInfo r;
                        r.iface = iface;
                        r.dest = hexIpv4ToStr(destHex);
                        r.gateway = hexIpv4ToStr(gwHex);
                        r.isDefault = (r.dest == "0.0.0.0" && r.gateway != "0.0.0.0");
                        routes.push_back(std::move(r));
                    }
                }
            }

            // 3. TLS CA bundle status
            const char *envCa = std::getenv("CURL_CA_BUNDLE");
            const std::string caPath = (envCa && envCa[0]) ? envCa : "/etc/ssl/certs/ca-certificates.crt";
            struct stat caSt{};
            const bool caExists = (stat(caPath.c_str(), &caSt) == 0);
            const bool caReadable = caExists && (access(caPath.c_str(), R_OK) == 0);
            const long long caSize = caExists ? static_cast<long long>(caSt.st_size) : 0;

            // 4. Owned sockets from /proc/self/fd matched against /proc/self/net/{tcp,tcp6,udp,udp6}
            std::unordered_set<std::string> ownedSocketInodes;
            if (DIR *fddir = opendir("/proc/self/fd")) {
                struct dirent *de = nullptr;
                char linkBuf[256];
                while ((de = readdir(fddir)) != nullptr) {
                    if (de->d_name[0] == '.') continue;
                    std::string fdPath = std::string("/proc/self/fd/") + de->d_name;
                    ssize_t n = readlink(fdPath.c_str(), linkBuf, sizeof(linkBuf) - 1);
                    if (n > 8) {
                        linkBuf[n] = '\0';
                        if (std::strncmp(linkBuf, "socket:[", 8) == 0) {
                            char *rb = std::strchr(linkBuf + 8, ']');
                            if (rb) {
                                *rb = '\0';
                                ownedSocketInodes.emplace(linkBuf + 8);
                            }
                        }
                    }
                }
                closedir(fddir);
            }
            struct NetSocketInfo {
                std::string proto;
                std::string local;
                std::string remote;
                std::string state;
                std::string inode;
            };
            std::vector<NetSocketInfo> sockets;
            struct NetTableSpec {
                const char *proto;
                const char *path;
                bool isV6;
            };
            static constexpr NetTableSpec kNetTables[] = {
                {"tcp",  "/proc/self/net/tcp",  false},
                {"tcp6", "/proc/self/net/tcp6", true},
                {"udp",  "/proc/self/net/udp",  false},
                {"udp6", "/proc/self/net/udp6", true},
            };
            for (const auto &tbl : kNetTables) {
                if (ownedSocketInodes.empty()) break;
                std::ifstream nifs(tbl.path);
                if (!nifs.is_open()) continue;
                std::string line;
                std::getline(nifs, line); // header
                while (std::getline(nifs, line) && sockets.size() < 64) {
                    char localTok[80] = {}, remTok[80] = {}, stHex[16] = {}, inodeBuf[32] = {};
                    // Format: sl local_address rem_address st tx_queue:rx_queue tr:tm->when retrnsmt uid timeout inode ...
                    int parsed = sscanf(line.c_str(), " %*d: %79s %79s %15s %*s %*s %*s %*u %*d %31s",
                                        localTok, remTok, stHex, inodeBuf);
                    if (parsed == 4 && ownedSocketInodes.count(inodeBuf) > 0) {
                        NetSocketInfo si;
                        si.proto = tbl.proto;
                        si.local = decodeAddrPort(localTok, tbl.isV6);
                        si.remote = decodeAddrPort(remTok, tbl.isV6);
                        si.state = tcpStateName(stHex);
                        si.inode = inodeBuf;
                        sockets.push_back(std::move(si));
                    }
                }
            }

            // 5. Thread names, states & wchan
            struct ThreadInfo {
                std::string tid;
                std::string name;
                std::string state;
                std::string wchan;
            };
            std::vector<ThreadInfo> threads;
            if (DIR *tdir = opendir("/proc/self/task")) {
                struct dirent *de = nullptr;
                while ((de = readdir(tdir)) != nullptr && threads.size() < 64) {
                    if (de->d_name[0] < '0' || de->d_name[0] > '9') continue;
                    ThreadInfo ti;
                    ti.tid = de->d_name;
                    std::string base = std::string("/proc/self/task/") + ti.tid;
                    if (std::ifstream cifs(base + "/comm"); cifs.is_open()) {
                        std::getline(cifs, ti.name);
                        while (!ti.name.empty() && (ti.name.back() == '\n' || ti.name.back() == '\r')) {
                            ti.name.pop_back();
                        }
                    }
                    if (std::ifstream sifs(base + "/stat"); sifs.is_open()) {
                        std::string sl;
                        std::getline(sifs, sl);
                        size_t rp = sl.rfind(')');
                        if (rp != std::string::npos && rp + 2 < sl.size()) {
                            ti.state = std::string(1, sl[rp + 2]);
                        }
                    }
                    if (std::ifstream wifs(base + "/wchan"); wifs.is_open()) {
                        std::getline(wifs, ti.wchan);
                        while (!ti.wchan.empty() && (ti.wchan.back() == '\n' || ti.wchan.back() == '\r')) {
                            ti.wchan.pop_back();
                        }
                    }
                    threads.push_back(std::move(ti));
                }
                closedir(tdir);
            }

            // 6. Optional quick check (non-blocking if main thread is busy) for Vue __ob__ pollution
            std::string vuePollutedStatus = "skipped";
            runOnMainThreadTimed([&]() {
                if (!mSession || !mSession->ctx) {
                    vuePollutedStatus = "no_session";
                    return;
                }
                bool hasBridgeMod = false;
                for (const auto &cn : mSession->cmoduleNames) {
                    if (cn == "bridge") {
                        hasBridgeMod = true;
                        break;
                    }
                }
                if (!hasBridgeMod) {
                    vuePollutedStatus = "no_bridge_cmodule";
                    return;
                }
                static const char *kCheckJs =
                    "(function(){"
                    "var b=typeof require==='function'?require('bridge'):null;"
                    "if(!b)return 'missing';"
                    "if(b.__ob__)return 'polluted:bridge';"
                    "for(var k in b){try{var v=b[k];if(v&&typeof v==='object'&&v.__ob__)return 'polluted:bridge.'+k;}catch(e){}}"
                    "return 'clean';"
                    "})()";
                JSValue r = JS_Eval(mSession->ctx, kCheckJs, std::strlen(kCheckJs), "<net_diag>", JS_EVAL_TYPE_GLOBAL);
                if (JS_IsException(r)) {
                    JS_FreeValue(mSession->ctx, JS_GetException(mSession->ctx));
                    vuePollutedStatus = "eval_error";
                } else {
                    const char *cs = JS_ToCString(mSession->ctx, r);
                    vuePollutedStatus = cs ? cs : "unknown";
                    if (cs) JS_FreeCString(mSession->ctx, cs);
                    JS_FreeValue(mSession->ctx, r);
                }
            }, 500);

            std::string out = "{\"ret\":0,\"code\":0";
            out += ",\"process\":{\"pid\":" + std::to_string(static_cast<int>(getpid())) +
                   ",\"bits\":" + std::to_string(static_cast<int>(sizeof(void *) * 8)) +
                   ",\"isSubEngine\":" + (mIsSubEngine ? "true" : "false") +
                   ",\"activeApp\":\"" + jsonEscapeStr(curApp) + "\"}";
            out += ",\"cmoduleVueIntegrity\":\"" + jsonEscapeStr(vuePollutedStatus) + "\"";
            out += ",\"loadedNetLibs\":[";
            for (size_t i = 0; i < netLibs.size(); ++i) {
                if (i > 0) out += ",";
                out += "\"" + jsonEscapeStr(netLibs[i]) + "\"";
            }
            out += "],\"dns\":{\"nameservers\":[";
            for (size_t i = 0; i < nameservers.size(); ++i) {
                if (i > 0) out += ",";
                out += "\"" + jsonEscapeStr(nameservers[i]) + "\"";
            }
            out += "],\"routes\":[";
            for (size_t i = 0; i < routes.size(); ++i) {
                if (i > 0) out += ",";
                out += "{\"iface\":\"" + jsonEscapeStr(routes[i].iface) +
                       "\",\"dest\":\"" + jsonEscapeStr(routes[i].dest) +
                       "\",\"gateway\":\"" + jsonEscapeStr(routes[i].gateway) +
                       "\",\"default\":" + (routes[i].isDefault ? "true" : "false") + "}";
            }
            out += "]}";
            out += ",\"tls\":{\"caBundlePath\":\"" + jsonEscapeStr(caPath) +
                   "\",\"exists\":" + (caExists ? "true" : "false") +
                   ",\"readable\":" + (caReadable ? "true" : "false") +
                   ",\"sizeBytes\":" + std::to_string(caSize) + "}";
            out += ",\"sockets\":[";
            for (size_t i = 0; i < sockets.size(); ++i) {
                if (i > 0) out += ",";
                out += "{\"proto\":\"" + sockets[i].proto +
                       "\",\"local\":\"" + jsonEscapeStr(sockets[i].local) +
                       "\",\"remote\":\"" + jsonEscapeStr(sockets[i].remote) +
                       "\",\"state\":\"" + sockets[i].state +
                       "\",\"inode\":\"" + sockets[i].inode + "\"}";
            }
            out += "],\"threads\":[";
            for (size_t i = 0; i < threads.size(); ++i) {
                if (i > 0) out += ",";
                out += "{\"tid\":" + threads[i].tid +
                       ",\"name\":\"" + jsonEscapeStr(threads[i].name) +
                       "\",\"state\":\"" + jsonEscapeStr(threads[i].state) +
                       "\",\"wchan\":\"" + jsonEscapeStr(threads[i].wchan) + "\"}";
            }
            out += "],\"jsErrors\":" + openfalcon::exportJsErrorDiagJson(20, false) + "}";
            return out;
        }

        if (uri == "/ime-diag") {
            std::string act = parseField("action");
            if (act.empty()) act = "status";
            std::string txt = parseField("text");
            std::string resp;
            bool ran = runOnMainThreadTimed([&]() {
                if (act == "voice-toggle") {
                    mWindow.triggerImeVoiceToggle();
                } else if (act == "voice-start" || act == "voice-stop" || act == "voice-cancel") {
                    uint32_t code = (act == "voice-start") ? 1u : ((act == "voice-stop") ? 2u : 3u);
#if !defined(OF_DISPLAY_SHM_PROXY)
                    if (mProfile.quirks.useStockFalconSidecar) {
                        if (ensureStockSidecarAlive(/*waitFirstFrame=*/false) && mStockSidecar) {
                            mStockSidecar->sendVoiceControl(code);
                        }
                        mWindow.setImeVoiceState(code == 1u, code == 2u);
                    } else
#endif
                    {
#if defined(OF_PLATFORM_YOUDAO_STOCK)
                        openfalcon::StockOcrVoiceBridge::instance().controlVoice(
                            static_cast<openfalcon::StockVoiceAction>(code));
                        mWindow.setImeVoiceState(
                            openfalcon::StockOcrVoiceBridge::instance().isVoiceRecording(), false);
#endif
                    }
                } else if (act == "test-ocr") {
#if !defined(OF_DISPLAY_SHM_PROXY)
                    if (mProfile.quirks.useStockFalconSidecar) {
                        if (ensureStockSidecarAlive(/*waitFirstFrame=*/false) && mStockSidecar) {
                            mStockSidecar->sendVoiceControl(99u, txt);
                        }
                    } else
#endif
                    {
#if defined(OF_PLATFORM_YOUDAO_STOCK)
                        openfalcon::StockOcrVoiceBridge::instance().injectSyntheticOcrForTest(txt);
#endif
                    }
                } else if (act == "remote-accept") {
                    mWindow.triggerImeActionForDiag("__REMOTE_ACCEPT_INSERT__");
                } else if (act == "remote-replace") {
                    mWindow.triggerImeActionForDiag("__REMOTE_ACCEPT_REPLACE__");
                } else if (act == "remote-submit") {
                    mWindow.triggerImeActionForDiag("__REMOTE_ACCEPT_SUBMIT__");
                } else if (act == "remote-reject") {
                    mWindow.triggerImeActionForDiag("__REMOTE_REJECT__");
                }
                resp = "{\"ret\":0,\"code\":0,\"imeActive\":" +
                       std::string(mWindow.isImeActive() ? "true" : "false") +
                       ",\"voiceRecording\":" +
                       std::string(mWindow.isImeVoiceRecording() ? "true" : "false") +
                       ",\"hasVoiceSpan\":" +
                       std::string(mWindow.hasImeVoicePartialSpan() ? "true" : "false") +
                       ",\"localSendListening\":" +
                       std::string(mImeLocalSend.isRunning() ? "true" : "false") +
                       ",\"localSendPort\":" + std::to_string(mImeLocalSend.boundPort()) +
                       ",\"localSendAddr\":\"" + jsonEscapeStr(mImeLocalSend.addressHint()) + "\"" +
                       ",\"hasPendingRemote\":" +
                       std::string(mWindow.hasImePendingRemoteText() ? "true" : "false") +
                       ",\"imeText\":\"" + jsonEscapeStr(mWindow.imeText()) + "\"}";
            });
            if (!ran) return buildBusyMainThreadJson(uri);
            return resp;
        }

        return "{\"ret\":-1,\"code\":-1,\"message\":\"unknown endpoint\"}";
    }

    static char *moduleNormalize(JSContext *ctx, const char *base_name, const char *name, void * /*opaque*/) {
        if (!name || !name[0]) return js_strdup(ctx, "");
        // Bare module specifiers ('bridge', 'global', 'pstore_license', 'wifi', etc.) stay untouched!
        if (name[0] != '.' && name[0] != '/') {
            return js_strdup(ctx, name);
        }

        std::string baseDir;
        if (base_name && base_name[0] != '<') {
            std::string bn(base_name);
            size_t sl = bn.rfind('/');
            if (sl != std::string::npos) baseDir = bn.substr(0, sl);
        }

        std::string combined = (name[0] == '/') ? std::string(name + 1)
                             : (baseDir.empty() ? std::string(name) : (baseDir + "/" + name));

        // Canonicalize '.' and '..' segments so normalized name matches .js.bin internal module_name!
        std::vector<std::string> parts;
        size_t pos = 0;
        while (pos <= combined.size()) {
            size_t sl = combined.find('/', pos);
            std::string seg = (sl == std::string::npos) ? combined.substr(pos) : combined.substr(pos, sl - pos);
            if (seg == "..") {
                if (!parts.empty()) parts.pop_back();
            } else if (!seg.empty() && seg != ".") {
                parts.push_back(seg);
            }
            if (sl == std::string::npos) break;
            pos = sl + 1;
        }

        std::string norm;
        for (size_t i = 0; i < parts.size(); ++i) {
            if (i > 0) norm.push_back('/');
            norm += parts[i];
        }
        return js_strdup(ctx, norm.c_str());
    }

    static JSModuleDef *moduleLoader(JSContext *ctx, const char *module_name, void *opaque) {
        auto *self = static_cast<RuntimeHost *>(opaque);
        openfalcon::DomBridge *dom = openfalcon::DomBridge::fromContext(ctx);
        if (dom && module_name) {
            if (auto cmod = dom->findCModuleLoader(module_name)) {
                if (dom->isExternalCModuleLoader(module_name, cmod)) {
                    dom->markUsedExternalCModule();
                }
                return cmod(ctx, module_name);
            }
        }
        if (auto cmod = JQuick::findCModuleLoader(module_name)) {
            if (dom && module_name && dom->isExternalCModuleLoader(module_name, cmod)) {
                dom->markUsedExternalCModule();
            }
            return cmod(ctx, module_name);
        }

        if (module_name && strcmp(module_name, "events") == 0) {
            static const char kEventsModuleJs[] = R"JS(
export function EventEmitter() {
  this._events = Object.create(null);
}
EventEmitter.prototype.on = function(type, fn) {
  if (typeof fn !== "function") return this;
  (this._events[type] || (this._events[type] = [])).push(fn);
  return this;
};
EventEmitter.prototype.addListener = EventEmitter.prototype.on;
EventEmitter.prototype.once = function(type, fn) {
  if (typeof fn !== "function") return this;
  var self = this;
  function wrap() {
    self.off(type, wrap);
    fn.apply(this, arguments);
  }
  wrap._orig = fn;
  return this.on(type, wrap);
};
EventEmitter.prototype.off = function(type, fn) {
  var list = this._events[type];
  if (!list) return this;
  this._events[type] = list.filter(function(f) { return f !== fn && f._orig !== fn; });
  return this;
};
EventEmitter.prototype.removeListener = EventEmitter.prototype.off;
EventEmitter.prototype.removeAllListeners = function(type) {
  if (type === undefined) this._events = Object.create(null);
  else delete this._events[type];
  return this;
};
EventEmitter.prototype.listeners = function(type) {
  return (this._events[type] || []).slice();
};
EventEmitter.prototype.listenerCount = function(type) {
  return (this._events[type] || []).length;
};
EventEmitter.prototype.emit = function(type) {
  var list = this._events[type];
  if (!list || !list.length) return false;
  var args = Array.prototype.slice.call(arguments, 1);
  var snap = list.slice();
  for (var i = 0; i < snap.length; i++) snap[i].apply(this, args);
  return true;
};
export default EventEmitter;
)JS";
            JSValue funcVal = JS_Eval(ctx, kEventsModuleJs, sizeof(kEventsModuleJs) - 1,
                                      "events", JS_EVAL_TYPE_MODULE | JS_EVAL_FLAG_COMPILE_ONLY);
            if (JS_IsException(funcVal)) return nullptr;
            auto *m = static_cast<JSModuleDef *>(JS_VALUE_GET_PTR(funcVal));
            JS_FreeValue(ctx, funcVal);
            return m;
        }

        if (module_name && strcmp(module_name, "util") == 0) {
            static const char kUtilModuleJs[] = R"JS(
export function inherits(ctor, superCtor) {
  if (ctor && superCtor) {
    ctor.super_ = superCtor;
    Object.setPrototypeOf(ctor.prototype, superCtor.prototype);
  }
}
export function format(fmt) {
  var args = Array.prototype.slice.call(arguments, 1);
  if (typeof fmt !== "string") {
    return Array.prototype.map.call(arguments, function(a) {
      return typeof a === "string" ? a : inspect(a);
    }).join(" ");
  }
  var i = 0;
  var out = fmt.replace(/%[sdjifO%]/g, function(tok) {
    if (tok === "%%") return "%";
    if (i >= args.length) return tok;
    var v = args[i++];
    if (tok === "%s") return String(v);
    if (tok === "%d" || tok === "%i") return String(parseInt(v, 10));
    if (tok === "%f") return String(parseFloat(v));
    try { return JSON.stringify(v); } catch (_) { return String(v); }
  });
  while (i < args.length) out += " " + inspect(args[i++]);
  return out;
}
export function inspect(v) {
  if (typeof v === "string") return JSON.stringify(v);
  if (v && typeof v === "object") {
    try { return JSON.stringify(v); } catch (_) {}
  }
  return String(v);
}
export function promisify(fn) {
  return function() {
    var args = Array.prototype.slice.call(arguments);
    var self = this;
    return new Promise(function(resolve, reject) {
      args.push(function(err, res) {
        if (err) reject(err);
        else resolve(res);
      });
      fn.apply(self, args);
    });
  };
}
export default { inherits: inherits, format: format, inspect: inspect, promisify: promisify };
)JS";
            JSValue funcVal = JS_Eval(ctx, kUtilModuleJs, sizeof(kUtilModuleJs) - 1,
                                      "util", JS_EVAL_TYPE_MODULE | JS_EVAL_FLAG_COMPILE_ONLY);
            if (JS_IsException(funcVal)) return nullptr;
            auto *m = static_cast<JSModuleDef *>(JS_VALUE_GET_PTR(funcVal));
            JS_FreeValue(ctx, funcVal);
            return m;
        }

        std::string rel = module_name ? module_name : "";
        while (!rel.empty() && rel[0] == '/') rel.erase(0, 1);
        if (rel.rfind("./", 0) == 0) rel.erase(0, 2);

        std::string ws = JQuick::getWorkspace(ctx);
        if (ws.empty() && dom) ws = dom->workspaceDir();
        if (ws.empty()) ws = self->mCurrentWorkspace;
        std::string foundPath = findFirstExisting({
            ws + "/" + rel + ".bin",
            ws + "/" + rel,
            ws + "/" + rel + ".js.bin",
            ws + "/" + rel + ".js",
            ws + "/of_app/chunks/" + rel + ".bin",
            ws + "/of_app/chunks/" + rel,
            ws + "/of_app/chunks/" + rel + ".js.bin",
            ws + "/of_app/chunks/" + rel + ".js",
            ws + "/of_app/" + rel + ".bin",
            ws + "/of_app/" + rel,
        });

        if (foundPath.empty()) {
            const bool isBareSpec = (module_name && module_name[0] != '.' && module_name[0] != '/');
            if (openfalcon::isCompatAuditEnabled()) {
                openfalcon::recordCompatIssue(
                    isBareSpec ? "missing_module" : "missing_relative_module",
                    module_name ? module_name : "<null>",
                    "workspace=" + ws,
                    dom ? dom->appId() : self->mCurrentAppId);
                if (isBareSpec && openfalcon::isCompatAuditMockEnabled()) {
                    std::string escName = jsonEscapeStr(module_name);
                    std::string mockSrc =
                        "const __m = (typeof globalThis.__of_make_audit_mock_module === 'function') "
                        "? globalThis.__of_make_audit_mock_module(\"" + escName + "\") : {};\n"
                        "export default __m;\n";
                    JSValue funcVal = JS_Eval(ctx, mockSrc.c_str(), mockSrc.size(),
                                              module_name, JS_EVAL_TYPE_MODULE | JS_EVAL_FLAG_COMPILE_ONLY);
                    if (!JS_IsException(funcVal)) {
                        auto *m = static_cast<JSModuleDef *>(JS_VALUE_GET_PTR(funcVal));
                        JS_FreeValue(ctx, funcVal);
                        return m;
                    }
                    JS_FreeValue(ctx, JS_GetException(ctx));
                }
            }
            JS_ThrowReferenceError(ctx, "OpenFalcon could not find module '%s' in %s",
                                   module_name, ws.c_str());
            return nullptr;
        }

        std::vector<uint8_t> buf;
        if (!readBinaryFile(foundPath, buf) || buf.empty()) {
            JS_ThrowReferenceError(ctx, "OpenFalcon failed reading module '%s'", foundPath.c_str());
            return nullptr;
        }

        bool isBytecode = (foundPath.size() > 4 && foundPath.substr(foundPath.size() - 4) == ".bin") ||
                          buf[0] == 0x01 || buf[0] == 0x05 || buf[0] == 0x81 || buf[0] == 0x0c;

        if (isBytecode) {
            JSValue obj = JS_ReadObject(ctx, buf.data(), buf.size(), JS_READ_OBJ_BYTECODE);
            if (JS_IsException(obj)) {
                return nullptr;
            }
            if (JS_VALUE_GET_TAG(obj) != JS_TAG_MODULE) {
                JS_FreeValue(ctx, obj);
                JS_ThrowTypeError(ctx, "'%s' is not an ES module bytecode file", foundPath.c_str());
                return nullptr;
            }

            std::string modSpecStr = module_name ? module_name : "";
            size_t slPos = rel.rfind('/');
            std::string relBase = (slPos == std::string::npos) ? rel : rel.substr(slPos + 1);
            if (relBase.rfind("desktop_icon", 0) == 0 && modSpecStr.rfind("__of_raw__/", 0) != 0) {
                std::vector<std::string> exportNames;
                JSValue meta = JS_InspectBytecodeMetadata(ctx, obj);
                if (JS_IsObject(meta)) {
                    JSValue expArr = JS_GetPropertyStr(ctx, meta, "exports");
                    if (JS_IsArray(ctx, expArr)) {
                        uint32_t elen = 0;
                        JSValue lv = JS_GetPropertyStr(ctx, expArr, "length");
                        JS_ToUint32(ctx, &elen, lv);
                        JS_FreeValue(ctx, lv);
                        for (uint32_t i = 0; i < elen; ++i) {
                            JSValue ev = JS_GetPropertyUint32(ctx, expArr, i);
                            if (JS_IsString(ev)) {
                                const char *es = JS_ToCString(ctx, ev);
                                if (es && es[0]) exportNames.emplace_back(es);
                                if (es) JS_FreeCString(ctx, es);
                            }
                            JS_FreeValue(ctx, ev);
                        }
                    }
                    JS_FreeValue(ctx, expArr);
                }
                JS_FreeValue(ctx, meta);

                auto isValidIdent = [](const std::string &id) -> bool {
                    if (id.empty()) return false;
                    unsigned char c0 = static_cast<unsigned char>(id[0]);
                    if (!((c0 >= 'a' && c0 <= 'z') || (c0 >= 'A' && c0 <= 'Z') || c0 == '_' || c0 == '$')) {
                        return false;
                    }
                    for (size_t k = 1; k < id.size(); ++k) {
                        unsigned char ck = static_cast<unsigned char>(id[k]);
                        if (!((ck >= 'a' && ck <= 'z') || (ck >= 'A' && ck <= 'Z') ||
                              (ck >= '0' && ck <= '9') || ck == '_' || ck == '$')) {
                            return false;
                        }
                    }
                    return true;
                };

                if (!exportNames.empty()) {
                    auto *rawM = static_cast<JSModuleDef *>(JS_VALUE_GET_PTR(obj));
                    JSAtom origAtom = JS_DupAtom(ctx, JS_GetModuleName(ctx, rawM));
                    std::string rawSpec = "__of_raw__/" + modSpecStr;
                    JSAtom rawAtom = JS_NewAtom(ctx, rawSpec.c_str());
                    QJS_SetModuleName(ctx, rawM, rawAtom);
                    JS_FreeAtom(ctx, rawAtom);

                    std::string wrapSrc =
                        "import * as __raw from \"" + jsonEscapeStr(rawSpec) + "\";\n"
                        "function __of_wrap_val(v) {\n"
                        "  if (typeof v === 'function') {\n"
                        "    var nm = v.name || '';\n"
                        "    if (nm === 'platformKeyFromSku') {\n"
                        "      return function platformKeyFromSku(sku) {\n"
                        "        var r = v.apply(this, arguments);\n"
                        "        if (!r && typeof $falcon === 'object' && $falcon && $falcon.env && $falcon.env.platform) {\n"
                        "          return String($falcon.env.platform);\n"
                        "        }\n"
                        "        return r;\n"
                        "      };\n"
                        "    }\n"
                        "    if (nm === 'isShownOnDesktop' || nm === 'isHiddenProps' || nm === 'collectHiddenIds') {\n"
                        "      var fn = function() {\n"
                        "        var args = Array.prototype.slice.call(arguments);\n"
                        "        if (!args[1] && typeof $falcon === 'object' && $falcon && $falcon.env && $falcon.env.platform) {\n"
                        "          args[1] = String($falcon.env.platform);\n"
                        "        }\n"
                        "        return v.apply(this, args);\n"
                        "      };\n"
                        "      try { Object.defineProperty(fn, 'name', { value: nm }); } catch (_) {}\n"
                        "      return fn;\n"
                        "    }\n"
                        "    if (nm === 'applyIconState') {\n"
                        "      return function applyIconState() {\n"
                        "        var r = v.apply(this, arguments);\n"
                        "        try {\n"
                        "          if (r && r.ok && typeof globalThis.__of_notify_pkg_registry_changed === 'function') {\n"
                        "            globalThis.__of_notify_pkg_registry_changed(String(arguments[1] || ''), !!arguments[2]);\n"
                        "          }\n"
                        "        } catch (_) {}\n"
                        "        return r;\n"
                        "      };\n"
                        "    }\n"
                        "    return v;\n"
                        "  }\n"
                        "  if (v && typeof v === 'object' && typeof v.platformKeyFromSku === 'function') {\n"
                        "    var copy = Object.assign({}, v);\n"
                        "    ['platformKeyFromSku', 'isShownOnDesktop', 'isHiddenProps', 'collectHiddenIds', 'applyIconState'].forEach(function(k) {\n"
                        "      if (typeof copy[k] === 'function') copy[k] = __of_wrap_val(copy[k]);\n"
                        "    });\n"
                        "    return copy;\n"
                        "  }\n"
                        "  return v;\n"
                        "}\n";
                    for (const std::string &exp : exportNames) {
                        if (exp == "default") {
                            wrapSrc += "export default __of_wrap_val(__raw.default);\n";
                        } else if (isValidIdent(exp)) {
                            wrapSrc += "export const " + exp + " = __of_wrap_val(__raw[\"" + exp + "\"]);\n";
                        }
                    }
                    JSValue funcVal = JS_Eval(ctx, wrapSrc.c_str(), wrapSrc.size(),
                                              module_name, JS_EVAL_TYPE_MODULE | JS_EVAL_FLAG_COMPILE_ONLY);
                    if (!JS_IsException(funcVal)) {
                        JS_FreeAtom(ctx, origAtom);
                        JS_FreeValue(ctx, obj);
                        if (self) {
                            auto recordShim = [&](JsSession *s) {
                                if (s && s->ctx == ctx) {
                                    if (std::find(s->activeShims.begin(), s->activeShims.end(),
                                                  "desktop_icon_platform_shim") == s->activeShims.end()) {
                                        s->activeShims.push_back("desktop_icon_platform_shim");
                                    }
                                }
                            };
                            recordShim(self->mSession.get());
                            for (const auto &bg : self->mBackgroundSessions) {
                                recordShim(bg.get());
                            }
                        }
                        auto *wm = static_cast<JSModuleDef *>(JS_VALUE_GET_PTR(funcVal));
                        JS_FreeValue(ctx, funcVal);
                        fprintf(stderr, "[OpenFalcon] Applied desktop_icon_platform_shim to %s (%zu exports)\n",
                                modSpecStr.c_str(), exportNames.size());
                        return wm;
                    }
                    JS_FreeValue(ctx, JS_GetException(ctx));
                    QJS_SetModuleName(ctx, rawM, origAtom);
                    JS_FreeAtom(ctx, origAtom);
                }
            }

            auto *m = static_cast<JSModuleDef *>(JS_VALUE_GET_PTR(obj));
            JS_FreeValue(ctx, obj);
            return m;
        }

        size_t srcLen = buf.size();
        buf.push_back(0); // QuickJS JS_Eval requires NUL-terminated buffer at input[input_len]
        JSValue funcVal = JS_Eval(ctx, reinterpret_cast<const char *>(buf.data()), srcLen,
                                  module_name, JS_EVAL_TYPE_MODULE | JS_EVAL_FLAG_COMPILE_ONLY);
        if (JS_IsException(funcVal)) {
            return nullptr;
        }
        auto *m = static_cast<JSModuleDef *>(JS_VALUE_GET_PTR(funcVal));
        JS_FreeValue(ctx, funcVal);
        return m;
    }

    openfalcon::RuntimePlatformProfile mProfile;
    std::string mHomeAppId = "openpen-home";
    openfalcon::WlCairoWindow mWindow;
    openfalcon::PackageManager mPkgMgr;
    openfalcon::ControlSocketServer mControlServer;
    openfalcon::ControlSocketServer mExtraControlServer;
    std::unique_ptr<openfalcon::IPlatformBackend> mBackend;

    std::string mVueRuntimeJs;
    std::string mExeDir;
    std::string mModDir;
    std::string mHomeAppDir;

    JSRuntime *mRt = nullptr;
    JSContext *mCtx = nullptr;
    std::unique_ptr<JsSession> mSession;
    std::vector<std::unique_ptr<JsSession>> mBackgroundSessions;
    std::vector<std::unique_ptr<JsSession>> mRetiredSessions;

    std::string mCurrentAppId;
    std::string mCurrentWorkspace;
    std::string mLastNativePluginAppId;
    std::vector<std::string> mAppBackStack;
    std::vector<std::string> mPinnedKeepAliveApps;
    struct PanelSlideState {
        bool active = false;
        bool dragging = false;
        bool settling = false;
        bool pullingToShow = true;
        bool targetOpen = false;
        bool notifiedPanelShow = false;
        float offsetY = 0.0f;
        float startOffsetY = 0.0f;
        float targetOffsetY = 0.0f;
        int64_t animStartMs = 0;
        int64_t animDurationMs = 180;
    };

    bool enqueueHostJsMessage(void (*cb)(void *, int, char **), void *opaque, int argc, char **argv) {
        if (!cb) return false;
        PendingHostJsMsg msg;
        msg.cb = cb;
        msg.opaque = opaque;
        int safeArgc = (argc > 0 && argc <= 64 && argv != nullptr) ? argc : 0;
        msg.args.reserve(static_cast<size_t>(safeArgc));
        msg.hasArg.reserve(static_cast<size_t>(safeArgc));
        for (int i = 0; i < safeArgc; ++i) {
            if (argv[i]) {
                msg.args.emplace_back(argv[i]);
                msg.hasArg.push_back(1);
            } else {
                msg.args.emplace_back();
                msg.hasArg.push_back(0);
            }
        }
        {
            std::lock_guard<std::mutex> lk(mControlMutex);
            mPendingHostJsMsgs.push_back(std::move(msg));
        }
        wakeMainLooper();
        return true;
    }

    void drainPendingHostJsMsgs() {
        std::vector<PendingHostJsMsg> batch;
        {
            std::lock_guard<std::mutex> lk(mControlMutex);
            if (mPendingHostJsMsgs.empty()) return;
            batch.swap(mPendingHostJsMsgs);
        }
        for (auto &msg : batch) {
            if (!msg.cb) continue;
            std::vector<char *> argvPtrs;
            argvPtrs.reserve(msg.args.size());
            for (size_t i = 0; i < msg.args.size(); ++i) {
                argvPtrs.push_back(msg.hasArg[i] ? const_cast<char *>(msg.args[i].c_str()) : nullptr);
            }
            auto runInvoke = [&]() {
                msg.cb(msg.opaque, static_cast<int>(argvPtrs.size()),
                       argvPtrs.empty() ? nullptr : argvPtrs.data());
            };
            if (mSession) {
                withSessionLooperScope(mSession.get(), runInvoke);
            } else {
                runInvoke();
            }
            drainJobs();
        }
        mWindow.markDirty();
    }

    bool hasPendingServiceWork() {
        std::lock_guard<std::mutex> lk(mControlMutex);
        return !mPendingFinishedServices.empty() || !mPendingServices.empty() ||
               !mPendingProxyConnects.empty() || !mPendingServiceCommands.empty() ||
               !mPendingHostJsMsgs.empty();
    }

    void scheduleDeferredLaunchCleanup() {
        mDeferredLaunchCleanupPending = true;
        mDeferredLaunchCleanupDueMs = monotonicNowMs() + 1800;
    }

    void presentPendingPressBeforeTransition() {
        if (mBackend && mBackend->isScreenOff()) return;
        if (!mSession || !mSession->domBridge || !mSession->domBridge->hasPendingPressVisual()) return;
        if (!mSession->domBridge->activeRoot()) return;
        mSession->domBridge->ensureLayout();
        if (mWindow.canPresentFrame(monotonicNowMs())) {
            mWindow.renderAndPresent(mSession->domBridge->activeRoot());
            mWindow.flush();
            mSession->domBridge->markPressVisualPresented();
        }
    }

    JsSession *peekUnderlyingSessionForTopPanel() const {
        for (auto it = mAppBackStack.rbegin(); it != mAppBackStack.rend(); ++it) {
            if (!it->empty() && *it != mCurrentAppId) {
                if (JsSession *s = findLiveSession(*it)) {
                    if (s->domBridge && s->domBridge->activeRoot()) return s;
                }
            }
        }
        if (!mHomeAppId.empty() && mHomeAppId != mCurrentAppId) {
            if (JsSession *home = findLiveSession(mHomeAppId)) {
                if (home->domBridge && home->domBridge->activeRoot()) return home;
            }
        }
        return nullptr;
    }

    JsSession *ensureResidentTopPanelReady() {
        if (mProfile.topPanelAppId.empty()) return nullptr;
        JsSession *panelSess = findLiveSession(mProfile.topPanelAppId);
        if (!panelSess) {
            mTopPanelPrewarmPending = false;
            prewarmResidentApp(mProfile.topPanelAppId);
            panelSess = findLiveSession(mProfile.topPanelAppId);
        }
        if (!panelSess || !panelSess->domBridge || !panelSess->domBridge->activeRoot()) {
            return nullptr;
        }
        return panelSess;
    }

    void notifyBackgroundTopPanelVisibility(JsSession *panelSess, bool visible) {
        if (!panelSess || !panelSess->domBridge) return;
#if !defined(OF_DISPLAY_SHM_PROXY)
        if (panelSess->subEngine) {
            panelSess->subEngine->sendLifecycleShow(visible);
            bool dirty = false, wantNav = false, nForce = false;
            std::string toast, nApp, nPage;
            panelSess->subEngine->pollEvents(dirty, toast, wantNav, nApp, nPage, nForce);
            return;
        }
#endif
        withSessionLooperScope(panelSess, [&]() {
            if (!panelSess->appId.empty()) falcon::setJSModuleContext(panelSess->appId);
            if (visible) {
                JQuick::notifyAppLifecycle(JQuick::LifecycleOnShow, panelSess->appId);
                panelSess->domBridge->dispatchLifecycleAppShow(true);
            } else {
                panelSess->domBridge->dispatchLifecycleAppShow(false);
                JQuick::notifyAppLifecycle(JQuick::LifecycleOnHide, panelSess->appId);
            }
            if (panelSess->rtOpaque.mainLooper.get()) {
                (void)panelSess->rtOpaque.mainLooper->drainDueTasks();
            }
            drainRuntimeJobs(panelSess->rt);
            falcon::setJSModuleContext(mCurrentAppId);
        });
        if (visible && panelSess->domBridge->activeRoot()) {
            panelSess->domBridge->ensureLayout();
        }
    }

    void handlePanelPullMove(bool pullingToShow, float ly, int64_t /*eventTimeMs*/) {
        if (mProfile.topPanelAppId.empty() || (mBackend && mBackend->isScreenOff())) return;
        const float vh = static_cast<float>(std::max(1, mWindow.logicalHeight()));
        const float offsetY = std::clamp(ly - vh, -vh, 0.0f);

        if (pullingToShow) {
            if (mCurrentAppId == mProfile.topPanelAppId) return;
            JsSession *panelSess = ensureResidentTopPanelReady();
            if (!panelSess) return;
            if (!mPanelSlide.active || !mPanelSlide.pullingToShow || !mPanelSlide.notifiedPanelShow) {
                notifyBackgroundTopPanelVisibility(panelSess, true);
                mPanelSlide.notifiedPanelShow = true;
            }
            mPanelSlide.active = true;
            mPanelSlide.dragging = true;
            mPanelSlide.settling = false;
            mPanelSlide.pullingToShow = true;
            mPanelSlide.offsetY = offsetY;
            panelSess->domBridge->ensureLayout();
            mWindow.setSlideOverlay(panelSess->domBridge->activeRoot(),
                                    mPanelSlide.offsetY,
                                    panelSess->workspaceDir,
                                    panelSess->dataDir,
                                    panelSess->appId);
        } else {
            if (mCurrentAppId != mProfile.topPanelAppId) return;
            mPanelSlide.active = true;
            mPanelSlide.dragging = true;
            mPanelSlide.settling = false;
            mPanelSlide.pullingToShow = false;
            mPanelSlide.offsetY = offsetY;
            mWindow.markDirty();
        }
    }

    void handlePanelPullRelease(bool pullingToShow, float ly, float vyPxPerSec,
                                bool cancelled, int64_t eventTimeMs) {
        if (mProfile.topPanelAppId.empty()) return;
        const float vh = static_cast<float>(std::max(1, mWindow.logicalHeight()));
        const int64_t nowMs = (eventTimeMs > 0) ? eventTimeMs : monotonicNowMs();

        if (!mPanelSlide.active) {
            if (cancelled) return;
            handlePanelPullMove(pullingToShow, ly, nowMs);
            if (!mPanelSlide.active) return;
        } else {
            mPanelSlide.offsetY = std::clamp(ly - vh, -vh, 0.0f);
        }

        bool targetOpen = false;
        if (pullingToShow) {
            targetOpen = !cancelled &&
                         (vyPxPerSec > 60.0f ||
                          (vyPxPerSec >= -60.0f && mPanelSlide.offsetY > -vh * 0.55f));
        } else {
            targetOpen = cancelled ||
                         (vyPxPerSec > 60.0f ||
                          (vyPxPerSec >= -60.0f && mPanelSlide.offsetY > -vh * 0.22f));
        }

        const float targetY = targetOpen ? 0.0f : -vh;
        const float dist = std::fabs(targetY - mPanelSlide.offsetY);
        mPanelSlide.dragging = false;
        mPanelSlide.targetOpen = targetOpen;
        mPanelSlide.startOffsetY = mPanelSlide.offsetY;
        mPanelSlide.targetOffsetY = targetY;
        if (dist < 0.5f) {
            commitPanelSlideFinish();
            return;
        }

        const float speed = std::max(std::fabs(vyPxPerSec), 950.0f);
        mPanelSlide.settling = true;
        mPanelSlide.animStartMs = nowMs;
        mPanelSlide.animDurationMs =
            static_cast<int64_t>(std::clamp((dist / speed) * 1000.0f * 1.35f, 120.0f, 240.0f));
        mWindow.markDirty();
    }

    void startAutoCloseTopPanel() {
        if (mProfile.topPanelAppId.empty() || mCurrentAppId != mProfile.topPanelAppId) return;
        if (!peekUnderlyingSessionForTopPanel()) {
            launchApp(popPreviousAppOrHome(), "index", /*forceCloseCurrent=*/false, /*recordBackStack=*/false);
            return;
        }
        const float vh = static_cast<float>(std::max(1, mWindow.logicalHeight()));
        const float startY = mPanelSlide.active ? mPanelSlide.offsetY : 0.0f;
        mPanelSlide.active = true;
        mPanelSlide.dragging = false;
        mPanelSlide.settling = true;
        mPanelSlide.pullingToShow = false;
        mPanelSlide.targetOpen = false;
        mPanelSlide.offsetY = startY;
        mPanelSlide.startOffsetY = startY;
        mPanelSlide.targetOffsetY = -vh;
        mPanelSlide.animStartMs = monotonicNowMs();
        mPanelSlide.animDurationMs = 210;
        mWindow.markDirty();
    }

    void cancelPanelSlide(bool hideBackgroundPanelIfNotified = true) {
        if (!mPanelSlide.active) {
            mWindow.clearSlideOverlay();
            return;
        }
        const bool needHideBg = hideBackgroundPanelIfNotified &&
                                mPanelSlide.pullingToShow &&
                                mPanelSlide.notifiedPanelShow &&
                                !mProfile.topPanelAppId.empty() &&
                                mCurrentAppId != mProfile.topPanelAppId;
        mPanelSlide = PanelSlideState{};
        mWindow.clearSlideOverlay();
        if (needHideBg) {
            if (JsSession *panelSess = findLiveSession(mProfile.topPanelAppId)) {
                notifyBackgroundTopPanelVisibility(panelSess, false);
            }
        }
    }

    void commitPanelSlideFinish() {
        if (!mPanelSlide.active) return;
        const bool wasPullingToShow = mPanelSlide.pullingToShow;
        const bool shouldOpen = mPanelSlide.targetOpen;
        const bool hadNotifiedShow = mPanelSlide.notifiedPanelShow;
        mPanelSlide = PanelSlideState{};
        mWindow.clearSlideOverlay();
        if (wasPullingToShow) {
            if (shouldOpen && !mProfile.topPanelAppId.empty()) {
                std::string panelId, shadePage;
                if (resolveSysUiTarget("shade", false, panelId, shadePage)) {
                    launchApp(panelId, shadePage);
                } else {
                    launchApp(mProfile.topPanelAppId, "index");
                }
            } else {
                if (hadNotifiedShow && !mProfile.topPanelAppId.empty() &&
                    mCurrentAppId != mProfile.topPanelAppId) {
                    if (JsSession *panelSess = findLiveSession(mProfile.topPanelAppId)) {
                        notifyBackgroundTopPanelVisibility(panelSess, false);
                    }
                }
                mWindow.markDirty();
            }
        } else {
            if (!shouldOpen && !mProfile.topPanelAppId.empty() &&
                mCurrentAppId == mProfile.topPanelAppId) {
                launchApp(popPreviousAppOrHome(), "index",
                          /*forceCloseCurrent=*/false, /*recordBackStack=*/false);
            } else {
                mWindow.markDirty();
            }
        }
    }

    int64_t tickPanelSlide(int64_t nowMs) {
        if (!mPanelSlide.active || !mPanelSlide.settling) return -1;
        const int64_t elapsed = std::max<int64_t>(0, nowMs - mPanelSlide.animStartMs);
        const int64_t dur = std::max<int64_t>(1, mPanelSlide.animDurationMs);
        if (elapsed >= dur) {
            mPanelSlide.offsetY = mPanelSlide.targetOffsetY;
            commitPanelSlideFinish();
            return -1;
        }
        const float t = std::clamp(static_cast<float>(elapsed) / static_cast<float>(dur), 0.0f, 1.0f);
        const float inv = 1.0f - t;
        const float eased = 1.0f - inv * inv * inv; // cubic ease-out
        mPanelSlide.offsetY =
            mPanelSlide.startOffsetY + (mPanelSlide.targetOffsetY - mPanelSlide.startOffsetY) * eased;
        mWindow.markDirty();
        return 16;
    }

    bool renderOrCaptureScene(const std::string *captureOutPath) {
        openfalcon::DomBridge *fgDom = activeDom();
        if (!fgDom) return false;
        if (!captureOutPath) {
            updateKeepScreenOnState();
        }
        setCrashBreadcrumb(mCurrentAppId.c_str(), "layout");
        fgDom->ensureLayout();
        setCrashBreadcrumb(mCurrentAppId.c_str(), captureOutPath ? "capture" : "paint");

        if (mPanelSlide.active) {
            if (mPanelSlide.pullingToShow && !mProfile.topPanelAppId.empty() &&
                mCurrentAppId != mProfile.topPanelAppId) {
                bool appliedOverlay = false;
                if (JsSession *panelSess = findLiveSession(mProfile.topPanelAppId)) {
                    if (panelSess->domBridge && panelSess->domBridge->activeRoot()) {
                        panelSess->domBridge->ensureLayout();
                        mWindow.setSlideOverlay(panelSess->domBridge->activeRoot(),
                                                mPanelSlide.offsetY,
                                                panelSess->workspaceDir,
                                                panelSess->dataDir,
                                                panelSess->appId);
                        appliedOverlay = true;
                    }
                }
                if (!appliedOverlay && mWindow.hasSlideOverlay()) {
                    mWindow.clearSlideOverlay();
                }
                bool ok = true;
                if (captureOutPath) {
                    ok = mWindow.captureViewportPng(*captureOutPath, fgDom->activeRoot());
                } else {
                    mWindow.renderAndPresent(fgDom->activeRoot());
                }
                setCrashBreadcrumb(mCurrentAppId.c_str(), "idle");
                return ok;
            }
            if (!mPanelSlide.pullingToShow && !mProfile.topPanelAppId.empty() &&
                mCurrentAppId == mProfile.topPanelAppId && mSession) {
                if (JsSession *underSess = peekUnderlyingSessionForTopPanel()) {
                    underSess->domBridge->ensureLayout();
                    mWindow.setSlideOverlay(fgDom->activeRoot(),
                                            mPanelSlide.offsetY,
                                            mSession->workspaceDir,
                                            mSession->dataDir,
                                            mSession->appId);
                    mWindow.setAppWorkspace(underSess->workspaceDir,
                                            underSess->dataDir,
                                            underSess->appId);
                    bool ok = true;
                    if (captureOutPath) {
                        ok = mWindow.captureViewportPng(*captureOutPath, underSess->domBridge->activeRoot());
                    } else {
                        mWindow.renderAndPresent(underSess->domBridge->activeRoot());
                    }
                    mWindow.setAppWorkspace(mSession->workspaceDir,
                                            mSession->dataDir,
                                            mSession->appId);
                    setCrashBreadcrumb(mCurrentAppId.c_str(), "idle");
                    return ok;
                }
            }
        }

        if (mWindow.hasSlideOverlay()) {
            mWindow.clearSlideOverlay();
        }
        bool ok = true;
        if (captureOutPath) {
            ok = mWindow.captureViewportPng(*captureOutPath, fgDom->activeRoot());
        } else {
            mWindow.renderAndPresent(fgDom->activeRoot());
        }
        setCrashBreadcrumb(mCurrentAppId.c_str(), "idle");
        return ok;
    }

    bool shouldCaptureImeOcr() const {
        if (mWindow.isImeActive()) return true;
#if !defined(OF_DISPLAY_SHM_PROXY)
        if (mSession && mSession->subEngine &&
            mSession->subEngine->kind() == SubEngineKind::FlutterV1 &&
            mSession->subEngine->hasActiveTextClient()) {
            return true;
        }
#endif
        return false;
    }

    void syncImeCaptureState() {
        const bool want = shouldCaptureImeOcr();
        if (mBackend) {
            mBackend->onImeActiveChanged(want);
        }
#if !defined(OF_DISPLAY_SHM_PROXY)
        if (mProfile.quirks.useStockFalconSidecar) {
            if (want) {
                const bool sidecarAlive = (mStockSidecar && mStockSidecar->checkAlive());
                const bool heavyFg =
                    mSession && mSession->subEngine &&
                    (mSession->subEngine->kind() == SubEngineKind::FlutterV1 ||
                     mSession->subEngine->kind() == SubEngineKind::NativeGameV1);
                const long memAvailKb = readMemAvailableKB();
                const bool deferSidecarForHeavyLowMem =
                    !sidecarAlive && heavyFg && (memAvailKb >= 0 && memAvailKb < 340 * 1024);
                if (!deferSidecarForHeavyLowMem) {
                    (void)ensureStockSidecarAlive(/*waitFirstFrame=*/false);
                }
            }
            if (mStockSidecar) {
                mStockSidecar->sendSetImeCapture(want);
            }
        }
#endif
    }

    void syncImeLocalSendState(bool imeActive) {
        if (mIsSubEngine) return;
        if (imeActive) {
            if (!mImeLocalSend.isRunning()) {
                openfalcon::ime::ImeLocalSendConfig cfg;
                cfg.alias = (mProfile.shortModel.empty() ? std::string("词典笔") : mProfile.shortModel) + " 输入法";
                cfg.deviceModel = mProfile.deviceModel.empty() ? std::string("Youdao Dictionary Pen") : mProfile.deviceModel;
                cfg.port = 53317;
                cfg.enableMulticast = true;
                bool ok = mImeLocalSend.start(
                    cfg,
                    [this](const std::string &hint) {
                        postMainCallback([this, hint]() {
                            if (mWindow.isImeActive()) {
                                mWindow.setImeLocalSendHint(hint);
                            }
                        });
                    },
                    [this](const openfalcon::ime::RemoteTextPrompt &prompt) {
                        postMainCallback([this, prompt]() {
                            if (!mWindow.isImeActive()) {
                                mImeLocalSend.resolvePrompt(prompt.requestId, false);
                                return;
                            }
                            mWindow.showImeRemoteTextPrompt(
                                prompt.requestId,
                                prompt.source,
                                prompt.senderAlias,
                                prompt.text,
                                [this, reqId = prompt.requestId](bool accepted) {
                                    mImeLocalSend.resolvePrompt(reqId, accepted);
                                });
                        });
                    },
                    [this](uint64_t requestId) {
                        postMainCallback([this, requestId]() {
                            mWindow.dismissImeRemoteTextPrompt(requestId);
                        });
                    });
                if (!ok) {
                    mWindow.setImeLocalSendHint("");
                }
            }
        } else {
            mImeLocalSend.stop();
            mWindow.setImeLocalSendHint("");
        }
    }

    openfalcon::ime::ImeLocalSendReceiver mImeLocalSend;

    PanelSlideState mPanelSlide;
    bool mTopPanelPrewarmPending = false;
    int64_t mTopPanelPrewarmDueMs = 0;
#if !defined(OF_DISPLAY_SHM_PROXY)
    bool ensureStockSidecarAlive(bool waitFirstFrame) {
        if (mStockSidecar && mStockSidecar->checkAlive()) {
            if (waitFirstFrame) {
                (void)mStockSidecar->waitFirstFrameReady(1800);
            }
            return true;
        }
        if (mStockSidecar) {
            mStockSidecar->shutdown();
            mStockSidecar.reset();
        }
        auto ctrl = std::make_unique<SubEngineHostController>();
        if (!ctrl->startStockSidecar(mProfile, mModDir, mExeDir,
                                     mWindow.logicalWidth(), mWindow.logicalHeight(),
                                     mWindow.isRotated180(), waitFirstFrame)) {
            return false;
        }
        mStockSidecar = std::move(ctrl);
        if (!(mSession && mSession->isStockSidecarProxy)) {
            mStockSidecarHiddenSinceMs = monotonicNowMs();
        } else {
            mStockSidecarHiddenSinceMs = 0;
        }
        syncGuardrailPolicyToSidecar();
        if (mCachedStockAudioRoute.valid) {
            mStockSidecar->sendSetAudioRoute(
                static_cast<uint32_t>(mCachedStockAudioRoute.stockType),
                mCachedStockAudioRoute.btMac,
                mCachedStockAudioRoute.devName);
        }
        if (shouldCaptureImeOcr()) {
            mStockSidecar->sendSetImeCapture(true);
        }
        return true;
    }

    uint32_t buildStockAppPolicyBits(const std::string &appId) {
        const auto pol = openfalcon::getRuntimeGuardrailPolicy();
        const auto ov = openfalcon::getAppRuntimePolicyOverride(appId);
        const auto effMode = openfalcon::resolveEffectiveGuardrailMode(appId);
        openfalcon::MiniAppInfo info;
        bool isPreset = false;
        if (findAppFast(appId, info)) {
            isPreset = info.isSystemPreset || info.isSystem;
        }
        uint32_t bits = (static_cast<uint32_t>(effMode) & 0xFFu) |
                        ((pol.categoryFlags & 0xFFu) << 8);
        if (isPreset) bits |= 0x10000u;
        if (ov.guardrail != openfalcon::AppGuardrailChoice::Inherit) bits |= 0x20000u;
        return bits;
    }

    void syncGuardrailPolicyToSidecar() {
        if (!mStockSidecar || !mStockSidecar->checkAlive()) return;
        const auto pol = openfalcon::getRuntimeGuardrailPolicy();
        TempJsParser parser;
        std::vector<openfalcon::MiniAppInfo> allApps;
        if (parser.ctx) {
            allApps = mPkgMgr.listInstalledApps(parser.ctx, true);
        }
        std::vector<std::string> protectedList;
        std::set<std::string> protectedSet;
        if (parser.ctx) {
            protectedSet = mPkgMgr.collectProtectedPackageIds(parser.ctx);
            protectedList.assign(protectedSet.begin(), protectedSet.end());
            openfalcon::setGuardrailProtectedPackageIds(protectedList);
        }
        std::string json = "{\"presets\":[";
        bool firstP = true;
        for (const auto &pid : protectedSet) {
            std::string entry = (firstP ? std::string("") : std::string(",")) + "\"" + jsonEscapeStr(pid) + "\"";
            if (json.size() + entry.size() > 1400) break;
            json += entry;
            firstP = false;
        }
        json += "],\"ofApps\":[";
        bool firstOf = true;
        for (const auto &a : allApps) {
            if (a.isSystemPreset || a.isSystem || a.appid.empty()) continue;
            auto ofm = openfalcon::parseAppOpenFalconManifest(a.pkgDir);
            if (!shouldRouteAppToStockSidecar(a.appid, a.pkgDir, ofm)) {
                std::string entry = (firstOf ? std::string("") : std::string(",")) +
                                    "\"" + jsonEscapeStr(a.appid) + "\"";
                if (json.size() + entry.size() > 1800) break;
                json += entry;
                firstOf = false;
            }
        }
        json += "],\"overrides\":{";
        bool firstO = true;
        for (const auto &kv : pol.perApp) {
            if (kv.second.guardrail == openfalcon::AppGuardrailChoice::Inherit) continue;
            int mv = 2;
            if (kv.second.guardrail == openfalcon::AppGuardrailChoice::Off) mv = 0;
            else if (kv.second.guardrail == openfalcon::AppGuardrailChoice::Warn) mv = 1;
            std::string entry = (firstO ? std::string("") : std::string(",")) +
                                "\"" + jsonEscapeStr(kv.first) + "\":" + std::to_string(mv);
            if (json.size() + entry.size() > 1920) break;
            json += entry;
            firstO = false;
        }
        json += "}}";
        (void)mStockSidecar->sendSetGuardrailPolicy(
            static_cast<uint32_t>(pol.globalMode), pol.categoryFlags, json);
    }

    bool detectExclusiveDrmConflict(const std::string &appId,
                                    const std::string &workspaceDir,
                                    const std::string &appNameForUi,
                                    const openfalcon::AppOpenFalconManifest &ofManifest,
                                    std::string &outTitle,
                                    std::string &outDetail) const {
        if (mIsSubEngine || workspaceDir.empty()) return false;
#if !defined(OF_DISPLAY_KMS)
        if (!mProfile.quirks.useStockFalconSidecar) return false;
#endif
        if (openfalcon::resolveEffectiveGuardrailMode(appId) != openfalcon::GuardrailMode::Enforce) {
            return false;
        }
        bool isDrmTakeover = ofManifest.hasPermission("drm.exclusive");
        if (!isDrmTakeover) {
            for (const auto &cap : ofManifest.requiresCapabilities) {
                if (cap == "drm.exclusive" || cap == "display.exclusive") {
                    isDrmTakeover = true;
                    break;
                }
            }
        }
        if (!isDrmTakeover) {
            isDrmTakeover =
                (::access((workspaceDir + "/assets/browser-runtime/browser-supervisor").c_str(), F_OK) == 0) ||
                (::access((workspaceDir + "/assets/browser-runtime/pen_browser").c_str(), F_OK) == 0) ||
                (::access((workspaceDir + "/assets/scp-web-host").c_str(), F_OK) == 0) ||
                (::access((workspaceDir + "/assets/bin/retro-wrap").c_str(), F_OK) == 0) ||
                (::access((workspaceDir + "/assets/bin/gbaplayer2").c_str(), F_OK) == 0);
        }
        if (!isDrmTakeover) {
            static std::mutex sDrmScanMu;
            static std::unordered_map<std::string, bool> sDrmScanCache;
            {
                std::lock_guard<std::mutex> lk(sDrmScanMu);
                auto it = sDrmScanCache.find(workspaceDir);
                if (it != sDrmScanCache.end()) {
                    isDrmTakeover = it->second;
                    goto drm_scan_done;
                }
            }
            {
                auto elfContainsDrmTakeover = [](const std::string &path) -> bool {
                    struct stat st{};
                    if (::stat(path.c_str(), &st) != 0 || !S_ISREG(st.st_mode) ||
                        st.st_size < 64 || st.st_size > 32 * 1024 * 1024 ||
                        ::access(path.c_str(), X_OK) != 0) {
                        return false;
                    }
                    std::ifstream ifs(path, std::ios::binary);
                    if (!ifs.is_open()) return false;
                    char hdr[4] = {};
                    ifs.read(hdr, 4);
                    if (ifs.gcount() != 4 || hdr[0] != 0x7F || hdr[1] != 'E' || hdr[2] != 'L' || hdr[3] != 'F') {
                        return false;
                    }
                    ifs.seekg(0, std::ios::beg);
                    std::string buf((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
                    return buf.find("drmModeSetCrtc") != std::string::npos ||
                           buf.find("drmModeAtomicCommit") != std::string::npos ||
                           buf.find("libweston-") != std::string::npos;
                };
                const std::string assetsDir = workspaceDir + "/assets";
                if (DIR *d0 = ::opendir(assetsDir.c_str())) {
                    struct dirent *e0 = nullptr;
                    while (!isDrmTakeover && (e0 = ::readdir(d0)) != nullptr) {
                        if (e0->d_name[0] == '.') continue;
                        std::string p0 = assetsDir + "/" + e0->d_name;
                        struct stat s0{};
                        if (::stat(p0.c_str(), &s0) != 0) continue;
                        if (S_ISREG(s0.st_mode)) {
                            if (elfContainsDrmTakeover(p0)) isDrmTakeover = true;
                        } else if (S_ISDIR(s0.st_mode)) {
                            if (DIR *d1 = ::opendir(p0.c_str())) {
                                struct dirent *e1 = nullptr;
                                while (!isDrmTakeover && (e1 = ::readdir(d1)) != nullptr) {
                                    if (e1->d_name[0] == '.') continue;
                                    if (elfContainsDrmTakeover(p0 + "/" + e1->d_name)) isDrmTakeover = true;
                                }
                                ::closedir(d1);
                            }
                        }
                    }
                    ::closedir(d0);
                }
                std::lock_guard<std::mutex> lk(sDrmScanMu);
                sDrmScanCache[workspaceDir] = isDrmTakeover;
            }
        }
    drm_scan_done:
        if (!isDrmTakeover) return false;
        outTitle = "独占屏幕应用需在原厂系统运行";
        outDetail = "「" + appNameForUi + "」自带独立 DRM/Weston 显示进程，需要独占 " +
                    mProfile.display.drmDevice + "，与 OpenFalcon 合成器冲突。请在 OpenFalcon Hub 切回原厂系统后运行。";
        return true;
    }

    bool shouldRouteAppToStockSidecar(const std::string &appId,
                                      const std::string &workspaceDir,
                                      const openfalcon::AppOpenFalconManifest &ofManifest) {
        if (!mProfile.quirks.useStockFalconSidecar || mIsSubEngine || appId.empty()) return false;
        const bool isOfExclusive =
            (appId == "openpen-home" || appId == "openfalcon-sysui" || appId == "openfalcon-video" ||
             appId == "8080261207849201" ||
             workspaceDir.find("/openfalcon/") != std::string::npos ||
             !ofManifest.runtime.empty() ||
             openfalcon::isOpenFalconExclusiveManifest(appId, workspaceDir) ||
             ::access((workspaceDir + "/of_app/app.js").c_str(), R_OK) == 0 ||
             ::access((workspaceDir + "/of_app/app.js.bin").c_str(), R_OK) == 0 ||
             ::access((workspaceDir + "/of_flutter").c_str(), F_OK) == 0 ||
             ::access((workspaceDir + "/of_game").c_str(), F_OK) == 0);
        if (isOfExclusive) return false;

        openfalcon::MiniAppInfo info;
        const bool found = findAppFast(appId, info);
        const bool isSystemPreset = found && (info.isSystemPreset || info.isSystem);
        const SubEngineCandidate subCand = detectSubEngineForApp(workspaceDir, ofManifest, appId, mProfile);
        const bool requiresCompatSubEngine =
            (subCand.kind == SubEngineKind::Compat32Uclibc ||
             subCand.kind == SubEngineKind::Compat32Glibc ||
             subCand.kind == SubEngineKind::Compat64Glibc);

        // Third-party native CModule video players (shota / loli / VideoBridge) rely on
        // OpenFalcon Host's VHAL + gst_parse_launch plugin hooks (waylandsink/kmssink/appsink);
        // route them directly to OpenFalcon Host unless the user explicitly forced StockSidecar.
        if (!isSystemPreset &&
            openfalcon::getAppRuntimePolicyOverride(appId).engine == openfalcon::AppEngineChoice::Auto) {
            auto hasThirdPartyNativeVideoPlugin = [](const std::string &wsDir) -> bool {
                static std::mutex sCacheMu;
                static std::unordered_map<std::string, bool> sCache;
                if (wsDir.empty()) return false;
                {
                    std::lock_guard<std::mutex> lk(sCacheMu);
                    auto it = sCache.find(wsDir);
                    if (it != sCache.end()) return it->second;
                }
                auto scanFile = [](const std::string &p) -> bool {
                    std::ifstream ifs(p, std::ios::binary);
                    if (!ifs.is_open()) return false;
                    std::string buf((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
                    return buf.find("VideoBridge") != std::string::npos ||
                           buf.find("shota_vsink") != std::string::npos ||
                           buf.find("gst_parse_launch") != std::string::npos;
                };
                bool hit = false;
                for (const char *sub : {"", "/lib", "/libs", "/assets", "/assets/lib", "/plugins"}) {
                    std::string d = wsDir + sub;
                    DIR *dir = ::opendir(d.c_str());
                    if (!dir) continue;
                    struct dirent *ent = nullptr;
                    while ((ent = ::readdir(dir)) != nullptr) {
                        std::string nm(ent->d_name);
                        if (nm.size() > 3 && nm.compare(nm.size() - 3, 3, ".so") == 0) {
                            if (scanFile(d + "/" + nm)) {
                                hit = true;
                                break;
                            }
                        }
                    }
                    ::closedir(dir);
                    if (hit) break;
                }
                std::lock_guard<std::mutex> lk(sCacheMu);
                sCache[wsDir] = hit;
                return hit;
            };
            if (hasThirdPartyNativeVideoPlugin(workspaceDir)) {
                return false;
            }
        }

        return openfalcon::resolveEffectiveEngine(
                   appId, isSystemPreset, isOfExclusive, requiresCompatSubEngine, true) ==
               openfalcon::AppEngineChoice::StockSidecar;
    }

    void syncStockSidecarCanvas() {
        if (!mStockSidecar || !mSession || !mSession->isStockSidecarProxy ||
            !mSession->domBridge || mSession->stockCanvasNodeId <= 0) {
            return;
        }
        openfalcon::DomNode *node = mSession->domBridge->getNode(mSession->stockCanvasNodeId);
        cairo_surface_t *surf = mStockSidecar->currentSlotSurface();
        if (!node || !surf) return;
        cairo_surface_t *old = node->canvasSurface;
        node->canvasSurface = cairo_surface_reference(surf);
        ++node->canvasGen;
        if (old) cairo_surface_destroy(old);
    }

    void detachAllStockSidecarSurfaces(bool markNonHomeDestroyed) {
        auto detachSessionSurf = [&](JsSession *s) {
            if (!s || !s->isStockSidecarProxy) return;
            if (s->domBridge && s->stockCanvasNodeId > 0) {
                if (openfalcon::DomNode *node = s->domBridge->getNode(s->stockCanvasNodeId)) {
                    if (node->canvasSurface) {
                        cairo_surface_destroy(node->canvasSurface);
                        node->canvasSurface = nullptr;
                        ++node->canvasGen;
                    }
                }
            }
            if (markNonHomeDestroyed && !s->appId.empty() && s->appId != mProfile.stockHomeAppId) {
                s->stockSidecarDestroyed = true;
            }
        };
        detachSessionSurf(mSession.get());
        for (size_t i = 0; i < mBackgroundSessions.size();) {
            JsSession *bg = mBackgroundSessions[i].get();
            detachSessionSurf(bg);
            if (markNonHomeDestroyed && bg && bg->isStockSidecarProxy &&
                !bg->appId.empty() && bg->appId != mProfile.stockHomeAppId) {
                auto deadBg = std::move(mBackgroundSessions[i]);
                mBackgroundSessions.erase(mBackgroundSessions.begin() + static_cast<std::ptrdiff_t>(i));
                destroySession(std::move(deadBg), /*skipRemoteClose=*/true);
                continue;
            }
            ++i;
        }
    }

    bool hibernateStockSidecar(const char *reason, bool forceForHeavySubEngine = false) {
        if (!mStockSidecar) return false;
        if (mSession && mSession->isStockSidecarProxy) return false;
        if (isAppPlayingAudio("stock-falcon")) return false;
        if (mWindow.isImeActive() && mWindow.isImeVoiceRecording()) return false;
        if (!forceForHeavySubEngine && shouldCaptureImeOcr()) return false;

        mStockSidecarPrewarmPending = false;
        mStockSidecarHiddenSinceMs = 0;
        detachAllStockSidecarSurfaces(/*markNonHomeDestroyed=*/true);
        mStockSidecar->shutdown();
        mStockSidecar.reset();
        fprintf(stderr, "[OpenFalcon] Hibernated StockFalcon sidecar (reason=%s, MemAvailable=%ld KB)\n",
                reason ? reason : "auto", readMemAvailableKB());
        return true;
    }

    struct CachedStockAudioRoute {
        bool valid = false;
        int stockType = 0;
        std::string btMac;
        std::string devName;
    };

    std::unique_ptr<SubEngineHostController> mStockSidecar;
    bool mStockSidecarPrewarmPending = false;
    int64_t mStockSidecarPrewarmDueMs = 0;
    int64_t mStockSidecarHiddenSinceMs = 0;
    int64_t mLastBgStockCloseMs = 0;
    CachedStockAudioRoute mCachedStockAudioRoute;
    bool mStockSidecarTouchHold = false;
    bool mStockSidecarForwardedDown = false;
    float mStockSidecarHoldDownLx = 0.0f;
    float mStockSidecarHoldDownLy = 0.0f;
    int64_t mStockSidecarHoldDownMs = 0;
#endif
    bool mDeferredLaunchCleanupPending = false;
    int64_t mDeferredLaunchCleanupDueMs = 0;
    int64_t mLastIdleMemTrimMs = 0;
    int64_t mLastIdleGcMallocSize = -1;

    mutable std::mutex mControlMutex;
    uintptr_t mMainThreadId = 0;
    JQuick::sp<JQuick::Looper> mBootstrapLooper;
    JQuick::sp<JQuick::Looper> mActiveLooper;
    struct ControlSyncTask {
        std::mutex mtx;
        std::condition_variable cv;
        bool started = false;
        bool done = false;
        bool canceled = false;
        std::function<void()> work;
    };
    std::deque<std::shared_ptr<ControlSyncTask>> mPendingControlTasks;
    bool mAcceptingControlTasks = false;
    std::unordered_map<std::string, std::string> mAppDataDirCache;
    std::unordered_map<std::string, std::string> mAppAliasCache;
    std::unordered_map<std::string, std::pair<std::string, std::string>> mAppMetaCache;
    std::vector<std::function<void()>> mPendingMainCallbacks;
    std::string mCurrentAppIdCopy;
    struct LastLaunchSnapshot {
        std::string appId;
        bool bootFailed = false;
        std::string guardReason;
        std::vector<std::string> loadedPlugins;
        std::vector<std::string> failedPluginReasons;
    };
    LastLaunchSnapshot mLastLaunchSnapshot;
    std::string mPendingLaunchApp;
    std::string mPendingLaunchPage;
    bool mWakeScreenOnLaunch = false;
    bool mPendingForceCloseCurrent = false;
    std::string mLastMissingToastAppId;
    int64_t mLastMissingToastMs = 0;
    bool mPendingBackKey = false;
    std::vector<std::pair<std::string, bool>> mPendingCloseApps;
    std::vector<std::pair<std::string, std::string>> mPendingAidEvents;
    std::vector<std::string> mPendingCustomEnvKeys;
    struct PendingSvcCmd {
        std::string serviceKey;
        int32_t reqId = 0;
        std::string action;
        std::string paramsJson;
    };
    std::vector<std::string> mPendingFinishedServices;
    std::vector<std::string> mPendingServices;
    std::vector<uint64_t> mPendingProxyConnects;
    std::vector<PendingSvcCmd> mPendingServiceCommands;
    struct PendingHostJsMsg {
        void (*cb)(void *, int, char **) = nullptr;
        void *opaque = nullptr;
        std::vector<std::string> args;
        std::vector<uint8_t> hasArg;
    };
    std::vector<PendingHostJsMsg> mPendingHostJsMsgs;
    std::set<std::string> mNormalizedBootServices;
    std::set<std::string> mKeepScreenOnApps;
    int mAutoIntentChainDepth = 0;
    bool mWasScreenOff = false;
    void updateKeepScreenOnState() {
        const openfalcon::DomBridge *fgDom = activeDom();
        const bool videoPlaying = fgDom && fgDom->isPlayingVideo();
        const bool active = (!mCurrentAppId.empty() && mKeepScreenOnApps.count(mCurrentAppId) > 0) || videoPlaying;
        if (mBackend) mBackend->setAppKeepScreenOn(active);
    }
    std::string serializeDomTreeJson(openfalcon::DomBridge *dom,
                                     const std::string &appId,
                                     bool includeOverflow) {
        const int sw = mWindow.logicalWidth();
        const int sh = mWindow.logicalHeight();
        if (!dom || !dom->activeRoot()) {
            return "{\"ret\":0,\"code\":0,\"app\":\"" + jsonEscapeStr(appId) +
                   "\",\"screenWidth\":" + std::to_string(sw) +
                   ",\"screenHeight\":" + std::to_string(sh) +
                   ",\"root\":null,\"nodeCount\":0,\"overflowNodes\":[]}";
        }
        dom->ensureLayout();
        std::string out = "{\"ret\":0,\"code\":0,\"app\":\"" + jsonEscapeStr(appId) +
                          "\",\"screenWidth\":" + std::to_string(sw) +
                          ",\"screenHeight\":" + std::to_string(sh) + ",\"root\":";
        int emitted = 0;
        constexpr int kMaxNodes = 600;
        struct OverflowRec {
            int id;
            std::string tag;
            float x, y, w, h;
            std::string reason;
        };
        std::vector<OverflowRec> overflows;
        auto dumpNode = [&](auto &self, openfalcon::DomNode *n, bool insideScroller) -> void {
            if (!n || emitted >= kMaxNodes) {
                out += "null";
                return;
            }
            ++emitted;
            const auto &l = n->layout;
            const auto &s = n->style;
            char buf[384];
            snprintf(buf, sizeof(buf),
                     "{\"id\":%d,\"tag\":\"%s\",\"x\":%.1f,\"y\":%.1f,\"w\":%.1f,\"h\":%.1f,"
                     "\"cw\":%.1f,\"ch\":%.1f,\"sx\":%.1f,\"sy\":%.1f,\"fs\":%.1f,\"lh\":%.1f,"
                     "\"dir\":\"%s\",\"none\":%s,\"ov\":%s,\"clk\":%s,\"iclk\":%s",
                     n->id, jsonEscapeStr(n->tag).c_str(),
                     l.x, l.y, l.w, l.h, l.contentW, l.contentH, n->scrollX, n->scrollY,
                     s.fontSize, s.lineHeight,
                     (s.flexDirection == openfalcon::FlexDir::Row) ? "row" : "col",
                     s.displayNone ? "true" : "false",
                     s.overflowHidden ? "true" : "false",
                     n->hasEventClick ? "true" : "false",
                     n->hasEventItemClick ? "true" : "false");
            out += buf;
            if (includeOverflow && !s.displayNone && !insideScroller && overflows.size() < 64) {
                std::string reason;
                if (l.x < -1.0f) reason = "left_clip";
                else if (l.y < -1.0f) reason = "top_clip";
                else if (l.x + l.w > static_cast<float>(sw) + 1.0f) reason = "right_overflow";
                else if (l.y + l.h > static_cast<float>(sh) + 1.0f) reason = "bottom_overflow";
                if (!reason.empty()) {
                    overflows.push_back(OverflowRec{n->id, n->tag, l.x, l.y, l.w, l.h, reason});
                }
            }
            std::string txt = n->text;
            if (txt.empty() && n->attrs.count("value")) txt = n->attrs.at("value");
            if (!txt.empty()) {
                if (txt.size() > 80) {
                    size_t cut = 80;
                    while (cut > 0 && (static_cast<unsigned char>(txt[cut]) & 0xC0) == 0x80) {
                        --cut;
                    }
                    txt.resize(cut);
                }
                out += ",\"txt\":\"" + jsonEscapeStr(txt) + "\"";
            }
            if (auto itSrc = n->attrs.find("src"); itSrc != n->attrs.end() && !itSrc->second.empty()) {
                out += ",\"src\":\"" + jsonEscapeStr(itSrc->second) + "\"";
            }
            if (auto itPr = n->attrs.find("pseudoRef"); itPr != n->attrs.end() && !itPr->second.empty()) {
                out += ",\"pseudoRef\":\"" + jsonEscapeStr(itPr->second) + "\"";
            }
            const bool nextInsideScroller = insideScroller || n->tag == "scroller" || n->tag == "list";
            if (!n->children.empty() && emitted < kMaxNodes) {
                out += ",\"children\":[";
                for (size_t i = 0; i < n->children.size(); ++i) {
                    if (i > 0) out += ",";
                    if (emitted >= kMaxNodes) {
                        out += "{\"truncated\":true}";
                        break;
                    }
                    self(self, n->children[i], nextInsideScroller);
                }
                out += "]";
            }
            out += "}";
        };
        dumpNode(dumpNode, dom->activeRoot(), false);
        out += ",\"nodeCount\":" + std::to_string(emitted);
        if (includeOverflow) {
            out += ",\"overflowNodes\":[";
            for (size_t i = 0; i < overflows.size(); ++i) {
                const auto &ov = overflows[i];
                if (i > 0) out += ",";
                char obuf[256];
                snprintf(obuf, sizeof(obuf),
                         "{\"id\":%d,\"tag\":\"%s\",\"x\":%.1f,\"y\":%.1f,\"w\":%.1f,\"h\":%.1f,\"reason\":\"%s\"}",
                         ov.id, jsonEscapeStr(ov.tag).c_str(), ov.x, ov.y, ov.w, ov.h, ov.reason.c_str());
                out += obuf;
            }
            out += "]";
        }
        out += "}";
        return out;
    }
    bool mIsSubEngine = false;
    openfalcon::TouchModePref mTouchModePref = openfalcon::TouchModePref::Auto;
    openfalcon::MultiSlotTouchPipeline mSubTouchPipe;

    openfalcon::TouchProfileKind resolveEffectiveTouchProfile() const {
        if (mPanelSlide.active || mWindow.isImeActive() ||
            (!mProfile.topPanelAppId.empty() && mCurrentAppId == mProfile.topPanelAppId)) {
            return openfalcon::TouchProfileKind::Standard;
        }
        if (mTouchModePref == openfalcon::TouchModePref::Standard) {
            return openfalcon::TouchProfileKind::Standard;
        }
#if !defined(OF_DISPLAY_SHM_PROXY)
        if (mSession && mSession->subEngine) {
            const uint32_t req = mSession->subEngine->requestedTouchProfile();
            if (req == 1u) return openfalcon::TouchProfileKind::Standard;
            if (req == 2u) return openfalcon::TouchProfileKind::GameUi;
            if (req == 3u) return openfalcon::TouchProfileKind::GamePlay;
            if (mSession->subEngine->kind() == SubEngineKind::NativeGameV1) {
                return (mTouchModePref == openfalcon::TouchModePref::Game &&
                        mSession->subEngine->immersiveMode())
                           ? openfalcon::TouchProfileKind::GamePlay
                           : openfalcon::TouchProfileKind::GameUi;
            }
            if (mSession->subEngine->kind() == SubEngineKind::FlutterV1) {
                return (mTouchModePref == openfalcon::TouchModePref::Game)
                           ? openfalcon::TouchProfileKind::GameUi
                           : openfalcon::TouchProfileKind::Standard;
            }
        }
#endif
        if (openfalcon::DomBridge *d = activeDom()) {
            if (mTouchModePref == openfalcon::TouchModePref::Game || d->isImmersiveMode()) {
                return openfalcon::TouchProfileKind::GameUi;
            }
        }
        return openfalcon::TouchProfileKind::Standard;
    }

    void cancelActiveSubEngineTouches(int64_t nowMs) {
#if !defined(OF_DISPLAY_SHM_PROXY)
        mSubTouchPipe.cancelAll(nowMs, [this](openfalcon::TouchPhase ph, float x, float y, int64_t ts, uint32_t slot) {
            if (mSession && mSession->subEngine) {
                mSession->subEngine->sendTouch(ph, x, y, ts, slot);
            }
        });
#else
        (void)nowMs;
#endif
    }

    void setTouchModeOnMain(const std::string &mode) {
        mTouchModePref = openfalcon::parseTouchModePref(mode.c_str(), openfalcon::TouchModePref::Auto);
        const std::string canon = openfalcon::touchModePrefToString(mTouchModePref);
        (void)openfalcon::saveTouchModePref(canon, mProfile);
        if (mSession && mSession->domBridge) {
            mSession->domBridge->setTouchModePref(mTouchModePref);
        }
        for (const auto &bg : mBackgroundSessions) {
            if (bg && bg->domBridge) {
                bg->domBridge->setTouchModePref(mTouchModePref);
            }
        }
        mSubTouchPipe.setProfile(resolveEffectiveTouchProfile());
        mWindow.markDirty();
    }

    std::string mActiveProfilePath;
    pid_t mActiveSubEnginePid = 0;
    std::string mActiveSubEngineSockPath;
    std::atomic<bool> mPendingPkgSync{false};
    int mStockPkgObsId = 0;
    pthread_t mMainThread{};
};

} // namespace

extern "C" __attribute__((visibility("default"))) int falcon_entry(int argc, char **argv) {
#if defined(__GLIBC__) && !defined(__UCLIBC__)
#ifdef M_MMAP_THRESHOLD
    mallopt(M_MMAP_THRESHOLD, 128 * 1024);
#endif
#ifdef M_TRIM_THRESHOLD
    mallopt(M_TRIM_THRESHOLD, 64 * 1024);
#endif
#if INTPTR_MAX == INT32_MAX
#ifdef M_ARENA_MAX
    if (sysconf(_SC_NPROCESSORS_ONLN) <= 2) {
        mallopt(M_ARENA_MAX, 1);
    }
#endif
    {
        struct rlimit rl{};
        if (getrlimit(RLIMIT_STACK, &rl) == 0) {
            constexpr rlim_t kStackCap = 2 * 1024 * 1024;
            if (rl.rlim_cur == RLIM_INFINITY || rl.rlim_cur > kStackCap) {
                rl.rlim_cur = kStackCap;
                (void)setrlimit(RLIMIT_STACK, &rl);
            }
        }
    }
#endif
#endif
    g_quitSignal = 0;
    {
        const std::string crashPath = openfalcon::resolveOpenFalconRootDir() + "/last_crash.log";
        if (crashPath.size() < sizeof(g_crashLogPath)) {
            std::snprintf(g_crashLogPath, sizeof(g_crashLogPath), "%s", crashPath.c_str());
        }
    }
    setenv("LC_ALL", "zh_CN.utf8", 0);
    setenv("LANG", "zh_CN.utf8", 0);
    if (!getenv("PATH") || !getenv("PATH")[0]) {
        setenv("PATH", "/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin", 1);
    }
    if (const char *curPath = getenv("PATH")) {
        const std::string ofRoot = openfalcon::resolveOpenFalconRootDir();
        const std::string curBinDir = ofRoot + "/current/bin";
        const std::string rootBinDir = ofRoot + "/bin";
        std::string pStr(curPath);
        std::string prefix;
        if (access((curBinDir + "/miniapp_cli").c_str(), X_OK) == 0 &&
            pStr.find(curBinDir) == std::string::npos) {
            prefix += curBinDir + ":";
        }
        if (access((rootBinDir + "/of-agent").c_str(), X_OK) == 0 &&
            pStr.find(rootBinDir) == std::string::npos) {
            prefix += rootBinDir + ":";
        }
        if (!prefix.empty()) {
            pStr = prefix + pStr;
            setenv("PATH", pStr.c_str(), 1);
        }
    }
#if !defined(OF_DISPLAY_SHM_PROXY)
    {
        const std::vector<std::string> extraLibsDirs = resolveExtraLibsDirs();
        for (const auto &d : extraLibsDirs) {
            const std::string gstExtraDir = d + "/gstreamer-1.0";
            if (::access(gstExtraDir.c_str(), F_OK) == 0) {
                appendColonEnvUnique("GST_PLUGIN_PATH_1_0", gstExtraDir);
                appendColonEnvUnique("GST_PLUGIN_PATH", gstExtraDir);
            }
            appendColonEnvUnique("LD_LIBRARY_PATH", d);
        }
        if (::access("/oem/YoudaoDictPen/output/libs", F_OK) == 0) {
            appendColonEnvUnique("LD_LIBRARY_PATH", "/oem/YoudaoDictPen/output/libs");
        }
    }
#endif
    bool earlySubEngine = false;
    for (int i = 1; i < argc; ++i) {
        if (argv[i] && std::strcmp(argv[i], "--subengine") == 0) {
            earlySubEngine = true;
            break;
        }
    }
    const char *ldPreloadEnv = std::getenv("LD_PRELOAD");
    scrubStartupInheritedFds(ldPreloadEnv && ldPreloadEnv[0]);
    if (!earlySubEngine) {
        setSelfOomScoreAdj(-300);
        static std::once_flag sAtForkFlag;
        std::call_once(sAtForkFlag, []() {
            (void)::pthread_atfork(nullptr, nullptr, +[]() {
                setSelfOomScoreAdj(0);
            });
        });
    } else {
        setSelfOomScoreAdj(400);
    }

    g_quitWakeFd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    struct sigaction sa{};
    sa.sa_handler = onSignal;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = 0; // Do not set SA_RESTART so poll() wakes immediately
    sigaction(SIGINT, &sa, nullptr);
    sigaction(SIGTERM, &sa, nullptr);
    signal(SIGPIPE, SIG_IGN);
    struct sigaction crashSa{};
    crashSa.sa_sigaction = onCrashSignal;
    sigemptyset(&crashSa.sa_mask);
    crashSa.sa_flags = SA_SIGINFO | SA_RESETHAND;
    sigaction(SIGSEGV, &crashSa, nullptr);
    sigaction(SIGABRT, &crashSa, nullptr);
    sigaction(SIGBUS, &crashSa, nullptr);

#if defined(__aarch64__) || defined(__arm__)
    bool stripMode = true;
    int stripOverride = -1;
#else
    bool stripMode = false;
    int stripOverride = 0;
#endif
    std::string sockPath = "/var/run/miniapp-dbg.socket";
    std::string profilePath;
    std::string initialApp;
    std::string initialPage = "index";
    bool isSubEngine = false;

    for (int i = 1; i < argc; ++i) {
        if (!argv[i]) continue;
        std::string a = argv[i];
        if (a == "--windowed") {
            stripMode = false;
            stripOverride = 0;
        } else if (a == "--strip" || a == "--x3s-strip") {
            stripMode = true;
            stripOverride = 1;
        } else if (a == "--subengine") {
            isSubEngine = true;
        } else if (a == "--profile" && i + 1 < argc) profilePath = argv[++i];
        else if (a == "--socket" && i + 1 < argc) sockPath = argv[++i];
        else if (a == "--app" && i + 1 < argc) initialApp = argv[++i];
        else if (a == "--page" && i + 1 < argc) initialPage = argv[++i];
    }
    if (isSubEngine) {
        (void)::setpgid(0, 0);
    }
    if (const char *envWin = getenv("OPENFALCON_WINDOWED")) {
        if (strcmp(envWin, "1") == 0) {
            stripMode = false;
            stripOverride = 0;
        } else if (strcmp(envWin, "0") == 0) {
            stripMode = true;
            stripOverride = 1;
        }
    }
    if (const char *envSock = getenv("OPENFALCON_SOCKET")) {
        if (envSock[0]) sockPath = envSock;
    }
    if (const char *envApp = getenv("OPENFALCON_BOOT_APP")) {
        if (envApp[0] && initialApp.empty()) initialApp = envApp;
    }

    RuntimeHost host;
    if (!host.init(stripMode, sockPath, profilePath, stripOverride, initialApp, initialPage, isSubEngine)) {
        return 1;
    }
    host.runLoop();
    host.shutdown();
    if (g_quitWakeFd >= 0) {
        close(g_quitWakeFd);
        g_quitWakeFd = -1;
    }
    fflush(stdout);
    fflush(stderr);
    _exit(0);
}

#if !defined(OF_TARGET_LIBFALCON_SO)
int main(int argc, char **argv) {
    return falcon_entry(argc, argv);
}
#endif
