// SPDX-License-Identifier: MIT
#define WL_EGL_PLATFORM 1

#include "wl_gles_renderer.h"
#include "openfalcon/font_manager.h"
#include "openfalcon/gst_pipeline_underlay.h"
#include "openfalcon/platform_config.h"
#include "openfalcon/richtext.h"
#include "openfalcon/runtime_env.h"

#define STB_RECT_PACK_IMPLEMENTATION
#include "../../third_party/stb/stb_rect_pack.h"

#include <wayland-client.h>
#include <wayland-egl.h>
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES2/gl2.h>
#ifndef EGL_PLATFORM_WAYLAND_KHR
#define EGL_PLATFORM_WAYLAND_KHR 0x31D8
#endif

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <unistd.h>
#include <utility>

namespace openfalcon {

namespace {

int64_t monotonicUs() {
    struct timespec ts{};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<int64_t>(ts.tv_sec) * 1000000LL + ts.tv_nsec / 1000LL;
}

size_t calcGlTexBytes(int w, int h) {
    return (w > 0 && h > 0) ? static_cast<size_t>(w) * static_cast<size_t>(h) * 4ULL : 0ULL;
}

size_t nextUtf8Step(const std::string &s, size_t pos) {
    if (pos >= s.size()) return s.size();
    unsigned char c = static_cast<unsigned char>(s[pos]);
    if (c < 0x80) return pos + 1;
    if ((c & 0xE0) == 0xC0) return std::min(s.size(), pos + 2);
    if ((c & 0xF0) == 0xE0) return std::min(s.size(), pos + 3);
    if ((c & 0xF8) == 0xF0) return std::min(s.size(), pos + 4);
    return pos + 1;
}

void popLastUtf8Char(std::string &s) {
    if (s.empty()) return;
    size_t i = s.size() - 1;
    while (i > 0 && (static_cast<unsigned char>(s[i]) & 0xC0) == 0x80) {
        --i;
    }
    s.erase(i);
}

struct Hash64 {
    uint64_t h = 14695981039346656037ULL;
    void addBytes(const void *p, size_t n) {
        const auto *b = static_cast<const uint8_t *>(p);
        for (size_t i = 0; i < n; ++i) {
            h ^= b[i];
            h *= 1099511628211ULL;
        }
    }
    void addInt(int32_t v) { addBytes(&v, sizeof(v)); }
    void addStr(const std::string &s) {
        int32_t len = static_cast<int32_t>(s.size());
        addInt(len);
        if (!s.empty()) addBytes(s.data(), s.size());
    }
};

static const char *const kVertShaderSrc = R"GLSL(
attribute vec4 aPosUV;
attribute vec4 aColor;
attribute vec4 aBox;
attribute vec4 aRadii;
attribute vec2 aParams;

uniform vec2 uScreenSize;
uniform float uFlip180;

varying vec4 vScreenUV;
varying vec4 vColor;
varying vec4 vBox;
varying vec4 vRadii;
varying vec2 vParams;

void main() {
    vec2 ndc = vec2((aPosUV.x / uScreenSize.x) * 2.0 - 1.0,
                    1.0 - (aPosUV.y / uScreenSize.y) * 2.0);
    if (uFlip180 > 0.5) {
        ndc = -ndc;
    }
    gl_Position = vec4(ndc, 0.0, 1.0);
    vScreenUV = aPosUV;
    vColor = aColor;
    vBox = aBox;
    vRadii = aRadii;
    vParams = aParams;
}
)GLSL";

static const char *const kFragShaderSrc = R"GLSL(
#ifdef GL_FRAGMENT_PRECISION_HIGH
precision highp float;
#else
precision mediump float;
#endif

uniform sampler2D uTex;
uniform vec4 uClipBox;
uniform vec4 uClipRadii;

varying vec4 vScreenUV;
varying vec4 vColor;
varying vec4 vBox;
varying vec4 vRadii;
varying vec2 vParams;

float sdRoundBox4(vec2 p, vec2 b, vec4 r) {
    vec2 rx = (p.x > 0.0) ? r.yz : r.xw; // (tr, br) vs (tl, bl)
    float rr = min((p.y > 0.0) ? rx.y : rx.x, min(b.x, b.y));
    vec2 q = abs(p) - b + vec2(rr);
    return min(max(q.x, q.y), 0.0) + length(max(q, 0.0)) - rr;
}

void main() {
    vec2 sp = vScreenUV.xy;
    float clipCov = 1.0;
    float maxClipR = max(max(uClipRadii.x, uClipRadii.y), max(uClipRadii.z, uClipRadii.w));
    if (maxClipR > 0.25) {
        clipCov = clamp(0.5 - sdRoundBox4(sp - uClipBox.xy, uClipBox.zw, uClipRadii), 0.0, 1.0);
        if (clipCov <= 0.001) discard;
    }

    vec2 p = sp - vBox.xy;
    vec2 b = vBox.zw;
    float bw = vParams.x;
    float mode = vParams.y;
    float maxR = max(max(vRadii.x, vRadii.y), max(vRadii.z, vRadii.w));

    vec4 outCol;
    if (mode < 0.5) {
        float cov = clamp(0.5 - sdRoundBox4(p, b, vRadii), 0.0, 1.0) * clipCov;
        outCol = vColor * cov;
    } else if (mode < 1.5) {
        float dOut = sdRoundBox4(p, b, vRadii);
        float dIn = sdRoundBox4(p, max(b - vec2(bw), vec2(0.0)), max(vRadii - vec4(bw), vec4(0.0)));
        float cov = clamp(0.5 - dOut, 0.0, 1.0) * clamp(0.5 + dIn, 0.0, 1.0) * clipCov;
        outCol = vColor * cov;
    } else {
        vec4 rawTex = texture2D(uTex, vScreenUV.zw);
        vec4 tex = (mode > 2.5) ? rawTex : rawTex.bgra;
        float boxCov = (maxR > 0.25)
            ? clamp(0.5 - sdRoundBox4(p, b, vRadii), 0.0, 1.0)
            : clamp(0.5 - max(abs(p.x) - b.x, abs(p.y) - b.y), 0.0, 1.0);
        outCol = tex * (vColor.a * boxCov * clipCov);
    }
    gl_FragColor = outCol;
}
)GLSL";

GLuint compileGlShader(GLenum type, const char *src) {
    GLuint sh = glCreateShader(type);
    if (!sh) return 0;
    glShaderSource(sh, 1, &src, nullptr);
    glCompileShader(sh);
    GLint ok = 0;
    glGetShaderiv(sh, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        char log[512] = {0};
        glGetShaderInfoLog(sh, sizeof(log) - 1, nullptr, log);
        fprintf(stderr, "[OpenFalcon/GLES2] Shader compile error: %s\n", log);
        glDeleteShader(sh);
        return 0;
    }
    return sh;
}

} // namespace

struct Gles2Renderer::TextAtlasPage {
    uint32_t tex = 0;
    uint64_t lastResetFrame = 0;
    uint64_t lastUseFrame = 0;
    stbrp_context ctx{};
    std::vector<stbrp_node> nodes;

    TextAtlasPage() : nodes(static_cast<size_t>(Gles2Renderer::kTextAtlasSize)) {}
};

Gles2Renderer::Gles2Renderer() {
    mBatch.reserve(2048);
}

Gles2Renderer::~Gles2Renderer() {
    shutdown();
}

bool Gles2Renderer::init(struct wl_display *display, struct wl_surface *surface, int bufW, int bufH) {
    if (!display || !surface || bufW <= 0 || bufH <= 0) return false;

    if (const char *envBackend = getenv("OPENFALCON_RENDERER")) {
        if (strcmp(envBackend, "shm") == 0 || strcmp(envBackend, "cairo") == 0 ||
            strcmp(envBackend, "cpu") == 0 || strcmp(envBackend, "0") == 0) {
            fprintf(stderr, "[OpenFalcon] GPU renderer disabled via OPENFALCON_RENDERER=%s (using Cairo-SHM)\n",
                    envBackend);
            return false;
        }
    }

    mBufW = bufW;
    mBufH = bufH;

    EGLDisplay edpy = EGL_NO_DISPLAY;
    using PfnEglGetPlatformDisplay =
        EGLDisplay (EGLAPIENTRY *)(EGLenum platform, void *native_display, const intptr_t *attrib_list);
    auto getPlatformDpy =
        reinterpret_cast<PfnEglGetPlatformDisplay>(eglGetProcAddress("eglGetPlatformDisplay"));
    if (getPlatformDpy) {
        edpy = getPlatformDpy(EGL_PLATFORM_WAYLAND_KHR, display, nullptr);
    }
    if (edpy == EGL_NO_DISPLAY) {
        auto getPlatformDpyExt =
            reinterpret_cast<PFNEGLGETPLATFORMDISPLAYEXTPROC>(eglGetProcAddress("eglGetPlatformDisplayEXT"));
        if (getPlatformDpyExt) {
            edpy = getPlatformDpyExt(EGL_PLATFORM_WAYLAND_KHR, display, nullptr);
        }
    }
    if (edpy == EGL_NO_DISPLAY) {
        edpy = eglGetDisplay(reinterpret_cast<EGLNativeDisplayType>(display));
    }
    if (edpy == EGL_NO_DISPLAY) {
        fprintf(stderr, "[OpenFalcon/GLES2] eglGetDisplay failed, falling back to Cairo-SHM\n");
        return false;
    }

    EGLint maj = 0, min = 0;
    if (!eglInitialize(edpy, &maj, &min)) {
        fprintf(stderr, "[OpenFalcon/GLES2] eglInitialize failed (0x%x), falling back to Cairo-SHM\n",
                eglGetError());
        return false;
    }

    if (!eglBindAPI(EGL_OPENGL_ES_API)) {
        eglTerminate(edpy);
        return false;
    }

    EGLConfig cfg = nullptr;
    EGLint numCfg = 0;
    const EGLint cfgAttribsAlpha[] = {
        EGL_SURFACE_TYPE, EGL_WINDOW_BIT,
        EGL_RED_SIZE, 8,
        EGL_GREEN_SIZE, 8,
        EGL_BLUE_SIZE, 8,
        EGL_ALPHA_SIZE, 8,
        EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT,
        EGL_NONE
    };
    const EGLint cfgAttribsOpaque[] = {
        EGL_SURFACE_TYPE, EGL_WINDOW_BIT,
        EGL_RED_SIZE, 8,
        EGL_GREEN_SIZE, 8,
        EGL_BLUE_SIZE, 8,
        EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT,
        EGL_NONE
    };
    if (!eglChooseConfig(edpy, cfgAttribsAlpha, &cfg, 1, &numCfg) || numCfg < 1) {
        if (!eglChooseConfig(edpy, cfgAttribsOpaque, &cfg, 1, &numCfg) || numCfg < 1) {
            fprintf(stderr, "[OpenFalcon/GLES2] No suitable EGLConfig found\n");
            eglTerminate(edpy);
            return false;
        }
    }

    const EGLint ctxAttribs[] = {
        EGL_CONTEXT_CLIENT_VERSION, 2,
        EGL_NONE
    };
    EGLContext ectx = eglCreateContext(edpy, cfg, EGL_NO_CONTEXT, ctxAttribs);
    if (ectx == EGL_NO_CONTEXT) {
        fprintf(stderr, "[OpenFalcon/GLES2] eglCreateContext failed (0x%x)\n", eglGetError());
        eglTerminate(edpy);
        return false;
    }

    mWlEglWindow = wl_egl_window_create(surface, bufW, bufH);
    if (!mWlEglWindow) {
        eglDestroyContext(edpy, ectx);
        eglTerminate(edpy);
        return false;
    }

    EGLSurface esurf = eglCreateWindowSurface(
        edpy, cfg, reinterpret_cast<EGLNativeWindowType>(mWlEglWindow), nullptr);
    if (esurf == EGL_NO_SURFACE) {
        fprintf(stderr, "[OpenFalcon/GLES2] eglCreateWindowSurface failed (0x%x)\n", eglGetError());
        wl_egl_window_destroy(mWlEglWindow);
        mWlEglWindow = nullptr;
        eglDestroyContext(edpy, ectx);
        eglTerminate(edpy);
        return false;
    }

    if (!eglMakeCurrent(edpy, esurf, esurf, ectx)) {
        fprintf(stderr, "[OpenFalcon/GLES2] eglMakeCurrent failed (0x%x)\n", eglGetError());
        eglDestroySurface(edpy, esurf);
        wl_egl_window_destroy(mWlEglWindow);
        mWlEglWindow = nullptr;
        eglDestroyContext(edpy, ectx);
        eglTerminate(edpy);
        return false;
    }

    // Non-blocking swap so OpenFalcon's single-threaded poll() loop never stalls
    eglSwapInterval(edpy, 0);

    mEglDisplay = edpy;
    mEglContext = ectx;
    mEglSurface = esurf;

    GLuint vs = compileGlShader(GL_VERTEX_SHADER, kVertShaderSrc);
    GLuint fs = compileGlShader(GL_FRAGMENT_SHADER, kFragShaderSrc);
    if (!vs || !fs) {
        if (vs) glDeleteShader(vs);
        if (fs) glDeleteShader(fs);
        shutdown();
        return false;
    }

    GLuint prog = glCreateProgram();
    glAttachShader(prog, vs);
    glAttachShader(prog, fs);
    glLinkProgram(prog);
    glDeleteShader(vs);
    glDeleteShader(fs);

    GLint linked = 0;
    glGetProgramiv(prog, GL_LINK_STATUS, &linked);
    if (!linked) {
        char log[512] = {0};
        glGetProgramInfoLog(prog, sizeof(log) - 1, nullptr, log);
        fprintf(stderr, "[OpenFalcon/GLES2] Program link error: %s\n", log);
        glDeleteProgram(prog);
        shutdown();
        return false;
    }

    mProgram = prog;
    mAttrPosUV   = glGetAttribLocation(prog, "aPosUV");
    mAttrColor   = glGetAttribLocation(prog, "aColor");
    mAttrBox     = glGetAttribLocation(prog, "aBox");
    mAttrRadii   = glGetAttribLocation(prog, "aRadii");
    mAttrParams  = glGetAttribLocation(prog, "aParams");

    mUniScreenSize = glGetUniformLocation(prog, "uScreenSize");
    mUniFlip180    = glGetUniformLocation(prog, "uFlip180");
    mUniTex        = glGetUniformLocation(prog, "uTex");
    mUniClipBox    = glGetUniformLocation(prog, "uClipBox");
    mUniClipRadii  = glGetUniformLocation(prog, "uClipRadii");

    const auto envCfg = readRuntimeEnvSnapshot();
    auto isDisabledFlag = [](const std::string &v) {
        return v == "0" || v == "false" || v == "FALSE" || v == "off" || v == "OFF";
    };
    mTextAtlasEnabled = !isDisabledFlag(envCfg.textAtlasOverride);
    if (envCfg.subpixelTextOverride == "1" || envCfg.subpixelTextOverride == "true" ||
        envCfg.subpixelTextOverride == "always") {
        mSubpixelTextMode = SubpixelTextMode::Always;
    } else if (isDisabledFlag(envCfg.subpixelTextOverride) || envCfg.subpixelTextOverride == "never") {
        mSubpixelTextMode = SubpixelTextMode::Never;
    } else {
        mSubpixelTextMode = SubpixelTextMode::Auto;
    }

    glGenBuffers(static_cast<GLsizei>(kVboRingSlots), mVboRing);
    mActiveVboSlot = 0;
    mFrameDrawCalls = 0;
    mLastFrameDrawCalls = 0;

    GLuint wtex = 0;
    glGenTextures(1, &wtex);
    glBindTexture(GL_TEXTURE_2D, wtex);
    const uint8_t whitePx[4] = {255, 255, 255, 255};
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 1, 1, 0, GL_RGBA, GL_UNSIGNED_BYTE, whitePx);
    mWhiteTex = wtex;

    const char *vend = reinterpret_cast<const char *>(glGetString(GL_VENDOR));
    const char *rend = reinterpret_cast<const char *>(glGetString(GL_RENDERER));
    const char *ver  = reinterpret_cast<const char *>(glGetString(GL_VERSION));
    const char *glExts = reinterpret_cast<const char *>(glGetString(GL_EXTENSIONS));
    const char *eglExts = eglQueryString(static_cast<EGLDisplay>(mEglDisplay), EGL_EXTENSIONS);
    mGlVendor   = vend ? vend : "Unknown";
    mGlRenderer = rend ? rend : "OpenGL ES 2.0";
    mGlVersion  = ver  ? ver  : "GLES2";
    mSummary    = "GLES2 (" + mGlRenderer + ")";

    // Resolve optional zero-copy DMA-BUF EGLImage + native fence wait entrypoints.
    mSupportsDmaBufImport = false;
    mSupportsNativeFenceWait = false;
    const bool dmabufAllowed = !isDisabledFlag(envCfg.subengineDmaBufOverride);
    if (dmabufAllowed && eglExts && glExts &&
        std::strstr(eglExts, "EGL_EXT_image_dma_buf_import") != nullptr &&
        std::strstr(glExts, "GL_OES_EGL_image") != nullptr) {
        mEglCreateImageKhr = reinterpret_cast<decltype(mEglCreateImageKhr)>(
            eglGetProcAddress("eglCreateImageKHR"));
        mEglDestroyImageKhr = reinterpret_cast<decltype(mEglDestroyImageKhr)>(
            eglGetProcAddress("eglDestroyImageKHR"));
        mGlEglImageTargetTexture2dOes = reinterpret_cast<decltype(mGlEglImageTargetTexture2dOes)>(
            eglGetProcAddress("glEGLImageTargetTexture2DOES"));
        if (mEglCreateImageKhr && mEglDestroyImageKhr && mGlEglImageTargetTexture2dOes) {
            mSupportsDmaBufImport = true;
            if (std::strstr(eglExts, "EGL_KHR_wait_sync") != nullptr &&
                std::strstr(eglExts, "EGL_ANDROID_native_fence_sync") != nullptr) {
                mEglCreateSyncKhr = reinterpret_cast<decltype(mEglCreateSyncKhr)>(
                    eglGetProcAddress("eglCreateSyncKHR"));
                mEglDestroySyncKhr = reinterpret_cast<decltype(mEglDestroySyncKhr)>(
                    eglGetProcAddress("eglDestroySyncKHR"));
                mEglWaitSyncKhr = reinterpret_cast<decltype(mEglWaitSyncKhr)>(
                    eglGetProcAddress("eglWaitSyncKHR"));
                if (mEglCreateSyncKhr && mEglDestroySyncKhr && mEglWaitSyncKhr) {
                    mSupportsNativeFenceWait = true;
                }
            }
        }
    }

    mReady = true;
    fprintf(stderr, "[OpenFalcon] GPU acceleration enabled: %s | %s (%dx%d Wayland-EGL, dmabuf=%d, fence=%d)\n",
            mGlRenderer.c_str(), mGlVersion.c_str(), bufW, bufH,
            mSupportsDmaBufImport ? 1 : 0, mSupportsNativeFenceWait ? 1 : 0);
    return true;
}

