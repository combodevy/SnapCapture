#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace snap {

constexpr int kMosaicBrushMin = 6;
constexpr int kMosaicBrushMax = 150;
constexpr int kMosaicBlockMin = 4;
constexpr int kMosaicBlockMax = 40;
constexpr int kRoundRadiusMin = 0;
constexpr int kRoundRadiusMax = 30;

struct HotkeyConfig {
    std::wstring type = L"keyboard"; // "keyboard" or "mouse"
    std::vector<std::wstring> keys = { L"ctrl", L"shift", L"a" };
    std::wstring mouse_button = L""; // "x1" or "x2"
    bool suppress = true;
};

struct AppConfig {
    HotkeyConfig hotkey;
    bool auto_start = false;
    bool save_to_clipboard = true;
    std::wstring save_directory = L"";
    bool notification = true;
    std::wstring capture_mode = L"region"; // "region" or "window"

    uint32_t custom_colors[4] = {
        0xFFE74C3Cu, // Red
        0xFF3498DBu, // Blue
        0xFF2ECC71u, // Green
        0xFF9B59B6u  // Purple
    };

    uint32_t dialog_colors[16] = {
        0x00FFFFFFu, 0x00F0F0F0u, 0x00DCDCDCu, 0x00C8C8C8u,
        0x00B4B4B4u, 0x00969696u, 0x00787878u, 0x00646464u,
        0x00505050u, 0x003C3C3Cu, 0x00282828u, 0x00141414u,
        0x00000000u, 0x003C4CE7u, 0x00DB9834u, 0x0071CC2Eu
    };

    int round_radius = 0;
    int mosaic_block = 12;
    int mosaic_brush = 24;
    int mosaic_style = 0; // 0 = pixelate, 1 = blur

    bool IsWindowMode() const { return capture_mode == L"window"; }
};

extern AppConfig g_config;

std::wstring GetDefaultConfigPath();
bool ParseConfigJson(const std::wstring& jsonText, AppConfig& outCfg);
std::wstring SerializeConfigJson(const AppConfig& cfg);

bool LoadConfig(const std::wstring& path = L"");
bool SaveConfig(const std::wstring& path = L"");
void ApplyAutostart();

} // namespace snap
