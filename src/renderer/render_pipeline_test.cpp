// SPDX-License-Identifier: MIT
#include "openfalcon/dirty_region.h"
#include "openfalcon/display_list.h"
#include "openfalcon/dom_style_fastpath.h"
#include "openfalcon/subengine_ipc.h"
#include "openfalcon/text_breaker.h"

#define STB_RECT_PACK_IMPLEMENTATION
#include "../../third_party/stb/stb_rect_pack.h"

#include <cairo/cairo.h>
#include <cassert>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <dirent.h>
#include <memory>
#include <sys/mman.h>
#include <sys/socket.h>
#include <unistd.h>
#include <vector>

using namespace openfalcon;

static void testStbRectPackAtlas() {
    constexpr int kAtlas = 1024;
    std::vector<stbrp_node> nodes(kAtlas);
    stbrp_context ctx{};
    stbrp_init_target(&ctx, kAtlas, kAtlas, nodes.data(), kAtlas);

    constexpr int kCount = 150;
    constexpr int kEntryW = 180 + 2; // +1px gutter each side
    constexpr int kEntryH = 30 + 2;
    std::vector<stbrp_rect> rects(kCount);
    for (int i = 0; i < kCount; ++i) {
        rects[i] = stbrp_rect{i, kEntryW, kEntryH, 0, 0, 0};
    }
    int allPacked = stbrp_pack_rects(&ctx, rects.data(), kCount);
    assert(allPacked == 1);

    for (int i = 0; i < kCount; ++i) {
        assert(rects[i].was_packed == 1);
        assert(rects[i].x >= 0 && rects[i].y >= 0);
        assert(rects[i].x + rects[i].w <= kAtlas);
        assert(rects[i].y + rects[i].h <= kAtlas);
    }

    // Verify zero pairwise overlap (including the 1px anti-bleed gutter).
    for (int i = 0; i < kCount; ++i) {
        for (int j = i + 1; j < kCount; ++j) {
            const bool disjoint =
                (rects[i].x + rects[i].w <= rects[j].x) ||
                (rects[j].x + rects[j].w <= rects[i].x) ||
                (rects[i].y + rects[i].h <= rects[j].y) ||
                (rects[j].y + rects[j].h <= rects[i].y);
            assert(disjoint);
        }
    }

    // Verify overflow returns was_packed == 0 cleanly.
    stbrp_rect huge{999, 900, 900, 0, 0, 0};
    int ok = stbrp_pack_rects(&ctx, &huge, 1);
    assert(ok == 0);
    assert(huge.was_packed == 0);
    printf("[PASS] stb_rect_pack skyline atlas (150 rects, zero overlap, overflow check)\n");
}

static void assertPairwiseDisjoint(const DirtyRectSet &s) {
    const auto &rs = s.rects();
    for (size_t i = 0; i < rs.size(); ++i) {
        assert(!rs[i].empty());
        assert(rs[i].x >= 0 && rs[i].y >= 0);
        assert(rs[i].right() <= s.boundW() && rs[i].bottom() <= s.boundH());
        for (size_t j = i + 1; j < rs.size(); ++j) {
            assert(!rs[i].intersectsOrNear(rs[j], 0));
        }
    }
}

static void testDirtyRectSetAndHistory() {
    DirtyRectSet set(800, 480);
    assert(set.empty());

    // Overlapping and adjacent rects coalesce into a disjoint set.
    set.addRect(DirtyRectI{10, 10, 50, 20});
    set.addRect(DirtyRectI{55, 10, 40, 20}); // overlaps
    set.addRect(DirtyRectI{97, 10, 30, 20}); // within gapPx=4
    assert(!set.isFull());
    assert(set.rects().size() == 1);
    assert(set.rects()[0] == (DirtyRectI{10, 10, 117, 20}));
    assertPairwiseDisjoint(set);

    // >12 rects coalesce down to <= kMaxRects and remain pairwise disjoint.
    set.reset(800, 480);
    for (int i = 0; i < 20; ++i) {
        int col = i % 5;
        int row = i / 5;
        set.addRect(DirtyRectI{col * 120 + 10, row * 80 + 10, 20, 20});
    }
    assert(!set.isFull());
    assert(set.rects().size() <= DirtyRectSet::kMaxRects);
    assertPairwiseDisjoint(set);

    // >65% area collapses to full.
    set.reset(800, 480);
    set.addRect(DirtyRectI{0, 0, 800, 320}); // 66.7%
    assert(set.isFull());
    assert(set.rects().size() == 1);
    assert(set.rects()[0] == (DirtyRectI{0, 0, 800, 480}));

    // DamageHistoryRing age rules.
    DamageHistoryRing ring;
    DirtyRectSet d1(800, 480); d1.addRect(DirtyRectI{10, 10, 20, 20});
    DirtyRectSet d2(800, 480); d2.addRect(DirtyRectI{200, 20, 20, 20});
    DirtyRectSet d3(800, 480); d3.addRect(DirtyRectI{300, 30, 20, 20});
    DirtyRectSet d4(800, 480); d4.addRect(DirtyRectI{400, 40, 20, 20});
    DirtyRectSet d5(800, 480); d5.addRect(DirtyRectI{500, 50, 20, 20});
    DirtyRectSet d6(800, 480); d6.addRect(DirtyRectI{600, 60, 20, 20});

    assert(ring.damageSince(0, 800, 480).isFull());
    uint64_t g1 = ring.pushFrameDamage(d1);
    assert(ring.damageSince(0, 800, 480).isFull());
    assert(ring.damageSince(g1, 800, 480).empty());

    uint64_t g2 = ring.pushFrameDamage(d2);
    DirtyRectSet age1 = ring.damageSince(g1, 800, 480);
    assert(!age1.isFull() && age1.rects().size() == 1 && age1.rects()[0] == (DirtyRectI{200, 20, 20, 20}));

    uint64_t g3 = ring.pushFrameDamage(d3);
    (void)g3;
    DirtyRectSet age2 = ring.damageSince(g1, 800, 480);
    assert(!age2.isFull() && age2.rects().size() == 2);
    assertPairwiseDisjoint(age2);

    (void)ring.pushFrameDamage(d4);
    (void)ring.pushFrameDamage(d5);
    (void)ring.pushFrameDamage(d6);
    assert(ring.damageSince(g1, 800, 480).isFull()); // age = 5 > 4
    assert(!ring.damageSince(g2, 800, 480).isFull()); // age = 4 == kHistoryLen
    printf("[PASS] DirtyRectSet coalescing/disjoint & 4-frame DamageHistoryRing\n");
}

