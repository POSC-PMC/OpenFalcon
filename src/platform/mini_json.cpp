// SPDX-License-Identifier: MIT
#include "openfalcon/mini_json.h"

#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace openfalcon::mini_json {

namespace {

constexpr int kMaxDepth = 64;

int hexNibble(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return 10 + (c - 'a');
    if (c >= 'A' && c <= 'F') return 10 + (c - 'A');
    return -1;
}

int parseHex4(const char *p) {
    int v = 0;
    for (int i = 0; i < 4; ++i) {
        int d = hexNibble(p[i]);
        if (d < 0) return -1;
        v = (v << 4) | d;
    }
    return v;
}

void appendUtf8Cp(std::string &out, uint32_t cp) {
    if (cp <= 0x7Fu) {
        out.push_back(static_cast<char>(cp));
    } else if (cp <= 0x7FFu) {
        out.push_back(static_cast<char>(0xC0u | (cp >> 6)));
        out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
    } else if (cp <= 0xFFFFu) {
        out.push_back(static_cast<char>(0xE0u | (cp >> 12)));
        out.push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu)));
        out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
    } else if (cp <= 0x10FFFFu) {
        out.push_back(static_cast<char>(0xF0u | (cp >> 18)));
        out.push_back(static_cast<char>(0x80u | ((cp >> 12) & 0x3Fu)));
        out.push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu)));
        out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
    }
}

class Parser {
public:
    explicit Parser(std::string_view in) : mIn(in) {}

    bool parseRoot(Value &out, std::string &err) {
        skipWs();
        if (!parseValue(out, 0, err)) return false;
        skipWs();
        if (mPos != mIn.size()) {
            err = "unexpected trailing characters";
            return false;
        }
        return true;
    }

private:
    void skipWs() {
        while (mPos < mIn.size()) {
            char c = mIn[mPos];
            if (c == ' ' || c == '\t' || c == '\r' || c == '\n') ++mPos;
            else break;
        }
    }

    bool parseString(std::string &out, std::string &err) {
        if (mPos >= mIn.size() || mIn[mPos] != '"') {
            err = "expected '\"'";
            return false;
        }
        ++mPos;
        out.clear();
        while (mPos < mIn.size()) {
            char c = mIn[mPos++];
            if (c == '"') return true;
            if (static_cast<unsigned char>(c) < 0x20) {
                err = "unescaped control character in string";
                return false;
            }
            if (c == '\\') {
                if (mPos >= mIn.size()) {
                    err = "unterminated escape sequence";
                    return false;
                }
                char esc = mIn[mPos++];
                switch (esc) {
                    case '"':  out.push_back('"'); break;
                    case '\\': out.push_back('\\'); break;
                    case '/':  out.push_back('/'); break;
                    case 'b':  out.push_back('\b'); break;
                    case 'f':  out.push_back('\f'); break;
                    case 'n':  out.push_back('\n'); break;
                    case 'r':  out.push_back('\r'); break;
                    case 't':  out.push_back('\t'); break;
                    case 'u': {
                        if (mPos + 4 > mIn.size()) {
                            err = "truncated \\u escape";
                            return false;
                        }
                        int u1 = parseHex4(mIn.data() + mPos);
                        if (u1 < 0) {
                            err = "invalid \\u hex digits";
                            return false;
                        }
                        mPos += 4;
                        uint32_t cp = static_cast<uint32_t>(u1);
                        if (cp >= 0xD800u && cp <= 0xDBFFu) {
                            if (mPos + 6 <= mIn.size() && mIn[mPos] == '\\' && mIn[mPos + 1] == 'u') {
                                int u2 = parseHex4(mIn.data() + mPos + 2);
                                if (u2 >= 0xDC00 && u2 <= 0xDFFF) {
                                    mPos += 6;
                                    cp = 0x10000u + (((cp - 0xD800u) << 10) |
                                                     (static_cast<uint32_t>(u2) - 0xDC00u));
                                }
                            }
                        }
                        appendUtf8Cp(out, cp);
                        break;
                    }
                    default:
                        err = "invalid escape character";
                        return false;
                }
            } else {
                out.push_back(c);
            }
        }
        err = "unterminated string";
        return false;
    }

