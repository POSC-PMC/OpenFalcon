// SPDX-License-Identifier: MIT
#pragma once

#include "openfalcon/dom_node.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <string>
#include <unordered_map>
#include <vector>

namespace openfalcon {

struct DirtyRectI {
    int x = 0;
    int y = 0;
    int w = 0;
    int h = 0;

    bool empty() const { return w <= 0 || h <= 0; }
    int right() const { return x + w; }
    int bottom() const { return y + h; }
    int64_t area() const {
        return empty() ? 0 : static_cast<int64_t>(w) * static_cast<int64_t>(h);
    }

    bool operator==(const DirtyRectI &o) const {
        return x == o.x && y == o.y && w == o.w && h == o.h;
    }
    bool operator!=(const DirtyRectI &o) const { return !(*this == o); }

    bool intersectsOrNear(const DirtyRectI &o, int gapPx = 4) const {
        if (empty() || o.empty()) return false;
        return !(right() + gapPx < o.x || o.right() + gapPx < x ||
                 bottom() + gapPx < o.y || o.bottom() + gapPx < y);
    }

    static DirtyRectI boundingUnion(const DirtyRectI &a, const DirtyRectI &b) {
        if (a.empty()) return b;
        if (b.empty()) return a;
        const int x0 = std::min(a.x, b.x);
        const int y0 = std::min(a.y, b.y);
        const int x1 = std::max(a.right(), b.right());
        const int y1 = std::max(a.bottom(), b.bottom());
        return DirtyRectI{x0, y0, x1 - x0, y1 - y0};
    }

    DirtyRectI clampTo(int maxW, int maxH) const {
        if (empty() || maxW <= 0 || maxH <= 0) return DirtyRectI{};
        const int x0 = std::clamp(x, 0, maxW);
        const int y0 = std::clamp(y, 0, maxH);
        const int x1 = std::clamp(right(), 0, maxW);
        const int y1 = std::clamp(bottom(), 0, maxH);
        if (x1 <= x0 || y1 <= y0) return DirtyRectI{};
        return DirtyRectI{x0, y0, x1 - x0, y1 - y0};
    }
};

class DirtyRectSet {
public:
    static constexpr size_t kMaxRects = 12;

    DirtyRectSet() = default;
    DirtyRectSet(int boundW, int boundH) : mBoundW(std::max(0, boundW)), mBoundH(std::max(0, boundH)) {}

    void reset(int boundW, int boundH) {
        mBoundW = std::max(0, boundW);
        mBoundH = std::max(0, boundH);
        mFull = false;
        mRects.clear();
    }

    void markFull() {
        mFull = true;
        mRects.clear();
        if (mBoundW > 0 && mBoundH > 0) {
            mRects.push_back(DirtyRectI{0, 0, mBoundW, mBoundH});
        }
    }

    bool isFull() const { return mFull; }
    bool empty() const { return !mFull && mRects.empty(); }
    int boundW() const { return mBoundW; }
    int boundH() const { return mBoundH; }
    const std::vector<DirtyRectI> &rects() const { return mRects; }

    int64_t totalArea() const {
        if (mFull) return static_cast<int64_t>(mBoundW) * static_cast<int64_t>(mBoundH);
        int64_t sum = 0;
        for (const auto &r : mRects) sum += r.area();
        return sum;
    }

    int areaPercent() const {
        const int64_t fullArea = static_cast<int64_t>(mBoundW) * static_cast<int64_t>(mBoundH);
        if (fullArea <= 0) return empty() ? 0 : 100;
        if (mFull) return 100;
        return static_cast<int>(std::clamp<int64_t>((totalArea() * 100LL + fullArea - 1) / fullArea, 0, 100));
    }

    void addRect(DirtyRectI r) {
        if (mFull) return;
        r = r.clampTo(mBoundW, mBoundH);
        if (r.empty()) return;
        if (r.x == 0 && r.y == 0 && r.w == mBoundW && r.h == mBoundH) {
            markFull();
            return;
        }

        // Coalesce with any existing rect that intersects or is within gapPx (keeps set pairwise disjoint).
        bool mergedAny = true;
        while (mergedAny) {
            mergedAny = false;
            for (size_t i = 0; i < mRects.size(); ) {
                if (r.intersectsOrNear(mRects[i], 4)) {
                    r = DirtyRectI::boundingUnion(r, mRects[i]);
                    mRects.erase(mRects.begin() + static_cast<ptrdiff_t>(i));
                    mergedAny = true;
                } else {
                    ++i;
                }
            }
        }
        mRects.push_back(r);

        // Bound rectangle count by merging the pair with minimum wasted expansion area.
        while (mRects.size() > kMaxRects) {
            size_t bestI = 0;
            size_t bestJ = 1;
            int64_t bestWaste = INT64_MAX;
            for (size_t i = 0; i < mRects.size(); ++i) {
                for (size_t j = i + 1; j < mRects.size(); ++j) {
                    const DirtyRectI u = DirtyRectI::boundingUnion(mRects[i], mRects[j]);
                    const int64_t waste = u.area() - (mRects[i].area() + mRects[j].area());
                    if (waste < bestWaste) {
                        bestWaste = waste;
                        bestI = i;
                        bestJ = j;
                    }
                }
            }
            DirtyRectI merged = DirtyRectI::boundingUnion(mRects[bestI], mRects[bestJ]);
            mRects.erase(mRects.begin() + static_cast<ptrdiff_t>(bestJ));
            mRects.erase(mRects.begin() + static_cast<ptrdiff_t>(bestI));
            bool subMerged = true;
            while (subMerged) {
                subMerged = false;
                for (size_t i = 0; i < mRects.size(); ) {
                    if (merged.intersectsOrNear(mRects[i], 0)) {
                        merged = DirtyRectI::boundingUnion(merged, mRects[i]);
                        mRects.erase(mRects.begin() + static_cast<ptrdiff_t>(i));
                        subMerged = true;
                    } else {
                        ++i;
                    }
                }
            }
            mRects.push_back(merged);
        }

        const int64_t fullArea = static_cast<int64_t>(mBoundW) * static_cast<int64_t>(mBoundH);
        if (fullArea > 0 && totalArea() * 100LL > fullArea * 65LL) {
            markFull();
        }
    }