bool Gles2Renderer::importDmaBufRing(int nodeId,
                                     uint64_t ringId,
                                     int w,
                                     int h,
                                     uint32_t drmFourcc,
                                     const int fds[4],
                                     const uint32_t pitches[4]) {
    if (!mReady || !mSupportsDmaBufImport || !mEglDisplay || !mEglContext ||
        nodeId <= 0 || ringId == 0 || w <= 0 || h <= 0 || !fds || !pitches) {
        return false;
    }
    constexpr unsigned int kEglLinuxDmaBufExt = 0x3270u;
    constexpr int32_t kEglWidth = 0x3057;
    constexpr int32_t kEglHeight = 0x3056;
    constexpr int32_t kEglLinuxDrmFourccExt = 0x3271;
    constexpr int32_t kEglDmaBufPlane0FdExt = 0x3272;
    constexpr int32_t kEglDmaBufPlane0OffsetExt = 0x3273;
    constexpr int32_t kEglDmaBufPlane0PitchExt = 0x3274;
    constexpr int32_t kEglNoneLocal = 0x3038;

    EGLDisplay edpy = static_cast<EGLDisplay>(mEglDisplay);
    EGLSurface esurf = static_cast<EGLSurface>(mEglSurface);
    EGLContext ectx = static_cast<EGLContext>(mEglContext);
    eglMakeCurrent(edpy, esurf, esurf, ectx);

    releaseDmaBufRing(nodeId);
    while (glGetError() != GL_NO_ERROR) {}

    DmaBufRingEntry entry{};
    entry.ringId = ringId;
    entry.w = w;
    entry.h = h;
    bool ok = true;

    for (size_t i = 0; i < 4; ++i) {
        if (fds[i] < 0 || pitches[i] == 0) {
            ok = false;
            break;
        }
        const int32_t attribs[] = {
            kEglWidth, w,
            kEglHeight, h,
            kEglLinuxDrmFourccExt, static_cast<int32_t>(drmFourcc),
            kEglDmaBufPlane0FdExt, fds[i],
            kEglDmaBufPlane0OffsetExt, 0,
            kEglDmaBufPlane0PitchExt, static_cast<int32_t>(pitches[i]),
            kEglNoneLocal
        };
        void *img = mEglCreateImageKhr(edpy, EGL_NO_CONTEXT, kEglLinuxDmaBufExt, nullptr, attribs);
        if (!img) {
            ok = false;
            break;
        }
        entry.images[i] = img;
        GLuint tex = 0;
        glGenTextures(1, &tex);
        if (!tex) {
            ok = false;
            break;
        }
        entry.texs[i] = tex;
        glBindTexture(GL_TEXTURE_2D, tex);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        mGlEglImageTargetTexture2dOes(GL_TEXTURE_2D, img);
        if (glGetError() != GL_NO_ERROR) {
            ok = false;
            break;
        }
    }

    if (mBoundTex) {
        glBindTexture(GL_TEXTURE_2D, mBoundTex);
    }

    if (!ok) {
        for (size_t i = 0; i < 4; ++i) {
            if (entry.texs[i]) {
                GLuint t = entry.texs[i];
                glDeleteTextures(1, &t);
            }
            if (entry.images[i]) {
                mEglDestroyImageKhr(edpy, entry.images[i]);
            }
        }
        fprintf(stderr, "[OpenFalcon/GLES2] DMA-BUF ring import failed for node=%d (%dx%d)\n", nodeId, w, h);
        return false;
    }

    mDmaBufRingCache[nodeId] = entry;
    fprintf(stderr, "[OpenFalcon/GLES2] Imported zero-copy DMA-BUF ring for node=%d ring=%llu (%dx%d fourcc=0x%08x)\n",
            nodeId, static_cast<unsigned long long>(ringId), w, h, drmFourcc);
    return true;
}

void Gles2Renderer::releaseDmaBufRing(int nodeId) {
    auto it = mDmaBufRingCache.find(nodeId);
    if (it == mDmaBufRingCache.end()) return;
    if (mEglDisplay && mEglContext) {
        EGLDisplay edpy = static_cast<EGLDisplay>(mEglDisplay);
        eglMakeCurrent(edpy,
                       static_cast<EGLSurface>(mEglSurface),
                       static_cast<EGLSurface>(mEglSurface),
                       static_cast<EGLContext>(mEglContext));
        for (size_t i = 0; i < 4; ++i) {
            if (it->second.texs[i]) {
                GLuint t = it->second.texs[i];
                if (mBoundTex == t) mBoundTex = mWhiteTex;
                glDeleteTextures(1, &t);
            }
            if (it->second.images[i] && mEglDestroyImageKhr) {
                mEglDestroyImageKhr(edpy, it->second.images[i]);
            }
        }
    }
    mDmaBufRingCache.erase(it);
}

void Gles2Renderer::clearCaches() {
    if (mRotSubtreeSurf) {
        cairo_surface_destroy(mRotSubtreeSurf);
        mRotSubtreeSurf = nullptr;
        mRotSubtreeW = 0;
        mRotSubtreeH = 0;
    }
    if (!mEglDisplay || !mEglContext) {
        mImageTexCache.clear();
        mImageTexBytes = 0;
        mTextTexCache.clear();
        mTextTexBytes = 0;
        mTextAtlasPages.clear();
        mCanvasTexCache.clear();
        mDmaBufRingCache.clear();
        mRotSubtreeTex = 0;
        mUnderlayTex = 0;
        mUnderlayTexW = 0;
        mUnderlayTexH = 0;
        mUnderlayTexSeq = 0;
        return;
    }
    eglMakeCurrent(static_cast<EGLDisplay>(mEglDisplay),
                   static_cast<EGLSurface>(mEglSurface),
                   static_cast<EGLSurface>(mEglSurface),
                   static_cast<EGLContext>(mEglContext));

    for (auto &kv : mImageTexCache) {
        if (kv.second.tex) {
            GLuint t = kv.second.tex;
            glDeleteTextures(1, &t);
        }
    }
    mImageTexCache.clear();
    mImageTexBytes = 0;

    for (auto &kv : mTextTexCache) {
        if (kv.second.atlasPage < 0 && kv.second.tex) {
            GLuint t = kv.second.tex;
            glDeleteTextures(1, &t);
        }
    }
    mTextTexCache.clear();
    mTextTexBytes = 0;
    for (auto &page : mTextAtlasPages) {
        if (page && page->tex) {
            GLuint t = page->tex;
            glDeleteTextures(1, &t);
            page->tex = 0;
        }
    }
    mTextAtlasPages.clear();

    for (auto &kv : mCanvasTexCache) {
        if (kv.second.tex) {
            GLuint t = kv.second.tex;
            glDeleteTextures(1, &t);
        }
    }
    mCanvasTexCache.clear();

    for (auto &kv : mDmaBufRingCache) {
        for (size_t i = 0; i < 4; ++i) {
            if (kv.second.texs[i]) {
                GLuint t = kv.second.texs[i];
                glDeleteTextures(1, &t);
            }
            if (kv.second.images[i] && mEglDestroyImageKhr) {
                mEglDestroyImageKhr(static_cast<EGLDisplay>(mEglDisplay), kv.second.images[i]);
            }
        }
    }
    mDmaBufRingCache.clear();

    if (mModalOverlayTex) {
        GLuint t = mModalOverlayTex;
        glDeleteTextures(1, &t);
        mModalOverlayTex = 0;
        mModalOverlaySig.clear();
    }
    if (mToastOverlayTex) {
        GLuint t = mToastOverlayTex;
        glDeleteTextures(1, &t);
        mToastOverlayTex = 0;
        mToastOverlaySig.clear();
    }
    if (mRotSubtreeTex) {
        GLuint t = mRotSubtreeTex;
        glDeleteTextures(1, &t);
        mRotSubtreeTex = 0;
    }
    if (mUnderlayTex) {
        GLuint t = mUnderlayTex;
        glDeleteTextures(1, &t);
        mUnderlayTex = 0;
        mUnderlayTexW = 0;
        mUnderlayTexH = 0;
        mUnderlayTexSeq = 0;
    }
}

void Gles2Renderer::shutdown() {
    clearCaches();

    if (mEglDisplay && mEglContext) {
        EGLDisplay edpy = static_cast<EGLDisplay>(mEglDisplay);
        eglMakeCurrent(edpy,
                       static_cast<EGLSurface>(mEglSurface),
                       static_cast<EGLSurface>(mEglSurface),
                       static_cast<EGLContext>(mEglContext));
        if (mWhiteTex) {
            GLuint t = mWhiteTex;
            glDeleteTextures(1, &t);
            mWhiteTex = 0;
        }
        for (size_t i = 0; i < kVboRingSlots; ++i) {
            if (mVboRing[i]) {
                GLuint b = mVboRing[i];
                glDeleteBuffers(1, &b);
                mVboRing[i] = 0;
            }
        }
        if (mProgram) {
            glDeleteProgram(mProgram);
            mProgram = 0;
        }
        eglMakeCurrent(edpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
        if (mEglSurface) {
            eglDestroySurface(edpy, static_cast<EGLSurface>(mEglSurface));
            mEglSurface = nullptr;
        }
        if (mWlEglWindow) {
            wl_egl_window_destroy(mWlEglWindow);
            mWlEglWindow = nullptr;
        }
        eglDestroyContext(edpy, static_cast<EGLContext>(mEglContext));
        mEglContext = nullptr;
        eglTerminate(edpy);
        mEglDisplay = nullptr;
    } else if (mWlEglWindow) {
        wl_egl_window_destroy(mWlEglWindow);
        mWlEglWindow = nullptr;
    }
    mReady = false;
}

uint32_t Gles2Renderer::uploadCairoSurface(cairo_surface_t *surf, uint32_t existingTex, int *outW, int *outH) {
    if (!surf) return 0;
    cairo_surface_flush(surf);
    int w = cairo_image_surface_get_width(surf);
    int h = cairo_image_surface_get_height(surf);
    int stride = cairo_image_surface_get_stride(surf);
    const unsigned char *data = cairo_image_surface_get_data(surf);
    if (w <= 0 || h <= 0 || !data) return 0;

    const bool canSubUpdate = (existingTex != 0 && outW && outH && *outW == w && *outH == h);
    GLuint tex = existingTex;
    if (!tex) {
        glGenTextures(1, &tex);
    }
    glBindTexture(GL_TEXTURE_2D, tex);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 4);

    if (canSubUpdate) {
        if (stride == w * 4) {
            glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, w, h, GL_RGBA, GL_UNSIGNED_BYTE, data);
        } else {
            std::vector<uint8_t> tight(static_cast<size_t>(w) * static_cast<size_t>(h) * 4);
            for (int y = 0; y < h; ++y) {
                memcpy(tight.data() + static_cast<size_t>(y) * w * 4,
                       data + static_cast<size_t>(y) * stride,
                       static_cast<size_t>(w) * 4);
            }
            glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, w, h, GL_RGBA, GL_UNSIGNED_BYTE, tight.data());
        }
    } else {
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);

        if (stride == w * 4) {
            glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, data);
        } else {
            std::vector<uint8_t> tight(static_cast<size_t>(w) * static_cast<size_t>(h) * 4);
            for (int y = 0; y < h; ++y) {
                memcpy(tight.data() + static_cast<size_t>(y) * w * 4,
                       data + static_cast<size_t>(y) * stride,
                       static_cast<size_t>(w) * 4);
            }
            glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, tight.data());
        }
    }

    if (mBoundTex) {
        glBindTexture(GL_TEXTURE_2D, mBoundTex);
    }
    if (outW) *outW = w;
    if (outH) *outH = h;
    return tex;
}

void Gles2Renderer::pruneImageCacheIfNeeded() {
    const size_t maxImgTexBytes =
        std::max<size_t>(8ULL * 1024ULL * 1024ULL, activeMemoryProfile().imageCacheMaxBytes * 2ULL);
    if (mImageTexCache.size() < 256 && mImageTexBytes <= maxImgTexBytes) return;
    flushBatch();
    mBoundTex = mWhiteTex;
    glBindTexture(GL_TEXTURE_2D, mWhiteTex);

    // First pass: evict textures not bound in recent frames
    for (auto it = mImageTexCache.begin(); it != mImageTexCache.end(); ) {
        if (mFrameSeq > it->second.lastFrame + 8) {
            size_t b = calcGlTexBytes(it->second.w, it->second.h);
            mImageTexBytes = (mImageTexBytes >= b) ? (mImageTexBytes - b) : 0;
            GLuint t = it->second.tex;
            if (t) glDeleteTextures(1, &t);
            it = mImageTexCache.erase(it);
        } else {
            ++it;
        }
    }
    const size_t targetImgTexBytes = (maxImgTexBytes * 3ULL) / 4ULL;
    if (mImageTexCache.size() < 240 && mImageTexBytes <= targetImgTexBytes) return;

    // Fallback LRU trim: evict oldest entries until both count and byte budgets are satisfied
    std::vector<std::pair<uint64_t, std::string>> byAge;
    byAge.reserve(mImageTexCache.size());
    for (const auto &kv : mImageTexCache) {
        byAge.emplace_back(kv.second.lastFrame, kv.first);
    }
    std::sort(byAge.begin(), byAge.end());
    for (const auto &entry : byAge) {
        if (mImageTexCache.size() < 240 && mImageTexBytes <= targetImgTexBytes) {
            break;
        }
        auto it = mImageTexCache.find(entry.second);
        if (it != mImageTexCache.end()) {
            size_t b = calcGlTexBytes(it->second.w, it->second.h);
            mImageTexBytes = (mImageTexBytes >= b) ? (mImageTexBytes - b) : 0;
            GLuint t = it->second.tex;
            if (t) glDeleteTextures(1, &t);
            mImageTexCache.erase(it);
        }
    }
}

static uint64_t fnv1a64Gles(const std::string &s) {
    uint64_t h = 14695981039346656037ULL;
    for (unsigned char c : s) {
        h ^= c;
        h *= 1099511628211ULL;
    }
    return h ? h : 1ULL;
}

void Gles2Renderer::invalidateImageCache() {
    for (auto &kv : mImageTexCache) {
        if (kv.second.tex) glDeleteTextures(1, &kv.second.tex);
    }
    mImageTexCache.clear();
    mImageTexBytes = 0;
}

