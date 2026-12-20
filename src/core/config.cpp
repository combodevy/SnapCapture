#include "core/config.h"
#include "core/json_lite.h"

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
#include <shlobj.h>
#include <shlwapi.h>

#include <algorithm>
#include <cstdio>
#include <vector>

namespace snap {

AppConfig g_config;

namespace {

int ClampInt(int v, int lo, int hi) {
    return std::max(lo, std::min(hi, v));
}

bool ReadUtf8File(const std::wstring& path, std::wstring& outText) {
    HANDLE hFile = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
                               OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (hFile == INVALID_HANDLE_VALUE) return false;

    LARGE_INTEGER fileSize{};
    if (!GetFileSizeEx(hFile, &fileSize) || fileSize.QuadPart <= 0 || fileSize.QuadPart > 4 * 1024 * 1024) {
        CloseHandle(hFile);
        return false;
    }

    std::string raw(static_cast<size_t>(fileSize.QuadPart), '\0');
    DWORD bytesRead = 0;
    BOOL ok = ReadFile(hFile, &raw[0], static_cast<DWORD>(raw.size()), &bytesRead, nullptr);
    CloseHandle(hFile);
    if (!ok || bytesRead == 0) return false;
    raw.resize(bytesRead);

    // Strip UTF-8 BOM if present
    size_t offset = 0;
    if (raw.size() >= 3 &&
        static_cast<unsigned char>(raw[0]) == 0xEF &&
        static_cast<unsigned char>(raw[1]) == 0xBB &&
        static_cast<unsigned char>(raw[2]) == 0xBF) {
        offset = 3;
    }

    int needed = MultiByteToWideChar(CP_UTF8, 0, raw.data() + offset,
                                     static_cast<int>(raw.size() - offset), nullptr, 0);
    if (needed <= 0) return false;
    outText.resize(static_cast<size_t>(needed));
    MultiByteToWideChar(CP_UTF8, 0, raw.data() + offset,
                        static_cast<int>(raw.size() - offset), &outText[0], needed);
    return true;
}

bool WriteUtf8FileAtomic(const std::wstring& path, const std::wstring& text) {
    int needed = WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()),
                                     nullptr, 0, nullptr, nullptr);
    if (needed <= 0) return false;
    std::string utf8(static_cast<size_t>(needed), '\0');
    WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()),
                        &utf8[0], needed, nullptr, nullptr);

    std::wstring tmpPath = path + L".tmp";
    HANDLE hFile = CreateFileW(tmpPath.c_str(), GENERIC_WRITE, 0, nullptr,
                               CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (hFile == INVALID_HANDLE_VALUE) {
        // Fallback: write directly
        hFile = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr,
                            CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (hFile == INVALID_HANDLE_VALUE) return false;
        DWORD written = 0;
        BOOL ok = WriteFile(hFile, utf8.data(), static_cast<DWORD>(utf8.size()), &written, nullptr);
        CloseHandle(hFile);
        return ok && written == utf8.size();
    }

    DWORD written = 0;
    BOOL ok = WriteFile(hFile, utf8.data(), static_cast<DWORD>(utf8.size()), &written, nullptr);
    CloseHandle(hFile);
    if (!ok || written != utf8.size()) {
        DeleteFileW(tmpPath.c_str());
        return false;
    }

    if (!MoveFileExW(tmpPath.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        DeleteFileW(tmpPath.c_str());
        return false;
    }
    return true;
}

std::wstring GetLegacyExeConfigPath() {
    wchar_t exePath[MAX_PATH] = {};
    GetModuleFileNameW(nullptr, exePath, MAX_PATH);
    PathRemoveFileSpecW(exePath);
    return std::wstring(exePath) + L"\\config.json";
}

bool FileExists(const std::wstring& path) {
    DWORD attr = GetFileAttributesW(path.c_str());
    return attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY) == 0;
}

} // namespace

