#pragma once

#include <algorithm>
#include <cstdint>
#include <string>

namespace snap {

inline bool IsHighSurrogateChar(wchar_t c) {
    uint16_t u = static_cast<uint16_t>(c);
    return u >= 0xD800u && u <= 0xDBFFu;
}

inline bool IsLowSurrogateChar(wchar_t c) {
    uint16_t u = static_cast<uint16_t>(c);
    return u >= 0xDC00u && u <= 0xDFFFu;
}

inline int PrevCodePointStep(const std::wstring& text, int caret) {
    if (caret <= 0) return 0;
    if (caret >= 2 && caret <= static_cast<int>(text.size()) &&
        IsLowSurrogateChar(text[caret - 1]) && IsHighSurrogateChar(text[caret - 2])) {
        return 2;
    }
    return 1;
}

inline int NextCodePointStep(const std::wstring& text, int caret) {
    int len = static_cast<int>(text.size());
    if (caret >= len) return 0;
    if (caret + 1 < len &&
        IsHighSurrogateChar(text[caret]) && IsLowSurrogateChar(text[caret + 1])) {
        return 2;
    }
    return 1;
}

inline bool DeletePrevCodePoint(std::wstring& text, int& caret) {
    caret = std::max(0, std::min(caret, static_cast<int>(text.size())));
    int step = PrevCodePointStep(text, caret);
    if (step == 0) return false;
    text.erase(static_cast<size_t>(caret - step), static_cast<size_t>(step));
    caret -= step;
    return true;
}

inline bool DeleteNextCodePoint(std::wstring& text, int& caret) {
    caret = std::max(0, std::min(caret, static_cast<int>(text.size())));
    int step = NextCodePointStep(text, caret);
    if (step == 0) return false;
    text.erase(static_cast<size_t>(caret), static_cast<size_t>(step));
    return true;
}

inline bool MoveCaretLeft(const std::wstring& text, int& caret) {
    caret = std::max(0, std::min(caret, static_cast<int>(text.size())));
    int step = PrevCodePointStep(text, caret);
    if (step == 0) return false;
    caret -= step;
    return true;
}

inline bool MoveCaretRight(const std::wstring& text, int& caret) {
    caret = std::max(0, std::min(caret, static_cast<int>(text.size())));
    int step = NextCodePointStep(text, caret);
    if (step == 0) return false;
    caret += step;
    return true;
}

} // namespace snap