    void unionWith(const DirtyRectSet &other) {
        if (mFull) return;
        if (other.mFull) {
            markFull();
            return;
        }
        for (const auto &r : other.mRects) {
            addRect(r);
            if (mFull) return;
        }
    }

private:
    int mBoundW = 0;
    int mBoundH = 0;
    bool mFull = false;
    std::vector<DirtyRectI> mRects;
};

class DamageHistoryRing {
public:
    static constexpr size_t kHistoryLen = 4;

    uint64_t currentGen() const { return mCurGen; }

    uint64_t pushFrameDamage(const DirtyRectSet &d) {
        ++mCurGen;
        Entry &e = mRing[mCurGen % kHistoryLen];
        e.gen = mCurGen;
        e.damage = d;
        return mCurGen;
    }

    DirtyRectSet damageSince(uint64_t bufferPaintedGen, int boundW, int boundH) const {
        DirtyRectSet out(boundW, boundH);
        if (bufferPaintedGen == 0 || bufferPaintedGen > mCurGen ||
            (mCurGen - bufferPaintedGen) > kHistoryLen) {
            out.markFull();
            return out;
        }
        if (bufferPaintedGen == mCurGen) {
            return out;
        }
        for (uint64_t g = bufferPaintedGen + 1; g <= mCurGen; ++g) {
            const Entry &e = mRing[g % kHistoryLen];
            if (e.gen != g) {
                out.markFull();
                return out;
            }
            out.unionWith(e.damage);
            if (out.isFull()) return out;
        }
        return out;
    }

    void invalidateAll() {
        mCurGen = 0;
        for (auto &e : mRing) {
            e.gen = 0;
            e.damage.reset(0, 0);
        }
    }

private:
    struct Entry {
        uint64_t gen = 0;
        DirtyRectSet damage;
    };
    Entry mRing[kHistoryLen]{};
    uint64_t mCurGen = 0;
};

class SceneDirtyTracker {
public:
    struct SceneParams {
        const DomNode *root = nullptr;
        const DomNode *slideOverlayRoot = nullptr;
        float slideOverlayOffsetY = 0.0f;
        int bufW = 0;
        int bufH = 0;
        int logicalW = 0;
        int logicalH = 0;
        int offsetY = 0;
        bool stripMode = false;
        bool flip180 = false;
        bool hasModal = false;
        std::string modalSig;
        std::string hudSig;
        bool hostVfbActive = false;
        uint32_t hostVfbYOffset = 0;
        uint32_t hostVfbPanCount = 0;
        bool touchDiagOverlay = false;
        uint64_t videoUnderlaySeq = 0;
        uint64_t imageCacheEpoch = 0;
        uint64_t fontEpoch = 0;
    };

    void invalidateAll() {
        mValid = false;
        mPrevNodes.clear();
        mPrevParams = PrevGlobalState{};
    }

    DirtyRectSet computeNextDamage(const SceneParams &p) {
        DirtyRectSet damage(p.bufW, p.bufH);

        const bool slideVisible =
            (p.slideOverlayRoot != nullptr && p.slideOverlayOffsetY > -static_cast<float>(p.logicalH) + 0.5f);
        PrevGlobalState curState;
        curState.rootPtr = p.root;
        curState.slideOverlayRootPtr = p.slideOverlayRoot;
        curState.slideOverlayOffsetY = slideVisible ? p.slideOverlayOffsetY : -99999.0f;
        curState.bufW = p.bufW;
        curState.bufH = p.bufH;
        curState.logicalW = p.logicalW;
        curState.logicalH = p.logicalH;
        curState.offsetY = p.offsetY;
        curState.stripMode = p.stripMode;
        curState.flip180 = p.flip180;
        curState.hasModal = p.hasModal;
        curState.modalSig = p.modalSig;
        curState.hudSig = p.hudSig;
        curState.hostVfbActive = p.hostVfbActive;
        curState.hostVfbYOffset = p.hostVfbYOffset;
        curState.hostVfbPanCount = p.hostVfbPanCount;
        curState.touchDiagOverlay = p.touchDiagOverlay;
        curState.videoUnderlaySeq = p.videoUnderlaySeq;
        curState.fontEpoch = p.fontEpoch;

        const bool globalChanged = !mValid || (curState != mPrevParams) || slideVisible || p.hasModal ||
                                   p.hostVfbActive || p.videoUnderlaySeq != 0 || p.touchDiagOverlay;

        std::unordered_map<int, NodeSnapshot> currNodes;
        if (!p.hasModal && !slideVisible && p.root) {
            currNodes.reserve(std::max<size_t>(64, mPrevNodes.size()));
            int paintOrder = 0;
            Affine2D identity{};
            LogicalClip rootClip{0.0f, 0.0f,
                                 static_cast<float>(p.logicalW),
                                 static_cast<float>(p.logicalH)};
            collectNodeSnapshots(p.root, identity, rootClip, p, paintOrder, currNodes);
        }

        if (globalChanged) {
            mValid = true;
            mPrevParams = std::move(curState);
            mPrevNodes = std::move(currNodes);
            damage.markFull();
            return damage;
        }

        // Removed or changed nodes
        for (const auto &kv : mPrevNodes) {
            auto it = currNodes.find(kv.first);
            if (it == currNodes.end()) {
                damage.addRect(kv.second.physRect);
            } else if (it->second.physRect != kv.second.physRect ||
                       it->second.paintHash != kv.second.paintHash ||
                       it->second.paintOrder != kv.second.paintOrder) {
                damage.addRect(kv.second.physRect);
                damage.addRect(it->second.physRect);
            }
            if (damage.isFull()) break;
        }

        // Added nodes
        if (!damage.isFull()) {
            for (const auto &kv : currNodes) {
                if (mPrevNodes.find(kv.first) == mPrevNodes.end()) {
                    damage.addRect(kv.second.physRect);
                    if (damage.isFull()) break;
                }
            }
        }

        mPrevParams = std::move(curState);
        mPrevNodes = std::move(currNodes);
        return damage;
    }

private:
    struct NodeSnapshot {
        DirtyRectI physRect;
        uint64_t paintHash = 0;
        int paintOrder = 0;
    };