static void fillPatternArgb32(std::vector<uint8_t> &buf, int w, int h, int stride) {
    for (int y = 0; y < h; ++y) {
        auto *row = reinterpret_cast<uint32_t *>(buf.data() + static_cast<size_t>(y) * stride);
        for (int x = 0; x < w; ++x) {
            uint32_t r = static_cast<uint32_t>((x * 3 + y * 5) & 0xFF);
            uint32_t g = static_cast<uint32_t>((x * 7 + y * 2) & 0xFF);
            uint32_t b = static_cast<uint32_t>((x * 11 + y * 13) & 0xFF);
            row[x] = 0xFF000000u | (r << 16) | (g << 8) | b;
        }
    }
}

static void paintPatchArgb32(std::vector<uint8_t> &buf, int stride, DirtyRectI r, uint32_t color) {
    for (int y = r.y; y < r.bottom(); ++y) {
        auto *row = reinterpret_cast<uint32_t *>(buf.data() + static_cast<size_t>(y) * stride);
        for (int x = r.x; x < r.right(); ++x) {
            row[x] = color;
        }
    }
}

static void runKmsRotationCase(int srcW, int srcH, int rot, int bpp) {
    const bool transposed = (rot == 90 || rot == 270);
    const int dstW = transposed ? srcH : srcW;
    const int dstH = transposed ? srcW : srcH;
    const uint32_t bytesPerPx = static_cast<uint32_t>(bpp / 8);
    // Deliberately pad dstPitch slightly to verify stride handling.
    const uint32_t dstPitch = ((static_cast<uint32_t>(dstW) * bytesPerPx) + 15u) & ~15u;
    const size_t dstBytes = static_cast<size_t>(dstPitch) * static_cast<size_t>(dstH);
    const int srcStride = srcW * 4;

    std::vector<uint8_t> src(static_cast<size_t>(srcStride) * static_cast<size_t>(srcH), 0);
    fillPatternArgb32(src, srcW, srcH, srcStride);

    std::vector<uint8_t> stage(dstBytes, 0);
    std::vector<uint8_t> fb[2] = {std::vector<uint8_t>(dstBytes, 0x55), std::vector<uint8_t>(dstBytes, 0x33)};
    uint64_t fbGen[2] = {0, 0};
    DamageHistoryRing ring;

    std::vector<uint8_t> refStage(dstBytes, 0);

    // Frame 0: full initial blit
    DirtyRectSet fullSrc(srcW, srcH);
    fullSrc.markFull();
    DirtyRectSet s0 = rotateArgb32DirtyRegionToStage(src.data(), srcW, srcH, srcStride,
                                                     stage.data(), dstPitch, dstW, dstH, bpp, rot, fullSrc);
    ring.pushFrameDamage(s0);
    copyStageRegionToTarget(fb[0].data(), stage.data(), dstPitch, dstW, dstH, bpp,
                            ring.damageSince(fbGen[0], dstW, dstH));
    fbGen[0] = ring.currentGen();

    // Reference full blit
    rotateArgb32DirtyRegionToStage(src.data(), srcW, srcH, srcStride,
                                   refStage.data(), dstPitch, dstW, dstH, bpp, rot, fullSrc);
    assert(std::memcmp(fb[0].data(), refStage.data(), dstBytes) == 0);

    // 8 incremental frames alternating between fb[0] and fb[1]
    DirtyRectI prevPatch{};
    for (int f = 1; f <= 8; ++f) {
        const int backIdx = f & 1;
        DirtyRectSet canvasDmg(srcW, srcH);

        // Erase previous patch and draw a moving danmaku patch
        if (!prevPatch.empty()) {
            paintPatchArgb32(src, srcStride, prevPatch, 0xFF000000u);
            canvasDmg.addRect(prevPatch);
        }
        DirtyRectI patch{std::min(srcW - 40, 20 + f * 55), std::min(srcH - 28, 12 + (f % 4) * 30), 37, 25};
        const uint32_t col = 0xFF000000u | (static_cast<uint32_t>((f * 53) & 0xFF) << 16) |
                             (static_cast<uint32_t>((f * 97) & 0xFF) << 8) |
                             static_cast<uint32_t>((f * 151) & 0xFF);
        paintPatchArgb32(src, srcStride, patch, col);
        canvasDmg.addRect(patch);
        prevPatch = patch;

        DirtyRectSet stageDmg = rotateArgb32DirtyRegionToStage(
            src.data(), srcW, srcH, srcStride,
            stage.data(), dstPitch, dstW, dstH, bpp, rot, canvasDmg);
        if (!stageDmg.empty()) {
            ring.pushFrameDamage(stageDmg);
        }
        DirtyRectSet copyDmg = ring.damageSince(fbGen[backIdx], dstW, dstH);
        copyStageRegionToTarget(fb[backIdx].data(), stage.data(), dstPitch, dstW, dstH, bpp, copyDmg);
        fbGen[backIdx] = ring.currentGen();

        // Compute fresh full-screen reference and require exact byte identity.
        std::fill(refStage.begin(), refStage.end(), 0);
        rotateArgb32DirtyRegionToStage(src.data(), srcW, srcH, srcStride,
                                       refStage.data(), dstPitch, dstW, dstH, bpp, rot, fullSrc);
        if (std::memcmp(fb[backIdx].data(), refStage.data(), dstBytes) != 0) {
            fprintf(stderr, "[FAIL] KMS rotation mismatch %dx%d rot=%d bpp=%d frame=%d\n",
                    srcW, srcH, rot, bpp, f);
            std::exit(1);
        }
    }
}

