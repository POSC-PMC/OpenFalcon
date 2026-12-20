// SPDX-License-Identifier: MIT
#include "wl_window_internal.h"
#include "openfalcon/font_manager.h"
#include "openfalcon/platform_config.h"
#include "openfalcon/qrcode_gen.h"

#include <jpeglib.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <condition_variable>
#include <csetjmp>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <dlfcn.h>
#include <fcntl.h>
#include <mutex>
#include <sys/stat.h>
#include <thread>
#include <unistd.h>
#if defined(__GLIBC__) && !defined(__UCLIBC__)
#include <malloc.h>
#endif

#if defined(OF_DISPLAY_WAYLAND)
#include "wl_gles_renderer.h"
#endif

namespace openfalcon {

namespace {

std::vector<uint8_t> decodeBase64Range(const char *data, size_t len) {
    static const int8_t T[256] = {
        -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
        -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
        -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,62,-1,-1,-1,63,
        52,53,54,55,56,57,58,59,60,61,-1,-1,-1,-1,-1,-1,
        -1, 0, 1, 2, 3, 4, 5, 6, 7, 8, 9,10,11,12,13,14,
        15,16,17,18,19,20,21,22,23,24,25,-1,-1,-1,-1,-1,
        -1,26,27,28,29,30,31,32,33,34,35,36,37,38,39,40,
        41,42,43,44,45,46,47,48,49,50,51,-1,-1,-1,-1,-1,
        -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
        -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
        -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
        -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
        -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
        -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
        -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
        -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1
    };
    std::vector<uint8_t> out;
    if (!data || len == 0) return out;
    out.reserve(len * 3 / 4);
    int val = 0, valb = -8;
    for (size_t i = 0; i < len; ++i) {
        unsigned char c = static_cast<unsigned char>(data[i]);
        int d = T[c];
        if (d == -1) {
            if (c == '=') break;
            continue;
        }
        val = (val << 6) + d;
        valb += 6;
        if (valb >= 0) {
            out.push_back(static_cast<uint8_t>((val >> valb) & 0xFF));
            valb -= 8;
        }
    }
    return out;
}

struct MemPngReader {
    const uint8_t *data;
    size_t size;
    size_t pos;
};

cairo_status_t pngReadFromMem(void *closure, unsigned char *out, unsigned int length) {
    auto *r = static_cast<MemPngReader *>(closure);
    if (r->pos + length > r->size) return CAIRO_STATUS_READ_ERROR;
    memcpy(out, r->data + r->pos, length);
    r->pos += length;
    return CAIRO_STATUS_SUCCESS;
}

struct SafeJpegErrorMgr {
    struct jpeg_error_mgr pub;
    jmp_buf jmpBuf;
};

void safeJpegErrorExit(j_common_ptr cinfo) {
    auto *err = reinterpret_cast<SafeJpegErrorMgr *>(cinfo->err);
    longjmp(err->jmpBuf, 1);
}

cairo_surface_t *loadJpegFromMemory(const uint8_t *buf, size_t len) {
    if (!buf || len == 0) return nullptr;
    struct jpeg_decompress_struct cinfo{};
    struct SafeJpegErrorMgr jerr{};
    cairo_surface_t *volatile surf = nullptr;
    cinfo.err = jpeg_std_error(&jerr.pub);
    jerr.pub.error_exit = safeJpegErrorExit;
    if (setjmp(jerr.jmpBuf) != 0) {
        if (surf) cairo_surface_destroy(const_cast<cairo_surface_t *>(surf));
        jpeg_destroy_decompress(&cinfo);
        return nullptr;
    }
    jpeg_create_decompress(&cinfo);
    jpeg_mem_src(&cinfo, buf, static_cast<unsigned long>(len));
    if (jpeg_read_header(&cinfo, TRUE) != JPEG_HEADER_OK) {
        jpeg_destroy_decompress(&cinfo);
        return nullptr;
    }
    cinfo.out_color_space = JCS_RGB;
    jpeg_start_decompress(&cinfo);
    if (cinfo.output_width == 0 || cinfo.output_height == 0 ||
        cinfo.output_width > 16384 || cinfo.output_height > 16384 ||
        cinfo.output_components != 3) {
        jpeg_destroy_decompress(&cinfo);
        return nullptr;
    }
    const int w = static_cast<int>(cinfo.output_width);
    const int h = static_cast<int>(cinfo.output_height);
    cairo_surface_t *created = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, w, h);
    if (!created || cairo_surface_status(created) != CAIRO_STATUS_SUCCESS) {
        if (created) cairo_surface_destroy(created);
        jpeg_destroy_decompress(&cinfo);
        return nullptr;
    }
    surf = created;
    unsigned char *dst = cairo_image_surface_get_data(created);
    int stride = cairo_image_surface_get_stride(created);
    if (!dst || stride < w * 4) {
        cairo_surface_destroy(created);
        jpeg_destroy_decompress(&cinfo);
        return nullptr;
    }
    {
        std::vector<unsigned char> row(static_cast<size_t>(w) * 3);
        while (cinfo.output_scanline < cinfo.output_height) {
            int y = static_cast<int>(cinfo.output_scanline);
            unsigned char *rowp = row.data();
            jpeg_read_scanlines(&cinfo, &rowp, 1);
            uint32_t *px = reinterpret_cast<uint32_t *>(
                dst + static_cast<size_t>(y) * static_cast<size_t>(stride));
            for (int x = 0; x < w; ++x) {
                uint8_t r = row[static_cast<size_t>(x) * 3 + 0];
                uint8_t g = row[static_cast<size_t>(x) * 3 + 1];
                uint8_t b = row[static_cast<size_t>(x) * 3 + 2];
                px[x] = (0xFFu << 24) | (static_cast<uint32_t>(r) << 16) |
                        (static_cast<uint32_t>(g) << 8) | static_cast<uint32_t>(b);
            }
        }
    }
    cairo_surface_mark_dirty(created);
    jpeg_finish_decompress(&cinfo);
    jpeg_destroy_decompress(&cinfo);
    return created;
}

cairo_surface_t *loadWebpFromMemory(const uint8_t *buf, size_t len) {
    using WebPDecodeBGRAFn = uint8_t *(*)(const uint8_t *, size_t, int *, int *);
    using WebPFreeFn = void (*)(void *);
    static std::once_flag sOnce;
    static WebPDecodeBGRAFn sDecodeBGRA = nullptr;
    static WebPFreeFn sWebPFree = nullptr;

    std::call_once(sOnce, []() {
        sDecodeBGRA = reinterpret_cast<WebPDecodeBGRAFn>(dlsym(RTLD_DEFAULT, "WebPDecodeBGRA"));
        sWebPFree = reinterpret_cast<WebPFreeFn>(dlsym(RTLD_DEFAULT, "WebPFree"));
        if (!sDecodeBGRA) {
            for (const char *lib : {"libwebp.so.7", "libwebp.so.6", "libwebp.so"}) {
                void *h = dlopen(lib, RTLD_LAZY | RTLD_LOCAL);
                if (h) {
                    sDecodeBGRA = reinterpret_cast<WebPDecodeBGRAFn>(dlsym(h, "WebPDecodeBGRA"));
                    sWebPFree = reinterpret_cast<WebPFreeFn>(dlsym(h, "WebPFree"));
                    if (sDecodeBGRA) break;
                }
            }
        }
    });

    if (!sDecodeBGRA) return nullptr;
    int w = 0, h = 0;
    uint8_t *bgra = sDecodeBGRA(buf, len, &w, &h);
    if (!bgra || w <= 0 || h <= 0) {
        if (bgra) {
            if (sWebPFree) sWebPFree(bgra);
            else free(bgra);
        }
        return nullptr;
    }

    cairo_surface_t *surf = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, w, h);
    if (!surf || cairo_surface_status(surf) != CAIRO_STATUS_SUCCESS) {
        if (surf) cairo_surface_destroy(surf);
        if (sWebPFree) sWebPFree(bgra);
        else free(bgra);
        return nullptr;
    }