const Gles2Renderer::GlTexEntry *Gles2Renderer::resolveImageTex(
    const std::string &src, DomNode *ownerNode, const ImageResolver &imgResolver) {
    if (src.empty()) return nullptr;
    const uint64_t srcHash = fnv1a64Gles(src);
    const bool isDataUri = (src.rfind("data:", 0) == 0 || src.rfind("base64://", 0) == 0);
    std::string cacheKey;
    if (isDataUri) {
        if (ownerNode) {
            cacheKey = "data@node:" + std::to_string(ownerNode->id);
        } else {
            char hbuf[32];
            snprintf(hbuf, sizeof(hbuf), "data#%016llx", static_cast<unsigned long long>(srcHash));
            cacheKey = hbuf;
        }
    } else if (ownerNode && ownerNode->tag == "image-frame" && ownerNode->imageFrames.size() > 4) {
        cacheKey = "frame@node:" + std::to_string(ownerNode->id);
    } else {
        cacheKey = src;
        if (src.rfind("http://", 0) != 0 && src.rfind("https://", 0) != 0 &&
            src.rfind("file://", 0) != 0 && src.rfind("shared://", 0) != 0 && src[0] != '/') {
            if (!mWorkspaceDir.empty()) {
                cacheKey = mWorkspaceDir + "::" + src;
            }
        }
    }
    auto it = mImageTexCache.find(cacheKey);
    if (it != mImageTexCache.end() && it->second.contentHash == srcHash) {
        it->second.lastFrame = mFrameSeq;
        if (ownerNode) {
            if (!ownerNode->attrs.count("__natW")) {
                ownerNode->attrs["__natW"] = std::to_string(it->second.w);
                ownerNode->attrs["__natH"] = std::to_string(it->second.h);
                if (ownerNode->style.width.isAuto() || ownerNode->style.height.isAuto()) {
                    ownerNode->markLayoutDirty();
                }
            }
            if (ownerNode->hasEventLoad &&
                (ownerNode->notifiedImgHash != srcHash || ownerNode->notifiedImgState != 1) &&
                imgResolver) {
                (void)imgResolver(src, ownerNode);
            }
        }
        return &it->second;
    }

    cairo_surface_t *surf = imgResolver ? imgResolver(src, ownerNode) : nullptr;
    if (!surf) return nullptr;

    uint32_t reuseTex = (it != mImageTexCache.end()) ? it->second.tex : 0;
    if (!reuseTex) {
        pruneImageCacheIfNeeded();
    }

    int w = 0, h = 0;
    uint32_t tex = uploadCairoSurface(surf, reuseTex, &w, &h);
    if (!tex) return nullptr;

    if (it != mImageTexCache.end()) {
        size_t oldBytes = calcGlTexBytes(it->second.w, it->second.h);
        mImageTexBytes = (mImageTexBytes >= oldBytes) ? (mImageTexBytes - oldBytes) : 0;
        it->second = GlTexEntry{tex, w, h, mFrameSeq, srcHash};
        mImageTexBytes += calcGlTexBytes(w, h);
        return &it->second;
    }
    auto res = mImageTexCache.emplace(std::move(cacheKey), GlTexEntry{tex, w, h, mFrameSeq, srcHash});
    mImageTexBytes += calcGlTexBytes(w, h);
    return &res.first->second;
}

void Gles2Renderer::pruneTextCacheIfNeeded() {
    constexpr size_t kMaxTextTexBytes = 12ULL * 1024ULL * 1024ULL;
    constexpr size_t kTargetTextTexBytes = (kMaxTextTexBytes * 3ULL) / 4ULL;
    if (mTextTexCache.size() < 512 && mTextTexBytes <= kMaxTextTexBytes) return;
    flushBatch();
    mBoundTex = mWhiteTex;
    glBindTexture(GL_TEXTURE_2D, mWhiteTex);
    for (auto it = mTextTexCache.begin(); it != mTextTexCache.end(); ) {
        if (mFrameSeq > it->second.lastFrame + 6) {
            if (it->second.atlasPage < 0) {
                size_t b = calcGlTexBytes(it->second.w, it->second.h);
                mTextTexBytes = (mTextTexBytes >= b) ? (mTextTexBytes - b) : 0;
                GLuint t = it->second.tex;
                if (t) glDeleteTextures(1, &t);
            }
            it = mTextTexCache.erase(it);
        } else {
            ++it;
        }
    }
    if (mTextTexCache.size() >= 448 || mTextTexBytes > kTargetTextTexBytes) {
        std::vector<std::pair<uint64_t, uint64_t>> byAge;
        byAge.reserve(mTextTexCache.size());
        for (const auto &kv : mTextTexCache) {
            byAge.emplace_back(kv.second.lastFrame, kv.first);
        }
        std::sort(byAge.begin(), byAge.end());
        for (const auto &entry : byAge) {
            if (mTextTexCache.size() < 448 && mTextTexBytes <= kTargetTextTexBytes) {
                break;
            }
            auto it = mTextTexCache.find(entry.second);
            if (it != mTextTexCache.end()) {
                if (it->second.atlasPage < 0) {
                    size_t b = calcGlTexBytes(it->second.w, it->second.h);
                    mTextTexBytes = (mTextTexBytes >= b) ? (mTextTexBytes - b) : 0;
                    GLuint t = it->second.tex;
                    if (t) glDeleteTextures(1, &t);
                }
                mTextTexCache.erase(it);
            }
        }
    }
}

const Gles2Renderer::TextTexEntry *Gles2Renderer::storeTextTexEntry(
    uint64_t key, uint32_t tex, int w, int h) {
    TextTexEntry fresh{tex, w, h, 0.0f, 0.0f, 1.0f, 1.0f, -1, mFrameSeq};
    auto [it, inserted] = mTextTexCache.emplace(key, fresh);
    if (!inserted) {
        if (it->second.atlasPage < 0) {
            size_t oldBytes = calcGlTexBytes(it->second.w, it->second.h);
            mTextTexBytes = (mTextTexBytes >= oldBytes) ? (mTextTexBytes - oldBytes) : 0;
            if (it->second.tex && it->second.tex != tex) {
                GLuint oldTex = it->second.tex;
                glDeleteTextures(1, &oldTex);
            }
        }
        it->second = fresh;
    }
    mTextTexBytes += calcGlTexBytes(w, h);
    return &it->second;
}

const Gles2Renderer::TextTexEntry *Gles2Renderer::storeOrPackTextSurface(
    uint64_t key, cairo_surface_t *surf) {
    if (!surf) return nullptr;
    cairo_surface_flush(surf);
    const int w = cairo_image_surface_get_width(surf);
    const int h = cairo_image_surface_get_height(surf);
    const int stride = cairo_image_surface_get_stride(surf);
    const unsigned char *data = cairo_image_surface_get_data(surf);
    if (w <= 0 || h <= 0 || !data) return nullptr;

    if (!mTextAtlasEnabled || w > kTextAtlasMaxEntryW || h > kTextAtlasMaxEntryH) {
        int outW = 0, outH = 0;
        uint32_t tex = uploadCairoSurface(surf, 0, &outW, &outH);
        if (!tex) return nullptr;
        return storeTextTexEntry(key, tex, outW, outH);
    }

    const int pw = w + 2;
    const int ph = h + 2;
    int packedPageIdx = -1;
    stbrp_rect rect{0, pw, ph, 0, 0, 0};

    for (size_t i = 0; i < mTextAtlasPages.size(); ++i) {
        auto &page = mTextAtlasPages[i];
        if (!page || !page->tex) continue;
        rect = stbrp_rect{0, pw, ph, 0, 0, 0};
        if (stbrp_pack_rects(&page->ctx, &rect, 1) && rect.was_packed) {
            packedPageIdx = static_cast<int>(i);
            break;
        }
    }

    const size_t maxAtlasPages = activeDeviceProfile().isLowMemorySub256M() ? 1u : 3u;

    if (packedPageIdx < 0) {
        if (mTextAtlasPages.size() < maxAtlasPages) {
            auto page = std::make_unique<TextAtlasPage>();
            GLuint tex = 0;
            glGenTextures(1, &tex);
            if (!tex) {
                int outW = 0, outH = 0;
                uint32_t stex = uploadCairoSurface(surf, 0, &outW, &outH);
                return stex ? storeTextTexEntry(key, stex, outW, outH) : nullptr;
            }
            glBindTexture(GL_TEXTURE_2D, tex);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
            glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, kTextAtlasSize, kTextAtlasSize,
                         0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
            if (mBoundTex) glBindTexture(GL_TEXTURE_2D, mBoundTex);

            page->tex = tex;
            page->lastResetFrame = mFrameSeq;
            page->lastUseFrame = mFrameSeq;
            stbrp_init_target(&page->ctx, kTextAtlasSize, kTextAtlasSize,
                              page->nodes.data(), kTextAtlasSize);
            rect = stbrp_rect{0, pw, ph, 0, 0, 0};
            if (stbrp_pack_rects(&page->ctx, &rect, 1) && rect.was_packed) {
                packedPageIdx = static_cast<int>(mTextAtlasPages.size());
                mTextAtlasPages.push_back(std::move(page));
            } else {
                glDeleteTextures(1, &tex);
                int outW = 0, outH = 0;
                uint32_t stex = uploadCairoSurface(surf, 0, &outW, &outH);
                return stex ? storeTextTexEntry(key, stex, outW, outH) : nullptr;
            }
        } else {
            // Choose victim page with oldest lastResetFrame, preferring one unused in the current frame.
            int victimIdx = 0;
            bool foundUnusedThisFrame = false;
            for (size_t i = 0; i < mTextAtlasPages.size(); ++i) {
                const bool unusedNow = (mTextAtlasPages[i]->lastUseFrame < mFrameSeq);
                if (unusedNow && !foundUnusedThisFrame) {
                    victimIdx = static_cast<int>(i);
                    foundUnusedThisFrame = true;
                } else if (unusedNow == foundUnusedThisFrame &&
                           mTextAtlasPages[i]->lastResetFrame < mTextAtlasPages[victimIdx]->lastResetFrame) {
                    victimIdx = static_cast<int>(i);
                }
            }
            // Flush queued draws referencing the victim atlas texture before overwriting pixels.
            flushBatch();
            for (auto it = mTextTexCache.begin(); it != mTextTexCache.end(); ) {
                if (it->second.atlasPage == static_cast<int16_t>(victimIdx)) {
                    it = mTextTexCache.erase(it);
                } else {
                    ++it;
                }
            }
            auto &victim = mTextAtlasPages[victimIdx];
            stbrp_init_target(&victim->ctx, kTextAtlasSize, kTextAtlasSize,
                              victim->nodes.data(), kTextAtlasSize);
            victim->lastResetFrame = mFrameSeq;
            victim->lastUseFrame = mFrameSeq;
            rect = stbrp_rect{0, pw, ph, 0, 0, 0};
            if (!stbrp_pack_rects(&victim->ctx, &rect, 1) || !rect.was_packed) {
                int outW = 0, outH = 0;
                uint32_t stex = uploadCairoSurface(surf, 0, &outW, &outH);
                return stex ? storeTextTexEntry(key, stex, outW, outH) : nullptr;
            }
            packedPageIdx = victimIdx;
        }
    }

    auto &page = mTextAtlasPages[packedPageIdx];
    const size_t rowBytes = static_cast<size_t>(pw) * 4ULL;
    const size_t needBytes = rowBytes * static_cast<size_t>(ph);
    if (mAtlasUploadScratch.size() < needBytes) {
        mAtlasUploadScratch.resize(needBytes);
    }
    uint8_t *dst = mAtlasUploadScratch.data();
    memset(dst, 0, rowBytes); // Top 1px transparent gutter
    for (int y = 0; y < h; ++y) {
        uint8_t *dstRow = dst + static_cast<size_t>(y + 1) * rowBytes;
        memset(dstRow, 0, 4); // Left 1px transparent gutter
        memcpy(dstRow + 4, data + static_cast<size_t>(y) * static_cast<size_t>(stride),
               static_cast<size_t>(w) * 4ULL);
        memset(dstRow + 4 + static_cast<size_t>(w) * 4ULL, 0, 4); // Right 1px transparent gutter
    }
    memset(dst + static_cast<size_t>(ph - 1) * rowBytes, 0, rowBytes); // Bottom 1px transparent gutter

    glBindTexture(GL_TEXTURE_2D, page->tex);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
    glTexSubImage2D(GL_TEXTURE_2D, 0, rect.x, rect.y, pw, ph,
                    GL_RGBA, GL_UNSIGNED_BYTE, dst);
    if (mBoundTex) {
        glBindTexture(GL_TEXTURE_2D, mBoundTex);
    }

    const float inv = 1.0f / static_cast<float>(kTextAtlasSize);
    TextTexEntry entry{
        page->tex,
        w,
        h,
        static_cast<float>(rect.x + 1) * inv,
        static_cast<float>(rect.y + 1) * inv,
        static_cast<float>(rect.x + 1 + w) * inv,
        static_cast<float>(rect.y + 1 + h) * inv,
        static_cast<int16_t>(packedPageIdx),
        mFrameSeq
    };
    page->lastUseFrame = mFrameSeq;

    auto [it, inserted] = mTextTexCache.emplace(key, entry);
    if (!inserted) {
        if (it->second.atlasPage < 0) {
            size_t oldBytes = calcGlTexBytes(it->second.w, it->second.h);
            mTextTexBytes = (mTextTexBytes >= oldBytes) ? (mTextTexBytes - oldBytes) : 0;
            if (it->second.tex) {
                GLuint oldTex = it->second.tex;
                glDeleteTextures(1, &oldTex);
            }
        }
        it->second = entry;
    }
    return &it->second;
}

const Gles2Renderer::TextTexEntry *Gles2Renderer::resolveTextTex(
    DomNode *node, const std::string &txt, ColorRGBA col, int logicalW, int logicalH) {
    const LayoutBox &box = node->layout;
    const ComputedStyle &st = node->style;

    int texW = std::clamp(static_cast<int>(std::ceil(box.w)), 1, 1600);
    int texH = std::clamp(static_cast<int>(std::ceil(box.h)), 1, 1024);

    float padL = st.paddingLeft.resolve(box.w, static_cast<float>(logicalW), static_cast<float>(logicalH));
    float padR = st.paddingRight.resolve(box.w, static_cast<float>(logicalW), static_cast<float>(logicalH));
    float padT = st.paddingTop.resolve(box.w, static_cast<float>(logicalW), static_cast<float>(logicalH));
    if (std::isnan(padL)) padL = 0;
    if (std::isnan(padR)) padR = 0;
    if (std::isnan(padT)) padT = 0;
    padL += st.borderLeftWidth;
    padR += st.borderRightWidth;
    padT += st.borderTopWidth;

    float availW = std::max(1.0f, box.w - padL - padR);
    float lineH = st.lineHeight > 0.0f
                      ? (st.lineHeight <= 4.0f ? st.fontSize * st.lineHeight : st.lineHeight)
                      : std::round(st.fontSize * 1.32f);

    Hash64 h;
    h.addStr(txt);
    h.addInt(texW);
    h.addInt(texH);
    h.addInt(static_cast<int32_t>(std::round(availW * 4.0f)));
    h.addInt(static_cast<int32_t>(std::round(st.fontSize * 4.0f)));
    h.addInt(st.fontWeight >= 600 ? 1 : 0);
    h.addInt(st.fontItalic ? 1 : 0);
    h.addInt(static_cast<int32_t>(st.textAlign));
    h.addInt(static_cast<int32_t>(st.textDecoration));
    h.addInt(st.maxLines);
    h.addInt(static_cast<int32_t>(std::round(lineH * 4.0f)));
    h.addInt(static_cast<int32_t>(std::round(padL * 2.0f)));
    h.addInt(static_cast<int32_t>(std::round(padT * 2.0f)));
    h.addInt(static_cast<int32_t>(std::round(col.r * 255.0f)));
    h.addInt(static_cast<int32_t>(std::round(col.g * 255.0f)));
    h.addInt(static_cast<int32_t>(std::round(col.b * 255.0f)));
    h.addInt(static_cast<int32_t>(std::round(col.a * 255.0f)));

    auto it = mTextTexCache.find(h.h);
    if (it != mTextTexCache.end()) {
        it->second.lastFrame = mFrameSeq;
        if (it->second.atlasPage >= 0 &&
            static_cast<size_t>(it->second.atlasPage) < mTextAtlasPages.size()) {
            mTextAtlasPages[it->second.atlasPage]->lastUseFrame = mFrameSeq;
        }
        return &it->second;
    }

    pruneTextCacheIfNeeded();

    cairo_surface_t *surf = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, texW, texH);
    cairo_t *cr = cairo_create(surf);

    selectUiFontFace(cr, defaultUiFontFamily(),
                     st.fontItalic ? CAIRO_FONT_SLANT_ITALIC : CAIRO_FONT_SLANT_NORMAL,
                     st.fontWeight >= 600 ? CAIRO_FONT_WEIGHT_BOLD : CAIRO_FONT_WEIGHT_NORMAL);
    cairo_set_font_size(cr, st.fontSize);
    cairo_font_extents_t fext{};
    cairo_font_extents(cr, &fext);
    cairo_set_source_rgba(cr, col.r, col.g, col.b, col.a);

    std::vector<std::string> drawLines;
    std::vector<size_t> cpOffsets;
    std::string subBuf;
    size_t lineStart = 0;
    while (lineStart <= txt.size()) {
        size_t nl = txt.find('\n', lineStart);
        std::string para = (nl == std::string::npos) ? txt.substr(lineStart)
                                                     : txt.substr(lineStart, nl - lineStart);
        if (para.empty()) {
            drawLines.emplace_back("");
        } else {
            double fullW = measureCairoTextWithFallback(
                cr, para.c_str(), st.fontSize, st.fontWeight, st.fontItalic);
            if (fullW <= availW + 1.5) {
                drawLines.push_back(std::move(para));
                if (st.maxLines > 0 && static_cast<int>(drawLines.size()) >= st.maxLines &&
                    nl != std::string::npos && !drawLines.back().empty()) {
                    popLastUtf8Char(drawLines.back());
                    drawLines.back() += "…";
                }
            } else {
                cpOffsets.clear();
                cpOffsets.push_back(0);
                for (size_t p = 0; p < para.size();) {
                    p = nextUtf8Step(para, p);
                    cpOffsets.push_back(p);
                }
                size_t idx = 0;
                const size_t nCp = cpOffsets.size() - 1;
                while (idx < nCp) {
                    size_t lo = idx + 1;
                    size_t hi = nCp;
                    size_t bestIdx = idx + 1;
                    while (lo <= hi) {
                        size_t mid = lo + (hi - lo) / 2;
                        subBuf.assign(para, cpOffsets[idx], cpOffsets[mid] - cpOffsets[idx]);
                        double w = measureCairoTextWithFallback(
                            cr, subBuf.c_str(), st.fontSize, st.fontWeight, st.fontItalic);
                        if (w <= availW + 1.5 || mid == idx + 1) {
                            bestIdx = mid;
                            lo = mid + 1;
                        } else {
                            hi = mid - 1;
                        }
                    }
                    drawLines.push_back(para.substr(cpOffsets[idx], cpOffsets[bestIdx] - cpOffsets[idx]));
                    idx = bestIdx;
                    if (st.maxLines > 0 && static_cast<int>(drawLines.size()) >= st.maxLines) {
                        if (idx < nCp || nl != std::string::npos) {
                            if (!drawLines.back().empty()) {
                                popLastUtf8Char(drawLines.back());
                                drawLines.back() += "…";
                            }
                        }
                        break;
                    }
                }
            }
        }
        if (st.maxLines > 0 && static_cast<int>(drawLines.size()) >= st.maxLines) break;
        if (nl == std::string::npos) break;
        lineStart = nl + 1;
    }

    float totalTextH = static_cast<float>(drawLines.size()) * lineH;
    float baseTop = padT;
    if (drawLines.size() == 1 && box.h > totalTextH + padT) {
        baseTop = std::max(padT, (box.h - lineH) * 0.5f);
    }

    for (size_t i = 0; i < drawLines.size(); ++i) {
        const std::string &ln = drawLines[i];
        if (ln.empty()) continue;
        double tw = measureCairoTextWithFallback(
            cr, ln.c_str(), st.fontSize, st.fontWeight, st.fontItalic);
        double tx = padL;
        if (st.textAlign == TextAlign::Center) {
            tx = padL + std::max(0.0, (availW - tw) * 0.5);
        } else if (st.textAlign == TextAlign::Right) {
            tx = padL + std::max(0.0, availW - tw);
        }
        double ty = computeOpticalBaselineY(baseTop + i * lineH, lineH, st.fontSize, fext.ascent, fext.descent);
        drawCairoTextWithFallback(cr, tx, ty, ln.c_str(),
                                  st.fontSize, st.fontWeight, st.fontItalic);

        if (st.textDecoration != TextDecoration::None && tw > 0.5) {
            double lw = std::max(1.0, std::round(st.fontSize * 0.06));
            double decY = (st.textDecoration == TextDecoration::Underline)
                              ? (ty + std::max(2.0, st.fontSize * 0.12))
                              : (ty - st.fontSize * 0.30);
            cairo_set_line_width(cr, lw);
            cairo_move_to(cr, tx, decY);
            cairo_line_to(cr, tx + tw, decY);
            cairo_stroke(cr);
        }
    }

    cairo_destroy(cr);
    const TextTexEntry *entry = storeOrPackTextSurface(h.h, surf);
    cairo_surface_destroy(surf);
    return entry;
}