static void testKmsPartialRotationAllCombos() {
    const int rots[] = {0, 90, 180, 270};
    const int bpps[] = {16, 24, 32};
    for (int rot : rots) {
        for (int bpp : bpps) {
            runKmsRotationCase(800, 254, rot, bpp);
            runKmsRotationCase(640, 172, rot, bpp);
        }
    }
    printf("[PASS] KMS partial rotation & ping-pong exact memcmp (4 rots x 3 bpp x 2 sizes x 8 frames)\n");
}

static void testSceneDirtyTracker() {
    cairo_surface_t *ms = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, 16, 16);
    cairo_t *cr = cairo_create(ms);

    auto makeNode = [](int id, const char *tag) {
        auto n = std::make_unique<DomNode>();
        n->id = id;
        n->tag = tag;
        return n;
    };

    auto root = makeNode(1, "div");
    root->style.width = {UnitType::Px, 800.0f};
    root->style.height = {UnitType::Px, 254.0f};
    root->style.backgroundColor = {0.0f, 0.0f, 0.0f, 1.0f};

    auto dm = makeNode(2, "div");
    dm->style.position = PositionType::Absolute;
    dm->style.left = {UnitType::Px, 500.0f};
    dm->style.top = {UnitType::Px, 40.0f};
    dm->style.width = {UnitType::Px, 120.0f};
    dm->style.height = {UnitType::Px, 28.0f};
    dm->style.backgroundColor = {1.0f, 0.2f, 0.2f, 1.0f};
    dm->parent = root.get();
    root->children.push_back(dm.get());

    computeFlexLayout(root.get(), 800.0f, 254.0f, cr);

    for (bool flip180 : {false, true}) {
        SceneDirtyTracker tracker;
        SceneDirtyTracker::SceneParams p;
        p.root = root.get();
        p.bufW = 800;
        p.bufH = 480;
        p.logicalW = 800;
        p.logicalH = 254;
        p.offsetY = 113;
        p.stripMode = true;
        p.flip180 = flip180;

        // Frame 1: full buffer
        dm->style.left = {UnitType::Px, 500.0f};
        dm->markLayoutDirty();
        computeFlexLayout(root.get(), 800.0f, 254.0f, cr);
        DirtyRectSet f1 = tracker.computeNextDamage(p);
        assert(f1.isFull());
        assert(f1.rects().size() == 1 && f1.rects()[0] == (DirtyRectI{0, 0, 800, 480}));

        // Frame 2: unchanged -> empty
        DirtyRectSet f2 = tracker.computeNextDamage(p);
        assert(f2.empty());

        // Frame 3: single danmaku moves x: 500 -> 480
        dm->style.left = {UnitType::Px, 480.0f};
        dm->markLayoutDirty();
        computeFlexLayout(root.get(), 800.0f, 254.0f, cr);
        DirtyRectSet f3 = tracker.computeNextDamage(p);
        assert(!f3.empty() && !f3.isFull());
        assert(f3.areaPercent() < 15);
        assertPairwiseDisjoint(f3);

        // Verify expected physical coordinates (both old [500,620] and new [480,600] covered)
        const int expectX0 = flip180 ? (800 - 620) : 480;
        const int expectX1 = flip180 ? (800 - 480) : 620;
        const int expectY0 = flip180 ? (480 - (113 + 68)) : (113 + 40);
        const int expectY1 = flip180 ? (480 - (113 + 40)) : (113 + 68);
        bool coversExpected = false;
        for (const auto &r : f3.rects()) {
            if (r.x <= expectX0 && r.right() >= expectX1 && r.y <= expectY0 && r.bottom() >= expectY1) {
                coversExpected = true;
            }
        }
        assert(coversExpected);

        // Flip180 change forces full damage
        p.flip180 = !flip180;
        DirtyRectSet f4 = tracker.computeNextDamage(p);
        assert(f4.isFull());

        // Modal state change forces full damage
        p.hasModal = true;
        p.modalSig = "IME:1";
        DirtyRectSet f5 = tracker.computeNextDamage(p);
        assert(f5.isFull());
    }

    cairo_destroy(cr);
    cairo_surface_destroy(ms);
    printf("[PASS] SceneDirtyTracker (stripMode, flip180=false/true, <15%% partial dmg, invalidations)\n");
}