    struct LogicalClip {
        float x0 = 0.0f, y0 = 0.0f, x1 = 0.0f, y1 = 0.0f;
        bool empty() const { return x1 <= x0 || y1 <= y0; }
        LogicalClip intersect(const LogicalClip &o) const {
            return LogicalClip{std::max(x0, o.x0), std::max(y0, o.y0),
                               std::min(x1, o.x1), std::min(y1, o.y1)};
        }
    };

    struct Affine2D {
        // Maps (x, y) -> (a*x + c*y + tx, b*x + d*y + ty)
        float a = 1.0f, b = 0.0f, c = 0.0f, d = 1.0f, tx = 0.0f, ty = 0.0f;

        Affine2D multiply(const Affine2D &o) const {
            Affine2D r;
            r.a = a * o.a + c * o.b;
            r.b = b * o.a + d * o.b;
            r.c = a * o.c + c * o.d;
            r.d = b * o.c + d * o.d;
            r.tx = a * o.tx + c * o.ty + tx;
            r.ty = b * o.tx + d * o.ty + ty;
            return r;
        }
        static Affine2D translate(float dx, float dy) {
            return Affine2D{1.0f, 0.0f, 0.0f, 1.0f, dx, dy};
        }
        static Affine2D scale(float sx, float sy) {
            return Affine2D{sx, 0.0f, 0.0f, sy, 0.0f, 0.0f};
        }
        static Affine2D rotate(float rad) {
            const float cs = std::cos(rad);
            const float sn = std::sin(rad);
            return Affine2D{cs, sn, -sn, cs, 0.0f, 0.0f};
        }
        void apply(float x, float y, float &ox, float &oy) const {
            ox = a * x + c * y + tx;
            oy = b * x + d * y + ty;
        }
    };

    struct Hash64 {
        uint64_t h = 14695981039346656037ULL;
        void addBytes(const void *p, size_t n) {
            const auto *b = static_cast<const uint8_t *>(p);
            for (size_t i = 0; i < n; ++i) {
                h ^= b[i];
                h *= 1099511628211ULL;
            }
        }
        template <typename T>
        void addVal(const T &v) { addBytes(&v, sizeof(T)); }
        void addStr(const std::string &s) {
            const uint32_t len = static_cast<uint32_t>(s.size());
            addVal(len);
            if (!s.empty()) addBytes(s.data(), s.size());
        }
    };

    struct PrevGlobalState {
        const DomNode *rootPtr = nullptr;
        const DomNode *slideOverlayRootPtr = nullptr;
        float slideOverlayOffsetY = -99999.0f;
        int bufW = 0;
        int bufH = 0;
        int logicalW = 0;
        int logicalH = 0;
        int offsetY = 0;
        bool stripMode = false;
        bool flip180 = false;
        bool hasModal = false;
        std::string modalSig;
        std::string hudSig;
        bool hostVfbActive = false;
        uint32_t hostVfbYOffset = 0;
        uint32_t hostVfbPanCount = 0;
        bool touchDiagOverlay = false;
        uint64_t videoUnderlaySeq = 0;
        uint64_t fontEpoch = 0;

        bool operator!=(const PrevGlobalState &o) const {
            return rootPtr != o.rootPtr ||
                   slideOverlayRootPtr != o.slideOverlayRootPtr ||
                   std::fabs(slideOverlayOffsetY - o.slideOverlayOffsetY) > 0.05f ||
                   bufW != o.bufW || bufH != o.bufH ||
                   logicalW != o.logicalW || logicalH != o.logicalH ||
                   offsetY != o.offsetY || stripMode != o.stripMode || flip180 != o.flip180 ||
                   hasModal != o.hasModal || modalSig != o.modalSig || hudSig != o.hudSig ||
                   hostVfbActive != o.hostVfbActive || hostVfbYOffset != o.hostVfbYOffset ||
                   hostVfbPanCount != o.hostVfbPanCount || touchDiagOverlay != o.touchDiagOverlay ||
                   videoUnderlaySeq != o.videoUnderlaySeq || fontEpoch != o.fontEpoch;
        }
    };

