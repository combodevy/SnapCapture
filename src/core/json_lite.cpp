#include "core/json_lite.h"

#include <cmath>
#include <cstdio>
#include <cwctype>

namespace snap {

JsonValue JsonValue::MakeNull() {
    return JsonValue{};
}

JsonValue JsonValue::MakeBool(bool v) {
    JsonValue j;
    j.type = Type::Bool;
    j.boolVal = v;
    return j;
}

JsonValue JsonValue::MakeNumber(double v) {
    JsonValue j;
    j.type = Type::Number;
    j.numVal = v;
    return j;
}

JsonValue JsonValue::MakeInt(int64_t v) {
    return MakeNumber(static_cast<double>(v));
}

JsonValue JsonValue::MakeUInt(uint64_t v) {
    return MakeNumber(static_cast<double>(v));
}

JsonValue JsonValue::MakeString(const std::wstring& s) {
    JsonValue j;
    j.type = Type::String;
    j.strVal = s;
    return j;
}

JsonValue JsonValue::MakeArray() {
    JsonValue j;
    j.type = Type::Array;
    return j;
}

JsonValue JsonValue::MakeObject() {
    JsonValue j;
    j.type = Type::Object;
    return j;
}

const JsonValue* JsonValue::Find(const std::wstring& key) const {
    if (type != Type::Object) return nullptr;
    for (const auto& kv : objectVal) {
        if (kv.first == key) return &kv.second;
    }
    return nullptr;
}

JsonValue* JsonValue::Find(const std::wstring& key) {
    if (type != Type::Object) return nullptr;
    for (auto& kv : objectVal) {
        if (kv.first == key) return &kv.second;
    }
    return nullptr;
}

void JsonValue::Set(const std::wstring& key, JsonValue val) {
    if (type != Type::Object) {
        type = Type::Object;
        objectVal.clear();
    }
    for (auto& kv : objectVal) {
        if (kv.first == key) {
            kv.second = std::move(val);
            return;
        }
    }
    objectVal.emplace_back(key, std::move(val));
}

bool JsonValue::AsBool(bool fallback) const {
    return type == Type::Bool ? boolVal : fallback;
}

int64_t JsonValue::AsInt(int64_t fallback) const {
    if (type != Type::Number) return fallback;
    return static_cast<int64_t>(std::llround(numVal));
}

uint64_t JsonValue::AsUInt(uint64_t fallback) const {
    if (type != Type::Number || numVal < 0.0) return fallback;
    return static_cast<uint64_t>(std::llround(numVal));
}

std::wstring JsonValue::AsString(const std::wstring& fallback) const {
    return type == Type::String ? strVal : fallback;
}

namespace {

class Parser {
public:
    explicit Parser(const std::wstring& s) : src_(s), pos_(0) {}

    bool Parse(JsonValue& out) {
        SkipWs();
        // Skip optional UTF-16 BOM
        if (pos_ < src_.size() && src_[pos_] == 0xFEFF) {
            ++pos_;
            SkipWs();
        }
        if (!ParseValue(out)) return false;
        SkipWs();
        return pos_ == src_.size();
    }

private:
    const std::wstring& src_;
    size_t pos_;

    void SkipWs() {
        while (pos_ < src_.size()) {
            wchar_t c = src_[pos_];
            if (c == L' ' || c == L'\t' || c == L'\r' || c == L'\n') {
                ++pos_;
            } else {
                break;
            }
        }
    }

    bool ParseValue(JsonValue& out) {
        SkipWs();
        if (pos_ >= src_.size()) return false;
        wchar_t c = src_[pos_];
        if (c == L'{') return ParseObject(out);
        if (c == L'[') return ParseArray(out);
        if (c == L'"') {
            std::wstring s;
            if (!ParseString(s)) return false;
            out = JsonValue::MakeString(s);
            return true;
        }
        if (c == L't') return ParseLiteral(L"true", JsonValue::MakeBool(true), out);
        if (c == L'f') return ParseLiteral(L"false", JsonValue::MakeBool(false), out);
        if (c == L'n') return ParseLiteral(L"null", JsonValue::MakeNull(), out);
        if (c == L'-' || (c >= L'0' && c <= L'9')) return ParseNumber(out);
        return false;
    }

    bool ParseLiteral(const wchar_t* lit, JsonValue val, JsonValue& out) {
        size_t i = 0;
        while (lit[i] != L'\0') {
            if (pos_ + i >= src_.size() || src_[pos_ + i] != lit[i]) return false;
            ++i;
        }
        pos_ += i;
        out = std::move(val);
        return true;
    }

