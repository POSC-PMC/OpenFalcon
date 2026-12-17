// SPDX-License-Identifier: MIT
#pragma once

#include <algorithm>
#include <string>
#include <vector>

namespace openfalcon {
namespace pathutil {

inline std::string toForwardSlashes(std::string s) {
    for (char &ch : s) {
        if (ch == '\\') ch = '/';
    }
    return s;
}

inline bool isAbsolutePosixPath(const std::string &raw) {
    return !raw.empty() && (raw[0] == '/' || raw[0] == '\\');
}

inline std::string normalizePosixPath(const std::string &raw) {
    if (raw.empty()) return ".";
    std::string s = toForwardSlashes(raw);
    const bool isAbs = (!s.empty() && s[0] == '/');
    const bool trailingSlash = (s.size() > 1 && s.back() == '/');

    std::vector<std::string> parts;
    size_t i = 0;
    const size_t n = s.size();
    while (i < n) {
        while (i < n && s[i] == '/') ++i;
        if (i >= n) break;
        size_t j = s.find('/', i);
        if (j == std::string::npos) j = n;
        std::string seg = s.substr(i, j - i);
        if (seg == ".") {
            // Skip
        } else if (seg == "..") {
            if (!parts.empty() && parts.back() != "..") {
                parts.pop_back();
            } else if (!isAbs) {
                parts.emplace_back("..");
            }
        } else if (!seg.empty()) {
            parts.push_back(std::move(seg));
        }
        i = j;
    }

    if (parts.empty()) {
        return isAbs ? "/" : (trailingSlash ? "./" : ".");
    }

    std::string out = isAbs ? "/" : "";
    for (size_t k = 0; k < parts.size(); ++k) {
        if (k > 0) out.push_back('/');
        out += parts[k];
    }
    if (trailingSlash && out != "/" && !(parts.back() == "..")) {
        out.push_back('/');
    }
    return out;
}

inline std::string joinPosixPaths(const std::vector<std::string> &parts) {
    std::string joined;
    for (const auto &p : parts) {
        if (p.empty()) continue;
        if (joined.empty()) {
            joined = p;
        } else {
            joined.push_back('/');
            joined += p;
        }
    }
    if (joined.empty()) return ".";
    return normalizePosixPath(joined);
}

inline std::string dirnamePosixPath(const std::string &raw) {
    if (raw.empty()) return ".";
    std::string s = toForwardSlashes(raw);
    const bool hasRoot = (!s.empty() && s[0] == '/');
    size_t end = s.size();
    while (end > 0 && s[end - 1] == '/') --end;
    if (end == 0) {
        return hasRoot ? "/" : ".";
    }
    size_t slash = s.rfind('/', end - 1);
    if (slash == std::string::npos) {
        return ".";
    }
    if (slash == 0) {
        return "/";
    }
    while (slash > 1 && s[slash - 1] == '/') --slash;
    return s.substr(0, slash);
}

inline std::string basenamePosixPath(const std::string &raw, const std::string &ext = {}) {
    if (raw.empty()) return {};
    std::string s = toForwardSlashes(raw);
    size_t end = s.size();
    while (end > 0 && s[end - 1] == '/') --end;
    if (end == 0) return {};
    size_t slash = s.rfind('/', end - 1);
    size_t start = (slash == std::string::npos) ? 0 : (slash + 1);
    std::string base = s.substr(start, end - start);
    if (!ext.empty() && base.size() >= ext.size() &&
        base.compare(base.size() - ext.size(), ext.size(), ext) == 0) {
        base.erase(base.size() - ext.size());
    }
    return base;
}

inline std::string extnamePosixPath(const std::string &raw) {
    std::string base = basenamePosixPath(raw);
    if (base.empty() || base == "." || base == "..") return {};
    size_t dot = base.rfind('.');
    if (dot == std::string::npos || dot == 0) return {};
    return base.substr(dot);
}

inline std::string resolvePosixPaths(const std::vector<std::string> &parts,
                                     const std::string &defaultBase) {
    std::string resolvedPath;
    bool resolvedAbs = false;
    for (size_t idx = parts.size(); idx > 0; --idx) {
        const std::string &part = parts[idx - 1];
        if (part.empty()) continue;
        std::string p = toForwardSlashes(part);
        if (resolvedPath.empty()) {
            resolvedPath = p;
        } else {
            resolvedPath = p + "/" + resolvedPath;
        }
        resolvedAbs = (!resolvedPath.empty() && resolvedPath[0] == '/');
        if (resolvedAbs) break;
    }

    if (!resolvedAbs) {
        std::string base = toForwardSlashes(defaultBase.empty() ? "/" : defaultBase);
        if (base.empty() || base[0] != '/') {
            base = "/" + base;
        }
        resolvedPath = resolvedPath.empty() ? base : (base + "/" + resolvedPath);
    }

    std::string norm = normalizePosixPath(resolvedPath);
    if (norm.size() > 1 && norm.back() == '/') {
        norm.pop_back();
    }
    return norm;
}

} // namespace pathutil
} // namespace openfalcon
