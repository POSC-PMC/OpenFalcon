// SPDX-License-Identifier: MIT
#include "jquick/jquick_json.h"

#include <yyjson.h>

#include <cmath>
#include <cstdint>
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

static bool consumeWsAndComments(const std::string &in, size_t &pos, bool allowComments, std::string &err) {
    const size_t n = in.size();
    while (pos < n) {
        const char ch = in[pos];
        if (ch == ' ' || ch == '\r' || ch == '\n' || ch == '\t') {
            ++pos;
            continue;
        }
        if (allowComments && ch == '/') {
            if (pos + 1 >= n) {
                err = "unexpected end of input after start of comment";
                return false;
            }
            if (in[pos + 1] == '/') {
                pos += 2;
                while (pos < n && in[pos] != '\n') ++pos;
                continue;
            }
            if (in[pos + 1] == '*') {
                pos += 2;
                bool closed = false;
                while (pos + 1 < n) {
                    if (in[pos] == '*' && in[pos + 1] == '/') {
                        pos += 2;
                        closed = true;
                        break;
                    }
                    ++pos;
                }
                if (!closed) {
                    err = "unexpected end of input inside multi-line comment";
                    return false;
                }
                continue;
            }
            err = "malformed comment";
            return false;
        }
        break;
    }
    return true;
}

static bool yyjsonValToJQuick(yyjson_val *v, int depth, Json &out, std::string &err) {
    if (depth > kMaxJsonDepth) {
        err = "exceeded maximum nesting depth";
        return false;
    }
    if (!v || yyjson_is_null(v)) {
        out = Json();
        return true;
    }
    if (yyjson_is_bool(v)) {
        out = Json(yyjson_get_bool(v));
        return true;
    }
    if (yyjson_is_sint(v)) {
        const int64_t val = yyjson_get_sint(v);
        if (val >= static_cast<int64_t>(std::numeric_limits<int>::min()) &&
            val <= static_cast<int64_t>(std::numeric_limits<int>::max())) {
            out = Json(static_cast<int>(val));
        } else {
            out = Json(static_cast<double>(val));
        }
        return true;
    }
    if (yyjson_is_uint(v)) {
        const uint64_t val = yyjson_get_uint(v);
        if (val <= static_cast<uint64_t>(std::numeric_limits<int>::max())) {
            out = Json(static_cast<int>(val));
        } else {
            out = Json(static_cast<double>(val));
        }
        return true;
    }
    if (yyjson_is_real(v)) {
        out = Json(yyjson_get_real(v));
        return true;
    }
    if (yyjson_is_str(v)) {
        const char *s = yyjson_get_str(v);
        const size_t len = yyjson_get_len(v);
        out = Json(std::string(s ? s : "", len));
        return true;
    }
    if (yyjson_is_arr(v)) {
        std::vector<Json> data;
        data.reserve(yyjson_arr_size(v));
        yyjson_arr_iter it = yyjson_arr_iter_with(v);
        yyjson_val *elem = nullptr;
        while ((elem = yyjson_arr_iter_next(&it)) != nullptr) {
            Json child;
            if (!yyjsonValToJQuick(elem, depth + 1, child, err)) return false;
            data.push_back(std::move(child));
        }
        out = Json(std::move(data));
        return true;
    }
    if (yyjson_is_obj(v)) {
        std::map<std::string, Json> data;
        yyjson_obj_iter it = yyjson_obj_iter_with(v);
        yyjson_val *k = nullptr;
        while ((k = yyjson_obj_iter_next(&it)) != nullptr) {
            yyjson_val *val = yyjson_obj_iter_get_val(k);
            Json child;
            if (!yyjsonValToJQuick(val, depth + 1, child, err)) return false;
            const char *ks = yyjson_get_str(k);
            const size_t kl = yyjson_get_len(k);
            data[std::string(ks ? ks : "", kl)] = std::move(child);
        }
        out = Json(std::move(data));
        return true;
    }
    err = "unexpected yyjson value type";
    return false;
}

} // namespace

std::vector<Json> Json::parse_multi(const std::string &in,
                                    std::string::size_type &parser_stop_pos,
                                    std::string &err,
                                    JsonParse strategy) {
    const bool allowComments = (strategy == JsonParse::COMMENTS);
    const yyjson_read_flag flg = static_cast<yyjson_read_flag>(
        (allowComments ? YYJSON_READ_ALLOW_COMMENTS : YYJSON_READ_NOFLAG) |
        YYJSON_READ_STOP_WHEN_DONE);

    parser_stop_pos = 0;
    std::vector<Json> json_vec;
    size_t pos = 0;
    const size_t n = in.size();
    while (pos < n) {
        if (!consumeWsAndComments(in, pos, allowComments, err)) break;
        if (pos >= n) {
            parser_stop_pos = pos;
            break;
        }
        yyjson_read_err yerr{};
        yyjson_doc *doc = yyjson_read_opts(
            const_cast<char *>(in.data() + pos), n - pos, flg, nullptr, &yerr);
        if (!doc) {
            err = (yerr.msg && yerr.msg[0]) ? yerr.msg : "JSON parse error";
            break;
        }
        Json parsed;
        std::string convErr;
        const size_t consumed = yyjson_doc_get_read_size(doc);
        const bool ok = yyjsonValToJQuick(yyjson_doc_get_root(doc), 0, parsed, convErr);
        yyjson_doc_free(doc);
        if (!ok || consumed == 0) {
            err = ok ? "JSON parse error" : std::move(convErr);
            break;
        }
        json_vec.push_back(std::move(parsed));
        pos += consumed;
        if (!consumeWsAndComments(in, pos, allowComments, err)) break;
        parser_stop_pos = pos;
    }
    return json_vec;
}

Json Json::parse(const std::string &in, std::string &err, JsonParse strategy) {
    if (in.empty()) {
        err = "unexpected end of input";
        return Json();
    }
    const bool allowComments = (strategy == JsonParse::COMMENTS);
    const yyjson_read_flag flg = allowComments ? YYJSON_READ_ALLOW_COMMENTS : YYJSON_READ_NOFLAG;
    yyjson_read_err yerr{};
    yyjson_doc *doc = yyjson_read_opts(const_cast<char *>(in.data()), in.size(), flg, nullptr, &yerr);
    if (!doc) {
        err = (yerr.msg && yerr.msg[0]) ? yerr.msg : "JSON parse error";
        return Json();
    }
    Json result;
    std::string convErr;
    const bool ok = yyjsonValToJQuick(yyjson_doc_get_root(doc), 0, result, convErr);
    yyjson_doc_free(doc);
    if (!ok) {
        err = std::move(convErr);
        return Json();
    }
    return result;
}

} // namespace JQuick
