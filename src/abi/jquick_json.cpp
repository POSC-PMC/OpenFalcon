// SPDX-License-Identifier: MIT
#include "jquick/jquick_json.h"

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <utility>

namespace JQuick {

struct NullStruct {
    bool operator==(NullStruct) const { return true; }
    bool operator<(NullStruct) const { return false; }
};

namespace {

static const int kMaxJsonDepth = 200;

static void dumpValue(NullStruct, std::string &out) {
    out += "null";
}

static void dumpValue(double value, std::string &out) {
    if (std::isfinite(value)) {
        char buf[32];
        std::snprintf(buf, sizeof(buf), "%.17g", value);
        out += buf;
    } else {
        out += "null";
    }
}

static void dumpValue(int value, std::string &out) {
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%d", value);
    out += buf;
}

static void dumpValue(bool value, std::string &out) {
    out += value ? "true" : "false";
}

static void dumpValue(const std::string &value, std::string &out) {
    out += '"';
    for (size_t i = 0; i < value.length(); ++i) {
        const unsigned char ch = static_cast<unsigned char>(value[i]);
        if (ch == '\\') {
            out += "\\\\";
        } else if (ch == '"') {
            out += "\\\"";
        } else if (ch == '\b') {
            out += "\\b";
        } else if (ch == '\f') {
            out += "\\f";
        } else if (ch == '\n') {
            out += "\\n";
        } else if (ch == '\r') {
            out += "\\r";
        } else if (ch == '\t') {
            out += "\\t";
        } else if (ch <= 0x1f) {
            char buf[8];
            std::snprintf(buf, sizeof(buf), "\\u%04x", ch);
            out += buf;
        } else if (ch == 0xe2 && i + 2 < value.length() &&
                   static_cast<unsigned char>(value[i + 1]) == 0x80 &&
                   static_cast<unsigned char>(value[i + 2]) == 0xa8) {
            out += "\\u2028";
            i += 2;
        } else if (ch == 0xe2 && i + 2 < value.length() &&
                   static_cast<unsigned char>(value[i + 1]) == 0x80 &&
                   static_cast<unsigned char>(value[i + 2]) == 0xa9) {
            out += "\\u2029";
            i += 2;
        } else {
            out += static_cast<char>(ch);
        }
    }
    out += '"';
}

static void dumpValue(const Json::array &values, std::string &out) {
    bool first = true;
    out += "[";
    for (const auto &value : values) {
        if (!first) out += ", ";
        value.dump(out);
        first = false;
    }
    out += "]";
}

static void dumpValue(const Json::object &values, std::string &out) {
    bool first = true;
    out += "{";
    for (const auto &kv : values) {
        if (!first) out += ", ";
        dumpValue(kv.first, out);
        out += ": ";
        kv.second.dump(out);
        first = false;
    }
    out += "}";
}

} // namespace

template <Json::Type tag, typename T>
class Value : public JsonValue {
protected:
    explicit Value(const T &value) : m_value(value) {}
    explicit Value(T &&value) : m_value(std::move(value)) {}

    Json::Type type() const override { return tag; }
    bool equals(const JsonValue *other) const override {
        return m_value == static_cast<const Value<tag, T> *>(other)->m_value;
    }
    bool less(const JsonValue *other) const override {
        return m_value < static_cast<const Value<tag, T> *>(other)->m_value;
    }

