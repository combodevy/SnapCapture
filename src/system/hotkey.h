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

#include <cstdint>
#include <string>

#include "core/config.h"

namespace snap {

constexpr uint8_t kModCtrl  = 1u << 0;
constexpr uint8_t kModShift = 1u << 1;
constexpr uint8_t kModAlt   = 1u << 2;

// Precompiled numeric hotkey representation for zero-allocation low-level hook matching.
struct CompiledHotkey {
    bool valid = false;
    bool isMouse = false;
    int mouseButton = 0; // 1 = x1, 2 = x2
    DWORD triggerVk = 0;
    uint8_t modMask = 0;
    bool suppress = true;
};

std::wstring VkToKeyName(DWORD vk);
DWORD KeyNameToVk(const std::wstring& name);
bool IsModifierVk(DWORD vk);
std::wstring FormatHotkeyConfig(const HotkeyConfig& config);
CompiledHotkey CompileHotkeyConfig(const HotkeyConfig& config);

class HotkeyManager {
public:
    static HotkeyManager& Instance();

    void UpdateFromConfig(const HotkeyConfig& config);
    void StartHooks();
    void StopHooks();
    bool AreHooksInstalled() const { return hKeyHook_ != nullptr && hMouseHook_ != nullptr; }

    void SetRecording(bool recording, HWND targetHwnd = nullptr);
    bool IsRecording() const { return isRecording_; }

private:
    static LRESULT CALLBACK KeyboardHookProc(int nCode, WPARAM wParam, LPARAM lParam);
    static LRESULT CALLBACK MouseHookProc(int nCode, WPARAM wParam, LPARAM lParam);
    static uint8_t QueryCurrentModifiers();

    HHOOK hKeyHook_ = nullptr;
    HHOOK hMouseHook_ = nullptr;
    CompiledHotkey compiled_{};
    bool isRecording_ = false;
    HWND recordTarget_ = nullptr;

    // Track suppressed down events so matching keyup/xbuttonup is cleanly swallowed even if modifiers release first
    DWORD suppressedVk_ = 0;
    int suppressedXBtn_ = 0;
};

} // namespace snap