    unsigned char *dst = cairo_image_surface_get_data(surf);
    int stride = cairo_image_surface_get_stride(surf);
    for (int y = 0; y < h; ++y) {
        const uint8_t *srcRow = bgra + static_cast<size_t>(y) * static_cast<size_t>(w) * 4;
        auto *px = reinterpret_cast<uint32_t *>(dst + static_cast<size_t>(y) * stride);
        for (int x = 0; x < w; ++x) {
            uint32_t b = srcRow[x * 4 + 0];
            uint32_t g = srcRow[x * 4 + 1];
            uint32_t r = srcRow[x * 4 + 2];
            uint32_t a = srcRow[x * 4 + 3];
            if (a == 255) {
                px[x] = (0xFFu << 24) | (r << 16) | (g << 8) | b;
            } else if (a == 0) {
                px[x] = 0;
            } else {
                uint32_t pr = (r * a + 127) / 255;
                uint32_t pg = (g * a + 127) / 255;
                uint32_t pb = (b * a + 127) / 255;
                px[x] = (a << 24) | (pr << 16) | (pg << 8) | pb;
            }
        }
    }
    cairo_surface_mark_dirty(surf);
    if (sWebPFree) sWebPFree(bgra);
    else free(bgra);
    return surf;
}

// Lightweight GIF87a/GIF89a first-frame decoder (LZW + transparency + interlace)
cairo_surface_t *loadGifFromMemory(const uint8_t *buf, size_t len) {
    if (!buf || len < 14) return nullptr;
    if (std::memcmp(buf, "GIF87a", 6) != 0 && std::memcmp(buf, "GIF89a", 6) != 0) return nullptr;

    const int lsdW = static_cast<int>(buf[6]) | (static_cast<int>(buf[7]) << 8);
    const int lsdH = static_cast<int>(buf[8]) | (static_cast<int>(buf[9]) << 8);
    const uint8_t lsdPacked = buf[10];
    size_t pos = 13;

    std::vector<uint32_t> gct;
    if (lsdPacked & 0x80u) {
        size_t gctCount = static_cast<size_t>(1) << ((lsdPacked & 0x07u) + 1);
        if (pos + gctCount * 3 > len) return nullptr;
        gct.resize(gctCount);
        for (size_t i = 0; i < gctCount; ++i) {
            uint32_t r = buf[pos + i * 3 + 0];
            uint32_t g = buf[pos + i * 3 + 1];
            uint32_t b = buf[pos + i * 3 + 2];
            gct[i] = (0xFFu << 24) | (r << 16) | (g << 8) | b;
        }
        pos += gctCount * 3;
    }

    bool hasTrans = false;
    uint8_t transIdx = 0;

    while (pos < len) {
        uint8_t intro = buf[pos++];
        if (intro == 0x3Bu) break; // Trailer
        if (intro == 0x21u) {
            if (pos >= len) break;
            uint8_t label = buf[pos++];
            if (label == 0xF9u && pos < len) {
                uint8_t bsz = buf[pos++];
                if (bsz >= 4 && pos + bsz <= len) {
                    hasTrans = (buf[pos] & 0x01u) != 0;
                    transIdx = buf[pos + 3];
                }
                pos += bsz;
                while (pos < len) {
                    uint8_t sub = buf[pos++];
                    if (sub == 0) break;
                    if (pos + sub > len) { pos = len; break; }
                    pos += sub;
                }
            } else {
                while (pos < len) {
                    uint8_t sub = buf[pos++];
                    if (sub == 0) break;
                    if (pos + sub > len) { pos = len; break; }
                    pos += sub;
                }
            }
            continue;
        }
        if (intro != 0x2Cu) break;
        if (pos + 9 > len) return nullptr;

        const int imgX = static_cast<int>(buf[pos]) | (static_cast<int>(buf[pos + 1]) << 8);
        const int imgY = static_cast<int>(buf[pos + 2]) | (static_cast<int>(buf[pos + 3]) << 8);
        const int imgW = static_cast<int>(buf[pos + 4]) | (static_cast<int>(buf[pos + 5]) << 8);
        const int imgH = static_cast<int>(buf[pos + 6]) | (static_cast<int>(buf[pos + 7]) << 8);
        const uint8_t imgPacked = buf[pos + 8];
        pos += 9;

        if (imgW <= 0 || imgH <= 0 || imgW > 4096 || imgH > 4096) return nullptr;
        const int canvasW = std::clamp(std::max(lsdW, imgX + imgW), 1, 4096);
        const int canvasH = std::clamp(std::max(lsdH, imgY + imgH), 1, 4096);

        std::vector<uint32_t> lct;
        const std::vector<uint32_t> *palette = &gct;
        if (imgPacked & 0x80u) {
            size_t lctCount = static_cast<size_t>(1) << ((imgPacked & 0x07u) + 1);
            if (pos + lctCount * 3 > len) return nullptr;
            lct.resize(lctCount);
            for (size_t i = 0; i < lctCount; ++i) {
                uint32_t r = buf[pos + i * 3 + 0];
                uint32_t g = buf[pos + i * 3 + 1];
                uint32_t b = buf[pos + i * 3 + 2];
                lct[i] = (0xFFu << 24) | (r << 16) | (g << 8) | b;
            }
            pos += lctCount * 3;
            palette = &lct;
        }
        if (palette->empty()) return nullptr;

        if (pos >= len) return nullptr;
        const int minCodeSize = buf[pos++];
        if (minCodeSize < 2 || minCodeSize > 8) return nullptr;

        std::vector<uint8_t> lzw;
        while (pos < len) {
            uint8_t sub = buf[pos++];
            if (sub == 0) break;
            if (pos + sub > len || lzw.size() + sub > 16u * 1024u * 1024u) return nullptr;
            lzw.insert(lzw.end(), buf + pos, buf + pos + sub);
            pos += sub;
        }
        if (lzw.empty()) return nullptr;

        const size_t totalPx = static_cast<size_t>(imgW) * static_cast<size_t>(imgH);
        std::vector<uint8_t> indices(totalPx, 0);

        const int clearCode = 1 << minCodeSize;
        const int eoiCode = clearCode + 1;
        int nextCode = eoiCode + 1;
        int codeSize = minCodeSize + 1;
        int codeMask = (1 << codeSize) - 1;

        uint16_t prefix[4096]{};
        uint8_t suffix[4096]{};
        uint8_t firstChar[4096]{};
        uint8_t outStack[4096]{};
        for (int c = 0; c < clearCode; ++c) {
            suffix[c] = static_cast<uint8_t>(c);
            firstChar[c] = static_cast<uint8_t>(c);
        }

        uint32_t bitBuf = 0;
        int bitCnt = 0;
        size_t bytePos = 0;
        size_t outIdx = 0;
        int prevCode = -1;

        while (outIdx < totalPx) {
            while (bitCnt < codeSize && bytePos < lzw.size()) {
                bitBuf |= static_cast<uint32_t>(lzw[bytePos++]) << bitCnt;
                bitCnt += 8;
            }
            if (bitCnt < codeSize) break;
            const int code = static_cast<int>(bitBuf) & codeMask;
            bitBuf >>= codeSize;
            bitCnt -= codeSize;

            if (code == clearCode) {
                codeSize = minCodeSize + 1;
                codeMask = (1 << codeSize) - 1;
                nextCode = eoiCode + 1;
                prevCode = -1;
                continue;
            }
            if (code == eoiCode) break;

            if (prevCode < 0) {
                if (code < clearCode) {
                    indices[outIdx++] = static_cast<uint8_t>(code);
                    prevCode = code;
                } else {
                    break;
                }
                continue;
            }

            int stackTop = 0;
            int cur = code;
            if (cur == nextCode) {
                if (stackTop < 4096) outStack[stackTop++] = firstChar[prevCode];
                cur = prevCode;
            } else if (cur > nextCode) {
                break;
            }

            int guard = 0;
            while (cur >= clearCode && guard++ < 4096 && stackTop < 4096) {
                outStack[stackTop++] = suffix[cur];
                cur = prefix[cur];
            }
            if (cur < 0 || cur >= clearCode || stackTop >= 4096) break;
            outStack[stackTop++] = static_cast<uint8_t>(cur);

            if (nextCode < 4096) {
                prefix[nextCode] = static_cast<uint16_t>(prevCode);
                suffix[nextCode] = static_cast<uint8_t>(cur);
                firstChar[nextCode] = firstChar[prevCode];
                nextCode++;
                if (nextCode == (1 << codeSize) && codeSize < 12) {
                    codeSize++;
                    codeMask = (1 << codeSize) - 1;
                }
            }
            prevCode = code;

            for (int k = stackTop - 1; k >= 0 && outIdx < totalPx; --k) {
                indices[outIdx++] = outStack[k];
            }
        }

        cairo_surface_t *surf = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, canvasW, canvasH);
        if (!surf || cairo_surface_status(surf) != CAIRO_STATUS_SUCCESS) {
            if (surf) cairo_surface_destroy(surf);
            return nullptr;
        }

        unsigned char *dst = cairo_image_surface_get_data(surf);
        const int stride = cairo_image_surface_get_stride(surf);
        std::memset(dst, 0, static_cast<size_t>(stride) * static_cast<size_t>(canvasH));

        const bool interlaced = (imgPacked & 0x40u) != 0;
        static constexpr int kPassStart[4] = {0, 4, 2, 1};
        static constexpr int kPassStep[4]  = {8, 8, 4, 2};
        std::vector<int> rowMap(static_cast<size_t>(imgH));
        if (!interlaced) {
            for (int y = 0; y < imgH; ++y) rowMap[y] = y;
        } else {
            int srcRow = 0;
            for (int p = 0; p < 4 && srcRow < imgH; ++p) {
                for (int dy = kPassStart[p]; dy < imgH && srcRow < imgH; dy += kPassStep[p]) {
                    rowMap[srcRow++] = dy;
                }
            }
        }

        for (int sy = 0; sy < imgH; ++sy) {
            const int cy = imgY + rowMap[sy];
            if (cy < 0 || cy >= canvasH) continue;
            auto *rowPtr = reinterpret_cast<uint32_t *>(dst + static_cast<size_t>(cy) * stride);
            const size_t rowBase = static_cast<size_t>(sy) * static_cast<size_t>(imgW);
            for (int sx = 0; sx < imgW; ++sx) {
                const int cx = imgX + sx;
                if (cx < 0 || cx >= canvasW) continue;
                uint8_t cidx = indices[rowBase + sx];
                if (hasTrans && cidx == transIdx) continue;
                if (cidx < palette->size()) rowPtr[cx] = (*palette)[cidx];
            }
        }
        cairo_surface_mark_dirty(surf);
        return surf;
    }

    return nullptr;
}