const Gles2Renderer::TextTexEntry *Gles2Renderer::resolveRichTextTex(
    DomNode *node, int logicalW, int logicalH, cairo_t *measureCr, const ImageResolver &imgResolver) {
    if (!node) return nullptr;
    const LayoutBox &box = node->layout;
    const ComputedStyle &st = node->style;

    int texW = std::clamp(static_cast<int>(std::ceil(box.w)), 1, 1600);
    int texH = std::clamp(static_cast<int>(std::ceil(box.h)), 1, 1024);

    float padL = st.paddingLeft.resolve(box.w, static_cast<float>(logicalW), static_cast<float>(logicalH));
    float padR = st.paddingRight.resolve(box.w, static_cast<float>(logicalW), static_cast<float>(logicalH));
    float padT = st.paddingTop.resolve(box.w, static_cast<float>(logicalW), static_cast<float>(logicalH));
    float padB = st.paddingBottom.resolve(box.w, static_cast<float>(logicalW), static_cast<float>(logicalH));
    if (std::isnan(padL)) padL = 0;
    if (std::isnan(padR)) padR = 0;
    if (std::isnan(padT)) padT = 0;
    if (std::isnan(padB)) padB = 0;
    padL += st.borderLeftWidth;
    padR += st.borderRightWidth;
    padT += st.borderTopWidth;
    padB += st.borderBottomWidth;

    float availW = std::max(1.0f, box.w - padL - padR);
    uint64_t key = hashRichTextNode(node, texW, texH, availW,
                                    static_cast<float>(logicalW), static_cast<float>(logicalH), 1.0f);
    // Mix resolved inline image surfaces so async-decoded images regenerate the texture when ready.
    auto mixImgTree = [&](auto &self, DomNode *cur) -> void {
        if (!cur || cur->style.displayNone || cur->tag == "#comment") return;
        if (isImageTag(cur->tag)) {
            std::string imgSrc = resolveNodeImageSrc(cur);
            if (!imgSrc.empty()) {
                cairo_surface_t *s = imgResolver ? imgResolver(imgSrc, node) : nullptr;
                uintptr_t pv = reinterpret_cast<uintptr_t>(s);
                key ^= pv + 0x9e3779b97f4a7c15ULL + (key << 6) + (key >> 2);
            }
        }
        for (DomNode *ch : cur->children) self(self, ch);
    };
    if (node->hasImageDescendant && imgResolver) {
        mixImgTree(mixImgTree, node);
    }

    auto it = mTextTexCache.find(key);
    if (it != mTextTexCache.end()) {
        it->second.lastFrame = mFrameSeq;
        if (it->second.atlasPage >= 0 &&
            static_cast<size_t>(it->second.atlasPage) < mTextAtlasPages.size()) {
            mTextAtlasPages[it->second.atlasPage]->lastUseFrame = mFrameSeq;
        }
        return &it->second;
    }

    std::vector<std::string> inlineImgs;
    RichTextLayout rtl = computeRichTextLayout(node, availW,
                                               static_cast<float>(logicalW),
                                               static_cast<float>(logicalH),
                                               1.0f, measureCr, &inlineImgs);
    if (rtl.fragments.empty()) return nullptr;

    // Also probe JSON-embedded inline images if any
    if (node->children.empty() && !inlineImgs.empty() && imgResolver) {
        for (const auto &src : inlineImgs) {
            cairo_surface_t *s = imgResolver(src, node);
            uintptr_t pv = reinterpret_cast<uintptr_t>(s);
            key ^= pv + 0x9e3779b97f4a7c15ULL + (key << 6) + (key >> 2);
        }
        auto it2 = mTextTexCache.find(key);
        if (it2 != mTextTexCache.end()) {
            it2->second.lastFrame = mFrameSeq;
            if (it2->second.atlasPage >= 0 &&
                static_cast<size_t>(it2->second.atlasPage) < mTextAtlasPages.size()) {
                mTextAtlasPages[it2->second.atlasPage]->lastUseFrame = mFrameSeq;
            }
            return &it2->second;
        }
    }

    pruneTextCacheIfNeeded();

    cairo_surface_t *surf = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, texW, texH);
    cairo_t *cr = cairo_create(surf);

    float baseLineH = st.lineHeight > 0.0f
                          ? (st.lineHeight <= 4.0f ? st.fontSize * st.lineHeight : st.lineHeight)
                          : std::round(st.fontSize * 1.32f);
    float baseTop = padT;
    if (rtl.height > 0.5f && box.h > rtl.height + padT + padB && rtl.height <= baseLineH * 1.25f) {
        baseTop = std::max(padT, (box.h - rtl.height) * 0.5f);
    }
    paintRichTextLayout(cr, rtl, node, padL, baseTop, 1.0f, imgResolver);

    cairo_destroy(cr);
    const TextTexEntry *entry = storeOrPackTextSurface(key, surf);
    cairo_surface_destroy(surf);
    return entry;
}

const Gles2Renderer::TextTexEntry *Gles2Renderer::resolveGradientTex(
    const ComputedStyle &st, float w, float h) {
    if (!st.bgGradient.active || st.bgGradient.stops.size() < 2 || w <= 0.1f || h <= 0.1f) {
        return nullptr;
    }
    const int texW = std::clamp(static_cast<int>(std::ceil(w)), 2, 256);
    const int texH = std::clamp(static_cast<int>(std::ceil(h)), 2, 128);

    Hash64 kh;
    kh.addStr("__GRAD__");
    kh.addInt(texW);
    kh.addInt(texH);
    kh.addInt(static_cast<int32_t>(std::round(st.bgGradient.angleDeg * 10.0f)));
    kh.addInt(static_cast<int32_t>(st.bgGradient.stops.size()));
    for (const auto &gs : st.bgGradient.stops) {
        kh.addInt(static_cast<int32_t>(std::round(gs.offset * 1000.0f)));
        kh.addInt(static_cast<int32_t>(std::round(gs.color.r * 255.0f)));
        kh.addInt(static_cast<int32_t>(std::round(gs.color.g * 255.0f)));
        kh.addInt(static_cast<int32_t>(std::round(gs.color.b * 255.0f)));
        kh.addInt(static_cast<int32_t>(std::round(gs.color.a * 255.0f)));
    }

    auto it = mTextTexCache.find(kh.h);
    if (it != mTextTexCache.end()) {
        it->second.lastFrame = mFrameSeq;
        if (it->second.atlasPage >= 0 &&
            static_cast<size_t>(it->second.atlasPage) < mTextAtlasPages.size()) {
            mTextAtlasPages[it->second.atlasPage]->lastUseFrame = mFrameSeq;
        }
        return &it->second;
    }

    pruneTextCacheIfNeeded();

    cairo_surface_t *surf = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, texW, texH);
    if (!surf || cairo_surface_status(surf) != CAIRO_STATUS_SUCCESS) {
        if (surf) cairo_surface_destroy(surf);
        return nullptr;
    }
    cairo_t *cr = cairo_create(surf);
    const double dw = static_cast<double>(texW);
    const double dh = static_cast<double>(texH);
    const double rad = static_cast<double>(st.bgGradient.angleDeg) * (M_PI / 180.0);
    const double dx = std::sin(rad);
    const double dy = -std::cos(rad);
    const double halfLen = 0.5 * (std::fabs(dw * dx) + std::fabs(dh * dy));
    const double cx = dw * 0.5;
    const double cy = dh * 0.5;
    const double bx0 = cx - dx * halfLen;
    const double by0 = cy - dy * halfLen;
    const double bx1 = cx + dx * halfLen;
    const double by1 = cy + dy * halfLen;
    double minOff = st.bgGradient.stops.front().offset;
    double maxOff = st.bgGradient.stops.back().offset;
    for (const auto &gs : st.bgGradient.stops) {
        minOff = std::min(minOff, static_cast<double>(gs.offset));
        maxOff = std::max(maxOff, static_cast<double>(gs.offset));
    }
    const double offSpan = maxOff - minOff;
    const double gx0 = (offSpan > 1e-4) ? (bx0 + (bx1 - bx0) * minOff) : bx0;
    const double gy0 = (offSpan > 1e-4) ? (by0 + (by1 - by0) * minOff) : by0;
    const double gx1 = (offSpan > 1e-4) ? (bx0 + (bx1 - bx0) * maxOff) : bx1;
    const double gy1 = (offSpan > 1e-4) ? (by0 + (by1 - by0) * maxOff) : by1;
    cairo_pattern_t *pat = cairo_pattern_create_linear(gx0, gy0, gx1, gy1);
    for (const auto &gs : st.bgGradient.stops) {
        double normOff = (offSpan > 1e-4)
                             ? std::clamp((static_cast<double>(gs.offset) - minOff) / offSpan, 0.0, 1.0)
                             : 0.0;
        cairo_pattern_add_color_stop_rgba(pat, normOff, gs.color.r, gs.color.g, gs.color.b, gs.color.a);
    }
    cairo_rectangle(cr, 0.0, 0.0, dw, dh);
    cairo_set_source(cr, pat);
    cairo_fill(cr);
    cairo_pattern_destroy(pat);
    cairo_destroy(cr);

    const TextTexEntry *entry = storeOrPackTextSurface(kh.h, surf);
    cairo_surface_destroy(surf);
    return entry;
}

const Gles2Renderer::CanvasTexEntry *Gles2Renderer::resolveCanvasTex(DomNode *node) {
    if (!node || !node->canvasSurface) return nullptr;
    int cw = cairo_image_surface_get_width(node->canvasSurface);
    int ch = cairo_image_surface_get_height(node->canvasSurface);
    if (cw <= 0 || ch <= 0) return nullptr;

    bool wantNearest = false;
    if (auto it = node->attrs.find("imageRendering"); it != node->attrs.end() && it->second == "pixelated") {
        wantNearest = true;
    } else if (auto it2 = node->attrs.find("image-rendering"); it2 != node->attrs.end() && it2->second == "pixelated") {
        wantNearest = true;
    }

    uintptr_t surfId = reinterpret_cast<uintptr_t>(node->canvasSurface);
    auto &entry = mCanvasTexCache[node->id];
    const bool reuploaded =
        (!entry.tex || entry.surfacePtr != surfId || entry.gen != node->canvasGen || entry.w != cw || entry.h != ch);
    if (reuploaded) {
        entry.tex = uploadCairoSurface(node->canvasSurface, entry.tex, &entry.w, &entry.h);
        entry.gen = node->canvasGen;
        entry.surfacePtr = surfId;
        entry.nearest = false;
    }
    if (entry.tex && (reuploaded || entry.nearest != wantNearest)) {
        GLenum filter = wantNearest ? GL_NEAREST : GL_LINEAR;
        glBindTexture(GL_TEXTURE_2D, entry.tex);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, static_cast<GLint>(filter));
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, static_cast<GLint>(filter));
        entry.nearest = wantNearest;
    }
    return entry.tex ? &entry : nullptr;
}

void Gles2Renderer::bindActiveVboAttribs() {
    const GLsizei stride = sizeof(GlVertex);
    glVertexAttribPointer(mAttrPosUV, 4, GL_FLOAT, GL_FALSE, stride,
                          reinterpret_cast<const void *>(offsetof(GlVertex, x)));
    glVertexAttribPointer(mAttrColor, 4, GL_FLOAT, GL_FALSE, stride,
                          reinterpret_cast<const void *>(offsetof(GlVertex, r)));
    glVertexAttribPointer(mAttrBox, 4, GL_FLOAT, GL_FALSE, stride,
                          reinterpret_cast<const void *>(offsetof(GlVertex, cx)));
    glVertexAttribPointer(mAttrRadii, 4, GL_FLOAT, GL_FALSE, stride,
                          reinterpret_cast<const void *>(offsetof(GlVertex, rTL)));
    glVertexAttribPointer(mAttrParams, 2, GL_FLOAT, GL_FALSE, stride,
                          reinterpret_cast<const void *>(offsetof(GlVertex, borderW)));
}

void Gles2Renderer::flushBatch() {
    if (mBatch.empty()) return;

    mActiveVboSlot = static_cast<int>((static_cast<size_t>(mActiveVboSlot) + 1) % kVboRingSlots);
    glBindBuffer(GL_ARRAY_BUFFER, mVboRing[mActiveVboSlot]);
    glBufferData(GL_ARRAY_BUFFER,
                 static_cast<GLsizeiptr>(mBatch.size() * sizeof(GlVertex)),
                 mBatch.data(),
                 GL_STREAM_DRAW);
    bindActiveVboAttribs();

    glDrawArrays(GL_TRIANGLES, 0, static_cast<GLsizei>(mBatch.size()));
    ++mFrameDrawCalls;
    mBatch.clear();
}

void Gles2Renderer::applyClipState(const ClipState &cs) {
    int sx0 = static_cast<int>(std::floor(cs.x0));
    int sy0 = static_cast<int>(std::floor(cs.y0));
    int sx1 = static_cast<int>(std::ceil(cs.x1));
    int sy1 = static_cast<int>(std::ceil(cs.y1));
    int sw = std::max(0, sx1 - sx0);
    int sh = std::max(0, sy1 - sy0);
    int glX = mActiveFlip180 ? (mActiveTargetW - (sx0 + sw)) : sx0;
    int glY = mActiveFlip180 ? sy0 : (mActiveTargetH - (sy0 + sh));
    glScissor(glX, glY, sw, sh);
    glUniform4f(mUniClipBox, cs.rcx, cs.rcy, cs.rhw, cs.rhh);
    glUniform4f(mUniClipRadii, cs.rTL, cs.rTR, cs.rBR, cs.rBL);
}

