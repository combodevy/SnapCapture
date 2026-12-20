#pragma once

#include <cstdint>
#include <map>
#include <string>
#include <vector>

namespace snap {

// Lightweight, strict UTF-16 JSON value representation for zero-dependency config IO.
struct JsonValue {
    enum class Type { Null, Bool, Number, String, Array, Object };

    Type type = Type::Null;
    bool boolVal = false;
    double numVal = 0.0;
    std::wstring strVal;
    std::vector<JsonValue> arrayVal;
    std::vector<std::pair<std::wstring, JsonValue>> objectVal;

    static JsonValue MakeNull();
    static JsonValue MakeBool(bool v);
    static JsonValue MakeNumber(double v);
    static JsonValue MakeInt(int64_t v);
    static JsonValue MakeUInt(uint64_t v);
    static JsonValue MakeString(const std::wstring& s);
    static JsonValue MakeArray();
    static JsonValue MakeObject();

    const JsonValue* Find(const std::wstring& key) const;
    JsonValue* Find(const std::wstring& key);
    void Set(const std::wstring& key, JsonValue val);

    bool AsBool(bool fallback = false) const;
    int64_t AsInt(int64_t fallback = 0) const;
    uint64_t AsUInt(uint64_t fallback = 0) const;
    std::wstring AsString(const std::wstring& fallback = L"") const;
};

bool ParseJson(const std::wstring& input, JsonValue& outRoot);
std::wstring SerializeJson(const JsonValue& root, int indentSpaces = 2);
std::wstring EscapeJsonString(const std::wstring& raw);

} // namespace snap
