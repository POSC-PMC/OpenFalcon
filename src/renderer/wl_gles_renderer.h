// SPDX-License-Identifier: MIT
#pragma once

#include "openfalcon/display_list.h"
#include "openfalcon/dom_node.h"

#include <cairo/cairo.h>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

struct stbrp_context;
struct stbrp_node;

struct wl_display;
struct wl_surface;
struct wl_egl_window;

namespace openfalcon {

class Gles2Renderer {
public:
    using ImageResolver = std::function<cairo_surface_t *(const std::string &src, DomNode *ownerNode)>;
    using OverlayPainter = std::function<void(cairo_t *cr)>;
    using SubtreePainter = std::function<void(cairo_t *cr, DomNode *subRoot)>;

    struct Radii4 {
        float tl = 0.0f;
        float tr = 0.0f;
        float br = 0.0f;
        float bl = 0.0f;
    };

    Gles2Renderer();
    ~Gles2Renderer();

    bool init(struct wl_display *display, struct wl_surface *surface, int bufW, int bufH);
    void shutdown();

    bool isReady() const { return mReady; }
    const std::string &rendererSummary() const { return mSummary; }
    const std::string &glRendererString() const { return mGlRenderer; }
    size_t textureCacheCount() const {
        return mImageTexCache.size() + mTextTexCache.size() + mCanvasTexCache.size();
    }
    int64_t lastFrameUs() const { return mLastFrameUs; }
    uint32_t lastFrameDrawCalls() const { return mLastFrameDrawCalls; }
    size_t textAtlasPageCount() const { return mTextAtlasPages.size(); }
    bool supportsDmaBufImport() const { return mReady && mSupportsDmaBufImport; }
    size_t activeDmaBufRingCount() const { return mDmaBufRingCache.size(); }

    bool importDmaBufRing(int nodeId,
                          uint64_t ringId,
                          int w,
                          int h,
                          uint32_t drmFourcc,
                          const int fds[4],
                          const uint32_t pitches[4]);
    void releaseDmaBufRing(int nodeId);

    void clearCaches();
    void invalidateImageCache();
    void setWorkspaceDir(const std::string &ws) { mWorkspaceDir = ws; }
    void setSubtreePainter(SubtreePainter painter) { mSubtreePainter = std::move(painter); }

    void renderAndPresent(DomNode *root,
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
                          bool flip180 = false,
                          DomNode *slideOverlayRoot = nullptr,
                          float slideOverlayOffsetY = 0.0f,
                          const std::string &slideOverlayWorkspaceDir = "",
                          const ImageResolver &slideOverlayImgResolver = nullptr);

    bool captureViewportPng(const std::string &outPath,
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
                            DomNode *slideOverlayRoot = nullptr,
                            float slideOverlayOffsetY = 0.0f,
                            const std::string &slideOverlayWorkspaceDir = "",
                            const ImageResolver &slideOverlayImgResolver = nullptr);

private:
    struct GlVertex {
        float x, y, u, v;
        float r, g, b, a;
        float cx, cy, hw, hh;
        float rTL, rTR, rBR, rBL;
        float borderW, mode;
    };

    struct ClipState {
        float x0, y0, x1, y1;
        float rcx, rcy, rhw, rhh;
        float rTL, rTR, rBR, rBL;
    };

    struct GlTexEntry {
        uint32_t tex = 0;
        int w = 0;
        int h = 0;
        uint64_t lastFrame = 0;
        uint64_t contentHash = 0;
    };

    struct TextTexEntry {
        uint32_t tex = 0;
        int w = 0;
        int h = 0;
        float u0 = 0.0f;
        float v0 = 0.0f;
        float u1 = 1.0f;
        float v1 = 1.0f;
        int16_t atlasPage = -1;
        uint64_t lastFrame = 0;
    };

    struct TextAtlasPage;

    enum class SubpixelTextMode : uint8_t {
        Auto = 0,
        Always = 1,
        Never = 2
    };

    struct CanvasTexEntry {
        uint32_t tex = 0;
        int w = 0;
        int h = 0;
        uint32_t gen = 0;
        uintptr_t surfacePtr = 0;
        bool nearest = false;
    };