namespace {

Gles2Renderer::Radii4 normalizeCornerRadii(const Gles2Renderer::Radii4 &in, float w, float h) {
    Gles2Renderer::Radii4 r{
        std::max(0.0f, in.tl),
        std::max(0.0f, in.tr),
        std::max(0.0f, in.br),
        std::max(0.0f, in.bl),
    };
    float scale = 1.0f;
    if (r.tl + r.tr > w && r.tl + r.tr > 0.0f) scale = std::min(scale, w / (r.tl + r.tr));
    if (r.bl + r.br > w && r.bl + r.br > 0.0f) scale = std::min(scale, w / (r.bl + r.br));
    if (r.tl + r.bl > h && r.tl + r.bl > 0.0f) scale = std::min(scale, h / (r.tl + r.bl));
    if (r.tr + r.br > h && r.tr + r.br > 0.0f) scale = std::min(scale, h / (r.tr + r.br));
    r.tl *= scale;
    r.tr *= scale;
    r.br *= scale;
    r.bl *= scale;
    return r;
}

Gles2Renderer::Radii4 resolveNodeRadii4(const ComputedStyle &st, float w, float h) {
    if (st.hasPerCornerRadius) {
        return normalizeCornerRadii({st.borderRadiusTL, st.borderRadiusTR, st.borderRadiusBR, st.borderRadiusBL}, w, h);
    }
    float rr = std::max(0.0f, st.borderRadius);
    return normalizeCornerRadii({rr, rr, rr, rr}, w, h);
}

bool cornerClipsPoint(float dxInward, float dyInward, float rad) {
    if (rad <= 0.5f || dxInward >= rad || dyInward >= rad) {
        return false;
    }
    const float safeR = rad - 1.5f;
    if (safeR <= 0.0f) {
        return true;
    }
    const float ox = rad - dxInward;
    const float oy = rad - dyInward;
    return (ox * ox + oy * oy) > (safeR * safeR);
}

bool isPaintlessFlexWrapper(const DomNode *n) {
    if (!n) return false;
    const ComputedStyle &st = n->style;
    if (st.backgroundColor.isVisible() || st.hasActiveBgColor) return false;
    if (st.bgGradient.active && st.bgGradient.stops.size() >= 2) return false;
    if (!st.backgroundImage.empty() || !st.activeBgImage.empty()) return false;
    if (st.borderColor.isVisible()) {
        const float maxBw = std::max({st.borderTopWidth, st.borderRightWidth,
                                      st.borderBottomWidth, st.borderLeftWidth});
        if (maxBw > 0.1f) return false;
    }
    if (n->isScrollable() || styleHas2DTransform(st)) return false;
    const std::string &t = n->tag;
    if (isImageTag(t) || t == "hole" || t == "canvas" || t == "video" ||
        t == "seekbar" || t == "richtext" || t == "text" || t == "#text" ||
        t == "input" || t == "textarea") {
        return false;
    }
    return true;
}

bool roundedContainerNeedsChildClip(DomNode *node, const Gles2Renderer::Radii4 &r) {
    const float maxR = std::max({r.tl, r.tr, r.br, r.bl});
    if (node->hasOverflowingChild) {
        return node->style.overflowHidden || maxR > 0.5f;
    }
    if (maxR <= 0.5f) {
        return false;
    }

    const float W = node->layout.w;
    const float H = node->layout.h;
    int budget = 24;

    auto checkChildren = [&](auto &self, DomNode *parent, float offX, float offY, int depth) -> bool {
        for (DomNode *cur : parent->children) {
            if (!cur || cur->style.displayNone || cur->tag == "#comment" || cur->style.opacity <= 0.002f) {
                continue;
            }
            if (isViewportFixedNode(cur)) {
                continue;
            }
            if (cur->tag == "#text" && cur->isWhitespaceOnlyText()) {
                continue;
            }
            if (--budget < 0 || styleHas2DTransform(cur->style)) {
                return true;
            }
            if (depth < 3 && isPaintlessFlexWrapper(cur) && !cur->hasOverflowingChild) {
                if (self(self, cur, offX + cur->layout.x, offY + cur->layout.y, depth + 1)) {
                    return true;
                }
                continue;
            }
            if (cur->layout.w <= 0.05f && cur->layout.h <= 0.05f && cur->children.empty()) {
                continue;
            }
            const float x0 = offX + cur->layout.x + std::min(0.0f, cur->visualMinX + 2.0f);
            const float y0 = offY + cur->layout.y + std::min(0.0f, cur->visualMinY + 2.0f);
            const float x1 = offX + cur->layout.x + std::max(cur->layout.w, cur->visualMaxX - 2.0f);
            const float y1 = offY + cur->layout.y + std::max(cur->layout.h, cur->visualMaxY - 2.0f);
            if (x0 < -0.05f || y0 < -0.05f || x1 > W + 0.05f || y1 > H + 0.05f) {
                return true;
            }
            if (cornerClipsPoint(x0, y0, r.tl) ||
                cornerClipsPoint(W - x1, y0, r.tr) ||
                cornerClipsPoint(W - x1, H - y1, r.br) ||
                cornerClipsPoint(x0, H - y1, r.bl)) {
                return true;
            }
        }
        return false;
    };

    return checkChildren(checkChildren, node, 0.0f, 0.0f, 0);
}

} // namespace

void Gles2Renderer::pushClip(float x, float y, float w, float h, const Radii4 &radii) {
    Radii4 r = radii;
    if (mScaleXf.active) {
        x = mScaleXf.ox + (x - mScaleXf.ox) * mScaleXf.sx;
        y = mScaleXf.oy + (y - mScaleXf.oy) * mScaleXf.sy;
        w *= mScaleXf.sx;
        h *= mScaleXf.sy;
        float sc = std::min(mScaleXf.sx, mScaleXf.sy);
        r.tl *= sc;
        r.tr *= sc;
        r.br *= sc;
        r.bl *= sc;
    }
    r = normalizeCornerRadii(r, std::max(0.0f, w), std::max(0.0f, h));
    flushBatch();
    ClipState next{};
    const float maxR = std::max({r.tl, r.tr, r.br, r.bl});
    if (mClipStack.empty()) {
        next.x0 = x;
        next.y0 = y;
        next.x1 = x + w;
        next.y1 = y + h;
        next.rcx = x + w * 0.5f;
        next.rcy = y + h * 0.5f;
        next.rhw = w * 0.5f;
        next.rhh = h * 0.5f;
        next.rTL = r.tl;
        next.rTR = r.tr;
        next.rBR = r.br;
        next.rBL = r.bl;
    } else {
        const ClipState &prev = mClipStack.back();
        next.x0 = std::max(prev.x0, x);
        next.y0 = std::max(prev.y0, y);
        next.x1 = std::min(prev.x1, x + w);
        next.y1 = std::min(prev.y1, y + h);
        if (maxR > 0.5f) {
            next.rcx = x + w * 0.5f;
            next.rcy = y + h * 0.5f;
            next.rhw = w * 0.5f;
            next.rhh = h * 0.5f;
            next.rTL = r.tl;
            next.rTR = r.tr;
            next.rBR = r.br;
            next.rBL = r.bl;
        } else {
            next.rcx = prev.rcx;
            next.rcy = prev.rcy;
            next.rhw = prev.rhw;
            next.rhh = prev.rhh;
            next.rTL = prev.rTL;
            next.rTR = prev.rTR;
            next.rBR = prev.rBR;
            next.rBL = prev.rBL;
        }
    }
    mClipStack.push_back(next);
    applyClipState(next);
}

void Gles2Renderer::pushClip(float x, float y, float w, float h, float radius) {
    pushClip(x, y, w, h, Radii4{radius, radius, radius, radius});
}

void Gles2Renderer::popClip() {
    if (mClipStack.empty()) return;
    flushBatch();
    mClipStack.pop_back();
    if (!mClipStack.empty()) {
        applyClipState(mClipStack.back());
    }
}

void Gles2Renderer::emitSolidRoundedRect(float x, float y, float w, float h, const Radii4 &radii,
                                         float r, float g, float b, float a) {
    Radii4 rr = radii;
    if (mScaleXf.active) {
        x = mScaleXf.ox + (x - mScaleXf.ox) * mScaleXf.sx;
        y = mScaleXf.oy + (y - mScaleXf.oy) * mScaleXf.sy;
        w *= mScaleXf.sx;
        h *= mScaleXf.sy;
        float sc = std::min(mScaleXf.sx, mScaleXf.sy);
        rr.tl *= sc;
        rr.tr *= sc;
        rr.br *= sc;
        rr.bl *= sc;
    }
    if (w <= 0.05f || h <= 0.05f || a <= 0.002f) return;
    if (!mClipStack.empty()) {
        const ClipState &cs = mClipStack.back();
        if (x + w < cs.x0 || x > cs.x1 || y + h < cs.y0 || y > cs.y1) return;
    }

    float pr = r * a;
    float pg = g * a;
    float pb = b * a;
    float cx = x + w * 0.5f;
    float cy = y + h * 0.5f;
    float hw = w * 0.5f;
    float hh = h * 0.5f;
    rr = normalizeCornerRadii(rr, w, h);

    float x0 = x - 1.0f, y0 = y - 1.0f;
    float x1 = x + w + 1.0f, y1 = y + h + 1.0f;

    GlVertex v0{x0, y0, 0.0f, 0.0f, pr, pg, pb, a, cx, cy, hw, hh, rr.tl, rr.tr, rr.br, rr.bl, 0.0f, 0.0f};
    GlVertex v1{x1, y0, 1.0f, 0.0f, pr, pg, pb, a, cx, cy, hw, hh, rr.tl, rr.tr, rr.br, rr.bl, 0.0f, 0.0f};
    GlVertex v2{x1, y1, 1.0f, 1.0f, pr, pg, pb, a, cx, cy, hw, hh, rr.tl, rr.tr, rr.br, rr.bl, 0.0f, 0.0f};
    GlVertex v3{x0, y1, 0.0f, 1.0f, pr, pg, pb, a, cx, cy, hw, hh, rr.tl, rr.tr, rr.br, rr.bl, 0.0f, 0.0f};

    mBatch.push_back(v0); mBatch.push_back(v1); mBatch.push_back(v2);
    mBatch.push_back(v0); mBatch.push_back(v2); mBatch.push_back(v3);
}

void Gles2Renderer::emitSolidRoundedRect(float x, float y, float w, float h, float radius,
                                         float r, float g, float b, float a) {
    emitSolidRoundedRect(x, y, w, h, Radii4{radius, radius, radius, radius}, r, g, b, a);
}

void Gles2Renderer::emitRoundedBorder(float x, float y, float w, float h, const Radii4 &radii, float borderW,
                                      float r, float g, float b, float a) {
    Radii4 rr = radii;
    if (mScaleXf.active) {
        x = mScaleXf.ox + (x - mScaleXf.ox) * mScaleXf.sx;
        y = mScaleXf.oy + (y - mScaleXf.oy) * mScaleXf.sy;
        w *= mScaleXf.sx;
        h *= mScaleXf.sy;
        float sc = std::min(mScaleXf.sx, mScaleXf.sy);
        rr.tl *= sc;
        rr.tr *= sc;
        rr.br *= sc;
        rr.bl *= sc;
        borderW *= sc;
    }
    if (w <= 0.05f || h <= 0.05f || borderW <= 0.05f || a <= 0.002f) return;
    if (!mClipStack.empty()) {
        const ClipState &cs = mClipStack.back();
        if (x + w < cs.x0 || x > cs.x1 || y + h < cs.y0 || y > cs.y1) return;
    }

    float pr = r * a;
    float pg = g * a;
    float pb = b * a;
    float cx = x + w * 0.5f;
    float cy = y + h * 0.5f;
    float hw = w * 0.5f;
    float hh = h * 0.5f;
    rr = normalizeCornerRadii(rr, w, h);

    float x0 = x - 1.0f, y0 = y - 1.0f;
    float x1 = x + w + 1.0f, y1 = y + h + 1.0f;

    GlVertex v0{x0, y0, 0.0f, 0.0f, pr, pg, pb, a, cx, cy, hw, hh, rr.tl, rr.tr, rr.br, rr.bl, borderW, 1.0f};
    GlVertex v1{x1, y0, 1.0f, 0.0f, pr, pg, pb, a, cx, cy, hw, hh, rr.tl, rr.tr, rr.br, rr.bl, borderW, 1.0f};
    GlVertex v2{x1, y1, 1.0f, 1.0f, pr, pg, pb, a, cx, cy, hw, hh, rr.tl, rr.tr, rr.br, rr.bl, borderW, 1.0f};
    GlVertex v3{x0, y1, 0.0f, 1.0f, pr, pg, pb, a, cx, cy, hw, hh, rr.tl, rr.tr, rr.br, rr.bl, borderW, 1.0f};

    mBatch.push_back(v0); mBatch.push_back(v1); mBatch.push_back(v2);
    mBatch.push_back(v0); mBatch.push_back(v2); mBatch.push_back(v3);
}

void Gles2Renderer::emitRoundedBorder(float x, float y, float w, float h, float radius, float borderW,
                                      float r, float g, float b, float a) {
    emitRoundedBorder(x, y, w, h, Radii4{radius, radius, radius, radius}, borderW, r, g, b, a);
}

void Gles2Renderer::emitTexturedQuad(uint32_t tex, float x, float y, float w, float h,
                                     float clipBoxX, float clipBoxY, float clipBoxW, float clipBoxH,
                                     const Radii4 &clipRadii, float opacity, float rotateDeg,
                                     float rotPivotX, float rotPivotY,
                                     float u0, float v0, float u1, float v1,
                                     bool unswizzledRgba) {
    Radii4 rr = clipRadii;
    if (mScaleXf.active) {
        x = mScaleXf.ox + (x - mScaleXf.ox) * mScaleXf.sx;
        y = mScaleXf.oy + (y - mScaleXf.oy) * mScaleXf.sy;
        w *= mScaleXf.sx;
        h *= mScaleXf.sy;
        clipBoxX = mScaleXf.ox + (clipBoxX - mScaleXf.ox) * mScaleXf.sx;
        clipBoxY = mScaleXf.oy + (clipBoxY - mScaleXf.oy) * mScaleXf.sy;
        clipBoxW *= mScaleXf.sx;
        clipBoxH *= mScaleXf.sy;
        if (!std::isnan(rotPivotX)) rotPivotX = mScaleXf.ox + (rotPivotX - mScaleXf.ox) * mScaleXf.sx;
        if (!std::isnan(rotPivotY)) rotPivotY = mScaleXf.oy + (rotPivotY - mScaleXf.oy) * mScaleXf.sy;
        float sc = std::min(mScaleXf.sx, mScaleXf.sy);
        rr.tl *= sc;
        rr.tr *= sc;
        rr.br *= sc;
        rr.bl *= sc;
    }
    if (!tex || w <= 0.05f || h <= 0.05f || opacity <= 0.002f) return;
    const bool hasRot = std::fabs(rotateDeg) > 0.1f;
    if (!hasRot && !mClipStack.empty()) {
        const ClipState &cs = mClipStack.back();
        if (clipBoxX + clipBoxW < cs.x0 || clipBoxX > cs.x1 ||
            clipBoxY + clipBoxH < cs.y0 || clipBoxY > cs.y1) {
            return;
        }
    }

    if (mBoundTex != tex) {
        flushBatch();
        mBoundTex = tex;
        glBindTexture(GL_TEXTURE_2D, tex);
    }

    float cx = clipBoxX + clipBoxW * 0.5f;
    float cy = clipBoxY + clipBoxH * 0.5f;
    float hw = clipBoxW * 0.5f;
    float hh = clipBoxH * 0.5f;
    rr = normalizeCornerRadii(rr, std::max(0.0f, clipBoxW), std::max(0.0f, clipBoxH));
    const float maxR = std::max({rr.tl, rr.tr, rr.br, rr.bl});

    float x0 = x, y0 = y;
    float x1 = x + w, y1 = y + h;
    float p0x = x0, p0y = y0;
    float p1x = x1, p1y = y0;
    float p2x = x1, p2y = y1;
    float p3x = x0, p3y = y1;

    if (hasRot) {
        const float pivX = std::isnan(rotPivotX) ? (x + w * 0.5f) : rotPivotX;
        const float pivY = std::isnan(rotPivotY) ? (y + h * 0.5f) : rotPivotY;
        const float rad = rotateDeg * static_cast<float>(M_PI / 180.0);
        const float c = std::cos(rad);
        const float s = std::sin(rad);
        auto rotPt = [&](float &px, float &py) {
            float dx = px - pivX;
            float dy = py - pivY;
            px = pivX + dx * c - dy * s;
            py = pivY + dx * s + dy * c;
        };
        rotPt(p0x, p0y);
        rotPt(p1x, p1y);
        rotPt(p2x, p2y);
        rotPt(p3x, p3y);
        const float minPx = std::min({p0x, p1x, p2x, p3x});
        const float maxPx = std::max({p0x, p1x, p2x, p3x});
        const float minPy = std::min({p0y, p1y, p2y, p3y});
        const float maxPy = std::max({p0y, p1y, p2y, p3y});
        if (!mClipStack.empty()) {
            const ClipState &cs = mClipStack.back();
            if (maxPx < cs.x0 || minPx > cs.x1 || maxPy < cs.y0 || minPy > cs.y1) {
                return;
            }
        }
        if (maxR <= 0.25f) {
            cx = 0.5f * (minPx + maxPx);
            cy = 0.5f * (minPy + maxPy);
            hw = 0.5f * (maxPx - minPx) + 4.0f;
            hh = 0.5f * (maxPy - minPy) + 4.0f;
        }
    }

    const float texMode = unswizzledRgba ? 3.0f : 2.0f;
    GlVertex vt0{p0x, p0y, u0, v0, opacity, opacity, opacity, opacity, cx, cy, hw, hh, rr.tl, rr.tr, rr.br, rr.bl, 0.0f, texMode};
    GlVertex vt1{p1x, p1y, u1, v0, opacity, opacity, opacity, opacity, cx, cy, hw, hh, rr.tl, rr.tr, rr.br, rr.bl, 0.0f, texMode};
    GlVertex vt2{p2x, p2y, u1, v1, opacity, opacity, opacity, opacity, cx, cy, hw, hh, rr.tl, rr.tr, rr.br, rr.bl, 0.0f, texMode};
    GlVertex vt3{p3x, p3y, u0, v1, opacity, opacity, opacity, opacity, cx, cy, hw, hh, rr.tl, rr.tr, rr.br, rr.bl, 0.0f, texMode};

    mBatch.push_back(vt0); mBatch.push_back(vt1); mBatch.push_back(vt2);
    mBatch.push_back(vt0); mBatch.push_back(vt2); mBatch.push_back(vt3);
}