cairo_surface_t *downscaleSurfaceIfOversized(cairo_surface_t *surf, int maxW = 1600, int maxH = 1200) {
    if (!surf) return nullptr;
    int w = cairo_image_surface_get_width(surf);
    int h = cairo_image_surface_get_height(surf);
    if (w <= maxW && h <= maxH) return surf;

    double sc = std::min(static_cast<double>(maxW) / static_cast<double>(w),
                         static_cast<double>(maxH) / static_cast<double>(h));
    int nw = std::max(1, static_cast<int>(std::round(w * sc)));
    int nh = std::max(1, static_cast<int>(std::round(h * sc)));

    cairo_surface_t *scaled = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, nw, nh);
    if (!scaled || cairo_surface_status(scaled) != CAIRO_STATUS_SUCCESS) {
        if (scaled) cairo_surface_destroy(scaled);
        return surf;
    }
    cairo_t *cr = cairo_create(scaled);
    cairo_scale(cr, static_cast<double>(nw) / static_cast<double>(w),
                static_cast<double>(nh) / static_cast<double>(h));
    cairo_set_source_surface(cr, surf, 0.0, 0.0);
    cairo_pattern_set_filter(cairo_get_source(cr), CAIRO_FILTER_BILINEAR);
    cairo_paint(cr);
    cairo_destroy(cr);
    cairo_surface_flush(scaled);
    cairo_surface_destroy(surf);
    return scaled;
}

cairo_surface_t *decodeImageMemorySized(const uint8_t *buf, size_t len, int *outOrigW = nullptr, int *outOrigH = nullptr,
                                          int maxW = -1, int maxH = -1) {
    if (!buf || len < 4) return nullptr;
    const MemoryPolicyConfig mem = activeMemoryProfile();
    int capW = (maxW > 0) ? std::min(maxW, std::max(64, mem.maxImageDecodeWidth))
                          : std::max(64, mem.maxImageDecodeWidth);
    int capH = (maxH > 0) ? std::min(maxH, std::max(64, mem.maxImageDecodeHeight))
                          : std::max(64, mem.maxImageDecodeHeight);
    cairo_surface_t *raw = nullptr;
    // PNG magic
    if (len >= 8 && buf[0] == 0x89 && buf[1] == 'P' && buf[2] == 'N' && buf[3] == 'G') {
        MemPngReader rdr{buf, len, 0};
        cairo_surface_t *s = cairo_image_surface_create_from_png_stream(pngReadFromMem, &rdr);
        if (s && cairo_surface_status(s) == CAIRO_STATUS_SUCCESS &&
            cairo_image_surface_get_width(s) > 0 && cairo_image_surface_get_height(s) > 0) {
            raw = s;
        } else if (s) {
            cairo_surface_destroy(s);
        }
    } else if (buf[0] == 0xFF && buf[1] == 0xD8) {
        // JPEG magic
        raw = loadJpegFromMemory(buf, len);
    } else if (len >= 12 && memcmp(buf, "RIFF", 4) == 0 && memcmp(buf + 8, "WEBP", 4) == 0) {
        // WebP magic: "RIFF" .... "WEBP"
        raw = loadWebpFromMemory(buf, len);
    } else if (len >= 6 && (memcmp(buf, "GIF87a", 6) == 0 || memcmp(buf, "GIF89a", 6) == 0)) {
        raw = loadGifFromMemory(buf, len);
    }
    if (!raw) return nullptr;
    if (outOrigW) *outOrigW = cairo_image_surface_get_width(raw);
    if (outOrigH) *outOrigH = cairo_image_surface_get_height(raw);
    return downscaleSurfaceIfOversized(raw, capW, capH);
}