std::wstring GetDefaultConfigPath() {
    // Optional portable override if portable.flag is explicitly placed beside the executable
    wchar_t exePath[MAX_PATH] = {};
    GetModuleFileNameW(nullptr, exePath, MAX_PATH);
    PathRemoveFileSpecW(exePath);
    std::wstring portableFlag = std::wstring(exePath) + L"\\portable.flag";
    if (FileExists(portableFlag)) {
        return std::wstring(exePath) + L"\\config.json";
    }

    // Standard Windows user config directory: %APPDATA%\SnapCapture\config.json
    wchar_t appData[MAX_PATH] = {};
    if (SUCCEEDED(SHGetFolderPathW(nullptr, CSIDL_APPDATA, nullptr, SHGFP_TYPE_CURRENT, appData)) && appData[0]) {
        std::wstring dir = std::wstring(appData) + L"\\SnapCapture";
        SHCreateDirectoryExW(nullptr, dir.c_str(), nullptr);
        return dir + L"\\config.json";
    }
    return std::wstring(exePath) + L"\\config.json";
}

bool ParseConfigJson(const std::wstring& jsonText, AppConfig& outCfg) {
    JsonValue root;
    if (!ParseJson(jsonText, root) || root.type != JsonValue::Type::Object) {
        return false;
    }

    AppConfig cfg = outCfg;

    if (const JsonValue* hk = root.Find(L"hotkey")) {
        if (hk->type == JsonValue::Type::Object) {
            if (const JsonValue* v = hk->Find(L"type")) {
                std::wstring t = v->AsString(cfg.hotkey.type);
                if (t == L"keyboard" || t == L"mouse") cfg.hotkey.type = t;
            }
            if (const JsonValue* v = hk->Find(L"mouse_button")) {
                cfg.hotkey.mouse_button = v->AsString(cfg.hotkey.mouse_button);
            }
            if (const JsonValue* v = hk->Find(L"suppress")) {
                cfg.hotkey.suppress = v->AsBool(cfg.hotkey.suppress);
            }
            if (const JsonValue* v = hk->Find(L"keys")) {
                if (v->type == JsonValue::Type::Array) {
                    cfg.hotkey.keys.clear();
                    for (const auto& k : v->arrayVal) {
                        std::wstring s = k.AsString();
                        if (!s.empty()) cfg.hotkey.keys.push_back(s);
                    }
                }
            }
        }
    }

    if (const JsonValue* v = root.Find(L"auto_start")) cfg.auto_start = v->AsBool(cfg.auto_start);
    if (const JsonValue* v = root.Find(L"save_to_clipboard")) cfg.save_to_clipboard = v->AsBool(cfg.save_to_clipboard);
    if (const JsonValue* v = root.Find(L"save_directory")) cfg.save_directory = v->AsString(cfg.save_directory);
    if (const JsonValue* v = root.Find(L"notification")) cfg.notification = v->AsBool(cfg.notification);
    if (const JsonValue* v = root.Find(L"capture_mode")) {
        std::wstring m = v->AsString(cfg.capture_mode);
        if (m == L"region" || m == L"window") cfg.capture_mode = m;
    }

    if (const JsonValue* v = root.Find(L"round_radius")) {
        cfg.round_radius = ClampInt(static_cast<int>(v->AsInt(cfg.round_radius)), kRoundRadiusMin, kRoundRadiusMax);
    }
    if (const JsonValue* v = root.Find(L"mosaic_block")) {
        cfg.mosaic_block = ClampInt(static_cast<int>(v->AsInt(cfg.mosaic_block)), kMosaicBlockMin, kMosaicBlockMax);
    }
    if (const JsonValue* v = root.Find(L"mosaic_brush")) {
        cfg.mosaic_brush = ClampInt(static_cast<int>(v->AsInt(cfg.mosaic_brush)), kMosaicBrushMin, kMosaicBrushMax);
    }
    if (const JsonValue* v = root.Find(L"mosaic_style")) {
        cfg.mosaic_style = v->AsInt(cfg.mosaic_style) ? 1 : 0;
    }

    for (int i = 0; i < 4; ++i) {
        std::wstring key = L"custom_color_" + std::to_wstring(i + 1);
        if (const JsonValue* v = root.Find(key)) {
            cfg.custom_colors[i] = static_cast<uint32_t>(v->AsUInt(cfg.custom_colors[i]));
        }
    }
    for (int i = 0; i < 16; ++i) {
        std::wstring key = L"dialog_color_" + std::to_wstring(i + 1);
        if (const JsonValue* v = root.Find(key)) {
            cfg.dialog_colors[i] = static_cast<uint32_t>(v->AsUInt(cfg.dialog_colors[i]));
        }
    }

    outCfg = std::move(cfg);
    return true;
}