    const T m_value;
    void dump(std::string &out) const override { dumpValue(m_value, out); }
};

class JsonDouble final : public Value<Json::NUMBER, double> {
    double number_value() const override { return m_value; }
    int int_value() const override { return static_cast<int>(m_value); }
    bool equals(const JsonValue *other) const override { return m_value == other->number_value(); }
    bool less(const JsonValue *other) const override { return m_value < other->number_value(); }
public:
    explicit JsonDouble(double value) : Value(value) {}
};

class JsonInt final : public Value<Json::NUMBER, int> {
    double number_value() const override { return m_value; }
    int int_value() const override { return m_value; }
    bool equals(const JsonValue *other) const override { return m_value == other->number_value(); }
    bool less(const JsonValue *other) const override { return m_value < other->number_value(); }
public:
    explicit JsonInt(int value) : Value(value) {}
};

class JsonBoolean final : public Value<Json::BOOL, bool> {
    bool bool_value() const override { return m_value; }
public:
    explicit JsonBoolean(bool value) : Value(value) {}
};

class JsonString final : public Value<Json::STRING, std::string> {
    const std::string &string_value() const override { return m_value; }
public:
    explicit JsonString(const std::string &value) : Value(value) {}
    explicit JsonString(std::string &&value) : Value(std::move(value)) {}
};

class JsonArray final : public Value<Json::ARRAY, Json::array> {
    const Json::array &array_items() const override { return m_value; }
    const Json &operator[](size_t i) const override;
public:
    explicit JsonArray(const Json::array &value) : Value(value) {}
    explicit JsonArray(Json::array &&value) : Value(std::move(value)) {}
};

class JsonObject final : public Value<Json::OBJECT, Json::object> {
    const Json::object &object_items() const override { return m_value; }
    const Json &operator[](const std::string &key) const override;
public:
    explicit JsonObject(const Json::object &value) : Value(value) {}
    explicit JsonObject(Json::object &&value) : Value(std::move(value)) {}
};

class JsonNull final : public Value<Json::NUL, NullStruct> {
public:
    JsonNull() : Value({}) {}
};

struct Statics {
    const sp<JsonValue> null = sp<JsonValue>(new JsonNull());
    const sp<JsonValue> t = sp<JsonValue>(new JsonBoolean(true));
    const sp<JsonValue> f = sp<JsonValue>(new JsonBoolean(false));
    const std::string empty_string;
    const std::vector<Json> empty_vector;
    const std::map<std::string, Json> empty_map;
    Statics() = default;
};

static const Statics &statics() {
    static const Statics *s = new Statics();
    return *s;
}

static const Json &static_null() {
    static const Json *json_null = new Json();
    return *json_null;
}

JsonValue::~JsonValue() = default;
double JsonValue::number_value() const { return 0.0; }
int JsonValue::int_value() const { return 0; }
bool JsonValue::bool_value() const { return false; }
const std::string &JsonValue::string_value() const { return statics().empty_string; }
const Json::array &JsonValue::array_items() const { return statics().empty_vector; }
const Json::object &JsonValue::object_items() const { return statics().empty_map; }
const Json &JsonValue::operator[](size_t) const { return static_null(); }
const Json &JsonValue::operator[](const std::string &) const { return static_null(); }

const Json &JsonObject::operator[](const std::string &key) const {
    auto iter = m_value.find(key);
    return (iter == m_value.end()) ? static_null() : iter->second;
}

const Json &JsonArray::operator[](size_t i) const {
    if (i >= m_value.size()) return static_null();
    return m_value[i];
}

Json::Json() noexcept : m_ptr(statics().null) {}
Json::Json(std::nullptr_t) noexcept : m_ptr(statics().null) {}
Json::Json(double value) : m_ptr(new JsonDouble(value)) {}
Json::Json(int value) : m_ptr(new JsonInt(value)) {}
Json::Json(bool value) : m_ptr(value ? statics().t : statics().f) {}
Json::Json(const std::string &value) : m_ptr(new JsonString(value)) {}
Json::Json(std::string &&value) : m_ptr(new JsonString(std::move(value))) {}
Json::Json(const char *value) : m_ptr(new JsonString(value ? value : "")) {}
Json::Json(const Json::array &values) : m_ptr(new JsonArray(values)) {}
Json::Json(Json::array &&values) : m_ptr(new JsonArray(std::move(values))) {}
Json::Json(const Json::object &values) : m_ptr(new JsonObject(values)) {}
Json::Json(Json::object &&values) : m_ptr(new JsonObject(std::move(values))) {}
Json::~Json() = default;

Json::Type Json::type() const { return m_ptr.get() ? m_ptr->type() : Json::NUL; }
double Json::number_value() const { return m_ptr.get() ? m_ptr->number_value() : 0.0; }
int Json::int_value() const { return m_ptr.get() ? m_ptr->int_value() : 0; }
bool Json::bool_value() const { return m_ptr.get() ? m_ptr->bool_value() : false; }
const std::string &Json::string_value() const { return m_ptr.get() ? m_ptr->string_value() : statics().empty_string; }
const Json::array &Json::array_items() const { return m_ptr.get() ? m_ptr->array_items() : statics().empty_vector; }
const Json::object &Json::object_items() const { return m_ptr.get() ? m_ptr->object_items() : statics().empty_map; }
const Json &Json::operator[](size_t i) const { return m_ptr.get() ? (*m_ptr)[i] : static_null(); }
const Json &Json::operator[](const std::string &key) const { return m_ptr.get() ? (*m_ptr)[key] : static_null(); }
void Json::dump(std::string &out) const {
    if (m_ptr.get()) {
        m_ptr->dump(out);
    } else {
        out += "null";
    }
}

bool Json::operator==(const Json &other) const {
    const JsonValue *lhs = m_ptr.get() ? m_ptr.get() : statics().null.get();
    const JsonValue *rhs = other.m_ptr.get() ? other.m_ptr.get() : statics().null.get();
    if (lhs == rhs) return true;
    if (lhs->type() != rhs->type()) return false;
    return lhs->equals(rhs);
}

bool Json::operator<(const Json &other) const {
    const JsonValue *lhs = m_ptr.get() ? m_ptr.get() : statics().null.get();
    const JsonValue *rhs = other.m_ptr.get() ? other.m_ptr.get() : statics().null.get();
    if (lhs == rhs) return false;
    if (lhs->type() != rhs->type()) return lhs->type() < rhs->type();
    return lhs->less(rhs);
}

namespace {

static inline std::string esc_char(char c) {
    char buf[12];
    if (static_cast<uint8_t>(c) >= 0x20 && static_cast<uint8_t>(c) <= 0x7f) {
        std::snprintf(buf, sizeof(buf), "'%c' (%d)", c, c);
    } else {
        std::snprintf(buf, sizeof(buf), "(%d)", c);
    }
    return std::string(buf);
}

static inline bool in_range(long x, long lower, long upper) {
    return (x >= lower && x <= upper);
}

struct JsonParser final {
    const std::string &str;
    size_t i;
    std::string &err;
    bool failed;
    const JsonParse strategy;

