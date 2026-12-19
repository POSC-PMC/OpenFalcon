// SPDX-License-Identifier: MIT
// Compatibility shims when cross-compiling with modern GCC/glibc headers
// against Buildroot glibc <= 2.29 / GLIBCXX <= 3.4.27 (OF_GLIBC_COMPAT_229, e.g. Youdao P5/X3S/X3)
// or Buildroot glibc <= 2.36 / GLIBCXX <= 3.4.29 (OF_GLIBC_COMPAT_236, e.g. Youdao X7 Pro).

#if defined(OF_GLIBC_COMPAT_229) || defined(OF_GLIBC_COMPAT_236)

#include <cerrno>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <exception>
#include <new>
#include <pthread.h>
#include <sys/stat.h>

extern "C" {

#if defined(OF_GLIBC_COMPAT_229)
#if defined(__aarch64__)
// Pin glibc 2.29+ double math symbols back to GLIBC_2.17 so p5-stock binaries also run on glibc 2.27 targets (e.g. Youdao X3).
__asm__(".symver __of_glibc217_exp, exp@GLIBC_2.17");
__asm__(".symver __of_glibc217_log, log@GLIBC_2.17");
__asm__(".symver __of_glibc217_log2, log2@GLIBC_2.17");
__asm__(".symver __of_glibc217_pow, pow@GLIBC_2.17");
extern double __of_glibc217_exp(double x) noexcept;
extern double __of_glibc217_log(double x) noexcept;
extern double __of_glibc217_log2(double x) noexcept;
extern double __of_glibc217_pow(double x, double y) noexcept;

__attribute__((visibility("hidden"))) double exp(double x) noexcept {
    return __of_glibc217_exp(x);
}

__attribute__((visibility("hidden"))) double log(double x) noexcept {
    return __of_glibc217_log(x);
}

__attribute__((visibility("hidden"))) double log2(double x) noexcept {
    return __of_glibc217_log2(x);
}

__attribute__((visibility("hidden"))) double pow(double x, double y) noexcept {
    return __of_glibc217_pow(x, y);
}
#endif // __aarch64__

#ifndef _STAT_VER_LINUX
#if defined(__aarch64__) || defined(__riscv)
#define _STAT_VER_LINUX 0
#elif defined(__x86_64__)
#define _STAT_VER_LINUX 1
#elif defined(__arm__)
#define _STAT_VER_LINUX 3
#else
#define _STAT_VER_LINUX 0
#endif
#endif

extern int __xstat(int ver, const char *path, struct stat *buf);
extern int __fxstat(int ver, int fd, struct stat *buf);
extern int __lxstat(int ver, const char *path, struct stat *buf);
extern int __fxstatat(int ver, int dirfd, const char *path, struct stat *buf, int flags);
extern int __xstat64(int ver, const char *path, struct stat64 *buf);
extern int __fxstat64(int ver, int fd, struct stat64 *buf);
extern int __lxstat64(int ver, const char *path, struct stat64 *buf);

__attribute__((visibility("hidden"))) int stat(const char *path, struct stat *buf) noexcept {
    return __xstat(_STAT_VER_LINUX, path, buf);
}

__attribute__((visibility("hidden"))) int fstat(int fd, struct stat *buf) noexcept {
    return __fxstat(_STAT_VER_LINUX, fd, buf);
}

__attribute__((visibility("hidden"))) int lstat(const char *path, struct stat *buf) noexcept {
    return __lxstat(_STAT_VER_LINUX, path, buf);
}

__attribute__((visibility("hidden"))) int fstatat(int dirfd, const char *path, struct stat *buf, int flags) noexcept {
    return __fxstatat(_STAT_VER_LINUX, dirfd, path, buf, flags);
}

__attribute__((visibility("hidden"))) int stat64(const char *path, struct stat64 *buf) noexcept {
    return __xstat64(_STAT_VER_LINUX, path, buf);
}

__attribute__((visibility("hidden"))) int fstat64(int fd, struct stat64 *buf) noexcept {
    return __fxstat64(_STAT_VER_LINUX, fd, buf);
}

__attribute__((visibility("hidden"))) int lstat64(const char *path, struct stat64 *buf) noexcept {
    return __lxstat64(_STAT_VER_LINUX, path, buf);
}
#endif // OF_GLIBC_COMPAT_229

// Redirect C23 strto* / *scanf wrappers introduced in glibc 2.38 headers to glibc 2.17 base symbols
extern long __real_strtol(const char *nptr, char **endptr, int base) __asm__("strtol");
extern unsigned long __real_strtoul(const char *nptr, char **endptr, int base) __asm__("strtoul");
extern long long __real_strtoll(const char *nptr, char **endptr, int base) __asm__("strtoll");
extern unsigned long long __real_strtoull(const char *nptr, char **endptr, int base) __asm__("strtoull");
extern int __real_vsscanf(const char *str, const char *fmt, va_list ap) __asm__("vsscanf");
extern int __real_vfscanf(FILE *stream, const char *fmt, va_list ap) __asm__("vfscanf");

__attribute__((visibility("hidden"))) long __isoc23_strtol(const char *nptr, char **endptr, int base) noexcept {
    return __real_strtol(nptr, endptr, base);
}

__attribute__((visibility("hidden"))) unsigned long __isoc23_strtoul(const char *nptr, char **endptr, int base) noexcept {
    return __real_strtoul(nptr, endptr, base);
}

__attribute__((visibility("hidden"))) long long __isoc23_strtoll(const char *nptr, char **endptr, int base) noexcept {
    return __real_strtoll(nptr, endptr, base);
}

__attribute__((visibility("hidden"))) unsigned long long __isoc23_strtoull(const char *nptr, char **endptr, int base) noexcept {
    return __real_strtoull(nptr, endptr, base);
}

__attribute__((visibility("hidden"))) int __isoc23_sscanf(const char *str, const char *fmt, ...) noexcept {
    va_list ap;
    va_start(ap, fmt);
    int r = __real_vsscanf(str, fmt, ap);
    va_end(ap);
    return r;
}

__attribute__((visibility("hidden"))) int __isoc23_fscanf(FILE *stream, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    int r = __real_vfscanf(stream, fmt, ap);
    va_end(ap);
    return r;
}

#if defined(OF_GLIBC_COMPAT_229)
// GCC 12+ <ext/atomicity.h> checks __libc_single_threaded (glibc 2.32+).
// Keeping it 0 forces thread-safe atomic reference counting everywhere.
__attribute__((visibility("hidden"))) char __libc_single_threaded = 0;

// GCC 11+ std::condition_variable::wait_for calls pthread_cond_clockwait (glibc 2.30+).
// Convert CLOCK_MONOTONIC deadlines into equivalent CLOCK_REALTIME deadlines for glibc <= 2.29.
__attribute__((visibility("hidden"))) int pthread_cond_clockwait(
    pthread_cond_t *cond,
    pthread_mutex_t *mutex,
    clockid_t clock_id,
    const struct timespec *abstime) {
    if (!abstime) return EINVAL;
    if (clock_id == CLOCK_REALTIME) {
        return pthread_cond_timedwait(cond, mutex, abstime);
    }
    struct timespec monoNow{};
    struct timespec realNow{};
    clock_gettime(clock_id, &monoNow);
    clock_gettime(CLOCK_REALTIME, &realNow);

    int64_t diffSec = static_cast<int64_t>(abstime->tv_sec) - static_cast<int64_t>(monoNow.tv_sec);
    int64_t diffNsec = static_cast<int64_t>(abstime->tv_nsec) - static_cast<int64_t>(monoNow.tv_nsec);
    if (diffNsec < 0) {
        diffSec -= 1;
        diffNsec += 1000000000LL;
    }
    if (diffSec < 0) {
        return pthread_cond_timedwait(cond, mutex, &realNow);
    }
    struct timespec target{};
    target.tv_sec = realNow.tv_sec + static_cast<time_t>(diffSec);
    int64_t nsec = static_cast<int64_t>(realNow.tv_nsec) + diffNsec;
    if (nsec >= 1000000000LL) {
        target.tv_sec += 1;
        nsec -= 1000000000LL;
    }
    target.tv_nsec = static_cast<long>(nsec);
    return pthread_cond_timedwait(cond, mutex, &target);
}
#endif // OF_GLIBC_COMPAT_229

// GCC 14+ emits __cxa_call_terminate (CXXABI_1.3.15) inside throwing destructors / noexcept paths.
extern void *__cxa_begin_catch(void *) noexcept;
[[noreturn]] void __cxa_call_terminate(void *ue_header) noexcept {
    __cxa_begin_catch(ue_header);
    std::terminate();
}
__asm__(".hidden __cxa_call_terminate");

#if defined(OF_GLIBC_COMPAT_229) && defined(OF_GLIBC_COMPAT_229_WRAP_START_MAIN)
// Host glibc >= 2.34 Scrt1.o passes init=NULL to __libc_start_main, expecting glibc 2.34+
// to run DT_INIT_ARRAY internally. On glibc <= 2.33 (e.g. P5 glibc 2.29), __libc_start_main
// only runs static constructors via the `init` callback. Supply a hidden csu_init bridge
// (which glibc >= 2.34 also honors without double-running DT_INIT_ARRAY).
typedef void (*OfInitArrayFn)(int, char **, char **);
extern void _init(void);
extern OfInitArrayFn __preinit_array_start[] __attribute__((visibility("hidden")));
extern OfInitArrayFn __preinit_array_end[] __attribute__((visibility("hidden")));
extern OfInitArrayFn __init_array_start[] __attribute__((visibility("hidden")));
extern OfInitArrayFn __init_array_end[] __attribute__((visibility("hidden")));

__attribute__((visibility("hidden"))) void __of_glibc229_csu_init(int argc, char **argv, char **envp) {
    static bool s_inited = false;
    if (s_inited) return;
    s_inited = true;
    const size_t preCount = static_cast<size_t>(__preinit_array_end - __preinit_array_start);
    for (size_t i = 0; i < preCount; ++i) {
        if (__preinit_array_start[i]) __preinit_array_start[i](argc, argv, envp);
    }
    _init();
    const size_t initCount = static_cast<size_t>(__init_array_end - __init_array_start);
    for (size_t i = 0; i < initCount; ++i) {
        if (__init_array_start[i]) __init_array_start[i](argc, argv, envp);
    }
}

extern int __real___libc_start_main(
    int (*main_fn)(int, char **, char **),
    int argc,
    char **ubp_av,
    void (*init_fn)(int, char **, char **),
    void (*fini_fn)(void),
    void (*rtld_fini_fn)(void),
    void *stack_end);

__attribute__((visibility("hidden"))) int __wrap___libc_start_main(
    int (*main_fn)(int, char **, char **),
    int argc,
    char **ubp_av,
    void (*init_fn)(int, char **, char **),
    void (*fini_fn)(void),
    void (*rtld_fini_fn)(void),
    void *stack_end) {
    if (!init_fn) {
        init_fn = &__of_glibc229_csu_init;
    }
    return __real___libc_start_main(main_fn, argc, ubp_av, init_fn, fini_fn, rtld_fini_fn, stack_end);
}
#endif // OF_GLIBC_COMPAT_229 && OF_GLIBC_COMPAT_229_WRAP_START_MAIN

} // extern "C"

namespace std {

#if defined(OF_GLIBC_COMPAT_229)
__attribute__((visibility("hidden"), noreturn)) void __throw_bad_array_new_length() {
    throw bad_array_new_length();
}
#endif

[[noreturn]] void __glibcxx_assert_fail(
    const char *file, int line, const char *function, const char *condition) noexcept {
    fprintf(stderr, "[libstdc++ assert] %s:%d (%s): %s\n",
            file ? file : "?", line, function ? function : "?", condition ? condition : "?");
    abort();
}

} // namespace std

// Force STV_HIDDEN in ELF symbol table without triggering -Wattributes against <bits/c++config.h>
__asm__(".hidden _ZSt21__glibcxx_assert_failPKciS0_S0_");

#endif // OF_GLIBC_COMPAT_229 || OF_GLIBC_COMPAT_236
