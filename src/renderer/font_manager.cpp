// SPDX-License-Identifier: MIT
#include "openfalcon/font_manager.h"
#include "openfalcon/platform_config.h"

#include <atomic>

#if defined(OF_USE_FREETYPE_FONTS)
#include <ft2build.h>
#include FT_FREETYPE_H
#include <cairo/cairo-ft.h>

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <dirent.h>
#include <fstream>
#include <map>
#include <mutex>
#include <set>
#include <string>
#include <sys/stat.h>
#include <utility>
#include <vector>
#endif

namespace openfalcon {

namespace {
std::atomic<uint64_t> g_fontMgrEpoch{1};
} // namespace

#if defined(OF_USE_FREETYPE_FONTS)
namespace {

struct XmlFontVariant {
    int weight = 400;
    bool italic = false;
    std::string path;
};

struct CachedFontFace {
    FT_Face ftFace = nullptr;
    cairo_font_face_t *cairoFace = nullptr;
};

std::mutex g_fontMtx;
FT_Library g_ftLib = nullptr;
bool g_xmlLoaded = false;
std::string g_loadedXmlSig;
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

std::string inferFamilyFromFontFile(const std::string &fullPath, bool *outItalic = nullptr) {
    size_t sl = fullPath.rfind('/');
    std::string base = (sl == std::string::npos) ? fullPath : fullPath.substr(sl + 1);
    size_t dot = base.rfind('.');
    if (dot != std::string::npos) base.erase(dot);
    std::string low = toLowerAscii(base);
    if (outItalic) {
        *outItalic = (low.find("italic") != std::string::npos || low.find("oblique") != std::string::npos);
    }

    if (low.find("harmonyos_sans_sc") != std::string::npos || low.find("harmonyossanssc") != std::string::npos) {
        return "harmonyos sans sc";
    }
    if (low.find("puhuiti") != std::string::npos) {
        return "puhuiti";
    }
    if (low.find("notosanssc") != std::string::npos || low.find("noto_sans_sc") != std::string::npos) {
        return "noto sans sc";
    }
    if (low.find("notosansjp") != std::string::npos) {
        return "noto sans jp";
    }
    if (low.find("notosanskr") != std::string::npos) {
        return "noto sans kr";
    }
    if (low.rfind("notosans-", 0) == 0 || low == "notosans") {
        return "noto sans";
    }
    if (low.find("falcon-icons") != std::string::npos || low.find("falcon_icons") != std::string::npos) {
        return "falcon-icons";
    }
    if (low.find("stxihei") != std::string::npos) {
        return "stxihei";
    }
    if (low.rfind("castoro", 0) == 0) {
        return "castoro";
    }

    for (const char *suf : {"-bolditalic", "_bolditalic", "-regular", "_regular", "-medium", "_medium",
                            "-bold", "_bold", "-italic", "_italic", "_cp"}) {
        size_t slen = std::strlen(suf);
        if (low.size() > slen && low.compare(low.size() - slen, slen, suf) == 0) {
            low.erase(low.size() - slen);
            break;
        }
    }
    for (char &c : low) {
        if (c == '_') c = ' ';
    }
    return trimWs(low);
}

void registerFamilyVariantLocked(const std::string &familyKey, const XmlFontVariant &var) {
    if (familyKey.empty() || var.path.empty()) return;
    if (std::find(g_familyOrder.begin(), g_familyOrder.end(), familyKey) == g_familyOrder.end()) {
        g_familyOrder.push_back(familyKey);
    }
    auto &vec = g_xmlFamilies[familyKey];
    for (const auto &existing : vec) {
        if (existing.path == var.path && existing.weight == var.weight && existing.italic == var.italic) {
            return;
        }
    }
    vec.push_back(var);
}

void parseSingleFontsXmlLocked(const std::string &xmlPath, std::set<std::string> &scannedDirs) {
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
                curFamily.clear();
                size_t np = tag.find("name=");
                if (np != std::string::npos) {
                    size_t q1 = tag.find_first_of("\"'", np + 5);
                    if (q1 != std::string::npos) {
                        char qc = tag[q1];
                        size_t q2 = tag.find(qc, q1 + 1);
                        if (q2 != std::string::npos) {
                            curFamily = toLowerAscii(trimWs(tag.substr(q1 + 1, q2 - q1 - 1)));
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
                bool italic = false;
                size_t sp = tag.find("style=");
                if (sp != std::string::npos) {
                    size_t q1 = tag.find_first_of("\"'", sp + 6);
                    if (q1 != std::string::npos) {
                        char qc = tag[q1];
                        size_t q2 = tag.find(qc, q1 + 1);
                        if (q2 != std::string::npos) {
                            std::string sv = toLowerAscii(tag.substr(q1 + 1, q2 - q1 - 1));
                            italic = (sv == "italic" || sv == "oblique");
                        }
                    }
                }
                bool fileItalic = false;
                std::string inferredFam = inferFamilyFromFontFile(fullPath, &fileItalic);
                if (fileItalic) italic = true;

                XmlFontVariant var{weight, italic, fullPath};
                if (!curFamily.empty()) {
                    registerFamilyVariantLocked(curFamily, var);
                }
                if (!inferredFam.empty() && inferredFam != curFamily) {
                    registerFamilyVariantLocked(inferredFam, var);
                }
            }
        }
    }

    if (scannedDirs.insert(fontDir).second) {
        if (DIR *d = opendir(fontDir.c_str())) {
            struct dirent *ent;
            while ((ent = readdir(d)) != nullptr) {
                std::string fn = ent->d_name;
                std::string lfn = toLowerAscii(fn);
                if (lfn.size() > 4 && (lfn.rfind(".ttf") == lfn.size() - 4 ||
                                       lfn.rfind(".otf") == lfn.size() - 4 ||
                                       lfn.rfind(".ttc") == lfn.size() - 4)) {
                    std::string full = fontDir + "/" + fn;
                    if (fileReadable(full)) {
                        g_scannedFontFiles.push_back(full);
                        bool fileItalic = false;
                        std::string inferredFam = inferFamilyFromFontFile(full, &fileItalic);
                        int w = (lfn.find("bold") != std::string::npos) ? 700
                                : (lfn.find("medium") != std::string::npos ? 500 : 400);
                        if (!inferredFam.empty()) {
                            registerFamilyVariantLocked(inferredFam, XmlFontVariant{w, fileItalic, full});
                        }
                    }
                }
            }
            closedir(d);
        }
    }
}

void ensureFontsIndexedLocked() {
    const auto &stor = activeDeviceProfile().storage;
    std::vector<std::string> xmlPaths;
    xmlPaths.push_back(stor.fontsXmlPath.empty() ? std::string("/etc/miniapp/resources/fonts/fonts.xml")
                                                 : stor.fontsXmlPath);
    for (const auto &xp : stor.extraFontsXmlPaths) {
        if (!xp.empty() && std::find(xmlPaths.begin(), xmlPaths.end(), xp) == xmlPaths.end()) {
            xmlPaths.push_back(xp);
        }
    }

    std::string sig;
    for (const auto &xp : xmlPaths) {
        sig += xp + (fileReadable(xp) ? ":1;" : ":0;");
    }
    if (g_xmlLoaded && g_loadedXmlSig == sig) return;
    g_xmlLoaded = true;
    g_loadedXmlSig = sig;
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

    std::set<std::string> scannedDirs;
    for (const auto &xp : xmlPaths) {
        parseSingleFontsXmlLocked(xp, scannedDirs);
    }
    std::sort(g_scannedFontFiles.begin(), g_scannedFontFiles.end());
    g_scannedFontFiles.erase(std::unique(g_scannedFontFiles.begin(), g_scannedFontFiles.end()),
                             g_scannedFontFiles.end());

    fprintf(stderr, "[OpenFalcon/Font] Indexed %zu families across %zu font dirs (%zu font files)\n",
            g_xmlFamilies.size(), scannedDirs.size(), g_scannedFontFiles.size());
}

std::string pickVariantPath(const std::vector<XmlFontVariant> &vars, int desiredWeight, bool wantItalic) {
    if (vars.empty()) return {};
    const XmlFontVariant *best = &vars[0];
    int bestScore = std::abs(best->weight - desiredWeight) + ((best->italic != wantItalic) ? 350 : 0);
    for (const auto &v : vars) {
        int score = std::abs(v.weight - desiredWeight) + ((v.italic != wantItalic) ? 350 : 0);
        if (score < bestScore) {
            best = &v;
            bestScore = score;
        }
    }
    return best->path;
}

std::string resolveFontPathLocked(const char *family, cairo_font_slant_t slant, cairo_font_weight_t weight) {
    const int wantW = (weight == CAIRO_FONT_WEIGHT_BOLD) ? 700 : 400;
    const bool wantItalic = (slant != CAIRO_FONT_SLANT_NORMAL);
    std::string key = toLowerAscii(trimWs(family ? family : ""));

    if (!key.empty()) {
        auto it = g_xmlFamilies.find(key);
        if (it != g_xmlFamilies.end() && !it->second.empty()) {
            return pickVariantPath(it->second, wantW, wantItalic);
        }
        if (key == "falcon-icons") {
            return {};
        }
        // Fallback mappings for common sans / CJK aliases across platforms
        if (key.find("noto sans") != std::string::npos || key.find("harmony") != std::string::npos ||
            key.find("wenquanyi") != std::string::npos || key.find("sans") != std::string::npos) {
            for (const char *alt : {"harmonyos sans sc", "puhuiti", "noto sans sc",
                                    "noto sans", "nunito sans", "poppins", "opposans"}) {
                auto ait = g_xmlFamilies.find(alt);
                if (ait != g_xmlFamilies.end() && !ait->second.empty()) {
                    return pickVariantPath(ait->second, wantW, wantItalic);
                }
            }
        }
    }

    for (const auto &fam : g_familyOrder) {
        if (fam == "falcon-icons") continue;
        auto it = g_xmlFamilies.find(fam);
        if (it != g_xmlFamilies.end() && !it->second.empty()) {
            return pickVariantPath(it->second, wantW, wantItalic);
        }
    }
    if (!g_scannedFontFiles.empty()) {
        return g_scannedFontFiles.front();
    }
    return {};
}

cairo_user_data_key_t g_ftFaceUserDataKey;

void destroyFtFaceCallback(void *data) {
    if (data) {
        FT_Done_Face(static_cast<FT_Face>(data));
    }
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
    if (cairo_font_face_set_user_data(cface, &g_ftFaceUserDataKey, ftFace, destroyFtFaceCallback) !=
        CAIRO_STATUS_SUCCESS) {
        cairo_font_face_destroy(cface);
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
    std::string path = resolveFontPathLocked(family, slant, weight);
    if (cairo_font_face_t *cface = getOrCreateCairoFaceLocked(path)) {
        cairo_set_font_face(cr, cface);
        return;
    }
#endif
    cairo_select_font_face(cr, family ? family : "sans-serif", slant, weight);
}

std::vector<std::string> listRegisteredFontFamilies(cairo_font_slant_t slant,
                                                    cairo_font_weight_t weight) {
#if defined(OF_USE_FREETYPE_FONTS)
    std::lock_guard<std::mutex> lk(g_fontMtx);
    ensureFontsIndexedLocked();
    const int wantW = (weight == CAIRO_FONT_WEIGHT_BOLD) ? 700 : 400;
    const bool wantItalic = (slant != CAIRO_FONT_SLANT_NORMAL);
    std::vector<std::string> out;
    std::set<std::string> seenPaths;
    for (const auto &fam : g_familyOrder) {
        auto it = g_xmlFamilies.find(fam);
        if (it == g_xmlFamilies.end() || it->second.empty()) continue;
        std::string p = pickVariantPath(it->second, wantW, wantItalic);
        if (!p.empty() && seenPaths.insert(p).second) {
            out.push_back(fam);
        }
    }
    return out;
#else
    (void)slant;
    (void)weight;
    return {};
#endif
}

uint64_t fontManagerEpoch() {
    return g_fontMgrEpoch.load(std::memory_order_acquire);
}

void reloadFontManager() {
    g_fontMgrEpoch.fetch_add(1, std::memory_order_acq_rel);
#if defined(OF_USE_FREETYPE_FONTS)
    std::lock_guard<std::mutex> lk(g_fontMtx);
    g_xmlLoaded = false;
    g_loadedXmlSig.clear();
#endif
}

void shutdownFontManager() {
#if defined(OF_USE_FREETYPE_FONTS)
    std::lock_guard<std::mutex> lk(g_fontMtx);
    for (auto &kv : g_faceCache) {
        if (kv.second.cairoFace) cairo_font_face_destroy(kv.second.cairoFace);
    }
    g_faceCache.clear();
    g_xmlFamilies.clear();
    g_familyOrder.clear();
    g_scannedFontFiles.clear();
    g_xmlLoaded = false;
    g_loadedXmlSig.clear();
#endif
}

std::string exportFontManagerStatsJson() {
#if defined(OF_USE_FREETYPE_FONTS)
    std::lock_guard<std::mutex> lk(g_fontMtx);
    return std::string("{\"freetype\":true,\"xmlLoaded\":") + (g_xmlLoaded ? "true" : "false") +
           ",\"familyCount\":" + std::to_string(g_xmlFamilies.size()) +
           ",\"scannedFileCount\":" + std::to_string(g_scannedFontFiles.size()) +
           ",\"openFtFaces\":" + std::to_string(g_faceCache.size()) +
           ",\"epoch\":" + std::to_string(g_fontMgrEpoch.load(std::memory_order_acquire)) + "}";
#else
    return std::string("{\"freetype\":false,\"epoch\":") +
           std::to_string(g_fontMgrEpoch.load(std::memory_order_acquire)) + "}";
#endif
}

} // namespace openfalcon
