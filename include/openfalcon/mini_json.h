// SPDX-License-Identifier: MIT
#pragma once

#include <cstddef>
#include <cstdint>
#include <map>
#include <string>
#include <string_view>
#include <vector>

namespace openfalcon::mini_json {

enum class Type : uint8_t {
    Null = 0,
    Bool = 1,
    Number = 2,
    String = 3,
    Array = 4,
    Object = 5,
};

struct Value {
    Type type = Type::Null;
    bool boolVal = false;
    double numVal = 0.0;
    std::string strVal;
    std::vector<Value> arrVal;
    std::map<std::string, Value> objVal;

    bool isNull() const { return type == Type::Null; }
    bool isBool() const { return type == Type::Bool; }
    bool isNumber() const { return type == Type::Number; }
    bool isString() const { return type == Type::String; }
    bool isArray() const { return type == Type::Array; }
    bool isObject() const { return type == Type::Object; }

    const Value *find(std::string_view key) const;
    std::string getString(std::string_view key, std::string_view defVal = {}) const;
    bool getBool(std::string_view key, bool defVal = false) const;
    int64_t getInt(std::string_view key, int64_t defVal = 0) const;
    double getDouble(std::string_view key, double defVal = 0.0) const;
    bool hasKey(std::string_view key) const;
};

// RFC 8259 parser backed by yyjson (max depth 64, full \uXXXX + UTF-16 surrogate pair decoding).
// Zero QuickJS / JQuick dependencies so it is safe inside libof_stock_sidecar.so.
bool parse(std::string_view input, Value &out, std::string *outErr = nullptr, bool allowComments = false);

// Tolerates leading/trailing non-JSON bytes emitted by stock ubus / IPC frames.
std::string_view extractFirstJsonObjectSlice(std::string_view input);

// Escapes a UTF-8 string for safe embedding inside double-quoted JSON.
std::string escapeString(std::string_view s);

} // namespace openfalcon::mini_json
