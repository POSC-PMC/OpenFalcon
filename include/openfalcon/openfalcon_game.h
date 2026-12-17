// SPDX-License-Identifier: MIT
// Single-header C11/C++11 Native Game SDK for OpenFalcon (`runtime: "native-game-v1"`).
// Compile-time dependencies: only libc / libdl / libm / libpthread (optional OpenGL/EGL via OF_GAME_ENABLE_EGL).
#pragma once

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include <dlfcn.h>
#include <elf.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#ifdef __linux__
#include <sys/prctl.h>
#endif
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

#ifdef __cplusplus
extern "C" {
#endif

#define OF_GAME_MAX_TOUCH_SLOTS 5u

#define OF_GAME_SHM_MAGIC 0x4F465348u /* "OFSH" */
#define OF_GAME_SHM_PAGE_ALIGN 4096u
#define OF_GAME_AUDIO_SHM_MAGIC 0x4F464155u /* "OFAU" */
#define OF_GAME_AUDIO_SAMPLE_RATE 48000u
#define OF_GAME_AUDIO_CHANNELS 2u
#define OF_GAME_AUDIO_RING_FRAMES 8192u

/* IPC message types matching openfalcon/include/openfalcon/subengine_ipc.h */
enum {
    OF_GAME_IPC_FRAME_PRESENTED   = 1u,
    OF_GAME_IPC_NAV_REQUEST       = 2u,
    OF_GAME_IPC_TOAST_REQUEST     = 3u,
    OF_GAME_IPC_IME_OPEN_REQUEST  = 5u,
    OF_GAME_IPC_IME_CLOSE_REQUEST = 6u,
    OF_GAME_IPC_SET_IMMERSIVE     = 9u,
    OF_GAME_IPC_SET_TOUCH_PROFILE = 10u,

    OF_GAME_IPC_TOUCH_EVENT       = 100u,
    OF_GAME_IPC_NAVIGATE_BACK     = 101u,
    OF_GAME_IPC_SET_ROTATE180     = 102u,
    OF_GAME_IPC_LIFECYCLE_SHOW    = 103u,
    OF_GAME_IPC_SHUTDOWN          = 104u,
    OF_GAME_IPC_FRAME_ACK         = 105u,
    OF_GAME_IPC_IME_RESULT        = 106u,
    OF_GAME_IPC_KEY_EVENT         = 116u
};

typedef enum OfGameTouchPhase {
    OF_GAME_TOUCH_DOWN   = 0,
    OF_GAME_TOUCH_MOVE   = 1,
    OF_GAME_TOUCH_UP     = 2,
    OF_GAME_TOUCH_CANCEL = 3
} OfGameTouchPhase;

typedef enum OfGameTouchProfile {
    OF_GAME_TOUCH_PROFILE_AUTO     = 0,
    OF_GAME_TOUCH_PROFILE_STANDARD = 1,
    OF_GAME_TOUCH_PROFILE_UI       = 2,
    OF_GAME_TOUCH_PROFILE_GAMEPLAY = 3
} OfGameTouchProfile;

typedef enum OfGameEventType {
    OF_GAME_EVENT_NONE           = 0,
    OF_GAME_EVENT_TOUCH          = 1,
    OF_GAME_EVENT_KEY            = 2,
    OF_GAME_EVENT_NAVIGATE_BACK  = 3,
    OF_GAME_EVENT_LIFECYCLE_SHOW = 4,
    OF_GAME_EVENT_ROTATE180      = 5,
    OF_GAME_EVENT_IME_RESULT     = 6,
    OF_GAME_EVENT_FRAME_ACK      = 7,
    OF_GAME_EVENT_SHUTDOWN       = 8
} OfGameEventType;

typedef struct OfGameShmHeader {
    uint32_t magic;
    uint32_t version;
    uint32_t width;
    uint32_t height;
    uint32_t stride;
    uint32_t frameBytes;
    uint32_t uiOffset[2];
    uint32_t uiReadySlot;
    uint32_t uiFrameSeq;
    uint32_t vfbActive;
    uint32_t vfbYOffset;
    uint32_t vfbFrameSeq;
    uint32_t rotate180;
    uint32_t bootDone;
    uint32_t bootFailed;
} OfGameShmHeader;

typedef struct OfGameAudioRing {
    uint32_t magic;
    uint32_t version;
    uint32_t sampleRate;
    uint32_t channels;
    uint32_t capacityFrames;
    uint32_t active;
    uint32_t paused;
    uint32_t reserved0;
    uint8_t  pad0[32];
    uint64_t writeFrame;
    uint8_t  pad1[56];
    uint64_t readFrame;
    uint8_t  pad2[56];
    int16_t  pcm[OF_GAME_AUDIO_RING_FRAMES * OF_GAME_AUDIO_CHANNELS];
} OfGameAudioRing;

typedef struct OfGameIpcMsg {
    uint32_t type;
    uint32_t param0;
    uint32_t param1;
    uint32_t reserved;
    float    x;
    float    y;
    int64_t  timestampMs;
    char     appId[80];
    char     text[1936];
} OfGameIpcMsg;

typedef struct OfGameEvent {
    OfGameEventType type;
    OfGameTouchPhase touchPhase;
    uint32_t pointerSlot;
    float x;
    float y;
    int64_t timestampMs;
    bool keyDown;
    uint32_t keyCode;
    char keyName[80];
    bool visible;
    bool rotate180;
    bool imeConfirmed;
    char imeUuid[80];
    char imeText[1936];
    uint32_t frameSeq;
} OfGameEvent;

typedef enum OfGameGlApi {
    OF_GAME_GL_AUTO            = 0,
    OF_GAME_GL_ES1             = 1,
    OF_GAME_GL_ES2             = 2,
    OF_GAME_GL_DESKTOP_COMPAT  = 3
} OfGameGlApi;

typedef struct OfGameContext {
    int shmFd;
    int ipcFd;
    int audioFd;
    uint8_t *shmMap;
    size_t shmSize;
    OfGameShmHeader *hdr;
    OfGameAudioRing *audioRing;
    size_t audioSize;
    int width;
    int height;
    int stride;
    int renderW;
    int renderH;
    int renderStride;
    bool nearestScale;
    int curSlot;
    bool visible;
    bool rotate180;
    bool shutdownRequested;
    uint32_t touchProfile;

#ifdef OF_GAME_ENABLE_EGL
    void *eglHandle;
    void *glHandle;
    void *gbmHandle;
    void *gbmDev;
    int gbmFd;
    void *eglDpy;
    void *eglCtx;
    void *eglSurf;
    OfGameGlApi activeGlApi;
    unsigned int fboId;
    unsigned int fboTexId;
    unsigned int fboDepthRbo;
    int fboW;
    int fboH;
    uint8_t *readBuf;
    size_t readBufCap;
    bool eglReady;

    /* Function pointers */
    void *(*eglGetDisplay)(void *);
    void *(*eglGetPlatformDisplay)(unsigned int, void *, const intptr_t *);
    void *(*eglGetPlatformDisplayExt)(unsigned int, void *, const int *);
    unsigned int (*eglInitialize)(void *, int *, int *);
    unsigned int (*eglTerminate)(void *);
    const char *(*eglQueryString)(void *, int);
    unsigned int (*eglBindAPI)(unsigned int);
    unsigned int (*eglChooseConfig)(void *, const int *, void **, int, int *);
    void *(*eglCreatePbufferSurface)(void *, void *, const int *);
    unsigned int (*eglDestroySurface)(void *, void *);
    void *(*eglCreateContext)(void *, void *, void *, const int *);
    unsigned int (*eglDestroyContext)(void *, void *);
    unsigned int (*eglMakeCurrent)(void *, void *, void *, void *);
    int (*eglGetError)(void);
    void *(*eglGetProcAddress)(const char *);
    void (*gbmDeviceDestroy)(void *);

    void (*glGenTextures)(int, unsigned int *);
    void (*glDeleteTextures)(int, const unsigned int *);
    void (*glBindTexture)(unsigned int, unsigned int);
    void (*glTexParameteri)(unsigned int, unsigned int, int);
    void (*glTexImage2D)(unsigned int, int, int, int, int, int, unsigned int, unsigned int, const void *);
    void (*glGenFramebuffers)(int, unsigned int *);
    void (*glDeleteFramebuffers)(int, const unsigned int *);
    void (*glBindFramebuffer)(unsigned int, unsigned int);
    void (*glFramebufferTexture2D)(unsigned int, unsigned int, unsigned int, unsigned int, int);
    void (*glGenRenderbuffers)(int, unsigned int *);
    void (*glDeleteRenderbuffers)(int, const unsigned int *);
    void (*glBindRenderbuffer)(unsigned int, unsigned int);
    void (*glRenderbufferStorage)(unsigned int, unsigned int, int, int);
    void (*glFramebufferRenderbuffer)(unsigned int, unsigned int, unsigned int, unsigned int);
    unsigned int (*glCheckFramebufferStatus)(unsigned int);
    void (*glPixelStorei)(unsigned int, int);
    void (*glReadPixels)(int, int, int, int, unsigned int, unsigned int, void *);
    void (*glFlush)(void);
    void (*glFinish)(void);
    const unsigned char *(*glGetString)(unsigned int);
    unsigned int (*glGetError)(void);
#endif
} OfGameContext;

#ifdef __cplusplus
inline
#else
static inline
#endif
OfGameContext *of_game_global_ctx(void) {
    static OfGameContext s_ctx = {
        -1, -1, -1, NULL, 0, NULL, NULL, 0, 0, 0, 0, 0, 0, 0, true, 0, true, false, false
#ifdef OF_GAME_ENABLE_EGL
        , NULL, NULL, NULL, NULL, -1, NULL, NULL, NULL, OF_GAME_GL_AUTO,
        0, 0, 0, 0, 0, NULL, 0, false,
        NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL,
        NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL
#endif
    };
    return &s_ctx;
}

static inline int of_game_parse_env_fd(const char *name) {
    const char *v = getenv(name);
    if (!v || !v[0]) return -1;
    char *endp = NULL;
    long fd = strtol(v, &endp, 10);
    if (!endp || *endp != '\0' || fd < 0) return -1;
    return (int)fd;
}

static inline bool of_game_send_ipc(const OfGameIpcMsg *msg) {
    OfGameContext *ctx = of_game_global_ctx();
    if (ctx->ipcFd < 0 || !msg) return false;
    ssize_t n = send(ctx->ipcFd, msg, sizeof(*msg), MSG_NOSIGNAL);
    return n == (ssize_t)sizeof(*msg);
}

static inline void of_game_json_escape(const char *src, char *dst, size_t dstCap) {
    if (!dst || dstCap == 0) return;
    size_t j = 0;
    if (!src) src = "";
    for (size_t i = 0; src[i] != '\0' && j + 2 < dstCap; ++i) {
        unsigned char c = (unsigned char)src[i];
        if (c == '"' || c == '\\') {
            if (j + 2 >= dstCap) break;
            dst[j++] = '\\';
            dst[j++] = (char)c;
        } else if (c == '\n') {
            if (j + 2 >= dstCap) break;
            dst[j++] = '\\';
            dst[j++] = 'n';
        } else if (c == '\r') {
            if (j + 2 >= dstCap) break;
            dst[j++] = '\\';
            dst[j++] = 'r';
        } else if (c == '\t') {
            if (j + 2 >= dstCap) break;
            dst[j++] = '\\';
            dst[j++] = 't';
        } else if (c >= 0x20) {
            dst[j++] = (char)c;
        }
    }
    dst[j] = '\0';
}

static inline bool of_game_init(void) {
    OfGameContext *ctx = of_game_global_ctx();
    if (ctx->hdr != NULL) return true;

    ctx->shmFd = of_game_parse_env_fd("OPENFALCON_SHM_FD");
    ctx->ipcFd = of_game_parse_env_fd("OPENFALCON_IPC_FD");
    ctx->audioFd = of_game_parse_env_fd("OPENFALCON_AUDIO_SHM_FD");
#ifdef __linux__
    (void)prctl(PR_SET_PDEATHSIG, SIGTERM);
#endif

    if (ctx->shmFd < 0 || ctx->ipcFd < 0) {
        fprintf(stderr, "[OpenFalcon/Game] Missing OPENFALCON_SHM_FD (%d) or OPENFALCON_IPC_FD (%d)\n",
                ctx->shmFd, ctx->ipcFd);
        return false;
    }

    int fl = fcntl(ctx->ipcFd, F_GETFL, 0);
    if (fl >= 0) (void)fcntl(ctx->ipcFd, F_SETFL, fl | O_NONBLOCK);

    struct stat st;
    memset(&st, 0, sizeof(st));
    if (fstat(ctx->shmFd, &st) != 0 || (size_t)st.st_size < sizeof(OfGameShmHeader)) {
        fprintf(stderr, "[OpenFalcon/Game] Invalid shm fd size\n");
        return false;
    }
    ctx->shmSize = (size_t)st.st_size;
    void *mapped = mmap(NULL, ctx->shmSize, PROT_READ | PROT_WRITE, MAP_SHARED, ctx->shmFd, 0);
    if (mapped == MAP_FAILED) {
        fprintf(stderr, "[OpenFalcon/Game] mmap ui shm failed: %s\n", strerror(errno));
        return false;
    }
    ctx->shmMap = (uint8_t *)mapped;
    ctx->hdr = (OfGameShmHeader *)ctx->shmMap;

    if (ctx->hdr->magic != OF_GAME_SHM_MAGIC || ctx->hdr->width == 0 || ctx->hdr->height == 0 || ctx->hdr->stride == 0) {
        fprintf(stderr, "[OpenFalcon/Game] Invalid SHM header magic/geometry\n");
        munmap(ctx->shmMap, ctx->shmSize);
        ctx->shmMap = NULL;
        ctx->hdr = NULL;
        return false;
    }

    ctx->width = (int)ctx->hdr->width;
    ctx->height = (int)ctx->hdr->height;
    ctx->stride = (int)ctx->hdr->stride;
    ctx->renderW = ctx->width;
    ctx->renderH = ctx->height;
    ctx->renderStride = ctx->stride;
    ctx->nearestScale = true;
    ctx->curSlot = (int)(__atomic_load_n(&ctx->hdr->uiReadySlot, __ATOMIC_ACQUIRE) & 1u);
    ctx->rotate180 = (__atomic_load_n(&ctx->hdr->rotate180, __ATOMIC_ACQUIRE) != 0);
    ctx->visible = true;
    ctx->shutdownRequested = false;
    ctx->touchProfile = OF_GAME_TOUCH_PROFILE_AUTO;

    if (ctx->audioFd >= 0) {
        struct stat ast;
        memset(&ast, 0, sizeof(ast));
        if (fstat(ctx->audioFd, &ast) == 0 && (size_t)ast.st_size >= sizeof(OfGameAudioRing)) {
            void *amap = mmap(NULL, (size_t)ast.st_size, PROT_READ | PROT_WRITE, MAP_SHARED, ctx->audioFd, 0);
            if (amap != MAP_FAILED) {
                OfGameAudioRing *ring = (OfGameAudioRing *)amap;
                if (ring->magic == OF_GAME_AUDIO_SHM_MAGIC) {
                    ctx->audioRing = ring;
                    ctx->audioSize = (size_t)ast.st_size;
                    __atomic_store_n(&ring->active, 1u, __ATOMIC_RELEASE);
                } else {
                    munmap(amap, (size_t)ast.st_size);
                }
            }
        }
    }

    return true;
}

static inline void of_game_mark_boot_failed(void) {
    OfGameContext *ctx = of_game_global_ctx();
    if (ctx->hdr) {
        __atomic_store_n(&ctx->hdr->bootFailed, 1u, __ATOMIC_RELEASE);
        __atomic_store_n(&ctx->hdr->bootDone, 1u, __ATOMIC_RELEASE);
    }
}

static inline int of_game_width(void) { return of_game_global_ctx()->width; }
static inline int of_game_height(void) { return of_game_global_ctx()->height; }
static inline int of_game_stride(void) { return of_game_global_ctx()->stride; }
static inline bool of_game_is_visible(void) { return of_game_global_ctx()->visible; }
static inline bool of_game_is_rotate180(void) { return of_game_global_ctx()->rotate180; }
static inline int of_game_render_width(void) {
    OfGameContext *ctx = of_game_global_ctx();
    return (ctx->renderW > 0) ? ctx->renderW : ctx->width;
}
static inline int of_game_render_height(void) {
    OfGameContext *ctx = of_game_global_ctx();
    return (ctx->renderH > 0) ? ctx->renderH : ctx->height;
}
static inline int of_game_render_stride(void) {
    OfGameContext *ctx = of_game_global_ctx();
    return (ctx->renderStride > 0) ? ctx->renderStride : ctx->stride;
}
static inline bool of_game_set_render_size(int renderW, int renderH, bool nearestFilter) {
    OfGameContext *ctx = of_game_global_ctx();
    if (!ctx->hdr && !of_game_init()) return false;
    if (renderW <= 0) renderW = ctx->width;
    if (renderH <= 0) renderH = ctx->height;
    if (renderW < 16) renderW = 16;
    if (renderH < 16) renderH = 16;
    if (renderW > ctx->width) renderW = ctx->width;
    if (renderH > ctx->height) renderH = ctx->height;
    ctx->renderW = renderW;
    ctx->renderH = renderH;
    ctx->renderStride = renderW * 4;
    ctx->nearestScale = nearestFilter;
    return true;
}
static inline bool of_game_should_quit(void) { return of_game_global_ctx()->shutdownRequested; }

static inline uint32_t *of_game_backbuffer_argb32(void) {
    OfGameContext *ctx = of_game_global_ctx();
    if (!ctx->hdr || !ctx->shmMap) return NULL;
    int nextSlot = 1 - (ctx->curSlot & 1);
    return (uint32_t *)(ctx->shmMap + ctx->hdr->uiOffset[nextSlot]);
}

static inline bool of_game_present_software(void) {
    OfGameContext *ctx = of_game_global_ctx();
    if (!ctx->hdr || !ctx->shmMap) return false;
    int nextSlot = 1 - (ctx->curSlot & 1);
    ctx->curSlot = nextSlot;
    __atomic_store_n(&ctx->hdr->uiReadySlot, (uint32_t)nextSlot, __ATOMIC_RELEASE);
    uint32_t seq = __atomic_add_fetch(&ctx->hdr->uiFrameSeq, 1u, __ATOMIC_RELEASE);
    __atomic_store_n(&ctx->hdr->bootDone, 1u, __ATOMIC_RELEASE);

    const uint32_t rw = (uint32_t)((ctx->renderW > 0) ? ctx->renderW : ctx->width);
    const uint32_t rh = (uint32_t)((ctx->renderH > 0) ? ctx->renderH : ctx->height);

    OfGameIpcMsg msg;
    memset(&msg, 0, sizeof(msg));
    msg.type = OF_GAME_IPC_FRAME_PRESENTED;
    msg.param0 = seq;
    msg.param1 = (uint32_t)nextSlot;
    msg.reserved = ((rw & 0xFFFFu) << 16) | (rh & 0xFFFFu);
    msg.x = ctx->nearestScale ? 1.0f : 0.0f;
    return of_game_send_ipc(&msg);
}

static inline bool of_game_poll_event(OfGameEvent *ev) {
    OfGameContext *ctx = of_game_global_ctx();
    if (!ev || ctx->ipcFd < 0 || ctx->shutdownRequested) return false;
    for (;;) {
        OfGameIpcMsg msg;
        ssize_t n = recv(ctx->ipcFd, &msg, sizeof(msg), MSG_DONTWAIT);
        if (n < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        if (n == 0) {
            memset(ev, 0, sizeof(*ev));
            ev->type = OF_GAME_EVENT_SHUTDOWN;
            ctx->shutdownRequested = true;
            return true;
        }
        if ((size_t)n < sizeof(msg)) continue;

        memset(ev, 0, sizeof(*ev));
        ev->timestampMs = msg.timestampMs;

        switch (msg.type) {
            case OF_GAME_IPC_TOUCH_EVENT:
                ev->type = OF_GAME_EVENT_TOUCH;
                ev->touchPhase = (OfGameTouchPhase)msg.param0;
                ev->pointerSlot = msg.param1;
                if (ctx->width > 0 && ctx->height > 0 &&
                    ctx->renderW > 0 && ctx->renderH > 0 &&
                    (ctx->renderW != ctx->width || ctx->renderH != ctx->height)) {
                    ev->x = msg.x * ((float)ctx->renderW / (float)ctx->width);
                    ev->y = msg.y * ((float)ctx->renderH / (float)ctx->height);
                } else {
                    ev->x = msg.x;
                    ev->y = msg.y;
                }
                return true;
            case OF_GAME_IPC_KEY_EVENT:
                ev->type = OF_GAME_EVENT_KEY;
                ev->keyDown = (msg.param0 != 0);
                ev->keyCode = msg.param1;
                snprintf(ev->keyName, sizeof(ev->keyName), "%.*s", (int)sizeof(msg.appId) - 1, msg.appId);
                return true;
            case OF_GAME_IPC_NAVIGATE_BACK:
                ev->type = OF_GAME_EVENT_NAVIGATE_BACK;
                return true;
            case OF_GAME_IPC_LIFECYCLE_SHOW:
                ev->type = OF_GAME_EVENT_LIFECYCLE_SHOW;
                ev->visible = (msg.param0 != 0);
                ctx->visible = ev->visible;
                return true;
            case OF_GAME_IPC_SET_ROTATE180:
                ev->type = OF_GAME_EVENT_ROTATE180;
                ev->rotate180 = (msg.param0 != 0);
                ctx->rotate180 = ev->rotate180;
                if (ctx->hdr) {
                    __atomic_store_n(&ctx->hdr->rotate180, ev->rotate180 ? 1u : 0u, __ATOMIC_RELEASE);
                }
                return true;
            case OF_GAME_IPC_IME_RESULT:
                ev->type = OF_GAME_EVENT_IME_RESULT;
                ev->imeConfirmed = (msg.param0 != 0);
                snprintf(ev->imeUuid, sizeof(ev->imeUuid), "%.*s", (int)sizeof(msg.appId) - 1, msg.appId);
                snprintf(ev->imeText, sizeof(ev->imeText), "%.*s", (int)sizeof(msg.text) - 1, msg.text);
                return true;
            case OF_GAME_IPC_FRAME_ACK:
                ev->type = OF_GAME_EVENT_FRAME_ACK;
                ev->frameSeq = msg.param0;
                return true;
            case OF_GAME_IPC_SHUTDOWN:
                ev->type = OF_GAME_EVENT_SHUTDOWN;
                ctx->shutdownRequested = true;
                return true;
            default:
                continue;
        }
    }
}

static inline void of_game_set_immersive(bool active) {
    OfGameIpcMsg msg;
    memset(&msg, 0, sizeof(msg));
    msg.type = OF_GAME_IPC_SET_IMMERSIVE;
    msg.param0 = active ? 1u : 0u;
    (void)of_game_send_ipc(&msg);
}

static inline void of_game_toast(const char *text, uint32_t durationMs) {
    if (!text) return;
    OfGameIpcMsg msg;
    memset(&msg, 0, sizeof(msg));
    msg.type = OF_GAME_IPC_TOAST_REQUEST;
    msg.param1 = durationMs > 0 ? durationMs : 2200u;
    snprintf(msg.text, sizeof(msg.text), "%s", text);
    (void)of_game_send_ipc(&msg);
}

static inline void of_game_request_ime_page(const char *uuid, const char *initialText, const char *placeholder, int maxLen, int initialPage) {
    OfGameIpcMsg msg;
    memset(&msg, 0, sizeof(msg));
    msg.type = OF_GAME_IPC_IME_OPEN_REQUEST;
    msg.param0 = (uint32_t)(maxLen > 0 ? maxLen : 128);
    msg.param1 = (uint32_t)(initialPage >= 0 ? initialPage : 0);
    snprintf(msg.appId, sizeof(msg.appId), "%s", uuid ? uuid : "game_ime");
    char escText[800];
    char escPlaceholder[800];
    of_game_json_escape(initialText ? initialText : "", escText, sizeof(escText));
    of_game_json_escape(placeholder ? placeholder : "", escPlaceholder, sizeof(escPlaceholder));
    snprintf(msg.text, sizeof(msg.text), "{\"text\":\"%s\",\"placeholder\":\"%s\"}", escText, escPlaceholder);
    (void)of_game_send_ipc(&msg);
}

static inline void of_game_request_ime(const char *uuid, const char *initialText, const char *placeholder, int maxLen) {
    of_game_request_ime_page(uuid, initialText, placeholder, maxLen, 0);
}

static inline void of_game_close_ime(const char *uuid) {
    OfGameIpcMsg msg;
    memset(&msg, 0, sizeof(msg));
    msg.type = OF_GAME_IPC_IME_CLOSE_REQUEST;
    msg.param0 = 1u;
    snprintf(msg.appId, sizeof(msg.appId), "%s", uuid ? uuid : "game_ime");
    (void)of_game_send_ipc(&msg);
}

static inline void of_game_request_exit(void) {
    OfGameIpcMsg msg;
    memset(&msg, 0, sizeof(msg));
    msg.type = OF_GAME_IPC_NAV_REQUEST;
    msg.param0 = 1u; /* forceClose */
    (void)of_game_send_ipc(&msg);
}

static inline bool of_game_set_touch_profile(OfGameTouchProfile profile) {
    OfGameContext *ctx = of_game_global_ctx();
    uint32_t p = (uint32_t)profile;
    if (ctx->touchProfile == p && ctx->ipcFd < 0) return false;
    ctx->touchProfile = p;
    OfGameIpcMsg msg;
    memset(&msg, 0, sizeof(msg));
    msg.type = OF_GAME_IPC_SET_TOUCH_PROFILE;
    msg.param0 = p;
    return of_game_send_ipc(&msg);
}

static inline size_t of_game_audio_available_frames(void) {
    OfGameContext *ctx = of_game_global_ctx();
    if (!ctx->audioRing || ctx->audioRing->capacityFrames == 0) return 0;
    uint64_t r = __atomic_load_n(&ctx->audioRing->readFrame, __ATOMIC_ACQUIRE);
    uint64_t w = __atomic_load_n(&ctx->audioRing->writeFrame, __ATOMIC_RELAXED);
    uint64_t used = (w >= r) ? (w - r) : 0;
    if (used >= ctx->audioRing->capacityFrames) return 0;
    return (size_t)(ctx->audioRing->capacityFrames - used);
}

static inline size_t of_game_audio_write_s16(const int16_t *interleavedStereo, size_t frameCount) {
    OfGameContext *ctx = of_game_global_ctx();
    if (!ctx->audioRing || !interleavedStereo || frameCount == 0 || ctx->audioRing->capacityFrames == 0) {
        return 0;
    }
    OfGameAudioRing *ring = ctx->audioRing;
    __atomic_store_n(&ring->active, 1u, __ATOMIC_RELEASE);
    __atomic_store_n(&ring->paused, ctx->visible ? 0u : 1u, __ATOMIC_RELEASE);

    uint64_t r = __atomic_load_n(&ring->readFrame, __ATOMIC_ACQUIRE);
    uint64_t w = __atomic_load_n(&ring->writeFrame, __ATOMIC_RELAXED);
    uint64_t used = (w >= r) ? (w - r) : 0;
    if (used >= ring->capacityFrames) return 0;
    size_t avail = (size_t)(ring->capacityFrames - used);
    size_t toWrite = frameCount < avail ? frameCount : avail;
    const uint32_t cap = ring->capacityFrames;
    for (size_t i = 0; i < toWrite; ++i) {
        uint64_t idx = (w + i) % cap;
        ring->pcm[idx * 2]     = interleavedStereo[i * 2];
        ring->pcm[idx * 2 + 1] = interleavedStereo[i * 2 + 1];
    }
    __atomic_store_n(&ring->writeFrame, w + toWrite, __ATOMIC_RELEASE);
    return toWrite;
}

#ifdef OF_GAME_ENABLE_EGL

static inline bool of_game_pread_exact(int fd, void *buf, size_t count, off_t offset) {
    uint8_t *dst = (uint8_t *)buf;
    size_t done = 0;
    while (done < count) {
        ssize_t r = pread(fd, dst + done, count - done, offset + (off_t)done);
        if (r < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        if (r == 0) return false;
        done += (size_t)r;
    }
    return true;
}

static inline bool of_game_elf_module_references_symbol(void *symAddr, const char *targetSym) {
    if (!symAddr || !targetSym || !targetSym[0]) return false;
    Dl_info dlInfo;
    memset(&dlInfo, 0, sizeof(dlInfo));
    if (dladdr(symAddr, &dlInfo) == 0 || !dlInfo.dli_fname || !dlInfo.dli_fname[0]) {
        return false;
    }
    int fd = open(dlInfo.dli_fname, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return false;

#if UINTPTR_MAX > 0xffffffffULL
    typedef Elf64_Ehdr OfElfEhdr;
    typedef Elf64_Phdr OfElfPhdr;
    typedef Elf64_Dyn  OfElfDyn;
    enum { OF_ELFCLASS = ELFCLASS64 };
#else
    typedef Elf32_Ehdr OfElfEhdr;
    typedef Elf32_Phdr OfElfPhdr;
    typedef Elf32_Dyn  OfElfDyn;
    enum { OF_ELFCLASS = ELFCLASS32 };
#endif

    OfElfEhdr ehdr;
    if (!of_game_pread_exact(fd, &ehdr, sizeof(ehdr), 0) ||
        memcmp(ehdr.e_ident, ELFMAG, SELFMAG) != 0 ||
        ehdr.e_ident[EI_CLASS] != OF_ELFCLASS ||
        ehdr.e_phentsize != sizeof(OfElfPhdr) ||
        ehdr.e_phnum == 0 || ehdr.e_phnum > 64) {
        close(fd);
        return false;
    }

    OfElfPhdr *phdrs = (OfElfPhdr *)calloc(ehdr.e_phnum, sizeof(OfElfPhdr));
    if (!phdrs || !of_game_pread_exact(fd, phdrs, ehdr.e_phnum * sizeof(OfElfPhdr), (off_t)ehdr.e_phoff)) {
        free(phdrs);
        close(fd);
        return false;
    }

    uint64_t dynOff = 0, dynSz = 0;
    for (uint16_t i = 0; i < ehdr.e_phnum; ++i) {
        if (phdrs[i].p_type == PT_DYNAMIC) {
            dynOff = (uint64_t)phdrs[i].p_offset;
            dynSz = (uint64_t)phdrs[i].p_filesz;
            break;
        }
    }
    if (dynSz == 0 || dynSz > (1024ULL * 1024ULL) || (dynSz % sizeof(OfElfDyn)) != 0) {
        free(phdrs);
        close(fd);
        return false;
    }

    size_t dynCount = (size_t)(dynSz / sizeof(OfElfDyn));
    OfElfDyn *dyns = (OfElfDyn *)calloc(dynCount, sizeof(OfElfDyn));
    if (!dyns || !of_game_pread_exact(fd, dyns, dynCount * sizeof(OfElfDyn), (off_t)dynOff)) {
        free(dyns);
        free(phdrs);
        close(fd);
        return false;
    }

    uint64_t strtabVa = 0, strtabSz = 0;
    for (size_t i = 0; i < dynCount; ++i) {
        if (dyns[i].d_tag == DT_NULL) break;
        if (dyns[i].d_tag == DT_STRTAB) strtabVa = (uint64_t)dyns[i].d_un.d_ptr;
        else if (dyns[i].d_tag == DT_STRSZ) strtabSz = (uint64_t)dyns[i].d_un.d_val;
    }
    free(dyns);

    uint64_t strtabOff = 0;
    bool mapped = false;
    if (strtabVa != 0 && strtabSz > 0 && strtabSz <= (8ULL * 1024ULL * 1024ULL)) {
        for (uint16_t i = 0; i < ehdr.e_phnum; ++i) {
            if (phdrs[i].p_type != PT_LOAD || phdrs[i].p_filesz == 0) continue;
            if (strtabVa >= phdrs[i].p_vaddr && (strtabVa - phdrs[i].p_vaddr) < phdrs[i].p_filesz) {
                uint64_t inSeg = strtabVa - phdrs[i].p_vaddr;
                if (strtabSz <= phdrs[i].p_filesz - inSeg) {
                    strtabOff = phdrs[i].p_offset + inSeg;
                    mapped = true;
                    break;
                }
            }
        }
    }
    free(phdrs);

    if (!mapped) {
        close(fd);
        return false;
    }

    char *strtab = (char *)malloc((size_t)strtabSz);
    bool readOk = strtab && of_game_pread_exact(fd, strtab, (size_t)strtabSz, (off_t)strtabOff);
    close(fd);

    bool found = false;
    if (readOk) {
        size_t tlen = strlen(targetSym);
        size_t pos = 0;
        while (pos < (size_t)strtabSz) {
            size_t len = strnlen(strtab + pos, (size_t)strtabSz - pos);
            if (len == tlen && memcmp(strtab + pos, targetSym, tlen) == 0) {
                found = true;
                break;
            }
            pos += len + 1;
        }
    }
    free(strtab);
    return found;
}

static inline void *of_game_open_first_lib(const char *const *cands, size_t count) {
    for (size_t i = 0; i < count; ++i) {
        if (!cands[i] || !cands[i][0]) continue;
        void *h = dlopen(cands[i], RTLD_NOW | RTLD_GLOBAL);
        if (h) return h;
    }
    return NULL;
}

static inline void *of_game_gl_proc(const char *name) {
    OfGameContext *ctx = of_game_global_ctx();
    if (!name || !name[0]) return NULL;
    if (ctx->glHandle) {
        void *p = dlsym(ctx->glHandle, name);
        if (p) return p;
    }
    if (ctx->eglGetProcAddress) {
        void *p = ctx->eglGetProcAddress(name);
        if (p) return p;
    }
    return dlsym(RTLD_DEFAULT, name);
}

static inline void of_game_destroy_gl_fbo(void) {
    OfGameContext *ctx = of_game_global_ctx();
    if (ctx->fboId && ctx->glDeleteFramebuffers) {
        ctx->glDeleteFramebuffers(1, &ctx->fboId);
        ctx->fboId = 0;
    }
    if (ctx->fboTexId && ctx->glDeleteTextures) {
        ctx->glDeleteTextures(1, &ctx->fboTexId);
        ctx->fboTexId = 0;
    }
    if (ctx->fboDepthRbo && ctx->glDeleteRenderbuffers) {
        ctx->glDeleteRenderbuffers(1, &ctx->fboDepthRbo);
        ctx->fboDepthRbo = 0;
    }
    ctx->fboW = 0;
    ctx->fboH = 0;
}

static inline unsigned int of_game_ensure_gl_fbo(int w, int h) {
    OfGameContext *ctx = of_game_global_ctx();
    if (!ctx->eglReady || !ctx->glGenFramebuffers || !ctx->glBindFramebuffer) return 0;
    if (w <= 0) w = of_game_render_width();
    if (h <= 0) h = of_game_render_height();
    if (ctx->fboId != 0 && ctx->fboW == w && ctx->fboH == h) {
        ctx->glBindFramebuffer(0x8D40u, ctx->fboId);
        return ctx->fboId;
    }

    of_game_destroy_gl_fbo();
    ctx->fboW = w;
    ctx->fboH = h;

    ctx->glGenTextures(1, &ctx->fboTexId);
    ctx->glBindTexture(0x0DE1u, ctx->fboTexId);
    ctx->glTexParameteri(0x0DE1u, 0x2801u, 0x2601); /* MIN_FILTER = LINEAR */
    ctx->glTexParameteri(0x0DE1u, 0x2800u, 0x2601); /* MAG_FILTER = LINEAR */
    ctx->glTexParameteri(0x0DE1u, 0x2802u, 0x812F); /* WRAP_S = CLAMP_TO_EDGE */
    ctx->glTexParameteri(0x0DE1u, 0x2803u, 0x812F); /* WRAP_T = CLAMP_TO_EDGE */
    ctx->glTexImage2D(0x0DE1u, 0, 0x1908, w, h, 0, 0x1908u, 0x1401u, NULL);

    ctx->glGenFramebuffers(1, &ctx->fboId);
    ctx->glBindFramebuffer(0x8D40u, ctx->fboId);
    ctx->glFramebufferTexture2D(0x8D40u, 0x8CE0u, 0x0DE1u, ctx->fboTexId, 0);

    ctx->glGenRenderbuffers(1, &ctx->fboDepthRbo);
    ctx->glBindRenderbuffer(0x8D41u, ctx->fboDepthRbo);
    /* Try DEPTH24_STENCIL8 (0x88F0), fall back to DEPTH_COMPONENT16 (0x81A5) for GLES1.1 */
    ctx->glRenderbufferStorage(0x8D41u, 0x88F0u, w, h);
    ctx->glFramebufferRenderbuffer(0x8D40u, 0x8D00u, 0x8D41u, ctx->fboDepthRbo);
    ctx->glFramebufferRenderbuffer(0x8D40u, 0x8D20u, 0x8D41u, ctx->fboDepthRbo);

    if (ctx->glCheckFramebufferStatus(0x8D40u) != 0x8CD5u) {
        ctx->glFramebufferRenderbuffer(0x8D40u, 0x8D20u, 0x8D41u, 0);
        ctx->glRenderbufferStorage(0x8D41u, 0x81A5u, w, h); /* GL_DEPTH_COMPONENT16 */
        ctx->glFramebufferRenderbuffer(0x8D40u, 0x8D00u, 0x8D41u, ctx->fboDepthRbo);
    }

    unsigned int status = ctx->glCheckFramebufferStatus(0x8D40u);
    if (status != 0x8CD5u) {
        fprintf(stderr, "[OpenFalcon/Game] FBO incomplete (0x%x) for %dx%d\n", status, w, h);
    }
    ctx->glBindTexture(0x0DE1u, 0);
    ctx->glBindRenderbuffer(0x8D41u, 0);
    if (ctx->glGetError) {
        for (int i = 0; i < 8 && ctx->glGetError() != 0; ++i) {}
    }
    return ctx->fboId;
}

static inline bool of_game_init_gl_headless(OfGameGlApi requestedApi) {
    OfGameContext *ctx = of_game_global_ctx();
    if (!ctx->hdr && !of_game_init()) return false;
    if (ctx->eglReady) return true;

    const char *origWl = getenv("WAYLAND_DISPLAY");
    char savedWl[256] = {0};
    if (origWl && origWl[0]) {
        snprintf(savedWl, sizeof(savedWl), "%s", origWl);
        unsetenv("WAYLAND_DISPLAY");
    }

    const char *eglCands[] = {
        "libEGL.so.1", "libEGL.so", "/usr/lib/libEGL.so.1", "/usr/lib/aarch64-linux-gnu/libEGL.so.1"
    };
    ctx->eglHandle = of_game_open_first_lib(eglCands, sizeof(eglCands) / sizeof(eglCands[0]));
    if (!ctx->eglHandle) {
        fprintf(stderr, "[OpenFalcon/Game] Failed to dlopen libEGL\n");
        if (savedWl[0]) setenv("WAYLAND_DISPLAY", savedWl, 1);
        return false;
    }

    ctx->eglGetDisplay = (void *(*)(void *))dlsym(ctx->eglHandle, "eglGetDisplay");
    ctx->eglGetPlatformDisplay = (void *(*)(unsigned int, void *, const intptr_t *))dlsym(ctx->eglHandle, "eglGetPlatformDisplay");
    ctx->eglGetPlatformDisplayExt = (void *(*)(unsigned int, void *, const int *))dlsym(ctx->eglHandle, "eglGetPlatformDisplayEXT");
    ctx->eglInitialize = (unsigned int (*)(void *, int *, int *))dlsym(ctx->eglHandle, "eglInitialize");
    ctx->eglTerminate = (unsigned int (*)(void *))dlsym(ctx->eglHandle, "eglTerminate");
    ctx->eglQueryString = (const char *(*)(void *, int))dlsym(ctx->eglHandle, "eglQueryString");
    ctx->eglBindAPI = (unsigned int (*)(unsigned int))dlsym(ctx->eglHandle, "eglBindAPI");
    ctx->eglChooseConfig = (unsigned int (*)(void *, const int *, void **, int, int *))dlsym(ctx->eglHandle, "eglChooseConfig");
    ctx->eglCreatePbufferSurface = (void *(*)(void *, void *, const int *))dlsym(ctx->eglHandle, "eglCreatePbufferSurface");
    ctx->eglDestroySurface = (unsigned int (*)(void *, void *))dlsym(ctx->eglHandle, "eglDestroySurface");
    ctx->eglCreateContext = (void *(*)(void *, void *, void *, const int *))dlsym(ctx->eglHandle, "eglCreateContext");
    ctx->eglDestroyContext = (unsigned int (*)(void *, void *))dlsym(ctx->eglHandle, "eglDestroyContext");
    ctx->eglMakeCurrent = (unsigned int (*)(void *, void *, void *, void *))dlsym(ctx->eglHandle, "eglMakeCurrent");
    ctx->eglGetError = (int (*)(void))dlsym(ctx->eglHandle, "eglGetError");
    ctx->eglGetProcAddress = (void *(*)(const char *))dlsym(ctx->eglHandle, "eglGetProcAddress");

    if (!ctx->eglGetDisplay || !ctx->eglInitialize || !ctx->eglBindAPI ||
        !ctx->eglChooseConfig || !ctx->eglCreateContext || !ctx->eglMakeCurrent) {
        fprintf(stderr, "[OpenFalcon/Game] Missing required EGL entrypoints\n");
        if (savedWl[0]) setenv("WAYLAND_DISPLAY", savedWl, 1);
        return false;
    }

    if (requestedApi == OF_GAME_GL_ES1) {
        const char *cands[] = {
            "libmali.so.1", "libGLESv1_CM.so.1", "libGLESv1_CM.so",
            "/usr/lib/libmali.so.1", "/usr/lib/aarch64-linux-gnu/libGLESv1_CM.so.1"
        };
        ctx->glHandle = of_game_open_first_lib(cands, sizeof(cands) / sizeof(cands[0]));
    } else if (requestedApi == OF_GAME_GL_DESKTOP_COMPAT) {
        const char *cands[] = {
            "libGL.so.1", "libGL.so", "/usr/lib/x86_64-linux-gnu/libGL.so.1", "/usr/lib/aarch64-linux-gnu/libGL.so.1"
        };
        ctx->glHandle = of_game_open_first_lib(cands, sizeof(cands) / sizeof(cands[0]));
    } else {
        const char *cands[] = {
            "libGLESv2.so.2", "libGLESv2.so", "libmali.so.1",
            "/usr/lib/libGLESv2.so.2", "/usr/lib/aarch64-linux-gnu/libGLESv2.so.2",
            "libGL.so.1"
        };
        ctx->glHandle = of_game_open_first_lib(cands, sizeof(cands) / sizeof(cands[0]));
    }

    /* Probe headless EGLDisplay: non-master GBM -> Surfaceless Mesa -> Default -> Wayland */
    const char *gbmCands[] = {"libgbm.so.1", "/usr/lib/libgbm.so.1", "/usr/lib/libmali.so.1", "libgbm.so"};
    ctx->gbmHandle = of_game_open_first_lib(gbmCands, sizeof(gbmCands) / sizeof(gbmCands[0]));
    if (ctx->gbmHandle) {
        typedef void *(*GbmCreateFn)(int);
        GbmCreateFn createDev = (GbmCreateFn)dlsym(ctx->gbmHandle, "gbm_create_device");
        ctx->gbmDeviceDestroy = (void (*)(void *))dlsym(ctx->gbmHandle, "gbm_device_destroy");
        void *gbmWinsysSym = dlsym(ctx->eglHandle, "egl_winsys_get_implementation_gbm");
        if (!gbmWinsysSym) gbmWinsysSym = dlsym(ctx->gbmHandle, "egl_winsys_get_implementation_gbm");
        bool masterOnlyGbm =
            of_game_elf_module_references_symbol((void *)ctx->eglGetDisplay, "drmSetInterfaceVersion") ||
            (createDev && of_game_elf_module_references_symbol((void *)createDev, "drmSetInterfaceVersion")) ||
            (gbmWinsysSym && of_game_elf_module_references_symbol(gbmWinsysSym, "drmSetInterfaceVersion"));
        if (createDev && !masterOnlyGbm) {
            const char *renderBases[] = {"renderD128", "renderD129", "renderD130", "renderD131"};
            for (size_t i = 0; i < 4; ++i) {
                char drvLink[128], drvBuf[256], nodePath[64];
                snprintf(drvLink, sizeof(drvLink), "/sys/class/drm/%s/device/driver", renderBases[i]);
                ssize_t dlen = readlink(drvLink, drvBuf, sizeof(drvBuf) - 1);
                if (dlen > 0) {
                    drvBuf[dlen] = '\0';
                    if (strstr(drvBuf, "npu") || strstr(drvBuf, "NPU")) continue;
                }
                snprintf(nodePath, sizeof(nodePath), "/dev/dri/%s", renderBases[i]);
                int fd = open(nodePath, O_RDWR | O_CLOEXEC);
                if (fd < 0) continue;
                void *dev = createDev(fd);
                if (!dev) { close(fd); continue; }
                void *dpy = NULL;
                int maj = 0, min = 0;
                if (ctx->eglGetPlatformDisplayExt) dpy = ctx->eglGetPlatformDisplayExt(0x31D7u, dev, NULL);
                if (!dpy && ctx->eglGetPlatformDisplay) dpy = ctx->eglGetPlatformDisplay(0x31D7u, dev, NULL);
                if (!dpy && !ctx->eglGetPlatformDisplayExt && !ctx->eglGetPlatformDisplay) dpy = ctx->eglGetDisplay(dev);
                if (dpy && ctx->eglInitialize(dpy, &maj, &min) == 1u) {
                    ctx->eglDpy = dpy;
                    ctx->gbmDev = dev;
                    ctx->gbmFd = fd;
                    break;
                }
                if (ctx->gbmDeviceDestroy) ctx->gbmDeviceDestroy(dev);
                close(fd);
            }
        }
    }

    if (!ctx->eglDpy && ctx->eglGetPlatformDisplay) {
        void *dpy = ctx->eglGetPlatformDisplay(0x31DDu, NULL, NULL); /* EGL_PLATFORM_SURFACELESS_MESA */
        int maj = 0, min = 0;
        if (dpy && ctx->eglInitialize(dpy, &maj, &min) == 1u) ctx->eglDpy = dpy;
    }
    if (!ctx->eglDpy && ctx->eglGetPlatformDisplayExt) {
        void *dpy = ctx->eglGetPlatformDisplayExt(0x31DDu, NULL, NULL);
        int maj = 0, min = 0;
        if (dpy && ctx->eglInitialize(dpy, &maj, &min) == 1u) ctx->eglDpy = dpy;
    }
    if (!ctx->eglDpy) {
        if (savedWl[0]) setenv("WAYLAND_DISPLAY", savedWl, 1);
        void *dpy = ctx->eglGetDisplay(NULL);
        int maj = 0, min = 0;
        if (dpy && ctx->eglInitialize(dpy, &maj, &min) == 1u) ctx->eglDpy = dpy;
    }
    if (!ctx->eglDpy && savedWl[0]) {
        void *dpy = NULL;
        int maj = 0, min = 0;
        if (ctx->eglGetPlatformDisplayExt) dpy = ctx->eglGetPlatformDisplayExt(0x31D8u, NULL, NULL);
        if (!dpy && ctx->eglGetPlatformDisplay) dpy = ctx->eglGetPlatformDisplay(0x31D8u, NULL, NULL);
        if (dpy && ctx->eglInitialize(dpy, &maj, &min) == 1u) ctx->eglDpy = dpy;
    }
    if (savedWl[0]) setenv("WAYLAND_DISPLAY", savedWl, 1);

    if (!ctx->eglDpy) {
        fprintf(stderr, "[OpenFalcon/Game] eglInitialize failed (err=0x%x)\n",
                ctx->eglGetError ? ctx->eglGetError() : 0);
        return false;
    }

    const char *eglExts = ctx->eglQueryString ? ctx->eglQueryString(ctx->eglDpy, 0x3055) : NULL;
    bool hasSurfaceless = (eglExts && strstr(eglExts, "EGL_KHR_surfaceless_context") != NULL);

    bool useDesktopGl = (requestedApi == OF_GAME_GL_DESKTOP_COMPAT);
    if (!useDesktopGl && requestedApi == OF_GAME_GL_AUTO) {
        const char *apis = ctx->eglQueryString ? ctx->eglQueryString(ctx->eglDpy, 0x308D) : NULL; /* EGL_CLIENT_APIS */
        if (apis && !strstr(apis, "OpenGL_ES") && strstr(apis, "OpenGL")) {
            useDesktopGl = true;
        }
    }

    if (useDesktopGl) {
        if (ctx->eglBindAPI(0x30A2u) != 1u) { /* EGL_OPENGL_API */
            fprintf(stderr, "[OpenFalcon/Game] eglBindAPI(OPENGL) failed\n");
            return false;
        }
        if (!ctx->glHandle) {
            const char *cands[] = {"libGL.so.1", "libGL.so"};
            ctx->glHandle = of_game_open_first_lib(cands, 2);
        }
        const int cfgPbuf[] = {
            0x3033, 0x0001, /* SURFACE_TYPE, PBUFFER_BIT */
            0x3040, 0x0008, /* RENDERABLE_TYPE, EGL_OPENGL_BIT */
            0x3024, 8, 0x3023, 8, 0x3022, 8, 0x3021, 8,
            0x3025, 16,
            0x3038
        };
        const int cfgAny[] = {
            0x3040, 0x0008,
            0x3024, 8, 0x3023, 8, 0x3022, 8, 0x3021, 8,
            0x3038
        };
        void *cfg = NULL;
        int numCfg = 0;
        if (!(hasSurfaceless && ctx->eglChooseConfig(ctx->eglDpy, cfgAny, &cfg, 1, &numCfg) == 1u && numCfg > 0)) {
            if (!(ctx->eglChooseConfig(ctx->eglDpy, cfgPbuf, &cfg, 1, &numCfg) == 1u && numCfg > 0)) {
                ctx->eglChooseConfig(ctx->eglDpy, cfgAny, &cfg, 1, &numCfg);
            }
        }
        if (!cfg) return false;
        /* Request OpenGL 2.1 Compatibility for legacy fixed-function + FBO support */
        const int ctxCompat[] = {0x3098, 2, 0x30FB, 1, 0x30FD, 0x00000002, 0x3038};
        const int ctxPlain[] = {0x3038};
        ctx->eglCtx = ctx->eglCreateContext(ctx->eglDpy, cfg, NULL, ctxCompat);
        if (!ctx->eglCtx) ctx->eglCtx = ctx->eglCreateContext(ctx->eglDpy, cfg, NULL, ctxPlain);
        if (!ctx->eglCtx) return false;
        if (hasSurfaceless && ctx->eglMakeCurrent(ctx->eglDpy, NULL, NULL, ctx->eglCtx) == 1u) {
            ctx->eglSurf = NULL;
        } else {
            const int pbufAttribs[] = {0x3057, ctx->width > 16 ? ctx->width : 16, 0x3056, ctx->height > 16 ? ctx->height : 16, 0x3038};
            ctx->eglSurf = ctx->eglCreatePbufferSurface(ctx->eglDpy, cfg, pbufAttribs);
            if (!ctx->eglSurf || ctx->eglMakeCurrent(ctx->eglDpy, ctx->eglSurf, ctx->eglSurf, ctx->eglCtx) != 1u) return false;
        }
        ctx->activeGlApi = OF_GAME_GL_DESKTOP_COMPAT;
    } else {
        if (ctx->eglBindAPI(0x30A0u) != 1u) { /* EGL_OPENGL_ES_API */
            fprintf(stderr, "[OpenFalcon/Game] eglBindAPI(OPENGL_ES) failed\n");
            return false;
        }
        int esVer = (requestedApi == OF_GAME_GL_ES1) ? 1 : 2;
        int esBit = (esVer == 1) ? 0x0001 : 0x0004;
        const int cfgPbuf[] = {
            0x3033, 0x0001,
            0x3040, esBit,
            0x3024, 8, 0x3023, 8, 0x3022, 8, 0x3021, 8,
            0x3025, 16,
            0x3038
        };
        const int cfgAny[] = {
            0x3040, esBit,
            0x3024, 8, 0x3023, 8, 0x3022, 8, 0x3021, 8,
            0x3038
        };
        void *cfg = NULL;
        int numCfg = 0;
        if (!(hasSurfaceless && ctx->eglChooseConfig(ctx->eglDpy, cfgAny, &cfg, 1, &numCfg) == 1u && numCfg > 0)) {
            if (!(ctx->eglChooseConfig(ctx->eglDpy, cfgPbuf, &cfg, 1, &numCfg) == 1u && numCfg > 0)) {
                ctx->eglChooseConfig(ctx->eglDpy, cfgAny, &cfg, 1, &numCfg);
            }
        }
        if (!cfg) return false;
        const int ctxAttribs[] = {0x3098, esVer, 0x3038};
        ctx->eglCtx = ctx->eglCreateContext(ctx->eglDpy, cfg, NULL, ctxAttribs);
        if (!ctx->eglCtx) return false;
        if (hasSurfaceless && ctx->eglMakeCurrent(ctx->eglDpy, NULL, NULL, ctx->eglCtx) == 1u) {
            ctx->eglSurf = NULL;
        } else {
            const int pbufAttribs[] = {0x3057, ctx->width > 16 ? ctx->width : 16, 0x3056, ctx->height > 16 ? ctx->height : 16, 0x3038};
            ctx->eglSurf = ctx->eglCreatePbufferSurface(ctx->eglDpy, cfg, pbufAttribs);
            if (!ctx->eglSurf || ctx->eglMakeCurrent(ctx->eglDpy, ctx->eglSurf, ctx->eglSurf, ctx->eglCtx) != 1u) return false;
        }
        ctx->activeGlApi = (esVer == 1) ? OF_GAME_GL_ES1 : OF_GAME_GL_ES2;
    }

    ctx->glGenTextures = (void (*)(int, unsigned int *))of_game_gl_proc("glGenTextures");
    ctx->glDeleteTextures = (void (*)(int, const unsigned int *))of_game_gl_proc("glDeleteTextures");
    ctx->glBindTexture = (void (*)(unsigned int, unsigned int))of_game_gl_proc("glBindTexture");
    ctx->glTexParameteri = (void (*)(unsigned int, unsigned int, int))of_game_gl_proc("glTexParameteri");
    ctx->glTexImage2D = (void (*)(unsigned int, int, int, int, int, int, unsigned int, unsigned int, const void *))of_game_gl_proc("glTexImage2D");
    ctx->glPixelStorei = (void (*)(unsigned int, int))of_game_gl_proc("glPixelStorei");
    ctx->glReadPixels = (void (*)(int, int, int, int, unsigned int, unsigned int, void *))of_game_gl_proc("glReadPixels");
    ctx->glFlush = (void (*)(void))of_game_gl_proc("glFlush");
    ctx->glFinish = (void (*)(void))of_game_gl_proc("glFinish");
    ctx->glGetString = (const unsigned char *(*)(unsigned int))of_game_gl_proc("glGetString");
    ctx->glGetError = (unsigned int (*)(void))of_game_gl_proc("glGetError");

    const bool preferOesFbo = (ctx->activeGlApi == OF_GAME_GL_ES1);
#define OF_RESOLVE_FBO_FN(field, baseName, oesName, fnType) \
    do { \
        const char *first = preferOesFbo ? (oesName) : (baseName); \
        const char *second = preferOesFbo ? (baseName) : (oesName); \
        ctx->field = (fnType)of_game_gl_proc(first); \
        if (!ctx->field) ctx->field = (fnType)of_game_gl_proc(second); \
    } while (0)

    OF_RESOLVE_FBO_FN(glGenFramebuffers, "glGenFramebuffers", "glGenFramebuffersOES", void (*)(int, unsigned int *));
    OF_RESOLVE_FBO_FN(glDeleteFramebuffers, "glDeleteFramebuffers", "glDeleteFramebuffersOES", void (*)(int, const unsigned int *));
    OF_RESOLVE_FBO_FN(glBindFramebuffer, "glBindFramebuffer", "glBindFramebufferOES", void (*)(unsigned int, unsigned int));
    OF_RESOLVE_FBO_FN(glFramebufferTexture2D, "glFramebufferTexture2D", "glFramebufferTexture2DOES", void (*)(unsigned int, unsigned int, unsigned int, unsigned int, int));
    OF_RESOLVE_FBO_FN(glGenRenderbuffers, "glGenRenderbuffers", "glGenRenderbuffersOES", void (*)(int, unsigned int *));
    OF_RESOLVE_FBO_FN(glDeleteRenderbuffers, "glDeleteRenderbuffers", "glDeleteRenderbuffersOES", void (*)(int, const unsigned int *));
    OF_RESOLVE_FBO_FN(glBindRenderbuffer, "glBindRenderbuffer", "glBindRenderbufferOES", void (*)(unsigned int, unsigned int));
    OF_RESOLVE_FBO_FN(glRenderbufferStorage, "glRenderbufferStorage", "glRenderbufferStorageOES", void (*)(unsigned int, unsigned int, int, int));
    OF_RESOLVE_FBO_FN(glFramebufferRenderbuffer, "glFramebufferRenderbuffer", "glFramebufferRenderbufferOES", void (*)(unsigned int, unsigned int, unsigned int, unsigned int));
    OF_RESOLVE_FBO_FN(glCheckFramebufferStatus, "glCheckFramebufferStatus", "glCheckFramebufferStatusOES", unsigned int (*)(unsigned int));
#undef OF_RESOLVE_FBO_FN

    if (!ctx->glGenFramebuffers || !ctx->glBindFramebuffer || !ctx->glReadPixels) {
        fprintf(stderr, "[OpenFalcon/Game] Missing FBO or glReadPixels entrypoints\n");
        return false;
    }

    ctx->eglReady = true;
    if (of_game_ensure_gl_fbo(ctx->width, ctx->height) == 0) {
        ctx->eglReady = false;
        return false;
    }

    const char *ven = ctx->glGetString ? (const char *)ctx->glGetString(0x1F00u) : NULL;
    const char *ren = ctx->glGetString ? (const char *)ctx->glGetString(0x1F01u) : NULL;
    const char *ver = ctx->glGetString ? (const char *)ctx->glGetString(0x1F02u) : NULL;
    fprintf(stderr, "[OpenFalcon/Game] Headless GL ready (api=%d vendor='%s' renderer='%s' version='%s')\n",
            (int)ctx->activeGlApi, ven ? ven : "", ren ? ren : "", ver ? ver : "");
    return true;
}

static inline bool of_game_present_gl_fbo(void) {
    OfGameContext *ctx = of_game_global_ctx();
    if (!ctx->eglReady || !ctx->hdr || !ctx->shmMap || ctx->fboId == 0) return false;

    ctx->glBindFramebuffer(0x8D40u, ctx->fboId);
    ctx->glPixelStorei(0x0D05u, 4); /* GL_PACK_ALIGNMENT */
    if (ctx->glFinish) ctx->glFinish();
    else if (ctx->glFlush) ctx->glFlush();

    size_t rowBytes = (size_t)ctx->fboW * 4u;
    size_t needBytes = rowBytes * (size_t)ctx->fboH;
    if (ctx->readBufCap < needBytes) {
        uint8_t *nb = (uint8_t *)realloc(ctx->readBuf, needBytes);
        if (!nb) return false;
        ctx->readBuf = nb;
        ctx->readBufCap = needBytes;
    }

    ctx->glReadPixels(0, 0, ctx->fboW, ctx->fboH, 0x1908u, 0x1401u, ctx->readBuf);

    int nextSlot = 1 - (ctx->curSlot & 1);
    uint8_t *dstBase = ctx->shmMap + ctx->hdr->uiOffset[nextSlot];
    int outW = (ctx->fboW < ctx->width) ? ctx->fboW : ctx->width;
    int outH = (ctx->fboH < ctx->height) ? ctx->fboH : ctx->height;
    size_t copyRows = (size_t)outH;
    size_t copyPixels = (size_t)outW;
    size_t dstStride = (size_t)outW * 4u;

    for (size_t y = 0; y < copyRows; ++y) {
        size_t srcY = (size_t)ctx->fboH - 1u - y;
        const uint32_t *src32 = (const uint32_t *)(ctx->readBuf + srcY * rowBytes);
        uint32_t *dst32 = (uint32_t *)(dstBase + y * dstStride);
        for (size_t x = 0; x < copyPixels; ++x) {
            uint32_t px = src32[x];
            dst32[x] = (px & 0xFF00FF00u) | ((px & 0x00FF0000u) >> 16) | ((px & 0x000000FFu) << 16);
        }
    }

    ctx->curSlot = nextSlot;
    __atomic_store_n(&ctx->hdr->uiReadySlot, (uint32_t)nextSlot, __ATOMIC_RELEASE);
    uint32_t seq = __atomic_add_fetch(&ctx->hdr->uiFrameSeq, 1u, __ATOMIC_RELEASE);
    __atomic_store_n(&ctx->hdr->bootDone, 1u, __ATOMIC_RELEASE);

    OfGameIpcMsg msg;
    memset(&msg, 0, sizeof(msg));
    msg.type = OF_GAME_IPC_FRAME_PRESENTED;
    msg.param0 = seq;
    msg.param1 = (uint32_t)nextSlot;
    msg.reserved = (((uint32_t)outW & 0xFFFFu) << 16) | ((uint32_t)outH & 0xFFFFu);
    msg.x = ctx->nearestScale ? 1.0f : 0.0f;
    return of_game_send_ipc(&msg);
}

#endif /* OF_GAME_ENABLE_EGL */

static inline void of_game_shutdown(void) {
    OfGameContext *ctx = of_game_global_ctx();
#ifdef OF_GAME_ENABLE_EGL
    if (ctx->eglReady) {
        if (ctx->eglMakeCurrent && ctx->eglDpy && ctx->eglCtx) {
            ctx->eglMakeCurrent(ctx->eglDpy, ctx->eglSurf, ctx->eglSurf, ctx->eglCtx);
        }
        of_game_destroy_gl_fbo();
        if (ctx->eglMakeCurrent && ctx->eglDpy) {
            ctx->eglMakeCurrent(ctx->eglDpy, NULL, NULL, NULL);
        }
        if (ctx->eglDestroySurface && ctx->eglDpy && ctx->eglSurf) {
            ctx->eglDestroySurface(ctx->eglDpy, ctx->eglSurf);
            ctx->eglSurf = NULL;
        }
        if (ctx->eglDestroyContext && ctx->eglDpy && ctx->eglCtx) {
            ctx->eglDestroyContext(ctx->eglDpy, ctx->eglCtx);
            ctx->eglCtx = NULL;
        }
        if (ctx->eglTerminate && ctx->eglDpy) {
            ctx->eglTerminate(ctx->eglDpy);
            ctx->eglDpy = NULL;
        }
        ctx->eglReady = false;
    }
    if (ctx->readBuf) {
        free(ctx->readBuf);
        ctx->readBuf = NULL;
        ctx->readBufCap = 0;
    }
    if (ctx->gbmDev && ctx->gbmDeviceDestroy) {
        ctx->gbmDeviceDestroy(ctx->gbmDev);
        ctx->gbmDev = NULL;
    }
    if (ctx->gbmFd >= 0) {
        close(ctx->gbmFd);
        ctx->gbmFd = -1;
    }
#endif
    if (ctx->audioRing) {
        __atomic_store_n(&ctx->audioRing->active, 0u, __ATOMIC_RELEASE);
        munmap(ctx->audioRing, ctx->audioSize);
        ctx->audioRing = NULL;
        ctx->audioSize = 0;
    }
    if (ctx->shmMap) {
        munmap(ctx->shmMap, ctx->shmSize);
        ctx->shmMap = NULL;
        ctx->hdr = NULL;
        ctx->shmSize = 0;
    }
    if (ctx->ipcFd >= 0) {
        close(ctx->ipcFd);
        ctx->ipcFd = -1;
    }
    if (ctx->shmFd >= 0) {
        close(ctx->shmFd);
        ctx->shmFd = -1;
    }
    if (ctx->audioFd >= 0) {
        close(ctx->audioFd);
        ctx->audioFd = -1;
    }
}

#ifdef __cplusplus
}
#endif