cairo_surface_t *loadImageFileAuto(const std::string &path, int *outOrigW = nullptr, int *outOrigH = nullptr,
                                   int maxW = -1, int maxH = -1) {
    FILE *fp = fopen(path.c_str(), "rb");
    if (!fp) return nullptr;
    fseek(fp, 0, SEEK_END);
    long sz = ftell(fp);
    fseek(fp, 0, SEEK_SET);
    if (sz < 8 || sz > 32 * 1024 * 1024) {
        fclose(fp);
        return nullptr;
    }
    std::vector<uint8_t> buf(static_cast<size_t>(sz));
    size_t rd = fread(buf.data(), 1, buf.size(), fp);
    fclose(fp);
    if (rd != buf.size()) return nullptr;
    return decodeImageMemorySized(buf.data(), buf.size(), outOrigW, outOrigH, maxW, maxH);
}

uint64_t fnv1a64(const std::string &s) {
    uint64_t h = 14695981039346656037ULL;
    for (unsigned char c : s) {
        h ^= c;
        h *= 1099511628211ULL;
    }
    return h ? h : 1ULL;
}

std::string stripUriQueryAndFragment(const std::string &s, bool *outHadQuery = nullptr) {
    size_t cut = s.find_first_of("?#");
    if (cut == std::string::npos) {
        if (outHadQuery) *outHadQuery = false;
        return s;
    }
    if (outHadQuery) *outHadQuery = true;
    return s.substr(0, cut);
}

struct CurlApi {
    using EasyInitFn = void *(*)();
    using EasyResetFn = void (*)(void *);
    using EasySetoptFn = int (*)(void *, int, ...);
    using EasyPerformFn = int (*)(void *);
    using EasyGetinfoFn = int (*)(void *, int, ...);
    using EasyCleanupFn = void (*)(void *);

    EasyInitFn init = nullptr;
    EasyResetFn reset = nullptr;
    EasySetoptFn setopt = nullptr;
    EasyPerformFn perform = nullptr;
    EasyGetinfoFn getinfo = nullptr;
    EasyCleanupFn cleanup = nullptr;
    bool available = false;
};

const CurlApi &getCurlApi() {
    static std::once_flag sOnce;
    static CurlApi sApi;
    std::call_once(sOnce, []() {
        auto resolveFrom = [&](void *h) {
            sApi.init = reinterpret_cast<CurlApi::EasyInitFn>(dlsym(h, "curl_easy_init"));
            sApi.reset = reinterpret_cast<CurlApi::EasyResetFn>(dlsym(h, "curl_easy_reset"));
            sApi.setopt = reinterpret_cast<CurlApi::EasySetoptFn>(dlsym(h, "curl_easy_setopt"));
            sApi.perform = reinterpret_cast<CurlApi::EasyPerformFn>(dlsym(h, "curl_easy_perform"));
            sApi.getinfo = reinterpret_cast<CurlApi::EasyGetinfoFn>(dlsym(h, "curl_easy_getinfo"));
            sApi.cleanup = reinterpret_cast<CurlApi::EasyCleanupFn>(dlsym(h, "curl_easy_cleanup"));
            sApi.available = sApi.init && sApi.setopt && sApi.perform && sApi.getinfo && sApi.cleanup;
        };
        resolveFrom(RTLD_DEFAULT);
        if (!sApi.available) {
            for (const char *lib : {"libcurl.so.4", "libcurl-gnutls.so.4", "libcurl.so"}) {
                void *h = dlopen(lib, RTLD_LAZY | RTLD_LOCAL);
                if (h) {
                    resolveFrom(h);
                    if (sApi.available) break;
                }
            }
        }
    });
    return sApi;
}

size_t curlFileWriteCb(void *ptr, size_t size, size_t nmemb, void *userdata) {
    auto *fp = static_cast<FILE *>(userdata);
    if (!fp) return 0;
    return fwrite(ptr, size, nmemb, fp);
}

std::string imageCacheDirPath() {
    const std::string &tmp = activeDeviceProfile().storage.tempDir;
    std::string base = tmp.empty() ? std::string("/tmp") : tmp;
    while (base.size() > 1 && base.back() == '/') base.pop_back();
    mkdir(base.c_str(), 0755);
    std::string dir = base + "/of_img_cache";
    mkdir(dir.c_str(), 0755);
    return dir;
}

bool downloadUrlToCache(void *curlHandle, const std::string &url, const std::string &cachePath) {
    (void)imageCacheDirPath();
    static std::atomic<uint32_t> sTmpSeq{1};
    std::string tmpPath = cachePath + ".part." + std::to_string(sTmpSeq.fetch_add(1));

    const CurlApi &api = getCurlApi();
    if (api.available && curlHandle) {
        FILE *fp = fopen(tmpPath.c_str(), "wb");
        if (!fp) return false;

        if (api.reset) api.reset(curlHandle);
        api.setopt(curlHandle, 10002 /* CURLOPT_URL */, url.c_str());
        api.setopt(curlHandle, 20011 /* CURLOPT_WRITEFUNCTION */, curlFileWriteCb);
        api.setopt(curlHandle, 10001 /* CURLOPT_WRITEDATA */, fp);
        api.setopt(curlHandle, 10018 /* CURLOPT_USERAGENT */, "OpenFalcon/1.0");
        api.setopt(curlHandle, 52 /* CURLOPT_FOLLOWLOCATION */, 1L);
        api.setopt(curlHandle, 68 /* CURLOPT_MAXREDIRS */, 5L);
        api.setopt(curlHandle, 78 /* CURLOPT_CONNECTTIMEOUT */, 6L);
        api.setopt(curlHandle, 13 /* CURLOPT_TIMEOUT */, 12L);
        api.setopt(curlHandle, 99 /* CURLOPT_NOSIGNAL */, 1L);

        int rc = api.perform(curlHandle);
        long httpCode = 0;
        if (rc == 0) {
            api.getinfo(curlHandle, 0x200002 /* CURLINFO_RESPONSE_CODE */, &httpCode);
        }
        fflush(fp);
        long written = ftell(fp);
        fclose(fp);

        if (rc == 0 && httpCode >= 200 && httpCode < 300 && written > 8) {
            if (rename(tmpPath.c_str(), cachePath.c_str()) == 0) {
                return true;
            }
        }
        unlink(tmpPath.c_str());
        return false;
    }

    // Fallback to curl CLI if libcurl shared library was not available
    std::string escapedUrl;
    for (char c : url) {
        if (c == '\'' || c == '\\' || c == '`' || c == '$' || c == '"' || c == ' ') continue;
        escapedUrl.push_back(c);
    }
    if (!escapedUrl.empty()) {
        std::string cmd = "curl -fsSL --max-time 10 -o '" + tmpPath + "' -- '" + escapedUrl + "' 2>/dev/null";
        if (system(cmd.c_str()) == 0) {
            struct stat st{};
            if (stat(tmpPath.c_str(), &st) == 0 && st.st_size > 8 &&
                rename(tmpPath.c_str(), cachePath.c_str()) == 0) {
                return true;
            }
        }
        unlink(tmpPath.c_str());
    }
    return false;
}

struct DownloadJob {
    std::string url;
    std::string cachePath;
    std::function<void(cairo_surface_t *surf, int origW, int origH)> onDone;
};

class ImageDownloadPool {
public:
    static ImageDownloadPool &instance() {
        static ImageDownloadPool sPool;
        return sPool;
    }

