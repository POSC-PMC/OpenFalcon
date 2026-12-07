// SPDX-License-Identifier: MIT
#pragma once

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <string>
#include <vector>

namespace openfalcon {

// Dependency-free ISO/IEC 18004 QR Code encoder (Byte mode, ECC Level L, Versions 1..12, up to 367 bytes).
inline bool encodeQrCodeByteMode(const std::string &text, std::vector<uint8_t> &outModules, int &outSize) {
    outModules.clear();
    outSize = 0;
    if (text.empty() || text.size() > 367) return false;

    struct VerSpec {
        int ver;
        int totalCodewords;
        int ecPerBlock;
        int blocksG1;
        int dataPerBlockG1;
        int blocksG2;
        int dataPerBlockG2;
        int alignCount;
        int alignPos[4];
    };

    static const VerSpec kSpecs[12] = {
        {1,  26,  7,  1, 19,  0, 0,  0, {0, 0, 0, 0}},
        {2,  44,  10, 1, 34,  0, 0,  2, {6, 18, 0, 0}},
        {3,  70,  15, 1, 55,  0, 0,  2, {6, 22, 0, 0}},
        {4,  100, 20, 1, 80,  0, 0,  2, {6, 26, 0, 0}},
        {5,  134, 26, 1, 108, 0, 0,  2, {6, 30, 0, 0}},
        {6,  172, 18, 2, 68,  0, 0,  2, {6, 34, 0, 0}},
        {7,  196, 20, 2, 78,  0, 0,  3, {6, 22, 38, 0}},
        {8,  242, 24, 2, 97,  0, 0,  3, {6, 24, 42, 0}},
        {9,  292, 30, 2, 116, 0, 0,  3, {6, 26, 46, 0}},
        {10, 346, 18, 2, 68,  2, 69, 3, {6, 28, 50, 0}},
        {11, 404, 20, 4, 81,  0, 0,  3, {6, 30, 54, 0}},
        {12, 466, 24, 2, 92,  2, 93, 3, {6, 32, 58, 0}},
    };

    const VerSpec *sp = nullptr;
    for (const auto &cand : kSpecs) {
        int dataCw = cand.blocksG1 * cand.dataPerBlockG1 + cand.blocksG2 * cand.dataPerBlockG2;
        int hdrBits = 4 + (cand.ver <= 9 ? 8 : 16);
        int maxBytes = (dataCw * 8 - hdrBits) / 8;
        if (static_cast<int>(text.size()) <= maxBytes) {
            sp = &cand;
            break;
        }
    }
    if (!sp) return false;

    const int ver = sp->ver;
    const int N = 17 + 4 * ver;
    const int totalDataCw = sp->blocksG1 * sp->dataPerBlockG1 + sp->blocksG2 * sp->dataPerBlockG2;

    // 1. Pack Byte-mode bitstream into data codewords
    std::vector<uint8_t> bitBuf;
    bitBuf.reserve(totalDataCw * 8 + 16);
    auto appendBits = [&](uint32_t val, int count) {
        for (int i = count - 1; i >= 0; --i) {
            bitBuf.push_back(static_cast<uint8_t>((val >> i) & 1U));
        }
    };
    appendBits(0x4U, 4); // Byte mode indicator 0100
    appendBits(static_cast<uint32_t>(text.size()), ver <= 9 ? 8 : 16);
    for (unsigned char ch : text) {
        appendBits(ch, 8);
    }
    int remBits = totalDataCw * 8 - static_cast<int>(bitBuf.size());
    appendBits(0, std::min(4, std::max(0, remBits)));
    while (bitBuf.size() % 8 != 0) bitBuf.push_back(0);

    std::vector<uint8_t> dataCw(totalDataCw, 0);
    size_t usedCw = bitBuf.size() / 8;
    for (size_t i = 0; i < usedCw && i < dataCw.size(); ++i) {
        uint8_t b = 0;
        for (int j = 0; j < 8; ++j) b = static_cast<uint8_t>((b << 1) | bitBuf[i * 8 + j]);
        dataCw[i] = b;
    }
    for (size_t i = usedCw; i < dataCw.size(); ++i) {
        dataCw[i] = ((i - usedCw) % 2 == 0) ? 0xECU : 0x11U;
    }

    // 2. GF(256) (poly 0x11D) & Reed-Solomon error correction
    auto gfMul = [](uint8_t x, uint8_t y) -> uint8_t {
        uint8_t z = 0;
        for (int i = 7; i >= 0; --i) {
            z = static_cast<uint8_t>((z << 1) ^ ((z >> 7) * 0x1DU));
            z ^= static_cast<uint8_t>(((y >> i) & 1U) * x);
        }
        return z;
    };

    const int deg = sp->ecPerBlock;
    std::vector<uint8_t> rsDiv(deg, 0);
    rsDiv[deg - 1] = 1;
    uint8_t root = 1;
    for (int i = 0; i < deg; ++i) {
        for (int j = 0; j < deg; ++j) {
            rsDiv[j] = gfMul(rsDiv[j], root);
            if (j + 1 < deg) rsDiv[j] ^= rsDiv[j + 1];
        }
        root = gfMul(root, 0x02U);
    }

    int totalBlocks = sp->blocksG1 + sp->blocksG2;
    std::vector<std::vector<uint8_t>> blkData(totalBlocks);
    std::vector<std::vector<uint8_t>> blkEc(totalBlocks, std::vector<uint8_t>(deg, 0));
    size_t offset = 0;
    for (int b = 0; b < totalBlocks; ++b) {
        int dLen = (b < sp->blocksG1) ? sp->dataPerBlockG1 : sp->dataPerBlockG2;
        blkData[b].assign(dataCw.begin() + offset, dataCw.begin() + offset + dLen);
        offset += dLen;
        auto &rem = blkEc[b];
        for (uint8_t byte : blkData[b]) {
            uint8_t factor = byte ^ rem[0];
            rem.erase(rem.begin());
            rem.push_back(0);
            for (int j = 0; j < deg; ++j) {
                rem[j] ^= gfMul(rsDiv[j], factor);
            }
        }
    }

    std::vector<uint8_t> allCodewords;
    allCodewords.reserve(sp->totalCodewords);
    int maxDataLen = std::max(sp->dataPerBlockG1, sp->dataPerBlockG2);
    for (int i = 0; i < maxDataLen; ++i) {
        for (int b = 0; b < totalBlocks; ++b) {
            if (i < static_cast<int>(blkData[b].size())) {
                allCodewords.push_back(blkData[b][i]);
            }
        }
    }
    for (int i = 0; i < deg; ++i) {
        for (int b = 0; b < totalBlocks; ++b) {
            allCodewords.push_back(blkEc[b][i]);
        }
    }

    // 3. Draw function patterns
    std::vector<uint8_t> baseGrid(N * N, 0);
    std::vector<uint8_t> isFunc(N * N, 0);
    auto setFunc = [&](int c, int r, bool dark) {
        if (c < 0 || c >= N || r < 0 || r >= N) return;
        baseGrid[r * N + c] = dark ? 1 : 0;
        isFunc[r * N + c] = 1;
    };

    auto drawFinder = [&](int cx, int cy) {
        for (int dy = -4; dy <= 4; ++dy) {
            for (int dx = -4; dx <= 4; ++dx) {
                int dist = std::max(std::abs(dx), std::abs(dy));
                setFunc(cx + dx, cy + dy, dist != 2 && dist != 4);
            }
        }
    };
    drawFinder(3, 3);
    drawFinder(N - 4, 3);
    drawFinder(3, N - 4);

    for (int i = 0; i < N; ++i) {
        if (!isFunc[6 * N + i]) setFunc(i, 6, (i % 2) == 0);
        if (!isFunc[i * N + 6]) setFunc(6, i, (i % 2) == 0);
    }

    for (int i = 0; i < sp->alignCount; ++i) {
        for (int j = 0; j < sp->alignCount; ++j) {
            if ((i == 0 && j == 0) ||
                (i == 0 && j == sp->alignCount - 1) ||
                (i == sp->alignCount - 1 && j == 0)) {
                continue;
            }
            int cx = sp->alignPos[j];
            int cy = sp->alignPos[i];
            for (int dy = -2; dy <= 2; ++dy) {
                for (int dx = -2; dx <= 2; ++dx) {
                    setFunc(cx + dx, cy + dy, std::max(std::abs(dx), std::abs(dy)) != 1);
                }
            }
        }
    }

    // Reserve format info & dark module
    for (int i = 0; i <= 8; ++i) {
        if (i != 6) {
            if (!isFunc[8 * N + i]) setFunc(i, 8, false);
            if (!isFunc[i * N + 8]) setFunc(8, i, false);
        }
    }
    for (int i = 0; i < 8; ++i) {
        setFunc(N - 1 - i, 8, false);
        if (i < 7) setFunc(8, N - 1 - i, false);
    }
    setFunc(8, 4 * ver + 9, true); // Dark module

    if (ver >= 7) {
        int rem = ver;
        for (int i = 0; i < 12; ++i) rem = (rem << 1) ^ ((rem >> 11) * 0x1F25);
        int bits = (ver << 12) | rem;
        for (int i = 0; i < 18; ++i) {
            bool b = ((bits >> i) & 1) != 0;
            int a = N - 11 + (i % 3);
            int c = i / 3;
            setFunc(a, c, b);
            setFunc(c, a, b);
        }
    }

    // 4. Zig-zag data + EC module placement
    size_t bitIdx = 0;
    const size_t totalBits = allCodewords.size() * 8;
    for (int right = N - 1; right >= 1; right -= 2) {
        if (right == 6) right = 5;
        for (int vert = 0; vert < N; ++vert) {
            for (int j = 0; j < 2; ++j) {
                int c = right - j;
                bool upward = (((right + 1) & 2) == 0);
                int r = upward ? (N - 1 - vert) : vert;
                if (!isFunc[r * N + c] && bitIdx < totalBits) {
                    bool dark = ((allCodewords[bitIdx >> 3] >> (7 - (bitIdx & 7))) & 1U) != 0;
                    baseGrid[r * N + c] = dark ? 1 : 0;
                    ++bitIdx;
                }
            }
        }
    }

    auto writeFormatBits = [&](std::vector<uint8_t> &grid, int mask) {
        int data = (1 << 3) | mask; // ECC Level L = 01
        int rem = data;
        for (int i = 0; i < 10; ++i) rem = (rem << 1) ^ ((rem >> 9) * 0x537);
        int bits = ((data << 10) | rem) ^ 0x5412;
        auto bit = [&](int i) -> uint8_t { return static_cast<uint8_t>((bits >> i) & 1); };
        for (int i = 0; i <= 5; ++i) grid[i * N + 8] = bit(i);
        grid[7 * N + 8] = bit(6);
        grid[8 * N + 8] = bit(7);
        grid[8 * N + 7] = bit(8);
        for (int i = 9; i < 15; ++i) grid[8 * N + (14 - i)] = bit(i);
        for (int i = 0; i < 8; ++i) grid[8 * N + (N - 1 - i)] = bit(i);
        for (int i = 8; i < 15; ++i) grid[(N - 15 + i) * N + 8] = bit(i);
    };

    auto evalPenalty = [&](const std::vector<uint8_t> &g) -> int {
        int score = 0;
        for (int r = 0; r < N; ++r) {
            int run = 1;
            for (int c = 1; c < N; ++c) {
                if (g[r * N + c] == g[r * N + c - 1]) {
                    ++run;
                    if (run == 5) score += 3;
                    else if (run > 5) score += 1;
                } else {
                    run = 1;
                }
            }
        }
        for (int c = 0; c < N; ++c) {
            int run = 1;
            for (int r = 1; r < N; ++r) {
                if (g[r * N + c] == g[(r - 1) * N + c]) {
                    ++run;
                    if (run == 5) score += 3;
                    else if (run > 5) score += 1;
                } else {
                    run = 1;
                }
            }
        }
        for (int r = 0; r < N - 1; ++r) {
            for (int c = 0; c < N - 1; ++c) {
                uint8_t v = g[r * N + c];
                if (v == g[r * N + c + 1] && v == g[(r + 1) * N + c] && v == g[(r + 1) * N + c + 1]) {
                    score += 3;
                }
            }
        }
        int darkCount = 0;
        for (uint8_t v : g) darkCount += v ? 1 : 0;
        int total = N * N;
        int k = std::abs(darkCount * 20 - total * 10) / total;
        score += k * 10;
        return score;
    };

    // 5. Select lowest-penalty mask pattern (0..7)
    int bestPenalty = 0x7fffffff;
    std::vector<uint8_t> bestGrid;
    for (int mask = 0; mask < 8; ++mask) {
        std::vector<uint8_t> cand = baseGrid;
        for (int r = 0; r < N; ++r) {
            for (int c = 0; c < N; ++c) {
                if (isFunc[r * N + c]) continue;
                bool inv = false;
                switch (mask) {
                    case 0: inv = ((r + c) % 2 == 0); break;
                    case 1: inv = (r % 2 == 0); break;
                    case 2: inv = (c % 3 == 0); break;
                    case 3: inv = ((r + c) % 3 == 0); break;
                    case 4: inv = (((r / 2) + (c / 3)) % 2 == 0); break;
                    case 5: inv = ((r * c) % 2 + (r * c) % 3 == 0); break;
                    case 6: inv = ((((r * c) % 2 + (r * c) % 3) % 2) == 0); break;
                    case 7: inv = ((((r + c) % 2 + (r * c) % 3) % 2) == 0); break;
                }
                if (inv) cand[r * N + c] ^= 1U;
            }
        }
        writeFormatBits(cand, mask);
        int p = evalPenalty(cand);
        if (p < bestPenalty) {
            bestPenalty = p;
            bestGrid = std::move(cand);
        }
    }

    outModules = std::move(bestGrid);
    outSize = N;
    return true;
}

} // namespace openfalcon
