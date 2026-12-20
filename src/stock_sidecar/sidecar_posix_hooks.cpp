// SPDX-License-Identifier: MIT
#include "sidecar_internal.h"

using namespace openfalcon::sidecar_internal;

// --- LD_PRELOAD libc & Stock Falcon Interpositions ---

extern "C" int bind(int sockfd, const struct sockaddr *addr, socklen_t addrlen) {
    static auto orig = reinterpret_cast<BindFn>(::dlsym(RTLD_NEXT, "bind"));
    if (!orig) {
        errno = ENOSYS;
        return -1;
    }
    bool redirected = false;
    socklen_t newLen = addrlen;
    struct sockaddr_un redir = makeRedirectedUnixAddr(addr, addrlen, redirected, newLen);
    if (redirected) {
        return orig(sockfd, reinterpret_cast<const struct sockaddr *>(&redir), newLen);
    }
    return orig(sockfd, addr, addrlen);
}

extern "C" int connect(int sockfd, const struct sockaddr *addr, socklen_t addrlen) {
    static auto orig = reinterpret_cast<ConnectFn>(::dlsym(RTLD_NEXT, "connect"));
    if (!orig) {
        errno = ENOSYS;
        return -1;
    }
    bool redirected = false;
    socklen_t newLen = addrlen;
    struct sockaddr_un redir = makeRedirectedUnixAddr(addr, addrlen, redirected, newLen);
    if (redirected) {
        return orig(sockfd, reinterpret_cast<const struct sockaddr *>(&redir), newLen);
    }
    return orig(sockfd, addr, addrlen);
}

extern "C" int unlink(const char *pathname) {
    static auto orig = reinterpret_cast<UnlinkFn>(::dlsym(RTLD_NEXT, "unlink"));
    if (!orig) {
        errno = ENOSYS;
        return -1;
    }
    const char *effPath = maybeRedirectDbgPath(pathname);
    if (!t_inGuardHook && g_sidecarEnabled && effPath && effPath == pathname) {
        GuardHookScope scope;
        if (!checkSidecarPathMutationHook(pathname, AT_FDCWD, "unlink")) {
            errno = EACCES;
            return -1;
        }
    }
    return orig(effPath);
}

extern "C" int unlinkat(int dirfd, const char *pathname, int flags) {
    static auto orig = reinterpret_cast<UnlinkatFn>(::dlsym(RTLD_NEXT, "unlinkat"));
    if (!orig) {
        errno = ENOSYS;
        return -1;
    }
    const char *effPath = maybeRedirectDbgPath(pathname);
    if (!t_inGuardHook && g_sidecarEnabled && effPath && effPath == pathname) {
        GuardHookScope scope;
        if (!checkSidecarPathMutationHook(pathname, dirfd, "unlinkat")) {
            errno = EACCES;
            return -1;
        }
    }
    return orig(dirfd, effPath, flags);
}

extern "C" int remove(const char *pathname) {
    static auto orig = reinterpret_cast<RemoveFn>(::dlsym(RTLD_NEXT, "remove"));
    if (!orig) {
        errno = ENOSYS;
        return -1;
    }
    const char *effPath = maybeRedirectDbgPath(pathname);
    if (!t_inGuardHook && g_sidecarEnabled && effPath && effPath == pathname) {
        GuardHookScope scope;
        if (!checkSidecarPathMutationHook(pathname, AT_FDCWD, "remove")) {
            errno = EACCES;
            return -1;
        }
    }
    return orig(effPath);
}

extern "C" int rename(const char *oldpath, const char *newpath) {
    static auto orig = reinterpret_cast<RenameFn>(::dlsym(RTLD_NEXT, "rename"));
    if (!orig) {
        errno = ENOSYS;
        return -1;
    }
    if (!t_inGuardHook && g_sidecarEnabled) {
        GuardHookScope scope;
        if (!checkSidecarPathMutationHook(oldpath, AT_FDCWD, "rename") ||
            !checkSidecarPathMutationHook(newpath, AT_FDCWD, "rename")) {
            errno = EACCES;
            return -1;
        }
    }
    return orig(oldpath, newpath);
}

extern "C" int mkdir(const char *pathname, mode_t mode) {
    static auto orig = reinterpret_cast<MkdirFn>(::dlsym(RTLD_NEXT, "mkdir"));
    if (!orig) {
        errno = ENOSYS;
        return -1;
    }
    if (!t_inGuardHook && g_sidecarEnabled && pathname) {
        GuardHookScope scope;
        if (!checkSidecarPathMutationHook(pathname, AT_FDCWD, "mkdir")) {
            errno = EACCES;
            return -1;
        }
    }
    return orig(pathname, mode);
}