static void testDomAnimationFastPath() {
    cairo_surface_t *ms = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, 16, 16);
    cairo_t *cr = cairo_create(ms);

    auto root = std::make_unique<DomNode>();
    root->id = 1;
    root->tag = "div";
    root->style.width = {UnitType::Px, 800.0f};
    root->style.height = {UnitType::Px, 254.0f};
    root->style.overflowHidden = true;
    root->style.overflowExplicit = true;

    auto absChild = std::make_unique<DomNode>();
    absChild->id = 2;
    absChild->tag = "div";
    absChild->style.position = PositionType::Absolute;
    absChild->style.left = {UnitType::Px, 700.0f};
    absChild->style.top = {UnitType::Px, 20.0f};
    absChild->style.width = {UnitType::Px, 80.0f};
    absChild->style.height = {UnitType::Px, 30.0f};
    absChild->parent = root.get();
    root->children.push_back(absChild.get());

    auto txChild = std::make_unique<DomNode>();
    txChild->id = 3;
    txChild->tag = "div";
    txChild->style.position = PositionType::Absolute;
    txChild->style.left = {UnitType::Px, 100.0f};
    txChild->style.top = {UnitType::Px, 80.0f};
    txChild->style.width = {UnitType::Px, 60.0f};
    txChild->style.height = {UnitType::Px, 24.0f};
    txChild->parent = root.get();
    root->children.push_back(txChild.get());

    computeFlexLayout(root.get(), 800.0f, 254.0f, cr);
    assert(!root->hasOverflowingChild);
    const bool prevAbsIntr = absChild->intrinsicDirty;
    const bool prevTxIntr = txChild->intrinsicDirty;
    const bool prevRootIntr = root->intrinsicDirty;

    // 10 fast-path steps of `left` moving absChild past parent's right edge (700 + 10*10 + 80 = 880 > 800)
    for (int i = 1; i <= 10; ++i) {
        ComputedStyle next = absChild->style;
        next.left = {UnitType::Px, 700.0f + i * 10.0f};
        bool ok = tryApplyAnimatedStyleFastPath(absChild.get(), next, 800.0f, 254.0f);
        assert(ok);
        assert(absChild->intrinsicDirty == prevAbsIntr && !absChild->subtreeLayoutDirty);
        assert(root->intrinsicDirty == prevRootIntr && !root->subtreeLayoutDirty);
        assert(absChild->hasAnimatedPosition);
    }
    assert(root->hasOverflowingChild); // must flip true when crossing parent right edge!
    const float fastAbsX = absChild->layout.x;
    const float fastAbsY = absChild->layout.y;

    // 10 fast-path steps of `translateX`
    for (int i = 1; i <= 10; ++i) {
        ComputedStyle next = txChild->style;
        next.translateX = {UnitType::Px, -static_cast<float>(i * 7)};
        bool ok = tryApplyAnimatedStyleFastPath(txChild.get(), next, 800.0f, 254.0f);
        assert(ok);
        assert(txChild->intrinsicDirty == prevTxIntr && !txChild->subtreeLayoutDirty);
        assert(root->intrinsicDirty == prevRootIntr && !root->subtreeLayoutDirty);
        assert(txChild->hasAnimatedPosition);
    }
    const float fastTxX = txChild->layout.x;
    const float fastTxY = txChild->layout.y;

    // Compare against fresh full layout
    absChild->markLayoutDirty();
    txChild->markLayoutDirty();
    computeFlexLayout(root.get(), 800.0f, 254.0f, cr);
    assert(std::fabs(absChild->layout.x - fastAbsX) < 1e-3f);
    assert(std::fabs(absChild->layout.y - fastAbsY) < 1e-3f);
    assert(std::fabs(txChild->layout.x - fastTxX) < 1e-3f);
    assert(std::fabs(txChild->layout.y - fastTxY) < 1e-3f);

    // Changing width must reject fast-path and fall back to full layout
    ComputedStyle widen = absChild->style;
    widen.width = {UnitType::Px, 120.0f};
    assert(!tryApplyAnimatedStyleFastPath(absChild.get(), widen, 800.0f, 254.0f));

    // Changing left from auto -> px must reject fast-path
    absChild->style.left = {UnitType::Auto, 0.0f};
    ComputedStyle fromAuto = absChild->style;
    fromAuto.left = {UnitType::Px, 20.0f};
    assert(!tryApplyAnimatedStyleFastPath(absChild.get(), fromAuto, 800.0f, 254.0f));

    cairo_destroy(cr);
    cairo_surface_destroy(ms);
    printf("[PASS] DOM animation fast-path (abs left/translateX, overflow flag, fallback guards)\n");
}

