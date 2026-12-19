// SPDX-License-Identifier: MIT
#include "openfalcon/renderer.h"
#include "openfalcon/font_manager.h"
#include "openfalcon/guardrail.h"
#include "openfalcon/ime/ime_controller.h"
#include "openfalcon/platform_config.h"
#include "openfalcon/qrcode_gen.h"
#include "openfalcon/richtext.h"
#include "openfalcon/vhal.h"

#if defined(OF_DISPLAY_KMS)
#include "openfalcon/kms_display.h"
#endif

#if defined(OF_DISPLAY_SHM_PROXY)
#include "openfalcon/shm_proxy_display.h"
#endif

#if defined(OF_DISPLAY_WAYLAND)
#include "wl_gles_renderer.h"
#include "xdg-shell-client-protocol.h"
#include <wayland-client.h>
#endif

#include <jpeglib.h>

#include <csetjmp>
#include <cstdarg>

#if defined(OF_DISPLAY_WAYLAND) && (defined(OF_GLIBC_COMPAT_229) || defined(OF_GLIBC_COMPAT_236))
// Wayland < 1.20 (e.g. Youdao P5 Buildroot libwayland-client.so.0) lacks wl_proxy_marshal_flags.
// Implement it in terms of wl_proxy_marshal_array_constructor[_versioned] + wl_proxy_destroy.
extern "C" __attribute__((visibility("hidden"))) struct wl_proxy *wl_proxy_marshal_flags(
    struct wl_proxy *proxy,
    uint32_t opcode,
    const struct wl_interface *interface,
    uint32_t version,
    uint32_t flags,
    ...) {
    if (!proxy) return nullptr;
    union wl_argument args[20]{};
    const struct wl_interface *proxyIface = *reinterpret_cast<const struct wl_interface *const *>(proxy);
    const char *sig = (proxyIface && proxyIface->methods)
        ? proxyIface->methods[opcode].signature
        : "";

    va_list ap;
    va_start(ap, flags);
    int idx = 0;
    for (const char *p = sig ? sig : ""; *p && idx < 20; ++p) {
        switch (*p) {
            case 'i': args[idx++].i = va_arg(ap, int32_t); break;
            case 'u': args[idx++].u = va_arg(ap, uint32_t); break;
            case 'f': args[idx++].f = va_arg(ap, wl_fixed_t); break;
            case 'h': args[idx++].h = va_arg(ap, int32_t); break;
            case 's': args[idx++].s = va_arg(ap, const char *); break;
            case 'o': args[idx++].o = va_arg(ap, struct wl_object *); break;
            case 'n': args[idx++].o = va_arg(ap, struct wl_object *); break;
            case 'a': args[idx++].a = va_arg(ap, struct wl_array *); break;
            default: break; // skip leading version digits and '?' nullable markers
        }
    }
    va_end(ap);

    struct wl_proxy *ret = interface
        ? wl_proxy_marshal_array_constructor_versioned(proxy, opcode, args, interface, version)
        : wl_proxy_marshal_array_constructor(proxy, opcode, args, nullptr);

    if (flags & 1u) { // WL_MARSHAL_FLAG_DESTROY
        wl_proxy_destroy(proxy);
    }
    return ret;
}
#endif

#include <algorithm>
#include <atomic>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <deque>
#include <dirent.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <linux/input.h>
#include <mutex>
#include <pthread.h>
#include <signal.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/utsname.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>
#if defined(__GLIBC__) && !defined(__UCLIBC__)
#include <malloc.h>
#endif

namespace openfalcon {

namespace {

int64_t monotonicMs() {
    struct timespec ts{};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<int64_t>(ts.tv_sec) * 1000LL + ts.tv_nsec / 1000000LL;
}

size_t nextUtf8(const std::string &s, size_t pos) {
    if (pos >= s.size()) return s.size();
    unsigned char c = static_cast<unsigned char>(s[pos]);
    if (c < 0x80) return pos + 1;
    if ((c & 0xE0) == 0xC0) return std::min(s.size(), pos + 2);
    if ((c & 0xF0) == 0xE0) return std::min(s.size(), pos + 3);
    if ((c & 0xF8) == 0xF0) return std::min(s.size(), pos + 4);
    return pos + 1;
}

void popLastUtf8(std::string &s) {
    if (s.empty()) return;
    size_t i = s.size() - 1;
    while (i > 0 && (static_cast<unsigned char>(s[i]) & 0xC0) == 0x80) {
        --i;
    }
    s.erase(i);
}

void roundedRectPath(cairo_t *cr, double x, double y, double w, double h, double r) {
    if (w <= 0 || h <= 0) return;
    r = std::clamp(r, 0.0, std::min(w, h) * 0.5);
    if (r <= 0.5) {
        cairo_rectangle(cr, x, y, w, h);
        return;
    }
    const double deg = M_PI / 180.0;
    cairo_new_sub_path(cr);
    cairo_arc(cr, x + w - r, y + r, r, -90 * deg, 0 * deg);
    cairo_arc(cr, x + w - r, y + h - r, r, 0 * deg, 90 * deg);
    cairo_arc(cr, x + r, y + h - r, r, 90 * deg, 180 * deg);
    cairo_arc(cr, x + r, y + r, r, 180 * deg, 270 * deg);
    cairo_close_path(cr);
}

void roundedRectPath4(cairo_t *cr, double x, double y, double w, double h,
                      double tl, double tr, double br, double bl) {
    if (w <= 0 || h <= 0) return;
    tl = std::max(0.0, tl);
    tr = std::max(0.0, tr);
    br = std::max(0.0, br);
    bl = std::max(0.0, bl);
    double scale = 1.0;
    if (tl + tr > w && tl + tr > 0.0) scale = std::min(scale, w / (tl + tr));
    if (bl + br > w && bl + br > 0.0) scale = std::min(scale, w / (bl + br));
    if (tl + bl > h && tl + bl > 0.0) scale = std::min(scale, h / (tl + bl));
    if (tr + br > h && tr + br > 0.0) scale = std::min(scale, h / (tr + br));
    tl *= scale;
    tr *= scale;
    br *= scale;
    bl *= scale;
    if (tl <= 0.5 && tr <= 0.5 && br <= 0.5 && bl <= 0.5) {
        cairo_rectangle(cr, x, y, w, h);
        return;
    }
    const double deg = M_PI / 180.0;
    cairo_new_sub_path(cr);
    if (tr > 0.5) cairo_arc(cr, x + w - tr, y + tr, tr, -90 * deg, 0 * deg);
    else cairo_move_to(cr, x + w, y);
    if (br > 0.5) cairo_arc(cr, x + w - br, y + h - br, br, 0 * deg, 90 * deg);
    else cairo_line_to(cr, x + w, y + h);
    if (bl > 0.5) cairo_arc(cr, x + bl, y + h - bl, bl, 90 * deg, 180 * deg);
    else cairo_line_to(cr, x, y + h);
    if (tl > 0.5) cairo_arc(cr, x + tl, y + tl, tl, 180 * deg, 270 * deg);
    else cairo_line_to(cr, x, y);
    cairo_close_path(cr);
}

void nodeRoundedRectPath(cairo_t *cr, double x, double y, double w, double h,
                         const ComputedStyle &st, double inset = 0.0) {
    if (st.hasPerCornerRadius) {
        roundedRectPath4(cr, x, y, w, h,
                         std::max(0.0, static_cast<double>(st.borderRadiusTL) - inset),
                         std::max(0.0, static_cast<double>(st.borderRadiusTR) - inset),
                         std::max(0.0, static_cast<double>(st.borderRadiusBR) - inset),
                         std::max(0.0, static_cast<double>(st.borderRadiusBL) - inset));
    } else {
        roundedRectPath(cr, x, y, w, h,
                        std::max(0.0, static_cast<double>(st.borderRadius) - inset));
    }
}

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

bool isSyntheticKeepAwakePoint(const WlCairoWindow *win, double sx, double sy) {
    if (!win || !activeDeviceProfile().quirks.filterSyntheticKeepAwakeTap) return false;
    const double maxW = static_cast<double>(win->surfaceWidth());
    const double maxH = static_cast<double>(win->surfaceHeight());
    // Stock HAL yd_hal_tap() injects off-panel (1024,1024)/(1025,1025) evdev coordinates
    // to poke input-event-daemon; ignore them so they never corrupt real finger tracking.
    return sx < -64.0 || sy < -64.0 || sx > maxW + 64.0 || sy > maxH + 64.0;
}

#if defined(OF_DISPLAY_WAYLAND)
// Wayland C callbacks
void bufferRelease(void *data, struct wl_buffer * /*wl_buffer*/) {
    auto *buf = static_cast<ShmBuffer *>(data);
    buf->busy = false;
}

const struct wl_buffer_listener kBufferListener = {
    bufferRelease,
};

void wmBasePing(void * /*data*/, struct xdg_wm_base *wm_base, uint32_t serial) {
    xdg_wm_base_pong(wm_base, serial);
}

const struct xdg_wm_base_listener kWmBaseListener = {
    wmBasePing,
};

void xdgSurfaceConfigure(void *data, struct xdg_surface *xdg_surface, uint32_t serial) {
    xdg_surface_ack_configure(xdg_surface, serial);
    auto *win = static_cast<WlCairoWindow *>(data);
    win->setConfigured(true);
}

const struct xdg_surface_listener kXdgSurfaceListener = {
    xdgSurfaceConfigure,
};

void xdgToplevelConfigure(void * /*data*/, struct xdg_toplevel * /*toplevel*/,
                          int32_t /*w*/, int32_t /*h*/, struct wl_array * /*states*/) {}
void xdgToplevelClose(void * /*data*/, struct xdg_toplevel * /*toplevel*/) {}
void xdgToplevelConfigureBounds(void * /*data*/, struct xdg_toplevel * /*toplevel*/, int32_t, int32_t) {}
void xdgToplevelWmCapabilities(void * /*data*/, struct xdg_toplevel * /*toplevel*/, struct wl_array *) {}

const struct xdg_toplevel_listener kXdgToplevelListener = {
    xdgToplevelConfigure,
    xdgToplevelClose,
    xdgToplevelConfigureBounds,
    xdgToplevelWmCapabilities,
};

void pointerEnter(void *data, struct wl_pointer *, uint32_t, struct wl_surface *,
                  wl_fixed_t sx, wl_fixed_t sy) {
    auto *win = static_cast<WlCairoWindow *>(data);
    win->onSurfaceInput(TouchPhase::Move, wl_fixed_to_double(sx), wl_fixed_to_double(sy));
}
void pointerLeave(void *, struct wl_pointer *, uint32_t, struct wl_surface *) {}
void pointerMotion(void *data, struct wl_pointer *, uint32_t time, wl_fixed_t sx, wl_fixed_t sy) {
    auto *win = static_cast<WlCairoWindow *>(data);
    (void)time;
    win->onSurfaceInput(TouchPhase::Move, wl_fixed_to_double(sx), wl_fixed_to_double(sy), -1);
}
void pointerButton(void *data, struct wl_pointer *, uint32_t, uint32_t time, uint32_t button, uint32_t state) {
    if (button != BTN_LEFT) return;
    auto *win = static_cast<WlCairoWindow *>(data);
    (void)time;
    win->onSurfaceInput(state == WL_POINTER_BUTTON_STATE_PRESSED ? TouchPhase::Down : TouchPhase::Up,
                        -9999.0, -9999.0, -1);
}
void pointerAxis(void *, struct wl_pointer *, uint32_t, uint32_t, wl_fixed_t) {}
void pointerFrame(void *, struct wl_pointer *) {}
void pointerAxisSource(void *, struct wl_pointer *, uint32_t) {}
void pointerAxisStop(void *, struct wl_pointer *, uint32_t, uint32_t) {}
void pointerAxisDiscrete(void *, struct wl_pointer *, uint32_t, int32_t) {}

const struct wl_pointer_listener kPointerListener = {
    pointerEnter, pointerLeave, pointerMotion, pointerButton,
    pointerAxis, pointerFrame, pointerAxisSource, pointerAxisStop, pointerAxisDiscrete
};

void frameDone(void *data, struct wl_callback * /*cb*/, uint32_t /*time*/) {
    static_cast<WlCairoWindow *>(data)->onSurfaceFrameDone();
}

const struct wl_callback_listener kFrameListener = {
    frameDone,
};

struct TouchTracker {
    struct Slot {
        bool active = false;
        int32_t id = -1;
        double lastX = 0.0;
        double lastY = 0.0;
        uint32_t baseWlTime = 0;
        int64_t baseMonoMs = 0;
        int64_t lastEventMs = 0;
        int64_t synthHoldUntilMs = 0;
        bool hasTimeAnchor = false;
        bool downPending = false;
        bool motionPending = false;
        bool holdingSynthUp = false;

        int64_t anchorDownTime(uint32_t wlTime) {
            baseWlTime = wlTime;
            baseMonoMs = std::max<int64_t>(1, monotonicMs());
            lastEventMs = baseMonoMs;
            hasTimeAnchor = true;
            return lastEventMs;
        }

        int64_t mapWlTime(uint32_t wlTime) {
            if (!hasTimeAnchor) {
                return anchorDownTime(wlTime);
            }
            uint32_t delta = wlTime - baseWlTime;
            if (delta < 0x80000000u) {
                int64_t mapped = baseMonoMs + static_cast<int64_t>(delta);
                if (mapped > lastEventMs) lastEventMs = mapped;
            }
            return lastEventMs;
        }

        void reset() {
            active = false;
            id = -1;
            synthHoldUntilMs = 0;
            hasTimeAnchor = false;
            downPending = false;
            motionPending = false;
            holdingSynthUp = false;
        }
    };

    Slot slots[kOfMaxTouchSlots]{};

    int findSlotById(int32_t id) const {
        for (uint32_t i = 0; i < kOfMaxTouchSlots; ++i) {
            if (slots[i].active && !slots[i].holdingSynthUp && slots[i].id == id) return static_cast<int>(i);
        }
        return -1;
    }

    int findHeldSynthSlotNear(double sx, double sy, int64_t nowMs) const {
        for (uint32_t i = 0; i < kOfMaxTouchSlots; ++i) {
            const auto &s = slots[i];
            if (s.active && s.holdingSynthUp && nowMs <= s.synthHoldUntilMs &&
                std::hypot(sx - s.lastX, sy - s.lastY) <= 32.0) {
                return static_cast<int>(i);
            }
        }
        return -1;
    }

    int allocSlotForId(int32_t id) {
        int existing = findSlotById(id);
        if (existing >= 0) return existing;
        for (uint32_t i = 0; i < kOfMaxTouchSlots; ++i) {
            if (!slots[i].active) {
                slots[i].reset();
                slots[i].active = true;
                slots[i].id = id;
                return static_cast<int>(i);
            }
        }
        return -1;
    }

    bool anyActive() const {
        for (uint32_t i = 0; i < kOfMaxTouchSlots; ++i) {
            if (slots[i].active) return true;
        }
        return false;
    }

    void clear() {
        for (uint32_t i = 0; i < kOfMaxTouchSlots; ++i) {
            slots[i].reset();
        }
    }
};
static TouchTracker g_touch;

void touchDown(void *data, struct wl_touch *, uint32_t, uint32_t time, struct wl_surface *,
               int32_t id, wl_fixed_t x, wl_fixed_t y) {
    auto *win = static_cast<WlCairoWindow *>(data);
    double sx = wl_fixed_to_double(x);
    double sy = wl_fixed_to_double(y);
    if (isSyntheticKeepAwakePoint(win, sx, sy)) return;
    int64_t nowMs = std::max<int64_t>(1, monotonicMs());
    int heldSlot = g_touch.findHeldSynthSlotNear(sx, sy, nowMs);
    if (heldSlot >= 0) {
        auto &s = g_touch.slots[heldSlot];
        s.id = id;
        s.holdingSynthUp = false;
        s.synthHoldUntilMs = 0;
        s.lastX = sx;
        s.lastY = sy;
        s.mapWlTime(time);
        s.motionPending = true;
        return;
    }
    int slotIdx = g_touch.allocSlotForId(id);
    if (slotIdx < 0) return;
    auto &s = g_touch.slots[slotIdx];
    s.lastX = sx;
    s.lastY = sy;
    s.anchorDownTime(time);
    s.downPending = true;
    s.motionPending = false;
}

void touchUp(void *data, struct wl_touch *, uint32_t, uint32_t time, int32_t id) {
    int slotIdx = g_touch.findSlotById(id);
    if (slotIdx < 0) return;
    auto &s = g_touch.slots[slotIdx];
    int64_t nowMs = std::max<int64_t>(1, monotonicMs());
    if (!s.downPending && s.synthHoldUntilMs > 0 && nowMs <= s.synthHoldUntilMs) {
        s.mapWlTime(time);
        s.holdingSynthUp = true;
        s.id = -1;
        s.motionPending = false;
        s.synthHoldUntilMs = nowMs + 55;
        return;
    }
    bool needDown = s.downPending;
    double lx = s.lastX;
    double ly = s.lastY;
    int64_t downMs = s.baseMonoMs;
    int64_t upMs = s.mapWlTime(time);
    s.reset();
    auto *win = static_cast<WlCairoWindow *>(data);
    if (needDown) {
        win->onSurfaceInput(TouchPhase::Down, lx, ly, downMs, static_cast<uint32_t>(slotIdx));
    }
    win->onSurfaceInput(TouchPhase::Up, lx, ly, upMs, static_cast<uint32_t>(slotIdx));
}

void touchMotion(void *data, struct wl_touch *, uint32_t time, int32_t id, wl_fixed_t x, wl_fixed_t y) {
    auto *win = static_cast<WlCairoWindow *>(data);
    int slotIdx = g_touch.findSlotById(id);
    if (slotIdx < 0) return;
    double sx = wl_fixed_to_double(x);
    double sy = wl_fixed_to_double(y);
    if (isSyntheticKeepAwakePoint(win, sx, sy)) {
        g_touch.slots[slotIdx].synthHoldUntilMs = std::max<int64_t>(1, monotonicMs()) + 140;
        return;
    }
    auto &s = g_touch.slots[slotIdx];
    s.synthHoldUntilMs = 0;
    s.lastX = sx;
    s.lastY = sy;
    s.mapWlTime(time);
    if (!s.downPending) {
        s.motionPending = true;
    }
}

void touchFrame(void *data, struct wl_touch *) {
    auto *win = static_cast<WlCairoWindow *>(data);
    for (uint32_t i = 0; i < kOfMaxTouchSlots; ++i) {
        auto &s = g_touch.slots[i];
        if (!s.active) continue;
        if (s.downPending) {
            s.downPending = false;
            s.motionPending = false;
            win->onSurfaceInput(TouchPhase::Down, s.lastX, s.lastY, s.lastEventMs, i);
        } else if (s.motionPending) {
            s.motionPending = false;
            win->onSurfaceInput(TouchPhase::Move, s.lastX, s.lastY, s.lastEventMs, i);
        }
    }
}

void touchCancel(void *data, struct wl_touch *) {
    auto *win = static_cast<WlCairoWindow *>(data);
    for (uint32_t i = 0; i < kOfMaxTouchSlots; ++i) {
        auto &s = g_touch.slots[i];
        if (!s.active) continue;
        bool hadDeliveredDown = !s.downPending;
        double lx = s.lastX;
        double ly = s.lastY;
        int64_t evMs = s.lastEventMs;
        s.reset();
        if (hadDeliveredDown) {
            win->onSurfaceInput(TouchPhase::Cancel, lx, ly, evMs, i);
        }
    }
}
void touchShape(void *, struct wl_touch *, int32_t, wl_fixed_t, wl_fixed_t) {}
void touchOrientation(void *, struct wl_touch *, int32_t, wl_fixed_t) {}

const struct wl_touch_listener kTouchListener = {
    touchDown, touchUp, touchMotion, touchFrame, touchCancel, touchShape, touchOrientation
};

void seatCapabilities(void *data, struct wl_seat *, uint32_t caps) {
    static_cast<WlCairoWindow *>(data)->onSeatCapabilities(caps);
}
void seatName(void *, struct wl_seat *, const char *) {}

const struct wl_seat_listener kSeatListener = {
    seatCapabilities, seatName
};

void registryGlobal(void *data, struct wl_registry *, uint32_t name, const char *iface, uint32_t version) {
    static_cast<WlCairoWindow *>(data)->onGlobal(name, iface, version);
}
void registryGlobalRemove(void *, struct wl_registry *, uint32_t) {}

const struct wl_registry_listener kRegistryListener = {
    registryGlobal, registryGlobalRemove
};
#endif // OF_DISPLAY_WAYLAND

} // namespace

WlCairoWindow::WlCairoWindow() {
    mMeasureSurface = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, 16, 16);
    mMeasureCr = cairo_create(mMeasureSurface);
    mIme = std::make_unique<ime::ImeController>();
}

WlCairoWindow::~WlCairoWindow() {
    if (mDownloadState) {
        std::vector<CompletedImageDecode> leftover;
        {
            std::lock_guard<std::mutex> lk(mDownloadState->mtx);
            mDownloadState->windowAlive = false;
            ++mDownloadState->cacheEpoch;
            leftover.swap(mDownloadState->completedDecodes);
            mDownloadState->hasCompletedDecodes.store(false, std::memory_order_release);
        }
        for (auto &d : leftover) {
            if (d.surface) cairo_surface_destroy(d.surface);
        }
    }
    shutdown();
    trimImageCache();
    if (mMeasureCr) {
        cairo_destroy(mMeasureCr);
        mMeasureCr = nullptr;
    }
    if (mMeasureSurface) {
        cairo_surface_destroy(mMeasureSurface);
        mMeasureSurface = nullptr;
    }
}

void WlCairoWindow::onGlobal(uint32_t name, const char *interface, uint32_t version) {
#if defined(OF_DISPLAY_WAYLAND)
    if (strcmp(interface, wl_compositor_interface.name) == 0) {
        mCompositor = static_cast<wl_compositor *>(
            wl_registry_bind(mRegistry, name, &wl_compositor_interface, std::min(version, 4u)));
    } else if (strcmp(interface, wl_shm_interface.name) == 0) {
        mShm = static_cast<wl_shm *>(
            wl_registry_bind(mRegistry, name, &wl_shm_interface, 1));
    } else if (strcmp(interface, xdg_wm_base_interface.name) == 0) {
        mWmBase = static_cast<xdg_wm_base *>(
            wl_registry_bind(mRegistry, name, &xdg_wm_base_interface, std::min(version, 2u)));
        xdg_wm_base_add_listener(mWmBase, &kWmBaseListener, this);
    } else if (strcmp(interface, wl_seat_interface.name) == 0) {
        mSeat = static_cast<wl_seat *>(
            wl_registry_bind(mRegistry, name, &wl_seat_interface, std::min(version, 5u)));
        wl_seat_add_listener(mSeat, &kSeatListener, this);
    }
#else
    (void)name;
    (void)interface;
    (void)version;
#endif
}

void WlCairoWindow::onSeatCapabilities(uint32_t caps) {
#if defined(OF_DISPLAY_WAYLAND)
    if (!(caps & WL_SEAT_CAPABILITY_TOUCH) && g_touch.anyActive()) {
        for (uint32_t i = 0; i < kOfMaxTouchSlots; ++i) {
            auto &s = g_touch.slots[i];
            if (!s.active) continue;
            bool hadDeliveredDown = !s.downPending;
            double lx = s.lastX;
            double ly = s.lastY;
            int64_t evMs = s.lastEventMs;
            s.reset();
            if (hadDeliveredDown) {
                onSurfaceInput(TouchPhase::Cancel, lx, ly, evMs, i);
            }
        }
    }
    if ((caps & WL_SEAT_CAPABILITY_TOUCH) && !mTouch) {
        mTouch = wl_seat_get_touch(mSeat);
        wl_touch_add_listener(mTouch, &kTouchListener, this);
        closeWaylandEvdevFallback();
    }
    if ((caps & WL_SEAT_CAPABILITY_POINTER) && !mPointer) {
        mPointer = wl_seat_get_pointer(mSeat);
        wl_pointer_add_listener(mPointer, &kPointerListener, this);
    }
#else
    (void)caps;
#endif
}