extern "C" int rmdir(const char *pathname) {
    static auto orig = reinterpret_cast<RmdirFn>(::dlsym(RTLD_NEXT, "rmdir"));
    if (!orig) {
        errno = ENOSYS;
        return -1;
    }
    if (!t_inGuardHook && g_sidecarEnabled && pathname) {
        GuardHookScope scope;
        if (!checkSidecarPathMutationHook(pathname, AT_FDCWD, "rmdir")) {
            errno = EACCES;
            return -1;
        }
    }
    return orig(pathname);
}

extern "C" int open(const char *pathname, int flags, ...) {
    static auto orig = reinterpret_cast<OpenFn>(::dlsym(RTLD_NEXT, "open"));
    if (!orig) {
        errno = ENOSYS;
        return -1;
    }
    mode_t mode = 0;
    bool hasMode = ((flags & O_CREAT) != 0);
#ifdef O_TMPFILE
    if ((flags & O_TMPFILE) == O_TMPFILE) hasMode = true;
#endif
    if (hasMode) {
        va_list ap;
        va_start(ap, flags);
        mode = static_cast<mode_t>(va_arg(ap, int));
        va_end(ap);
    }
    if (!t_inGuardHook && g_sidecarEnabled && pathname &&
        (flags & (O_WRONLY | O_RDWR | O_CREAT | O_TRUNC)) != 0) {
        GuardHookScope scope;
        if (!checkSidecarPathMutationHook(pathname, AT_FDCWD, "open")) {
            errno = EACCES;
            return -1;
        }
    }
    if (!t_inGuardHook && g_displayMode != SidecarDisplayMode::Wayland) {
        GuardHookScope scope;
        int vfd = openVirtualSidecarDevice(pathname, flags);
        if (vfd != -2) return vfd;
    }
    return hasMode ? orig(pathname, flags, mode) : orig(pathname, flags);
}

extern "C" int open64(const char *pathname, int flags, ...) {
    static auto orig = reinterpret_cast<OpenFn>(::dlsym(RTLD_NEXT, "open64"));
    if (!orig) {
        orig = reinterpret_cast<OpenFn>(::dlsym(RTLD_NEXT, "open"));
    }
    if (!orig) {
        errno = ENOSYS;
        return -1;
    }
    mode_t mode = 0;
    bool hasMode = ((flags & O_CREAT) != 0);
#ifdef O_TMPFILE
    if ((flags & O_TMPFILE) == O_TMPFILE) hasMode = true;
#endif
    if (hasMode) {
        va_list ap;
        va_start(ap, flags);
        mode = static_cast<mode_t>(va_arg(ap, int));
        va_end(ap);
    }
    if (!t_inGuardHook && g_sidecarEnabled && pathname &&
        (flags & (O_WRONLY | O_RDWR | O_CREAT | O_TRUNC)) != 0) {
        GuardHookScope scope;
        if (!checkSidecarPathMutationHook(pathname, AT_FDCWD, "open64")) {
            errno = EACCES;
            return -1;
        }
    }
    if (!t_inGuardHook && g_displayMode != SidecarDisplayMode::Wayland) {
        GuardHookScope scope;
        int vfd = openVirtualSidecarDevice(pathname, flags);
        if (vfd != -2) return vfd;
    }
    return hasMode ? orig(pathname, flags, mode) : orig(pathname, flags);
}

extern "C" int openat(int dirfd, const char *pathname, int flags, ...) {
    static auto orig = reinterpret_cast<OpenatFn>(::dlsym(RTLD_NEXT, "openat"));
    if (!orig) {
        errno = ENOSYS;
        return -1;
    }
    mode_t mode = 0;
    bool hasMode = ((flags & O_CREAT) != 0);
#ifdef O_TMPFILE
    if ((flags & O_TMPFILE) == O_TMPFILE) hasMode = true;
#endif
    if (hasMode) {
        va_list ap;
        va_start(ap, flags);
        mode = static_cast<mode_t>(va_arg(ap, int));
        va_end(ap);
    }
    if (!t_inGuardHook && g_sidecarEnabled && pathname &&
        (flags & (O_WRONLY | O_RDWR | O_CREAT | O_TRUNC)) != 0) {
        GuardHookScope scope;
        if (!checkSidecarPathMutationHook(pathname, dirfd, "openat")) {
            errno = EACCES;
            return -1;
        }
    }
    if (!t_inGuardHook && g_displayMode != SidecarDisplayMode::Wayland &&
        (dirfd == AT_FDCWD || (pathname && pathname[0] == '/'))) {
        GuardHookScope scope;
        int vfd = openVirtualSidecarDevice(pathname, flags);
        if (vfd != -2) return vfd;
    }
    return hasMode ? orig(dirfd, pathname, flags, mode) : orig(dirfd, pathname, flags);
}