static int countOpenFds() {
    DIR *d = ::opendir("/proc/self/fd");
    if (!d) return -1;
    int count = 0;
    while (struct dirent *ent = ::readdir(d)) {
        if (ent->d_name[0] >= '0' && ent->d_name[0] <= '9') {
            ++count;
        }
    }
    ::closedir(d);
    return count;
}

static int makeMemFdWithByte(const char *name, uint8_t b) {
    int fd = ::memfd_create(name, MFD_CLOEXEC);
    assert(fd >= 0);
    ssize_t w = ::write(fd, &b, 1);
    assert(w == 1);
    (void)::lseek(fd, 0, SEEK_SET);
    return fd;
}

static void testSubEngineIpcScmRightsAndFenceCleanup() {
    const int baseFds = countOpenFds();
    assert(baseFds > 0);

    int sv[2] = {-1, -1};
    assert(::socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, sv) == 0);

    // 1. Roundtrip 4 memfds via DmaBufSetup
    int sendFds[4] = {
        makeMemFdWithByte("of-test-0", 0xA1),
        makeMemFdWithByte("of-test-1", 0xB2),
        makeMemFdWithByte("of-test-2", 0xC3),
        makeMemFdWithByte("of-test-3", 0xD4),
    };
    OfSubEngineMsg tx{};
    tx.type = static_cast<uint32_t>(OfSubMsgType::DmaBufSetup);
    tx.param0 = (960u << 16) | 266u;
    tx.param1 = kOfDrmFormatArgb8888;
    tx.reserved = 7u;
    std::snprintf(tx.text, sizeof(tx.text), "3840,3840,3840,3840");
    assert(sendOfSubEnginePacketWithFds(sv[0], tx, sendFds, 4));
    for (int fd : sendFds) ::close(fd);

    OfSubEngineMsg rx{};
    int recvFds[kOfSubMaxAncillaryFds] = {-1, -1, -1, -1};
    size_t recvCount = 0;
    ssize_t rn = recvOfSubEnginePacketWithFds(sv[1], rx, recvFds, kOfSubMaxAncillaryFds, recvCount);
    assert(rn == static_cast<ssize_t>(sizeof(OfSubEngineMsg)));
    assert(rx.type == static_cast<uint32_t>(OfSubMsgType::DmaBufSetup));
    assert(rx.param0 == ((960u << 16) | 266u));
    assert(rx.reserved == 7u);
    assert(recvCount == 4);
    const uint8_t expected[4] = {0xA1, 0xB2, 0xC3, 0xD4};
    for (size_t i = 0; i < 4; ++i) {
        uint8_t val = 0;
        assert(::lseek(recvFds[i], 0, SEEK_SET) == 0);
        assert(::read(recvFds[i], &val, 1) == 1);
        assert(val == expected[i]);
        ::close(recvFds[i]);
    }

    // 2. Zero-fd coexistence
    OfSubEngineMsg ping{};
    ping.type = static_cast<uint32_t>(OfSubMsgType::DmaBufAck);
    ping.param0 = 7u;
    ping.param1 = 1u;
    assert(sendOfSubEnginePacketWithFds(sv[1], ping, nullptr, 0));
    OfSubEngineMsg pong{};
    recvCount = 99;
    rn = recvOfSubEnginePacketWithFds(sv[0], pong, recvFds, kOfSubMaxAncillaryFds, recvCount);
    assert(rn == static_cast<ssize_t>(sizeof(OfSubEngineMsg)));
    assert(pong.type == static_cast<uint32_t>(OfSubMsgType::DmaBufAck));
    assert(recvCount == 0);

    // 3. Excess fds beyond maxFds must be closed automatically (no leak)
    int excessFds[3] = {
        makeMemFdWithByte("of-ex-0", 1),
        makeMemFdWithByte("of-ex-1", 2),
        makeMemFdWithByte("of-ex-2", 3),
    };
    assert(sendOfSubEnginePacketWithFds(sv[0], tx, excessFds, 3));
    for (int fd : excessFds) ::close(fd);
    int onlyOne = -1;
    rn = recvOfSubEnginePacketWithFds(sv[1], rx, &onlyOne, 1, recvCount);
    assert(rn == static_cast<ssize_t>(sizeof(OfSubEngineMsg)));
    assert(recvCount == 1 && onlyOne >= 0);
    ::close(onlyOne);

    ::close(sv[0]);
    ::close(sv[1]);

    // 4. DomNode fence fd ownership & cleanup on reset / destruction
    {
        auto n = std::make_unique<DomNode>();
        n->externalGlRingId = 42;
        n->externalGlFenceFd = makeMemFdWithByte("of-fence-1", 0x55);
        n->resetExternalGlFrame();
        assert(n->externalGlRingId == 0);
        assert(n->externalGlFenceFd == -1);
        n->externalGlFenceFd = makeMemFdWithByte("of-fence-2", 0x66);
    }

    const int finalFds = countOpenFds();
    assert(finalFds == baseFds);
    printf("[PASS] SubEngine SCM_RIGHTS FD transport, excess-FD close & DomNode fence cleanup (fds=%d)\n", finalFds);
}