    struct DmaBufRingEntry {
        uint64_t ringId = 0;
        int w = 0;
        int h = 0;
        void *images[4]{nullptr, nullptr, nullptr, nullptr};
        uint32_t texs[4]{0, 0, 0, 0};
        bool nearest[4]{false, false, false, false};
    };

    void renderTargetPass(int targetW,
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
                          DomNode *slideOverlayRoot = nullptr,
                          float slideOverlayOffsetY = 0.0f,
                          const std::string &slideOverlayWorkspaceDir = "",
                          const ImageResolver &slideOverlayImgResolver = nullptr);

    void paintNodeGl(DomNode *node,
                     float baseX,
                     float baseY,
                     float baseOpacity,
                     int stripOffsetY,
                     int logicalW,
                     int logicalH,
                     const ImageResolver &imgResolver,
                     bool isStackingRoot = true,
                     bool inMovingSubtree = false);
    void replayDisplayList(const DisplayList &dl,
                           int logicalW,
                           int logicalH,
                           const ImageResolver &imgResolver);

    void bindActiveVboAttribs();
    void applyClipState(const ClipState &cs);
    void pushClip(float x, float y, float w, float h, const Radii4 &radii);
    void pushClip(float x, float y, float w, float h, float radius);
    void popClip();
    void flushBatch();

    void emitSolidRoundedRect(float x, float y, float w, float h, const Radii4 &radii,
                              float r, float g, float b, float a);
    void emitSolidRoundedRect(float x, float y, float w, float h, float radius,
                              float r, float g, float b, float a);
    void emitRoundedBorder(float x, float y, float w, float h, const Radii4 &radii, float borderW,
                           float r, float g, float b, float a);
    void emitRoundedBorder(float x, float y, float w, float h, float radius, float borderW,
                           float r, float g, float b, float a);
    void emitTexturedQuad(uint32_t tex, float x, float y, float w, float h,
                          float clipBoxX, float clipBoxY, float clipBoxW, float clipBoxH,
                          const Radii4 &clipRadii, float opacity, float rotateDeg = 0.0f,
                          float rotPivotX = NAN, float rotPivotY = NAN,
                          float u0 = 0.0f, float v0 = 0.0f, float u1 = 1.0f, float v1 = 1.0f,
                          bool unswizzledRgba = false);
    void emitTexturedQuad(uint32_t tex, float x, float y, float w, float h,
                          float clipBoxX, float clipBoxY, float clipBoxW, float clipBoxH,
                          float clipRadius, float opacity, float rotateDeg = 0.0f,
                          float rotPivotX = NAN, float rotPivotY = NAN,
                          float u0 = 0.0f, float v0 = 0.0f, float u1 = 1.0f, float v1 = 1.0f,
                          bool unswizzledRgba = false);

    uint32_t uploadCairoSurface(cairo_surface_t *surf, uint32_t existingTex, int *outW, int *outH);
    void uploadCairoSurfaceSubRect(cairo_surface_t *surf, uint32_t tex, int dx, int dy, int dw, int dh);
    const GlTexEntry *resolveImageTex(const std::string &src, DomNode *ownerNode, const ImageResolver &imgResolver);
    const TextTexEntry *resolveGradientTex(const ComputedStyle &st, float w, float h);
    const TextTexEntry *resolveTextTex(DomNode *node, const std::string &txt, ColorRGBA col,
                                       int logicalW, int logicalH);
    const TextTexEntry *resolveRichTextTex(DomNode *node, int logicalW, int logicalH,
                                           cairo_t *measureCr, const ImageResolver &imgResolver);
    const CanvasTexEntry *resolveCanvasTex(DomNode *node);
    void pruneImageCacheIfNeeded();
    void pruneTextCacheIfNeeded();
    const TextTexEntry *storeTextTexEntry(uint64_t key, uint32_t tex, int w, int h);
    const TextTexEntry *storeOrPackTextSurface(uint64_t key, cairo_surface_t *surf);
    void prefetchSubtreeImages(DomNode *node, float baseX, float baseY, int stripOffsetY,
                               const ImageResolver &imgResolver);

    DisplayList mDisplayList;