extern "C" int close(int fd) {
    static auto orig = reinterpret_cast<CloseFn>(::dlsym(RTLD_NEXT, "close"));
    if (!orig) {
        errno = ENOSYS;
        return -1;
    }
    int writeFdToClose = -1;
    if (isSidecarOwner() && g_displayMode != SidecarDisplayMode::Wayland && fd >= 0) {
        writeFdToClose = closeVirtualSidecarFd(fd);
    }
    int rc = orig(fd);
    if (writeFdToClose >= 0) {
        (void)orig(writeFdToClose);
    }
    return rc;
}

extern "C" int system(const char *command) {
    static auto orig = reinterpret_cast<SystemFn>(::dlsym(RTLD_NEXT, "system"));
    if (!orig) {
        errno = ENOSYS;
        return -1;
    }
    if (!t_inGuardHook && g_sidecarEnabled && command && command[0]) {
        GuardHookScope scope;
        EffectiveSidecarPolicy eff = querySidecarPolicy();
        if (eff.mode != 0 || eff.presetOnlyOpenFalconGuard) {
            std::string san, cat, reason;
            SidecarCmdVerdict v = evaluateSidecarCommand(command, eff, san, cat, reason);
            if (v != SidecarCmdVerdict::Allow) {
                const bool enforcing = eff.presetOnlyOpenFalconGuard || (eff.mode == 2);
                reportSidecarGuardrail(eff.appId,
                                       enforcing ? ((v == SidecarCmdVerdict::Sanitize) ? 1 : 0) : 2,
                                       cat, "system", sidecarTruncate(command, 140), reason);
                if (enforcing) {
                    if (v == SidecarCmdVerdict::Sanitize) {
                        if (san == ":") return 0;
                        return orig(san.c_str());
                    }
                    errno = EPERM;
                    return -1;
                }
            }
        }
    }
    return orig(command);
}

extern "C" FILE *popen(const char *command, const char *type) {
    static auto orig = reinterpret_cast<PopenFn>(::dlsym(RTLD_NEXT, "popen"));
    if (!orig) {
        errno = ENOSYS;
        return nullptr;
    }
    if (!t_inGuardHook && g_sidecarEnabled && command && command[0]) {
        GuardHookScope scope;
        EffectiveSidecarPolicy eff = querySidecarPolicy();
        if (eff.mode != 0 || eff.presetOnlyOpenFalconGuard) {
            std::string san, cat, reason;
            SidecarCmdVerdict v = evaluateSidecarCommand(command, eff, san, cat, reason);
            if (v != SidecarCmdVerdict::Allow) {
                const bool enforcing = eff.presetOnlyOpenFalconGuard || (eff.mode == 2);
                reportSidecarGuardrail(eff.appId,
                                       enforcing ? ((v == SidecarCmdVerdict::Sanitize) ? 1 : 0) : 2,
                                       cat, "popen", sidecarTruncate(command, 140), reason);
                if (enforcing) {
                    if (v == SidecarCmdVerdict::Sanitize) {
                        return orig(san.c_str(), type ? type : "r");
                    }
                    errno = EPERM;
                    return nullptr;
                }
            }
        }
    }
    return orig(command, type);
}

namespace {

std::string joinExecArgs(const char *file, char *const argv[]) {
    std::string out = file ? std::string(file) : std::string();
    if (argv) {
        for (int i = 1; argv[i] != nullptr && i < 32; ++i) {
            out.push_back(' ');
            out += argv[i];
        }
    }
    return out;
}

bool checkSidecarExecHook(const char *file, char *const argv[], const char *apiName) {
    if (t_inGuardHook || !g_sidecarEnabled || !file) return true;
    GuardHookScope scope;
    EffectiveSidecarPolicy eff = querySidecarPolicy();
    if (eff.mode == 0 && !eff.presetOnlyOpenFalconGuard) return true;
    std::string joined = joinExecArgs(file, argv);
    std::string san, cat, reason;
    SidecarCmdVerdict v = evaluateSidecarCommand(joined, eff, san, cat, reason);
    if (v == SidecarCmdVerdict::Allow) return true;
    const bool enforcing = eff.presetOnlyOpenFalconGuard || (eff.mode == 2);
    reportSidecarGuardrail(eff.appId, enforcing ? 0 : 2, cat, apiName, sidecarTruncate(joined, 140), reason);
    return !enforcing;
}

} // namespace