void Gles2Renderer::emitTexturedQuad(uint32_t tex, float x, float y, float w, float h,
                                     float clipBoxX, float clipBoxY, float clipBoxW, float clipBoxH,
                                     float clipRadius, float opacity, float rotateDeg,
                                     float rotPivotX, float rotPivotY,
                                     float u0, float v0, float u1, float v1,
                                     bool unswizzledRgba) {
    emitTexturedQuad(tex, x, y, w, h, clipBoxX, clipBoxY, clipBoxW, clipBoxH,
                     Radii4{clipRadius, clipRadius, clipRadius, clipRadius}, opacity, rotateDeg,
                     rotPivotX, rotPivotY, u0, v0, u1, v1, unswizzledRgba);
}

void Gles2Renderer::prefetchSubtreeImages(DomNode *node,
                                          float baseX,
                                          float baseY,
                                          int stripOffsetY,
                                          const ImageResolver &imgResolver) {
    if (!node || !imgResolver || node->style.displayNone || !node->hasImageDescendant) return;
    const LayoutBox &box = node->layout;
    const ComputedStyle &st = node->style;
    float nx = (st.position == PositionType::Fixed) ? box.x : (baseX + box.x);
    float ny = (st.position == PositionType::Fixed) ? (static_cast<float>(stripOffsetY) + box.y) : (baseY + box.y);

    if (!node->hasFixedDescendant && !mClipStack.empty()) {
        const ClipState &cs = mClipStack.back();
        const float kPrefetchMargin = 140.0f;
        if (nx + node->visualMaxX < cs.x0 - kPrefetchMargin ||
            nx + node->visualMinX > cs.x1 + kPrefetchMargin ||
            ny + node->visualMaxY < cs.y0 - kPrefetchMargin ||
            ny + node->visualMinY > cs.y1 + kPrefetchMargin) {
            return;
        }
    }

    if (!node->style.backgroundImage.empty()) {
        (void)imgResolver(node->style.backgroundImage, nullptr);
    }
    if (isImageTag(node->tag)) {
        std::string src = resolveNodeImageSrc(node);
        if (!src.empty()) {
            (void)imgResolver(src, node);
        }
        return;
    }

    float childX = node->isScrollable() ? (nx - node->scrollX) : nx;
    float childY = node->isScrollable() ? (ny - node->scrollY) : ny;
    for (DomNode *ch : node->children) {
        if (ch->hasImageDescendant) {
            prefetchSubtreeImages(ch, childX, childY, stripOffsetY, imgResolver);
        }
    }
}

namespace {

struct GlStackingLayer {
    DomNode *node;
    float parentX;
    float parentY;
    float parentOpacity;
    float clipX0, clipY0, clipX1, clipY1;
    bool hasAncestorClip;
    bool inMovingSubtree;
    int order;
};

void collectGlStackingLayers(DomNode *container,
                             float childX,
                             float childY,
                             float effOpacity,
                             int stripOffsetY,
                             float clipX0, float clipY0, float clipX1, float clipY1,
                             bool hasAncestorClip,
                             bool inMovingSubtree,
                             int &orderCounter,
                             std::vector<GlStackingLayer> &negLayers,
                             std::vector<GlStackingLayer> &posLayers) {
    for (DomNode *ch : container->children) {
        if (!ch || ch->style.displayNone || ch->tag == "#comment" || ch->style.opacity <= 0.002f) {
            continue;
        }
        const bool chMoving = inMovingSubtree || ch->hasAnimatedPosition ||
                              (!ch->style.translateX.isAuto() && std::fabs(ch->style.translateX.value) > 0.01f) ||
                              (!ch->style.translateY.isAuto() && std::fabs(ch->style.translateY.value) > 0.01f);
        if (ch->style.zIndex != 0) {
            GlStackingLayer item{
                ch, childX, childY, effOpacity,
                clipX0, clipY0, clipX1, clipY1, hasAncestorClip, chMoving,
                orderCounter++
            };
            if (ch->style.zIndex < 0) negLayers.push_back(item);
            else posLayers.push_back(item);
            continue;
        }
        if (ch->minSubtreeZ == 0 && ch->maxSubtreeZ == 0) {
            continue;
        }
        const bool chFixed = (ch->style.position == PositionType::Fixed);
        float cnx = chFixed ? ch->layout.x : (childX + ch->layout.x);
        float cny = chFixed ? (static_cast<float>(stripOffsetY) + ch->layout.y) : (childY + ch->layout.y);
        float nextCx0 = chFixed ? 0.0f : clipX0;
        float nextCy0 = chFixed ? 0.0f : clipY0;
        float nextCx1 = chFixed ? 0.0f : clipX1;
        float nextCy1 = chFixed ? 0.0f : clipY1;
        bool nextHasClip = chFixed ? false : hasAncestorClip;
        const bool chZero = (ch->layout.w <= 0.1f || ch->layout.h <= 0.1f);
        bool chClips = ch->isScrollable() ||
                       (!chZero && !ch->children.empty() &&
                        roundedContainerNeedsChildClip(ch, resolveNodeRadii4(ch->style, ch->layout.w, ch->layout.h)));
        if (chClips) {
            if (nextHasClip) {
                nextCx0 = std::max(nextCx0, cnx);
                nextCy0 = std::max(nextCy0, cny);
                nextCx1 = std::min(nextCx1, cnx + ch->layout.w);
                nextCy1 = std::min(nextCy1, cny + ch->layout.h);
            } else {
                nextCx0 = cnx;
                nextCy0 = cny;
                nextCx1 = cnx + ch->layout.w;
                nextCy1 = cny + ch->layout.h;
                nextHasClip = true;
            }
            if ((nextCx1 <= nextCx0 || nextCy1 <= nextCy0) && !ch->hasFixedDescendant) {
                continue;
            }
        }
        float subX = ch->isScrollable() ? (cnx - ch->scrollX) : cnx;
        float subY = ch->isScrollable() ? (cny - ch->scrollY) : cny;
        collectGlStackingLayers(ch, subX, subY, effOpacity * ch->style.opacity, stripOffsetY,
                                nextCx0, nextCy0, nextCx1, nextCy1, nextHasClip, chMoving,
                                orderCounter, negLayers, posLayers);
    }
}

} // namespace