    void submit(DownloadJob &&job) {
        {
            std::lock_guard<std::mutex> lk(mMtx);
            if (!mStarted) {
                mStarted = true;
                for (int i = 0; i < 4; ++i) {
                    std::thread([this]() { workerLoop(); }).detach();
                }
            }
            mQueue.push_back(std::move(job));
        }
        mCv.notify_one();
    }

private:
    void workerLoop() {
        const CurlApi &api = getCurlApi();
        void *curlHandle = api.available ? api.init() : nullptr;
        for (;;) {
            DownloadJob job;
            {
                std::unique_lock<std::mutex> lk(mMtx);
                mCv.wait(lk, [this]() { return !mQueue.empty(); });
                job = std::move(mQueue.front());
                mQueue.pop_front();
            }

            cairo_surface_t *decoded = nullptr;
            int origW = 0, origH = 0;
            struct stat st{};
            if (stat(job.cachePath.c_str(), &st) == 0 && st.st_size > 8) {
                decoded = loadImageFileAuto(job.cachePath, &origW, &origH, 1280, 480);
                if (!decoded) {
                    unlink(job.cachePath.c_str());
                }
            }
            if (!decoded) {
                if (downloadUrlToCache(curlHandle, job.url, job.cachePath)) {
                    decoded = loadImageFileAuto(job.cachePath, &origW, &origH, 1280, 480);
                    if (!decoded) {
                        unlink(job.cachePath.c_str());
                    }
                }
            }
            if (job.onDone) job.onDone(decoded, origW, origH);
        }
    }

    std::mutex mMtx;
    std::condition_variable mCv;
    std::deque<DownloadJob> mQueue;
    bool mStarted = false;
};


} // namespace

void WlCairoWindow::clearScaledSprites() {
    for (auto &kv : mScaledSprites) {
        if (kv.second.surface) cairo_surface_destroy(kv.second.surface);
    }
    mScaledSprites.clear();
    mScaledSpriteBytes = 0;
}

void WlCairoWindow::evictScaledSpritesForSurface(const cairo_surface_t *baseSurf) {
    if (!baseSurf || mScaledSprites.empty()) return;
    for (auto it = mScaledSprites.begin(); it != mScaledSprites.end(); ) {
        if (it->second.sourceSurface == baseSurf) {
            mScaledSpriteBytes = (mScaledSpriteBytes >= it->second.byteSize)
                                     ? (mScaledSpriteBytes - it->second.byteSize)
                                     : 0;
            if (it->second.surface) cairo_surface_destroy(it->second.surface);
            it = mScaledSprites.erase(it);
        } else {
            ++it;
        }
    }
}

void WlCairoWindow::invalidateCachedImage(const std::string &src) {
    if (src.empty()) return;
#if defined(OF_DISPLAY_WAYLAND)
    if (mGlRenderer) {
        mGlRenderer->invalidateImageCache();
    }
#endif
    auto evictByKey = [&](const std::string &key) {
        auto it = mImageCache.find(key);
        if (it != mImageCache.end()) {
            evictScaledSpritesForSurface(it->second.surface);
            mImageCacheBytes = (mImageCacheBytes >= it->second.byteSize)
                                   ? (mImageCacheBytes - it->second.byteSize)
                                   : 0;
            if (it->second.surface) cairo_surface_destroy(it->second.surface);
            mImageCache.erase(it);
        }
        mFailedLocalImages.erase(key);
    };

    if (src.rfind("data:", 0) == 0) {
        char hbuf[32];
        snprintf(hbuf, sizeof(hbuf), "data#%016llx", static_cast<unsigned long long>(fnv1a64(src)));
        evictByKey(hbuf);
    } else if (src.rfind("http://", 0) == 0 || src.rfind("https://", 0) == 0) {
        evictByKey(src);
        if (mDownloadState) {
            std::lock_guard<std::mutex> lk(mDownloadState->mtx);
            mDownloadState->failedDownloads.erase(src);
        }
    } else {
        std::string cleanSrc = stripUriQueryAndFragment(src);
        bool isVirt = false;
        std::string virtPath = resolveVirtualUriPath(cleanSrc, mWorkspaceDir, mDataDir, mAppId, &isVirt, nullptr);
        std::string resolved = isVirt ? virtPath : cleanSrc;
        if (!isVirt) {
            if (resolved.rfind("file://", 0) == 0) {
                resolved = resolved.substr(7);
            } else if (resolved.rfind("falcon://", 0) == 0) {
                std::string rel = resolved.substr(9);
                while (!rel.empty() && rel[0] == '/') rel.erase(0, 1);
                resolved = mWorkspaceDir + "/" + rel;
            } else if (!resolved.empty() && resolved[0] != '/') {
                if (resolved.rfind("./", 0) == 0) resolved.erase(0, 2);
                resolved = mWorkspaceDir + "/" + resolved;
            }
        }
        evictByKey("file:" + resolved);
    }
    ++mImageCacheMutationEpoch;
    mDirty = true;
}

void WlCairoWindow::trimImageCache() {
#if defined(OF_DISPLAY_WAYLAND)
    if (mGlRenderer) {
        mGlRenderer->clearCaches();
    }
#endif
    clearScaledSprites();
    for (auto &kv : mImageCache) {
        if (kv.second.surface) cairo_surface_destroy(kv.second.surface);
    }
    mImageCache.clear();
    mFailedLocalImages.clear();
    mImageCacheBytes = 0;
    ++mImageCacheMutationEpoch;
    mPendingImageEvents.clear();
    std::vector<CompletedImageDecode> staleDecodes;
    if (mDownloadState) {
        std::lock_guard<std::mutex> lk(mDownloadState->mtx);
        ++mDownloadState->cacheEpoch;
        mDownloadState->pendingDownloads.clear();
        mDownloadState->failedDownloads.clear();
        staleDecodes.swap(mDownloadState->completedDecodes);
        mDownloadState->hasCompletedDecodes.store(false, std::memory_order_release);
    }
    for (auto &d : staleDecodes) {
        if (d.surface) cairo_surface_destroy(d.surface);
    }
#if defined(__GLIBC__) && !defined(__UCLIBC__)
    malloc_trim(0);
#endif
}

void WlCairoWindow::invalidateFontCaches() {
#if defined(OF_DISPLAY_WAYLAND)
    if (mGlRenderer) {
        mGlRenderer->clearCaches();
    }
#endif
    mDirty = true;
}

std::vector<WlCairoWindow::PendingImageEvent> WlCairoWindow::takePendingImageEvents() {
    std::vector<PendingImageEvent> out;
    out.swap(mPendingImageEvents);
    return out;
}