extern "C" int execve(const char *pathname, char *const argv[], char *const envp[]) {
    static auto orig = reinterpret_cast<ExecveFn>(::dlsym(RTLD_NEXT, "execve"));
    if (!orig) {
        errno = ENOSYS;
        return -1;
    }
    if (!checkSidecarExecHook(pathname, argv, "execve")) {
        errno = EPERM;
        return -1;
    }
    return orig(pathname, argv, envp);
}

extern "C" int execv(const char *pathname, char *const argv[]) {
    static auto orig = reinterpret_cast<ExecvFn>(::dlsym(RTLD_NEXT, "execv"));
    if (!orig) {
        errno = ENOSYS;
        return -1;
    }
    if (!checkSidecarExecHook(pathname, argv, "execv")) {
        errno = EPERM;
        return -1;
    }
    return orig(pathname, argv);
}

extern "C" int execvp(const char *file, char *const argv[]) {
    static auto orig = reinterpret_cast<ExecvFn>(::dlsym(RTLD_NEXT, "execvp"));
    if (!orig) {
        errno = ENOSYS;
        return -1;
    }
    if (!checkSidecarExecHook(file, argv, "execvp")) {
        errno = EPERM;
        return -1;
    }
    return orig(file, argv);
}

extern "C" int ioctl(int fd, unsigned long request, ...) {
    static auto orig = reinterpret_cast<IoctlFn>(::dlsym(RTLD_NEXT, "ioctl"));
    if (!orig) {
        errno = ENOSYS;
        return -1;
    }
    va_list ap;
    va_start(ap, request);
    void *argPtr = va_arg(ap, void *);
    va_end(ap);

    if (!t_inGuardHook && isSidecarOwner()) {
        if (g_displayMode != SidecarDisplayMode::Wayland) {
            int vrc = handleVirtualFbEvdevIoctl(fd, request, argPtr);
            if (vrc != -2) return vrc;
        }
        if (request == static_cast<unsigned long>(EVIOCGRAB) ||
            request == static_cast<unsigned long>(DRM_IOCTL_SET_MASTER)) {
            GuardHookScope scope;
            EffectiveSidecarPolicy eff = querySidecarPolicy();
            if (!eff.presetOnlyOpenFalconGuard && eff.mode != 0) {
                if (request == static_cast<unsigned long>(EVIOCGRAB) &&
                    argPtr != nullptr &&
                    (eff.flags & kGuardProtectInputGrab) != 0) {
                    const bool enforcing = (eff.mode == 2);
                    reportSidecarGuardrail(eff.appId, enforcing ? 1 : 2, "input_grab", "ioctl",
                                           "EVIOCGRAB", "Neutralized exclusive evdev grab inside Stock Sidecar");
                    if (enforcing) return 0;
                } else if (request == static_cast<unsigned long>(DRM_IOCTL_SET_MASTER) &&
                           (eff.flags & kGuardProtectDisplayHijack) != 0) {
                    const bool enforcing = (eff.mode == 2);
                    reportSidecarGuardrail(eff.appId, enforcing ? 0 : 2, "drm_hijack", "ioctl",
                                           "DRM_IOCTL_SET_MASTER", "Denied DRM master takeover inside Stock Sidecar");
                    if (enforcing) {
                        errno = EACCES;
                        return -1;
                    }
                }
            }
        }
    }
    return orig(fd, request, argPtr);
}

extern "C" int __xstat(int ver, const char *path, struct stat *statbuf) {
    static auto orig = reinterpret_cast<XstatFn>(::dlsym(RTLD_NEXT, "__xstat"));
    const char *effPath = maybeRedirectDbgPath(path);
    if (orig) return orig(ver, effPath, statbuf);
    static auto origStat = reinterpret_cast<StatFn>(::dlsym(RTLD_NEXT, "stat"));
    if (origStat) return origStat(effPath, statbuf);
#ifdef SYS_newfstatat
    return static_cast<int>(::syscall(SYS_newfstatat, AT_FDCWD, effPath, statbuf, 0));
#else
    errno = ENOSYS;
    return -1;
#endif
}