    bool ParseHex4(uint32_t& outCode) {
        if (pos_ + 4 > src_.size()) return false;
        uint32_t v = 0;
        for (int i = 0; i < 4; ++i) {
            wchar_t c = src_[pos_++];
            v <<= 4;
            if (c >= L'0' && c <= L'9') v |= static_cast<uint32_t>(c - L'0');
            else if (c >= L'a' && c <= L'f') v |= static_cast<uint32_t>(c - L'a' + 10);
            else if (c >= L'A' && c <= L'F') v |= static_cast<uint32_t>(c - L'A' + 10);
            else return false;
        }
        outCode = v;
        return true;
    }

    bool ParseString(std::wstring& out) {
        if (pos_ >= src_.size() || src_[pos_] != L'"') return false;
        ++pos_;
        out.clear();
        while (pos_ < src_.size()) {
            wchar_t c = src_[pos_++];
            if (c == L'"') return true;
            if (c == L'\\') {
                if (pos_ >= src_.size()) return false;
                wchar_t esc = src_[pos_++];
                switch (esc) {
                    case L'"':  out.push_back(L'"'); break;
                    case L'\\': out.push_back(L'\\'); break;
                    case L'/':  out.push_back(L'/'); break;
                    case L'b':  out.push_back(L'\b'); break;
                    case L'f':  out.push_back(L'\f'); break;
                    case L'n':  out.push_back(L'\n'); break;
                    case L'r':  out.push_back(L'\r'); break;
                    case L't':  out.push_back(L'\t'); break;
                    case L'u': {
                        uint32_t code = 0;
                        if (!ParseHex4(code)) return false;
                        out.push_back(static_cast<wchar_t>(code));
                        break;
                    }
                    default:
                        return false;
                }
            } else {
                out.push_back(c);
            }
        }
        return false;
    }

    bool ParseNumber(JsonValue& out) {
        size_t start = pos_;
        if (pos_ < src_.size() && src_[pos_] == L'-') ++pos_;
        if (pos_ >= src_.size() || !std::iswdigit(src_[pos_])) return false;
        while (pos_ < src_.size() && std::iswdigit(src_[pos_])) ++pos_;
        if (pos_ < src_.size() && src_[pos_] == L'.') {
            ++pos_;
            if (pos_ >= src_.size() || !std::iswdigit(src_[pos_])) return false;
            while (pos_ < src_.size() && std::iswdigit(src_[pos_])) ++pos_;
        }
        if (pos_ < src_.size() && (src_[pos_] == L'e' || src_[pos_] == L'E')) {
            ++pos_;
            if (pos_ < src_.size() && (src_[pos_] == L'+' || src_[pos_] == L'-')) ++pos_;
            if (pos_ >= src_.size() || !std::iswdigit(src_[pos_])) return false;
            while (pos_ < src_.size() && std::iswdigit(src_[pos_])) ++pos_;
        }
        std::wstring token = src_.substr(start, pos_ - start);
        wchar_t* endPtr = nullptr;
        double val = std::wcstod(token.c_str(), &endPtr);
        if (endPtr != token.c_str() + token.size()) return false;
        out = JsonValue::MakeNumber(val);
        return true;
    }

    bool ParseArray(JsonValue& out) {
        if (pos_ >= src_.size() || src_[pos_] != L'[') return false;
        ++pos_;
        out = JsonValue::MakeArray();
        SkipWs();
        if (pos_ < src_.size() && src_[pos_] == L']') {
            ++pos_;
            return true;
        }
        while (pos_ < src_.size()) {
            JsonValue elem;
            if (!ParseValue(elem)) return false;
            out.arrayVal.push_back(std::move(elem));
            SkipWs();
            if (pos_ < src_.size() && src_[pos_] == L',') {
                ++pos_;
                continue;
            }
            if (pos_ < src_.size() && src_[pos_] == L']') {
                ++pos_;
                return true;
            }
            return false;
        }
        return false;
    }