    Json fail(std::string &&msg) {
        return fail(std::move(msg), Json());
    }

    template <typename T>
    T fail(std::string &&msg, const T err_ret) {
        if (!failed) err = std::move(msg);
        failed = true;
        return err_ret;
    }

    void consume_whitespace() {
        while (i < str.size() && (str[i] == ' ' || str[i] == '\r' || str[i] == '\n' || str[i] == '\t')) {
            ++i;
        }
    }

    bool consume_comment() {
        bool comment_found = false;
        if (i < str.size() && str[i] == '/') {
            ++i;
            if (i == str.size()) {
                return fail("unexpected end of input after start of comment", false);
            }
            if (str[i] == '/') {
                ++i;
                while (i < str.size() && str[i] != '\n') ++i;
                comment_found = true;
            } else if (str[i] == '*') {
                ++i;
                if (i + 2 > str.size()) {
                    return fail("unexpected end of input inside multi-line comment", false);
                }
                while (!(str[i] == '*' && str[i + 1] == '/')) {
                    ++i;
                    if (i + 2 > str.size()) {
                        return fail("unexpected end of input inside multi-line comment", false);
                    }
                }
                i += 2;
                comment_found = true;
            } else {
                return fail("malformed comment", false);
            }
        }
        return comment_found;
    }

    void consume_garbage() {
        consume_whitespace();
        if (strategy == COMMENTS) {
            bool comment_found = false;
            do {
                comment_found = consume_comment();
                if (failed) return;
                consume_whitespace();
            } while (comment_found);
        }
    }

