// SPDX-License-Identifier: MIT
#include "openfalcon/mini_json.h"

#include <yyjson.h>

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace openfalcon::mini_json {

namespace {

constexpr int kMaxDepth = 64;

bool yyjsonValToValue(yyjson_val *v, int depth, Value &out, std::string &err) {
    if (depth > kMaxDepth) {
        err = "exceeded maximum JSON nesting depth";
        return false;
    }
    if (!v || yyjson_is_null(v)) {
        out = Value{};
        out.type = Type::Null;
        return true;
    }
    if (yyjson_is_bool(v)) {
        out = Value{};
        out.type = Type::Bool;
        out.boolVal = yyjson_get_bool(v);
        return true;
    }
    if (yyjson_is_num(v)) {
        out = Value{};
        out.type = Type::Number;
        out.numVal = yyjson_get_num(v);
        return true;
    }
    if (yyjson_is_str(v)) {
        out = Value{};
        out.type = Type::String;
        const char *s = yyjson_get_str(v);
        size_t len = yyjson_get_len(v);
        if (s && len > 0) out.strVal.assign(s, len);
        return true;
    }
    if (yyjson_is_arr(v)) {
        out = Value{};
        out.type = Type::Array;
        out.arrVal.reserve(yyjson_arr_size(v));
        yyjson_arr_iter it = yyjson_arr_iter_with(v);
        yyjson_val *elem = nullptr;
        while ((elem = yyjson_arr_iter_next(&it)) != nullptr) {
            Value child;
            if (!yyjsonValToValue(elem, depth + 1, child, err)) return false;
            out.arrVal.push_back(std::move(child));
        }
        return true;
    }
    if (yyjson_is_obj(v)) {
        out = Value{};
        out.type = Type::Object;
        yyjson_obj_iter it = yyjson_obj_iter_with(v);
        yyjson_val *k = nullptr;
        while ((k = yyjson_obj_iter_next(&it)) != nullptr) {
            yyjson_val *val = yyjson_obj_iter_get_val(k);
            Value child;
            if (!yyjsonValToValue(val, depth + 1, child, err)) return false;
            const char *ks = yyjson_get_str(k);
            size_t kl = yyjson_get_len(k);
            out.objVal.emplace(std::string(ks ? ks : "", kl), std::move(child));
        }
        return true;
    }
    err = "unexpected yyjson value type";
    return false;
}

} // namespace

const Value *Value::find(std::string_view key) const {
    if (type != Type::Object) return nullptr;
    auto it = objVal.find(std::string(key));
    return (it == objVal.end()) ? nullptr : &it->second;
}

bool Value::hasKey(std::string_view key) const {
    return find(key) != nullptr;
}

std::string Value::getString(std::string_view key, std::string_view defVal) const {
    const Value *v = find(key);
    if (!v) return std::string(defVal);
    if (v->type == Type::String) return v->strVal;
    return std::string(defVal);
}

bool Value::getBool(std::string_view key, bool defVal) const {
    const Value *v = find(key);
    if (!v) return defVal;
    if (v->type == Type::Bool) return v->boolVal;
    if (v->type == Type::Number) return v->numVal != 0.0;
    if (v->type == Type::String) {
        if (v->strVal == "true" || v->strVal == "1") return true;
        if (v->strVal == "false" || v->strVal == "0") return false;
    }
    return defVal;
}

int64_t Value::getInt(std::string_view key, int64_t defVal) const {
    const Value *v = find(key);
    if (!v) return defVal;
    if (v->type == Type::Number) return static_cast<int64_t>(v->numVal);
    if (v->type == Type::Bool) return v->boolVal ? 1 : 0;
    if (v->type == Type::String && !v->strVal.empty()) {
        char *ep = nullptr;
        long long n = std::strtoll(v->strVal.c_str(), &ep, 10);
        if (ep != v->strVal.c_str()) return static_cast<int64_t>(n);
    }
    return defVal;
}

double Value::getDouble(std::string_view key, double defVal) const {
    const Value *v = find(key);
    if (!v) return defVal;
    if (v->type == Type::Number) return v->numVal;
    if (v->type == Type::String && !v->strVal.empty()) {
        char *ep = nullptr;
        double d = std::strtod(v->strVal.c_str(), &ep);
        if (ep != v->strVal.c_str() && std::isfinite(d)) return d;
    }
    return defVal;
}

bool parse(std::string_view input, Value &out, std::string *outErr, bool allowComments) {
    out = Value{};
    if (input.empty()) {
        if (outErr) *outErr = "empty JSON input";
        return false;
    }
    const yyjson_read_flag flg = allowComments
        ? (YYJSON_READ_ALLOW_COMMENTS | YYJSON_READ_ALLOW_TRAILING_COMMAS)
        : YYJSON_READ_NOFLAG;
    yyjson_read_err yerr{};
    // Never pass YYJSON_READ_INSITU; yyjson treats input strictly read-only.
    yyjson_doc *doc = yyjson_read_opts(const_cast<char *>(input.data()), input.size(), flg, nullptr, &yerr);
    if (!doc) {
        if (outErr) *outErr = (yerr.msg && yerr.msg[0]) ? yerr.msg : "invalid JSON input";
        return false;
    }
    std::string err;
    const bool ok = yyjsonValToValue(yyjson_doc_get_root(doc), 0, out, err);
    yyjson_doc_free(doc);
    if (!ok) {
        out = Value{};
        if (outErr) *outErr = std::move(err);
    }
    return ok;
}

std::string_view extractFirstJsonObjectSlice(std::string_view input) {
    size_t start = input.find('{');
    if (start == std::string_view::npos) return {};
    int depth = 0;
    bool inStr = false;
    bool escaped = false;
    for (size_t i = start; i < input.size(); ++i) {
        char c = input[i];
        if (inStr) {
            if (escaped) {
                escaped = false;
            } else if (c == '\\') {
                escaped = true;
            } else if (c == '"') {
                inStr = false;
            }
            continue;
        }
        if (c == '"') {
            inStr = true;
        } else if (c == '{') {
            ++depth;
        } else if (c == '}') {
            --depth;
            if (depth == 0) {
                return input.substr(start, i - start + 1);
            }
        }
    }
    return {};
}

std::string escapeString(std::string_view s) {
    std::string out;
    out.reserve(s.size() + 8);
    for (unsigned char c : s) {
        switch (c) {
            case '"':  out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\b': out += "\\b"; break;
            case '\f': out += "\\f"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (c < 0x20) {
                    char buf[8];
                    std::snprintf(buf, sizeof(buf), "\\u%04x", c);
                    out += buf;
                } else {
                    out.push_back(static_cast<char>(c));
                }
                break;
        }
    }
    return out;
}

} // namespace openfalcon::mini_json