void WlCairoWindow::insertImageCacheEntry(const std::string &src, cairo_surface_t *surf, int origW, int origH,
                                          int64_t mtimeSec, int64_t mtimeNsec, int64_t fileSize) {
    if (!surf) return;
    size_t surfBytes = static_cast<size_t>(std::max(0, cairo_image_surface_get_stride(surf))) *
                       static_cast<size_t>(std::max(0, cairo_image_surface_get_height(surf)));
    auto existing = mImageCache.find(src);
    if (existing != mImageCache.end()) {
        if (mImageCacheBytes >= existing->second.byteSize) {
            mImageCacheBytes -= existing->second.byteSize;
        } else {
            mImageCacheBytes = 0;
        }
        if (existing->second.surface && existing->second.surface != surf) {
            evictScaledSpritesForSurface(existing->second.surface);
            cairo_surface_destroy(existing->second.surface);
        }
        existing->second = CachedImageEntry{surf, nullptr, origW, origH, surfBytes, ++mImageUseSeq,
                                            mtimeSec, mtimeNsec, fileSize};
        mImageCacheBytes += surfBytes;
        ++mImageCacheMutationEpoch;
        return;
    }

    const size_t maxBytes = activeMemoryProfile().imageCacheMaxBytes;
    const size_t maxEntries = (maxBytes > 0 && maxBytes <= 8ULL * 1024ULL * 1024ULL) ? 96 : 192;
    const size_t trimEntries = (maxEntries * 3) / 4;
    if (mImageCache.size() >= maxEntries || (maxBytes > 0 && mImageCacheBytes + surfBytes > maxBytes)) {
        std::vector<std::pair<uint64_t, std::string>> byAge;
        byAge.reserve(mImageCache.size());
        for (const auto &kv : mImageCache) {
            byAge.emplace_back(kv.second.lastUse, kv.first);
        }
        std::sort(byAge.begin(), byAge.end());
        for (size_t i = 0; i < byAge.size(); ++i) {
            if (mImageCache.size() < trimEntries && (maxBytes == 0 || mImageCacheBytes + surfBytes <= maxBytes)) {
                break;
            }
            auto vit = mImageCache.find(byAge[i].second);
            if (vit != mImageCache.end()) {
                evictScaledSpritesForSurface(vit->second.surface);
                if (mImageCacheBytes >= vit->second.byteSize) {
                    mImageCacheBytes -= vit->second.byteSize;
                } else {
                    mImageCacheBytes = 0;
                }
                if (vit->second.surface) cairo_surface_destroy(vit->second.surface);
                mImageCache.erase(vit);
            }
        }
    }
    mImageCache.emplace(src, CachedImageEntry{surf, nullptr, origW, origH, surfBytes, ++mImageUseSeq,
                                              mtimeSec, mtimeNsec, fileSize});
    mImageCacheBytes += surfBytes;
    ++mImageCacheMutationEpoch;
}

void WlCairoWindow::drainCompletedImageDecodes() {
    if (!mDownloadState || !mDownloadState->hasCompletedDecodes.load(std::memory_order_acquire)) return;
    std::vector<CompletedImageDecode> batch;
    {
        std::lock_guard<std::mutex> lk(mDownloadState->mtx);
        batch.swap(mDownloadState->completedDecodes);
        mDownloadState->hasCompletedDecodes.store(false, std::memory_order_release);
    }
    for (auto &item : batch) {
        if (item.surface) {
            int iw = item.origW > 0 ? item.origW : cairo_image_surface_get_width(item.surface);
            int ih = item.origH > 0 ? item.origH : cairo_image_surface_get_height(item.surface);
            insertImageCacheEntry(item.src, item.surface, iw, ih);
        }
    }
}

cairo_surface_t *WlCairoWindow::resolveCanvasImageSurface(const std::string &src, int *outW, int *outH) {
    cairo_surface_t *surf = resolveImageSurface(src, nullptr);
    if (surf) {
        if (outW) *outW = cairo_image_surface_get_width(surf);
        if (outH) *outH = cairo_image_surface_get_height(surf);
    } else {
        if (outW) *outW = 0;
        if (outH) *outH = 0;
    }
    return surf;
}