    static void hashAttr(Hash64 &h, const DomNode *n, const char *key) {
        auto it = n->attrs.find(key);
        if (it != n->attrs.end()) {
            h.addStr(key);
            h.addStr(it->second);
        }
    }

    static void hashSubtreeRichText(Hash64 &h, const DomNode *n) {
        if (!n || n->style.displayNone || n->tag == "#comment") return;
        h.addStr(n->tag);
        h.addStr(n->text);
        h.addVal(n->style.color);
        h.addVal(n->style.fontSize);
        h.addVal(n->style.fontWeight);
        h.addVal(n->style.fontItalic);
        h.addVal(n->style.textDecoration);
        hashAttr(h, n, "src");
        hashAttr(h, n, "value");
        hashAttr(h, n, "width");
        hashAttr(h, n, "height");
        for (const DomNode *ch : n->children) {
            hashSubtreeRichText(h, ch);
        }
    }

    static uint64_t computePaintHash(const DomNode *n, uint64_t imageCacheEpoch) {
        Hash64 h;
        const ComputedStyle &st = n->style;
        h.addStr(n->tag);
        h.addVal(st.opacity);
        h.addVal(n->activeBlend);
        h.addVal(st.visibilityHidden);
        h.addVal(st.backgroundColor);
        h.addStr(st.backgroundImage);
        h.addVal(st.bgGradient.active);
        if (st.bgGradient.active) {
            h.addVal(st.bgGradient.angleDeg);
            const uint32_t ns = static_cast<uint32_t>(st.bgGradient.stops.size());
            h.addVal(ns);
            for (const auto &gs : st.bgGradient.stops) {
                h.addVal(gs.offset);
                h.addVal(gs.color);
            }
        }
        h.addVal(st.borderTopWidth);
        h.addVal(st.borderRightWidth);
        h.addVal(st.borderBottomWidth);
        h.addVal(st.borderLeftWidth);
        h.addVal(st.borderColor);
        h.addVal(st.borderRadius);
        h.addVal(st.borderRadiusTL);
        h.addVal(st.borderRadiusTR);
        h.addVal(st.borderRadiusBR);
        h.addVal(st.borderRadiusBL);
        h.addVal(st.hasPerCornerRadius);
        h.addVal(n->resolvedColor());
        h.addVal(st.fontSize);
        h.addVal(st.fontWeight);
        h.addVal(st.fontItalic);
        h.addVal(st.textAlign);
        h.addVal(st.textDecoration);
        h.addVal(st.maxLines);
        h.addVal(st.lineHeight);
        h.addVal(st.letterSpacing);
        h.addVal(st.textOverflowEllipsis);
        h.addVal(st.scaleX);
        h.addVal(st.scaleY);
        h.addVal(st.rotateDeg);
        h.addVal(n->layout.w);
        h.addVal(n->layout.h);
        if (n->isScrollable()) {
            h.addVal(std::round(n->scrollX));
            h.addVal(std::round(n->scrollY));
            h.addVal(n->layout.contentW);
            h.addVal(n->layout.contentH);
            hashAttr(h, n, "show-scrollbar");
            hashAttr(h, n, "showScrollbar");
        }
        if (st.hasActiveStyle && n->activeBlend > 0.005f) {
            h.addVal(st.hasActiveOpacity);
            h.addVal(st.activeOpacity);
            h.addVal(st.hasActiveBgColor);
            h.addVal(st.activeBgColor);
            h.addVal(st.hasActiveBorderColor);
            h.addVal(st.activeBorderColor);
            h.addVal(st.hasActiveColor);
            h.addVal(st.activeColor);
            h.addStr(st.activeBgImage);
            h.addVal(st.hasActiveScale);
            h.addVal(st.activeScaleX);
            h.addVal(st.activeScaleY);
        }
        const bool usesImage = isImageTag(n->tag) || !st.backgroundImage.empty() ||
                               (st.hasActiveStyle && n->activeBlend >= 0.5f && !st.activeBgImage.empty());
        if (usesImage) {
            h.addVal(imageCacheEpoch);
            h.addVal(n->inlineImgHash);
            h.addVal(n->imageFrameIndex);
            hashAttr(h, n, "src");
            hashAttr(h, n, "resize");
            hashAttr(h, n, "mode");
            h.addVal(st.objectFit);
        }
        if (n->tag == "canvas") {
            h.addVal(n->canvasGen);
            h.addVal(reinterpret_cast<uintptr_t>(n->canvasSurface));
            h.addVal(n->externalGlRingId);
            h.addVal(n->externalGlSlot);
        } else if (n->tag == "#text" || n->tag == "text") {
            h.addStr(n->collectText());
        } else if (n->tag == "input" || n->tag == "textarea") {
            hashAttr(h, n, "value");
            hashAttr(h, n, "placeholder");
        } else if (n->tag == "seekbar") {
            hashAttr(h, n, "value");
            hashAttr(h, n, "min");
            hashAttr(h, n, "max");
            hashAttr(h, n, "active-color");
            hashAttr(h, n, "background-color");
        } else if (n->tag == "qrcode") {
            hashAttr(h, n, "qrcodeText");
            hashAttr(h, n, "value");
            hashAttr(h, n, "text");
            hashAttr(h, n, "content");
            hashAttr(h, n, "size");
        } else if (n->tag == "richtext") {
            h.addVal(imageCacheEpoch);
            hashSubtreeRichText(h, n);
        }
        return h.h;
    }