void WlCairoWindow::onSurfaceInput(TouchPhase phase, double sx, double sy, int64_t eventTimeMs, uint32_t pointerSlot) {
    if (pointerSlot >= kOfMaxTouchSlots) return;
    if (pointerSlot == 0) {
        if (sx > -9000.0) {
            if (isSyntheticKeepAwakePoint(this, sx, sy)) {
                return;
            }
            mPointerX = sx;
            mPointerY = sy;
        } else {
            sx = mPointerX;
            sy = mPointerY;
            if (phase == TouchPhase::Down) mPointerDown = true;
            else if (phase == TouchPhase::Up || phase == TouchPhase::Cancel) mPointerDown = false;
        }
#if defined(OF_DISPLAY_WAYLAND)
        if (phase == TouchPhase::Move && sx > -9000.0 && !g_touch.anyActive() && !mPointerDown && !mWlTouchDown) {
            return; // hover without button/touch held
        }
#endif
    } else if (sx <= -9000.0 || isSyntheticKeepAwakePoint(this, sx, sy)) {
        return;
    }

    float rawX = static_cast<float>(sx);
    float rawY = static_cast<float>(sy);
    if (mRotate180) {
        rawX = static_cast<float>(mBufW - 1) - rawX;
        rawY = static_cast<float>(mBufH - 1) - rawY;
    }
    float lx = rawX;
    float ly = rawY - static_cast<float>(mStripMode ? mOffsetY : 0);
    injectLogicalTouch(phase, lx, ly, eventTimeMs, pointerSlot);
}

void WlCairoWindow::injectLogicalTouch(TouchPhase phase, float lx, float ly, int64_t eventTimeMs, uint32_t pointerSlot) {
    if (pointerSlot >= kOfMaxTouchSlots) return;
    lx = std::clamp(lx, 0.0f, static_cast<float>(mLogicalW - 1));
    ly = std::clamp(ly, 0.0f, static_cast<float>(mLogicalH - 1));
    int64_t resolvedMs = (eventTimeMs > 0) ? eventTimeMs : monotonicMs();
    if (pointerSlot == 0) {
        mHasLastTouch = true;
        mLastTouchLx = lx;
        mLastTouchLy = ly;
        mLastTouchPhase = phase;
        mLastTouchMs = resolvedMs;
        if (mTouchDiagOverlay) mDirty = true;

        if (mPreTouchCb && !mPreTouchCb(phase)) {
            return;
        }
    }

    if (mPowerMenu.active) {
        if (pointerSlot == 0) handlePowerMenuTouch(phase, lx, ly);
        return;
    }
    if (mIntentChooser.active) {
        if (pointerSlot == 0) handleIntentChooserTouch(phase, lx, ly);
        return;
    }
    if (isImeActive()) {
        if (pointerSlot == 0) handleImeTouch(phase, lx, ly);
        return;
    }
    if (pointerSlot == 0 && handleHeadsUpTouch(phase, lx, ly)) {
        return;
    }
    if (mTouchCb) {
        mTouchCb(phase, lx, ly, resolvedMs, pointerSlot);
    }
}

#if defined(OF_DISPLAY_WAYLAND)
bool WlCairoWindow::createShmBuffer(ShmBuffer &buf, int w, int h) {
    buf.width = w;
    buf.height = h;
    buf.stride = w * 4;
    buf.size = static_cast<size_t>(buf.stride) * static_cast<size_t>(h);

    int fd = memfd_create("openfalcon-shm", MFD_CLOEXEC);
    if (fd < 0) return false;
    if (ftruncate(fd, static_cast<off_t>(buf.size)) != 0) {
        close(fd);
        return false;
    }
    buf.data = mmap(nullptr, buf.size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (buf.data == MAP_FAILED) {
        buf.data = nullptr;
        close(fd);
        return false;
    }
    memset(buf.data, 0, buf.size);

    struct wl_shm_pool *pool = wl_shm_create_pool(mShm, fd, static_cast<int32_t>(buf.size));
    buf.buffer = wl_shm_pool_create_buffer(pool, 0, w, h, buf.stride, WL_SHM_FORMAT_ARGB8888);
    wl_shm_pool_destroy(pool);
    close(fd);

    wl_buffer_add_listener(buf.buffer, &kBufferListener, &buf);
    buf.cairoSurface = cairo_image_surface_create_for_data(
        static_cast<unsigned char *>(buf.data), CAIRO_FORMAT_ARGB32, w, h, buf.stride);
    return true;
}

void WlCairoWindow::destroyShmBuffer(ShmBuffer &buf) {
    if (buf.cairoSurface) {
        cairo_surface_destroy(buf.cairoSurface);
        buf.cairoSurface = nullptr;
    }
    if (buf.buffer) {
        wl_buffer_destroy(buf.buffer);
        buf.buffer = nullptr;
    }
    if (buf.data) {
        munmap(buf.data, buf.size);
        buf.data = nullptr;
    }
}
#endif

#if defined(OF_DISPLAY_WAYLAND)
namespace {

bool wlTestBit(const unsigned long *bits, int bit) {
    constexpr int kBits = static_cast<int>(sizeof(unsigned long) * 8);
    return (bits[bit / kBits] & (1UL << (bit % kBits))) != 0;
}

std::string findWlTouchEvdevPath(const std::string &configuredPath) {
    if (!configuredPath.empty() && access(configuredPath.c_str(), R_OK) == 0) {
        return configuredPath;
    }
    for (const char *cand : {
             "/dev/input/by-path/sitronix_ts_spi",
             "/dev/input/by-path/platform-4020000.i2c-event",
             "/dev/input/by-path/platform-ffa00000.i2c-event",
             "/dev/input/by-path/axs_ts",
             "/dev/input/touchscreen0"}) {
        if (access(cand, R_OK) == 0) return cand;
    }
    DIR *dir = opendir("/dev/input");
    if (!dir) return {};
    std::string fallback;
    struct dirent *ent = nullptr;
    while ((ent = readdir(dir)) != nullptr) {
        if (strncmp(ent->d_name, "event", 5) != 0) continue;
        std::string p = std::string("/dev/input/") + ent->d_name;
        int fd = open(p.c_str(), O_RDONLY | O_NONBLOCK | O_CLOEXEC);
        if (fd < 0) continue;
        unsigned long evBits[(EV_MAX + sizeof(unsigned long) * 8) / (sizeof(unsigned long) * 8)]{};
        unsigned long absBits[(ABS_MAX + sizeof(unsigned long) * 8) / (sizeof(unsigned long) * 8)]{};
        if (ioctl(fd, EVIOCGBIT(0, sizeof(evBits)), evBits) >= 0 && wlTestBit(evBits, EV_ABS) &&
            ioctl(fd, EVIOCGBIT(EV_ABS, sizeof(absBits)), absBits) >= 0) {
            if (wlTestBit(absBits, ABS_MT_POSITION_X) && wlTestBit(absBits, ABS_MT_POSITION_Y)) {
                close(fd);
                closedir(dir);
                return p;
            }
            if (fallback.empty() && wlTestBit(absBits, ABS_X) && wlTestBit(absBits, ABS_Y)) {
                fallback = p;
            }
        }
        close(fd);
    }
    closedir(dir);
    return fallback;
}

std::string trimAsciiWhitespace(const std::string &s) {
    size_t a = 0;
    while (a < s.size() && (s[a] == ' ' || s[a] == '\t' || s[a] == '\r' || s[a] == '\n')) ++a;
    size_t b = s.size();
    while (b > a && (s[b - 1] == ' ' || s[b - 1] == '\t' || s[b - 1] == '\r' || s[b - 1] == '\n')) --b;
    return s.substr(a, b - a);
}

std::string readSmallSysfsText(const char *path) {
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return {};
    char buf[256]{};
    ssize_t n = read(fd, buf, sizeof(buf) - 1);
    close(fd);
    if (n <= 0) return {};
    buf[n] = '\0';
    return trimAsciiWhitespace(std::string(buf));
}

std::string readDtSmallText(const char *path) {
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return {};
    char buf[256]{};
    ssize_t n = read(fd, buf, sizeof(buf) - 1);
    close(fd);
    if (n <= 0) return {};
    for (ssize_t i = 0; i < n; ++i) {
        if (buf[i] == '\0') buf[i] = ' ';
    }
    buf[n] = '\0';
    return trimAsciiWhitespace(std::string(buf));
}

bool isDtGpuNodeAvailable() {
    if (access("/proc/device-tree/gpu@ff320000", F_OK) != 0) {
        return true;
    }
    std::string status = readDtSmallText("/proc/device-tree/gpu@ff320000/status");
    if (status.empty()) {
        return true;
    }
    return status == "okay" || status == "ok";
}

bool isLowerHex16(const std::string &s) {
    if (s.size() != 16) return false;
    for (char c : s) {
        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) return false;
    }
    return true;
}

bool isKernelModuleLoaded(const char *modName) {
    if (!modName || !modName[0]) return false;
    return access((std::string("/sys/module/") + modName).c_str(), F_OK) == 0;
}

bool loadKernelModuleFile(const std::string &koPath, const char *params, const char *modName) {
    int fd = open(koPath.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        fprintf(stderr, "[OpenFalcon/GPU] Cannot open %s: %s\n", koPath.c_str(), strerror(errno));
        return false;
    }
    int rc = static_cast<int>(syscall(SYS_finit_module, fd, params ? params : "", 0));
    int err = errno;
    close(fd);
    if (rc != 0 && err == EEXIST && isKernelModuleLoaded(modName)) {
        fprintf(stderr, "[OpenFalcon/GPU] Loaded kernel module %s (already loaded)\n", modName);
        return true;
    }
    if (rc != 0) {
        fprintf(stderr, "[OpenFalcon/GPU] finit_module(%s, '%s') failed: %s\n",
                modName, params ? params : "", strerror(err));
        return false;
    }
    fprintf(stderr, "[OpenFalcon/GPU] Loaded kernel module %s\n", modName);
    return true;
}

void killStaleSelfWestonProcesses(const std::string &westonBin, const std::string &sockArg) {
    const pid_t selfPid = getpid();
    DIR *procDir = opendir("/proc");
    if (!procDir) return;
    std::vector<pid_t> stale;
    struct dirent *ent = nullptr;
    while ((ent = readdir(procDir)) != nullptr) {
        if (ent->d_name[0] < '1' || ent->d_name[0] > '9') continue;
        pid_t pid = static_cast<pid_t>(std::atoi(ent->d_name));
        if (pid <= 1 || pid == selfPid) continue;
        std::string cmdPath = std::string("/proc/") + ent->d_name + "/cmdline";
        int fd = open(cmdPath.c_str(), O_RDONLY | O_CLOEXEC);
        if (fd < 0) continue;
        char buf[1024]{};
        ssize_t n = read(fd, buf, sizeof(buf) - 1);
        close(fd);
        if (n <= 0) continue;
        for (ssize_t i = 0; i < n; ++i) {
            if (buf[i] == '\0') buf[i] = ' ';
        }
        std::string cmd(buf, static_cast<size_t>(n));
        if (cmd.find(westonBin) != std::string::npos || cmd.find(sockArg) != std::string::npos) {
            stale.push_back(pid);
        }
    }
    closedir(procDir);
    if (stale.empty()) return;

    for (pid_t pid : stale) {
        fprintf(stderr, "[OpenFalcon/Weston] Stopping stale self-managed weston pid=%d\n", static_cast<int>(pid));
        kill(pid, SIGTERM);
    }
    for (int i = 0; i < 15; ++i) {
        bool anyAlive = false;
        for (pid_t pid : stale) {
            if (kill(pid, 0) == 0) {
                anyAlive = true;
                break;
            }
        }
        if (!anyAlive) return;
        usleep(20000);
    }
    for (pid_t pid : stale) {
        if (kill(pid, 0) == 0) {
            kill(pid, SIGKILL);
        }
    }
    usleep(50000);
}

std::string trimTrailingSlashes(std::string p) {
    while (p.size() > 1 && p.back() == '/') p.pop_back();
    return p;
}

std::string canonicalizeGpuRoot(const std::string &cand) {
    if (cand.empty()) return {};
    if (char *rp = realpath(cand.c_str(), nullptr)) {
        std::string resolved(rp);
        free(rp);
        return trimTrailingSlashes(std::move(resolved));
    }
    return trimTrailingSlashes(cand);
}

std::string discoverFirstBacklightBrightnessPath() {
    if (::access("/sys/class/backlight/backlight/brightness", F_OK) == 0) {
        return "/sys/class/backlight/backlight/brightness";
    }
    if (DIR *d = ::opendir("/sys/class/backlight")) {
        struct dirent *ent = nullptr;
        while ((ent = ::readdir(d)) != nullptr) {
            if (ent->d_name[0] == '.') continue;
            std::string cand = std::string("/sys/class/backlight/") + ent->d_name + "/brightness";
            if (::access(cand.c_str(), F_OK) == 0) {
                ::closedir(d);
                return cand;
            }
        }
        ::closedir(d);
    }
    return "/sys/class/backlight/backlight/brightness";
}

std::string detectConnectedDrmOutputName(const std::string &drmCard) {
    const std::string prefix = (drmCard.empty() ? std::string("card0") : drmCard) + "-";
    if (DIR *d = ::opendir("/sys/class/drm")) {
        struct dirent *ent = nullptr;
        while ((ent = ::readdir(d)) != nullptr) {
            if (ent->d_name[0] == '.') continue;
            std::string nm(ent->d_name);
            if (nm.rfind(prefix, 0) != 0) continue;
            std::string st = readSmallSysfsText((std::string("/sys/class/drm/") + nm + "/status").c_str());
            if (st.rfind("connected", 0) == 0) {
                ::closedir(d);
                return nm.substr(prefix.size());
            }
        }
        ::closedir(d);
    }
    return "DSI-1";
}

std::string resolveSelfWestonGpuRoot() {
    if (const char *envRoot = getenv("OPENFALCON_GPU_RUNTIME"); envRoot && envRoot[0]) {
        return trimTrailingSlashes(std::string(envRoot));
    }
    Dl_info dli{};
    if (dladdr(reinterpret_cast<const void *>(&resolveSelfWestonGpuRoot), &dli) != 0 &&
        dli.dli_fname && dli.dli_fname[0]) {
        std::string fname(dli.dli_fname);
        size_t sl = fname.rfind('/');
        if (sl != std::string::npos) {
            std::string soDir = fname.substr(0, sl);
            for (const std::string &cand : {soDir + "/../gpu-runtime", soDir + "/gpu-runtime"}) {
                if (access((cand + "/bin/weston").c_str(), F_OK) == 0) {
                    return canonicalizeGpuRoot(cand);
                }
            }
        }
    }
    const std::string rootGpu = openfalcon::resolveOpenFalconRootDir() + "/gpu-runtime";
    for (const std::string &fallback : {
             rootGpu,
             std::string("/userdisk/openfalcon/gpu-runtime"),
             std::string("/userdata/openfalcon/gpu-runtime"),
         }) {
        if (access((fallback + "/bin/weston").c_str(), F_OK) == 0) {
            return canonicalizeGpuRoot(fallback);
        }
    }
    return rootGpu;
}

} // namespace