cairo_surface_t *WlCairoWindow::resolveImageSurface(const std::string &src, DomNode *ownerNode) {
    drainCompletedImageDecodes();

    const uint64_t srcHash = src.empty() ? 0ULL : fnv1a64(src);

    auto notifyLoad = [&](cairo_surface_t *surf, int origW, int origH) {
        if (!surf || !ownerNode) return;
        int iw = origW > 0 ? origW : cairo_image_surface_get_width(surf);
        int ih = origH > 0 ? origH : cairo_image_surface_get_height(surf);
        if (!ownerNode->attrs.count("__natW")) {
            ownerNode->attrs["__natW"] = std::to_string(iw);
            ownerNode->attrs["__natH"] = std::to_string(ih);
            if (ownerNode->style.width.isAuto() || ownerNode->style.height.isAuto()) {
                ownerNode->markLayoutDirty();
                mDirty = true;
            }
        }
        if (ownerNode->hasEventLoad &&
            (ownerNode->notifiedImgHash != srcHash || ownerNode->notifiedImgState != 1)) {
            ownerNode->notifiedImgHash = srcHash;
            ownerNode->notifiedImgState = 1;
            mPendingImageEvents.push_back(PendingImageEvent{ownerNode->id, true, iw, ih});
        }
    };

    auto notifyError = [&]() {
        if (ownerNode && ownerNode->hasEventError &&
            (ownerNode->notifiedImgHash != srcHash || ownerNode->notifiedImgState != -1)) {
            ownerNode->notifiedImgHash = srcHash;
            ownerNode->notifiedImgState = -1;
            mPendingImageEvents.push_back(PendingImageEvent{ownerNode->id, false, 0, 0});
        }
    };

    if (src.empty()) {
        notifyError();
        return nullptr;
    }

    if (src.rfind("__qrcode__:", 0) == 0 && ownerNode) {
        if (ownerNode->inlineImgSurface && ownerNode->inlineImgHash == srcHash) {
            notifyLoad(ownerNode->inlineImgSurface, ownerNode->inlineImgOrigW, ownerNode->inlineImgOrigH);
            return ownerNode->inlineImgSurface;
        }
        ownerNode->clearInlineImage();
        std::string payload = src.substr(11);
        float qrScale = 0.90f;
        std::string qrText = payload;
        size_t bar = payload.find('|');
        if (bar != std::string::npos) {
            float sc = std::strtof(payload.substr(0, bar).c_str(), nullptr);
            if (sc >= 0.5f && sc <= 1.0f) qrScale = sc;
            qrText = payload.substr(bar + 1);
        }
        std::vector<uint8_t> qrMod;
        int qrN = 0;
        if (!encodeQrCodeByteMode(qrText, qrMod, qrN) || qrN <= 0) {
            notifyError();
            return nullptr;
        }
        const int surfSz = std::max(240, (qrN + 8) * 5);
        cairo_surface_t *qrSurf = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, surfSz, surfSz);
        cairo_t *qcr = cairo_create(qrSurf);
        cairo_set_antialias(qcr, CAIRO_ANTIALIAS_DEFAULT);
        window_internal::windowRoundedRectPath(qcr, 0.0, 0.0, surfSz, surfSz, surfSz * 0.07);
        cairo_set_source_rgba(qcr, 1.0, 1.0, 1.0, 1.0);
        cairo_fill(qcr);

        const double maxSpan = surfSz * std::clamp(static_cast<double>(qrScale), 0.72, 0.92);
        const int cellPx = std::max(2, static_cast<int>(std::floor(maxSpan / static_cast<double>(qrN))));
        const int totalPx = cellPx * qrN;
        const int offPx = (surfSz - totalPx) / 2;
        cairo_set_antialias(qcr, CAIRO_ANTIALIAS_NONE);
        cairo_set_source_rgba(qcr, 0.0, 0.0, 0.0, 1.0);
        for (int r = 0; r < qrN; ++r) {
            int c = 0;
            while (c < qrN) {
                if (!qrMod[r * qrN + c]) {
                    ++c;
                    continue;
                }
                int cEnd = c + 1;
                while (cEnd < qrN && qrMod[r * qrN + cEnd]) ++cEnd;
                cairo_rectangle(qcr,
                                offPx + c * cellPx,
                                offPx + r * cellPx,
                                (cEnd - c) * cellPx,
                                cellPx);
                c = cEnd;
            }
        }
        cairo_fill(qcr);
        cairo_destroy(qcr);
        cairo_surface_flush(qrSurf);

        ownerNode->inlineImgSurface = qrSurf;
        ownerNode->inlineImgHash = srcHash;
        ownerNode->inlineImgOrigW = surfSz;
        ownerNode->inlineImgOrigH = surfSz;
        notifyLoad(qrSurf, surfSz, surfSz);
        return qrSurf;
    }

    auto decodeInlinePayload = [&](const std::string &uri) -> std::vector<uint8_t> {
        if (uri.rfind("base64://", 0) == 0) {
            return decodeBase64Range(uri.data() + 9, uri.size() - 9);
        }
        size_t comma = uri.find(',');
        if (comma != std::string::npos && comma + 1 < uri.size()) {
            return decodeBase64Range(uri.data() + comma + 1, uri.size() - comma - 1);
        }
        return {};
    };

    const bool isDataUri = (src.rfind("data:image/", 0) == 0 || src.rfind("base64://", 0) == 0);
    if (isDataUri && ownerNode) {
        // Streaming base64 frames (video / emulator / camera) replace a single transient
        // per-node surface in-place instead of filling global mImageCache & mScaledSprites.
        if (ownerNode->inlineImgSurface && ownerNode->inlineImgHash == srcHash) {
            notifyLoad(ownerNode->inlineImgSurface, ownerNode->inlineImgOrigW, ownerNode->inlineImgOrigH);
            return ownerNode->inlineImgSurface;
        }
        ownerNode->clearInlineImage();
        cairo_surface_t *loaded = nullptr;
        int origW = 0, origH = 0;
        std::vector<uint8_t> raw = decodeInlinePayload(src);
        if (raw.size() >= 8) {
            loaded = decodeImageMemorySized(raw.data(), raw.size(), &origW, &origH);
        }
        if (!loaded) {
            notifyError();
            return nullptr;
        }
        ownerNode->inlineImgSurface = loaded;
        ownerNode->inlineImgHash = srcHash;
        ownerNode->inlineImgOrigW = origW;
        ownerNode->inlineImgOrigH = origH;
        notifyLoad(loaded, origW, origH);
        return loaded;
    }

    bool isHttpUri = !isDataUri && (src.rfind("http://", 0) == 0 || src.rfind("https://", 0) == 0);
    std::string resolvedLocalPath;
    std::string cacheKey;
    bool checkMutableLocalFile = false;
    int64_t diskMtimeSec = 0, diskMtimeNsec = 0, diskSize = -1;

    if (isDataUri) {
        char hbuf[32];
        snprintf(hbuf, sizeof(hbuf), "data#%016llx", static_cast<unsigned long long>(srcHash));
        cacheKey = hbuf;
    } else if (isHttpUri) {
        cacheKey = src;
    } else {
        bool hadQuery = false;
        std::string cleanSrc = stripUriQueryAndFragment(src, &hadQuery);
        bool isVirt = false;
        std::string virtPath = resolveVirtualUriPath(cleanSrc, mWorkspaceDir, mDataDir, mAppId, &isVirt, nullptr);
        if (isVirt) {
            resolvedLocalPath = virtPath;
        } else {
            resolvedLocalPath = cleanSrc;
            if (resolvedLocalPath.rfind("file://", 0) == 0) {
                resolvedLocalPath = resolvedLocalPath.substr(7);
            } else if (resolvedLocalPath.rfind("falcon://", 0) == 0) {
                std::string rel = resolvedLocalPath.substr(9);
                while (!rel.empty() && rel[0] == '/') rel.erase(0, 1);
                resolvedLocalPath = mWorkspaceDir + "/" + rel;
            } else if (!resolvedLocalPath.empty() && resolvedLocalPath[0] != '/') {
                if (resolvedLocalPath.rfind("./", 0) == 0) resolvedLocalPath.erase(0, 2);
                resolvedLocalPath = mWorkspaceDir + "/" + resolvedLocalPath;
            }
        }
        cacheKey = "file:" + resolvedLocalPath;
        checkMutableLocalFile = hadQuery ||
                                (resolvedLocalPath.rfind("/tmp/", 0) == 0) ||
                                (resolvedLocalPath.find("/of_tmp/") != std::string::npos);
        if (checkMutableLocalFile) {
            struct stat st{};
            if (stat(resolvedLocalPath.c_str(), &st) == 0) {
                diskMtimeSec = static_cast<int64_t>(st.st_mtim.tv_sec);
                diskMtimeNsec = static_cast<int64_t>(st.st_mtim.tv_nsec);
                diskSize = static_cast<int64_t>(st.st_size);
            }
        }
    }

    const bool transientMultiFrame =
        ownerNode && ownerNode->tag == "image-frame" && ownerNode->imageFrames.size() > 4 &&
        !isDataUri && !isHttpUri;
    if (transientMultiFrame) {
        if (ownerNode->inlineImgSurface && ownerNode->inlineImgHash == srcHash) {
            notifyLoad(ownerNode->inlineImgSurface, ownerNode->inlineImgOrigW, ownerNode->inlineImgOrigH);
            return ownerNode->inlineImgSurface;
        }
        ownerNode->clearInlineImage();
        int origW = 0, origH = 0;
        cairo_surface_t *loaded = loadImageFileAuto(resolvedLocalPath, &origW, &origH);
        if (!loaded) {
            notifyError();
            return nullptr;
        }
        ownerNode->inlineImgSurface = loaded;
        ownerNode->inlineImgHash = srcHash;
        ownerNode->inlineImgOrigW = origW;
        ownerNode->inlineImgOrigH = origH;
        notifyLoad(loaded, origW, origH);
        return loaded;
    }

    auto it = mImageCache.find(cacheKey);
    if (it != mImageCache.end()) {
        const bool staleMutable = checkMutableLocalFile && diskSize >= 0 &&
                                  (it->second.fileMtimeSec != diskMtimeSec ||
                                   it->second.fileMtimeNsec != diskMtimeNsec ||
                                   it->second.fileSize != diskSize);
        if (!staleMutable) {
            it->second.lastUse = ++mImageUseSeq;
            cairo_surface_t *cached = it->second.surface;
            if (cached) notifyLoad(cached, it->second.origW, it->second.origH);
            else notifyError();
            return cached;
        }
    }

    cairo_surface_t *loaded = nullptr;
    int origW = 0, origH = 0;
    if (isDataUri) {
        std::vector<uint8_t> raw = decodeInlinePayload(src);
        if (raw.size() >= 8) {
            loaded = decodeImageMemorySized(raw.data(), raw.size(), &origW, &origH);
        }
        if (!loaded) {
            notifyError();
            return nullptr;
        }
    } else if (isHttpUri && mDownloadState) {
        bool alreadyFailed = false;
        bool needSubmit = false;
        uint64_t epoch = 0;
        {
            std::lock_guard<std::mutex> lk(mDownloadState->mtx);
            epoch = mDownloadState->cacheEpoch;
            if (mDownloadState->failedDownloads.count(src)) {
                alreadyFailed = true;
            } else if (!mDownloadState->pendingDownloads.count(src)) {
                mDownloadState->pendingDownloads.insert(src);
                needSubmit = true;
            }
        }
        if (alreadyFailed) {
            notifyError();
            return nullptr;
        }
        if (needSubmit) {
            char buf[64];
            snprintf(buf, sizeof(buf), "/%016llx.img",
                     static_cast<unsigned long long>(srcHash));
            std::string cacheFile = imageCacheDirPath() + buf;
            AsyncWakeCallback wake = mAsyncWakeCb;
            std::shared_ptr<DownloadSyncState> dlState = mDownloadState;
            ImageDownloadPool::instance().submit(DownloadJob{
                src,
                cacheFile,
                [dlState, src, epoch, wake](cairo_surface_t *decodedSurf, int ow, int oh) {
                    bool discard = false;
                    bool alive = false;
                    {
                        std::lock_guard<std::mutex> lk(dlState->mtx);
                        alive = dlState->windowAlive;
                        if (!alive || epoch != dlState->cacheEpoch) {
                            discard = true;
                        } else {
                            dlState->pendingDownloads.erase(src);
                            if (decodedSurf) {
                                dlState->failedDownloads.erase(src);
                                dlState->completedDecodes.push_back(CompletedImageDecode{src, decodedSurf, ow, oh});
                                dlState->hasCompletedDecodes.store(true, std::memory_order_release);
                            } else {
                                dlState->failedDownloads.insert(src);
                            }
                        }
                    }
                    if (discard) {
                        if (decodedSurf) cairo_surface_destroy(decodedSurf);
                        return;
                    }
                    if (alive && wake) wake();
                }
            });
        }
        return nullptr;
    } else {
        const int64_t nowMs = window_internal::windowMonotonicMs();
        auto fit = mFailedLocalImages.find(cacheKey);
        if (!checkMutableLocalFile && fit != mFailedLocalImages.end() && (nowMs - fit->second) < 2000) {
            notifyError();
            return nullptr;
        }
        if (!checkMutableLocalFile) {
            struct stat st{};
            if (stat(resolvedLocalPath.c_str(), &st) == 0) {
                diskMtimeSec = static_cast<int64_t>(st.st_mtim.tv_sec);
                diskMtimeNsec = static_cast<int64_t>(st.st_mtim.tv_nsec);
                diskSize = static_cast<int64_t>(st.st_size);
            }
        }
        loaded = loadImageFileAuto(resolvedLocalPath, &origW, &origH);
        if (!loaded) {
            if (mFailedLocalImages.size() > 512) mFailedLocalImages.clear();
            mFailedLocalImages[cacheKey] = nowMs;
            notifyError();
            return nullptr;
        }
        mFailedLocalImages.erase(cacheKey);
    }

    if (loaded) {
        insertImageCacheEntry(cacheKey, loaded, origW, origH, diskMtimeSec, diskMtimeNsec, diskSize);
        notifyLoad(loaded, origW, origH);
    }
    return loaded;
}

