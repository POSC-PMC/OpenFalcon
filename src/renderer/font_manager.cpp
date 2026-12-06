// SPDX-License-Identifier: MIT
#include "openfalcon/font_manager.h"
#include "openfalcon/platform_config.h"

#if defined(OF_USE_FREETYPE_FONTS)
#include <ft2build.h>
#include FT_FREETYPE_H
#include <cairo/cairo-ft.h>

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <dirent.h>
#include <fstream>
#include <map>
#include <mutex>
#include <string>
#include <sys/stat.h>
#include <utility>
#include <vector>
#endif

namespace openfalcon {

#if defined(OF_USE_FREETYPE_FONTS)
namespace {

struct XmlFontVariant {
    int weight = 400;
    std::string path;
};

struct CachedFontFace {
    FT_Face ftFace = nullptr;
    cairo_font_face_t *cairoFace = nullptr;
};

std::mutex g_fontMtx;
FT_Library g_ftLib = nullptr;
bool g_xmlLoaded = false;
std::string g_loadedXmlPath;
std::vector<std::string> g_familyOrder;
std::map<std::string, std::vector<XmlFontVariant>> g_xmlFamilies;
std::vector<std::string> g_scannedFontFiles;
std::map<std::string, CachedFontFace> g_faceCache;

std::string toLowerAscii(std::string s) {
    for (char &c : s) {
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    }
    return s;
}

std::string trimWs(const std::string &s) {
    size_t b = 0;
    while (b < s.size() && std::isspace(static_cast<unsigned char>(s[b]))) ++b;
    size_t e = s.size();
    while (e > b && std::isspace(static_cast<unsigned char>(s[e - 1]))) --e;
    return s.substr(b, e - b);
}

bool fileReadable(const std::string &p) {
    if (p.empty()) return false;
    struct stat st{};
    return stat(p.c_str(), &st) == 0 && S_ISREG(st.st_mode);
}

void ensureFontsIndexedLocked() {
    const std::string xmlPath = activeDeviceProfile().storage.fontsXmlPath.empty()
                                    ? std::string("/etc/miniapp/resources/fonts/fonts.xml")
                                    : activeDeviceProfile().storage.fontsXmlPath;
    if (g_xmlLoaded && g_loadedXmlPath == xmlPath) return;
    g_xmlLoaded = true;
    g_loadedXmlPath = xmlPath;
    g_familyOrder.clear();
    g_xmlFamilies.clear();
    g_scannedFontFiles.clear();

    if (!g_ftLib) {
        if (FT_Init_FreeType(&g_ftLib) != 0) {
            fprintf(stderr, "[OpenFalcon/Font] Failed to initialize FreeType\n");
            g_ftLib = nullptr;
            return;
        }
    }

    size_t slash = xmlPath.rfind('/');
    std::string fontDir = (slash != std::string::npos) ? xmlPath.substr(0, slash) : "/etc/miniapp/resources/fonts";

    std::ifstream ifs(xmlPath);
    if (ifs) {
        std::string xml((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
        size_t pos = 0;
        std::string curFamily;
        while (pos < xml.size()) {
            size_t lt = xml.find('<', pos);
            if (lt == std::string::npos) break;
            if (xml.compare(lt, 4, "<!--") == 0) {
                size_t endC = xml.find("-->", lt + 4);
                pos = (endC == std::string::npos) ? xml.size() : endC + 3;
                continue;
            }
            size_t gt = xml.find('>', lt + 1);
            if (gt == std::string::npos) break;
            std::string tag = xml.substr(lt + 1, gt - lt - 1);
            pos = gt + 1;

            if (tag.rfind("family", 0) == 0) {
                size_t np = tag.find("name=");
                if (np != std::string::npos) {
                    size_t q1 = tag.find_first_of("\"'", np + 5);
                    if (q1 != std::string::npos) {
                        char qc = tag[q1];
                        size_t q2 = tag.find(qc, q1 + 1);
                        if (q2 != std::string::npos) {
                            curFamily = toLowerAscii(trimWs(tag.substr(q1 + 1, q2 - q1 - 1)));
                            if (!curFamily.empty() &&
                                std::find(g_familyOrder.begin(), g_familyOrder.end(), curFamily) == g_familyOrder.end()) {
                                g_familyOrder.push_back(curFamily);
                            }
                        }
                    }
                }
            } else if (tag.rfind("/family", 0) == 0) {
                curFamily.clear();
            } else if (tag.rfind("font", 0) == 0 && (tag.size() == 4 || std::isspace(static_cast<unsigned char>(tag[4])))) {
                size_t closeTag = xml.find("</font>", pos);
                if (closeTag == std::string::npos) continue;
                std::string fname = trimWs(xml.substr(pos, closeTag - pos));
                pos = closeTag + 7;
                if (fname.empty()) continue;
                std::string fullPath = (fname[0] == '/') ? fname : (fontDir + "/" + fname);
                if (!fileReadable(fullPath)) continue;

                int weight = 400;
                size_t wp = tag.find("weight=");
                if (wp != std::string::npos) {
                    size_t q1 = tag.find_first_of("\"'", wp + 7);
                    if (q1 != std::string::npos) {
                        weight = std::atoi(tag.c_str() + q1 + 1);
                        if (weight <= 0) weight = 400;
                    }
                }
                if (!curFamily.empty()) {
                    g_xmlFamilies[curFamily].push_back(XmlFontVariant{weight, fullPath});
                }
            }
        }
    }

    if (DIR *d = opendir(fontDir.c_str())) {
        struct dirent *ent;
        while ((ent = readdir(d)) != nullptr) {
            std::string fn = ent->d_name;
            std::string lfn = toLowerAscii(fn);
            if ((lfn.size() > 4 && (lfn.rfind(".ttf") == lfn.size() - 4 ||
                                    lfn.rfind(".otf") == lfn.size() - 4 ||
                                    lfn.rfind(".ttc") == lfn.size() - 4))) {
                std::string full = fontDir + "/" + fn;
                if (fileReadable(full)) {
                    g_scannedFontFiles.push_back(full);
                }
            }
        }
        closedir(d);
        std::sort(g_scannedFontFiles.begin(), g_scannedFontFiles.end());
    }
    fprintf(stderr, "[OpenFalcon/Font] Indexed %zu families from %s (%zu font files)\n",
            g_xmlFamilies.size(), xmlPath.c_str(), g_scannedFontFiles.size());
}

std::string pickVariantPath(const std::vector<XmlFontVariant> &vars, int desiredWeight) {
    if (vars.empty()) return {};
    const XmlFontVariant *best = &vars[0];
    int bestDiff = std::abs(best->weight - desiredWeight);
    for (const auto &v : vars) {
        int diff = std::abs(v.weight - desiredWeight);
        if (diff < bestDiff) {
            best = &v;
            bestDiff = diff;
        }
    }
    return best->path;
}

std::string resolveFontPathLocked(const char *family, cairo_font_weight_t weight) {
    const int wantW = (weight == CAIRO_FONT_WEIGHT_BOLD) ? 700 : 400;
    std::string key = toLowerAscii(family ? family : "");

    if (!key.empty()) {
        auto it = g_xmlFamilies.find(key);
        if (it != g_xmlFamilies.end() && !it->second.empty()) {
            return pickVariantPath(it->second, wantW);
        }
        // Fallback mappings for common sans / symbol aliases across platforms
        if (key.find("noto sans") != std::string::npos || key.find("harmony") != std::string::npos ||
            key.find("wenquanyi") != std::string::npos || key.find("sans") != std::string::npos) {
            for (const char *alt : {"nunito sans", "poppins", "opposans", "noto sans sc", "puhuiti"}) {
                auto ait = g_xmlFamilies.find(alt);
                if (ait != g_xmlFamilies.end() && !ait->second.empty()) {
                    return pickVariantPath(ait->second, wantW);
                }
            }
        }
    }

    for (const auto &fam : g_familyOrder) {
        auto it = g_xmlFamilies.find(fam);
        if (it != g_xmlFamilies.end() && !it->second.empty()) {
            return pickVariantPath(it->second, wantW);
        }
    }
    if (!g_scannedFontFiles.empty()) {
        return g_scannedFontFiles.front();
    }
    return {};
}

cairo_font_face_t *getOrCreateCairoFaceLocked(const std::string &path) {
    if (path.empty() || !g_ftLib) return nullptr;
    auto it = g_faceCache.find(path);
    if (it != g_faceCache.end()) {
        return it->second.cairoFace;
    }
    FT_Face ftFace = nullptr;
    if (FT_New_Face(g_ftLib, path.c_str(), 0, &ftFace) != 0 || !ftFace) {
        fprintf(stderr, "[OpenFalcon/Font] FT_New_Face failed for %s\n", path.c_str());
        return nullptr;
    }
    cairo_font_face_t *cface = cairo_ft_font_face_create_for_ft_face(ftFace, FT_LOAD_DEFAULT);
    if (!cface) {
        FT_Done_Face(ftFace);
        return nullptr;
    }
    g_faceCache.emplace(path, CachedFontFace{ftFace, cface});
    return cface;
}

} // namespace
#endif // OF_USE_FREETYPE_FONTS

void selectUiFontFace(cairo_t *cr,
                      const char *family,
                      cairo_font_slant_t slant,
                      cairo_font_weight_t weight) {
    if (!cr) return;
#if defined(OF_USE_FREETYPE_FONTS)
    std::lock_guard<std::mutex> lk(g_fontMtx);
    ensureFontsIndexedLocked();
    std::string path = resolveFontPathLocked(family, weight);
    if (cairo_font_face_t *cface = getOrCreateCairoFaceLocked(path)) {
        cairo_set_font_face(cr, cface);
        return;
    }
#endif
    cairo_select_font_face(cr, family ? family : "sans-serif", slant, weight);
}

void shutdownFontManager() {
#if defined(OF_USE_FREETYPE_FONTS)
    std::lock_guard<std::mutex> lk(g_fontMtx);
    for (auto &kv : g_faceCache) {
        if (kv.second.cairoFace) cairo_font_face_destroy(kv.second.cairoFace);
        if (kv.second.ftFace) FT_Done_Face(kv.second.ftFace);
    }
    g_faceCache.clear();
    g_xmlFamilies.clear();
    g_familyOrder.clear();
    g_scannedFontFiles.clear();
    g_xmlLoaded = false;
    g_loadedXmlPath.clear();
    if (g_ftLib) {
        FT_Done_FreeType(g_ftLib);
        g_ftLib = nullptr;
    }
#endif
}

} // namespace openfalcon