bool WlCairoWindow::bootstrapSelfManagedWeston(int bufW, int bufH) {
    std::string gpuRoot = resolveSelfWestonGpuRoot();

    const std::string westonBin = gpuRoot + "/bin/weston";
    if (access(westonBin.c_str(), F_OK) != 0) {
        return false;
    }
    // Existing of-agent OTA unpackers mark bin/* as 0755, but gpu-runtime/bin/weston may be 0644; self-heal here.
    if (access(westonBin.c_str(), X_OK) != 0) {
        (void)chmod(westonBin.c_str(), 0755);
    }
    if (access(westonBin.c_str(), X_OK) != 0) {
        return false;
    }

    const auto &prof = activeDeviceProfile();

    // 1. Ensure Mali Bifrost kernel driver (/dev/mali0) & system DMA heap (/dev/dma_heap/system) are active
    struct utsname uts{};
    std::string krel = (uname(&uts) == 0 && uts.release[0]) ? std::string(uts.release) : std::string("5.10.160");
    std::string modDir = gpuRoot + "/modules/" + krel;
    struct stat mst{};
    if ((stat(modDir.c_str(), &mst) != 0 || !S_ISDIR(mst.st_mode)) &&
        krel.rfind("5.10.160", 0) == 0) {
        modDir = gpuRoot + "/modules/5.10.160";
    }

    const bool hasFwMali = (::access("/usr/lib/libmali.so.1", R_OK) == 0);
    const bool isY021FwGpu =
        (prof.effectiveGpuBootstrapPolicy() == GpuBootstrapPolicy::PreloadedFwMali && hasFwMali);

    if (!isY021FwGpu && access("/dev/mali0", R_OK | W_OK) != 0) {
        if (access("/sys/module/pen_gpu_power", F_OK) != 0) {
            if (!loadKernelModuleFile(modDir + "/pen_gpu_power.ko", "", "pen_gpu_power")) {
                return false;
            }
        }
        std::string trial = "6f70656e66616c63";
        if (!isKernelModuleLoaded("pen_gpu_platform")) {
            const bool hasGpuPlatformDev = (access("/sys/bus/platform/devices/ff320000.gpu", F_OK) == 0);
            const bool preferAdmitEnabled = isDtGpuNodeAvailable() || hasGpuPlatformDev;
            const char *primaryAdmit = preferAdmitEnabled ? "admit_enabled=1" : "admit_disabled=1";
            const char *fallbackAdmit = preferAdmitEnabled ? "admit_disabled=1" : "admit_enabled=1";
            std::string primaryParams = std::string(primaryAdmit) + " trial=" + trial;
            if (!loadKernelModuleFile(modDir + "/pen_gpu_platform.ko", primaryParams.c_str(), "pen_gpu_platform")) {
                if (!isKernelModuleLoaded("pen_gpu_platform")) {
                    std::string fallbackParams = std::string(fallbackAdmit) + " trial=" + trial;
                    if (!loadKernelModuleFile(modDir + "/pen_gpu_platform.ko", fallbackParams.c_str(), "pen_gpu_platform")) {
                        return false;
                    }
                }
            }
        } else {
            std::string ov = readSmallSysfsText("/sys/bus/platform/devices/ff320000.gpu/driver_override");
            const std::string prefix = "pen-gpu-hold-";
            if (ov.rfind(prefix, 0) == 0) {
                std::string tok = ov.substr(prefix.size());
                if (isLowerHex16(tok)) {
                    trial = tok;
                }
            } else {
                std::string paramTrial = readSmallSysfsText("/sys/module/pen_gpu_platform/parameters/trial");
                if (isLowerHex16(paramTrial)) {
                    trial = paramTrial;
                }
            }
        }
        if (access("/sys/module/bifrost_kbase", F_OK) != 0) {
            std::string kbaseParams = "pen_platform_trial=" + trial;
            if (!loadKernelModuleFile(modDir + "/bifrost_kbase.ko", kbaseParams.c_str(), "bifrost_kbase")) {
                return false;
            }
        }
        for (int i = 0; i < 50; ++i) {
            if (access("/dev/mali0", R_OK | W_OK) == 0) break;
            usleep(20000);
        }
        if (access("/dev/mali0", R_OK | W_OK) != 0) {
            fprintf(stderr, "[OpenFalcon/GPU] Timed out waiting for /dev/mali0\n");
            return false;
        }
    }

    const bool useFirmwareMali =
        isY021FwGpu ||
        (hasFwMali && ::access("/sys/module/pen_gpu_platform", F_OK) != 0);

    if (!useFirmwareMali && access("/dev/dma_heap/system", R_OK | W_OK) != 0) {
        if (access("/sys/module/pen_system_heap", F_OK) != 0) {
            (void)loadKernelModuleFile(modDir + "/pen_system_heap.ko", "", "pen_system_heap");
        }
        for (int i = 0; i < 25; ++i) {
            if (access("/dev/dma_heap/system", R_OK | W_OK) == 0) break;
            usleep(10000);
        }
        if (access("/dev/dma_heap/system", R_OK | W_OK) != 0) {
            fprintf(stderr, "[OpenFalcon/GPU] Warning: /dev/dma_heap/system unavailable after pen_system_heap load\n");
        }
    }

    // 2. Wake stock panel backlight if off so initial DRM/KMS mode probe succeeds cleanly
    if (access("/usr/bin/hal-screen", X_OK) == 0) {
        const std::string blPath =
            !prof.hal.backlightPath.empty() ? prof.hal.backlightPath : discoverFirstBacklightBrightnessPath();
        std::string bl = readSmallSysfsText(blPath.c_str());
        if (bl == "0") {
            (void)system("/usr/bin/hal-screen on >/dev/null 2>&1");
            usleep(60000);
        }
    }

    // 3. Reap any stale self-managed weston still holding DRM card
    const std::string sockName = "wayland-of-0";
    killStaleSelfWestonProcesses(westonBin, "--socket=" + sockName);

    const std::string runtimeDir = "/tmp/of-wayland";
    mkdir(runtimeDir.c_str(), 0700);
    chmod(runtimeDir.c_str(), 0700);
    const std::string sockPath = runtimeDir + "/" + sockName;
    unlink(sockPath.c_str());
    unlink((sockPath + ".lock").c_str());

    int rot = ((prof.display.panelRotation % 360) + 360) % 360;
    std::string transform = "normal";
    // KmsDisplayBackend's 270 deg CW (dx=sy, dy=W-1-sx) corresponds to Weston's WL_OUTPUT_TRANSFORM_90.
    if (rot == 270) transform = "rotate-90";
    else if (rot == 90) transform = "rotate-270";
    else if (rot == 180) transform = "rotate-180";
    if (const char *envTr = getenv("OPENFALCON_WESTON_TRANSFORM")) {
        if (envTr[0]) transform = envTr;
    }

    std::string drmCard = "card0";
    if (!prof.display.drmDevice.empty()) {
        size_t sl = prof.display.drmDevice.rfind('/');
        drmCard = (sl != std::string::npos) ? prof.display.drmDevice.substr(sl + 1) : prof.display.drmDevice;
    }
    const std::string outName = detectConnectedDrmOutputName(drmCard);

    const std::string cfgPath = runtimeDir + "/weston.ini";
    if (FILE *fp = fopen(cfgPath.c_str(), "wb")) {
        fprintf(fp,
                "[core]\n"
                "idle-time=0\n"
                "require-input=false\n\n"
                "[output]\n"
                "name=%s\n"
                "mode=current\n"
                "transform=%s\n",
                outName.c_str(),
                transform.c_str());
        fclose(fp);
    }

    const std::string westonLogPath = openfalcon::resolveOpenFalconRootDir() + "/logs/weston.log";

    const pid_t parentPid = getpid();
    const pid_t pid = fork();
    if (pid < 0) {
        fprintf(stderr, "[OpenFalcon/Weston] fork failed: %s\n", strerror(errno));
        return false;
    }

    if (pid == 0) {
        prctl(PR_SET_PDEATHSIG, SIGKILL);
        if (getppid() != parentPid) _exit(1);

        int logFd = open(westonLogPath.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
        if (logFd < 0) {
            logFd = open((runtimeDir + "/weston.log").c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
        }
        if (logFd >= 0) {
            dup2(logFd, STDOUT_FILENO);
            dup2(logFd, STDERR_FILENO);
            if (logFd > STDERR_FILENO) close(logFd);
        }

        std::string ldPreload = gpuRoot + "/mali/lib/libpen-mali-gbm-compat.so:";
        std::string ldLibPath;
        if (useFirmwareMali) {
            if (::access("/usr/lib/libmali_hook.so.1", R_OK) == 0) {
                ldPreload += "/usr/lib/libmali_hook.so.1:";
            }
            ldPreload += "/usr/lib/libmali.so.1";
            for (const char* fwLib : {"/usr/lib/libgbm.so.1", "/usr/lib/libEGL.so.1", "/usr/lib/libGLESv2.so.2"}) {
                if (::access(fwLib, R_OK) == 0) {
                    ldPreload += ":";
                    ldPreload += fwLib;
                }
            }
            ldLibPath = gpuRoot + "/lib:/usr/lib:/lib";
        } else {
            ldPreload += gpuRoot + "/mali/lib/libmali.so.1";
            ldLibPath = gpuRoot + "/mali/lib:" + gpuRoot + "/lib:/usr/lib:/lib";
        }
        const std::string modMap =
            "drm-backend.so=" + gpuRoot + "/weston-modules/drm-backend.so;"
            "gl-renderer.so=" + gpuRoot + "/weston-modules/gl-renderer.so;"
            "pen-shell.so=" + gpuRoot + "/weston-modules/pen-shell.so";
        const std::string xkbRoot = gpuRoot + "/share/X11/xkb";

        char pwBuf[32], phBuf[32];
        snprintf(pwBuf, sizeof(pwBuf), "%d", bufW);
        snprintf(phBuf, sizeof(phBuf), "%d", bufH);

        setenv("XDG_RUNTIME_DIR", runtimeDir.c_str(), 1);
        setenv("LD_PRELOAD", ldPreload.c_str(), 1);
        setenv("LD_LIBRARY_PATH", ldLibPath.c_str(), 1);
        setenv("WESTON_MODULE_MAP", modMap.c_str(), 1);
        setenv("XKB_CONFIG_ROOT", xkbRoot.c_str(), 1);
        setenv("GBM_DRIVERS_PATH", "/dev/null", 1);
        setenv("LIBGL_DRIVERS_PATH", "/dev/null", 1);
        setenv("GBM_BACKENDS_PATH", "/dev/null", 1);
        setenv("__EGL_VENDOR_LIBRARY_DIRS", "/dev/null", 1);
        setenv("__EGL_VENDOR_LIBRARY_FILENAMES", "", 1);
        setenv("CHROMIUM_PANEL_WIDTH", pwBuf, 1);
        setenv("CHROMIUM_PANEL_HEIGHT", phBuf, 1);
        setenv("CHROMIUM_CONTENT_X", "0", 1);
        setenv("CHROMIUM_CONTENT_Y", "0", 1);

        const std::string drmArg = "--drm-device=" + drmCard;
        const std::string sockArg = "--socket=" + sockName;
        const std::string cfgArg = "--config=" + cfgPath;
        execl(westonBin.c_str(),
              "weston",
              "--backend=drm-backend.so",
              drmArg.c_str(),
              "--tty=1",
              "--continue-without-input",
              "--shell=pen-shell.so",
              "--idle-time=0",
              sockArg.c_str(),
              cfgArg.c_str(),
              static_cast<char *>(nullptr));
        _exit(127);
    }

    mSelfWestonPid = static_cast<int>(pid);
    mSelfManagedWestonActive = true;
    mSelfWestonRuntimeDir = runtimeDir;
    mSelfWestonSocketPath = sockPath;

    bool ready = false;
    for (int i = 0; i < 175; ++i) {
        int st = 0;
        pid_t w = waitpid(pid, &st, WNOHANG);
        if (w == pid) {
            fprintf(stderr, "[OpenFalcon/Weston] Self-managed weston exited early (status=%d)\n", st);
            mSelfWestonPid = -1;
            return false;
        }
        struct stat sb{};
        if (stat(sockPath.c_str(), &sb) == 0) {
            ready = true;
            break;
        }
        usleep(20000);
    }

    if (!ready) {
        fprintf(stderr, "[OpenFalcon/Weston] Timed out waiting for %s\n", sockPath.c_str());
        stopSelfManagedWeston();
        return false;
    }

    setenv("XDG_RUNTIME_DIR", runtimeDir.c_str(), 1);
    setenv("WAYLAND_DISPLAY", sockName.c_str(), 1);
    fprintf(stderr, "[OpenFalcon/Weston] Compositor ready pid=%d socket=%s (%dx%d %s)\n",
            mSelfWestonPid, sockPath.c_str(), bufW, bufH, transform.c_str());
    return true;
}

void WlCairoWindow::stopSelfManagedWeston() {
    if (mSelfWestonPid > 0) {
        pid_t pid = static_cast<pid_t>(mSelfWestonPid);
        mSelfWestonPid = -1;
        kill(pid, SIGTERM);
        bool reaped = false;
        for (int i = 0; i < 20; ++i) {
            int st = 0;
            pid_t w = waitpid(pid, &st, WNOHANG);
            if (w == pid || (w < 0 && errno == ECHILD)) {
                reaped = true;
                break;
            }
            usleep(20000);
        }
        if (!reaped) {
            kill(pid, SIGKILL);
            int st = 0;
            (void)waitpid(pid, &st, 0);
        }
    }
    if (!mSelfWestonSocketPath.empty()) {
        unlink(mSelfWestonSocketPath.c_str());
        unlink((mSelfWestonSocketPath + ".lock").c_str());
        mSelfWestonSocketPath.clear();
    }
}

void WlCairoWindow::closeWaylandEvdevFallback() {
    if (mWlEvdevFd >= 0) {
        close(mWlEvdevFd);
        mWlEvdevFd = -1;
    }
    for (uint32_t i = 0; i < kOfMaxTouchSlots; ++i) {
        mWlEvdevSlots[i] = WlEvdevSlotState{};
    }
    mWlTouchDown = false;
    mWlEvdevHasCoords = false;
    mWlEvdevSyntheticFrame = false;
}

void WlCairoWindow::initWaylandEvdevFallback() {
    if (mWlEvdevFd >= 0) return;
    const auto &prof = activeDeviceProfile();
    if (prof.display.touchDevice.empty() && mSelfWestonPid <= 0) {
        return;
    }
    std::string dev = findWlTouchEvdevPath(prof.display.touchDevice);
    if (dev.empty()) return;

    int fd = open(dev.c_str(), O_RDONLY | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) {
        fprintf(stderr, "[OpenFalcon/Wayland] Failed to open evdev touch fallback %s: %s\n",
                dev.c_str(), strerror(errno));
        return;
    }

    mWlEvdevFd = fd;
    mWlTpDirection = ((prof.display.tpDirection % 360) + 360) % 360;
    mWlTpXOffset = prof.display.tpXOffset;
    mWlTpYOffset = prof.display.tpYOffset;
    mWlFilterSyntheticTap = prof.quirks.filterSyntheticKeepAwakeTap;
    mWlEvdevSlot = 0;
    mWlTouchDown = false;
    mWlEvdevHasCoords = false;
    mWlEvdevSyntheticFrame = false;

    auto scaleInitAxis = [](int val, int minV, int maxV, int span, int tpOffset) -> int {
        if (maxV <= minV || span <= 1) return val;
        if (minV == 0 && (maxV == span || maxV + 1 == span)) return val;
        if (minV == 0 && tpOffset > 0 && (maxV + 1 >= span + tpOffset) &&
            (maxV + 1 <= span + tpOffset * 2 + 32)) {
            return val;
        }
        double norm = static_cast<double>(val - minV) / static_cast<double>(maxV - minV);
        return static_cast<int>(norm * static_cast<double>(span - 1) + 0.5);
    };
    const int xInitSpan = (mWlTpDirection == 90 || mWlTpDirection == 270) ? mBufH : mBufW;
    const int yInitSpan = (mWlTpDirection == 90 || mWlTpDirection == 270) ? mBufW : mBufH;

    auto isInitSynthetic = [&](int rawVal, int maxV, int span) -> bool {
        if (!mWlFilterSyntheticTap) return false;
        int limit = (maxV > 0) ? maxV : span;
        return limit > 0 && (rawVal > limit + 16 || (limit < 1000 && rawVal >= 1000));
    };

    struct input_absinfo absSlot{};
    if (ioctl(fd, EVIOCGABS(ABS_MT_SLOT), &absSlot) == 0 && absSlot.value >= 0) {
        mWlEvdevSlot = absSlot.value;
    }

    struct input_absinfo absX{}, absY{};
    if (ioctl(fd, EVIOCGABS(ABS_MT_POSITION_X), &absX) == 0 &&
        ioctl(fd, EVIOCGABS(ABS_MT_POSITION_Y), &absY) == 0 &&
        absX.maximum > absX.minimum && absY.maximum > absY.minimum) {
        mWlEvdevMinX = absX.minimum;
        mWlEvdevMaxX = absX.maximum;
        mWlEvdevMinY = absY.minimum;
        mWlEvdevMaxY = absY.maximum;
        mWlEvdevSlots[0].rawXIsSynthetic = isInitSynthetic(absX.value, mWlEvdevMaxX, xInitSpan);
        mWlEvdevSlots[0].rawYIsSynthetic = isInitSynthetic(absY.value, mWlEvdevMaxY, yInitSpan);
        if (!mWlEvdevSlots[0].rawXIsSynthetic) {
            mWlLastRawX = scaleInitAxis(absX.value, mWlEvdevMinX, mWlEvdevMaxX, xInitSpan, mWlTpXOffset);
            mWlEvdevSlots[0].lastRawX = mWlLastRawX;
        }
        if (!mWlEvdevSlots[0].rawYIsSynthetic) {
            mWlLastRawY = scaleInitAxis(absY.value, mWlEvdevMinY, mWlEvdevMaxY, yInitSpan, mWlTpYOffset);
            mWlEvdevSlots[0].lastRawY = mWlLastRawY;
        }
    } else if (ioctl(fd, EVIOCGABS(ABS_X), &absX) == 0 &&
               ioctl(fd, EVIOCGABS(ABS_Y), &absY) == 0 &&
               absX.maximum > absX.minimum && absY.maximum > absY.minimum) {
        mWlEvdevMinX = absX.minimum;
        mWlEvdevMaxX = absX.maximum;
        mWlEvdevMinY = absY.minimum;
        mWlEvdevMaxY = absY.maximum;
        mWlEvdevSlots[0].rawXIsSynthetic = isInitSynthetic(absX.value, mWlEvdevMaxX, xInitSpan);
        mWlEvdevSlots[0].rawYIsSynthetic = isInitSynthetic(absY.value, mWlEvdevMaxY, yInitSpan);
        if (!mWlEvdevSlots[0].rawXIsSynthetic) {
            mWlLastRawX = scaleInitAxis(absX.value, mWlEvdevMinX, mWlEvdevMaxX, xInitSpan, mWlTpXOffset);
            mWlEvdevSlots[0].lastRawX = mWlLastRawX;
        }
        if (!mWlEvdevSlots[0].rawYIsSynthetic) {
            mWlLastRawY = scaleInitAxis(absY.value, mWlEvdevMinY, mWlEvdevMaxY, yInitSpan, mWlTpYOffset);
            mWlEvdevSlots[0].lastRawY = mWlLastRawY;
        }
    }
    fprintf(stderr, "[OpenFalcon/Wayland] Direct evdev touch enabled: %s (fd=%d, tpDir=%d, range=[%d..%d]x[%d..%d])\n",
            dev.c_str(), mWlEvdevFd, mWlTpDirection, mWlEvdevMinX, mWlEvdevMaxX, mWlEvdevMinY, mWlEvdevMaxY);
}

void WlCairoWindow::emitMappedWaylandEvdevTouch(TouchPhase phase, int rawX, int rawY, int64_t eventTimeMs, uint32_t pointerSlot) {
    int x = rawX - mWlTpXOffset;
    int y = rawY - mWlTpYOffset;
    const int stripOffY = mStripMode ? mOffsetY : 0;
    const int contentW = (mLogicalW > 0) ? mLogicalW : mBufW;
    const int contentH = (mLogicalH > 0) ? mLogicalH : mBufH;
    double sx = 0.0;
    double sy = 0.0;
    switch (mWlTpDirection) {
        case 90:
            sx = static_cast<double>(y);
            sy = static_cast<double>(stripOffY + (contentH - 1 - x));
            break;
        case 180:
            sx = static_cast<double>(contentW - 1 - x);
            sy = static_cast<double>(stripOffY + (contentH - 1 - y));
            break;
        case 270:
            sx = static_cast<double>(mBufW - 1 - y);
            sy = static_cast<double>(stripOffY + x);
            break;
        default:
            sx = static_cast<double>(x);
            sy = static_cast<double>(stripOffY + y);
            break;
    }
    sx = std::clamp(sx, 0.0, static_cast<double>(std::max(1, mBufW) - 1));
    sy = std::clamp(sy, 0.0, static_cast<double>(std::max(1, mBufH) - 1));
    onSurfaceInput(phase, sx, sy, eventTimeMs, pointerSlot);
}

void WlCairoWindow::drainWaylandEvdevEvents() {
    if (mWlEvdevFd < 0) return;

    auto scaleAxis = [](int val, int minV, int maxV, int span, int tpOffset) -> int {
        if (maxV <= minV || span <= 1) return val;
        if (minV == 0 && (maxV == span || maxV + 1 == span)) return val;
        if (minV == 0 && tpOffset > 0 && (maxV + 1 >= span + tpOffset) &&
            (maxV + 1 <= span + tpOffset * 2 + 32)) {
            return val;
        }
        double norm = static_cast<double>(val - minV) / static_cast<double>(maxV - minV);
        return static_cast<int>(norm * static_cast<double>(span - 1) + 0.5);
    };

    const int xTargetSpan = (mWlTpDirection == 90 || mWlTpDirection == 270) ? mBufH : mBufW;
    const int yTargetSpan = (mWlTpDirection == 90 || mWlTpDirection == 270) ? mBufW : mBufH;

    auto isSyntheticTapCoord = [&](int rawVal, int maxV, int span) -> bool {
        if (!mWlFilterSyntheticTap) return false;
        int limit = (maxV > 0) ? maxV : span;
        return limit > 0 && (rawVal > limit + 16 || (limit < 1000 && rawVal >= 1000));
    };

    bool syncPendingDown[kOfMaxTouchSlots]{};
    bool explicitBtnTouchDown[kOfMaxTouchSlots]{};
    bool syncPendingUp[kOfMaxTouchSlots]{};
    bool frameHasSyntheticCoord[kOfMaxTouchSlots]{};
    bool havePendingMove[kOfMaxTouchSlots]{};
    int pendingMoveX[kOfMaxTouchSlots]{};
    int pendingMoveY[kOfMaxTouchSlots]{};
    int64_t pendingMoveMs[kOfMaxTouchSlots]{};
    for (uint32_t s = 0; s < kOfMaxTouchSlots; ++s) {
        if (s == 0 && !mWlEvdevSlots[0].hasExplicitMt) {
            mWlEvdevSlots[0].lastRawX = mWlLastRawX;
            mWlEvdevSlots[0].lastRawY = mWlLastRawY;
        }
        pendingMoveX[s] = mWlEvdevSlots[s].lastRawX;
        pendingMoveY[s] = mWlEvdevSlots[s].lastRawY;
    }

    struct input_event ev[64];
    for (;;) {
        ssize_t n = read(mWlEvdevFd, ev, sizeof(ev));
        if (n < 0) {
            if (errno == ENODEV) {
                closeWaylandEvdevFallback();
                return;
            }
            break;
        }
        if (n == 0) break;
        size_t count = static_cast<size_t>(n) / sizeof(struct input_event);
        for (size_t i = 0; i < count; ++i) {
            const auto &e = ev[i];
            if (e.type == EV_ABS) {
                if (e.code == ABS_MT_SLOT) {
                    mWlEvdevSlot = e.value;
                } else if (mWlEvdevSlot >= 0 && mWlEvdevSlot < static_cast<int>(kOfMaxTouchSlots)) {
                    uint32_t s = static_cast<uint32_t>(mWlEvdevSlot);
                    auto &st = mWlEvdevSlots[s];
                    if (e.code == ABS_MT_POSITION_X || (s == 0 && e.code == ABS_X)) {
                        if (isSyntheticTapCoord(e.value, mWlEvdevMaxX, xTargetSpan)) {
                            frameHasSyntheticCoord[s] = true;
                            st.syntheticFrame = true;
                            st.rawXIsSynthetic = true;
                        } else {
                            st.rawXIsSynthetic = false;
                            st.lastRawX = scaleAxis(e.value, mWlEvdevMinX, mWlEvdevMaxX, xTargetSpan, mWlTpXOffset);
                            st.hasCoords = true;
                            if (s == 0) mWlLastRawX = st.lastRawX;
                        }
                    } else if (e.code == ABS_MT_POSITION_Y || (s == 0 && e.code == ABS_Y)) {
                        if (isSyntheticTapCoord(e.value, mWlEvdevMaxY, yTargetSpan)) {
                            frameHasSyntheticCoord[s] = true;
                            st.syntheticFrame = true;
                            st.rawYIsSynthetic = true;
                        } else {
                            st.rawYIsSynthetic = false;
                            st.lastRawY = scaleAxis(e.value, mWlEvdevMinY, mWlEvdevMaxY, yTargetSpan, mWlTpYOffset);
                            st.hasCoords = true;
                            if (s == 0) mWlLastRawY = st.lastRawY;
                        }
                    } else if (e.code == ABS_MT_TRACKING_ID) {
                        st.hasExplicitMt = true;
                        if (e.value >= 0) syncPendingDown[s] = true;
                        else syncPendingUp[s] = true;
                    }
                }
            } else if (e.type == EV_KEY && e.code == BTN_TOUCH) {
                if (e.value != 0) {
                    if (!mWlEvdevSlots[0].hasExplicitMt) {
                        syncPendingDown[0] = true;
                        explicitBtnTouchDown[0] = true;
                    }
                } else {
                    for (uint32_t s = 0; s < kOfMaxTouchSlots; ++s) {
                        if (mWlEvdevSlots[s].down) syncPendingUp[s] = true;
                    }
                }
            } else if (e.type == EV_SYN && e.code == SYN_REPORT) {
                int64_t evMs = monotonicMs();
                for (uint32_t s = 0; s < kOfMaxTouchSlots; ++s) {
                    auto &st = mWlEvdevSlots[s];
                    if (!frameHasSyntheticCoord[s] && st.hasCoords && !st.rawXIsSynthetic && !st.rawYIsSynthetic) {
                        st.syntheticFrame = false;
                    }
                    // Linux evdev deduplicates unchanged ABS_MT_POSITION_{X,Y} across consecutive yd_hal_tap()
                    // calls; keep per-axis raw{X,Y}IsSynthetic sticky until in-bounds coords arrive.
                    const bool isSynthSlot = st.syntheticFrame || st.rawXIsSynthetic || st.rawYIsSynthetic;
                    if (isSynthSlot) {
                        if (st.down) {
                            // Keep active real finger alive across stock keep-awake synthetic taps
                            st.synthHoldUntilMs = evMs + 180;
                            havePendingMove[s] = false;
                        }
                        if (syncPendingUp[s] && !st.down) st.syntheticFrame = false;
                        else if (!syncPendingDown[s]) st.syntheticFrame = false;
                        frameHasSyntheticCoord[s] = false;
                        st.hasCoords = false;
                        syncPendingDown[s] = false;
                        explicitBtnTouchDown[s] = false;
                        syncPendingUp[s] = false;
                        continue;
                    }
                    if (st.down && st.synthHoldUntilMs > 0) {
                        st.synthHoldUntilMs = 0;
                        if (syncPendingDown[s]) {
                            syncPendingDown[s] = false;
                            explicitBtnTouchDown[s] = false;
                            if (st.hasCoords && !syncPendingUp[s]) {
                                havePendingMove[s] = true;
                                pendingMoveX[s] = st.lastRawX;
                                pendingMoveY[s] = st.lastRawY;
                                pendingMoveMs[s] = evMs;
                            }
                        }
                    }
                    if (syncPendingDown[s] && st.down && (explicitBtnTouchDown[s] || !syncPendingUp[s])) {
                        st.down = false;
                        st.synthHoldUntilMs = 0;
                        havePendingMove[s] = false;
                        emitMappedWaylandEvdevTouch(TouchPhase::Cancel, st.lastRawX, st.lastRawY, evMs, s);
                    }
                    if (syncPendingDown[s] && !st.down) {
                        st.down = true;
                        st.synthHoldUntilMs = 0;
                        syncPendingDown[s] = false;
                        havePendingMove[s] = false;
                        emitMappedWaylandEvdevTouch(TouchPhase::Down, st.lastRawX, st.lastRawY, evMs, s);
                    }
                    if (syncPendingUp[s] && st.down) {
                        if (havePendingMove[s]) {
                            emitMappedWaylandEvdevTouch(TouchPhase::Move, pendingMoveX[s], pendingMoveY[s], pendingMoveMs[s], s);
                            havePendingMove[s] = false;
                        }
                        st.down = false;
                        st.synthHoldUntilMs = 0;
                        syncPendingUp[s] = false;
                        emitMappedWaylandEvdevTouch(TouchPhase::Up, st.lastRawX, st.lastRawY, evMs, s);
                    } else if (!syncPendingDown[s] && !syncPendingUp[s] && st.down && st.hasCoords) {
                        havePendingMove[s] = true;
                        pendingMoveX[s] = st.lastRawX;
                        pendingMoveY[s] = st.lastRawY;
                        pendingMoveMs[s] = evMs;
                    }
                    frameHasSyntheticCoord[s] = false;
                    st.hasCoords = false;
                    syncPendingDown[s] = false;
                    explicitBtnTouchDown[s] = false;
                    syncPendingUp[s] = false;
                }
                bool anyDown = false;
                for (uint32_t s = 0; s < kOfMaxTouchSlots; ++s) {
                    if (mWlEvdevSlots[s].down) { anyDown = true; break; }
                }
                mWlTouchDown = anyDown;
            }
        }
    }

    for (uint32_t s = 0; s < kOfMaxTouchSlots; ++s) {
        if (havePendingMove[s] && mWlEvdevSlots[s].down) {
            emitMappedWaylandEvdevTouch(TouchPhase::Move, pendingMoveX[s], pendingMoveY[s], pendingMoveMs[s], s);
        }
    }
}
#endif

bool WlCairoWindow::init(bool x3sStripMode, int logicalW, int logicalH, int stripOffsetY, bool manageSysConfig) {
    if (!mMeasureSurface) {
        mMeasureSurface = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, 16, 16);
    }
    if (!mMeasureCr && mMeasureSurface) {
        mMeasureCr = cairo_create(mMeasureSurface);
    }
    const auto &prof = activeDeviceProfile();
    mStripMode = x3sStripMode;
    mLogicalW = logicalW;
    mLogicalH = logicalH;
    if (mIme) mIme->setViewportHint(mLogicalW, mLogicalH);
    mOffsetY = x3sStripMode ? stripOffsetY : 0;
    mBufW = x3sStripMode ? std::max(logicalW, prof.surfaceWidth) : logicalW;
    mBufH = x3sStripMode
                ? (prof.surfaceHeight >= logicalH + mOffsetY
                       ? prof.surfaceHeight
                       : (mOffsetY > 0 ? logicalH + mOffsetY * 2 : logicalH))
                : logicalH;

    if (manageSysConfig) {
        ensureSysConfigFile(prof.fallbackSn, prof.fallbackSku, prof.hal.backlightDefault);
    }
#if !defined(OF_DISPLAY_SHM_PROXY)
    initHostVfb();
#endif
    mGripHand = prof.supportsLeftHandMode ? queryGripHand() : PenGripHand::Right;
    mRotate180 = !prof.quirks.westonHandlesSpinRotation &&
                 (gripHandScreenRotationDeg(mGripHand, prof.gripRightRotates180, prof.supportsLeftHandMode) == 180);
    fprintf(stderr, "[OpenFalcon] Grip hand: %s (screen rotation=%d deg, OCR stitch=%s)\n",
            gripHandToString(mGripHand),
            screenRotationDeg(),
            ocrStitchDirectionToString(mGripHand));
    openfalcon::setExternalVideoUnderlayWakeCallback([this]() {
        mDirty.store(true, std::memory_order_release);
    });

#if defined(OF_DISPLAY_KMS)
    mKms = std::make_unique<KmsDisplayBackend>();
    mKms->setTouchCallback([this](TouchPhase phase, double sx, double sy, int64_t eventTimeMs, uint32_t pointerSlot) {
        onSurfaceInput(phase, sx, sy, eventTimeMs, pointerSlot);
    });
    if (!mKms->init(prof, mBufW, mBufH)) {
        mKms.reset();
        return false;
    }
    mConfigured = true;
    mDirty = true;
    return true;
#elif defined(OF_DISPLAY_SHM_PROXY)
    // 64-bit host handles final 180-degree grip rotation and strip offset; sub-engine draws upright 0..logicalW/H.
    mRotate180 = false;
    mShmProxy = std::make_unique<ShmProxyDisplayBackend>();
    mShmProxy->setTouchCallback([this](TouchPhase phase, float lx, float ly, int64_t eventTimeMs, uint32_t pointerSlot) {
        injectLogicalTouch(phase, lx, ly, eventTimeMs, pointerSlot);
    });
    mShmProxy->setWakeCallback([this]() {
        mDirty = true;
        if (mAsyncWakeCb) mAsyncWakeCb();
    });
    if (!mShmProxy->init(mLogicalW, mLogicalH)) {
        mShmProxy.reset();
        return false;
    }
    mConfigured = true;
    mDirty = true;
    return true;
#elif defined(OF_DISPLAY_WAYLAND)
    return connectWaylandClientAndRenderer(/*allowBootstrapWeston=*/true);
#else
    return false;
#endif
}

#if defined(OF_DISPLAY_WAYLAND)
bool WlCairoWindow::connectWaylandClientAndRenderer(bool allowBootstrapWeston) {
    mDisplay = wl_display_connect(nullptr);
    if (!mDisplay && allowBootstrapWeston && bootstrapSelfManagedWeston(mBufW, mBufH)) {
        for (int attempt = 0; attempt < 5 && !mDisplay; ++attempt) {
            mDisplay = wl_display_connect(nullptr);
            if (!mDisplay) usleep(30000);
        }
    }
    if (!mDisplay) {
        fprintf(stderr, "[OpenFalcon] Failed to connect to Wayland display (XDG_RUNTIME_DIR=%s)\n",
                getenv("XDG_RUNTIME_DIR") ? getenv("XDG_RUNTIME_DIR") : "(unset)");
        stopSelfManagedWeston();
        return false;
    }

    mRegistry = wl_display_get_registry(mDisplay);
    wl_registry_add_listener(mRegistry, &kRegistryListener, this);
    wl_display_roundtrip(mDisplay);
    wl_display_roundtrip(mDisplay);

    if (!mCompositor || !mWmBase) {
        fprintf(stderr, "[OpenFalcon] Missing Wayland globals (compositor=%p shm=%p wm_base=%p)\n",
                (void *)mCompositor, (void *)mShm, (void *)mWmBase);
        disconnectWaylandClientOnly();
        stopSelfManagedWeston();
        return false;
    }

    if (!mTouch) {
        initWaylandEvdevFallback();
    }

    mConfigured = false;
    mSurface = wl_compositor_create_surface(mCompositor);
    mXdgSurface = xdg_wm_base_get_xdg_surface(mWmBase, mSurface);
    xdg_surface_add_listener(mXdgSurface, &kXdgSurfaceListener, this);
    mXdgToplevel = xdg_surface_get_toplevel(mXdgSurface);
    xdg_toplevel_add_listener(mXdgToplevel, &kXdgToplevelListener, this);
    xdg_toplevel_set_title(mXdgToplevel, "OpenFalcon MiniApp");
    xdg_toplevel_set_app_id(mXdgToplevel, "org.openpenos.openfalcon");

    if (mStripMode) {
        xdg_toplevel_set_fullscreen(mXdgToplevel, nullptr);
    }

    struct wl_region *region = wl_compositor_create_region(mCompositor);
    wl_region_add(region, 0, 0, mBufW, mBufH);
    wl_surface_set_opaque_region(mSurface, region);
    wl_region_destroy(region);
    mOpaqueRegionSig = "full";

    wl_surface_commit(mSurface);
    while (!mConfigured && wl_display_roundtrip(mDisplay) != -1) {}
    if (!mConfigured) {
        disconnectWaylandClientOnly();
        stopSelfManagedWeston();
        return false;
    }

    mGlRenderer = std::make_unique<Gles2Renderer>();
    if (!mGlRenderer->init(mDisplay, mSurface, mBufW, mBufH)) {
        mGlRenderer.reset();
        if (!mShm ||
            !createShmBuffer(mBuffers[0], mBufW, mBufH) ||
            !createShmBuffer(mBuffers[1], mBufW, mBufH)) {
            disconnectWaylandClientOnly();
            stopSelfManagedWeston();
            return false;
        }
        fprintf(stderr, "[OpenFalcon] Using software Cairo-SHM renderer (%dx%d)\n", mBufW, mBufH);
    } else if (!mWorkspaceDir.empty()) {
        mGlRenderer->setWorkspaceDir(mWorkspaceDir);
    }
    mDirty = true;
    return true;
}

void WlCairoWindow::disconnectWaylandClientOnly() {
    if (mFrameCallback) {
        wl_callback_destroy(mFrameCallback);
        mFrameCallback = nullptr;
    }
    mFrameCallbackPending = false;
    mFrameCallbackArmedMs = 0;
    if (mGlRenderer) {
        mGlRenderer->shutdown();
        mGlRenderer.reset();
    }
    destroyShmBuffer(mBuffers[0]);
    destroyShmBuffer(mBuffers[1]);
    mCurBuf = 0;
    if (mTouch) { wl_touch_destroy(mTouch); mTouch = nullptr; }
    if (mPointer) { wl_pointer_destroy(mPointer); mPointer = nullptr; }
    if (mSeat) { wl_seat_destroy(mSeat); mSeat = nullptr; }
    if (mXdgToplevel) { xdg_toplevel_destroy(mXdgToplevel); mXdgToplevel = nullptr; }
    if (mXdgSurface) { xdg_surface_destroy(mXdgSurface); mXdgSurface = nullptr; }
    if (mSurface) { wl_surface_destroy(mSurface); mSurface = nullptr; }
    if (mWmBase) { xdg_wm_base_destroy(mWmBase); mWmBase = nullptr; }
    if (mShm) { wl_shm_destroy(mShm); mShm = nullptr; }
    if (mCompositor) { wl_compositor_destroy(mCompositor); mCompositor = nullptr; }
    if (mRegistry) { wl_registry_destroy(mRegistry); mRegistry = nullptr; }
    if (mDisplay) { wl_display_disconnect(mDisplay); mDisplay = nullptr; }
    mOpaqueRegionSig = "full";
    mConfigured = false;
}

bool WlCairoWindow::rebindSelfManagedWeston() {
    if (!mSelfManagedWestonActive && mSelfWestonPid <= 0) {
        return false;
    }
    mLastWestonRebindMs = monotonicMs();
    disconnectWaylandClientOnly();
    stopSelfManagedWeston();
    if (!connectWaylandClientAndRenderer(/*allowBootstrapWeston=*/true)) {
        fprintf(stderr, "[OpenFalcon/Weston] Rebind failed\n");
        return false;
    }
    mLastPresentMs = 0;
    mDirty = true;
    fprintf(stderr, "[OpenFalcon/Weston] Rebound self-managed compositor pid=%d\n", mSelfWestonPid);
    return true;
}
#endif

void WlCairoWindow::shutdown() {
    openfalcon::setExternalVideoUnderlayWakeCallback(nullptr);
    openfalcon::clearExternalVideoUnderlayFrame();
#if !defined(OF_DISPLAY_SHM_PROXY)
    shutdownHostVfb();
#endif
#if defined(OF_DISPLAY_KMS)
    if (mKms) {
        mKms->shutdown();
        mKms.reset();
    }
#elif defined(OF_DISPLAY_SHM_PROXY)
    if (mShmProxy) {
        mShmProxy->shutdown();
        mShmProxy.reset();
    }
#elif defined(OF_DISPLAY_WAYLAND)
    disconnectWaylandClientOnly();
    closeWaylandEvdevFallback();
    stopSelfManagedWeston();
    mSelfManagedWestonActive = false;
#endif
    clearScaledSprites();
    if (mMeasureCr) {
        cairo_destroy(mMeasureCr);
        mMeasureCr = nullptr;
    }
    if (mMeasureSurface) {
        cairo_surface_destroy(mMeasureSurface);
        mMeasureSurface = nullptr;
    }
    mConfigured = false;
}

int WlCairoWindow::getDisplayFd() const {
#if defined(OF_DISPLAY_WAYLAND)
    return mDisplay ? wl_display_get_fd(mDisplay) : -1;
#else
    return -1;
#endif
}

bool WlCairoWindow::dispatchPending() {
#if defined(OF_DISPLAY_WAYLAND)
    if (!mDisplay) return false;
    if (wl_display_dispatch_pending(mDisplay) < 0) return false;
    if (wl_display_prepare_read(mDisplay) == 0) {
        wl_display_read_events(mDisplay);
    }
    return wl_display_dispatch_pending(mDisplay) >= 0;
#else
    return true;
#endif
}

bool WlCairoWindow::tryPrepareRead() {
#if defined(OF_DISPLAY_WAYLAND)
    if (!mDisplay) return false;
    if (wl_display_prepare_read(mDisplay) != 0) {
        return false;
    }
    wl_display_flush(mDisplay);
    return true;
#else
    return false;
#endif
}

bool WlCairoWindow::dispatchPendingOnly() {
#if defined(OF_DISPLAY_WAYLAND)
    if (!mDisplay) return false;
    return wl_display_dispatch_pending(mDisplay) >= 0;
#else
    return true;
#endif
}

bool WlCairoWindow::finishRead(bool hasInput) {
#if defined(OF_DISPLAY_WAYLAND)
    if (!mDisplay) return false;
    if (hasInput) {
        if (wl_display_read_events(mDisplay) < 0) return false;
    } else {
        wl_display_cancel_read(mDisplay);
    }
    return wl_display_dispatch_pending(mDisplay) >= 0;
#else
    (void)hasInput;
    return true;
#endif
}

void WlCairoWindow::flush() {
#if defined(OF_DISPLAY_WAYLAND)
    if (mDisplay) wl_display_flush(mDisplay);
#endif
}

void WlCairoWindow::onSurfaceFrameDone() {
#if defined(OF_DISPLAY_WAYLAND)
    if (mFrameCallback) {
        wl_callback_destroy(mFrameCallback);
        mFrameCallback = nullptr;
    }
#endif
    mFrameCallbackPending = false;
    mFrameCallbackArmedMs = 0;
}

bool WlCairoWindow::canPresentFrame(int64_t nowMs) const {
#if defined(OF_DISPLAY_KMS)
    return mKms ? mKms->canPresentFrame(nowMs) : true;
#elif defined(OF_DISPLAY_SHM_PROXY)
    return mShmProxy ? mShmProxy->canPresentFrame(nowMs) : true;
#else
    return !mFrameCallbackPending || (nowMs - mLastPresentMs >= 25);
#endif
}

int64_t WlCairoWindow::nextFrameWaitMs(int64_t nowMs) const {
#if defined(OF_DISPLAY_KMS)
    return mKms ? mKms->nextFrameWaitMs(nowMs) : 0;
#elif defined(OF_DISPLAY_SHM_PROXY)
    return mShmProxy ? mShmProxy->nextFrameWaitMs(nowMs) : 0;
#else
    if (!mFrameCallbackPending) return 0;
    int64_t elapsed = nowMs - mLastPresentMs;
    if (elapsed >= 25) return 0;
    return std::max<int64_t>(1, 25 - elapsed);
#endif
}

void WlCairoWindow::appendPollFds(std::vector<struct pollfd> &pfds) const {
#if defined(OF_DISPLAY_KMS)
    if (mKms) mKms->appendPollFds(pfds);
#elif defined(OF_DISPLAY_SHM_PROXY)
    if (mShmProxy) mShmProxy->appendPollFds(pfds);
#elif defined(OF_DISPLAY_WAYLAND)
    if (mWlEvdevFd >= 0) {
        pfds.push_back(pollfd{mWlEvdevFd, POLLIN, 0});
    }
#else
    (void)pfds;
#endif
}

void WlCairoWindow::processPollEvents(const std::vector<struct pollfd> &pfds, size_t startIdx) {
#if defined(OF_DISPLAY_KMS)
    if (mKms) mKms->processPollEvents(pfds, startIdx);
#elif defined(OF_DISPLAY_SHM_PROXY)
    if (mShmProxy) mShmProxy->processPollEvents(pfds, startIdx);
#elif defined(OF_DISPLAY_WAYLAND)
    if (mWlEvdevFd >= 0 && startIdx < pfds.size() &&
        (pfds[startIdx].revents & (POLLIN | POLLERR | POLLHUP | POLLNVAL))) {
        drainWaylandEvdevEvents();
    }
#else
    (void)pfds;
    (void)startIdx;
#endif
}

int64_t WlCairoWindow::checkTouchTimers(int64_t nowMs) {
    int64_t best = -1;
    auto mergeWait = [&](int64_t dueMs) {
        if (dueMs <= 0) return;
        int64_t rem = (dueMs > nowMs) ? (dueMs - nowMs) : 0;
        if (best < 0 || rem < best) best = rem;
    };
#if defined(OF_DISPLAY_KMS)
    if (mKms) {
        int64_t kmsWait = mKms->checkTouchTimers(nowMs);
        if (kmsWait >= 0 && (best < 0 || kmsWait < best)) best = kmsWait;
    }
#elif defined(OF_DISPLAY_WAYLAND)
    for (uint32_t s = 0; s < kOfMaxTouchSlots; ++s) {
        auto &st = mWlEvdevSlots[s];
        if (st.down && st.synthHoldUntilMs > 0) {
            if (nowMs >= st.synthHoldUntilMs) {
                st.down = false;
                st.synthHoldUntilMs = 0;
                st.hasCoords = false;
                st.syntheticFrame = false;
                emitMappedWaylandEvdevTouch(TouchPhase::Up, st.lastRawX, st.lastRawY, nowMs, s);
            } else {
                mergeWait(st.synthHoldUntilMs);
            }
        }
    }
    bool anyWlDown = false;
    for (uint32_t s = 0; s < kOfMaxTouchSlots; ++s) {
        if (mWlEvdevSlots[s].down) { anyWlDown = true; break; }
    }
    mWlTouchDown = anyWlDown;

    for (uint32_t i = 0; i < kOfMaxTouchSlots; ++i) {
        auto &slot = g_touch.slots[i];
        if (slot.active && slot.holdingSynthUp) {
            if (nowMs >= slot.synthHoldUntilMs) {
                double lx = slot.lastX;
                double ly = slot.lastY;
                slot.reset();
                onSurfaceInput(TouchPhase::Up, lx, ly, nowMs, i);
            } else {
                mergeWait(slot.synthHoldUntilMs);
            }
        }
    }
#else
    (void)nowMs;
    (void)mergeWait;
#endif
    return best;
}

void WlCairoWindow::setScreenPower(bool on) {
#if defined(OF_DISPLAY_KMS)
    if (mKms) mKms->setScreenPower(on);
#elif defined(OF_DISPLAY_WAYLAND)
    // Hardware /usr/bin/hal-screen transitions are owned by DeviceHalHub::setScreenOff to avoid racing duplicate calls.
    if (!on) {
        for (uint32_t s = 0; s < kOfMaxTouchSlots; ++s) {
            if (mWlEvdevSlots[s].down) {
                mWlEvdevSlots[s].down = false;
                mWlEvdevSlots[s].synthHoldUntilMs = 0;
                mWlEvdevSlots[s].hasCoords = false;
                mWlEvdevSlots[s].syntheticFrame = false;
                emitMappedWaylandEvdevTouch(TouchPhase::Cancel, mWlEvdevSlots[s].lastRawX, mWlEvdevSlots[s].lastRawY, monotonicMs(), s);
            }
        }
        mWlTouchDown = false;
        mWlEvdevHasCoords = false;
        mWlEvdevSyntheticFrame = false;
    }
    mWlScreenPowerOff = !on;
    if (on) {
        mDirty = true;
    }
#else
    (void)on;
#endif
}

void WlCairoWindow::onDisplayHardwareWoke() {
#if defined(OF_DISPLAY_WAYLAND)
    setScreenPower(true);
    if (!mTouch) {
        closeWaylandEvdevFallback();
        initWaylandEvdevFallback();
    }
    if (mSelfManagedWestonActive || mSelfWestonPid > 0) {
        (void)rebindSelfManagedWeston();
    } else {
        mDirty = true;
    }
#else
    setScreenPower(true);
    mDirty = true;
#endif
}

void WlCairoWindow::setAppWorkspace(const std::string &workspaceDir,
                                    const std::string &dataDir,
                                    const std::string &appId) {
    mWorkspaceDir = workspaceDir;
    mDataDir = dataDir;
    mAppId = appId;
#if defined(OF_DISPLAY_WAYLAND)
    if (mGlRenderer) mGlRenderer->setWorkspaceDir(workspaceDir);
#endif
}

void WlCairoWindow::showToast(const std::string &msg, int64_t durationMs) {
#if defined(OF_DISPLAY_SHM_PROXY)
    if (mShmProxy && mShmProxy->sendToastRequest(msg, durationMs)) {
        return;
    }
#endif
    mToast.text = msg;
    mToast.expireMs = monotonicMs() + std::max<int64_t>(500, durationMs);
    mDirty = true;
}

void WlCairoWindow::clearToast() {
    if (mToast.text.empty() && mToast.expireMs == 0) return;
    mToast.text.clear();
    mToast.expireMs = 0;
    mDirty = true;
}

void WlCairoWindow::showHeadsUpBanner(uint64_t id,
                                      const std::string &appName,
                                      const std::string &title,
                                      const std::string &body,
                                      const std::string &actionUrl,
                                      int64_t durationMs) {
    mHeadsUp.active = true;
    mHeadsUp.id = id;
    mHeadsUp.appName = appName;
    mHeadsUp.title = title;
    mHeadsUp.body = body;
    mHeadsUp.actionUrl = actionUrl;
    mHeadsUp.expireMs = monotonicMs() + std::clamp<int64_t>(durationMs, 1500, 10000);
    mHeadsUp.dragging = false;
    mHeadsUp.dragOffsetY = 0.0f;
    mDirty = true;
}

void WlCairoWindow::dismissHeadsUpBanner() {
    if (!mHeadsUp.active) return;
    mHeadsUp.active = false;
    mHeadsUp.dragging = false;
    mHeadsUp.dragOffsetY = 0.0f;
    mHeadsUp.expireMs = 0;
    mDirty = true;
}

int64_t WlCairoWindow::checkTimers(int64_t nowMs) {
    int64_t nextWait = -1;
    auto mergeWait = [&](int64_t t) {
        if (t < 0) return;
        if (nextWait < 0 || t < nextWait) nextWait = t;
    };

    if (!mToast.text.empty()) {
        if (nowMs >= mToast.expireMs) {
            mToast.text.clear();
            mToast.expireMs = 0;
            mDirty = true;
        } else {
            mergeWait(mToast.expireMs - nowMs);
        }
    }
    if (mHeadsUp.active && !mHeadsUp.dragging) {
        if (nowMs >= mHeadsUp.expireMs) {
            dismissHeadsUpBanner();
        } else {
            mergeWait(mHeadsUp.expireMs - nowMs);
        }
    }
    if (mIme && mIme->isActive()) {
        std::string beforeSig = mIme->modalSignature();
        int64_t imeWait = mIme->checkTimers(nowMs);
        if (mIme->modalSignature() != beforeSig) {
            mDirty = true;
        }
        mergeWait(imeWait);
    }
#if defined(OF_DISPLAY_SHM_PROXY)
    if (mShmProxy && mShmProxy->needsVfbPoll()) {
        mDirty = true;
        mergeWait(33);
    }
#else
    if (mHostVfbActive.load(std::memory_order_acquire)) {
        mDirty = true;
        mergeWait(33);
    }
#endif
#if defined(OF_DISPLAY_WAYLAND)
    if (mSelfManagedWestonActive || mSelfWestonPid > 0) {
        const bool canRecover = !mWlScreenPowerOff &&
                                (mLastWestonRebindMs == 0 || (nowMs - mLastWestonRebindMs) >= 3000);
        bool deadCompositor = false;
        if (mSelfWestonPid > 0) {
            int wst = 0;
            pid_t wr = waitpid(static_cast<pid_t>(mSelfWestonPid), &wst, WNOHANG);
            if (wr == static_cast<pid_t>(mSelfWestonPid) || (wr < 0 && errno == ECHILD)) {
                mSelfWestonPid = -1;
                deadCompositor = true;
            }
        } else if (mSelfManagedWestonActive) {
            deadCompositor = true;
        }
        bool stalledFrame = false;
        if (!deadCompositor && canRecover && mFrameCallbackPending) {
            const int64_t armedSince = (mFrameCallbackArmedMs > 0) ? mFrameCallbackArmedMs : mLastPresentMs;
            if (armedSince > 0) {
                const int64_t pendingMs = nowMs - armedSince;
                if (pendingMs >= 900) {
                    const auto &prof = activeDeviceProfile();
                    const std::string blTxt = prof.hal.backlightPath.empty()
                                                  ? std::string()
                                                  : readSmallSysfsText(prof.hal.backlightPath.c_str());
                    const int blVal = !blTxt.empty() ? std::atoi(blTxt.c_str()) : 1;
                    if (blVal > 0) {
                        stalledFrame = true;
                    }
                } else {
                    mergeWait(900 - pendingMs);
                }
            }
        }
        if (canRecover && (deadCompositor || stalledFrame)) {
            fprintf(stderr, "[OpenFalcon/Weston] Recovering %s compositor...\n",
                    deadCompositor ? "exited" : "wedged");
            (void)rebindSelfManagedWeston();
            return 0;
        }
    }
#endif
    const uint64_t extVidSeq = openfalcon::getExternalVideoUnderlaySeq();
    if (extVidSeq != mLastExternalVideoSeq) {
        mLastExternalVideoSeq = extVidSeq;
        mDirty.store(true, std::memory_order_release);
    }
    if (extVidSeq != 0) {
        mergeWait(33);
    }
    return nextWait;
}

#if !defined(OF_DISPLAY_SHM_PROXY)
#ifndef MFD_CLOEXEC
#define MFD_CLOEXEC 0x0001U
#endif

void WlCairoWindow::initHostVfb() {
    if (mLogicalW <= 0 || mLogicalH <= 0) return;
    const size_t expectedSize = static_cast<size_t>(mLogicalW) * 4ULL * static_cast<size_t>(mLogicalH) * 2ULL;
    if (mHostVfbFd >= 0 && mHostVfbMap && mHostVfbSize == expectedSize) {
        return;
    }
    shutdownHostVfb();

    int fd = static_cast<int>(::syscall(SYS_memfd_create, "of-host-vfb", MFD_CLOEXEC));
    if (fd < 0 || ::ftruncate(fd, static_cast<off_t>(expectedSize)) != 0) {
        if (fd >= 0) ::close(fd);
        return;
    }
    void *mapped = ::mmap(nullptr, expectedSize, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (mapped == MAP_FAILED) {
        ::close(fd);
        return;
    }
    mHostVfbFd = fd;
    mHostVfbMap = static_cast<uint8_t *>(mapped);
    mHostVfbSize = expectedSize;
    std::memset(mHostVfbMap, 0, mHostVfbSize);

    vhalConfigureExternalVfb(
        mHostVfbFd, mLogicalW, mLogicalH,
        [this](uint32_t yOffset) {
            mHostVfbYOffset.store(yOffset, std::memory_order_release);
            mHostVfbActive.store(true, std::memory_order_release);
            mHostVfbPanCount.fetch_add(1u, std::memory_order_release);
            mHostVfbEverVisible = true;
            mDirty.store(true, std::memory_order_release);
            if (mAsyncWakeCb) mAsyncWakeCb();
        },
        [this](bool active) {
            mHostVfbActive.store(active, std::memory_order_release);
            if (!active) {
                mHostVfbYOffset.store(0u, std::memory_order_release);
                mHostVfbPanCount.store(0u, std::memory_order_release);
                mHostVfbEverVisible = false;
            }
            mDirty.store(true, std::memory_order_release);
            if (mAsyncWakeCb) mAsyncWakeCb();
        });
}

void WlCairoWindow::shutdownHostVfb() {
    mHostVfbActive.store(false, std::memory_order_release);
    mHostVfbEverVisible = false;
    vhalConfigureExternalVfb(-1, 0, 0, nullptr, nullptr);
    if (mHostVfbMap && mHostVfbSize > 0) {
        ::munmap(mHostVfbMap, mHostVfbSize);
        mHostVfbMap = nullptr;
        mHostVfbSize = 0;
    }
    if (mHostVfbFd >= 0) {
        ::close(mHostVfbFd);
        mHostVfbFd = -1;
    }
}

bool WlCairoWindow::hasNonZeroHostVfbPixels(uint32_t yOffset) const {
    if (!mHostVfbMap || mHostVfbSize == 0 || mLogicalW <= 0 || mLogicalH <= 0) return false;
    const size_t stride = static_cast<size_t>(mLogicalW) * 4ULL;
    const size_t byteOff = static_cast<size_t>(yOffset) * stride;
    const size_t planeBytes = static_cast<size_t>(mLogicalH) * stride;
    if (byteOff + planeBytes > mHostVfbSize) return false;
    const auto *p = reinterpret_cast<const uint32_t *>(mHostVfbMap + byteOff);
    const size_t count = planeBytes / 4ULL;
    const size_t step = std::max<size_t>(1, count / 128);
    for (size_t i = 0; i < count; i += step) {
        if ((p[i] & 0x00FFFFFFu) != 0) return true;
    }
    return false;
}

void WlCairoWindow::paintHostVfbLayer(cairo_t *cr, DomNode *root) {
    if (!mHostVfbActive.load(std::memory_order_acquire) || !mHostVfbMap || mHostVfbSize == 0 ||
        mLogicalW <= 0 || mLogicalH <= 0) {
        return;
    }
    uint32_t yOff = mHostVfbYOffset.load(std::memory_order_acquire);
    if (yOff > static_cast<uint32_t>(mLogicalH)) yOff = 0;
    const int stride = mLogicalW * 4;
    const size_t byteOff = static_cast<size_t>(yOff) * static_cast<size_t>(stride);
    const size_t planeBytes = static_cast<size_t>(mLogicalH) * static_cast<size_t>(stride);
    if (byteOff + planeBytes > mHostVfbSize) return;

    bool hasHole = false;
    auto checkHole = [&](auto &self, DomNode *n) -> void {
        if (!n || hasHole || n->style.displayNone) return;
        if (!n->style.visibilityHidden && n->style.opacity > 0.002f &&
            n->layout.w > 0.5f && n->layout.h > 0.5f && n->tag == "hole") {
            hasHole = true;
            return;
        }
        for (DomNode *ch : n->children) {
            self(self, ch);
            if (hasHole) return;
        }
    };
    if (root) checkHole(checkHole, root);

    if (!mHostVfbEverVisible &&
        (mHostVfbPanCount.load(std::memory_order_acquire) > 0 || hasNonZeroHostVfbPixels(yOff))) {
        mHostVfbEverVisible = true;
    }
    if (!hasHole && !mHostVfbEverVisible) return;

    cairo_surface_t *vfbSurf = cairo_image_surface_create_for_data(
        mHostVfbMap + byteOff, CAIRO_FORMAT_RGB24, mLogicalW, mLogicalH, stride);
    if (vfbSurf && cairo_surface_status(vfbSurf) == CAIRO_STATUS_SUCCESS) {
        cairo_save(cr);
        cairo_set_operator(cr, hasHole ? CAIRO_OPERATOR_DEST_OVER : CAIRO_OPERATOR_OVER);
        cairo_set_source_surface(cr, vfbSurf, 0.0, 0.0);
        cairo_paint(cr);
        cairo_restore(cr);
    }
    if (vfbSurf) cairo_surface_destroy(vfbSurf);
}
#endif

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

bool WlCairoWindow::isGpuAccelerated() const {
#if defined(OF_DISPLAY_WAYLAND)
    return mGlRenderer && mGlRenderer->isReady();
#else
    return false;
#endif
}

std::string WlCairoWindow::rendererName() const {
#if defined(OF_DISPLAY_KMS)
    return mKms ? mKms->rendererName() : "Cairo-KMS";
#elif defined(OF_DISPLAY_SHM_PROXY)
    return mShmProxy ? mShmProxy->rendererName() : "Cairo-SHM-Proxy";
#elif defined(OF_DISPLAY_WAYLAND)
    if (mGlRenderer && mGlRenderer->isReady()) {
        return mGlRenderer->rendererSummary();
    }
    return "Cairo-SHM";
#else
    return "Cairo-None";
#endif
}

size_t WlCairoWindow::glTextureCacheCount() const {
#if defined(OF_DISPLAY_WAYLAND)
    return (mGlRenderer && mGlRenderer->isReady()) ? mGlRenderer->textureCacheCount() : 0;
#else
    return 0;
#endif
}

int64_t WlCairoWindow::lastFrameUs() const {
#if defined(OF_DISPLAY_KMS)
    return mKms ? mKms->lastFrameUs() : 0;
#elif defined(OF_DISPLAY_SHM_PROXY)
    return mShmProxy ? mShmProxy->lastFrameUs() : 0;
#elif defined(OF_DISPLAY_WAYLAND)
    return (mGlRenderer && mGlRenderer->isReady()) ? mGlRenderer->lastFrameUs() : mLastShmFrameUs;
#else
    return 0;
#endif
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
        roundedRectPath(qcr, 0.0, 0.0, surfSz, surfSz, surfSz * 0.07);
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
        const int64_t nowMs = monotonicMs();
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
        roundedRectPath(bcr, 0.0, 0.0, targetW, targetH, radius);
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

void WlCairoWindow::paintNode(cairo_t *cr, DomNode *node) {
    if (!node || node->style.displayNone || node->tag == "#comment") return;
    const LayoutBox &box = node->layout;
    const ComputedStyle &st = node->style;

    const bool selfViewportFixed = isViewportFixedNode(node);

    // O(1) subtree culling in Cairo user-space against active clip extents
    if (!node->hasFixedDescendant && !selfViewportFixed) {
        double cx1 = 0, cy1 = 0, cx2 = 0, cy2 = 0;
        cairo_clip_extents(cr, &cx1, &cy1, &cx2, &cy2);
        if (box.x + node->visualMaxX < cx1 || box.x + node->visualMinX > cx2 ||
            box.y + node->visualMaxY < cy1 || box.y + node->visualMinY > cy2) {
            return;
        }
    }

    const float actT = (st.hasActiveStyle && node->activeBlend > 0.005f) ? node->activeBlend : 0.0f;
    const float nodeOpacity = (actT > 0.0f && st.hasActiveOpacity)
                                  ? (st.opacity + (st.activeOpacity - st.opacity) * actT)
                                  : st.opacity;
    if (nodeOpacity <= 0.002f) {
        return;
    }
    const bool zeroBox = (box.w <= 0.1f || box.h <= 0.1f);
    if (zeroBox) {
        if (isImageTag(node->tag)) {
            const bool explicitZeroSize =
                (st.width.unit != UnitType::Auto && st.width.value <= 0.1f) ||
                (st.height.unit != UnitType::Auto && st.height.value <= 0.1f);
            const bool parentCollapsed =
                node->parent && node->parent->layout.w <= 0.1f && node->parent->layout.h <= 0.1f;
            if (!explicitZeroSize && !parentCollapsed) {
                std::string src = resolveNodeImageSrc(node);
                if (!src.empty()) {
                    (void)resolveImageSurface(src, node);
                }
            }
        }
        if (node->children.empty() || node->tag == "text" || node->tag == "richtext" ||
            (((st.overflowHidden && st.overflowExplicit) || node->isScrollable()) && !node->hasFixedDescendant)) {
            return;
        }
    }

    bool useGroup = !zeroBox && nodeOpacity < 0.995f;
    const bool hideSelf = st.visibilityHidden;
    ColorRGBA bgCol = st.backgroundColor;
    if (actT > 0.0f && st.hasActiveBgColor) {
        bgCol.r += (st.activeBgColor.r - bgCol.r) * actT;
        bgCol.g += (st.activeBgColor.g - bgCol.g) * actT;
        bgCol.b += (st.activeBgColor.b - bgCol.b) * actT;
        bgCol.a += (st.activeBgColor.a - bgCol.a) * actT;
    }
    const std::string &bgImgSrc = (actT >= 0.5f && !st.activeBgImage.empty()) ? st.activeBgImage : st.backgroundImage;

    cairo_save(cr);
    if (selfViewportFixed) {
        // Reset transform & clip to logical viewport origin for position: fixed
        cairo_reset_clip(cr);
        cairo_identity_matrix(cr);
        if (mSceneFlip180) {
            cairo_translate(cr, mBufW, mBufH);
            cairo_rotate(cr, M_PI);
        }
        cairo_translate(cr, 0.0, mStripMode ? mOffsetY : 0.0);
        cairo_rectangle(cr, 0.0, 0.0, mLogicalW, mLogicalH);
        cairo_clip(cr);
        if (std::fabs(mActiveLayerOffsetY) > 0.05f) {
            cairo_translate(cr, 0.0, mActiveLayerOffsetY);
            cairo_rectangle(cr, 0.0, 0.0, mLogicalW, mLogicalH);
            cairo_clip(cr);
        }
    }
    cairo_translate(cr, std::round(box.x), std::round(box.y));
    const float effScaleX = st.scaleX * ((actT > 0.0f && st.hasActiveScale)
                                             ? (1.0f + (st.activeScaleX - 1.0f) * actT)
                                             : 1.0f);
    const float effScaleY = st.scaleY * ((actT > 0.0f && st.hasActiveScale)
                                             ? (1.0f + (st.activeScaleY - 1.0f) * actT)
                                             : 1.0f);
    const bool hasScale = (std::fabs(effScaleX - 1.0f) > 0.001f || std::fabs(effScaleY - 1.0f) > 0.001f);
    const bool hasRotate = (std::fabs(st.rotateDeg) > 0.1f);
    if (!zeroBox && (hasScale || hasRotate)) {
        float pivXf = 0.0f, pivYf = 0.0f;
        resolveTransformOrigin(st, box.w, box.h,
                               static_cast<float>(mLogicalW), static_cast<float>(mLogicalH),
                               pivXf, pivYf);
        const double pivX = pivXf;
        const double pivY = pivYf;
        cairo_translate(cr, pivX, pivY);
        if (hasRotate) cairo_rotate(cr, st.rotateDeg * (M_PI / 180.0));
        if (hasScale) cairo_scale(cr, effScaleX, effScaleY);
        cairo_translate(cr, -pivX, -pivY);
    }
    if (useGroup) cairo_push_group(cr);

    // Background
    if (!zeroBox && !hideSelf && bgCol.isVisible()) {
        nodeRoundedRectPath(cr, 0, 0, box.w, box.h, st);
        cairo_set_source_rgba(cr, bgCol.r, bgCol.g,
                              bgCol.b, bgCol.a);
        cairo_fill(cr);
    }
    if (!zeroBox && !hideSelf && st.bgGradient.active && st.bgGradient.stops.size() >= 2) {
        const double rad = static_cast<double>(st.bgGradient.angleDeg) * (M_PI / 180.0);
        const double dx = std::sin(rad);
        const double dy = -std::cos(rad);
        const double halfLen = 0.5 * (std::fabs(box.w * dx) + std::fabs(box.h * dy));
        const double cx = box.w * 0.5;
        const double cy = box.h * 0.5;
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
            double normOff = (offSpan > 1e-4) ? std::clamp((static_cast<double>(gs.offset) - minOff) / offSpan, 0.0, 1.0) : 0.0;
            cairo_pattern_add_color_stop_rgba(pat, normOff, gs.color.r, gs.color.g, gs.color.b, gs.color.a);
        }
        nodeRoundedRectPath(cr, 0, 0, box.w, box.h, st);
        cairo_set_source(cr, pat);
        cairo_fill(cr);
        cairo_pattern_destroy(pat);
    }
    if (!zeroBox && !hideSelf && !bgImgSrc.empty()) {
        if (cairo_surface_t *bgImg = resolveImageSurface(bgImgSrc, nullptr)) {
            int iw = cairo_image_surface_get_width(bgImg);
            int ih = cairo_image_surface_get_height(bgImg);
            if (iw > 0 && ih > 0) {
                const int tw = std::max(1, static_cast<int>(std::lround(box.w)));
                const int th = std::max(1, static_cast<int>(std::lround(box.h)));
                cairo_surface_t *sp = st.hasPerCornerRadius
                                          ? nullptr
                                          : resolveScaledSprite(bgImgSrc, bgImg, tw, th, st.borderRadius, "bg");
                if (sp) {
                    cairo_save(cr);
                    cairo_set_source_surface(cr, sp, 0.0, 0.0);
                    cairo_pattern_set_filter(cairo_get_source(cr), CAIRO_FILTER_NEAREST);
                    cairo_paint(cr);
                    cairo_restore(cr);
                } else {
                    cairo_save(cr);
                    nodeRoundedRectPath(cr, 0, 0, box.w, box.h, st);
                    cairo_clip(cr);
                    cairo_scale(cr, box.w / static_cast<double>(iw), box.h / static_cast<double>(ih));
                    cairo_set_source_surface(cr, bgImg, 0, 0);
                    cairo_paint(cr);
                    cairo_restore(cr);
                }
            }
        }
    }

    // Clip when scrollable, rounded corners with children, or overflowHidden with overflowing child
    const bool leafImageTag = isImageTag(node->tag) && node->children.empty();
    bool doClip = !zeroBox && (node->isScrollable() ||
                  (!node->children.empty() &&
                   (st.borderRadius > 0.5f || (st.overflowHidden && node->hasOverflowingChild))));
    if (doClip) {
        cairo_save(cr);
        if (st.borderRadius <= 0.5f) {
            cairo_rectangle(cr, 0.0, 0.0, std::round(box.w), std::round(box.h));
        } else {
            nodeRoundedRectPath(cr, 0, 0, box.w, box.h, st);
        }
        cairo_clip(cr);
    }

    // Content rendering by tag
    if (zeroBox || hideSelf) {
        // Skip self content rendering on 0-area or visibility:hidden wrappers while traversing children below
    } else if (isImageTag(node->tag)) {
        std::string src = resolveNodeImageSrc(node);
        cairo_surface_t *img = resolveImageSurface(src, node);
        if (img) {
            int iw = cairo_image_surface_get_width(img);
            int ih = cairo_image_surface_get_height(img);
            if (iw > 0 && ih > 0) {
                std::string resize;
                if (auto it = node->attrs.find("resize"); it != node->attrs.end() && !it->second.empty()) {
                    resize = it->second;
                } else if (auto it = node->attrs.find("mode"); it != node->attrs.end() && !it->second.empty()) {
                    resize = it->second;
                } else if (st.objectFit == ObjectFit::Cover) {
                    resize = "cover";
                } else if (st.objectFit == ObjectFit::Fill) {
                    resize = "stretch";
                } else {
                    resize = "contain";
                }
                const int tw = std::max(1, static_cast<int>(std::lround(box.w)));
                const int th = std::max(1, static_cast<int>(std::lround(box.h)));
                const float bakeRadius = (leafImageTag && !doClip) ? st.borderRadius : 0.0f;
                const bool skipScaledCache = st.hasPerCornerRadius || (node->tag == "image-frame" && node->imageFrames.size() > 4);
                cairo_surface_t *sp = skipScaledCache
                                          ? nullptr
                                          : resolveScaledSprite(src, img, tw, th, bakeRadius, resize);
                if (sp) {
                    cairo_save(cr);
                    cairo_set_source_surface(cr, sp, 0.0, 0.0);
                    cairo_pattern_set_filter(cairo_get_source(cr), CAIRO_FILTER_NEAREST);
                    cairo_paint(cr);
                    cairo_restore(cr);
                } else {
                    double sx = box.w / static_cast<double>(iw);
                    double sy = box.h / static_cast<double>(ih);
                    double dx = 0.0, dy = 0.0;
                    if (resize == "cover" || resize == "aspectFill") {
                        double sc = std::max(sx, sy);
                        dx = (box.w - iw * sc) * 0.5;
                        dy = (box.h - ih * sc) * 0.5;
                        sx = sy = sc;
                    } else if (resize != "stretch" && resize != "scaleToFill") {
                        double sc = std::min(sx, sy);
                        dx = (box.w - iw * sc) * 0.5;
                        dy = (box.h - ih * sc) * 0.5;
                        sx = sy = sc;
                    }
                    cairo_save(cr);
                    if (bakeRadius > 0.5f) {
                        nodeRoundedRectPath(cr, 0, 0, box.w, box.h, st);
                        cairo_clip(cr);
                    }
                    cairo_translate(cr, dx, dy);
                    cairo_scale(cr, sx, sy);
                    cairo_set_source_surface(cr, img, 0, 0);
                    cairo_paint(cr);
                    cairo_restore(cr);
                }
            }
        }
    } else if (node->tag == "hole") {
        const uint32_t *vidPx = nullptr;
        int vw = 0, vh = 0, vstride = 0;
        uint64_t vseq = 0;
        if (openfalcon::lockExternalVideoUnderlayFrame(&vidPx, &vw, &vh, &vstride, &vseq)) {
            cairo_save(cr);
            cairo_rectangle(cr, 0.0, 0.0, box.w, box.h);
            cairo_set_source_rgb(cr, 0.0, 0.0, 0.0);
            cairo_fill_preserve(cr);
            cairo_clip(cr);
            cairo_surface_t *vsuf = cairo_image_surface_create_for_data(
                reinterpret_cast<unsigned char *>(const_cast<uint32_t *>(vidPx)),
                CAIRO_FORMAT_ARGB32, vw, vh, vstride);
            if (vsuf && cairo_surface_status(vsuf) == CAIRO_STATUS_SUCCESS && vw > 0 && vh > 0) {
                double sc = std::min(box.w / static_cast<double>(vw),
                                     box.h / static_cast<double>(vh));
                double dx = (box.w - vw * sc) * 0.5;
                double dy = (box.h - vh * sc) * 0.5;
                cairo_translate(cr, dx, dy);
                cairo_scale(cr, sc, sc);
                cairo_set_source_surface(cr, vsuf, 0.0, 0.0);
                cairo_paint(cr);
            }
            if (vsuf) cairo_surface_destroy(vsuf);
            cairo_restore(cr);
            openfalcon::unlockExternalVideoUnderlayFrame();
        } else {
            cairo_save(cr);
            cairo_set_operator(cr, CAIRO_OPERATOR_CLEAR);
            cairo_rectangle(cr, 0.0, 0.0, box.w, box.h);
            cairo_fill(cr);
            cairo_restore(cr);
        }
    } else if ((node->tag == "canvas" || node->tag == "video") && node->canvasSurface) {
        int cw = cairo_image_surface_get_width(node->canvasSurface);
        int ch = cairo_image_surface_get_height(node->canvasSurface);
        if (cw > 0 && ch > 0) {
            bool wantNearest = false;
            if (auto it = node->attrs.find("imageRendering"); it != node->attrs.end() && it->second == "pixelated") {
                wantNearest = true;
            } else if (auto it2 = node->attrs.find("image-rendering"); it2 != node->attrs.end() && it2->second == "pixelated") {
                wantNearest = true;
            }
            cairo_save(cr);
            cairo_scale(cr, box.w / cw, box.h / ch);
            cairo_set_source_surface(cr, node->canvasSurface, 0, 0);
            if (wantNearest) {
                cairo_pattern_set_filter(cairo_get_source(cr), CAIRO_FILTER_NEAREST);
            }
            cairo_paint(cr);
            cairo_restore(cr);
        }
    } else if (node->tag == "video") {
        cairo_save(cr);
        cairo_set_source_rgba(cr, 0.0, 0.0, 0.0, st.opacity);
        cairo_rectangle(cr, 0.0, 0.0, box.w, box.h);
        cairo_fill(cr);
        if (auto it = node->attrs.find("poster"); it != node->attrs.end() && !it->second.empty()) {
            cairo_surface_t *posterImg = resolveImageSurface(it->second, node);
            if (posterImg) {
                int iw = cairo_image_surface_get_width(posterImg);
                int ih = cairo_image_surface_get_height(posterImg);
                if (iw > 0 && ih > 0) {
                    double sc = std::min(box.w / static_cast<double>(iw), box.h / static_cast<double>(ih));
                    double dx = (box.w - iw * sc) * 0.5;
                    double dy = (box.h - ih * sc) * 0.5;
                    cairo_translate(cr, dx, dy);
                    cairo_scale(cr, sc, sc);
                    cairo_set_source_surface(cr, posterImg, 0, 0);
                    cairo_paint_with_alpha(cr, st.opacity);
                }
            }
        }
        cairo_restore(cr);
    } else if (node->tag == "seekbar") {
        double minV = 0.0, maxV = 100.0, curV = 0.0;
        if (auto it = node->attrs.find("min"); it != node->attrs.end() && !it->second.empty()) minV = std::strtod(it->second.c_str(), nullptr);
        if (auto it = node->attrs.find("max"); it != node->attrs.end() && !it->second.empty()) maxV = std::strtod(it->second.c_str(), nullptr);
        if (maxV <= minV) maxV = minV + 100.0;
        if (auto it = node->attrs.find("value"); it != node->attrs.end() && !it->second.empty()) curV = std::strtod(it->second.c_str(), nullptr);
        double ratio = std::clamp((curV - minV) / (maxV - minV), 0.0, 1.0);

        float padL = st.paddingLeft.resolve(box.w, mLogicalW, mLogicalH);
        float padR = st.paddingRight.resolve(box.w, mLogicalW, mLogicalH);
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

        float tx = padL + thumbR;
        float tw = std::max(4.0f, box.w - padL - padR - thumbR * 2.0f);
        float ty = (box.h - trackH) * 0.5f;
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
        if (trackCol.a > 0.002f) {
            roundedRectPath(cr, tx, ty, tw, trackH, trackRad);
            cairo_set_source_rgba(cr, trackCol.r, trackCol.g, trackCol.b, trackCol.a);
            cairo_fill(cr);
        }

        float fillW = std::max(0.0f, knobX - tx);
        if (fillW > 0.5f && activeCol.a > 0.002f) {
            roundedRectPath(cr, tx, ty, fillW, trackH, trackRad);
            cairo_set_source_rgba(cr, activeCol.r, activeCol.g, activeCol.b, activeCol.a);
            cairo_fill(cr);
        }

        if (thumbR > 0.5f && thumbCol.a > 0.002f) {
            cairo_new_path(cr);
            cairo_arc(cr, knobX, box.h * 0.5f, thumbR, 0.0, 2.0 * M_PI);
            cairo_set_source_rgba(cr, thumbCol.r, thumbCol.g, thumbCol.b, thumbCol.a);
            cairo_fill(cr);
        }
    } else if (node->tag == "richtext") {
        float padL = st.paddingLeft.resolve(box.w, mLogicalW, mLogicalH);
        float padR = st.paddingRight.resolve(box.w, mLogicalW, mLogicalH);
        float padT = st.paddingTop.resolve(box.w, mLogicalW, mLogicalH);
        float padB = st.paddingBottom.resolve(box.w, mLogicalW, mLogicalH);
        if (std::isnan(padL)) padL = 0;
        if (std::isnan(padR)) padR = 0;
        if (std::isnan(padT)) padT = 0;
        if (std::isnan(padB)) padB = 0;
        padL += st.borderLeftWidth;
        padR += st.borderRightWidth;
        padT += st.borderTopWidth;
        padB += st.borderBottomWidth;
        float availW = std::max(1.0f, box.w - padL - padR);
        RichTextLayout rtl = computeRichTextLayout(node, availW, mLogicalW, mLogicalH, 1.0f, cr);
        if (!rtl.fragments.empty()) {
            float baseLineH = st.lineHeight > 0.0f
                                  ? (st.lineHeight <= 4.0f ? st.fontSize * st.lineHeight : st.lineHeight)
                                  : std::round(st.fontSize * 1.32f);
            float baseTop = padT;
            if (rtl.height > 0.5f && box.h > rtl.height + padT + padB && rtl.height <= baseLineH * 1.25f) {
                baseTop = std::max(padT, (box.h - rtl.height) * 0.5f);
            }
            paintRichTextLayout(cr, rtl, node, padL, baseTop, 1.0f,
                                [this](const std::string &src, DomNode *owner) {
                                    return resolveImageSurface(src, owner);
                                });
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
            const std::string &txt = *txtPtr;
            float padL = st.paddingLeft.resolve(box.w, mLogicalW, mLogicalH);
            float padR = st.paddingRight.resolve(box.w, mLogicalW, mLogicalH);
            float padT = st.paddingTop.resolve(box.w, mLogicalW, mLogicalH);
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

            selectUiFontFace(cr, defaultUiFontFamily(),
                             st.fontItalic ? CAIRO_FONT_SLANT_ITALIC : CAIRO_FONT_SLANT_NORMAL,
                             st.fontWeight >= 600 ? CAIRO_FONT_WEIGHT_BOLD : CAIRO_FONT_WEIGHT_NORMAL);
            cairo_set_font_size(cr, st.fontSize);
            cairo_font_extents_t fext{};
            cairo_font_extents(cr, &fext);
            cairo_set_source_rgba(cr, col.r, col.g, col.b, col.a);

            // Split into visual wrapped lines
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
                            popLastUtf8(drawLines.back());
                            drawLines.back() += "…";
                        }
                    } else {
                        cpOffsets.clear();
                        cpOffsets.push_back(0);
                        for (size_t p = 0; p < para.size();) {
                            p = nextUtf8(para, p);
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
                                        popLastUtf8(drawLines.back());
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
        }
    }

    // Children (with scroll offset if <scroller> / <list>)
    if (node->tag != "text" && node->tag != "richtext") {
        cairo_save(cr);
        if (node->isScrollable()) {
            cairo_translate(cr, std::round(-node->scrollX), std::round(-node->scrollY));
        }
        bool hasNonZeroZ = false;
        for (DomNode *ch : node->children) {
            if (ch && ch->style.zIndex != 0) {
                hasNonZeroZ = true;
                break;
            }
        }
        if (hasNonZeroZ) {
            std::vector<DomNode *> ordered = node->children;
            std::stable_sort(ordered.begin(), ordered.end(), [](const DomNode *a, const DomNode *b) {
                return (a ? a->style.zIndex : 0) < (b ? b->style.zIndex : 0);
            });
            for (DomNode *ch : ordered) {
                if (ch->tag == "#text" && node->children.size() > 1 && ch->isWhitespaceOnlyText()) {
                    continue;
                }
                paintNode(cr, ch);
            }
        } else {
            for (DomNode *ch : node->children) {
                if (ch->tag == "#text" && node->children.size() > 1 && ch->isWhitespaceOnlyText()) {
                    continue;
                }
                paintNode(cr, ch);
            }
        }
        cairo_restore(cr);

        // Subtle dark-mode scrollbar thumb for vertical & horizontal scrollers
        if (!zeroBox && node->isScrollable() && !node->isSliderCarousel()) {
            auto itSb = node->attrs.find("show-scrollbar");
            if (itSb == node->attrs.end()) itSb = node->attrs.find("showScrollbar");
            bool showBar = (itSb == node->attrs.end() || itSb->second != "false");
            if (showBar && node->isHorizontalScroller() && node->layout.contentW > box.w + 4.0f) {
                float ratio = box.w / node->layout.contentW;
                float thumbW = std::max(28.0f, box.w * ratio);
                float maxScroll = node->layout.contentW - box.w;
                float thumbX = (maxScroll > 0.0f) ? (node->scrollX / maxScroll) * (box.w - thumbW) : 0.0f;
                roundedRectPath(cr, thumbX + 6.0, box.h - 5.0, std::max(12.0f, thumbW - 12.0f), 3.0, 1.5);
                cairo_set_source_rgba(cr, 0.58, 0.60, 0.65, 0.50);
                cairo_fill(cr);
            } else if (showBar && !node->isHorizontalScroller() && node->layout.contentH > box.h + 4.0f) {
                float ratio = box.h / node->layout.contentH;
                float thumbH = std::max(18.0f, box.h * ratio);
                float maxScroll = node->layout.contentH - box.h;
                float thumbY = (maxScroll > 0.0f) ? (node->scrollY / maxScroll) * (box.h - thumbH) : 0.0f;
                roundedRectPath(cr, box.w - 4.0, thumbY + 2.0, 2.5, std::max(8.0f, thumbH - 4.0f), 1.25);
                cairo_set_source_rgba(cr, 0.55, 0.56, 0.60, 0.45);
                cairo_fill(cr);
            }
        }
    }

    if (doClip) {
        cairo_restore(cr);
    }

    // Borders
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
            cairo_set_source_rgba(cr, borderCol.r, borderCol.g,
                                  borderCol.b, borderCol.a);
            cairo_set_line_width(cr, bw);
            if (st.borderTopWidth > 0 && st.borderRightWidth > 0 &&
                st.borderBottomWidth > 0 && st.borderLeftWidth > 0) {
                nodeRoundedRectPath(cr, bw * 0.5, bw * 0.5, box.w - bw, box.h - bw, st, bw * 0.5);
                cairo_stroke(cr);
            } else {
                if (st.borderTopWidth > 0) {
                    cairo_set_line_width(cr, st.borderTopWidth);
                    cairo_move_to(cr, 0, st.borderTopWidth * 0.5);
                    cairo_line_to(cr, box.w, st.borderTopWidth * 0.5);
                    cairo_stroke(cr);
                }
                if (st.borderBottomWidth > 0) {
                    cairo_set_line_width(cr, st.borderBottomWidth);
                    cairo_move_to(cr, 0, box.h - st.borderBottomWidth * 0.5);
                    cairo_line_to(cr, box.w, box.h - st.borderBottomWidth * 0.5);
                    cairo_stroke(cr);
                }
                if (st.borderLeftWidth > 0) {
                    cairo_set_line_width(cr, st.borderLeftWidth);
                    cairo_move_to(cr, st.borderLeftWidth * 0.5, 0);
                    cairo_line_to(cr, st.borderLeftWidth * 0.5, box.h);
                    cairo_stroke(cr);
                }
                if (st.borderRightWidth > 0) {
                    cairo_set_line_width(cr, st.borderRightWidth);
                    cairo_move_to(cr, box.w - st.borderRightWidth * 0.5, 0);
                    cairo_line_to(cr, box.w - st.borderRightWidth * 0.5, box.h);
                    cairo_stroke(cr);
                }
            }
        }
    }

    if (useGroup) {
        cairo_pop_group_to_source(cr);
        cairo_paint_with_alpha(cr, nodeOpacity);
    }
    cairo_restore(cr);
}