extern "C" int __xstat64(int ver, const char *path, struct stat64 *statbuf) {
    static auto orig = reinterpret_cast<Xstat64Fn>(::dlsym(RTLD_NEXT, "__xstat64"));
    const char *effPath = maybeRedirectDbgPath(path);
    if (orig) return orig(ver, effPath, statbuf);
    static auto origStat64 = reinterpret_cast<Stat64Fn>(::dlsym(RTLD_NEXT, "stat64"));
    if (origStat64) return origStat64(effPath, statbuf);
#ifdef SYS_newfstatat
    return static_cast<int>(::syscall(SYS_newfstatat, AT_FDCWD, effPath, statbuf, 0));
#else
    errno = ENOSYS;
    return -1;
#endif
}

extern "C" int __lxstat(int ver, const char *path, struct stat *statbuf) {
    static auto orig = reinterpret_cast<XstatFn>(::dlsym(RTLD_NEXT, "__lxstat"));
    const char *effPath = maybeRedirectDbgPath(path);
    if (orig) return orig(ver, effPath, statbuf);
    static auto origLstat = reinterpret_cast<StatFn>(::dlsym(RTLD_NEXT, "lstat"));
    if (origLstat) return origLstat(effPath, statbuf);
#ifdef SYS_newfstatat
    return static_cast<int>(::syscall(SYS_newfstatat, AT_FDCWD, effPath, statbuf, AT_SYMLINK_NOFOLLOW));
#else
    errno = ENOSYS;
    return -1;
#endif
}

extern "C" int __lxstat64(int ver, const char *path, struct stat64 *statbuf) {
    static auto orig = reinterpret_cast<Xstat64Fn>(::dlsym(RTLD_NEXT, "__lxstat64"));
    const char *effPath = maybeRedirectDbgPath(path);
    if (orig) return orig(ver, effPath, statbuf);
    static auto origLstat64 = reinterpret_cast<Stat64Fn>(::dlsym(RTLD_NEXT, "lstat64"));
    if (origLstat64) return origLstat64(effPath, statbuf);
#ifdef SYS_newfstatat
    return static_cast<int>(::syscall(SYS_newfstatat, AT_FDCWD, effPath, statbuf, AT_SYMLINK_NOFOLLOW));
#else
    errno = ENOSYS;
    return -1;
#endif
}

extern "C" int __fxstatat(int ver, int dirfd, const char *path, struct stat *statbuf, int flags) {
    static auto orig = reinterpret_cast<FxstatatFn>(::dlsym(RTLD_NEXT, "__fxstatat"));
    const char *effPath = maybeRedirectDbgPath(path);
    if (orig) return orig(ver, dirfd, effPath, statbuf, flags);
    static auto origFstatat = reinterpret_cast<FstatatFn>(::dlsym(RTLD_NEXT, "fstatat"));
    if (origFstatat) return origFstatat(dirfd, effPath, statbuf, flags);
#ifdef SYS_newfstatat
    return static_cast<int>(::syscall(SYS_newfstatat, dirfd, effPath, statbuf, flags));
#else
    errno = ENOSYS;
    return -1;
#endif
}

extern "C" int __fxstatat64(int ver, int dirfd, const char *path, struct stat64 *statbuf, int flags) {
    static auto orig = reinterpret_cast<Fxstatat64Fn>(::dlsym(RTLD_NEXT, "__fxstatat64"));
    const char *effPath = maybeRedirectDbgPath(path);
    if (orig) return orig(ver, dirfd, effPath, statbuf, flags);
    static auto origFstatat64 = reinterpret_cast<Fstatat64Fn>(::dlsym(RTLD_NEXT, "fstatat64"));
    if (origFstatat64) return origFstatat64(dirfd, effPath, statbuf, flags);
#ifdef SYS_newfstatat
    return static_cast<int>(::syscall(SYS_newfstatat, dirfd, effPath, statbuf, flags));
#else
    errno = ENOSYS;
    return -1;
#endif
}