    char get_next_token() {
        consume_garbage();
        if (failed) return 0;
        if (i == str.size()) return fail("unexpected end of input", static_cast<char>(0));
        return str[i++];
    }

    void encode_utf8(long pt, std::string &out) {
        if (pt < 0) return;
        if (pt < 0x80) {
            out += static_cast<char>(pt);
        } else if (pt < 0x800) {
            out += static_cast<char>((pt >> 6) | 0xC0);
            out += static_cast<char>((pt & 0x3F) | 0x80);
        } else if (pt < 0x10000) {
            out += static_cast<char>((pt >> 12) | 0xE0);
            out += static_cast<char>(((pt >> 6) & 0x3F) | 0x80);
            out += static_cast<char>((pt & 0x3F) | 0x80);
        } else {
            out += static_cast<char>((pt >> 18) | 0xF0);
            out += static_cast<char>(((pt >> 12) & 0x3F) | 0x80);
            out += static_cast<char>(((pt >> 6) & 0x3F) | 0x80);
            out += static_cast<char>((pt & 0x3F) | 0x80);
        }
    }

    std::string parse_string() {
        std::string out;
        long last_escaped_codepoint = -1;
        for (;;) {
            if (i == str.size()) return fail("unexpected end of input in string", std::string());
            char ch = str[i++];
            if (ch == '"') {
                encode_utf8(last_escaped_codepoint, out);
                return out;
            }
            if (in_range(static_cast<unsigned char>(ch), 0, 0x1f)) {
                return fail("unescaped " + esc_char(ch) + " in string", std::string());
            }
            if (ch != '\\') {
                encode_utf8(last_escaped_codepoint, out);
                last_escaped_codepoint = -1;
                out += ch;
                continue;
            }
            if (i == str.size()) return fail("unexpected end of input in string", std::string());
            ch = str[i++];
            if (ch == 'u') {
                if (i + 4 > str.size()) {
                    return fail("bad \\u escape", std::string());
                }
                long codepoint = 0;
                for (int k = 0; k < 4; ++k) {
                    char hc = str[i + k];
                    codepoint <<= 4;
                    if (hc >= '0' && hc <= '9') codepoint |= (hc - '0');
                    else if (hc >= 'a' && hc <= 'f') codepoint |= (hc - 'a' + 10);
                    else if (hc >= 'A' && hc <= 'F') codepoint |= (hc - 'A' + 10);
                    else return fail("bad \\u escape", std::string());
                }
                i += 4;
                if (in_range(last_escaped_codepoint, 0xD800, 0xDBFF) &&
                    in_range(codepoint, 0xDC00, 0xDFFF)) {
                    encode_utf8((((last_escaped_codepoint - 0xD800) << 10) |
                                 (codepoint - 0xDC00)) + 0x10000, out);
                    last_escaped_codepoint = -1;
                } else {
                    encode_utf8(last_escaped_codepoint, out);
                    last_escaped_codepoint = codepoint;
                }
                continue;
            }
            encode_utf8(last_escaped_codepoint, out);
            last_escaped_codepoint = -1;
            if (ch == 'b') out += '\b';
            else if (ch == 'f') out += '\f';
            else if (ch == 'n') out += '\n';
            else if (ch == 'r') out += '\r';
            else if (ch == 't') out += '\t';
            else if (ch == '"' || ch == '\\' || ch == '/') out += ch;
            else return fail("invalid escape character " + esc_char(ch), std::string());
        }
    }