    struct wl_egl_window *mWlEglWindow = nullptr;
    void *mEglDisplay = nullptr;
    void *mEglContext = nullptr;
    void *mEglSurface = nullptr;

    bool mReady = false;
    int mBufW = 0;
    int mBufH = 0;
    int mActiveTargetW = 0;
    int mActiveTargetH = 0;
    bool mActiveFlip180 = false;

    static constexpr int kTextAtlasSize = 1024;
    static constexpr int kTextAtlasMaxEntryW = 896;
    static constexpr int kTextAtlasMaxEntryH = 256;
    static constexpr size_t kVboRingSlots = 16;

    uint32_t mProgram = 0;
    uint32_t mVboRing[kVboRingSlots]{};
    int mActiveVboSlot = 0;
    uint32_t mFrameDrawCalls = 0;
    uint32_t mLastFrameDrawCalls = 0;
    uint32_t mWhiteTex = 0;
    bool mTextAtlasEnabled = true;
    SubpixelTextMode mSubpixelTextMode = SubpixelTextMode::Auto;

    int mAttrPosUV = -1;
    int mAttrColor = -1;
    int mAttrBox = -1;
    int mAttrRadii = -1;
    int mAttrParams = -1;

    int mUniScreenSize = -1;
    int mUniFlip180 = -1;
    int mUniTex = -1;
    int mUniClipBox = -1;
    int mUniClipRadii = -1;

    struct ScaleXfState {
        bool active = false;
        float ox = 0.0f;
        float oy = 0.0f;
        float sx = 1.0f;
        float sy = 1.0f;
    };

    uint32_t mBoundTex = 0;
    std::vector<GlVertex> mBatch;
    std::vector<ClipState> mClipStack;
    ScaleXfState mScaleXf;

    uint64_t mFrameSeq = 0;
    int64_t mLastFrameUs = 0;
    cairo_t *mActiveMeasureCr = nullptr;

    std::string mGlVendor;
    std::string mGlRenderer;
    std::string mGlVersion;
    std::string mSummary = "Cairo-SHM";

    std::unordered_map<std::string, GlTexEntry> mImageTexCache;
    size_t mImageTexBytes = 0;
    std::unordered_map<uint64_t, TextTexEntry> mTextTexCache;
    size_t mTextTexBytes = 0;
    std::vector<std::unique_ptr<TextAtlasPage>> mTextAtlasPages;
    std::vector<uint8_t> mAtlasUploadScratch;
    std::vector<uint8_t> mCanvasSubUploadBuf;
    std::unordered_map<int, CanvasTexEntry> mCanvasTexCache;
    std::unordered_map<int, DmaBufRingEntry> mDmaBufRingCache;

    bool mSupportsDmaBufImport = false;
    bool mSupportsNativeFenceWait = false;
    void *(*mEglCreateImageKhr)(void *, void *, unsigned int, void *, const int32_t *) = nullptr;
    unsigned int (*mEglDestroyImageKhr)(void *, void *) = nullptr;
    void (*mGlEglImageTargetTexture2dOes)(unsigned int, void *) = nullptr;
    void *(*mEglCreateSyncKhr)(void *, unsigned int, const int32_t *) = nullptr;
    unsigned int (*mEglDestroySyncKhr)(void *, void *) = nullptr;
    int32_t (*mEglWaitSyncKhr)(void *, void *, int32_t) = nullptr;

    uint32_t mModalOverlayTex = 0;
    int mModalOverlayW = 0;
    int mModalOverlayH = 0;
    std::string mModalOverlaySig;

    uint32_t mToastOverlayTex = 0;
    int mToastOverlayW = 0;
    int mToastOverlayH = 0;
    std::string mToastOverlaySig;
    std::string mWorkspaceDir;
    SubtreePainter mSubtreePainter;
    cairo_surface_t *mRotSubtreeSurf = nullptr;
    int mRotSubtreeW = 0;
    int mRotSubtreeH = 0;
    uint32_t mRotSubtreeTex = 0;
    uint32_t mUnderlayTex = 0;
    int mUnderlayTexW = 0;
    int mUnderlayTexH = 0;
    uint64_t mUnderlayTexSeq = 0;
};

} // namespace openfalcon