#if !defined(OF_GLIBC_COMPAT_229)
#if !defined(__USE_FILE_OFFSET64)
extern "C" int stat(const char *path, struct stat *statbuf) noexcept {
    static auto orig = reinterpret_cast<StatFn>(::dlsym(RTLD_NEXT, "stat"));
    const char *effPath = maybeRedirectDbgPath(path);
    if (orig) return orig(effPath, statbuf);
    static auto origX = reinterpret_cast<XstatFn>(::dlsym(RTLD_NEXT, "__xstat"));
    if (origX) return origX(kGlibcStatVer, effPath, statbuf);
#ifdef SYS_newfstatat
    return static_cast<int>(::syscall(SYS_newfstatat, AT_FDCWD, effPath, statbuf, 0));
#else
    errno = ENOSYS;
    return -1;
#endif
}

extern "C" int lstat(const char *path, struct stat *statbuf) noexcept {
    static auto orig = reinterpret_cast<StatFn>(::dlsym(RTLD_NEXT, "lstat"));
    const char *effPath = maybeRedirectDbgPath(path);
    if (orig) return orig(effPath, statbuf);
    static auto origX = reinterpret_cast<XstatFn>(::dlsym(RTLD_NEXT, "__lxstat"));
    if (origX) return origX(kGlibcStatVer, effPath, statbuf);
#ifdef SYS_newfstatat
    return static_cast<int>(::syscall(SYS_newfstatat, AT_FDCWD, effPath, statbuf, AT_SYMLINK_NOFOLLOW));
#else
    errno = ENOSYS;
    return -1;
#endif
}

extern "C" int fstatat(int dirfd, const char *path, struct stat *statbuf, int flags) noexcept {
    static auto orig = reinterpret_cast<FstatatFn>(::dlsym(RTLD_NEXT, "fstatat"));
    const char *effPath = maybeRedirectDbgPath(path);
    if (orig) return orig(dirfd, effPath, statbuf, flags);
    static auto origX = reinterpret_cast<FxstatatFn>(::dlsym(RTLD_NEXT, "__fxstatat"));
    if (origX) return origX(kGlibcStatVer, dirfd, effPath, statbuf, flags);
#ifdef SYS_newfstatat
    return static_cast<int>(::syscall(SYS_newfstatat, dirfd, effPath, statbuf, flags));
#else
    errno = ENOSYS;
    return -1;
#endif
}
#endif

#if defined(__USE_LARGEFILE64)
extern "C" int stat64(const char *path, struct stat64 *statbuf) noexcept {
    static auto orig = reinterpret_cast<Stat64Fn>(::dlsym(RTLD_NEXT, "stat64"));
    const char *effPath = maybeRedirectDbgPath(path);
    if (orig) return orig(effPath, statbuf);
    static auto origX = reinterpret_cast<Xstat64Fn>(::dlsym(RTLD_NEXT, "__xstat64"));
    if (origX) return origX(kGlibcStatVer, effPath, statbuf);
#ifdef SYS_newfstatat
    return static_cast<int>(::syscall(SYS_newfstatat, AT_FDCWD, effPath, statbuf, 0));
#else
    errno = ENOSYS;
    return -1;
#endif
}

extern "C" int lstat64(const char *path, struct stat64 *statbuf) noexcept {
    static auto orig = reinterpret_cast<Stat64Fn>(::dlsym(RTLD_NEXT, "lstat64"));
    const char *effPath = maybeRedirectDbgPath(path);
    if (orig) return orig(effPath, statbuf);
    static auto origX = reinterpret_cast<Xstat64Fn>(::dlsym(RTLD_NEXT, "__lxstat64"));
    if (origX) return origX(kGlibcStatVer, effPath, statbuf);
#ifdef SYS_newfstatat
    return static_cast<int>(::syscall(SYS_newfstatat, AT_FDCWD, effPath, statbuf, AT_SYMLINK_NOFOLLOW));
#else
    errno = ENOSYS;
    return -1;
#endif
}

extern "C" int fstatat64(int dirfd, const char *path, struct stat64 *statbuf, int flags) noexcept {
    static auto orig = reinterpret_cast<Fstatat64Fn>(::dlsym(RTLD_NEXT, "fstatat64"));
    const char *effPath = maybeRedirectDbgPath(path);
    if (orig) return orig(dirfd, effPath, statbuf, flags);
    static auto origX = reinterpret_cast<Fxstatat64Fn>(::dlsym(RTLD_NEXT, "__fxstatat64"));
    if (origX) return origX(kGlibcStatVer, dirfd, effPath, statbuf, flags);
#ifdef SYS_newfstatat
    return static_cast<int>(::syscall(SYS_newfstatat, dirfd, effPath, statbuf, flags));
#else
    errno = ENOSYS;
    return -1;
#endif
}
#endif
#endif // !OF_GLIBC_COMPAT_229

