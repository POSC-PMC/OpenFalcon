// SPDX-License-Identifier: MIT
#include "crash_diagnostics.h"
#include "jquick/jquick_abi.h"

#include <atomic>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <dirent.h>
#include <dlfcn.h>
#if __has_include(<execinfo.h>)
#include <execinfo.h>
#define OF_HAS_EXECINFO 1
#else
#define OF_HAS_EXECINFO 0
#endif
#include <fcntl.h>
#if defined(__GLIBC__) && !defined(__UCLIBC__)
#include <malloc.h>
#endif
#include <pthread.h>
#include <string>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <ucontext.h>
#include <unistd.h>
#include <vector>

namespace openfalcon::runtime_internal {

void trimProcessHeap() {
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

void setCrashBreadcrumb(const char *appId, const char *phase, const char *detail) {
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


} // namespace openfalcon::runtime_internal
