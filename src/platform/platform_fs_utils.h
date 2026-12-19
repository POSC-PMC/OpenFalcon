// SPDX-License-Identifier: MIT
#pragma once

#include "jquick/jquick_json.h"

#include <cctype>
#include <fstream>
#include <string>
#include <sys/stat.h>
#include <vector>

namespace openfalcon::platform_internal {

inline std::string readWholeFile(const std::string &path) {
    if (path.empty()) return {};
    std::ifstream ifs(path, std::ios::binary);
    if (!ifs) return {};
    return std::string((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
}

inline bool fileExists(const std::string &path) {
    if (path.empty()) return false;
    struct stat st{};
    return stat(path.c_str(), &st) == 0;
}

inline bool dirExists(const std::string &path) {
    if (path.empty()) return false;
    struct stat st{};
    return stat(path.c_str(), &st) == 0 && S_ISDIR(st.st_mode);
}

inline std::string trimTrailingSlashesLocal(std::string p) {
    while (p.size() > 1 && p.back() == '/') p.pop_back();
    return p;
}

inline void mkdirsLocal(const std::string &path) {
    if (path.empty()) return;
    std::string cur;
    for (size_t i = 0; i < path.size(); ++i) {
        cur.push_back(path[i]);
        if (path[i] == '/' && cur.size() > 1) {
            mkdir(cur.c_str(), 0755);
        }
    }
    mkdir(path.c_str(), 0755);
}

inline std::string toLowerAsciiLocal(std::string s) {
    for (char &c : s) {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    return s;
}

inline bool normalizeClampedRelPath(const std::string &rawSub, std::string &outNorm, bool rejectParentEscape = false) {
    outNorm.clear();
    std::vector<std::string> parts;
    size_t pos = 0;
    while (pos <= rawSub.size()) {
        size_t sl = rawSub.find('/', pos);
        std::string seg = (sl == std::string::npos) ? rawSub.substr(pos) : rawSub.substr(pos, sl - pos);
        if (seg.empty() || seg == ".") {
            // skip
        } else if (seg == "..") {
            if (rejectParentEscape) return false;
            if (!parts.empty()) parts.pop_back();
        } else {
            parts.push_back(seg);
        }
        if (sl == std::string::npos) break;
        pos = sl + 1;
    }
    for (size_t i = 0; i < parts.size(); ++i) {
        if (i > 0) outNorm.push_back('/');
        outNorm += parts[i];
    }
    return true;
}

inline void readJsonStringArray(const JQuick::Json &arr, std::vector<std::string> &out) {
    if (!arr.is_array()) return;
    out.clear();
    for (const auto &el : arr.array_items()) {
        if (el.is_string() && !el.string_value().empty()) {
            out.push_back(el.string_value());
        }
    }
}

} // namespace openfalcon::platform_internal