    bool ParseObject(JsonValue& out) {
        if (pos_ >= src_.size() || src_[pos_] != L'{') return false;
        ++pos_;
        out = JsonValue::MakeObject();
        SkipWs();
        if (pos_ < src_.size() && src_[pos_] == L'}') {
            ++pos_;
            return true;
        }
        while (pos_ < src_.size()) {
            SkipWs();
            std::wstring key;
            if (!ParseString(key)) return false;
            SkipWs();
            if (pos_ >= src_.size() || src_[pos_] != L':') return false;
            ++pos_;
            JsonValue val;
            if (!ParseValue(val)) return false;
            out.Set(key, std::move(val));
            SkipWs();
            if (pos_ < src_.size() && src_[pos_] == L',') {
                ++pos_;
                continue;
            }
            if (pos_ < src_.size() && src_[pos_] == L'}') {
                ++pos_;
                return true;
            }
            return false;
        }
        return false;
    }
};

void SerializeRec(const JsonValue& v, int indentSpaces, int level, std::wstring& out) {
    auto appendIndent = [&](int lvl) {
        out.append(static_cast<size_t>(lvl * indentSpaces), L' ');
    };
    switch (v.type) {
        case JsonValue::Type::Null:
            out += L"null";
            break;
        case JsonValue::Type::Bool:
            out += v.boolVal ? L"true" : L"false";
            break;
        case JsonValue::Type::Number: {
            double d = v.numVal;
            double rounded = std::round(d);
            wchar_t buf[64];
            if (std::fabs(d - rounded) < 1e-9 && d >= -9007199254740992.0 && d <= 9007199254740992.0) {
                if (d >= 0.0) {
                    std::swprintf(buf, 64, L"%llu", static_cast<unsigned long long>(rounded));
                } else {
                    std::swprintf(buf, 64, L"%lld", static_cast<long long>(rounded));
                }
            } else {
                std::swprintf(buf, 64, L"%.15g", d);
            }
            out += buf;
            break;
        }
        case JsonValue::Type::String:
            out.push_back(L'"');
            out += EscapeJsonString(v.strVal);
            out.push_back(L'"');
            break;
        case JsonValue::Type::Array: {
            out.push_back(L'[');
            bool allSimple = true;
            for (const auto& item : v.arrayVal) {
                if (item.type == JsonValue::Type::Object || item.type == JsonValue::Type::Array) {
                    allSimple = false;
                    break;
                }
            }
            if (allSimple) {
                for (size_t i = 0; i < v.arrayVal.size(); ++i) {
                    if (i > 0) out += L", ";
                    SerializeRec(v.arrayVal[i], indentSpaces, level + 1, out);
                }
            } else {
                out.push_back(L'\n');
                for (size_t i = 0; i < v.arrayVal.size(); ++i) {
                    appendIndent(level + 1);
                    SerializeRec(v.arrayVal[i], indentSpaces, level + 1, out);
                    if (i + 1 < v.arrayVal.size()) out.push_back(L',');
                    out.push_back(L'\n');
                }
                appendIndent(level);
            }
            out.push_back(L']');
            break;
        }
        case JsonValue::Type::Object: {
            if (v.objectVal.empty()) {
                out += L"{}";
                break;
            }
            out += L"{\n";
            for (size_t i = 0; i < v.objectVal.size(); ++i) {
                appendIndent(level + 1);
                out.push_back(L'"');
                out += EscapeJsonString(v.objectVal[i].first);
                out += L"\": ";
                SerializeRec(v.objectVal[i].second, indentSpaces, level + 1, out);
                if (i + 1 < v.objectVal.size()) out.push_back(L',');
                out.push_back(L'\n');
            }
            appendIndent(level);
            out.push_back(L'}');
            break;
        }
    }
}

} // namespace

bool ParseJson(const std::wstring& input, JsonValue& outRoot) {
    Parser p(input);
    return p.Parse(outRoot);
}

std::wstring EscapeJsonString(const std::wstring& raw) {
    std::wstring out;
    out.reserve(raw.size() + 8);
    for (wchar_t c : raw) {
        switch (c) {
            case L'"':  out += L"\\\""; break;
            case L'\\': out += L"\\\\"; break;
            case L'\b': out += L"\\b"; break;
            case L'\f': out += L"\\f"; break;
            case L'\n': out += L"\\n"; break;
            case L'\r': out += L"\\r"; break;
            case L'\t': out += L"\\t"; break;
            default:
                if (static_cast<unsigned int>(c) < 0x20) {
                    wchar_t buf[8];
                    std::swprintf(buf, 8, L"\\u%04x", static_cast<unsigned int>(c));
                    out += buf;
                } else {
                    out.push_back(c);
                }
                break;
        }
    }
    return out;
}

std::wstring SerializeJson(const JsonValue& root, int indentSpaces) {
    std::wstring out;
    SerializeRec(root, indentSpaces, 0, out);
    out.push_back(L'\n');
    return out;
}

} // namespace snap