void WlCairoWindow::openIme(const std::string &uuid, const std::string &initialText,
                            const std::string &placeholder, int maxLen, ImeFinishCallback cb,
                            int initialPage, void *ownerTag) {
    if (!mIme) return;
    mImeOwnerTag = ownerTag;
    mIme->setViewportHint(mLogicalW, mLogicalH);
    mIme->setVoiceCallback(mImeVoiceCb);
    mIme->setActiveChangedCallback(mImeActiveChangedCb);
    mIme->open(uuid, initialText, placeholder, maxLen, std::move(cb), initialPage);
    if (!mIme->isActive()) mImeOwnerTag = nullptr;
    mDirty = true;
}

void WlCairoWindow::closeIme(const std::string &uuid, bool invokeCancel) {
    if (!mIme || !mIme->isActive()) return;
    mIme->close(uuid, invokeCancel);
    if (!mIme->isActive()) mImeOwnerTag = nullptr;
    mDirty = true;
}

bool WlCairoWindow::isImeActive() const {
    return mIme && mIme->isActive();
}

std::string WlCairoWindow::activeImeUuid() const {
    return (mIme && mIme->isActive()) ? mIme->activeUuid() : std::string();
}

void WlCairoWindow::setImeVoiceCallback(ImeVoiceCallback cb) {
    mImeVoiceCb = std::move(cb);
    if (mIme) mIme->setVoiceCallback(mImeVoiceCb);
}