std::wstring SerializeConfigJson(const AppConfig& cfg) {
    JsonValue hk = JsonValue::MakeObject();
    hk.Set(L"type", JsonValue::MakeString(cfg.hotkey.type));
    JsonValue keys = JsonValue::MakeArray();
    for (const auto& k : cfg.hotkey.keys) {
        keys.arrayVal.push_back(JsonValue::MakeString(k));
    }
    hk.Set(L"keys", std::move(keys));
    hk.Set(L"mouse_button", JsonValue::MakeString(cfg.hotkey.mouse_button));
    hk.Set(L"suppress", JsonValue::MakeBool(cfg.hotkey.suppress));

    JsonValue root = JsonValue::MakeObject();
    root.Set(L"hotkey", std::move(hk));
    root.Set(L"auto_start", JsonValue::MakeBool(cfg.auto_start));
    root.Set(L"save_to_clipboard", JsonValue::MakeBool(cfg.save_to_clipboard));
    root.Set(L"save_directory", JsonValue::MakeString(cfg.save_directory));
    root.Set(L"notification", JsonValue::MakeBool(cfg.notification));

    for (int i = 0; i < 4; ++i) {
        root.Set(L"custom_color_" + std::to_wstring(i + 1), JsonValue::MakeUInt(cfg.custom_colors[i]));
    }
    for (int i = 0; i < 16; ++i) {
        root.Set(L"dialog_color_" + std::to_wstring(i + 1), JsonValue::MakeUInt(cfg.dialog_colors[i]));
    }

    root.Set(L"round_radius", JsonValue::MakeInt(cfg.round_radius));
    root.Set(L"mosaic_block", JsonValue::MakeInt(cfg.mosaic_block));
    root.Set(L"mosaic_brush", JsonValue::MakeInt(cfg.mosaic_brush));
    root.Set(L"mosaic_style", JsonValue::MakeInt(cfg.mosaic_style));
    root.Set(L"capture_mode", JsonValue::MakeString(cfg.capture_mode));
    return SerializeJson(root, 2);
}

bool LoadConfig(const std::wstring& path) {
    std::wstring resolved = path.empty() ? GetDefaultConfigPath() : path;
    std::wstring text;
    if (!ReadUtf8File(resolved, text)) {
        // One-time seamless migration from legacy <exeDir>\config.json into %APPDATA%\SnapCapture\config.json
        if (path.empty()) {
            std::wstring legacy = GetLegacyExeConfigPath();
            if (legacy != resolved && ReadUtf8File(legacy, text) && ParseConfigJson(text, g_config)) {
                SaveConfig(resolved);
                return true;
            }
        }
        SaveConfig(resolved);
        return false;
    }
    if (!ParseConfigJson(text, g_config)) {
        return false;
    }
    return true;
}

bool SaveConfig(const std::wstring& path) {
    std::wstring resolved = path.empty() ? GetDefaultConfigPath() : path;
    // Ensure parent directory exists before writing
    size_t slash = resolved.find_last_of(L"\\/");
    if (slash != std::wstring::npos && slash > 0) {
        std::wstring parent = resolved.substr(0, slash);
        SHCreateDirectoryExW(nullptr, parent.c_str(), nullptr);
    }
    std::wstring text = SerializeConfigJson(g_config);
    return WriteUtf8FileAtomic(resolved, text);
}

void ApplyAutostart() {
    HKEY hKey = nullptr;
    constexpr LPCWSTR kRegPath = L"Software\\Microsoft\\Windows\\CurrentVersion\\Run";
    if (RegOpenKeyExW(HKEY_CURRENT_USER, kRegPath, 0, KEY_SET_VALUE, &hKey) == ERROR_SUCCESS) {
        if (g_config.auto_start) {
            wchar_t exePath[MAX_PATH] = {};
            GetModuleFileNameW(nullptr, exePath, MAX_PATH);
            std::wstring val = L"\"" + std::wstring(exePath) + L"\"";
            RegSetValueExW(hKey, L"CaptureTool", 0, REG_SZ,
                           reinterpret_cast<const BYTE*>(val.c_str()),
                           static_cast<DWORD>((val.length() + 1) * sizeof(wchar_t)));
        } else {
            RegDeleteValueW(hKey, L"CaptureTool");
        }
        RegCloseKey(hKey);
    }
}

} // namespace snap