void testDisplayListRecordingAndCtmParity() {
    auto makeBox = [](int id, const char *tag, float x, float y, float w, float h) {
        auto n = std::make_unique<DomNode>();
        n->id = id;
        n->tag = tag;
        n->layout.x = x;
        n->layout.y = y;
        n->layout.w = w;
        n->layout.h = h;
        n->visualMinX = 0.0f;
        n->visualMinY = 0.0f;
        n->visualMaxX = w;
        n->visualMaxY = h;
        return n;
    };

    // 1. z-index lifted child inside an intermediate z-index:0 wrapper preserves exact Cairo CTM offset
    {
        auto root = makeBox(1, "div", 0, 0, 400, 200);
        auto wrap = makeBox(2, "div", 50, 20, 200, 100);
        wrap->style.zIndex = 0;
        wrap->minSubtreeZ = -1;
        wrap->maxSubtreeZ = 10;
        root->minSubtreeZ = -1;
        root->maxSubtreeZ = 10;

        auto low = makeBox(3, "div", 10, 15, 20, 20);
        low->style.zIndex = -1;
        low->style.backgroundColor = ColorRGBA{1, 0, 0, 1};
        auto normal = makeBox(4, "div", 5, 5, 30, 30);
        normal->style.backgroundColor = ColorRGBA{0, 1, 0, 1};
        auto high = makeBox(5, "div", 30, 40, 25, 25);
        high->style.zIndex = 10;
        high->style.backgroundColor = ColorRGBA{0, 0, 1, 1};

        low->parent = wrap.get();
        normal->parent = wrap.get();
        high->parent = wrap.get();
        wrap->children = {low.get(), normal.get(), high.get()};
        wrap->parent = root.get();
        root->children = {wrap.get()};

        DisplayList dl;
        DisplayListRecordParams rp{};
        rp.logicalW = 400;
        rp.logicalH = 200;
        rp.rootClipX1 = 400;
        rp.rootClipY1 = 200;
        rp.hasRootClip = true;
        recordDomDisplayList(root.get(), rp, dl);

        // Verify paint order: low (-1) -> normal (0) -> high (10)
        std::vector<int> rectOrder;
        float curX = 0.0f, curY = 0.0f;
        std::vector<std::pair<float, float>> ctmStack;
        for (const auto &c : dl.commands) {
            if (c.kind == DisplayCmdKind::PushTransform) {
                ctmStack.emplace_back(curX, curY);
                curX += c.lx;
                curY += c.ly;
            } else if (c.kind == DisplayCmdKind::PopTransform) {
                curX = ctmStack.back().first;
                curY = ctmStack.back().second;
                ctmStack.pop_back();
            } else if (c.kind == DisplayCmdKind::SolidRoundedRect && c.node) {
                rectOrder.push_back(c.node->id);
                // Cairo CTM + local origin MUST match world coordinate (c.x, c.y)!
                assert(std::fabs((curX + c.lx) - c.x) < 0.01f);
                assert(std::fabs((curY + c.ly) - c.y) < 0.01f);
            }
        }
        assert(rectOrder.size() == 3);
        assert(rectOrder[0] == 3 && rectOrder[1] == 4 && rectOrder[2] == 5);
    }

    // 2. position: fixed escapes overflow: hidden parent clip
    {
        auto root = makeBox(10, "div", 0, 0, 400, 200);
        root->style.overflowHidden = true;
        root->hasOverflowingChild = true;
        root->hasFixedDescendant = true;
        auto fixed = makeBox(11, "div", 300, 150, 40, 40);
        fixed->style.position = PositionType::Fixed;
        fixed->style.backgroundColor = ColorRGBA{1, 1, 0, 1};
        fixed->parent = root.get();
        root->children = {fixed.get()};

        DisplayList dl;
        DisplayListRecordParams rp{};
        rp.logicalW = 400;
        rp.logicalH = 200;
        recordDomDisplayList(root.get(), rp, dl);
        bool sawPushFixed = false, sawPopFixed = false, sawFixedRect = false;
        for (const auto &c : dl.commands) {
            if (c.kind == DisplayCmdKind::PushFixedViewport) sawPushFixed = true;
            if (c.kind == DisplayCmdKind::PopFixedViewport) sawPopFixed = true;
            if (c.kind == DisplayCmdKind::SolidRoundedRect && c.node == fixed.get()) sawFixedRect = true;
        }
        assert(sawPushFixed && sawPopFixed && sawFixedRect);
    }

    // 3. <seekbar> decomposes into 3 SolidRoundedRects (track, active fill, thumb)
    {
        auto sb = makeBox(20, "seekbar", 0, 0, 200, 20);
        sb->attrs["min"] = "0";
        sb->attrs["max"] = "100";
        sb->attrs["value"] = "50";
        DisplayList dl;
        DisplayListRecordParams rp{};
        rp.logicalW = 200;
        rp.logicalH = 20;
        recordDomDisplayList(sb.get(), rp, dl);
        int rects = 0;
        for (const auto &c : dl.commands) {
            if (c.kind == DisplayCmdKind::SolidRoundedRect) ++rects;
        }
        assert(rects == 3);
    }

    // 4. <scroller> emits scrollbar thumb & rounded-corner clip elision skips clip when safe
    {
        auto sc = makeBox(30, "scroller", 0, 0, 100, 100);
        sc->layout.contentH = 300;
        sc->style.overflowHidden = true;
        DisplayList dl;
        DisplayListRecordParams rp{};
        rp.logicalW = 100;
        rp.logicalH = 100;
        recordDomDisplayList(sc.get(), rp, dl);
        bool sawBar = false, sawClip = false;
        for (const auto &c : dl.commands) {
            if (c.kind == DisplayCmdKind::PushClip) sawClip = true;
            if (c.kind == DisplayCmdKind::SolidRoundedRect) sawBar = true;
        }
        assert(sawClip && sawBar);

        auto card = makeBox(40, "div", 0, 0, 100, 60);
        card->style.borderRadius = 12.0f;
        auto inner = makeBox(41, "div", 20, 20, 60, 20);
        inner->style.backgroundColor = ColorRGBA{1, 1, 1, 1};
        inner->parent = card.get();
        card->children = {inner.get()};
        assert(!roundedContainerNeedsChildClip(card.get(), resolveNodeRadii4(card->style, 100, 60)));
    }

    // 5. visibility: hidden wrapper skips self background but still renders visible child
    {
        auto wrap = makeBox(50, "div", 0, 0, 100, 100);
        wrap->style.visibilityHidden = true;
        wrap->style.backgroundColor = ColorRGBA{1, 0, 0, 1};
        auto child = makeBox(51, "div", 10, 10, 30, 30);
        child->style.backgroundColor = ColorRGBA{0, 1, 0, 1};
        child->parent = wrap.get();
        wrap->children = {child.get()};
        DisplayList dl;
        DisplayListRecordParams rp{};
        rp.logicalW = 100;
        rp.logicalH = 100;
        recordDomDisplayList(wrap.get(), rp, dl);
        bool sawWrap = false, sawChild = false;
        for (const auto &c : dl.commands) {
            if (c.kind == DisplayCmdKind::SolidRoundedRect) {
                if (c.node == wrap.get()) sawWrap = true;
                if (c.node == child.get()) sawChild = true;
            }
        }
        assert(!sawWrap && sawChild);
    }

    printf("[PASS] DisplayList stacking/CTM parity, fixed viewport, seekbar, scroller & visibility\n");
}