void WlCairoWindow::triggerImeVoiceToggle() {
    if (!mIme || !mIme->isActive() || !mImeVoiceCb) return;
    if (mIme->executeActionForTest("__VOICE_TOGGLE__")) {
        mDirty = true;
    }
}

void WlCairoWindow::setImeActiveChangedCallback(ImeActiveChangedCallback cb) {
    mImeActiveChangedCb = std::move(cb);
    if (mIme) mIme->setActiveChangedCallback(mImeActiveChangedCb);
}

void WlCairoWindow::setImeScanState(bool scanning) {
    if (!mIme) return;
    bool wasActive = mIme->isActive();
    std::string before = mIme->modalSignature();
    mIme->setScanState(scanning);
    if (wasActive && mIme->modalSignature() != before) mDirty = true;
}

void WlCairoWindow::setImeVoiceState(bool recording, bool transcribing) {
    if (!mIme) return;
    bool wasActive = mIme->isActive();
    std::string before = mIme->modalSignature();
    mIme->setVoiceState(recording, transcribing);
    if (wasActive && mIme->modalSignature() != before) mDirty = true;
}

void WlCairoWindow::appendImeText(const std::string &str) {
    if (!mIme || !mIme->isActive()) return;
    std::string before = mIme->modalSignature();
    mIme->appendExternalText(str);
    if (mIme->modalSignature() != before) mDirty = true;
}

