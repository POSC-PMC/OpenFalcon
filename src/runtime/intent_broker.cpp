// SPDX-License-Identifier: MIT
#include "openfalcon/intent_broker.h"
#include "jquick/jquick_json.h"
#include "openfalcon/guardrail.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <fstream>
#include <sys/stat.h>
#include <unistd.h>

namespace openfalcon {

namespace {

int64_t brokerNowMs() {
    using namespace std::chrono;
    return duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
}

std::string toLowerCopy(std::string s) {
    for (char &c : s) {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    return s;
}

std::string trimSlashesRight(std::string s) {
    while (s.size() > 1 && s.back() == '/') s.pop_back();
    return s;
}

bool mkdirsRecursive(const std::string &dir) {
    if (dir.empty()) return false;
    struct stat st{};
    if (::stat(dir.c_str(), &st) == 0) return S_ISDIR(st.st_mode);
    size_t sl = dir.rfind('/');
    if (sl != std::string::npos && sl > 0) {
        mkdirsRecursive(dir.substr(0, sl));
    }
    return ::mkdir(dir.c_str(), 0755) == 0 || ::stat(dir.c_str(), &st) == 0;
}

std::string readTextFileLocal(const std::string &path) {
    if (path.empty()) return {};
    std::ifstream ifs(path, std::ios::binary);
    if (!ifs) return {};
    return std::string((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
}

bool writeTextAtomicLocal(const std::string &path, const std::string &content) {
    if (path.empty()) return false;
    size_t sl = path.rfind('/');
    if (sl != std::string::npos && sl > 0) {
        mkdirsRecursive(path.substr(0, sl));
    }
    std::string tmp = path + ".tmp";
    FILE *fp = ::fopen(tmp.c_str(), "wb");
    if (!fp) return false;
    size_t wr = content.empty() ? 0 : std::fwrite(content.data(), 1, content.size(), fp);
    std::fclose(fp);
    if (wr != content.size()) {
        ::unlink(tmp.c_str());
        return false;
    }
    if (::rename(tmp.c_str(), path.c_str()) != 0) {
        ::unlink(tmp.c_str());
        return false;
    }
    return true;
}

std::string sanitizeFileSegment(const std::string &name) {
    if (name.empty()) return "file";
    std::string out;
    out.reserve(std::min<size_t>(name.size(), 96));
    for (unsigned char c : name) {
        if (out.size() >= 96) break;
        if (c == '/' || c == '\\' || c < 0x20 || c == 0x7F) {
            out.push_back('_');
        } else {
            out.push_back(static_cast<char>(c));
        }
    }
    if (out.empty() || out == "." || out == "..") return "file";
    return out;
}

bool matchGlobOrExact(const std::string &pattern, const std::string &value) {
    if (pattern.empty() || pattern == "*" || pattern == "*/*") return true;
    if (value.empty()) return false;
    if (pattern == value) return true;
    size_t star = pattern.find('*');
    if (star == std::string::npos) return false;
    std::string prefix = pattern.substr(0, star);
    std::string suffix = pattern.substr(star + 1);
    return value.size() >= prefix.size() + suffix.size() &&
           value.compare(0, prefix.size(), prefix) == 0 &&
           value.compare(value.size() - suffix.size(), suffix.size(), suffix) == 0;
}

bool filterMatchesRequest(const AppIntentFilter &f,
                          const std::string &action,
                          const std::string &ext,
                          const std::string &mime,
                          const std::string &scheme) {
    // 1. Action must match (if filter specifies actions)
    if (!f.actions.empty()) {
        bool ok = false;
        for (const auto &a : f.actions) {
            if (a == "*" || a == action) {
                ok = true;
                break;
            }
        }
        if (!ok) return false;
    }

    const bool hasSchemeConstraint = !f.schemes.empty();
    const bool hasTypeConstraint = !f.extensions.empty() || !f.mimeTypes.empty();

    if (hasSchemeConstraint) {
        bool schemeOk = false;
        for (const auto &s : f.schemes) {
            if (s == "*" || (!scheme.empty() && s == scheme)) {
                schemeOk = true;
                break;
            }
        }
        if (!schemeOk) return false;
    }

    if (hasTypeConstraint) {
        bool typeOk = false;
        if (!ext.empty()) {
            for (const auto &fe : f.extensions) {
                if (fe == "*" || fe == ".*" || fe == ext) {
                    typeOk = true;
                    break;
                }
            }
        }
        if (!typeOk && !mime.empty()) {
            for (const auto &fm : f.mimeTypes) {
                if (matchGlobOrExact(fm, mime)) {
                    typeOk = true;
                    break;
                }
            }
        }
        // pick action without uri/ext/mime filtering still matches generic pick filters if requested
        if (!typeOk && ext.empty() && mime.empty()) {
            for (const auto &fe : f.extensions) {
                if (fe == "*" || fe == ".*") { typeOk = true; break; }
            }
            for (const auto &fm : f.mimeTypes) {
                if (fm == "*" || fm == "*/*") { typeOk = true; break; }
            }
        }
        if (!typeOk) return false;
    }

    return !f.actions.empty() || hasSchemeConstraint || hasTypeConstraint;
}

bool normalizePublicStorageAbsPath(const std::string &absPath, std::string &outStorageUri) {
    std::string root = trimSlashesRight(resolveUserStorageDirectory());
    std::string sharedRoot = trimSlashesRight(resolveSharedStorageDirectory());

    auto mapUnder = [&](const std::string &base, const std::string &scheme, bool checkTopBlock) -> bool {
        if (absPath == base) {
            outStorageUri = scheme;
            return true;
        }
        if (absPath.size() > base.size() &&
            absPath.compare(0, base.size(), base) == 0 &&
            absPath[base.size()] == '/') {
            std::string rel = absPath.substr(base.size() + 1);
            if (checkTopBlock) {
                size_t sl = rel.find('/');
                std::string topSeg = (sl == std::string::npos) ? rel : rel.substr(0, sl);
                if (isBlockedUserStorageTopEntry(topSeg)) return false;
            }
            outStorageUri = scheme + rel;
            return true;
        }
        return false;
    };

    if (mapUnder(root, "storage://", true)) return true;
    if (sharedRoot != root && mapUnder(sharedRoot, "shared://", false)) return true;
    return false;
}

} // namespace

IntentBroker &IntentBroker::instance() {
    static IntentBroker sBroker;
    return sBroker;
}

IntentBroker::IntentBroker() {
    ensureLoadedLocked();
}

std::string IntentBroker::normalizeAction(const std::string &action) {
    std::string low = toLowerCopy(action);
    if (low.empty()) return "view";
    return low;
}

std::string IntentBroker::extractExtension(const std::string &uriOrName) {
    if (uriOrName.empty()) return {};
    std::string clean = uriOrName;
    size_t q = clean.find_first_of("?#");
    if (q != std::string::npos) clean.resize(q);
    size_t sl = clean.rfind('/');
    std::string base = (sl == std::string::npos) ? clean : clean.substr(sl + 1);
    size_t dot = base.rfind('.');
    if (dot == std::string::npos || dot == 0 || dot + 1 >= base.size()) return {};
    return toLowerCopy(base.substr(dot));
}

std::string IntentBroker::extractFileName(const std::string &uriOrName) {
    if (uriOrName.empty()) return {};
    std::string clean = uriOrName;
    size_t q = clean.find_first_of("?#");
    if (q != std::string::npos) clean.resize(q);
    while (!clean.empty() && clean.back() == '/') clean.pop_back();
    size_t sl = clean.rfind('/');
    std::string base = (sl == std::string::npos) ? clean : clean.substr(sl + 1);
    if (base.find(':') != std::string::npos) return {};
    return base;
}

std::string IntentBroker::inferMimeType(const std::string &uriOrName) {
    const std::string ext = extractExtension(uriOrName);
    if (ext == ".txt" || ext == ".log" || ext == ".ini" || ext == ".conf") return "text/plain";
    if (ext == ".md" || ext == ".markdown") return "text/markdown";
    if (ext == ".json" || ext == ".jsonl") return "application/json";
    if (ext == ".js" || ext == ".mjs") return "application/javascript";
    if (ext == ".ts") return "application/typescript";
    if (ext == ".vue" || ext == ".html" || ext == ".htm") return "text/html";
    if (ext == ".css") return "text/css";
    if (ext == ".xml" || ext == ".svg") return "text/xml";
    if (ext == ".csv") return "text/csv";
    if (ext == ".pdf") return "application/pdf";
    if (ext == ".epub") return "application/epub+zip";
    if (ext == ".zip" || ext == ".amr") return "application/zip";
    if (ext == ".png") return "image/png";
    if (ext == ".jpg" || ext == ".jpeg") return "image/jpeg";
    if (ext == ".webp") return "image/webp";
    if (ext == ".gif") return "image/gif";
    if (ext == ".bmp") return "image/bmp";
    if (ext == ".mp3") return "audio/mpeg";
    if (ext == ".wav") return "audio/wav";
    if (ext == ".ogg" || ext == ".opus") return "audio/ogg";
    if (ext == ".flac") return "audio/flac";
    if (ext == ".m4a" || ext == ".aac") return "audio/mp4";
    if (ext == ".mp4" || ext == ".m4v") return "video/mp4";
    if (ext == ".webm") return "video/webm";
    if (ext == ".mkv") return "video/x-matroska";
    if (ext == ".avi") return "video/x-msvideo";
    return {};
}

std::string IntentBroker::defaultKeyForRequest(const IntentRequestSpec &req) {
    const std::string act = normalizeAction(req.action);
    std::string ext = toLowerCopy(req.extension);
    if (ext.empty() && !req.uri.empty()) ext = extractExtension(req.uri);
    if (!ext.empty()) return act + ":" + ext;
    std::string mime = toLowerCopy(req.mimeType);
    if (mime.empty() && !req.uri.empty()) mime = inferMimeType(req.uri);
    if (!mime.empty()) return act + ":" + mime;
    size_t sch = req.uri.find("://");
    if (sch != std::string::npos) {
        std::string s = toLowerCopy(req.uri.substr(0, sch));
        if (s != "storage" && s != "shared" && s != "grant" && s != "data" && s != "tmp" && s != "file") {
            return act + ":scheme:" + s;
        }
    }
    return act + ":*";
}

bool IntentBroker::parseIntentRequestJson(const std::string &callerAppId,
                                          const std::string &callerWorkspaceDir,
                                          const std::string &callerDataDir,
                                          const std::string &reqJson,
                                          IntentRequestSpec &outReq,
                                          std::string &outErr) {
    outReq = IntentRequestSpec{};
    outReq.callerAppId = callerAppId;
    outReq.callerWorkspaceDir = callerWorkspaceDir;
    outReq.callerDataDir = callerDataDir;

    std::string err;
    JQuick::Json j = JQuick::Json::parse(reqJson, err);
    if (!err.empty() || !j.is_object()) {
        outErr = err.empty() ? "Intent request must be a JSON object" : err;
        return false;
    }

    if (j["action"].is_string() && !j["action"].string_value().empty()) {
        outReq.action = normalizeAction(j["action"].string_value());
    }
    if (j["uri"].is_string()) {
        outReq.uri = j["uri"].string_value();
    } else if (j["path"].is_string()) {
        outReq.uri = j["path"].string_value();
    }
    if (j["mimeType"].is_string()) {
        outReq.mimeType = toLowerCopy(j["mimeType"].string_value());
    } else if (j["type"].is_string()) {
        outReq.mimeType = toLowerCopy(j["type"].string_value());
    }
    if (j["extension"].is_string()) {
        outReq.extension = toLowerCopy(j["extension"].string_value());
        if (!outReq.extension.empty() && outReq.extension[0] != '.' && outReq.extension != "*") {
            outReq.extension = "." + outReq.extension;
        }
    }
    if (outReq.extension.empty() && !outReq.uri.empty()) {
        outReq.extension = extractExtension(outReq.uri);
    }
    if (outReq.mimeType.empty() && !outReq.uri.empty()) {
        outReq.mimeType = inferMimeType(outReq.uri);
    }
    if (j["title"].is_string()) outReq.title = j["title"].string_value();
    if (j["targetAppId"].is_string()) outReq.targetAppId = j["targetAppId"].string_value();
    else if (j["appid"].is_string()) outReq.targetAppId = j["appid"].string_value();
    if (j["page"].is_string() && !j["page"].string_value().empty()) {
        outReq.targetPage = j["page"].string_value();
    }
    if (!j["extras"].is_null()) {
        outReq.extrasJson = j["extras"].dump();
    }
    if (j["grantWrite"].is_bool()) outReq.grantWrite = j["grantWrite"].bool_value();
    if (j["allowPersist"].is_bool()) outReq.allowPersist = j["allowPersist"].bool_value();
    if (j["preferChooser"].is_bool()) outReq.preferChooser = j["preferChooser"].bool_value();
    if (j["includeSelf"].is_bool()) outReq.includeSelf = j["includeSelf"].bool_value();
    if (j["expectResult"].is_bool()) outReq.expectResult = j["expectResult"].bool_value();
    if (j["silent"].is_bool()) outReq.silent = j["silent"].bool_value();

    // Compatibility for `extensions: [".txt", ...]` in `pickFile` when single `extension` omitted
    if (outReq.extension.empty() && j["extensions"].is_array() && !j["extensions"].array_items().empty()) {
        const auto &first = j["extensions"].array_items()[0];
        if (first.is_string()) {
            outReq.extension = toLowerCopy(first.string_value());
            if (!outReq.extension.empty() && outReq.extension[0] != '.' && outReq.extension != "*") {
                outReq.extension = "." + outReq.extension;
            }
        }
    }
    return true;
}

std::string IntentBroker::payloadToJson(const IntentPayloadSpec &p) {
    JQuick::Json::object extrasObj;
    std::string parsedExtrasErr;
    JQuick::Json parsedExtras = JQuick::Json::parse(p.extrasJson, parsedExtrasErr);
    if (!parsedExtrasErr.empty() || !parsedExtras.is_object()) {
        parsedExtras = JQuick::Json(JQuick::Json::object{});
    }
    JQuick::Json::object root{
        {"requestId", JQuick::Json(p.requestId)},
        {"callerAppId", JQuick::Json(p.callerAppId)},
        {"targetAppId", JQuick::Json(p.targetAppId)},
        {"targetPage", JQuick::Json(p.targetPage.empty() ? "index" : p.targetPage)},
        {"action", JQuick::Json(p.action)},
        {"uri", JQuick::Json(p.uri)},
        {"uriScope", JQuick::Json(p.uriScope)},
        {"fileName", JQuick::Json(p.fileName)},
        {"mimeType", JQuick::Json(p.mimeType)},
        {"title", JQuick::Json(p.title)},
        {"extras", parsedExtras},
        {"expectResult", JQuick::Json(p.expectResult)},
        {"writableGrant", JQuick::Json(p.writableGrant)},
        {"timestampMs", JQuick::Json(static_cast<double>(p.timestampMs))},
    };
    return JQuick::Json(std::move(root)).dump();
}

std::string IntentBroker::candidatesToJson(const std::vector<IntentMatchCandidate> &candidates) {
    JQuick::Json::array arr;
    arr.reserve(candidates.size());
    for (const auto &c : candidates) {
        arr.emplace_back(JQuick::Json::object{
            {"appid", JQuick::Json(c.appId)},
            {"appName", JQuick::Json(c.appName)},
            {"icon", JQuick::Json(c.iconPath)},
            {"page", JQuick::Json(c.page.empty() ? "index" : c.page)},
            {"label", JQuick::Json(c.label)},
            {"priority", JQuick::Json(c.priority)},
            {"isDefault", JQuick::Json(c.isDefault)},
        });
    }
    return JQuick::Json(std::move(arr)).dump();
}

void IntentBroker::ensureLoadedLocked() {
    if (mLoaded) return;
    mLoaded = true;
    const std::string cfgDir = resolveConfigStorageDirectory();

    // Load persistent uri_grants.json
    {
        std::string txt = readTextFileLocal(cfgDir + "/uri_grants.json");
        if (!txt.empty()) {
            std::string err;
            JQuick::Json j = JQuick::Json::parse(txt, err);
            if (err.empty() && j.is_object() && j["grants"].is_array()) {
                for (const auto &it : j["grants"].array_items()) {
                    if (!it.is_object()) continue;
                    UriGrantRecord rec;
                    rec.token = it["token"].string_value();
                    rec.fileName = it["fileName"].string_value();
                    rec.ownerAppId = it["ownerAppId"].string_value();
                    rec.targetAppId = it["targetAppId"].string_value();
                    rec.realPath = it["realPath"].string_value();
                    rec.writable = it["writable"].bool_value();
                    rec.allowPersist = it["allowPersist"].bool_value();
                    rec.persisted = true;
                    rec.createdAtMs = static_cast<int64_t>(it["createdAtMs"].number_value());
                    if (!rec.token.empty() && !rec.targetAppId.empty() && !rec.realPath.empty()) {
                        mGrants.push_back(std::move(rec));
                    }
                }
            }
        }
    }

    // Load intent_defaults.json
    {
        std::string txt = readTextFileLocal(cfgDir + "/intent_defaults.json");
        if (!txt.empty()) {
            std::string err;
            JQuick::Json j = JQuick::Json::parse(txt, err);
            if (err.empty() && j.is_object() && j["defaults"].is_object()) {
                for (const auto &kv : j["defaults"].object_items()) {
                    if (kv.second.is_string() && !kv.second.string_value().empty()) {
                        mDefaults.push_back(AppDefaultPair{kv.first, kv.second.string_value()});
                    }
                }
            }
        }
    }
}

void IntentBroker::saveGrantsLocked() const {
    JQuick::Json::array arr;
    for (const auto &g : mGrants) {
        if (!g.persisted) continue;
        arr.emplace_back(JQuick::Json::object{
            {"token", JQuick::Json(g.token)},
            {"fileName", JQuick::Json(g.fileName)},
            {"ownerAppId", JQuick::Json(g.ownerAppId)},
            {"targetAppId", JQuick::Json(g.targetAppId)},
            {"realPath", JQuick::Json(g.realPath)},
            {"writable", JQuick::Json(g.writable)},
            {"allowPersist", JQuick::Json(g.allowPersist)},
            {"createdAtMs", JQuick::Json(static_cast<double>(g.createdAtMs))},
        });
    }
    JQuick::Json root(JQuick::Json::object{{"grants", JQuick::Json(std::move(arr))}});
    writeTextAtomicLocal(resolveConfigStorageDirectory() + "/uri_grants.json", root.dump() + "\n");
}

void IntentBroker::saveDefaultsLocked() const {
    JQuick::Json::object defObj;
    for (const auto &p : mDefaults) {
        defObj[p.key] = JQuick::Json(p.appId);
    }
    JQuick::Json root(JQuick::Json::object{{"defaults", JQuick::Json(std::move(defObj))}});
    writeTextAtomicLocal(resolveConfigStorageDirectory() + "/intent_defaults.json", root.dump() + "\n");
}

std::string IntentBroker::mintRandomTokenLocked() const {
    uint8_t rnd[12] = {};
    bool readOk = false;
    int fd = ::open("/dev/urandom", O_RDONLY | O_CLOEXEC);
    if (fd >= 0) {
        ssize_t n = ::read(fd, rnd, sizeof(rnd));
        ::close(fd);
        readOk = (n == static_cast<ssize_t>(sizeof(rnd)));
    }
    if (!readOk) {
        static uint64_t sSeq = 1;
        uint64_t v0 = static_cast<uint64_t>(brokerNowMs()) ^ (sSeq++ * 0x9e3779b97f4a7c15ULL);
        uint64_t v1 = static_cast<uint64_t>(::getpid()) ^ (sSeq++ * 0xbf58476d1ce4e5b9ULL);
        std::memcpy(rnd, &v0, 8);
        std::memcpy(rnd + 8, &v1, 4);
    }
    static constexpr const char *kHex = "0123456789abcdef";
    std::string tok;
    tok.reserve(24);
    for (uint8_t b : rnd) {
        tok.push_back(kHex[(b >> 4) & 0xF]);
        tok.push_back(kHex[b & 0xF]);
    }
    return tok;
}

bool IntentBroker::prepareOutgoingUri(const IntentRequestSpec &req,
                                      const std::string &targetAppId,
                                      std::string &outUri,
                                      std::string &outScope,
                                      std::string &outFileName,
                                      std::string &outMimeType,
                                      bool &outWritableGrant,
                                      std::string &outErr) {
    outUri.clear();
    outScope = "none";
    outFileName.clear();
    outMimeType = req.mimeType;
    outWritableGrant = false;
    outErr.clear();

    if (req.uri.empty()) {
        return true;
    }

    std::string raw = req.uri;
    if (raw.rfind("file://", 0) == 0) {
        raw = raw.substr(7);
    }

    outFileName = extractFileName(raw);
    if (outMimeType.empty()) {
        outMimeType = inferMimeType(raw);
    }

    // 1. Canonicalize public storage paths (/userdisk/... or storage://... or shared://...)
    if (raw.rfind("storage://", 0) == 0 || raw.rfind("shared://", 0) == 0) {
        bool isVirt = false, ro = false;
        std::string resolved = resolveVirtualUriPath(
            raw, req.callerWorkspaceDir, req.callerDataDir, req.callerAppId, &isVirt, &ro);
        if (resolved.empty()) {
            outErr = "Blocked or invalid public storage URI";
            return false;
        }
        std::string canonical;
        if (normalizePublicStorageAbsPath(resolved, canonical)) {
            outUri = canonical;
        } else {
            outUri = raw;
        }
        outScope = "storage";
        return true;
    }
    if (!raw.empty() && raw[0] == '/') {
        std::string canonical;
        if (normalizePublicStorageAbsPath(raw, canonical)) {
            outUri = canonical;
            outScope = "storage";
            return true;
        }
    }

    // 2. External URIs (http/https/custom app scheme) pass through untouched
    size_t schPos = raw.find("://");
    if (schPos != std::string::npos) {
        std::string scheme = toLowerCopy(raw.substr(0, schPos));
        if (scheme != "data" && scheme != "tmp" && scheme != "app" &&
            scheme != "bundle" && scheme != "grant" && scheme != "internal") {
            outUri = raw;
            outScope = "external";
            return true;
        }
    }

    // 3. Re-delegating an existing grant:// held by caller
    if (raw.rfind("grant://", 0) == 0) {
        std::lock_guard<std::mutex> lk(mMutex);
        ensureLoadedLocked();
        std::string rest = raw.substr(8);
        size_t sl = rest.find('/');
        std::string tok = (sl == std::string::npos) ? rest : rest.substr(0, sl);
        const UriGrantRecord *srcRec = nullptr;
        for (const auto &g : mGrants) {
            if (g.token == tok &&
                (g.targetAppId == req.callerAppId || g.ownerAppId == req.callerAppId)) {
                srcRec = &g;
                break;
            }
        }
        if (!srcRec) {
            outErr = "Caller does not hold grant permission for URI";
            return false;
        }
        if (targetAppId == srcRec->targetAppId && (!req.grantWrite || srcRec->writable)) {
            outUri = raw;
            outScope = "grant";
            outWritableGrant = srcRec->writable;
            outFileName = srcRec->fileName;
            return true;
        }
        UriGrantRecord rec = *srcRec;
        rec.token = mintRandomTokenLocked();
        rec.targetAppId = targetAppId;
        rec.writable = req.grantWrite && srcRec->writable;
        rec.allowPersist = req.allowPersist && srcRec->allowPersist;
        rec.persisted = false;
        rec.createdAtMs = brokerNowMs();
        std::string safeName = sanitizeFileSegment(rec.fileName);
        outUri = "grant://" + rec.token + "/" + safeName;
        outScope = "grant";
        outWritableGrant = rec.writable;
        outFileName = rec.fileName;
        mGrants.push_back(std::move(rec));
        return true;
    }

    // 4. Caller-private URI (data://, tmp://, app://, bundle://, internal://, or caller abs path)
    std::string resolved;
    bool fromTmp = (raw.rfind("tmp://", 0) == 0);
    bool fromAppBundle = (raw.rfind("app://", 0) == 0 || raw.rfind("bundle://", 0) == 0);
    if (fromAppBundle) {
        std::string normUri = (raw.rfind("bundle://", 0) == 0) ? ("app://" + raw.substr(9)) : raw;
        resolved = resolveVirtualUriPath(normUri, req.callerWorkspaceDir, req.callerDataDir, req.callerAppId);
    } else if (raw.rfind("data://", 0) == 0 || fromTmp) {
        resolved = resolveVirtualUriPath(raw, req.callerWorkspaceDir, req.callerDataDir, req.callerAppId);
    } else if (raw.rfind("internal://files/", 0) == 0) {
        resolved = trimSlashesRight(req.callerDataDir) + "/files/" + raw.substr(17);
    } else if (raw.rfind("internal://cache/", 0) == 0) {
        resolved = trimSlashesRight(req.callerDataDir) + "/cache/" + raw.substr(17);
    } else if (raw.rfind("internal://", 0) == 0) {
        resolved = trimSlashesRight(req.callerDataDir) + "/" + raw.substr(11);
    } else if (!raw.empty() && raw[0] == '/') {
        // Only allow caller to share an arbitrary absolute path inside its own dataDir/workspace/tmp
        std::string dRoot = trimSlashesRight(req.callerDataDir);
        std::string wRoot = trimSlashesRight(req.callerWorkspaceDir);
        std::string tRoot = trimSlashesRight(resolveAppTempDirectory(req.callerAppId));
        if ((!dRoot.empty() && raw.rfind(dRoot + "/", 0) == 0) ||
            (!wRoot.empty() && raw.rfind(wRoot + "/", 0) == 0) ||
            (!tRoot.empty() && raw.rfind(tRoot + "/", 0) == 0)) {
            resolved = raw;
        }
    }

    if (resolved.empty() || isProtectedSystemMutationPath(resolved)) {
        outErr = "Source file is outside caller shareable sandbox";
        return false;
    }

    struct stat st{};
    if (::stat(resolved.c_str(), &st) != 0) {
        outErr = "Source file does not exist";
        return false;
    }

    std::string safeName = sanitizeFileSegment(outFileName.empty() ? extractFileName(resolved) : outFileName);
    std::lock_guard<std::mutex> lk(mMutex);
    ensureLoadedLocked();

    UriGrantRecord rec;
    rec.token = mintRandomTokenLocked();
    rec.fileName = safeName;
    rec.ownerAppId = req.callerAppId;
    rec.targetAppId = targetAppId;
    rec.realPath = resolved;
    rec.writable = req.grantWrite && !fromAppBundle;
    rec.allowPersist = req.allowPersist && !fromAppBundle && !fromTmp;
    rec.persisted = false;
    rec.createdAtMs = brokerNowMs();

    outUri = "grant://" + rec.token + "/" + safeName;
    outScope = (fromTmp || fromAppBundle) ? "transient" : "grant";
    outWritableGrant = rec.writable;
    outFileName = safeName;
    mGrants.push_back(std::move(rec));
    return true;
}

bool IntentBroker::prepareResultUriForCaller(const std::string &calleeAppId,
                                             const std::string &calleeWorkspaceDir,
                                             const std::string &calleeDataDir,
                                             const std::string &callerAppId,
                                             const std::string &rawResultJson,
                                             bool grantWrite,
                                             bool allowPersist,
                                             std::string &outFinalResultJson) {
    std::string err;
    JQuick::Json j = JQuick::Json::parse(rawResultJson, err);
    if (!err.empty() || !j.is_object()) {
        outFinalResultJson = rawResultJson;
        return false;
    }

    JQuick::Json::object obj = j.object_items();
    auto uriIt = obj.find("uri");
    if (uriIt != obj.end() && uriIt->second.is_string() && !uriIt->second.string_value().empty()) {
        IntentRequestSpec req;
        req.callerAppId = calleeAppId;
        req.callerWorkspaceDir = calleeWorkspaceDir;
        req.callerDataDir = calleeDataDir;
        req.uri = uriIt->second.string_value();
        req.grantWrite = grantWrite;
        req.allowPersist = allowPersist;

        std::string outUri, outScope, outName, outMime, pErr;
        bool writable = false;
        if (prepareOutgoingUri(req, callerAppId, outUri, outScope, outName, outMime, writable, pErr)) {
            obj["uri"] = JQuick::Json(outUri);
            obj["uriScope"] = JQuick::Json(outScope);
            if (!outName.empty() && obj.find("fileName") == obj.end()) {
                obj["fileName"] = JQuick::Json(outName);
            }
            if (!outMime.empty() && obj.find("mimeType") == obj.end()) {
                obj["mimeType"] = JQuick::Json(outMime);
            }
        }
    }
    if (obj.find("ok") == obj.end()) {
        bool canceled = (obj.find("canceled") != obj.end() && obj["canceled"].bool_value());
        obj["ok"] = JQuick::Json(!canceled);
    }
    outFinalResultJson = JQuick::Json(std::move(obj)).dump();
    return true;
}

std::string IntentBroker::resolveGrantUriPath(const std::string &callerAppId,
                                              const std::string &grantUri,
                                              bool *outIsVirtual,
                                              bool *outReadOnly) {
    if (outIsVirtual) *outIsVirtual = true;
    if (outReadOnly) *outReadOnly = true;
    if (grantUri.rfind("grant://", 0) != 0) return {};

    std::string rest = grantUri.substr(8);
    size_t sl = rest.find('/');
    std::string tok = (sl == std::string::npos) ? rest : rest.substr(0, sl);
    if (tok.empty()) return {};

    std::lock_guard<std::mutex> lk(mMutex);
    ensureLoadedLocked();
    for (const auto &g : mGrants) {
        if (g.token == tok) {
            if (!callerAppId.empty() && callerAppId != g.targetAppId && callerAppId != g.ownerAppId) {
                return {};
            }
            if (outReadOnly) *outReadOnly = !g.writable;
            return g.realPath;
        }
    }
    return {};
}

bool IntentBroker::persistUriPermission(const std::string &callerAppId, const std::string &grantUri) {
    if (grantUri.rfind("grant://", 0) != 0) return false;
    std::string rest = grantUri.substr(8);
    size_t sl = rest.find('/');
    std::string tok = (sl == std::string::npos) ? rest : rest.substr(0, sl);
    if (tok.empty()) return false;

    std::lock_guard<std::mutex> lk(mMutex);
    ensureLoadedLocked();
    for (auto &g : mGrants) {
        if (g.token == tok && (callerAppId.empty() || g.targetAppId == callerAppId)) {
            if (!g.allowPersist) return false;
            if (!g.persisted) {
                g.persisted = true;
                saveGrantsLocked();
            }
            return true;
        }
    }
    return false;
}

bool IntentBroker::releaseUriPermission(const std::string &callerAppId, const std::string &grantUri) {
    if (grantUri.rfind("grant://", 0) != 0) return false;
    std::string rest = grantUri.substr(8);
    size_t sl = rest.find('/');
    std::string tok = (sl == std::string::npos) ? rest : rest.substr(0, sl);
    if (tok.empty()) return false;

    std::lock_guard<std::mutex> lk(mMutex);
    ensureLoadedLocked();
    bool removed = false;
    bool needSave = false;
    for (auto it = mGrants.begin(); it != mGrants.end(); ) {
        if (it->token == tok &&
            (callerAppId.empty() || it->targetAppId == callerAppId || it->ownerAppId == callerAppId)) {
            if (it->persisted) needSave = true;
            it = mGrants.erase(it);
            removed = true;
        } else {
            ++it;
        }
    }
    if (needSave) saveGrantsLocked();
    return removed;
}

std::string IntentBroker::getUriGrantInfoJson(const std::string &callerAppId, const std::string &grantUri) {
    if (grantUri.rfind("storage://", 0) == 0 || grantUri.rfind("shared://", 0) == 0) {
        return JQuick::Json(JQuick::Json::object{
            {"valid", JQuick::Json(true)},
            {"scope", JQuick::Json("storage")},
            {"writable", JQuick::Json(true)},
            {"persisted", JQuick::Json(true)},
            {"allowPersist", JQuick::Json(true)},
        }).dump();
    }
    if (grantUri.rfind("grant://", 0) != 0) {
        return JQuick::Json(JQuick::Json::object{{"valid", JQuick::Json(false)}}).dump();
    }
    std::string rest = grantUri.substr(8);
    size_t sl = rest.find('/');
    std::string tok = (sl == std::string::npos) ? rest : rest.substr(0, sl);

    std::lock_guard<std::mutex> lk(mMutex);
    ensureLoadedLocked();
    for (const auto &g : mGrants) {
        if (g.token == tok && (callerAppId.empty() || g.targetAppId == callerAppId || g.ownerAppId == callerAppId)) {
            return JQuick::Json(JQuick::Json::object{
                {"valid", JQuick::Json(true)},
                {"scope", JQuick::Json(g.allowPersist ? "grant" : "transient")},
                {"fileName", JQuick::Json(g.fileName)},
                {"ownerAppId", JQuick::Json(g.ownerAppId)},
                {"writable", JQuick::Json(g.writable)},
                {"persisted", JQuick::Json(g.persisted)},
                {"allowPersist", JQuick::Json(g.allowPersist)},
            }).dump();
        }
    }
    return JQuick::Json(JQuick::Json::object{{"valid", JQuick::Json(false)}}).dump();
}

std::vector<IntentMatchCandidate> IntentBroker::queryMatchingHandlers(
    const IntentRequestSpec &req,
    const std::vector<MiniAppInfo> &installedApps,
    std::string *outDefaultAppId) {
    if (outDefaultAppId) outDefaultAppId->clear();

    const std::string action = normalizeAction(req.action);
    std::string ext = toLowerCopy(req.extension);
    if (ext.empty() && !req.uri.empty()) ext = extractExtension(req.uri);
    std::string mime = toLowerCopy(req.mimeType);
    if (mime.empty() && !req.uri.empty()) mime = inferMimeType(req.uri);
    std::string scheme;
    size_t schPos = req.uri.find("://");
    if (schPos != std::string::npos) {
        scheme = toLowerCopy(req.uri.substr(0, schPos));
    }

    const std::string defKey = defaultKeyForRequest(req);
    std::string defAppId = getDefaultHandler(defKey);

    std::vector<IntentMatchCandidate> out;
    for (const auto &app : installedApps) {
        if (app.appid.empty()) continue;
        if (!req.targetAppId.empty() && app.appid != req.targetAppId) continue;
        if (req.targetAppId.empty() && !req.includeSelf && app.appid == req.callerAppId) continue;

        bool matched = false;
        IntentMatchCandidate bestCand;
        bestCand.appId = app.appid;
        bestCand.appName = app.appName.empty() ? app.appid : app.appName;
        bestCand.iconPath = app.iconPath;
        bestCand.page = req.targetPage.empty() ? "index" : req.targetPage;
        bestCand.isDefault = (!defAppId.empty() && app.appid == defAppId);

        for (const auto &flt : app.intents) {
            if (!filterMatchesRequest(flt, action, ext, mime, scheme)) continue;
            if (!matched || flt.priority > bestCand.priority) {
                matched = true;
                bestCand.priority = flt.priority;
                if (req.targetPage.empty()) {
                    bestCand.page = flt.page.empty() ? "index" : flt.page;
                }
                if (!flt.label.empty()) {
                    bestCand.label = flt.label;
                }
            }
        }

        // Explicit launch to a specific targetAppId is always allowed even if manifest lacks intents
        if (!matched && !req.targetAppId.empty()) {
            matched = true;
        }

        if (matched) {
            if (bestCand.isDefault && outDefaultAppId) {
                *outDefaultAppId = bestCand.appId;
            }
            out.push_back(std::move(bestCand));
        }
    }

    std::sort(out.begin(), out.end(), [](const IntentMatchCandidate &a, const IntentMatchCandidate &b) {
        if (a.isDefault != b.isDefault) return a.isDefault > b.isDefault;
        if (a.priority != b.priority) return a.priority > b.priority;
        return a.appName < b.appName;
    });
    return out;
}

void IntentBroker::setDefaultHandler(const std::string &key, const std::string &appId) {
    if (key.empty() || appId.empty()) return;
    std::lock_guard<std::mutex> lk(mMutex);
    ensureLoadedLocked();
    for (auto &p : mDefaults) {
        if (p.key == key) {
            p.appId = appId;
            saveDefaultsLocked();
            return;
        }
    }
    mDefaults.push_back(AppDefaultPair{key, appId});
    saveDefaultsLocked();
}

std::string IntentBroker::getDefaultHandler(const std::string &key) {
    if (key.empty()) return {};
    std::lock_guard<std::mutex> lk(mMutex);
    ensureLoadedLocked();
    for (const auto &p : mDefaults) {
        if (p.key == key) return p.appId;
    }
    return {};
}

std::string IntentBroker::getIntentDefaultsJson() {
    std::lock_guard<std::mutex> lk(mMutex);
    ensureLoadedLocked();
    JQuick::Json::object obj;
    for (const auto &p : mDefaults) {
        obj[p.key] = JQuick::Json(p.appId);
    }
    return JQuick::Json(std::move(obj)).dump();
}

void IntentBroker::clearIntentDefaults(const std::string &appId) {
    std::lock_guard<std::mutex> lk(mMutex);
    ensureLoadedLocked();
    bool changed = false;
    if (appId.empty()) {
        if (!mDefaults.empty()) {
            mDefaults.clear();
            changed = true;
        }
    } else {
        for (auto it = mDefaults.begin(); it != mDefaults.end(); ) {
            if (it->appId == appId) {
                it = mDefaults.erase(it);
                changed = true;
            } else {
                ++it;
            }
        }
    }
    if (changed) saveDefaultsLocked();
}

void IntentBroker::pushPendingIntentForTarget(const std::string &targetAppId, const IntentPayloadSpec &payload) {
    if (targetAppId.empty()) return;
    std::lock_guard<std::mutex> lk(mMutex);
    mPendingIntents.erase(
        std::remove_if(mPendingIntents.begin(), mPendingIntents.end(),
                       [&](const IntentPayloadSpec &p) { return p.targetAppId == targetAppId; }),
        mPendingIntents.end());
    mPendingIntents.push_back(payload);

    mLastIntents.erase(
        std::remove_if(mLastIntents.begin(), mLastIntents.end(),
                       [&](const IntentPayloadSpec &p) { return p.targetAppId == targetAppId; }),
        mLastIntents.end());
    mLastIntents.push_back(payload);
}

bool IntentBroker::peekOrConsumePendingIntent(const std::string &appId, bool consume, IntentPayloadSpec &outPayload) {
    if (appId.empty()) return false;
    std::lock_guard<std::mutex> lk(mMutex);
    for (auto it = mPendingIntents.begin(); it != mPendingIntents.end(); ++it) {
        if (it->targetAppId == appId) {
            outPayload = *it;
            if (consume) mPendingIntents.erase(it);
            return true;
        }
    }
    if (!consume) {
        for (const auto &p : mLastIntents) {
            if (p.targetAppId == appId) {
                outPayload = p;
                return true;
            }
        }
    }
    return false;
}

void IntentBroker::registerPendingResultCall(const PendingIntentResultCall &call) {
    if (call.targetAppId.empty() || call.promiseTicket <= 0) return;
    std::lock_guard<std::mutex> lk(mMutex);
    mPendingResults.push_back(call);
}

bool IntentBroker::takePendingResultForCallee(const std::string &calleeAppId, PendingIntentResultCall &outCall) {
    if (calleeAppId.empty()) return false;
    std::lock_guard<std::mutex> lk(mMutex);
    for (auto it = mPendingResults.rbegin(); it != mPendingResults.rend(); ++it) {
        if (it->targetAppId == calleeAppId) {
            outCall = *it;
            mPendingResults.erase(std::next(it).base());
            return true;
        }
    }
    return false;
}

std::vector<PendingIntentResultCall> IntentBroker::takeCanceledResultsForTargetExit(const std::string &calleeAppId) {
    std::vector<PendingIntentResultCall> canceled;
    if (calleeAppId.empty()) return canceled;
    std::lock_guard<std::mutex> lk(mMutex);
    for (auto it = mPendingResults.begin(); it != mPendingResults.end(); ) {
        if (it->targetAppId == calleeAppId) {
            canceled.push_back(*it);
            it = mPendingResults.erase(it);
        } else {
            ++it;
        }
    }
    return canceled;
}

void IntentBroker::onSessionDestroyed(const std::string &appId) {
    if (appId.empty()) return;
    std::lock_guard<std::mutex> lk(mMutex);
    ensureLoadedLocked();
    mGrants.erase(
        std::remove_if(mGrants.begin(), mGrants.end(),
                       [&](const UriGrantRecord &g) { return !g.persisted && g.targetAppId == appId; }),
        mGrants.end());
    mPendingIntents.erase(
        std::remove_if(mPendingIntents.begin(), mPendingIntents.end(),
                       [&](const IntentPayloadSpec &p) { return p.targetAppId == appId; }),
        mPendingIntents.end());
    mLastIntents.erase(
        std::remove_if(mLastIntents.begin(), mLastIntents.end(),
                       [&](const IntentPayloadSpec &p) { return p.targetAppId == appId; }),
        mLastIntents.end());
}

void IntentBroker::onAppUninstalled(const std::string &appId) {
    if (appId.empty()) return;
    std::lock_guard<std::mutex> lk(mMutex);
    ensureLoadedLocked();
    bool grantsChanged = false;
    for (auto it = mGrants.begin(); it != mGrants.end(); ) {
        if (it->ownerAppId == appId || it->targetAppId == appId) {
            if (it->persisted) grantsChanged = true;
            it = mGrants.erase(it);
        } else {
            ++it;
        }
    }
    if (grantsChanged) saveGrantsLocked();

    bool defsChanged = false;
    for (auto it = mDefaults.begin(); it != mDefaults.end(); ) {
        if (it->appId == appId) {
            it = mDefaults.erase(it);
            defsChanged = true;
        } else {
            ++it;
        }
    }
    if (defsChanged) saveDefaultsLocked();
}

} // namespace openfalcon