    static void transformBoxBounds(const Affine2D &m, float x0, float y0, float x1, float y1,
                                   float &outMinX, float &outMinY, float &outMaxX, float &outMaxY) {
        const float xs[4] = {x0, x1, x1, x0};
        const float ys[4] = {y0, y0, y1, y1};
        outMinX = 1e9f; outMinY = 1e9f; outMaxX = -1e9f; outMaxY = -1e9f;
        for (int i = 0; i < 4; ++i) {
            float px = 0.0f, py = 0.0f;
            m.apply(xs[i], ys[i], px, py);
            outMinX = std::min(outMinX, px);
            outMinY = std::min(outMinY, py);
            outMaxX = std::max(outMaxX, px);
            outMaxY = std::max(outMaxY, py);
        }
    }

    static DirtyRectI logicalToPhysicalRect(float lx0, float ly0, float lx1, float ly1,
                                            const SceneParams &p) {
        if (lx1 <= lx0 || ly1 <= ly0) return DirtyRectI{};
        const float yOff = p.stripMode ? static_cast<float>(p.offsetY) : 0.0f;
        int px0 = static_cast<int>(std::floor(lx0)) - 2;
        int py0 = static_cast<int>(std::floor(ly0 + yOff)) - 2;
        int px1 = static_cast<int>(std::ceil(lx1)) + 2;
        int py1 = static_cast<int>(std::ceil(ly1 + yOff)) + 2;
        if (p.flip180) {
            const int nx0 = p.bufW - px1;
            const int nx1 = p.bufW - px0;
            const int ny0 = p.bufH - py1;
            const int ny1 = p.bufH - py0;
            px0 = nx0; px1 = nx1; py0 = ny0; py1 = ny1;
        }
        return DirtyRectI{px0, py0, px1 - px0, py1 - py0}.clampTo(p.bufW, p.bufH);
    }

    void collectNodeSnapshots(const DomNode *node,
                              const Affine2D &parentXf,
                              const LogicalClip &parentClip,
                              const SceneParams &p,
                              int &paintOrder,
                              std::unordered_map<int, NodeSnapshot> &out) {
        if (!node || node->style.displayNone || node->tag == "#comment") return;
        const ComputedStyle &st = node->style;
        const float actT = (st.hasActiveStyle && node->activeBlend > 0.005f) ? node->activeBlend : 0.0f;
        const float nodeOpacity = (actT > 0.0f && st.hasActiveOpacity)
                                      ? (st.opacity + (st.activeOpacity - st.opacity) * actT)
                                      : st.opacity;
        if (nodeOpacity <= 0.002f) return;

        const bool selfViewportFixed = isViewportFixedNode(node);
        Affine2D baseXf = selfViewportFixed ? Affine2D{} : parentXf;
        LogicalClip activeClip = selfViewportFixed
                                     ? LogicalClip{0.0f, 0.0f, static_cast<float>(p.logicalW), static_cast<float>(p.logicalH)}
                                     : parentClip;

        const LayoutBox &box = node->layout;
        Affine2D localXf = baseXf.multiply(Affine2D::translate(std::round(box.x), std::round(box.y)));
        const float effScaleX = st.scaleX * ((actT > 0.0f && st.hasActiveScale)
                                                 ? (1.0f + (st.activeScaleX - 1.0f) * actT)
                                                 : 1.0f);
        const float effScaleY = st.scaleY * ((actT > 0.0f && st.hasActiveScale)
                                                 ? (1.0f + (st.activeScaleY - 1.0f) * actT)
                                                 : 1.0f);
        if (styleHas2DTransform(st, effScaleX, effScaleY)) {
            float pivX = 0.0f, pivY = 0.0f;
            resolveTransformOrigin(st, box.w, box.h,
                                   static_cast<float>(p.logicalW), static_cast<float>(p.logicalH),
                                   pivX, pivY);
            localXf = localXf.multiply(Affine2D::translate(pivX, pivY));
            if (std::fabs(st.rotateDeg) > 0.1f) {
                localXf = localXf.multiply(Affine2D::rotate(st.rotateDeg * kOfDegToRad));
            }
            if (std::fabs(effScaleX - 1.0f) > 0.001f || std::fabs(effScaleY - 1.0f) > 0.001f) {
                localXf = localXf.multiply(Affine2D::scale(effScaleX, effScaleY));
            }
            localXf = localXf.multiply(Affine2D::translate(-pivX, -pivY));
        }

        const bool zeroBox = (box.w <= 0.1f || box.h <= 0.1f);
        if (!zeroBox) {
            const float pad = std::max({st.borderTopWidth, st.borderRightWidth,
                                        st.borderBottomWidth, st.borderLeftWidth, 1.0f}) +
                              ((node->tag == "#text" || node->tag == "text" || node->tag == "richtext") ? 3.0f : 1.0f);
            float mnX = 0.0f, mnY = 0.0f, mxX = 0.0f, mxY = 0.0f;
            transformBoxBounds(localXf, -pad, -pad, box.w + pad, box.h + pad, mnX, mnY, mxX, mxY);
            const LogicalClip clippedSelf = activeClip.intersect(LogicalClip{mnX, mnY, mxX, mxY});
            if (!clippedSelf.empty() && !st.visibilityHidden) {
                DirtyRectI phys = logicalToPhysicalRect(clippedSelf.x0, clippedSelf.y0,
                                                        clippedSelf.x1, clippedSelf.y1, p);
                if (!phys.empty()) {
                    const uint64_t ph = computePaintHash(node, p.imageCacheEpoch);
                    out[node->id] = NodeSnapshot{phys, ph, ++paintOrder};
                }
            }
        }

        if (node->tag == "text" || node->tag == "richtext") {
            return;
        }
        if (zeroBox && (node->children.empty() ||
                        (((st.overflowHidden && st.overflowExplicit) || node->isScrollable()) &&
                         !node->hasFixedDescendant))) {
            return;
        }

        const bool doClip = node->isScrollable() ||
                            (!zeroBox && !node->children.empty() &&
                             (st.borderRadius > 0.5f || st.hasPerCornerRadius ||
                              (st.overflowHidden && node->hasOverflowingChild)));
        LogicalClip childClip = activeClip;
        if (doClip) {
            float cx0 = 0.0f, cy0 = 0.0f, cx1 = 0.0f, cy1 = 0.0f;
            transformBoxBounds(localXf, 0.0f, 0.0f, std::max(0.0f, box.w), std::max(0.0f, box.h),
                               cx0, cy0, cx1, cy1);
            childClip = activeClip.intersect(LogicalClip{cx0, cy0, cx1, cy1});
        }

        Affine2D childXf = node->isScrollable()
                               ? localXf.multiply(Affine2D::translate(std::round(-node->scrollX), std::round(-node->scrollY)))
                               : localXf;

        bool hasNonZeroZ = false;
        for (const DomNode *ch : node->children) {
            if (ch && ch->style.zIndex != 0) {
                hasNonZeroZ = true;
                break;
            }
        }
        if (hasNonZeroZ) {
            std::vector<const DomNode *> ordered(node->children.begin(), node->children.end());
            std::stable_sort(ordered.begin(), ordered.end(), [](const DomNode *a, const DomNode *b) {
                return (a ? a->style.zIndex : 0) < (b ? b->style.zIndex : 0);
            });
            for (const DomNode *ch : ordered) {
                if (!ch || (ch->tag == "#text" && node->children.size() > 1 && const_cast<DomNode *>(ch)->isWhitespaceOnlyText())) {
                    continue;
                }
                collectNodeSnapshots(ch, childXf, childClip, p, paintOrder, out);
            }
        } else {
            for (const DomNode *ch : node->children) {
                if (!ch || (ch->tag == "#text" && node->children.size() > 1 && const_cast<DomNode *>(ch)->isWhitespaceOnlyText())) {
                    continue;
                }
                collectNodeSnapshots(ch, childXf, childClip, p, paintOrder, out);
            }
        }
    }