void WlCairoWindow::updateImeVoicePartialText(const std::string &str) {
    if (!mIme || !mIme->isActive()) return;
    std::string before = mIme->modalSignature();
    mIme->updateVoicePartialText(str);
    if (mIme->modalSignature() != before) mDirty = true;
}

void WlCairoWindow::commitImeVoiceFinalText(const std::string &str) {
    if (!mIme || !mIme->isActive()) return;
    std::string before = mIme->modalSignature();
    mIme->commitVoiceFinalText(str);
    if (mIme->modalSignature() != before) mDirty = true;
}

void WlCairoWindow::cancelImeVoicePartialText() {
    if (!mIme || !mIme->isActive()) return;
    std::string before = mIme->modalSignature();
    mIme->cancelVoicePartialText();
    if (mIme->modalSignature() != before) mDirty = true;
}

bool WlCairoWindow::hasImeVoicePartialSpan() const {
    return mIme && mIme->hasNonEmptyVoiceSpan();
}

bool WlCairoWindow::isImeVoiceRecording() const {
    return mIme && mIme->isVoiceRecording();
}

std::string WlCairoWindow::imeText() const {
    return (mIme && mIme->isActive()) ? mIme->text() : std::string();
}

void WlCairoWindow::setImeLocalSendHint(const std::string &addr) {
    if (!mIme) return;
    bool wasActive = mIme->isActive();
    std::string before = mIme->modalSignature();
    mIme->setLocalSendHint(addr);
    if (wasActive && mIme->modalSignature() != before) mDirty = true;
}

std::string WlCairoWindow::imeLocalSendHint() const {
    return mIme ? mIme->localSendHint() : std::string();
}

void WlCairoWindow::showImeRemoteTextPrompt(uint64_t requestId, const std::string &source,
                                            const std::string &sender, const std::string &text,
                                            std::function<void(bool)> cb) {
    if (!mIme || !mIme->isActive()) {
        if (cb) cb(false);
        return;
    }
    std::string before = mIme->modalSignature();
    mIme->showRemoteTextPrompt(requestId, source, sender, text, std::move(cb));
    if (mIme->modalSignature() != before) mDirty = true;
}

void WlCairoWindow::dismissImeRemoteTextPrompt(uint64_t requestId) {
    if (!mIme) return;
    std::string before = mIme->modalSignature();
    mIme->dismissRemoteTextPrompt(requestId);
    if (mIme->modalSignature() != before) mDirty = true;
}

bool WlCairoWindow::hasImePendingRemoteText() const {
    return mIme && mIme->isActive() && mIme->hasPendingRemoteText();
}

bool WlCairoWindow::triggerImeActionForDiag(const std::string &action) {
    if (!mIme || !mIme->isActive()) return false;
    std::string before = mIme->modalSignature();
    bool ok = mIme->executeActionForTest(action);
    if (mIme->modalSignature() != before) mDirty = true;
    return ok;
}

void WlCairoWindow::paintImeOverlay(cairo_t *cr) {
    if (!mIme || !mIme->isActive()) return;
    mIme->paint(cr, mLogicalW, mLogicalH);
}

bool WlCairoWindow::handleImeTouch(TouchPhase phase, float lx, float ly) {
    if (!mIme || !mIme->isActive()) return false;
    std::string before = mIme->modalSignature();
    bool handled = mIme->handleTouch(static_cast<int>(phase), lx, ly, mLastTouchMs);
    if (mIme->modalSignature() != before) {
        mDirty = true;
    }
    return handled;
}

namespace {

struct PowerCardDef {
    const char *title;
    const char *sub;
    const char *act;
    double r, g, b;
};

static const PowerCardDef kPowerCards[4] = {
    {"息屏待机", "关闭背光省电", "SCREEN_OFF", 0.07, 0.07, 0.08},
    {"原厂系统", "切换回有道固件", "STOCK", 0.05, 0.16, 0.30},
    {"重启设备", "重新启动 OpenPenOS", "REBOOT", 0.07, 0.07, 0.08},
    {"关机", "安全关闭电源", "POWEROFF", 0.24, 0.06, 0.06},
};

} // namespace

void WlCairoWindow::rebuildPowerMenuButtons() {
    mPowerMenu.buttons.clear();
    const float W = static_cast<float>(std::max(320, mLogicalW));
    const float H = static_cast<float>(std::max(140, mLogicalH));
    const bool compact = (H < 210.0f);
    const float cancelX = W - 104.0f;
    const float cancelY = compact ? 8.0f : 12.0f;
    const float cancelH = compact ? 32.0f : 38.0f;
    mPowerMenu.buttons.push_back(KeyRect{cancelX, cancelY, 84, cancelH, "取消", "CANCEL"});
    float startX = 20.0f, gap = 14.0f;
    float cw = (W - 40.0f - 3 * gap) / 4.0f;
    float cy = compact ? 46.0f : 66.0f;
    float ch = std::max(compact ? 72.0f : 100.0f, H - cy - (compact ? 10.0f : 22.0f));
    for (int i = 0; i < 4; ++i) {
        float cx = startX + i * (cw + gap);
        mPowerMenu.buttons.push_back(KeyRect{cx, cy, cw, ch, kPowerCards[i].title, kPowerCards[i].act});
    }
}

void WlCairoWindow::openPowerMenu(PowerActionCallback cb) {
    mPowerMenu.active = true;
    ++mPowerMenu.openSeq;
    mPowerMenu.pressedAction.clear();
    mPowerMenu.cb = std::move(cb);
    rebuildPowerMenuButtons();
    mDirty = true;
}

void WlCairoWindow::closePowerMenu() {
    mPowerMenu.active = false;
    mPowerMenu.pressedAction.clear();
    mPowerMenu.cb = nullptr;
    mPowerMenu.buttons.clear();
    mDirty = true;
}

void WlCairoWindow::paintPowerMenuOverlay(cairo_t *cr) {
    if (!mPowerMenu.active) return;
    rebuildPowerMenuButtons();

    // Pure-black #000000 backdrop
    cairo_set_source_rgba(cr, 0.0, 0.0, 0.0, 1.0);
    cairo_rectangle(cr, 0, 0, mLogicalW, mLogicalH);
    cairo_fill(cr);

    const float W = static_cast<float>(std::max(320, mLogicalW));
    const float H = static_cast<float>(std::max(140, mLogicalH));
    const bool compact = (H < 210.0f);

    selectUiFontFace(cr, defaultUiFontFamily(), CAIRO_FONT_SLANT_NORMAL, CAIRO_FONT_WEIGHT_BOLD);
    cairo_set_font_size(cr, compact ? 19.0 : 22.0);
    cairo_set_source_rgba(cr, 0.96, 0.96, 0.98, 1.0);
    cairo_move_to(cr, 24.0, compact ? 30.0 : 38.0);
    cairo_show_text(cr, "电源与系统切换");

    // Cancel pill
    const float cancelX = W - 104.0f;
    const float cancelY = compact ? 8.0f : 12.0f;
    const float cancelH = compact ? 32.0f : 38.0f;
    bool cancelPressed = (mPowerMenu.pressedAction == "CANCEL");
    roundedRectPath(cr, cancelX, cancelY, 84, cancelH, compact ? 8.0 : 10.0);
    cairo_set_source_rgba(cr, cancelPressed ? 0.22 : 0.10, cancelPressed ? 0.23 : 0.10, cancelPressed ? 0.26 : 0.12, 1.0);
    cairo_fill_preserve(cr);
    cairo_set_source_rgba(cr, cancelPressed ? 0.45 : 0.22, cancelPressed ? 0.46 : 0.22, cancelPressed ? 0.52 : 0.25, 1.0);
    cairo_set_line_width(cr, 1.0);
    cairo_stroke(cr);
    cairo_set_font_size(cr, compact ? 16.0 : 18.0);
    cairo_set_source_rgba(cr, 0.90, 0.90, 0.92, 1.0);
    cairo_move_to(cr, cancelX + 24.0f, cancelY + (compact ? 22.0f : 25.0f));
    cairo_show_text(cr, "取消");

    float startX = 20.0f, gap = 14.0f;
    float cw = (W - 40.0f - 3 * gap) / 4.0f;
    float cy = compact ? 46.0f : 66.0f;
    float ch = std::max(compact ? 72.0f : 100.0f, H - cy - (compact ? 10.0f : 22.0f));
    for (int i = 0; i < 4; ++i) {
        float cx = startX + i * (cw + gap);
        bool pressed = (mPowerMenu.pressedAction == kPowerCards[i].act);
        double boost = pressed ? 0.10 : 0.0;
        roundedRectPath(cr, cx, cy, cw, ch, compact ? 10.0 : 14.0);
        cairo_set_source_rgba(cr, std::min(1.0, kPowerCards[i].r + boost),
                              std::min(1.0, kPowerCards[i].g + boost),
                              std::min(1.0, kPowerCards[i].b + boost), 1.0);
        cairo_fill_preserve(cr);
        cairo_set_source_rgba(cr, pressed ? 0.48 : 0.20, pressed ? 0.50 : 0.21, pressed ? 0.56 : 0.24, 1.0);
        cairo_set_line_width(cr, pressed ? 1.5 : 1.0);
        cairo_stroke(cr);

        selectUiFontFace(cr, defaultUiFontFamily(), CAIRO_FONT_SLANT_NORMAL, CAIRO_FONT_WEIGHT_BOLD);
        cairo_set_font_size(cr, compact ? 18.0 : 22.0);
        cairo_text_extents_t ext{};
        cairo_text_extents(cr, kPowerCards[i].title, &ext);
        cairo_set_source_rgba(cr, 0.97, 0.97, 0.99, 1.0);
        cairo_move_to(cr, cx + (cw - ext.width) * 0.5, cy + ch * 0.47);
        cairo_show_text(cr, kPowerCards[i].title);

        selectUiFontFace(cr, defaultUiFontFamily(), CAIRO_FONT_SLANT_NORMAL, CAIRO_FONT_WEIGHT_NORMAL);
        cairo_set_font_size(cr, compact ? 13.0 : 15.0);
        cairo_text_extents(cr, kPowerCards[i].sub, &ext);
        cairo_set_source_rgba(cr, 0.65, 0.66, 0.70, 1.0);
        cairo_move_to(cr, cx + (cw - ext.width) * 0.5, cy + ch * 0.70);
        cairo_show_text(cr, kPowerCards[i].sub);
    }
}

bool WlCairoWindow::handlePowerMenuTouch(TouchPhase phase, float lx, float ly) {
    if (mPowerMenu.buttons.empty()) {
        rebuildPowerMenuButtons();
    }

    auto hitAction = [&](float margin) -> std::string {
        std::string best;
        float bestD2 = margin * margin;
        for (const auto &b : mPowerMenu.buttons) {
            if (lx >= b.x && lx <= b.x + b.w && ly >= b.y && ly <= b.y + b.h) {
                return b.action;
            }
            float cx = std::clamp(lx, b.x, b.x + b.w);
            float cy = std::clamp(ly, b.y, b.y + b.h);
            float d2 = (lx - cx) * (lx - cx) + (ly - cy) * (ly - cy);
            if (d2 <= bestD2) {
                bestD2 = d2;
                best = b.action;
            }
        }
        return best;
    };

    if (phase == TouchPhase::Cancel) {
        mPowerMenu.pressedAction.clear();
        mDirty = true;
        return true;
    }
    if (phase == TouchPhase::Down) {
        mPowerMenu.downX = lx;
        mPowerMenu.downY = ly;
        mPowerMenu.pressedAction = hitAction(8.0f);
        mDirty = true;
        return true;
    }
    if (phase == TouchPhase::Move) {
        if (std::hypot(lx - mPowerMenu.downX, ly - mPowerMenu.downY) > 20.0f) {
            std::string cur = hitAction(6.0f);
            if (cur != mPowerMenu.pressedAction) {
                mPowerMenu.pressedAction = cur;
                mDirty = true;
            }
        }
        return true;
    }
    if (phase == TouchPhase::Up) {
        std::string action;
        if (std::hypot(lx - mPowerMenu.downX, ly - mPowerMenu.downY) <= 20.0f && !mPowerMenu.pressedAction.empty()) {
            action = mPowerMenu.pressedAction;
        } else {
            action = hitAction(8.0f);
            if (!mPowerMenu.pressedAction.empty() && action != mPowerMenu.pressedAction) {
                action.clear();
            }
        }
        mPowerMenu.pressedAction.clear();
        mDirty = true;
        if (!action.empty()) {
            auto cb = mPowerMenu.cb;
            closePowerMenu();
            if (cb) {
                if (action == "SCREEN_OFF") cb(PowerAction::ScreenOff);
                else if (action == "STOCK") cb(PowerAction::SwitchStock);
                else if (action == "REBOOT") cb(PowerAction::Reboot);
                else if (action == "POWEROFF") cb(PowerAction::PowerOff);
                else cb(PowerAction::Cancel);
            }
        }
        return true;
    }
    return true;
}