void Gles2Renderer::paintNodeGl(DomNode *node,
                                float baseX,
                                float baseY,
                                float baseOpacity,
                                int stripOffsetY,
                                int logicalW,
                                int logicalH,
                                const ImageResolver &imgResolver,
                                bool isStackingRoot,
                                bool inMovingSubtree) {
    if (!node || node->style.displayNone || node->tag == "#comment") return;
    const LayoutBox &box = node->layout;
    const ComputedStyle &st = node->style;
    const bool selfMoving = inMovingSubtree || node->hasAnimatedPosition ||
                            (!st.translateX.isAuto() && std::fabs(st.translateX.value) > 0.01f) ||
                            (!st.translateY.isAuto() && std::fabs(st.translateY.value) > 0.01f);
    const bool useSubpixelText = (mSubpixelTextMode == SubpixelTextMode::Always) ||
                                 (mSubpixelTextMode == SubpixelTextMode::Auto && selfMoving);

    const float actT = (st.hasActiveStyle && node->activeBlend > 0.005f) ? node->activeBlend : 0.0f;
    const float nodeOpacity = (actT > 0.0f && st.hasActiveOpacity)
                                  ? (st.opacity + (st.activeOpacity - st.opacity) * actT)
                                  : st.opacity;
    if (nodeOpacity <= 0.002f) {
        return;
    }

    const bool selfIsFixed = isViewportFixedNode(node);
    float nx = selfIsFixed ? box.x : (baseX + box.x);
    float ny = selfIsFixed ? (static_cast<float>(stripOffsetY) + box.y) : (baseY + box.y);

    std::vector<ClipState> savedClips;
    if (selfIsFixed && mClipStack.size() > 1) {
        savedClips.assign(mClipStack.begin() + 1, mClipStack.end());
        mClipStack.resize(1);
        applyClipState(mClipStack.back());
    }
    struct FixedClipRestore {
        Gles2Renderer *self;
        std::vector<ClipState> &saved;
        ~FixedClipRestore() {
            if (!saved.empty()) {
                self->mClipStack.insert(self->mClipStack.end(), saved.begin(), saved.end());
                self->applyClipState(self->mClipStack.back());
            }
        }
    } restoreFixedClips{this, savedClips};

    // O(1) subtree viewport/clip culling using precomputed visual bounds
    if (!node->hasFixedDescendant && !mClipStack.empty()) {
        const ClipState &cs = mClipStack.back();
        if (nx + node->visualMaxX < cs.x0 || nx + node->visualMinX > cs.x1 ||
            ny + node->visualMaxY < cs.y0 || ny + node->visualMinY > cs.y1) {
            if (node->hasImageDescendant) {
                const float kPrefetchMargin = 140.0f;
                if (nx + node->visualMaxX >= cs.x0 - kPrefetchMargin &&
                    nx + node->visualMinX <= cs.x1 + kPrefetchMargin &&
                    ny + node->visualMaxY >= cs.y0 - kPrefetchMargin &&
                    ny + node->visualMinY <= cs.y1 + kPrefetchMargin) {
                    prefetchSubtreeImages(node, baseX, baseY, stripOffsetY, imgResolver);
                }
            }
            return;
        }
    }

    const bool zeroBox = (box.w <= 0.1f || box.h <= 0.1f);
    if (zeroBox) {
        if (isImageTag(node->tag) && imgResolver) {
            const bool explicitZeroSize =
                (st.width.unit != UnitType::Auto && st.width.value <= 0.1f) ||
                (st.height.unit != UnitType::Auto && st.height.value <= 0.1f);
            const bool parentCollapsed =
                node->parent && node->parent->layout.w <= 0.1f && node->parent->layout.h <= 0.1f;
            if (!explicitZeroSize && !parentCollapsed) {
                std::string src = resolveNodeImageSrc(node);
                if (!src.empty()) {
                    (void)imgResolver(src, node);
                }
            }
        }
        if (node->children.empty() || node->tag == "text" || node->tag == "richtext" ||
            (((st.overflowHidden && st.overflowExplicit) || node->isScrollable()) && !node->hasFixedDescendant)) {
            return;
        }
    }

    float effOpacity = baseOpacity * nodeOpacity;
    const float effScaleX = st.scaleX * ((actT > 0.0f && st.hasActiveScale)
                                             ? (1.0f + (st.activeScaleX - 1.0f) * actT)
                                             : 1.0f);
    const float effScaleY = st.scaleY * ((actT > 0.0f && st.hasActiveScale)
                                             ? (1.0f + (st.activeScaleY - 1.0f) * actT)
                                             : 1.0f);
    float originPivX = 0.0f, originPivY = 0.0f;
    resolveTransformOrigin(st, box.w, box.h, static_cast<float>(logicalW), static_cast<float>(logicalH),
                           originPivX, originPivY);
    if (!zeroBox && std::fabs(st.rotateDeg) > 0.1f && !node->children.empty() && mSubtreePainter) {
        const int tw = std::max(1, static_cast<int>(std::ceil(box.w)));
        const int th = std::max(1, static_cast<int>(std::ceil(box.h)));
        if (!mRotSubtreeSurf || mRotSubtreeW != tw || mRotSubtreeH != th) {
            if (mRotSubtreeSurf) cairo_surface_destroy(mRotSubtreeSurf);
            mRotSubtreeSurf = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, tw, th);
            mRotSubtreeW = tw;
            mRotSubtreeH = th;
        }
        if (mRotSubtreeSurf) {
            cairo_t *rcr = cairo_create(mRotSubtreeSurf);
            cairo_set_operator(rcr, CAIRO_OPERATOR_CLEAR);
            cairo_paint(rcr);
            cairo_set_operator(rcr, CAIRO_OPERATOR_OVER);
            mSubtreePainter(rcr, node);
            cairo_destroy(rcr);
            flushBatch();
            mRotSubtreeTex = uploadCairoSurface(mRotSubtreeSurf, mRotSubtreeTex, nullptr, nullptr);
            mBoundTex = mRotSubtreeTex;
            if (mRotSubtreeTex) {
                const float qx = nx + originPivX - originPivX * effScaleX;
                const float qy = ny + originPivY - originPivY * effScaleY;
                const float qw = static_cast<float>(tw) * effScaleX;
                const float qh = static_cast<float>(th) * effScaleY;
                emitTexturedQuad(mRotSubtreeTex, qx, qy, qw, qh,
                                 qx, qy, qw, qh,
                                 Radii4{}, baseOpacity, st.rotateDeg,
                                 nx + originPivX, ny + originPivY);
                return;
            }
        }
    }
    const ScaleXfState prevScaleXf = mScaleXf;
    struct ScaleXfRestore {
        ScaleXfState &dst;
        ScaleXfState saved;
        ~ScaleXfRestore() { dst = saved; }
    } restoreScaleXf{mScaleXf, prevScaleXf};
    if (!zeroBox && (std::fabs(effScaleX - 1.0f) > 0.001f || std::fabs(effScaleY - 1.0f) > 0.001f)) {
        float pivX = nx + originPivX;
        float pivY = ny + originPivY;
        if (prevScaleXf.active) {
            float tx = prevScaleXf.ox + (pivX - prevScaleXf.ox) * prevScaleXf.sx;
            float ty = prevScaleXf.oy + (pivY - prevScaleXf.oy) * prevScaleXf.sy;
            float nsx = prevScaleXf.sx * effScaleX;
            float nsy = prevScaleXf.sy * effScaleY;
            mScaleXf.active = true;
            mScaleXf.sx = nsx;
            mScaleXf.sy = nsy;
            mScaleXf.ox = (std::fabs(1.0f - nsx) > 1e-4f) ? ((tx - pivX * nsx) / (1.0f - nsx)) : pivX;
            mScaleXf.oy = (std::fabs(1.0f - nsy) > 1e-4f) ? ((ty - pivY * nsy) / (1.0f - nsy)) : pivY;
        } else {
            mScaleXf.active = true;
            mScaleXf.ox = pivX;
            mScaleXf.oy = pivY;
            mScaleXf.sx = effScaleX;
            mScaleXf.sy = effScaleY;
        }
    }
    const bool hideSelf = st.visibilityHidden;
    ColorRGBA bgCol = st.backgroundColor;
    if (actT > 0.0f && st.hasActiveBgColor) {
        bgCol.r += (st.activeBgColor.r - bgCol.r) * actT;
        bgCol.g += (st.activeBgColor.g - bgCol.g) * actT;
        bgCol.b += (st.activeBgColor.b - bgCol.b) * actT;
        bgCol.a += (st.activeBgColor.a - bgCol.a) * actT;
    }
    const std::string &bgImgSrc = (actT >= 0.5f && !st.activeBgImage.empty()) ? st.activeBgImage : st.backgroundImage;

    const Radii4 radii4 = resolveNodeRadii4(st, box.w, box.h);

    if (!zeroBox && !hideSelf) {
        if (bgCol.isVisible()) {
            emitSolidRoundedRect(nx, ny, box.w, box.h, radii4,
                                 bgCol.r, bgCol.g,
                                 bgCol.b, bgCol.a * effOpacity);
        }
        if (st.bgGradient.active && st.bgGradient.stops.size() >= 2) {
            if (const TextTexEntry *gt = resolveGradientTex(st, box.w, box.h)) {
                emitTexturedQuad(gt->tex,
                                 nx, ny, box.w, box.h,
                                 nx, ny, box.w, box.h,
                                 radii4, effOpacity, 0.0f, NAN, NAN,
                                 gt->u0, gt->v0, gt->u1, gt->v1);
            }
        }
        if (!bgImgSrc.empty()) {
            const GlTexEntry *bgImg = resolveImageTex(bgImgSrc, nullptr, imgResolver);
            if (bgImg && bgImg->w > 0 && bgImg->h > 0) {
                emitTexturedQuad(bgImg->tex,
                                 nx, ny, box.w, box.h,
                                 nx, ny, box.w, box.h,
                                 radii4, effOpacity);
            }
        }
    }

    // Only emit glScissor + VBO flush when scrollable, overflowing, or a child actually intersects a rounded corner.
    bool doClip = node->isScrollable() ||
                  (!zeroBox && !node->children.empty() &&
                   roundedContainerNeedsChildClip(node, radii4));
    if (doClip) {
        pushClip(nx, ny, std::max(0.0f, box.w), std::max(0.0f, box.h),
                 zeroBox ? Radii4{} : radii4);
    }

    if (zeroBox || hideSelf) {
        // Skip self content rendering for 0-area or visibility:hidden containers while traversing children below
    } else if (isImageTag(node->tag)) {
        std::string src = resolveNodeImageSrc(node);
        const GlTexEntry *img = resolveImageTex(src, node, imgResolver);
        if (img && img->w > 0 && img->h > 0) {
            auto itRes = node->attrs.find("resize");
            auto itMode = (itRes == node->attrs.end()) ? node->attrs.find("mode") : node->attrs.end();
            const std::string *resizePtr = (itRes != node->attrs.end()) ? &itRes->second
                                         : (itMode != node->attrs.end() ? &itMode->second : nullptr);
            float sx = box.w / static_cast<float>(img->w);
            float sy = box.h / static_cast<float>(img->h);
            float dx = 0.0f, dy = 0.0f;
            const bool isCover = resizePtr ? (*resizePtr == "cover" || *resizePtr == "aspectFill")
                                           : (st.objectFit == ObjectFit::Cover);
            const bool isFill = resizePtr ? (*resizePtr == "stretch" || *resizePtr == "scaleToFill")
                                          : (st.objectFit == ObjectFit::Fill);
            if (isCover) {
                float sc = std::max(sx, sy);
                dx = (box.w - img->w * sc) * 0.5f;
                dy = (box.h - img->h * sc) * 0.5f;
                sx = sy = sc;
            } else if (!isFill) {
                float sc = std::min(sx, sy);
                dx = (box.w - img->w * sc) * 0.5f;
                dy = (box.h - img->h * sc) * 0.5f;
                sx = sy = sc;
            }
            emitTexturedQuad(img->tex,
                             nx + dx, ny + dy,
                             img->w * sx, img->h * sy,
                             nx, ny, box.w, box.h,
                             radii4, effOpacity, st.rotateDeg,
                             nx + originPivX, ny + originPivY);
        }
    } else if (node->tag == "hole") {
        const uint32_t *vidPx = nullptr;
        int vw = 0, vh = 0, vstride = 0;
        uint64_t vseq = 0;
        if (openfalcon::lockExternalVideoUnderlayFrame(&vidPx, &vw, &vh, &vstride, &vseq)) {
            if (vseq != mUnderlayTexSeq || !mUnderlayTex) {
                cairo_surface_t *vsuf = cairo_image_surface_create_for_data(
                    reinterpret_cast<unsigned char *>(const_cast<uint32_t *>(vidPx)),
                    CAIRO_FORMAT_ARGB32, vw, vh, vstride);
                if (vsuf && cairo_surface_status(vsuf) == CAIRO_STATUS_SUCCESS) {
                    mUnderlayTex = uploadCairoSurface(vsuf, mUnderlayTex, &mUnderlayTexW, &mUnderlayTexH);
                    mUnderlayTexSeq = vseq;
                }
                if (vsuf) cairo_surface_destroy(vsuf);
            }
            openfalcon::unlockExternalVideoUnderlayFrame();
            emitSolidRoundedRect(nx, ny, box.w, box.h, radii4, 0.0f, 0.0f, 0.0f, effOpacity);
            if (mUnderlayTex && mUnderlayTexW > 0 && mUnderlayTexH > 0) {
                float sc = std::min(box.w / static_cast<float>(mUnderlayTexW),
                                    box.h / static_cast<float>(mUnderlayTexH));
                float dw = static_cast<float>(mUnderlayTexW) * sc;
                float dh = static_cast<float>(mUnderlayTexH) * sc;
                float dx = (box.w - dw) * 0.5f;
                float dy = (box.h - dh) * 0.5f;
                emitTexturedQuad(mUnderlayTex,
                                 nx + dx, ny + dy, dw, dh,
                                 nx, ny, box.w, box.h,
                                 radii4, effOpacity);
            }
        } else {
            // Transparent overlay punch-through for external hardware planes (camera/video)
            pushClip(nx, ny, box.w, box.h, 0.0f);
            glClearColor(0.0f, 0.0f, 0.0f, 0.0f);
            glClear(GL_COLOR_BUFFER_BIT);
            popClip();
        }
    } else if ((node->tag == "canvas" || node->tag == "video") && node->externalGlRingId != 0) {
        if (node->externalGlFenceFd >= 0) {
            int ffd = std::exchange(node->externalGlFenceFd, -1);
            if (mSupportsNativeFenceWait && mEglDisplay && mEglCreateSyncKhr && mEglWaitSyncKhr && mEglDestroySyncKhr) {
                constexpr unsigned int kEglSyncNativeFenceAndroid = 0x3144u;
                constexpr int32_t kEglSyncNativeFenceFdAndroid = 0x3145;
                constexpr int32_t kEglNoneLocal = 0x3038;
                const int32_t syncAttribs[] = {kEglSyncNativeFenceFdAndroid, ffd, kEglNoneLocal};
                void *sync = mEglCreateSyncKhr(static_cast<EGLDisplay>(mEglDisplay),
                                               kEglSyncNativeFenceAndroid,
                                               syncAttribs);
                if (sync) {
                    (void)mEglWaitSyncKhr(static_cast<EGLDisplay>(mEglDisplay), sync, 0);
                    (void)mEglDestroySyncKhr(static_cast<EGLDisplay>(mEglDisplay), sync);
                } else {
                    ::close(ffd);
                }
            } else {
                ::close(ffd);
            }
        }
        auto it = mDmaBufRingCache.find(node->id);
        if (it != mDmaBufRingCache.end() && it->second.ringId == node->externalGlRingId) {
            const uint32_t slot = node->externalGlSlot % 4u;
            const uint32_t slotTex = it->second.texs[slot];
            if (slotTex) {
                bool wantNearest = false;
                if (auto itR = node->attrs.find("imageRendering");
                    itR != node->attrs.end() && itR->second == "pixelated") {
                    wantNearest = true;
                } else if (auto itR2 = node->attrs.find("image-rendering");
                           itR2 != node->attrs.end() && itR2->second == "pixelated") {
                    wantNearest = true;
                }
                if (it->second.nearest[slot] != wantNearest) {
                    GLenum filter = wantNearest ? GL_NEAREST : GL_LINEAR;
                    glBindTexture(GL_TEXTURE_2D, slotTex);
                    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, static_cast<GLint>(filter));
                    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, static_cast<GLint>(filter));
                    if (mBoundTex) glBindTexture(GL_TEXTURE_2D, mBoundTex);
                    it->second.nearest[slot] = wantNearest;
                }
                const float vTop = node->externalGlYInverted ? 1.0f : 0.0f;
                const float vBot = node->externalGlYInverted ? 0.0f : 1.0f;
                emitTexturedQuad(slotTex, nx, ny, box.w, box.h,
                                 nx, ny, box.w, box.h, radii4, effOpacity,
                                 st.rotateDeg, nx + originPivX, ny + originPivY,
                                 0.0f, vTop, 1.0f, vBot, /*unswizzledRgba=*/true);
            }
        }
    } else if ((node->tag == "canvas" || node->tag == "video") && node->canvasSurface) {
        const CanvasTexEntry *ct = resolveCanvasTex(node);
        if (ct) {
            emitTexturedQuad(ct->tex, nx, ny, box.w, box.h,
                             nx, ny, box.w, box.h, radii4, effOpacity,
                             st.rotateDeg, nx + originPivX, ny + originPivY);
        }
    } else if (node->tag == "video") {
        emitSolidRoundedRect(nx, ny, box.w, box.h, radii4, 0.0f, 0.0f, 0.0f, effOpacity);
        if (auto it = node->attrs.find("poster"); it != node->attrs.end() && !it->second.empty()) {
            const GlTexEntry *posterImg = resolveImageTex(it->second, node, imgResolver);
            if (posterImg && posterImg->w > 0 && posterImg->h > 0) {
                float sc = std::min(box.w / static_cast<float>(posterImg->w),
                                    box.h / static_cast<float>(posterImg->h));
                float dx = (box.w - posterImg->w * sc) * 0.5f;
                float dy = (box.h - posterImg->h * sc) * 0.5f;
                emitTexturedQuad(posterImg->tex,
                                 nx + dx, ny + dy,
                                 posterImg->w * sc, posterImg->h * sc,
                                 nx, ny, box.w, box.h,
                                 radii4, effOpacity, st.rotateDeg,
                                 nx + originPivX, ny + originPivY);
            }
        }
    } else if (node->tag == "seekbar") {
        double minV = 0.0, maxV = 100.0, curV = 0.0;
        if (auto it = node->attrs.find("min"); it != node->attrs.end() && !it->second.empty()) minV = std::strtod(it->second.c_str(), nullptr);
        if (auto it = node->attrs.find("max"); it != node->attrs.end() && !it->second.empty()) maxV = std::strtod(it->second.c_str(), nullptr);
        if (maxV <= minV) maxV = minV + 100.0;
        if (auto it = node->attrs.find("value"); it != node->attrs.end() && !it->second.empty()) curV = std::strtod(it->second.c_str(), nullptr);
        double ratio = std::clamp((curV - minV) / (maxV - minV), 0.0, 1.0);

        float vw = static_cast<float>(logicalW);
        float vh = static_cast<float>(logicalH);
        float padL = st.paddingLeft.resolve(box.w, vw, vh);
        float padR = st.paddingRight.resolve(box.w, vw, vh);
        if (std::isnan(padL)) padL = 0.0f;
        if (std::isnan(padR)) padR = 0.0f;

        auto findAttr = [&](std::initializer_list<const char *> keys) -> const std::string * {
            for (const char *k : keys) {
                if (auto it = node->attrs.find(k); it != node->attrs.end() && !it->second.empty()) {
                    return &it->second;
                }
            }
            return nullptr;
        };
        auto pickAttrColor = [&](std::initializer_list<const char *> keys, ColorRGBA defCol) {
            if (const std::string *v = findAttr(keys)) return parseCssColor(*v);
            return defCol;
        };

        float thumbR = std::clamp(box.h * 0.34f, 5.0f, 9.0f);
        if (const std::string *hs = findAttr({"handleSize", "handle-size"})) {
            float v = std::strtof(hs->c_str(), nullptr);
            thumbR = (v <= 0.0f) ? 0.0f : std::clamp(v * 0.5f, 2.0f, box.h * 0.5f);
        }
        float trackH = std::clamp(box.h * 0.22f, 4.0f, 8.0f);
        if (const std::string *ts = findAttr({"trackSize", "track-size"})) {
            float v = std::strtof(ts->c_str(), nullptr);
            if (v > 0.0f) trackH = std::clamp(v, 2.0f, box.h);
        }

        float tx = nx + padL + thumbR;
        float tw = std::max(4.0f, box.w - padL - padR - thumbR * 2.0f);
        float ty = ny + (box.h - trackH) * 0.5f;
        float knobX = tx + static_cast<float>(ratio) * tw;

        ColorRGBA trackCol = pickAttrColor({"backgroundColor", "background-color", "track-color", "trackColor"},
                                           ColorRGBA{1.0f, 1.0f, 1.0f, 0.25f});
        ColorRGBA activeCol = pickAttrColor({"activeColor", "active-color", "progress-color"},
                                            st.color.isVisible() ? st.color : ColorRGBA{0.93f, 0.22f, 0.24f, 1.0f});
        if (const std::string *dis = findAttr({"disabled"}); dis && (*dis == "true" || *dis == "1")) {
            activeCol = pickAttrColor({"disabledColor", "disabled-color"}, activeCol);
        }
        ColorRGBA thumbCol = pickAttrColor({"handleColor", "handle-color", "block-color", "thumb-color"},
                                           ColorRGBA{1.0f, 1.0f, 1.0f, 1.0f});

        float trackRad = std::min(trackH * 0.5f, st.borderRadius > 0.0f ? st.borderRadius : trackH * 0.5f);
        if (trackCol.a * effOpacity > 0.002f) {
            emitSolidRoundedRect(tx, ty, tw, trackH, trackRad,
                                 trackCol.r, trackCol.g, trackCol.b, trackCol.a * effOpacity);
        }
        float fillW = std::max(0.0f, knobX - tx);
        if (fillW > 0.5f && activeCol.a * effOpacity > 0.002f) {
            emitSolidRoundedRect(tx, ty, fillW, trackH, trackRad,
                                 activeCol.r, activeCol.g, activeCol.b, activeCol.a * effOpacity);
        }
        if (thumbR > 0.5f && thumbCol.a * effOpacity > 0.002f) {
            emitSolidRoundedRect(knobX - thumbR, ny + box.h * 0.5f - thumbR, thumbR * 2.0f, thumbR * 2.0f, thumbR,
                                 thumbCol.r, thumbCol.g, thumbCol.b, thumbCol.a * effOpacity);
        }
    } else if (node->tag == "richtext") {
        bool visible = true;
        if (!mClipStack.empty()) {
            const ClipState &cs = mClipStack.back();
            if (nx + box.w < cs.x0 || nx > cs.x1 || ny + box.h < cs.y0 || ny > cs.y1) {
                visible = false;
            }
        }
        if (visible) {
            const TextTexEntry *tt = resolveRichTextTex(node, logicalW, logicalH, mActiveMeasureCr, imgResolver);
            if (tt) {
                float sx = useSubpixelText ? nx : std::round(nx);
                float sy = useSubpixelText ? ny : std::round(ny);
                auto fw = static_cast<float>(tt->w);
                auto fh = static_cast<float>(tt->h);
                emitTexturedQuad(tt->tex, sx, sy, fw, fh, sx, sy, fw, fh, 0.0f, effOpacity,
                                 0.0f, NAN, NAN, tt->u0, tt->v0, tt->u1, tt->v1);
            }
        }
    } else if (node->tag == "#text" || node->tag == "text" ||
               node->tag == "input" || node->tag == "textarea") {
        const std::string *txtPtr = nullptr;
        ColorRGBA col = node->resolvedColor();
        if (node->tag == "input" || node->tag == "textarea") {
            auto itVal = node->attrs.find("value");
            if (itVal != node->attrs.end() && !itVal->second.empty()) {
                txtPtr = &itVal->second;
            } else {
                auto itPh = node->attrs.find("placeholder");
                if (itPh != node->attrs.end() && !itPh->second.empty()) {
                    txtPtr = &itPh->second;
                    col = ColorRGBA{0.52f, 0.53f, 0.56f, 1.0f};
                }
            }
        } else {
            const std::string &rt = node->resolvedText();
            if (!rt.empty()) txtPtr = &rt;
        }
        if (txtPtr && !txtPtr->empty()) {
            bool visible = true;
            if (!mClipStack.empty()) {
                const ClipState &cs = mClipStack.back();
                if (nx + box.w < cs.x0 || nx > cs.x1 || ny + box.h < cs.y0 || ny > cs.y1) {
                    visible = false;
                }
            }
            if (visible) {
                const TextTexEntry *tt = resolveTextTex(node, *txtPtr, col, logicalW, logicalH);
                if (tt) {
                    float sx = useSubpixelText ? nx : std::round(nx);
                    float sy = useSubpixelText ? ny : std::round(ny);
                    auto fw = static_cast<float>(tt->w);
                    auto fh = static_cast<float>(tt->h);
                    emitTexturedQuad(tt->tex, sx, sy, fw, fh, sx, sy, fw, fh, 0.0f, effOpacity,
                                     0.0f, NAN, NAN, tt->u0, tt->v0, tt->u1, tt->v1);
                }
            }
        }
    }

    if (node->tag != "text" && node->tag != "richtext") {
        float childX = node->isScrollable() ? (nx - node->scrollX) : nx;
        float childY = node->isScrollable() ? (ny - node->scrollY) : ny;

        if (isStackingRoot && (node->minSubtreeZ < 0 || node->maxSubtreeZ > 0)) {
            std::vector<GlStackingLayer> negLayers;
            std::vector<GlStackingLayer> posLayers;
            int orderCounter = 0;
            collectGlStackingLayers(node, childX, childY, effOpacity, stripOffsetY,
                                    0.0f, 0.0f, 0.0f, 0.0f, false, selfMoving,
                                    orderCounter, negLayers, posLayers);

            auto cmpLayer = [](const GlStackingLayer &a, const GlStackingLayer &b) {
                if (a.node->style.zIndex != b.node->style.zIndex) {
                    return a.node->style.zIndex < b.node->style.zIndex;
                }
                return a.order < b.order;
            };

            auto paintLayers = [&](std::vector<GlStackingLayer> &layers) {
                if (layers.empty()) return;
                std::sort(layers.begin(), layers.end(), cmpLayer);
                for (const auto &ly : layers) {
                    bool pushedExtraClip = false;
                    if (ly.hasAncestorClip && ly.node->style.position != PositionType::Fixed) {
                        pushClip(ly.clipX0, ly.clipY0,
                                 std::max(0.0f, ly.clipX1 - ly.clipX0),
                                 std::max(0.0f, ly.clipY1 - ly.clipY0), 0.0f);
                        pushedExtraClip = true;
                    }
                    paintNodeGl(ly.node, ly.parentX, ly.parentY, ly.parentOpacity,
                                stripOffsetY, logicalW, logicalH, imgResolver,
                                /*isStackingRoot=*/true, ly.inMovingSubtree);
                    if (pushedExtraClip) {
                        popClip();
                    }
                }
            };

            paintLayers(negLayers);
            for (DomNode *ch : node->children) {
                if (!ch || ch->style.zIndex != 0) continue;
                if (ch->tag == "#text" && node->children.size() > 1 && ch->isWhitespaceOnlyText()) {
                    continue;
                }
                paintNodeGl(ch, childX, childY, effOpacity, stripOffsetY, logicalW, logicalH,
                            imgResolver, /*isStackingRoot=*/false, selfMoving);
            }
            paintLayers(posLayers);
        } else {
            for (DomNode *ch : node->children) {
                if (!ch || (!isStackingRoot && ch->style.zIndex != 0)) continue;
                if (ch->tag == "#text" && node->children.size() > 1 && ch->isWhitespaceOnlyText()) {
                    continue;
                }
                paintNodeGl(ch, childX, childY, effOpacity, stripOffsetY, logicalW, logicalH,
                            imgResolver, /*isStackingRoot=*/false, selfMoving);
            }
        }

        if (!zeroBox && node->isScrollable() && !node->isSliderCarousel()) {
            auto itSb = node->attrs.find("show-scrollbar");
            if (itSb == node->attrs.end()) itSb = node->attrs.find("showScrollbar");
            bool showBar = (itSb == node->attrs.end() || itSb->second != "false");
            if (showBar && node->isHorizontalScroller() && node->layout.contentW > box.w + 4.0f) {
                float ratio = box.w / node->layout.contentW;
                float thumbW = std::max(28.0f, box.w * ratio);
                float maxScroll = node->layout.contentW - box.w;
                float thumbX = (maxScroll > 0.0f) ? (node->scrollX / maxScroll) * (box.w - thumbW) : 0.0f;
                emitSolidRoundedRect(nx + thumbX + 6.0f, ny + box.h - 5.0f,
                                     std::max(12.0f, thumbW - 12.0f), 3.0f, 1.5f,
                                     0.58f, 0.60f, 0.65f, 0.50f * effOpacity);
            } else if (showBar && !node->isHorizontalScroller() && node->layout.contentH > box.h + 4.0f) {
                float ratio = box.h / node->layout.contentH;
                float thumbH = std::max(18.0f, box.h * ratio);
                float maxScroll = node->layout.contentH - box.h;
                float thumbY = (maxScroll > 0.0f) ? (node->scrollY / maxScroll) * (box.h - thumbH) : 0.0f;
                emitSolidRoundedRect(nx + box.w - 4.0f, ny + thumbY + 2.0f,
                                     2.5f, std::max(8.0f, thumbH - 4.0f), 1.25f,
                                     0.55f, 0.56f, 0.60f, 0.45f * effOpacity);
            }
        }
    }

    if (doClip) {
        popClip();
    }

    ColorRGBA borderCol = st.borderColor;
    if (actT > 0.0f && st.hasActiveBorderColor) {
        borderCol.r += (st.activeBorderColor.r - borderCol.r) * actT;
        borderCol.g += (st.activeBorderColor.g - borderCol.g) * actT;
        borderCol.b += (st.activeBorderColor.b - borderCol.b) * actT;
        borderCol.a += (st.activeBorderColor.a - borderCol.a) * actT;
    }
    if (!zeroBox && !hideSelf && borderCol.isVisible()) {
        float bw = std::max({st.borderTopWidth, st.borderRightWidth, st.borderBottomWidth, st.borderLeftWidth});
        if (bw > 0.1f) {
            float ba = borderCol.a * effOpacity;
            if (st.borderTopWidth > 0 && st.borderRightWidth > 0 &&
                st.borderBottomWidth > 0 && st.borderLeftWidth > 0) {
                emitRoundedBorder(nx, ny, box.w, box.h, radii4, bw,
                                  borderCol.r, borderCol.g, borderCol.b, ba);
            } else {
                if (st.borderTopWidth > 0) {
                    emitSolidRoundedRect(nx, ny, box.w, st.borderTopWidth, 0.0f,
                                         borderCol.r, borderCol.g, borderCol.b, ba);
                }
                if (st.borderBottomWidth > 0) {
                    emitSolidRoundedRect(nx, ny + box.h - st.borderBottomWidth, box.w, st.borderBottomWidth, 0.0f,
                                         borderCol.r, borderCol.g, borderCol.b, ba);
                }
                if (st.borderLeftWidth > 0) {
                    emitSolidRoundedRect(nx, ny, st.borderLeftWidth, box.h, 0.0f,
                                         borderCol.r, borderCol.g, borderCol.b, ba);
                }
                if (st.borderRightWidth > 0) {
                    emitSolidRoundedRect(nx + box.w - st.borderRightWidth, ny, st.borderRightWidth, box.h, 0.0f,
                                         borderCol.r, borderCol.g, borderCol.b, ba);
                }
            }
        }
    }
}