void testUnibreakTextWrappingAndCache() {
    // 1. English word boundary wrapping (cr == nullptr heuristic: 16px => ASCII 8.96px)
    {
        WrappedTextResult r = wrapPlainText(
            nullptr, "alpha beta gamma delta", 95.0f, 16.0f, 400, false, 0, false);
        assert(r.totalLines >= 2);
        for (const auto &ln : r.lines) {
            // No mid-word truncation of whole words
            assert(ln.text.empty() || ln.text.find("alp") == std::string::npos ||
                   ln.text.find("alpha") != std::string::npos);
            assert(ln.text.empty() || ln.text.find("bet") == std::string::npos ||
                   ln.text.find("beta") != std::string::npos);
        }
    }

    // 2. CJK kinsoku leading-punctuation prohibition (，/。 must not start a line)
    {
        WrappedTextResult r = wrapPlainText(
            nullptr, "你好世界，欢迎使用。", 68.0f, 16.0f, 400, false, 0, false);
        assert(r.totalLines >= 2);
        for (size_t i = 1; i < r.lines.size(); ++i) {
            assert(r.lines[i].text.rfind("，", 0) != 0);
            assert(r.lines[i].text.rfind("。", 0) != 0);
        }
    }

    // 3. Oversized unbroken URL emergency codepoint split + zero infinite loop
    {
        WrappedTextResult r = wrapPlainText(
            nullptr, "https://example.com/very/long/unbroken/path", 70.0f, 16.0f, 400, false, 0, false);
        assert(r.totalLines >= 3);
    }

    // 4. maxLines truncation + ellipsis + font-cache epoch invalidation
    {
        WrappedTextResult r = wrapPlainText(
            nullptr, "line one\nline two\nline three", 200.0f, 16.0f, 400, false, 2, true);
        assert(r.totalLines == 2 && r.truncated);
        assert(r.lines.back().text.size() >= 3 &&
               r.lines.back().text.substr(r.lines.back().text.size() - 3) == "\xE2\x80\xA6");
        clearLayoutFontCaches();
        WrappedTextResult r2 = wrapPlainText(
            nullptr, "line one\nline two\nline three", 200.0f, 16.0f, 400, false, 2, true);
        assert(r2.totalLines == r.totalLines && r2.truncated == r.truncated &&
               r2.lines.back().text == r.lines.back().text);
    }

    printf("[PASS] libunibreak UAX #14 wrapping, CJK kinsoku, URL fallback, ellipsis & cache\n");
}