void WlCairoWindow::showIntentChooser(const std::string &title,
                                      const std::vector<IntentChooserItem> &items,
                                      bool allowDefaultToggle,
                                      IntentChooserCallback cb) {
    if (mIntentChooser.active && mIntentChooser.cb) {
        auto oldCb = std::move(mIntentChooser.cb);
        mIntentChooser.cb = nullptr;
        oldCb(-1, false);
    }
    mIntentChooser.active = true;
    ++mIntentChooser.openSeq;
    mIntentChooser.title = title.empty() ? "打开方式" : title;
    mIntentChooser.items = items;
    mIntentChooser.allowDefaultToggle = allowDefaultToggle;
    mIntentChooser.alwaysChecked = false;
    mIntentChooser.scrollX = 0.0f;
    mIntentChooser.maxScrollX = 0.0f;
    mIntentChooser.dragging = false;
    mIntentChooser.pressedIdx = -1;
    mIntentChooser.cb = std::move(cb);
    mDirty = true;
}

void WlCairoWindow::closeIntentChooser(bool invokeCancel) {
    if (!mIntentChooser.active) return;
    auto cb = std::move(mIntentChooser.cb);
    mIntentChooser.active = false;
    mIntentChooser.items.clear();
    mIntentChooser.pressedIdx = -1;
    mIntentChooser.dragging = false;
    mIntentChooser.scrollX = 0.0f;
    mIntentChooser.maxScrollX = 0.0f;
    mIntentChooser.cb = nullptr;
    mDirty = true;
    if (invokeCancel && cb) {
        cb(-1, false);
    }
}

void WlCairoWindow::paintIntentChooserOverlay(cairo_t *cr) {
    if (!mIntentChooser.active) return;

    cairo_set_source_rgba(cr, 0.0, 0.0, 0.0, 1.0);
    cairo_rectangle(cr, 0, 0, mLogicalW, mLogicalH);
    cairo_fill(cr);

    const float W = static_cast<float>(std::max(320, mLogicalW));
    const float H = static_cast<float>(std::max(140, mLogicalH));
    const bool compact = (H < 210.0f);

    const float padX = 20.0f;
    const float headerY = compact ? 8.0f : 12.0f;
    const float pillH = compact ? 30.0f : 34.0f;
    const float cancelW = 76.0f;
    const float cancelX = W - padX - cancelW;
    const float alwaysW = mIntentChooser.allowDefaultToggle ? 88.0f : 0.0f;
    const float alwaysX = mIntentChooser.allowDefaultToggle ? (cancelX - 10.0f - alwaysW) : cancelX;
    const float titleMaxW = std::max(80.0f, alwaysX - padX - 12.0f);

    // Header Title (clipped)
    cairo_save(cr);
    cairo_rectangle(cr, padX, headerY, titleMaxW, pillH);
    cairo_clip(cr);
    selectUiFontFace(cr, defaultUiFontFamily(), CAIRO_FONT_SLANT_NORMAL, CAIRO_FONT_WEIGHT_BOLD);
    cairo_set_font_size(cr, compact ? 17.0 : 20.0);
    cairo_set_source_rgba(cr, 0.96, 0.97, 0.99, 1.0);
    cairo_move_to(cr, padX, headerY + (compact ? 21.0 : 24.0));
    cairo_show_text(cr, mIntentChooser.title.c_str());
    cairo_restore(cr);

    // Optional "[ ] 始终" toggle pill
    if (mIntentChooser.allowDefaultToggle) {
        bool on = mIntentChooser.alwaysChecked;
        bool pressed = (mIntentChooser.pressedIdx == -3);
        roundedRectPath(cr, alwaysX, headerY, alwaysW, pillH, pillH * 0.5);
        if (on) {
            cairo_set_source_rgba(cr, 0.16, 0.28, 0.45, 1.0);
        } else {
            cairo_set_source_rgba(cr, pressed ? 0.20 : 0.10, pressed ? 0.22 : 0.11, pressed ? 0.26 : 0.13, 1.0);
        }
        cairo_fill_preserve(cr);
        cairo_set_source_rgba(cr, on ? 0.52 : 0.26, on ? 0.72 : 0.28, on ? 0.98 : 0.32, 1.0);
        cairo_set_line_width(cr, 1.0);
        cairo_stroke(cr);

        selectUiFontFace(cr, defaultUiFontFamily(), CAIRO_FONT_SLANT_NORMAL, CAIRO_FONT_WEIGHT_NORMAL);
        cairo_set_font_size(cr, compact ? 13.0 : 14.0);
        cairo_set_source_rgba(cr, on ? 0.92 : 0.80, on ? 0.96 : 0.82, 0.99, 1.0);
        cairo_move_to(cr, alwaysX + 14.0f, headerY + (compact ? 20.0 : 22.0));
        cairo_show_text(cr, on ? "✓ 始终" : "仅这次");
    }

    // Cancel pill
    {
        bool pressed = (mIntentChooser.pressedIdx == -2);
        roundedRectPath(cr, cancelX, headerY, cancelW, pillH, pillH * 0.5);
        cairo_set_source_rgba(cr, pressed ? 0.22 : 0.10, pressed ? 0.23 : 0.10, pressed ? 0.26 : 0.12, 1.0);
        cairo_fill_preserve(cr);
        cairo_set_source_rgba(cr, pressed ? 0.45 : 0.24, pressed ? 0.46 : 0.24, pressed ? 0.52 : 0.28, 1.0);
        cairo_set_line_width(cr, 1.0);
        cairo_stroke(cr);

        selectUiFontFace(cr, defaultUiFontFamily(), CAIRO_FONT_SLANT_NORMAL, CAIRO_FONT_WEIGHT_NORMAL);
        cairo_set_font_size(cr, compact ? 14.0 : 15.0);
        cairo_set_source_rgba(cr, 0.92, 0.93, 0.96, 1.0);
        cairo_text_extents_t ext{};
        cairo_text_extents(cr, "取消", &ext);
        cairo_move_to(cr, cancelX + (cancelW - ext.width) * 0.5, headerY + (compact ? 20.0 : 22.0));
        cairo_show_text(cr, "取消");
    }

    const size_t count = mIntentChooser.items.size();
    const float gap = 12.0f;
    const float listTop = compact ? 46.0f : 58.0f;
    const float cardH = std::max(compact ? 74.0f : 112.0f, H - listTop - (compact ? 10.0f : 18.0f));
    const float visibleW = W - padX * 2.0f;
    const float cardW = (count <= 3)
                            ? std::max(140.0f, (visibleW - gap * static_cast<float>(std::max<size_t>(1, count) - 1)) /
                                                   static_cast<float>(std::max<size_t>(1, count)))
                            : std::max(168.0f, (visibleW - gap * 2.0f) / 3.2f);
    const float totalContentW = (count > 0)
                                    ? (static_cast<float>(count) * cardW + static_cast<float>(count - 1) * gap)
                                    : 0.0f;
    mIntentChooser.maxScrollX = std::max(0.0f, totalContentW - visibleW);
    mIntentChooser.scrollX = std::clamp(mIntentChooser.scrollX, 0.0f, mIntentChooser.maxScrollX);

    cairo_save(cr);
    cairo_rectangle(cr, padX, listTop, visibleW, cardH);
    cairo_clip(cr);

    for (size_t i = 0; i < count; ++i) {
        const auto &it = mIntentChooser.items[i];
        float cx = padX + static_cast<float>(i) * (cardW + gap) - mIntentChooser.scrollX;
        if (cx + cardW < padX || cx > W - padX) continue;

        bool pressed = (mIntentChooser.pressedIdx == static_cast<int>(i));
        double boost = pressed ? 0.08 : 0.0;
        roundedRectPath(cr, cx, listTop, cardW, cardH, compact ? 12.0 : 16.0);
        cairo_set_source_rgba(cr, 0.11 + boost, 0.12 + boost, 0.15 + boost, 1.0);
        cairo_fill_preserve(cr);
        cairo_set_source_rgba(cr, pressed ? 0.55 : 0.24, pressed ? 0.72 : 0.26, pressed ? 0.98 : 0.30, 1.0);
        cairo_set_line_width(cr, pressed ? 1.6 : 1.0);
        cairo_stroke(cr);

        const float iconSz = compact ? 32.0f : 42.0f;
        const float iconX = cx + (cardW - iconSz) * 0.5f;
        const float iconY = listTop + (compact ? 10.0f : 14.0f);
        cairo_surface_t *iconSurf = (!it.iconPath.empty()) ? resolveImageSurface(it.iconPath, nullptr) : nullptr;
        if (iconSurf && cairo_surface_status(iconSurf) == CAIRO_STATUS_SUCCESS) {
            int iw = cairo_image_surface_get_width(iconSurf);
            int ih = cairo_image_surface_get_height(iconSurf);
            if (iw > 0 && ih > 0) {
                cairo_save(cr);
                roundedRectPath(cr, iconX, iconY, iconSz, iconSz, 8.0);
                cairo_clip(cr);
                cairo_translate(cr, iconX, iconY);
                cairo_scale(cr, static_cast<double>(iconSz) / iw, static_cast<double>(iconSz) / ih);
                cairo_set_source_surface(cr, iconSurf, 0, 0);
                cairo_paint(cr);
                cairo_restore(cr);
            }
        } else {
            roundedRectPath(cr, iconX, iconY, iconSz, iconSz, 8.0);
            cairo_set_source_rgba(cr, 0.22, 0.36, 0.58, 1.0);
            cairo_fill(cr);
            selectUiFontFace(cr, defaultUiFontFamily(), CAIRO_FONT_SLANT_NORMAL, CAIRO_FONT_WEIGHT_BOLD);
            cairo_set_font_size(cr, compact ? 15.0 : 18.0);
            cairo_set_source_rgba(cr, 0.95, 0.97, 1.0, 1.0);
            std::string initial = it.appName.empty() ? "A" : it.appName.substr(0, 1);
            cairo_text_extents_t ext{};
            cairo_text_extents(cr, initial.c_str(), &ext);
            cairo_move_to(cr, iconX + (iconSz - ext.width) * 0.5, iconY + (iconSz + ext.height) * 0.5);
            cairo_show_text(cr, initial.c_str());
        }

        cairo_save(cr);
        cairo_rectangle(cr, cx + 8.0f, iconY + iconSz + 4.0f, cardW - 16.0f, cardH - (iconY + iconSz - listTop) - 6.0f);
        cairo_clip(cr);
        selectUiFontFace(cr, defaultUiFontFamily(), CAIRO_FONT_SLANT_NORMAL, CAIRO_FONT_WEIGHT_BOLD);
        cairo_set_font_size(cr, compact ? 14.0 : 16.0);
        cairo_set_source_rgba(cr, 0.95, 0.96, 0.98, 1.0);
        cairo_text_extents_t tExt{};
        cairo_text_extents(cr, it.appName.c_str(), &tExt);
        float tx = cx + std::max(8.0f, (cardW - static_cast<float>(tExt.width)) * 0.5f);
        float ty = iconY + iconSz + (compact ? 18.0f : 22.0f);
        cairo_move_to(cr, tx, ty);
        cairo_show_text(cr, it.appName.c_str());

        if (!it.subtitle.empty()) {
            selectUiFontFace(cr, defaultUiFontFamily(), CAIRO_FONT_SLANT_NORMAL, CAIRO_FONT_WEIGHT_NORMAL);
            cairo_set_font_size(cr, compact ? 11.0 : 12.5);
            cairo_set_source_rgba(cr, 0.68, 0.72, 0.78, 1.0);
            cairo_text_extents_t sExt{};
            cairo_text_extents(cr, it.subtitle.c_str(), &sExt);
            float sx = cx + std::max(8.0f, (cardW - static_cast<float>(sExt.width)) * 0.5f);
            cairo_move_to(cr, sx, ty + (compact ? 15.0f : 18.0f));
            cairo_show_text(cr, it.subtitle.c_str());
        }
        cairo_restore(cr);
    }
    cairo_restore(cr);
}

bool WlCairoWindow::handleIntentChooserTouch(TouchPhase phase, float lx, float ly) {
    if (!mIntentChooser.active) return false;

    const float W = static_cast<float>(std::max(320, mLogicalW));
    const float H = static_cast<float>(std::max(140, mLogicalH));
    const bool compact = (H < 210.0f);
    const float padX = 20.0f;
    const float headerY = compact ? 8.0f : 12.0f;
    const float pillH = compact ? 30.0f : 34.0f;
    const float cancelW = 76.0f;
    const float cancelX = W - padX - cancelW;
    const float alwaysW = mIntentChooser.allowDefaultToggle ? 88.0f : 0.0f;
    const float alwaysX = mIntentChooser.allowDefaultToggle ? (cancelX - 10.0f - alwaysW) : cancelX;
    const float listTop = compact ? 46.0f : 58.0f;
    const float cardH = std::max(compact ? 74.0f : 112.0f, H - listTop - (compact ? 10.0f : 18.0f));
    const float visibleW = W - padX * 2.0f;
    const size_t count = mIntentChooser.items.size();
    const float gap = 12.0f;
    const float cardW = (count <= 3)
                            ? std::max(140.0f, (visibleW - gap * static_cast<float>(std::max<size_t>(1, count) - 1)) /
                                                   static_cast<float>(std::max<size_t>(1, count)))
                            : std::max(168.0f, (visibleW - gap * 2.0f) / 3.2f);

    auto hitTarget = [&]() -> int {
        if (ly >= headerY - 6.0f && ly <= headerY + pillH + 6.0f) {
            if (lx >= cancelX - 6.0f && lx <= cancelX + cancelW + 6.0f) return -2;
            if (mIntentChooser.allowDefaultToggle &&
                lx >= alwaysX - 6.0f && lx <= alwaysX + alwaysW + 6.0f) return -3;
        }
        if (lx >= padX && lx <= W - padX && ly >= listTop && ly <= listTop + cardH) {
            float contentX = (lx - padX) + mIntentChooser.scrollX;
            for (size_t i = 0; i < count; ++i) {
                float cx = static_cast<float>(i) * (cardW + gap);
                if (contentX >= cx && contentX <= cx + cardW) {
                    return static_cast<int>(i);
                }
            }
        }
        return -1;
    };

    if (phase == TouchPhase::Cancel) {
        mIntentChooser.pressedIdx = -1;
        mIntentChooser.dragging = false;
        mDirty = true;
        return true;
    }
    if (phase == TouchPhase::Down) {
        mIntentChooser.downX = mIntentChooser.lastX = lx;
        mIntentChooser.downY = ly;
        mIntentChooser.dragging = false;
        mIntentChooser.pressedIdx = hitTarget();
        mDirty = true;
        return true;
    }
    if (phase == TouchPhase::Move) {
        if (mIntentChooser.maxScrollX > 0.5f &&
            (mIntentChooser.dragging || std::fabs(lx - mIntentChooser.downX) > 10.0f)) {
            mIntentChooser.dragging = true;
            mIntentChooser.pressedIdx = -1;
            float dx = lx - mIntentChooser.lastX;
            mIntentChooser.scrollX = std::clamp(mIntentChooser.scrollX - dx, 0.0f, mIntentChooser.maxScrollX);
            mDirty = true;
        }
        mIntentChooser.lastX = lx;
        return true;
    }
    if (phase == TouchPhase::Up) {
        int target = mIntentChooser.dragging ? -1 : hitTarget();
        if (target == -1 && !mIntentChooser.dragging &&
            std::hypot(lx - mIntentChooser.downX, ly - mIntentChooser.downY) <= 18.0f) {
            target = mIntentChooser.pressedIdx;
        }
        mIntentChooser.pressedIdx = -1;
        mIntentChooser.dragging = false;
        mDirty = true;
        if (target == -3 && mIntentChooser.allowDefaultToggle) {
            mIntentChooser.alwaysChecked = !mIntentChooser.alwaysChecked;
            return true;
        }
        if (target == -2) {
            closeIntentChooser(/*invokeCancel=*/true);
            return true;
        }
        if (target >= 0 && static_cast<size_t>(target) < count) {
            bool setDef = mIntentChooser.allowDefaultToggle && mIntentChooser.alwaysChecked;
            auto cb = std::move(mIntentChooser.cb);
            mIntentChooser.cb = nullptr;
            closeIntentChooser(/*invokeCancel=*/false);
            if (cb) cb(target, setDef);
            return true;
        }
        return true;
    }
    return true;
}

void WlCairoWindow::paintToastOverlay(cairo_t *cr) {
    if (mToast.text.empty()) return;
    selectUiFontFace(cr, defaultUiFontFamily(), CAIRO_FONT_SLANT_NORMAL, CAIRO_FONT_WEIGHT_NORMAL);
    cairo_set_font_size(cr, 19.0);
    cairo_text_extents_t ext{};
    cairo_text_extents(cr, mToast.text.c_str(), &ext);
    cairo_font_extents_t fext{};
    cairo_font_extents(cr, &fext);

    double tw = std::min<double>(mLogicalW - 48.0, (ext.x_advance > 0 ? ext.x_advance : ext.width) + 36.0);
    double th = 42.0;
    double tx = (mLogicalW - tw) * 0.5;
    double ty = mLogicalH - th - 16.0;

    roundedRectPath(cr, tx, ty, tw, th, 21.0);
    cairo_set_source_rgba(cr, 0.08, 0.08, 0.10, 0.96);
    cairo_fill_preserve(cr);
    cairo_set_source_rgba(cr, 0.25, 0.26, 0.30, 1.0);
    cairo_set_line_width(cr, 1.0);
    cairo_stroke(cr);

    cairo_save(cr);
    cairo_rectangle(cr, tx + 14.0, ty, tw - 28.0, th);
    cairo_clip(cr);
    cairo_set_source_rgba(cr, 0.97, 0.97, 0.99, 1.0);
    double textX = tx + std::max(14.0, (tw - (ext.x_advance > 0 ? ext.x_advance : ext.width)) * 0.5);
    double textY = ty + (th + fext.ascent - fext.descent) * 0.5;
    cairo_move_to(cr, textX, textY);
    cairo_show_text(cr, mToast.text.c_str());
    cairo_restore(cr);
}

void WlCairoWindow::headsUpBounds(double &outX, double &outY, double &outW, double &outH) const {
    outW = std::clamp(static_cast<double>(mLogicalW) * 0.56, 280.0, 480.0);
    outH = 44.0;
    outX = (static_cast<double>(mLogicalW) - outW) * 0.5;
    outY = 6.0 + static_cast<double>(mHeadsUp.dragOffsetY);
}

std::string WlCairoWindow::hudOverlaySignature() const {
    std::string sig = mToast.text;
    if (mHeadsUp.active) {
        sig += "|HU:" + std::to_string(mHeadsUp.id) + ":" + mHeadsUp.title + ":" +
               mHeadsUp.body + ":" + std::to_string(static_cast<int>(std::lround(mHeadsUp.dragOffsetY)));
    }
    return sig;
}

void WlCairoWindow::paintHeadsUpOverlay(cairo_t *cr) {
    if (!mHeadsUp.active) return;
    double bx = 0.0, by = 0.0, bw = 0.0, bh = 0.0;
    headsUpBounds(bx, by, bw, bh);
    if (by + bh <= 0.0) return;

    cairo_save(cr);
    roundedRectPath(cr, bx, by, bw, bh, bh * 0.5);
    cairo_set_source_rgba(cr, 0.118, 0.122, 0.145, 0.96); // #1E1F25
    cairo_fill_preserve(cr);
    cairo_set_source_rgba(cr, 0.267, 0.278, 0.310, 1.0); // #44474F
    cairo_set_line_width(cr, 1.2);
    cairo_stroke(cr);

    // M3 primary accent indicator dot
    cairo_new_sub_path(cr);
    cairo_arc(cr, bx + 20.0, by + bh * 0.5, 5.0, 0.0, 2.0 * M_PI);
    cairo_set_source_rgba(cr, 0.659, 0.780, 0.980, 1.0); // #A8C7FA
    cairo_fill(cr);

    const double textX = bx + 34.0;
    const double textMaxW = std::max(40.0, bw - 50.0);
    cairo_rectangle(cr, textX, by + 2.0, textMaxW, bh - 4.0);
    cairo_clip(cr);

    const std::string header = mHeadsUp.appName.empty()
                                   ? mHeadsUp.title
                                   : (mHeadsUp.title.empty() ? mHeadsUp.appName : (mHeadsUp.appName + " · " + mHeadsUp.title));
    if (!mHeadsUp.body.empty()) {
        selectUiFontFace(cr, defaultUiFontFamily(), CAIRO_FONT_SLANT_NORMAL, CAIRO_FONT_WEIGHT_BOLD);
        cairo_set_font_size(cr, 14.0);
        cairo_set_source_rgba(cr, 0.886, 0.886, 0.914, 1.0); // #E2E2E9
        cairo_move_to(cr, textX, by + 18.0);
        cairo_show_text(cr, header.c_str());

        selectUiFontFace(cr, defaultUiFontFamily(), CAIRO_FONT_SLANT_NORMAL, CAIRO_FONT_WEIGHT_NORMAL);
        cairo_set_font_size(cr, 12.5);
        cairo_set_source_rgba(cr, 0.769, 0.776, 0.816, 1.0); // #C4C6D0
        cairo_move_to(cr, textX, by + 35.0);
        cairo_show_text(cr, mHeadsUp.body.c_str());
    } else {
        selectUiFontFace(cr, defaultUiFontFamily(), CAIRO_FONT_SLANT_NORMAL, CAIRO_FONT_WEIGHT_BOLD);
        cairo_set_font_size(cr, 15.0);
        cairo_set_source_rgba(cr, 0.886, 0.886, 0.914, 1.0);
        cairo_move_to(cr, textX, by + 27.0);
        cairo_show_text(cr, header.c_str());
    }
    cairo_restore(cr);
}

void WlCairoWindow::paintHudOverlays(cairo_t *cr) {
    paintHeadsUpOverlay(cr);
    paintToastOverlay(cr);
}

