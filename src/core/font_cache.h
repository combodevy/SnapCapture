#pragma once

#ifndef UNICODE
#define UNICODE
#endif
#ifndef _UNICODE
#define _UNICODE
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <windows.h>
#include <gdiplus.h>

#include <cmath>
#include <memory>
#include <string>
#include <unordered_map>

namespace snap {

class FontCache {
public:
    static FontCache& Instance() {
        static FontCache inst;
        return inst;
    }

    // Pixel-unit font constructor so UI/annotation sizing is deterministic across DPI settings.
    Gdiplus::Font* Get(const wchar_t* family, Gdiplus::REAL size,
                       Gdiplus::FontStyle style = Gdiplus::FontStyleRegular,
                       Gdiplus::Unit unit = Gdiplus::UnitPoint) {
        if (!family || !family[0]) family = L"Microsoft YaHei";
        std::wstring key = std::wstring(family) + L"|" +
                           std::to_wstring(static_cast<int>(std::lround(size * 100.0f))) + L"|" +
                           std::to_wstring(static_cast<int>(style)) + L"|" +
                           std::to_wstring(static_cast<int>(unit));
        auto it = cache_.find(key);
        if (it != cache_.end()) {
            return it->second.get();
        }

        auto tryCreate = [&](const wchar_t* name) -> std::unique_ptr<Gdiplus::Font> {
            std::unique_ptr<Gdiplus::Font> f(new Gdiplus::Font(name, size, style, unit));
            if (f && f->GetLastStatus() == Gdiplus::Ok) return f;
            return nullptr;
        };

        std::unique_ptr<Gdiplus::Font> font = tryCreate(family);
        if (!font) font = tryCreate(L"Microsoft YaHei");
        if (!font) font = tryCreate(L"Segoe UI");
        if (!font) font = tryCreate(L"Arial");
        if (!font) {
            font.reset(new Gdiplus::Font(Gdiplus::FontFamily::GenericSansSerif(), size, style, unit));
        }

        Gdiplus::Font* raw = font.get();
        cache_.emplace(std::move(key), std::move(font));
        return raw;
    }

    // MUST be called before GdiplusShutdown().
    void Clear() {
        cache_.clear();
    }

private:
    std::unordered_map<std::wstring, std::unique_ptr<Gdiplus::Font>> cache_;
};

} // namespace snap
