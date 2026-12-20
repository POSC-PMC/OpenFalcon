// SPDX-License-Identifier: MIT
#pragma once

#if !defined(OF_DISPLAY_SHM_PROXY)

#include "openfalcon/dom_bridge.h"
#include "openfalcon/platform_config.h"
#include "openfalcon/subengine_ipc.h"
#include "crash_diagnostics.h"
#include "elf_abi_probe.h"
#include "openfalcon/device_hal.h"
#include "openfalcon/guardrail.h"
#include "openfalcon/host_audio_mixer.h"
#include "openfalcon/renderer.h"
#include <atomic>
#include <cerrno>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <dirent.h>
#include <fcntl.h>
#include <poll.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>
#ifndef MFD_CLOEXEC
#define MFD_CLOEXEC 0x0001U
#endif

#include <cairo.h>
#include <cstdint>
#include <string>
#include <sys/types.h>
#include <utility>
#include <vector>

namespace openfalcon::runtime_internal {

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

SubEngineCandidate detectSubEngineForApp(const std::string &workspaceDir,
                                         const openfalcon::AppOpenFalconManifest &ofManifest,
                                         const std::string &appNameForUi,
                                         const openfalcon::RuntimePlatformProfile &profile);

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
        mPeerSupportsChunkedIpc = false;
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
        mPeerSupportsChunkedIpc = true;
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
        const bool canChunk = mPeerSupportsChunkedIpc ||
                              (mHdr && (__atomic_load_n(&mHdr->bootDone, __ATOMIC_ACQUIRE) &
                                        openfalcon::kOfSubBootCapChunkedIpc) != 0);
        return openfalcon::sendOfSubEngineTextMsg(
            mIpcFd,
            openfalcon::OfSubMsgType::LaunchStockApp,
            allowStockHome ? 1u : 0u,
            policyBits,
            appId,
            page.empty() ? std::string("index") : page,
            canChunk);
    }

    bool sendSetGuardrailPolicy(uint32_t globalMode, uint32_t categoryFlags, const std::string &jsonTable) {
        if (mIpcFd < 0 || mExited) return false;
        const bool canChunk = mPeerSupportsChunkedIpc ||
                              (mHdr && (__atomic_load_n(&mHdr->bootDone, __ATOMIC_ACQUIRE) &
                                        openfalcon::kOfSubBootCapChunkedIpc) != 0);
        return openfalcon::sendOfSubEngineTextMsg(
            mIpcFd,
            openfalcon::OfSubMsgType::SetGuardrailPolicy,
            globalMode,
            categoryFlags,
            {},
            jsonTable,
            canChunk);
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
        const bool canChunk = mPeerSupportsChunkedIpc ||
                              (mHdr && (__atomic_load_n(&mHdr->bootDone, __ATOMIC_ACQUIRE) &
                                        openfalcon::kOfSubBootCapChunkedIpc) != 0);
        (void)openfalcon::sendOfSubEngineTextMsg(
            mIpcFd,
            openfalcon::OfSubMsgType::ImeResult,
            confirmed ? 1u : 0u,
            0u,
            uuid,
            text,
            canChunk);
    }

    void sendChannelRpcResp(uint32_t reqId, bool ok, const std::string &payloadJson) {
        if (mIpcFd < 0 || mExited) return;
        const bool canChunk = mPeerSupportsChunkedIpc ||
                              (mHdr && (__atomic_load_n(&mHdr->bootDone, __ATOMIC_ACQUIRE) &
                                        openfalcon::kOfSubBootCapChunkedIpc) != 0);
        (void)openfalcon::sendOfSubEngineTextMsg(
            mIpcFd,
            openfalcon::OfSubMsgType::ChannelRpcResp,
            reqId,
            ok ? 1u : 0u,
            {},
            payloadJson,
            canChunk);
    }

    void sendAidEvent(const std::string &evType, const std::string &rawJson) {
        if (mIpcFd < 0 || mExited) return;
        const bool canChunk = mPeerSupportsChunkedIpc ||
                              (mHdr && (__atomic_load_n(&mHdr->bootDone, __ATOMIC_ACQUIRE) &
                                        openfalcon::kOfSubBootCapChunkedIpc) != 0);
        (void)openfalcon::sendOfSubEngineTextMsg(
            mIpcFd,
            openfalcon::OfSubMsgType::AidEvent,
            0u,
            0u,
            evType,
            rawJson,
            canChunk);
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
        const bool canChunk = mPeerSupportsChunkedIpc ||
                              (mHdr && (__atomic_load_n(&mHdr->bootDone, __ATOMIC_ACQUIRE) &
                                        openfalcon::kOfSubBootCapChunkedIpc) != 0);
        (void)openfalcon::sendOfSubEngineTextMsg(
            mIpcFd,
            openfalcon::OfSubMsgType::VoiceControl,
            action,
            0u,
            {},
            text,
            canChunk);
    }

    void sendInjectTestOcr(const std::string &text) {
        if (mIpcFd < 0 || mExited) return;
        const bool canChunk = mPeerSupportsChunkedIpc ||
                              (mHdr && (__atomic_load_n(&mHdr->bootDone, __ATOMIC_ACQUIRE) &
                                        openfalcon::kOfSubBootCapChunkedIpc) != 0);
        (void)openfalcon::sendOfSubEngineTextMsg(
            mIpcFd,
            openfalcon::OfSubMsgType::InjectTestOcr,
            0u,
            0u,
            {},
            text,
            canChunk);
    }

    void sendSyncStockToggle(bool isBluetooth, bool enabled) {
        if (mIpcFd < 0 || mExited) return;
        openfalcon::OfSubEngineMsg msg{};
        msg.type = static_cast<uint32_t>(openfalcon::OfSubMsgType::SyncStockToggle);
        msg.param0 = isBluetooth ? 1u : 0u;
        msg.param1 = enabled ? 1u : 0u;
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
            std::string fullText;
            if (!mIpcAssembler.consume(msg, fullText)) {
                continue;
            }
            switch (static_cast<openfalcon::OfSubMsgType>(msg.type)) {
                case openfalcon::OfSubMsgType::FramePresented:
                    mLastFrameSeq = msg.param0;
                    mFrameAckPending = true;
                    bindFrameSlot(msg.param1, msg.reserved, msg.x >= 0.5f);
                    outDirty = true;
                    break;
                case openfalcon::OfSubMsgType::ToastRequest:
                    outToast = std::move(fullText);
                    break;
                case openfalcon::OfSubMsgType::NavRequest:
                    outNavRequested = true;
                    outNavForceClose = (msg.param0 != 0);
                    outNavAppId = std::string(msg.appId, strnlen(msg.appId, sizeof(msg.appId)));
                    outNavPage = std::move(fullText);
                    mRequestedNavExit = (outNavForceClose || outNavAppId.empty());
                    break;
                case openfalcon::OfSubMsgType::ImeOpenRequest: {
                    ImeOpenReq req;
                    req.uuid = std::string(msg.appId, strnlen(msg.appId, sizeof(msg.appId)));
                    req.text = jsonExtractFieldStr(fullText, "text");
                    req.placeholder = jsonExtractFieldStr(fullText, "placeholder");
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
                    if ((msg.param1 & openfalcon::kOfSubReqCapChunkedIpc) != 0) {
                        mPeerSupportsChunkedIpc = true;
                    }
                    ChannelRpcReqItem item;
                    item.reqId = msg.param0;
                    item.method = std::string(msg.appId, strnlen(msg.appId, sizeof(msg.appId)));
                    item.argsJson = std::move(fullText);
                    mPendingRpcs.push_back(std::move(item));
                    break;
                }
                case openfalcon::OfSubMsgType::AidEvent: {
                    std::string evType(msg.appId, strnlen(msg.appId, sizeof(msg.appId)));
                    mPendingAidEvents.emplace_back(std::move(evType), std::move(fullText));
                    break;
                }
                case openfalcon::OfSubMsgType::GuardrailEvent: {
                    std::string evApp(msg.appId, strnlen(msg.appId, sizeof(msg.appId)));
                    const std::string &raw = fullText;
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
    openfalcon::OfSubIpcChunkAssembler mIpcAssembler;
    bool mPeerSupportsChunkedIpc = false;
};

} // namespace openfalcon::runtime_internal

#endif // !defined(OF_DISPLAY_SHM_PROXY)