void Gles2Renderer::renderTargetPass(int targetW,
                                     int targetH,
                                     int offsetY,
                                     DomNode *root,
                                     int logicalW,
                                     int logicalH,
                                     cairo_t *measureCr,
                                     const ImageResolver &imgResolver,
                                     bool hasModalOverlay,
                                     const std::string &modalOverlaySignature,
                                     const OverlayPainter &modalPainter,
                                     const std::string &toastText,
                                     const OverlayPainter &toastPainter,
                                     bool flip180,
                                     DomNode *slideOverlayRoot,
                                     float slideOverlayOffsetY,
                                     const std::string &slideOverlayWorkspaceDir,
                                     const ImageResolver &slideOverlayImgResolver) {
    ++mFrameSeq;
    mActiveTargetW = targetW;
    mActiveTargetH = targetH;
    mActiveFlip180 = flip180;
    mActiveMeasureCr = measureCr;
    mBatch.clear();
    mClipStack.clear();
    mFrameDrawCalls = 0;

    glViewport(0, 0, targetW, targetH);
    glDisable(GL_SCISSOR_TEST);
    glDisable(GL_DEPTH_TEST);
    // Full-frame pure-black tile clear on Mali-G52 TBDR (avoids loading prior frame from DDR)
    glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
    glClear(GL_COLOR_BUFFER_BIT);

    glUseProgram(mProgram);
    glEnableVertexAttribArray(mAttrPosUV);
    glEnableVertexAttribArray(mAttrColor);
    glEnableVertexAttribArray(mAttrBox);
    glEnableVertexAttribArray(mAttrRadii);
    glEnableVertexAttribArray(mAttrParams);
    glUniform2f(mUniScreenSize, static_cast<float>(targetW), static_cast<float>(targetH));
    glUniform1f(mUniFlip180, flip180 ? 1.0f : 0.0f);
    glUniform1i(mUniTex, 0);

    glActiveTexture(GL_TEXTURE0);
    mBoundTex = mWhiteTex;
    glBindTexture(GL_TEXTURE_2D, mWhiteTex);

    glEnable(GL_BLEND);
    glBlendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
    glEnable(GL_SCISSOR_TEST);

    pushClip(0.0f, static_cast<float>(offsetY),
             static_cast<float>(logicalW), static_cast<float>(logicalH), 0.0f);

    if (hasModalOverlay) {
        if (!mModalOverlayTex || mModalOverlaySig != modalOverlaySignature ||
            mModalOverlayW != logicalW || mModalOverlayH != logicalH) {
            cairo_surface_t *ov = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, logicalW, logicalH);
            cairo_t *cr = cairo_create(ov);
            if (modalPainter) modalPainter(cr);
            cairo_destroy(cr);
            mModalOverlayTex = uploadCairoSurface(ov, mModalOverlayTex, &mModalOverlayW, &mModalOverlayH);
            cairo_surface_destroy(ov);
            mModalOverlaySig = modalOverlaySignature;
        }
        if (mModalOverlayTex) {
            emitTexturedQuad(mModalOverlayTex,
                             0.0f, static_cast<float>(offsetY),
                             static_cast<float>(logicalW), static_cast<float>(logicalH),
                             0.0f, static_cast<float>(offsetY),
                             static_cast<float>(logicalW), static_cast<float>(logicalH),
                             0.0f, 1.0f);
        }
    } else {
        const bool overlayCoversAll = (slideOverlayRoot != nullptr && slideOverlayOffsetY >= -0.5f);
        if (root && !overlayCoversAll) {
            computeFlexLayout(root, static_cast<float>(logicalW), static_cast<float>(logicalH), measureCr);
            paintNodeGl(root, 0.0f, static_cast<float>(offsetY), 1.0f,
                        offsetY, logicalW, logicalH, imgResolver);
            if (slideOverlayRoot && slideOverlayOffsetY > -static_cast<float>(logicalH) + 0.5f) {
                float progress = std::clamp(1.0f + slideOverlayOffsetY / std::max(1.0f, static_cast<float>(logicalH)),
                                            0.0f, 1.0f);
                if (progress > 0.01f) {
                    emitSolidRoundedRect(0.0f, static_cast<float>(offsetY),
                                         static_cast<float>(logicalW), static_cast<float>(logicalH),
                                         0.0f, 0.0f, 0.0f, 0.0f, 0.42f * progress);
                }
            }
        }
        if (slideOverlayRoot && slideOverlayOffsetY > -static_cast<float>(logicalH) + 0.5f) {
            std::string prevWs = mWorkspaceDir;
            if (!slideOverlayWorkspaceDir.empty()) {
                mWorkspaceDir = slideOverlayWorkspaceDir;
            }
            const int ovBaseY = offsetY + static_cast<int>(std::lround(slideOverlayOffsetY));
            computeFlexLayout(slideOverlayRoot, static_cast<float>(logicalW), static_cast<float>(logicalH), measureCr);
            paintNodeGl(slideOverlayRoot, 0.0f, static_cast<float>(ovBaseY), 1.0f,
                        ovBaseY, logicalW, logicalH,
                        slideOverlayImgResolver ? slideOverlayImgResolver : imgResolver);
            mWorkspaceDir = std::move(prevWs);
        }
    }

    if (!toastText.empty()) {
        if (!mToastOverlayTex || mToastOverlaySig != toastText ||
            mToastOverlayW != logicalW || mToastOverlayH != logicalH) {
            cairo_surface_t *ts = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, logicalW, logicalH);
            cairo_t *cr = cairo_create(ts);
            if (toastPainter) toastPainter(cr);
            cairo_destroy(cr);
            mToastOverlayTex = uploadCairoSurface(ts, mToastOverlayTex, &mToastOverlayW, &mToastOverlayH);
            cairo_surface_destroy(ts);
            mToastOverlaySig = toastText;
        }
        if (mToastOverlayTex) {
            emitTexturedQuad(mToastOverlayTex,
                             0.0f, static_cast<float>(offsetY),
                             static_cast<float>(logicalW), static_cast<float>(logicalH),
                             0.0f, static_cast<float>(offsetY),
                             static_cast<float>(logicalW), static_cast<float>(logicalH),
                             0.0f, 1.0f);
        }
    }

    popClip();
    flushBatch();
    mLastFrameDrawCalls = mFrameDrawCalls;
    glDisable(GL_SCISSOR_TEST);
}

void Gles2Renderer::renderAndPresent(DomNode *root,
                                     bool stripMode,
                                     int logicalW,
                                     int logicalH,
                                     int offsetY,
                                     cairo_t *measureCr,
                                     const ImageResolver &imgResolver,
                                     bool hasModalOverlay,
                                     const std::string &modalOverlaySignature,
                                     const OverlayPainter &modalPainter,
                                     const std::string &toastText,
                                     const OverlayPainter &toastPainter,
                                     bool flip180,
                                     DomNode *slideOverlayRoot,
                                     float slideOverlayOffsetY,
                                     const std::string &slideOverlayWorkspaceDir,
                                     const ImageResolver &slideOverlayImgResolver) {
    if (!mReady) return;
    int64_t t0 = monotonicUs();

    EGLDisplay edpy = static_cast<EGLDisplay>(mEglDisplay);
    EGLSurface esurf = static_cast<EGLSurface>(mEglSurface);
    EGLContext ectx = static_cast<EGLContext>(mEglContext);
    eglMakeCurrent(edpy, esurf, esurf, ectx);

    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    renderTargetPass(mBufW, mBufH, stripMode ? offsetY : 0, root,
                     logicalW, logicalH, measureCr, imgResolver,
                     hasModalOverlay, modalOverlaySignature, modalPainter,
                     toastText, toastPainter, flip180,
                     slideOverlayRoot, slideOverlayOffsetY,
                     slideOverlayWorkspaceDir, slideOverlayImgResolver);

    eglSwapBuffers(edpy, esurf);
    mLastFrameUs = monotonicUs() - t0;
}

bool Gles2Renderer::captureViewportPng(const std::string &outPath,
                                       DomNode *root,
                                       int logicalW,
                                       int logicalH,
                                       cairo_t *measureCr,
                                       const ImageResolver &imgResolver,
                                       bool hasModalOverlay,
                                       const std::string &modalOverlaySignature,
                                       const OverlayPainter &modalPainter,
                                       const std::string &toastText,
                                       const OverlayPainter &toastPainter,
                                       DomNode *slideOverlayRoot,
                                       float slideOverlayOffsetY,
                                       const std::string &slideOverlayWorkspaceDir,
                                       const ImageResolver &slideOverlayImgResolver) {
    if (!mReady || logicalW <= 0 || logicalH <= 0) return false;

    EGLDisplay edpy = static_cast<EGLDisplay>(mEglDisplay);
    EGLSurface esurf = static_cast<EGLSurface>(mEglSurface);
    EGLContext ectx = static_cast<EGLContext>(mEglContext);
    eglMakeCurrent(edpy, esurf, esurf, ectx);

    GLuint fbo = 0, colorTex = 0;
    glGenTextures(1, &colorTex);
    glBindTexture(GL_TEXTURE_2D, colorTex);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, logicalW, logicalH, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);

    glGenFramebuffers(1, &fbo);
    glBindFramebuffer(GL_FRAMEBUFFER, fbo);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, colorTex, 0);
    if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) {
        glBindFramebuffer(GL_FRAMEBUFFER, 0);
        glDeleteFramebuffers(1, &fbo);
        glDeleteTextures(1, &colorTex);
        return false;
    }

    renderTargetPass(logicalW, logicalH, 0, root,
                     logicalW, logicalH, measureCr, imgResolver,
                     hasModalOverlay, modalOverlaySignature, modalPainter,
                     toastText, toastPainter, false,
                     slideOverlayRoot, slideOverlayOffsetY,
                     slideOverlayWorkspaceDir, slideOverlayImgResolver);

    std::vector<uint8_t> rgba(static_cast<size_t>(logicalW) * static_cast<size_t>(logicalH) * 4);
    glPixelStorei(GL_PACK_ALIGNMENT, 4);
    glReadPixels(0, 0, logicalW, logicalH, GL_RGBA, GL_UNSIGNED_BYTE, rgba.data());

    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    glDeleteFramebuffers(1, &fbo);
    glDeleteTextures(1, &colorTex);

    cairo_surface_t *cap = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, logicalW, logicalH);
    unsigned char *dst = cairo_image_surface_get_data(cap);
    int stride = cairo_image_surface_get_stride(cap);
    for (int y = 0; y < logicalH; ++y) {
        const uint8_t *srcRow = rgba.data() + static_cast<size_t>(logicalH - 1 - y) * logicalW * 4;
        auto *dstRow = reinterpret_cast<uint32_t *>(dst + static_cast<size_t>(y) * stride);
        for (int x = 0; x < logicalW; ++x) {
            uint8_t r = srcRow[x * 4 + 0];
            uint8_t g = srcRow[x * 4 + 1];
            uint8_t b = srcRow[x * 4 + 2];
            dstRow[x] = (0xFFu << 24) | (static_cast<uint32_t>(r) << 16) |
                        (static_cast<uint32_t>(g) << 8) | static_cast<uint32_t>(b);
        }
    }
    cairo_surface_mark_dirty(cap);
    cairo_status_t st = cairo_surface_write_to_png(cap, outPath.c_str());
    cairo_surface_destroy(cap);
    return st == CAIRO_STATUS_SUCCESS;
}

} // namespace openfalcon