cairo_surface_t *WlCairoWindow::resolveScaledSprite(const std::string &src,
                                                    cairo_surface_t *baseSurf,
                                                    int targetW,
                                                    int targetH,
                                                    float radius,
                                                    const std::string &resizeMode) {
    if (!baseSurf || targetW <= 0 || targetH <= 0) return nullptr;
    // Never bake or cache scaled sprites for transient data:image/* frames
    if (src.rfind("data:image/", 0) == 0) return nullptr;
    const int iw = cairo_image_surface_get_width(baseSurf);
    const int ih = cairo_image_surface_get_height(baseSurf);
    if (iw <= 0 || ih <= 0) return nullptr;

    const int radHalfPx = static_cast<int>(std::lround(std::max(0.0f, radius) * 2.0f));
    if (iw == targetW && ih == targetH && radHalfPx == 0) {
        return baseSurf;
    }
    const size_t maxPixels = static_cast<size_t>(std::max(1, mLogicalW)) *
                             static_cast<size_t>(std::max(1, mLogicalH));
    if (static_cast<size_t>(targetW) * static_cast<size_t>(targetH) > maxPixels) {
        return nullptr;
    }

    char spKeyBuf[128];
    snprintf(spKeyBuf, sizeof(spKeyBuf), "%016llx|%dx%d|%d|%s|%p",
             static_cast<unsigned long long>(fnv1a64(src)),
             targetW, targetH, radHalfPx, resizeMode.c_str(), static_cast<const void *>(baseSurf));
    std::string spKey(spKeyBuf);

    auto it = mScaledSprites.find(spKey);
    if (it != mScaledSprites.end()) {
        it->second.lastUse = ++mImageUseSeq;
        return it->second.surface;
    }

    cairo_surface_t *baked = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, targetW, targetH);
    if (!baked || cairo_surface_status(baked) != CAIRO_STATUS_SUCCESS) {
        if (baked) cairo_surface_destroy(baked);
        return nullptr;
    }

    cairo_t *bcr = cairo_create(baked);
    if (radHalfPx > 0) {
        window_internal::windowRoundedRectPath(bcr, 0.0, 0.0, targetW, targetH, radius);
        cairo_clip(bcr);
    }

    double sx = static_cast<double>(targetW) / static_cast<double>(iw);
    double sy = static_cast<double>(targetH) / static_cast<double>(ih);
    double dx = 0.0, dy = 0.0;
    if (resizeMode == "cover" || resizeMode == "aspectFill") {
        double sc = std::max(sx, sy);
        dx = (targetW - iw * sc) * 0.5;
        dy = (targetH - ih * sc) * 0.5;
        sx = sy = sc;
    } else if (resizeMode != "stretch" && resizeMode != "scaleToFill" && resizeMode != "bg") {
        double sc = std::min(sx, sy);
        dx = (targetW - iw * sc) * 0.5;
        dy = (targetH - ih * sc) * 0.5;
        sx = sy = sc;
    }

    cairo_translate(bcr, dx, dy);
    cairo_scale(bcr, sx, sy);
    cairo_set_source_surface(bcr, baseSurf, 0.0, 0.0);
    cairo_pattern_set_filter(cairo_get_source(bcr), CAIRO_FILTER_BILINEAR);
    cairo_paint(bcr);
    cairo_destroy(bcr);
    cairo_surface_flush(baked);

    const size_t surfBytes = static_cast<size_t>(cairo_image_surface_get_stride(baked)) *
                             static_cast<size_t>(targetH);
    const size_t imgBudget = activeMemoryProfile().imageCacheMaxBytes;
    const size_t maxSpriteBytes = std::clamp<size_t>(
        imgBudget > 0 ? (imgBudget / 2) : (12ULL * 1024ULL * 1024ULL),
        1ULL * 1024ULL * 1024ULL,
        20ULL * 1024ULL * 1024ULL);
    const size_t maxSpriteCount = (maxSpriteBytes <= 4ULL * 1024ULL * 1024ULL) ? 32 : 96;
    const size_t trimSpriteCount = (maxSpriteCount * 3) / 4;
    if (mScaledSprites.size() >= maxSpriteCount || mScaledSpriteBytes + surfBytes > maxSpriteBytes) {
        std::vector<std::pair<uint64_t, std::string>> byAge;
        byAge.reserve(mScaledSprites.size());
        for (const auto &kv : mScaledSprites) {
            byAge.emplace_back(kv.second.lastUse, kv.first);
        }
        std::sort(byAge.begin(), byAge.end());
        for (const auto &ageKv : byAge) {
            if (mScaledSprites.size() < trimSpriteCount && mScaledSpriteBytes + surfBytes <= maxSpriteBytes) {
                break;
            }
            auto vit = mScaledSprites.find(ageKv.second);
            if (vit != mScaledSprites.end()) {
                mScaledSpriteBytes = (mScaledSpriteBytes >= vit->second.byteSize)
                                         ? (mScaledSpriteBytes - vit->second.byteSize)
                                         : 0;
                if (vit->second.surface) cairo_surface_destroy(vit->second.surface);
                mScaledSprites.erase(vit);
            }
        }
    }
    mScaledSprites.emplace(std::move(spKey),
                           CachedImageEntry{baked, baseSurf, targetW, targetH, surfBytes, ++mImageUseSeq, 0, 0, -1});
    mScaledSpriteBytes += surfBytes;
    return baked;
}


} // namespace openfalcon