    bool mValid = false;
    PrevGlobalState mPrevParams;
    std::unordered_map<int, NodeSnapshot> mPrevNodes;
};

// --- Shared KMS partial rotation & span copy helpers (all 4 rotations x 3 bpp) ---

inline uint16_t dirtyArgb8888ToRgb565(uint32_t px) {
    uint32_t r5 = (px >> 19) & 0x1Fu;
    uint32_t g6 = (px >> 10) & 0x3Fu;
    uint32_t b5 = (px >> 3) & 0x1Fu;
    return static_cast<uint16_t>((r5 << 11) | (g6 << 5) | b5);
}

inline void dirtyWritePixel24(uint8_t *p, uint32_t argb) {
    p[0] = static_cast<uint8_t>(argb & 0xFFu);
    p[1] = static_cast<uint8_t>((argb >> 8) & 0xFFu);
    p[2] = static_cast<uint8_t>((argb >> 16) & 0xFFu);
}

inline DirtyRectSet rotateArgb32DirtyRegionToStage(const uint8_t *srcBase,
                                                   int srcW,
                                                   int srcH,
                                                   int srcStride,
                                                   uint8_t *stageBuf,
                                                   uint32_t dstPitch,
                                                   int dstW,
                                                   int dstH,
                                                   int dstBpp,
                                                   int panelRotation,
                                                   const DirtyRectSet &canvasDamage) {
    DirtyRectSet out(dstW, dstH);
    if (!srcBase || !stageBuf || dstPitch == 0 || srcW <= 0 || srcH <= 0 || dstW <= 0 || dstH <= 0) {
        return out;
    }
    if (dstBpp != 16 && dstBpp != 24 && dstBpp != 32) {
        return out;
    }
    const uint32_t bytesPerPx = static_cast<uint32_t>(dstBpp / 8);
    dstW = std::min(dstW, static_cast<int>(dstPitch / bytesPerPx));
    if (dstW <= 0) return out;
    out.reset(dstW, dstH);

    const int rot = ((panelRotation % 360) + 360) % 360;
    const bool isTransposed = (rot == 90 || rot == 270);
    const int copyW = isTransposed ? std::min(srcW, dstH) : std::min(srcW, dstW);
    const int copyH = isTransposed ? std::min(srcH, dstW) : std::min(srcH, dstH);
    const int srcYBase = (isTransposed && srcH > dstW) ? (srcH - dstW) / 2 : 0;
    if (copyW <= 0 || copyH <= 0) return out;

    const std::vector<DirtyRectI> fullVec = {DirtyRectI{0, 0, srcW, srcH}};
    const std::vector<DirtyRectI> &srcRects = canvasDamage.isFull() ? fullVec : canvasDamage.rects();
    if (canvasDamage.isFull()) {
        out.markFull();
    }

    constexpr int kTile = 16;

    for (const auto &raw : srcRects) {
        DirtyRectI sr = DirtyRectI{raw.x, raw.y - srcYBase, raw.w, raw.h}.clampTo(copyW, copyH);
        if (sr.empty()) continue;
        const int sxStart = sr.x;
        const int sxLimit = sr.right();
        const int syStart = sr.y;
        const int syLimit = sr.bottom();

        if (!canvasDamage.isFull()) {
            if (rot == 270) {
                out.addRect(DirtyRectI{syStart, copyW - sxLimit, syLimit - syStart, sxLimit - sxStart});
            } else if (rot == 90) {
                out.addRect(DirtyRectI{copyH - syLimit, sxStart, syLimit - syStart, sxLimit - sxStart});
            } else if (rot == 180) {
                out.addRect(DirtyRectI{copyW - sxLimit, copyH - syLimit, sxLimit - sxStart, syLimit - syStart});
            } else {
                out.addRect(DirtyRectI{sxStart, syStart, sxLimit - sxStart, syLimit - syStart});
            }
        }

        if (dstBpp == 16) {
            const uint32_t dstStride16 = dstPitch >> 1;
            uint16_t *stage16 = reinterpret_cast<uint16_t *>(stageBuf);
            if (rot == 270) {
                for (int sy0 = syStart; sy0 < syLimit; sy0 += kTile) {
                    const int syEnd = std::min(sy0 + kTile, syLimit);
                    for (int sx0 = sxStart; sx0 < sxLimit; sx0 += kTile) {
                        const int sxEnd = std::min(sx0 + kTile, sxLimit);
                        for (int sy = sy0; sy < syEnd; ++sy) {
                            const uint32_t *__restrict srcRow =
                                reinterpret_cast<const uint32_t *>(srcBase + (srcYBase + sy) * srcStride);
                            uint16_t *__restrict dstCol = stage16 + sy;
                            uint32_t dstOffset = static_cast<uint32_t>(copyW - 1 - sx0) * dstStride16;
                            for (int sx = sx0; sx < sxEnd; ++sx) {
                                dstCol[dstOffset] = dirtyArgb8888ToRgb565(srcRow[sx]);
                                dstOffset -= dstStride16;
                            }
                        }
                    }
                }
            } else if (rot == 90) {
                for (int sy0 = syStart; sy0 < syLimit; sy0 += kTile) {
                    const int syEnd = std::min(sy0 + kTile, syLimit);
                    for (int sx0 = sxStart; sx0 < sxLimit; sx0 += kTile) {
                        const int sxEnd = std::min(sx0 + kTile, sxLimit);
                        for (int sy = sy0; sy < syEnd; ++sy) {
                            const uint32_t *__restrict srcRow =
                                reinterpret_cast<const uint32_t *>(srcBase + (srcYBase + sy) * srcStride);
                            uint16_t *__restrict dstCol = stage16 + (copyH - 1 - sy);
                            uint32_t dstOffset = static_cast<uint32_t>(sx0) * dstStride16;
                            for (int sx = sx0; sx < sxEnd; ++sx) {
                                dstCol[dstOffset] = dirtyArgb8888ToRgb565(srcRow[sx]);
                                dstOffset += dstStride16;
                            }
                        }
                    }
                }
            } else if (rot == 180) {
                for (int sy = syStart; sy < syLimit; ++sy) {
                    const uint32_t *__restrict srcRow = reinterpret_cast<const uint32_t *>(srcBase + sy * srcStride);
                    uint16_t *__restrict dstRow = stage16 + static_cast<uint32_t>(copyH - 1 - sy) * dstStride16;
                    for (int sx = sxStart; sx < sxLimit; ++sx) {
                        dstRow[copyW - 1 - sx] = dirtyArgb8888ToRgb565(srcRow[sx]);
                    }
                }
            } else {
                for (int sy = syStart; sy < syLimit; ++sy) {
                    const uint32_t *__restrict srcRow = reinterpret_cast<const uint32_t *>(srcBase + sy * srcStride);
                    uint16_t *__restrict dstRow = stage16 + static_cast<uint32_t>(sy) * dstStride16;
                    for (int sx = sxStart; sx < sxLimit; ++sx) {
                        dstRow[sx] = dirtyArgb8888ToRgb565(srcRow[sx]);
                    }
                }
            }
        } else if (dstBpp == 24) {
            if (rot == 270) {
                for (int sy = syStart; sy < syLimit; ++sy) {
                    const uint32_t *__restrict srcRow =
                        reinterpret_cast<const uint32_t *>(srcBase + (srcYBase + sy) * srcStride);
                    for (int sx = sxStart; sx < sxLimit; ++sx) {
                        const size_t off = static_cast<size_t>(copyW - 1 - sx) * dstPitch + static_cast<size_t>(sy) * 3;
                        dirtyWritePixel24(stageBuf + off, srcRow[sx]);
                    }
                }
            } else if (rot == 90) {
                for (int sy = syStart; sy < syLimit; ++sy) {
                    const uint32_t *__restrict srcRow =
                        reinterpret_cast<const uint32_t *>(srcBase + (srcYBase + sy) * srcStride);
                    for (int sx = sxStart; sx < sxLimit; ++sx) {
                        const size_t off = static_cast<size_t>(sx) * dstPitch + static_cast<size_t>(copyH - 1 - sy) * 3;
                        dirtyWritePixel24(stageBuf + off, srcRow[sx]);
                    }
                }
            } else if (rot == 180) {
                for (int sy = syStart; sy < syLimit; ++sy) {
                    const uint32_t *__restrict srcRow = reinterpret_cast<const uint32_t *>(srcBase + sy * srcStride);
                    uint8_t *dstRow = stageBuf + static_cast<size_t>(copyH - 1 - sy) * dstPitch;
                    for (int sx = sxStart; sx < sxLimit; ++sx) {
                        dirtyWritePixel24(dstRow + static_cast<size_t>(copyW - 1 - sx) * 3, srcRow[sx]);
                    }
                }
            } else {
                for (int sy = syStart; sy < syLimit; ++sy) {
                    const uint32_t *__restrict srcRow = reinterpret_cast<const uint32_t *>(srcBase + sy * srcStride);
                    uint8_t *dstRow = stageBuf + static_cast<size_t>(sy) * dstPitch;
                    for (int sx = sxStart; sx < sxLimit; ++sx) {
                        dirtyWritePixel24(dstRow + static_cast<size_t>(sx) * 3, srcRow[sx]);
                    }
                }
            }
        } else {
            const uint32_t dstStride32 = dstPitch >> 2;
            uint32_t *stage32 = reinterpret_cast<uint32_t *>(stageBuf);
            if (rot == 270) {
                for (int sy0 = syStart; sy0 < syLimit; sy0 += kTile) {
                    const int syEnd = std::min(sy0 + kTile, syLimit);
                    for (int sx0 = sxStart; sx0 < sxLimit; sx0 += kTile) {
                        const int sxEnd = std::min(sx0 + kTile, sxLimit);
                        for (int sy = sy0; sy < syEnd; ++sy) {
                            const uint32_t *__restrict srcRow =
                                reinterpret_cast<const uint32_t *>(srcBase + (srcYBase + sy) * srcStride);
                            uint32_t *__restrict dstCol = stage32 + sy;
                            uint32_t dstOffset = static_cast<uint32_t>(copyW - 1 - sx0) * dstStride32;
                            for (int sx = sx0; sx < sxEnd; ++sx) {
                                dstCol[dstOffset] = srcRow[sx];
                                dstOffset -= dstStride32;
                            }
                        }
                    }
                }
            } else if (rot == 90) {
                for (int sy0 = syStart; sy0 < syLimit; sy0 += kTile) {
                    const int syEnd = std::min(sy0 + kTile, syLimit);
                    for (int sx0 = sxStart; sx0 < sxLimit; sx0 += kTile) {
                        const int sxEnd = std::min(sx0 + kTile, sxLimit);
                        for (int sy = sy0; sy < syEnd; ++sy) {
                            const uint32_t *__restrict srcRow =
                                reinterpret_cast<const uint32_t *>(srcBase + (srcYBase + sy) * srcStride);
                            uint32_t *__restrict dstCol = stage32 + (copyH - 1 - sy);
                            uint32_t dstOffset = static_cast<uint32_t>(sx0) * dstStride32;
                            for (int sx = sx0; sx < sxEnd; ++sx) {
                                dstCol[dstOffset] = srcRow[sx];
                                dstOffset += dstStride32;
                            }
                        }
                    }
                }
            } else if (rot == 180) {
                for (int sy = syStart; sy < syLimit; ++sy) {
                    const uint32_t *__restrict srcRow = reinterpret_cast<const uint32_t *>(srcBase + sy * srcStride);
                    uint32_t *__restrict dstRow = stage32 + static_cast<uint32_t>(copyH - 1 - sy) * dstStride32;
                    for (int sx = sxStart; sx < sxLimit; ++sx) {
                        dstRow[copyW - 1 - sx] = srcRow[sx];
                    }
                }
            } else {
                const size_t spanBytes = static_cast<size_t>(sxLimit - sxStart) * 4ULL;
                const size_t xByteOff = static_cast<size_t>(sxStart) * 4ULL;
                for (int sy = syStart; sy < syLimit; ++sy) {
                    std::memcpy(stageBuf + static_cast<size_t>(sy) * dstPitch + xByteOff,
                                srcBase + static_cast<size_t>(sy) * static_cast<size_t>(srcStride) + xByteOff,
                                spanBytes);
                }
            }
        }
    }

    return out;
}

inline void copyStageRegionToTarget(uint8_t *dst,
                                    const uint8_t *stageBuf,
                                    uint32_t dstPitch,
                                    int dstW,
                                    int dstH,
                                    int dstBpp,
                                    const DirtyRectSet &targetCopyDamage) {
    if (!dst || !stageBuf || dstPitch == 0 || dstW <= 0 || dstH <= 0 || targetCopyDamage.empty()) {
        return;
    }
    if (dstBpp != 16 && dstBpp != 24 && dstBpp != 32) return;
    const uint32_t bytesPerPx = static_cast<uint32_t>(dstBpp / 8);
    dstW = std::min(dstW, static_cast<int>(dstPitch / bytesPerPx));
    if (dstW <= 0) return;

    if (targetCopyDamage.isFull()) {
        std::memcpy(dst, stageBuf, static_cast<size_t>(dstPitch) * static_cast<size_t>(dstH));
        return;
    }
    for (const auto &raw : targetCopyDamage.rects()) {
        DirtyRectI r = raw.clampTo(dstW, dstH);
        if (r.empty()) continue;
        if (r.x == 0 && r.w == dstW) {
            const size_t off = static_cast<size_t>(r.y) * static_cast<size_t>(dstPitch);
            std::memcpy(dst + off, stageBuf + off,
                        static_cast<size_t>(r.h) * static_cast<size_t>(dstPitch));
        } else {
            const size_t rowBytes = static_cast<size_t>(r.w) * bytesPerPx;
            const size_t xOff = static_cast<size_t>(r.x) * bytesPerPx;
            for (int y = r.y; y < r.bottom(); ++y) {
                const size_t off = static_cast<size_t>(y) * static_cast<size_t>(dstPitch) + xOff;
                std::memcpy(dst + off, stageBuf + off, rowBytes);
            }
        }
    }
}

} // namespace openfalcon