    bool parseNumber(Value &out, std::string &err) {
        const size_t start = mPos;
        if (mPos < mIn.size() && mIn[mPos] == '-') ++mPos;
        if (mPos >= mIn.size()) {
            err = "invalid number";
            return false;
        }
        if (mIn[mPos] == '0') {
            ++mPos;
        } else if (std::isdigit(static_cast<unsigned char>(mIn[mPos]))) {
            while (mPos < mIn.size() && std::isdigit(static_cast<unsigned char>(mIn[mPos]))) ++mPos;
        } else {
            err = "invalid number";
            return false;
        }
        if (mPos < mIn.size() && mIn[mPos] == '.') {
            ++mPos;
            if (mPos >= mIn.size() || !std::isdigit(static_cast<unsigned char>(mIn[mPos]))) {
                err = "invalid fractional number";
                return false;
            }
            while (mPos < mIn.size() && std::isdigit(static_cast<unsigned char>(mIn[mPos]))) ++mPos;
        }
        if (mPos < mIn.size() && (mIn[mPos] == 'e' || mIn[mPos] == 'E')) {
            ++mPos;
            if (mPos < mIn.size() && (mIn[mPos] == '+' || mIn[mPos] == '-')) ++mPos;
            if (mPos >= mIn.size() || !std::isdigit(static_cast<unsigned char>(mIn[mPos]))) {
                err = "invalid exponent";
                return false;
            }
            while (mPos < mIn.size() && std::isdigit(static_cast<unsigned char>(mIn[mPos]))) ++mPos;
        }
        std::string tmp(mIn.substr(start, mPos - start));
        char *ep = nullptr;
        double val = std::strtod(tmp.c_str(), &ep);
        if (!ep || ep != tmp.c_str() + tmp.size() || !std::isfinite(val)) {
            err = "number out of range";
            return false;
        }
        out.type = Type::Number;
        out.numVal = val;
        return true;
    }

    bool parseArray(Value &out, int depth, std::string &err) {
        ++mPos; // '['
        out.type = Type::Array;
        out.arrVal.clear();
        skipWs();
        if (mPos < mIn.size() && mIn[mPos] == ']') {
            ++mPos;
            return true;
        }
        for (;;) {
            skipWs();
            Value item;
            if (!parseValue(item, depth + 1, err)) return false;
            out.arrVal.push_back(std::move(item));
            skipWs();
            if (mPos >= mIn.size()) {
                err = "unterminated array";
                return false;
            }
            if (mIn[mPos] == ']') {
                ++mPos;
                return true;
            }
            if (mIn[mPos] != ',') {
                err = "expected ',' or ']'";
                return false;
            }
            ++mPos;
        }
    }

    bool parseObject(Value &out, int depth, std::string &err) {
        ++mPos; // '{'
        out.type = Type::Object;
        out.objVal.clear();
        skipWs();
        if (mPos < mIn.size() && mIn[mPos] == '}') {
            ++mPos;
            return true;
        }
        for (;;) {
            skipWs();
            std::string key;
            if (!parseString(key, err)) return false;
            skipWs();
            if (mPos >= mIn.size() || mIn[mPos] != ':') {
                err = "expected ':' after object key";
                return false;
            }
            ++mPos;
            skipWs();
            Value val;
            if (!parseValue(val, depth + 1, err)) return false;
            out.objVal[std::move(key)] = std::move(val);
            skipWs();
            if (mPos >= mIn.size()) {
                err = "unterminated object";
                return false;
            }
            if (mIn[mPos] == '}') {
                ++mPos;
                return true;
            }
            if (mIn[mPos] != ',') {
                err = "expected ',' or '}'";
                return false;
            }
            ++mPos;
        }
    }

    bool parseValue(Value &out, int depth, std::string &err) {
        if (depth > kMaxDepth) {
            err = "maximum JSON depth exceeded";
            return false;
        }
        if (mPos >= mIn.size()) {
            err = "unexpected end of JSON";
            return false;
        }
        char c = mIn[mPos];
        if (c == '{') return parseObject(out, depth, err);
        if (c == '[') return parseArray(out, depth, err);
        if (c == '"') {
            out.type = Type::String;
            return parseString(out.strVal, err);
        }
        if (c == 't' && mIn.substr(mPos, 4) == "true") {
            mPos += 4;
            out.type = Type::Bool;
            out.boolVal = true;
            return true;
        }
        if (c == 'f' && mIn.substr(mPos, 5) == "false") {
            mPos += 5;
            out.type = Type::Bool;
            out.boolVal = false;
            return true;
        }
        if (c == 'n' && mIn.substr(mPos, 4) == "null") {
            mPos += 4;
            out.type = Type::Null;
            return true;
        }
        if (c == '-' || std::isdigit(static_cast<unsigned char>(c))) {
            return parseNumber(out, err);
        }
        err = "unexpected token in JSON";
        return false;
    }

    std::string_view mIn;
    size_t mPos = 0;
};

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

bool parse(std::string_view input, Value &out, std::string *outErr) {
    out = Value{};
    std::string err;
    Parser p(input);
    const bool ok = p.parseRoot(out, err);
    if (!ok && outErr) *outErr = std::move(err);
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