bool WlCairoWindow::handleHeadsUpTouch(TouchPhase phase, float lx, float ly) {
    if (!mHeadsUp.active) return false;
    double bx = 0.0, by = 0.0, bw = 0.0, bh = 0.0;
    headsUpBounds(bx, by, bw, bh);

    if (phase == TouchPhase::Down) {
        if (lx >= bx - 6.0 && lx <= bx + bw + 6.0 && ly >= 0.0 && ly <= by + bh + 8.0) {
            mHeadsUp.dragging = true;
            mHeadsUp.downX = lx;
            mHeadsUp.downY = ly;
            mHeadsUp.dragOffsetY = 0.0f;
            mDirty = true;
            return true;
        }
        return false;
    }
    if (!mHeadsUp.dragging) return false;

    if (phase == TouchPhase::Move) {
        float dy = ly - mHeadsUp.downY;
        mHeadsUp.dragOffsetY = (dy < 0.0f) ? std::max(-48.0f, dy) : 0.0f;
        mDirty = true;
        return true;
    }

    mHeadsUp.dragging = false;
    float dx = lx - mHeadsUp.downX;
    float dy = ly - mHeadsUp.downY;
    if (phase == TouchPhase::Cancel || dy <= -12.0f) {
        dismissHeadsUpBanner();
        return true;
    }
    if (std::fabs(dx) < 16.0f && std::fabs(dy) < 16.0f) {
        std::string url = mHeadsUp.actionUrl;
        auto cb = mHeadsUpActionCb;
        dismissHeadsUpBanner();
        if (cb && !url.empty()) cb(url);
        return true;
    }
    mHeadsUp.dragOffsetY = 0.0f;
    mDirty = true;
    return true;
}

void WlCairoWindow::setGripHand(PenGripHand hand) {
    const auto &prof = activeDeviceProfile();
    if (!prof.supportsLeftHandMode) {
        hand = PenGripHand::Right;
    }
    bool rot180 = !prof.quirks.westonHandlesSpinRotation &&
                  (gripHandScreenRotationDeg(hand, prof.gripRightRotates180, prof.supportsLeftHandMode) == 180);
    if (mGripHand == hand && mRotate180 == rot180) return;
    mGripHand = hand;
    mRotate180 = rot180;
    mDirty = true;
}

void WlCairoWindow::setSlideOverlay(DomNode *overlayRoot,
                                    float overlayOffsetY,
                                    const std::string &overlayWorkspaceDir,
                                    const std::string &overlayDataDir,
                                    const std::string &overlayAppId) {
    const bool changed = (mSlideOverlay.root != overlayRoot) ||
                         (std::fabs(mSlideOverlay.offsetY - overlayOffsetY) > 0.1f) ||
                         (mSlideOverlay.workspaceDir != overlayWorkspaceDir);
    mSlideOverlay.root = overlayRoot;
    mSlideOverlay.offsetY = overlayOffsetY;
    mSlideOverlay.workspaceDir = overlayWorkspaceDir;
    mSlideOverlay.dataDir = overlayDataDir;
    mSlideOverlay.appId = overlayAppId;
    if (changed) mDirty = true;
}

void WlCairoWindow::clearSlideOverlay() {
    if (!mSlideOverlay.root) return;
    mSlideOverlay.root = nullptr;
    mSlideOverlay.offsetY = 0.0f;
    mSlideOverlay.workspaceDir.clear();
    mSlideOverlay.dataDir.clear();
    mSlideOverlay.appId.clear();
    mDirty = true;
}

void WlCairoWindow::paintScene(cairo_t *cr, DomNode *root, bool flip180) {
    // Pure-black 0xFF000000 across the entire physical surface (including off-strip rows!)
    cairo_save(cr);
    cairo_set_operator(cr, CAIRO_OPERATOR_SOURCE);
    cairo_set_source_rgba(cr, 0.0, 0.0, 0.0, 1.0);
    cairo_paint(cr);
    cairo_restore(cr);

    bool prevFlip = mSceneFlip180;
    mSceneFlip180 = flip180;

    cairo_save(cr);
    if (flip180) {
        cairo_translate(cr, mBufW, mBufH);
        cairo_rotate(cr, M_PI);
    }
    cairo_translate(cr, 0.0, mStripMode ? mOffsetY : 0.0);
    cairo_rectangle(cr, 0.0, 0.0, mLogicalW, mLogicalH);
    cairo_clip(cr);

    if (mPowerMenu.active) {
        paintPowerMenuOverlay(cr);
    } else if (mIntentChooser.active) {
        paintIntentChooserOverlay(cr);
    } else if (isImeActive()) {
        paintImeOverlay(cr);
    } else {
        const bool overlayCoversAll = (mSlideOverlay.root != nullptr && mSlideOverlay.offsetY >= -0.5f);
        mActiveLayerOffsetY = 0.0f;
        if (root && !overlayCoversAll) {
            computeFlexLayout(root, static_cast<float>(mLogicalW), static_cast<float>(mLogicalH), mMeasureCr);
            paintNode(cr, root);
#if !defined(OF_DISPLAY_SHM_PROXY)
            paintHostVfbLayer(cr, root);
#endif
            if (mSlideOverlay.root && mSlideOverlay.offsetY > -static_cast<float>(mLogicalH) + 0.5f) {
                float progress = std::clamp(1.0f + mSlideOverlay.offsetY / std::max(1.0f, static_cast<float>(mLogicalH)),
                                            0.0f, 1.0f);
                if (progress > 0.01f) {
                    cairo_set_source_rgba(cr, 0.0, 0.0, 0.0, 0.42 * progress);
                    cairo_rectangle(cr, 0.0, 0.0, mLogicalW, mLogicalH);
                    cairo_fill(cr);
                }
            }
        }
        if (mSlideOverlay.root && mSlideOverlay.offsetY > -static_cast<float>(mLogicalH) + 0.5f) {
            std::string savedWs = mWorkspaceDir;
            std::string savedData = mDataDir;
            std::string savedApp = mAppId;
            if (!mSlideOverlay.workspaceDir.empty()) {
                mWorkspaceDir = mSlideOverlay.workspaceDir;
                mDataDir = mSlideOverlay.dataDir;
                mAppId = mSlideOverlay.appId;
            }
            float dy = std::round(mSlideOverlay.offsetY);
            mActiveLayerOffsetY = dy;
            cairo_save(cr);
            cairo_translate(cr, 0.0, dy);
            cairo_rectangle(cr, 0.0, 0.0, mLogicalW, mLogicalH);
            cairo_clip(cr);
            computeFlexLayout(mSlideOverlay.root, static_cast<float>(mLogicalW), static_cast<float>(mLogicalH), mMeasureCr);
            paintNode(cr, mSlideOverlay.root);
            cairo_restore(cr);
            mActiveLayerOffsetY = 0.0f;
            mWorkspaceDir = std::move(savedWs);
            mDataDir = std::move(savedData);
            mAppId = std::move(savedApp);
        }
    }
    paintHudOverlays(cr);
    if (mTouchDiagOverlay && mHasLastTouch) {
        cairo_save(cr);
        const double cx = mLastTouchLx;
        const double cy = mLastTouchLy;
        cairo_set_source_rgba(cr, 0.0, 0.95, 0.45, 0.92);
        cairo_set_line_width(cr, 1.5);
        cairo_move_to(cr, cx - 14.0, cy);
        cairo_line_to(cr, cx + 14.0, cy);
        cairo_move_to(cr, cx, cy - 14.0);
        cairo_line_to(cr, cx, cy + 14.0);
        cairo_stroke(cr);
        cairo_arc(cr, cx, cy, 6.0, 0.0, 2.0 * M_PI);
        cairo_stroke(cr);

        char tbuf[48];
        snprintf(tbuf, sizeof(tbuf), "(%.0f,%.0f)", cx, cy);
        cairo_set_font_size(cr, 12.0);
        double tx = std::clamp(cx + 10.0, 4.0, std::max(4.0, static_cast<double>(mLogicalW) - 86.0));
        double ty = (cy > 24.0) ? (cy - 18.0) : (cy + 8.0);
        cairo_set_source_rgba(cr, 0.0, 0.0, 0.0, 0.78);
        cairo_rectangle(cr, tx - 3.0, ty, 78.0, 16.0);
        cairo_fill(cr);
        cairo_set_source_rgba(cr, 0.2, 1.0, 0.55, 1.0);
        cairo_move_to(cr, tx, ty + 12.0);
        cairo_show_text(cr, tbuf);
        cairo_restore(cr);
    }
    cairo_restore(cr);
    mSceneFlip180 = prevFlip;
}

void WlCairoWindow::renderAndPresent(DomNode *root) {
#if defined(OF_DISPLAY_KMS)
    if (!mConfigured || !mKms || !mKms->isReady()) return;
    mKms->renderAndPresent([this, root](cairo_t *cr) {
        paintScene(cr, root, mRotate180);
    });
    mLastPresentMs = monotonicMs();
    mDirty = false;
#elif defined(OF_DISPLAY_SHM_PROXY)
    if (!mConfigured || !mShmProxy || !mShmProxy->isReady()) return;
    bool hasHole = false;
    auto checkHole = [&](auto &self, DomNode *n) -> void {
        if (!n || hasHole || n->style.displayNone) return;
        if (!n->style.visibilityHidden && n->style.opacity > 0.002f &&
            n->layout.w > 0.5f && n->layout.h > 0.5f && n->tag == "hole") {
            hasHole = true;
            return;
        }
        for (DomNode *ch : n->children) {
            self(self, ch);
            if (hasHole) return;
        }
    };
    if (root) {
        computeFlexLayout(root, static_cast<float>(mLogicalW), static_cast<float>(mLogicalH), mMeasureCr);
        checkHole(checkHole, root);
    }
    bool savedStrip = mStripMode;
    mStripMode = false;
    mShmProxy->renderAndPresent([this, root](cairo_t *cr) {
        paintScene(cr, root, false);
    }, hasHole);
    mStripMode = savedStrip;
    mLastPresentMs = monotonicMs();
    mDirty = false;
#elif defined(OF_DISPLAY_WAYLAND)
    if (!mConfigured || !mSurface || !mDisplay || mWlScreenPowerOff) return;

    auto syncOpaqueRegionForHoles = [&]() {
        if (!mCompositor || !mSurface) return;
        struct HoleRect { int x, y, w, h; };
        std::vector<HoleRect> holes;
        auto collectHoles = [&](auto &self, DomNode *n, float offX, float offY) -> void {
            if (!n || n->style.displayNone) return;
            const float x = offX + n->layout.x;
            const float y = offY + n->layout.y;
            const float w = n->layout.w;
            const float h = n->layout.h;
            if (!n->style.visibilityHidden && n->style.opacity > 0.002f &&
                w > 0.5f && h > 0.5f && n->tag == "hole") {
                float px = x;
                float py = y + (mStripMode ? static_cast<float>(mOffsetY) : 0.0f);
                float pw = w;
                float ph = h;
                if (mRotate180) {
                    px = static_cast<float>(mBufW) - (px + pw);
                    py = static_cast<float>(mBufH) - (py + ph);
                }
                int ix0 = std::clamp(static_cast<int>(std::floor(px)), 0, mBufW);
                int iy0 = std::clamp(static_cast<int>(std::floor(py)), 0, mBufH);
                int ix1 = std::clamp(static_cast<int>(std::ceil(px + pw)), 0, mBufW);
                int iy1 = std::clamp(static_cast<int>(std::ceil(py + ph)), 0, mBufH);
                if (ix1 > ix0 && iy1 > iy0) {
                    holes.push_back({ix0, iy0, ix1 - ix0, iy1 - iy0});
                }
            }
            for (DomNode *ch : n->children) {
                self(self, ch, x - n->scrollX, y - n->scrollY);
            }
        };
        if (!mPowerMenu.active && !isImeActive() && openfalcon::getExternalVideoUnderlaySeq() == 0) {
            const bool overlayCoversAll = (mSlideOverlay.root != nullptr && mSlideOverlay.offsetY >= -0.5f);
            if (root && !overlayCoversAll) {
                computeFlexLayout(root, static_cast<float>(mLogicalW), static_cast<float>(mLogicalH), mMeasureCr);
                collectHoles(collectHoles, root, 0.0f, 0.0f);
            }
            if (mSlideOverlay.root && mSlideOverlay.offsetY > -static_cast<float>(mLogicalH) + 0.5f) {
                computeFlexLayout(mSlideOverlay.root, static_cast<float>(mLogicalW), static_cast<float>(mLogicalH), mMeasureCr);
                collectHoles(collectHoles, mSlideOverlay.root, 0.0f, std::round(mSlideOverlay.offsetY));
            }
        }
        std::string nextSig;
        if (holes.empty()) {
            nextSig = "full";
        } else {
            for (const auto &hr : holes) {
                nextSig += std::to_string(hr.x) + "," + std::to_string(hr.y) + "," +
                           std::to_string(hr.w) + "," + std::to_string(hr.h) + ";";
            }
        }
        if (nextSig != mOpaqueRegionSig) {
            mOpaqueRegionSig = std::move(nextSig);
            struct wl_region *region = wl_compositor_create_region(mCompositor);
            wl_region_add(region, 0, 0, mBufW, mBufH);
            for (const auto &hr : holes) {
                wl_region_subtract(region, hr.x, hr.y, hr.w, hr.h);
            }
            wl_surface_set_opaque_region(mSurface, region);
            wl_region_destroy(region);
        }
    };
    syncOpaqueRegionForHoles();

    auto attachFrameCallback = [&]() {
        const int64_t presentNow = monotonicMs();
        if (!mFrameCallback && mSurface) {
            mFrameCallback = wl_surface_frame(mSurface);
            if (mFrameCallback) {
                wl_callback_add_listener(mFrameCallback, &kFrameListener, this);
                mFrameCallbackPending = true;
                mFrameCallbackArmedMs = presentNow;
            }
        }
        mLastPresentMs = presentNow;
    };

    if (mGlRenderer && mGlRenderer->isReady()) {
        bool hasModal = mPowerMenu.active || mIntentChooser.active || isImeActive();
        std::string modalSig;
        if (mPowerMenu.active) {
            modalSig = "PWR:" + std::to_string(mPowerMenu.openSeq) + ":" + mPowerMenu.pressedAction;
        } else if (mIntentChooser.active) {
            modalSig = "CHOOSER:" + std::to_string(mIntentChooser.openSeq) + ":" +
                       std::to_string(mIntentChooser.pressedIdx) + ":" +
                       (mIntentChooser.alwaysChecked ? "1" : "0") + ":" +
                       std::to_string(static_cast<int>(std::lround(mIntentChooser.scrollX)));
        } else if (isImeActive()) {
            modalSig = mIme->modalSignature();
        }
        auto overlayResolver = [this](const std::string &src, DomNode *owner) -> cairo_surface_t * {
            if (mSlideOverlay.workspaceDir.empty()) return resolveImageSurface(src, owner);
            std::string savedWs = mWorkspaceDir;
            std::string savedData = mDataDir;
            std::string savedApp = mAppId;
            mWorkspaceDir = mSlideOverlay.workspaceDir;
            mDataDir = mSlideOverlay.dataDir;
            mAppId = mSlideOverlay.appId;
            cairo_surface_t *res = resolveImageSurface(src, owner);
            mWorkspaceDir = std::move(savedWs);
            mDataDir = std::move(savedData);
            mAppId = std::move(savedApp);
            return res;
        };
        attachFrameCallback();
        mGlRenderer->setSubtreePainter([this](cairo_t *rcr, DomNode *subRoot) {
            if (!rcr || !subRoot) return;
            const float sx = subRoot->layout.x;
            const float sy = subRoot->layout.y;
            const float sRot = subRoot->style.rotateDeg;
            const float sSx = subRoot->style.scaleX;
            const float sSy = subRoot->style.scaleY;
            subRoot->layout.x = 0.0f;
            subRoot->layout.y = 0.0f;
            subRoot->style.rotateDeg = 0.0f;
            subRoot->style.scaleX = 1.0f;
            subRoot->style.scaleY = 1.0f;
            paintNode(rcr, subRoot);
            subRoot->layout.x = sx;
            subRoot->layout.y = sy;
            subRoot->style.rotateDeg = sRot;
            subRoot->style.scaleX = sSx;
            subRoot->style.scaleY = sSy;
        });
        mGlRenderer->renderAndPresent(
            root,
            mStripMode,
            mLogicalW,
            mLogicalH,
            mOffsetY,
            mMeasureCr,
            [this](const std::string &src, DomNode *owner) { return resolveImageSurface(src, owner); },
            hasModal,
            modalSig,
            [this](cairo_t *cr) {
                if (mPowerMenu.active) paintPowerMenuOverlay(cr);
                else if (mIntentChooser.active) paintIntentChooserOverlay(cr);
                else if (isImeActive()) paintImeOverlay(cr);
            },
            hudOverlaySignature(),
            [this](cairo_t *cr) { paintHudOverlays(cr); },
            mRotate180,
            mSlideOverlay.root,
            mSlideOverlay.offsetY,
            mSlideOverlay.workspaceDir,
            overlayResolver);
        wl_display_flush(mDisplay);
        mDirty = false;
        return;
    }

    struct timespec ts0{}, ts1{};
    clock_gettime(CLOCK_MONOTONIC, &ts0);

    int idx = mBuffers[mCurBuf].busy ? (1 - mCurBuf) : mCurBuf;
    if (mBuffers[idx].busy) {
        // Both buffers busy; keep dirty flag set for next dispatch
        return;
    }
    mCurBuf = 1 - idx;
    ShmBuffer &buf = mBuffers[idx];

    cairo_t *cr = cairo_create(buf.cairoSurface);
    paintScene(cr, root, mRotate180);
    cairo_destroy(cr);
    cairo_surface_flush(buf.cairoSurface);

    attachFrameCallback();
    buf.busy = true;
    wl_surface_attach(mSurface, buf.buffer, 0, 0);
    wl_surface_damage_buffer(mSurface, 0, 0, mBufW, mBufH);
    wl_surface_commit(mSurface);
    wl_display_flush(mDisplay);
    mDirty = false;

    clock_gettime(CLOCK_MONOTONIC, &ts1);
    mLastShmFrameUs = (static_cast<int64_t>(ts1.tv_sec - ts0.tv_sec) * 1000000LL) +
                      (ts1.tv_nsec - ts0.tv_nsec) / 1000LL;
#else
    (void)root;
#endif
}

bool WlCairoWindow::captureViewportPng(const std::string &outPath, DomNode *root) {
#if defined(OF_DISPLAY_WAYLAND)
    if (mGlRenderer && mGlRenderer->isReady()) {
        bool hasModal = mPowerMenu.active || mIntentChooser.active || isImeActive();
        std::string modalSig;
        if (mPowerMenu.active) {
            modalSig = "PWR:" + std::to_string(mPowerMenu.openSeq) + ":" + mPowerMenu.pressedAction;
        } else if (mIntentChooser.active) {
            modalSig = "CHOOSER:" + std::to_string(mIntentChooser.openSeq) + ":" +
                       std::to_string(mIntentChooser.pressedIdx) + ":" +
                       (mIntentChooser.alwaysChecked ? "1" : "0") + ":" +
                       std::to_string(static_cast<int>(std::lround(mIntentChooser.scrollX)));
        } else if (isImeActive()) {
            modalSig = mIme->modalSignature();
        }
        auto overlayResolver = [this](const std::string &src, DomNode *owner) -> cairo_surface_t * {
            if (mSlideOverlay.workspaceDir.empty()) return resolveImageSurface(src, owner);
            std::string savedWs = mWorkspaceDir;
            std::string savedData = mDataDir;
            std::string savedApp = mAppId;
            mWorkspaceDir = mSlideOverlay.workspaceDir;
            mDataDir = mSlideOverlay.dataDir;
            mAppId = mSlideOverlay.appId;
            cairo_surface_t *res = resolveImageSurface(src, owner);
            mWorkspaceDir = std::move(savedWs);
            mDataDir = std::move(savedData);
            mAppId = std::move(savedApp);
            return res;
        };
        mGlRenderer->setSubtreePainter([this](cairo_t *rcr, DomNode *subRoot) {
            if (!rcr || !subRoot) return;
            const float sx = subRoot->layout.x;
            const float sy = subRoot->layout.y;
            const float sRot = subRoot->style.rotateDeg;
            const float sSx = subRoot->style.scaleX;
            const float sSy = subRoot->style.scaleY;
            subRoot->layout.x = 0.0f;
            subRoot->layout.y = 0.0f;
            subRoot->style.rotateDeg = 0.0f;
            subRoot->style.scaleX = 1.0f;
            subRoot->style.scaleY = 1.0f;
            paintNode(rcr, subRoot);
            subRoot->layout.x = sx;
            subRoot->layout.y = sy;
            subRoot->style.rotateDeg = sRot;
            subRoot->style.scaleX = sSx;
            subRoot->style.scaleY = sSy;
        });
        if (mGlRenderer->captureViewportPng(
                outPath,
                root,
                mLogicalW,
                mLogicalH,
                mMeasureCr,
                [this](const std::string &src, DomNode *owner) { return resolveImageSurface(src, owner); },
                hasModal,
                modalSig,
                [this](cairo_t *cr) {
                    if (mPowerMenu.active) paintPowerMenuOverlay(cr);
                    else if (mIntentChooser.active) paintIntentChooserOverlay(cr);
                    else if (isImeActive()) paintImeOverlay(cr);
                },
                hudOverlaySignature(),
                [this](cairo_t *cr) { paintHudOverlays(cr); },
                mSlideOverlay.root,
                mSlideOverlay.offsetY,
                mSlideOverlay.workspaceDir,
                overlayResolver)) {
            return true;
        }
    }
#endif
    cairo_surface_t *cap = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, mLogicalW, mLogicalH);
    cairo_t *cr = cairo_create(cap);
    bool savedStrip = mStripMode;
    mStripMode = false;
    paintScene(cr, root);
    mStripMode = savedStrip;
    cairo_destroy(cr);
    cairo_surface_flush(cap);
    cairo_status_t st = cairo_surface_write_to_png(cap, outPath.c_str());
    cairo_surface_destroy(cap);
    return st == CAIRO_STATUS_SUCCESS;
}

bool WlCairoWindow::captureRawFramebufferPng(const std::string &outPath, DomNode *root) {
#if defined(OF_DISPLAY_KMS)
    if (mKms && mKms->captureRawFramebufferPng(outPath)) {
        return true;
    }
#endif
    return captureViewportPng(outPath, root);
}

std::string WlCairoWindow::exportDisplayDiagJson() const {
#if defined(OF_DISPLAY_KMS)
    if (mKms) {
        return mKms->exportDisplayDiagJson();
    }
#endif
    char buf[512];
    snprintf(buf, sizeof(buf),
             "{\"backend\":\"%s\",\"logicalW\":%d,\"logicalH\":%d,"
             "\"surfaceW\":%d,\"surfaceH\":%d,\"rotate180\":%s,"
             "\"gpuAccelerated\":%s,\"glTextureCacheCount\":%zu,\"lastFrameUs\":%lld}",
             rendererName().c_str(),
             mLogicalW, mLogicalH, mBufW, mBufH,
             mRotate180 ? "true" : "false",
             isGpuAccelerated() ? "true" : "false",
             glTextureCacheCount(),
             static_cast<long long>(lastFrameUs()));
    return buf;
}

std::string WlCairoWindow::exportTouchDiagJson() const {
#if defined(OF_DISPLAY_KMS)
    if (mKms) {
        return mKms->exportTouchDiagJson();
    }
#endif
    const char *drv = "wayland";
#if defined(OF_DISPLAY_WAYLAND)
    if (mWlEvdevFd >= 0) drv = "wayland-evdev";
#endif
    char buf[256];
    snprintf(buf, sizeof(buf),
             "{\"driver\":\"%s\",\"overlay\":%s,\"hasLastTouch\":%s,\"lx\":%.1f,\"ly\":%.1f,\"tsMs\":%lld}",
             drv,
             mTouchDiagOverlay ? "true" : "false",
             mHasLastTouch ? "true" : "false",
             mLastTouchLx, mLastTouchLy,
             static_cast<long long>(mLastTouchMs));
    return buf;
}

void WlCairoWindow::clearTouchDiag() {
#if defined(OF_DISPLAY_KMS)
    if (mKms) mKms->clearTouchDiag();
#endif
    mHasLastTouch = false;
}

} // namespace openfalcon