void testCssPropHashDispatchParity() {
    ComputedStyle st;
    applyStyleProp(st, "flex-direction", "row-reverse", 960.0f, 266.0f, 1.0f, 266.0f);
    assert(st.flexDirection == FlexDir::Row);
    applyStyleProp(st, "padding", "4px 8px 12px 16px", 960.0f, 266.0f, 1.0f, 266.0f);
    assert(st.paddingTop.value == 4.0f && st.paddingRight.value == 8.0f &&
           st.paddingBottom.value == 12.0f && st.paddingLeft.value == 16.0f);
    applyStyleProp(st, "margin", "10% 20vw", 960.0f, 266.0f, 1.0f, 266.0f);
    assert(st.marginTop.unit == UnitType::Percent && st.marginTop.value == 10.0f);
    assert(st.marginLeft.unit == UnitType::Vw && st.marginLeft.value == 20.0f);
    applyStyleProp(st, "width", "200rpx", 960.0f, 266.0f, 1.0f, 266.0f);
    assert(st.width.unit == UnitType::Rpx && st.width.value == 200.0f);
    applyStyleProp(st, "height", "50spx", 960.0f, 266.0f, 1.0f, 266.0f);
    assert(st.height.unit == UnitType::Spx &&
           std::fabs(st.height.value - (50.0f * (240.0f / 266.0f))) < 1e-3f);
    applyStyleProp(st, "border", "2px solid #ff0000", 960.0f, 266.0f, 1.0f, 266.0f);
    assert(st.borderLeftWidth == 2.0f && st.borderColor.r > 0.9f && st.borderColor.g < 0.1f);
    applyStyleProp(st, "flex", "1 0 32wx", 960.0f, 266.0f, 1.0f, 266.0f);
    assert(st.flexGrow == 1.0f && st.flexShrink == 0.0f &&
           st.flexBasis.unit == UnitType::Px && st.flexBasis.value == 32.0f);
    applyStyleProp(st, "opacity:active", "0.5", 960.0f, 266.0f, 1.0f, 266.0f);
    assert(st.hasActiveStyle && st.hasActiveOpacity && std::fabs(st.activeOpacity - 0.5f) < 1e-4f);
    applyStyleProp(st, "background-color:active", "#00ff00", 960.0f, 266.0f, 1.0f, 266.0f);
    assert(st.hasActiveBgColor && st.activeBgColor.g > 0.9f);
    applyStyleProp(st, "transform", "translateX(12px) scale(1.5, 0.5)", 960.0f, 266.0f, 1.0f, 266.0f);
    assert(st.translateX.value == 12.0f && std::fabs(st.scaleX - 1.5f) < 1e-4f &&
           std::fabs(st.scaleY - 0.5f) < 1e-4f);

    printf("[PASS] CSS FNV-1a dispatch parity (kebab/camel/:active/shorthands/units)\n");
}

void testCanvasDirtySubRectTracking() {
    DomNode n;
    n.canvasGen = 1;
    n.resetCanvasDirtyAfterUpload(1);
    assert(!n.canvasDirtyValid && !n.canvasDirtyFull &&
           n.canvasDirtyBaseGen == 1 && n.canvasDirtyTrackedGen == 1);

    // Pure <canvas> 2D 3-op batch keeps generation tracking contiguous -> sub-rect upload allowed
    n.bumpCanvasGenWithSubRect(-10, 20, 40, 60, 200, 100);
    n.bumpCanvasGenWithSubRect(30, 10, 250, 80, 200, 100);
    n.bumpCanvasGenWithSubRect(0, 0, 0, 0, 200, 100);
    assert(n.canvasGen == 4 && n.canUseCanvasSubRectUpload(1));
    assert(n.canvasDirtyValid && !n.canvasDirtyFull);
    assert(n.canvasDirtyX0 == 0 && n.canvasDirtyY0 == 10 &&
           n.canvasDirtyX1 == 200 && n.canvasDirtyY1 == 80);

    // Simulated <video> / SubEngine SHM / StockSidecar raw `++canvasGen` must force FULL upload
    n.resetCanvasDirtyAfterUpload(4);
    ++n.canvasGen; // frame 2 arrives without sub-rect tracking
    assert(n.canvasGen == 5 && !n.canUseCanvasSubRectUpload(4));

    // A tracked <canvas> op arriving after an untracked raw bump must also force full upload
    n.bumpCanvasGenWithSubRect(5, 5, 10, 10, 200, 100);
    assert(n.canvasGen == 6 && n.canvasDirtyFull && !n.canUseCanvasSubRectUpload(4));

    n.resetCanvasDirtyAfterUpload(6);
    assert(!n.canvasDirtyFull && !n.canvasDirtyValid &&
           n.canvasDirtyBaseGen == 6 && n.canvasDirtyTrackedGen == 6);

    // Full-dirty latch blocks subsequent sub-rect narrowing until upload resets it
    n.markCanvasFullDirty();
    n.bumpCanvasGenWithSubRect(5, 5, 10, 10, 200, 100);
    assert(n.canvasDirtyFull && !n.canUseCanvasSubRectUpload(6));

    printf("[PASS] DomNode canvas dirty sub-rect & raw-gen full-upload fail-safe\n");
}

int main() {
    testStbRectPackAtlas();
    testDirtyRectSetAndHistory();
    testKmsPartialRotationAllCombos();
    testSceneDirtyTracker();
    testDomAnimationFastPath();
    testSubEngineIpcScmRightsAndFenceCleanup();
    testDisplayListRecordingAndCtmParity();
    testUnibreakTextWrappingAndCache();
    testCssPropHashDispatchParity();
    testCanvasDirtySubRectTracking();
    printf("ALL render_pipeline_test PASSED\n");
    return 0;
}