    Json parse_number() {
        size_t start_pos = i;
        if (str[i] == '-') ++i;
        if (i == str.size()) return fail("unexpected end of input in number");
        if (str[i] == '0') {
            ++i;
            if (i < str.size() && in_range(str[i], '0', '9')) {
                return fail("leading 0s not permitted in numbers");
            }
        } else if (in_range(str[i], '1', '9')) {
            ++i;
            while (i < str.size() && in_range(str[i], '0', '9')) ++i;
        } else {
            return fail("invalid " + esc_char(str[i]) + " in number");
        }

        if (i == str.size() || (str[i] != '.' && str[i] != 'e' && str[i] != 'E')) {
            if (i - start_pos <= static_cast<size_t>(std::numeric_limits<int>::digits10)) {
                return std::atoi(str.c_str() + start_pos);
            }
        }

        if (i < str.size() && str[i] == '.') {
            ++i;
            if (i == str.size() || !in_range(str[i], '0', '9')) {
                return fail("at least one digit required in fractional part");
            }
            while (i < str.size() && in_range(str[i], '0', '9')) ++i;
        }

        if (i < str.size() && (str[i] == 'e' || str[i] == 'E')) {
            ++i;
            if (i < str.size() && (str[i] == '+' || str[i] == '-')) ++i;
            if (i == str.size() || !in_range(str[i], '0', '9')) {
                return fail("at least one digit required in exponent");
            }
            while (i < str.size() && in_range(str[i], '0', '9')) ++i;
        }

        return std::strtod(str.c_str() + start_pos, nullptr);
    }

    Json expect(const std::string &expected, Json res) {
        if (i == 0) return fail("internal parser error");
        --i;
        if (str.compare(i, expected.length(), expected) == 0) {
            i += expected.length();
            return res;
        }
        return fail("parse error: expected " + expected + ", got " + str.substr(i, expected.length()));
    }

    Json parse_json(int depth) {
        if (depth > kMaxJsonDepth) return fail("exceeded maximum nesting depth");
        char ch = get_next_token();
        if (failed) return Json();

        if (ch == '-' || (ch >= '0' && ch <= '9')) {
            --i;
            return parse_number();
        }
        if (ch == 't') return expect("true", true);
        if (ch == 'f') return expect("false", false);
        if (ch == 'n') return expect("null", Json());
        if (ch == '"') return parse_string();

        if (ch == '{') {
            std::map<std::string, Json> data;
            ch = get_next_token();
            if (ch == '}') return data;
            for (;;) {
                if (ch != '"') return fail("expected '\"' in object, got " + esc_char(ch));
                std::string key = parse_string();
                if (failed) return Json();
                ch = get_next_token();
                if (ch != ':') return fail("expected ':' in object, got " + esc_char(ch));
                data[std::move(key)] = parse_json(depth + 1);
                if (failed) return Json();
                ch = get_next_token();
                if (ch == '}') break;
                if (ch != ',') return fail("expected ',' in object, got " + esc_char(ch));
                ch = get_next_token();
            }
            return data;
        }

        if (ch == '[') {
            std::vector<Json> data;
            ch = get_next_token();
            if (ch == ']') return data;
            for (;;) {
                --i;
                data.push_back(parse_json(depth + 1));
                if (failed) return Json();
                ch = get_next_token();
                if (ch == ']') break;
                if (ch != ',') return fail("expected ',' in list, got " + esc_char(ch));
                ch = get_next_token();
                (void)ch;
            }
            return data;
        }

        return fail("expected value, got " + esc_char(ch));
    }
};

} // namespace

std::vector<Json> Json::parse_multi(const std::string &in,
                                    std::string::size_type &parser_stop_pos,
                                    std::string &err,
                                    JsonParse strategy) {
    JsonParser parser{in, 0, err, false, strategy};
    parser_stop_pos = 0;
    std::vector<Json> json_vec;
    while (parser.i != in.size() && !parser.failed) {
        json_vec.push_back(parser.parse_json(0));
        if (parser.failed) break;
        parser.consume_garbage();
        if (parser.failed) break;
        parser_stop_pos = parser.i;
    }
    return json_vec;
}

Json Json::parse(const std::string &in, std::string &err, JsonParse strategy) {
    JsonParser parser{in, 0, err, false, strategy};
    Json result = parser.parse_json(0);
    if (parser.failed) return Json();
    parser.consume_garbage();
    if (parser.failed) return Json();
    if (parser.i != in.size()) {
        return parser.fail("unexpected trailing " + esc_char(in[parser.i]));
    }
    return result;
}

} // namespace JQuick
