#include "system/hotkey.h"
#include "app.h"

#include <cwctype>

namespace snap {

std::wstring VkToKeyName(DWORD vk) {
    if (vk >= 'A' && vk <= 'Z') {
        return std::wstring(1, static_cast<wchar_t>(std::towlower(static_cast<wint_t>(vk))));
    }
    if (vk >= '0' && vk <= '9') {
        return std::wstring(1, static_cast<wchar_t>(vk));
    }
    if (vk >= VK_F1 && vk <= VK_F24) {
        return L"f" + std::to_wstring(vk - VK_F1 + 1);
    }
    switch (vk) {
        case VK_SNAPSHOT: return L"print_screen";
        case VK_ESCAPE:   return L"esc";
        case VK_SPACE:    return L"space";
        case VK_RETURN:   return L"enter";
        case VK_TAB:      return L"tab";
        case VK_BACK:     return L"backspace";
        case VK_DELETE:   return L"delete";
        case VK_HOME:     return L"home";
        case VK_END:      return L"end";
        case VK_PRIOR:    return L"page_up";
        case VK_NEXT:     return L"page_down";
        case VK_UP:       return L"up";
        case VK_DOWN:     return L"down";
        case VK_LEFT:     return L"left";
        case VK_RIGHT:    return L"right";
        case VK_INSERT:   return L"insert";
        case VK_CAPITAL:  return L"caps_lock";
        case VK_NUMLOCK:  return L"num_lock";
        case VK_SCROLL:   return L"scroll_lock";
        case VK_PAUSE:    return L"pause";
        case VK_OEM_3:    return L"`";
        default:          return L"";
    }
}

DWORD KeyNameToVk(const std::wstring& raw) {
    if (raw.empty()) return 0;
    std::wstring name = raw;
    for (wchar_t& c : name) c = static_cast<wchar_t>(std::towlower(static_cast<wint_t>(c)));

    if (name.size() == 1) {
        wchar_t c = name[0];
        if (c >= L'a' && c <= L'z') return static_cast<DWORD>('A' + (c - L'a'));
        if (c >= L'0' && c <= L'9') return static_cast<DWORD>(c);
        if (c == L'`') return VK_OEM_3;
    }
    if (name.size() >= 2 && name[0] == L'f') {
        int num = static_cast<int>(wcstol(name.c_str() + 1, nullptr, 10));
        if (num >= 1 && num <= 24) return static_cast<DWORD>(VK_F1 + num - 1);
    }

    if (name == L"print_screen") return VK_SNAPSHOT;
    if (name == L"esc")          return VK_ESCAPE;
    if (name == L"space")        return VK_SPACE;
    if (name == L"enter")        return VK_RETURN;
    if (name == L"tab")          return VK_TAB;
    if (name == L"backspace")    return VK_BACK;
    if (name == L"delete")       return VK_DELETE;
    if (name == L"home")         return VK_HOME;
    if (name == L"end")          return VK_END;
    if (name == L"page_up")      return VK_PRIOR;
    if (name == L"page_down")    return VK_NEXT;
    if (name == L"up")           return VK_UP;
    if (name == L"down")         return VK_DOWN;
    if (name == L"left")         return VK_LEFT;
    if (name == L"right")        return VK_RIGHT;
    if (name == L"insert")       return VK_INSERT;
    if (name == L"caps_lock")    return VK_CAPITAL;
    if (name == L"num_lock")     return VK_NUMLOCK;
    if (name == L"scroll_lock")  return VK_SCROLL;
    if (name == L"pause")        return VK_PAUSE;
    return 0;
}

bool IsModifierVk(DWORD vk) {
    return vk == VK_CONTROL || vk == VK_LCONTROL || vk == VK_RCONTROL ||
           vk == VK_SHIFT || vk == VK_LSHIFT || vk == VK_RSHIFT ||
           vk == VK_MENU || vk == VK_LMENU || vk == VK_RMENU;
}

std::wstring FormatHotkeyConfig(const HotkeyConfig& config) {
    std::wstring s;
    if (config.type == L"mouse") {
        for (const auto& k : config.keys) {
            if (k == L"ctrl") s += L"Ctrl + ";
            else if (k == L"shift") s += L"Shift + ";
            else if (k == L"alt") s += L"Alt + ";
        }
        if (config.mouse_button == L"x1") s += L"Mouse4";
        else if (config.mouse_button == L"x2") s += L"Mouse5";
    } else {
        for (size_t i = 0; i < config.keys.size(); ++i) {
            const std::wstring& k = config.keys[i];
            if (k == L"ctrl") s += L"Ctrl";
            else if (k == L"shift") s += L"Shift";
            else if (k == L"alt") s += L"Alt";
            else if (k.size() == 1) s.push_back(static_cast<wchar_t>(std::towupper(static_cast<wint_t>(k[0]))));
            else if (k == L"print_screen") s += L"PrintScreen";
            else if (!k.empty()) {
                std::wstring cap = k;
                cap[0] = static_cast<wchar_t>(std::towupper(static_cast<wint_t>(cap[0])));
                s += cap;
            }
            if (i + 1 < config.keys.size()) s += L" + ";
        }
    }
    return s.empty() ? L"无" : s;
}

CompiledHotkey CompileHotkeyConfig(const HotkeyConfig& config) {
    CompiledHotkey out{};
    out.suppress = config.suppress;
    for (const auto& k : config.keys) {
        if (k == L"ctrl") out.modMask |= kModCtrl;
        else if (k == L"shift") out.modMask |= kModShift;
        else if (k == L"alt") out.modMask |= kModAlt;
        else {
            DWORD vk = KeyNameToVk(k);
            if (vk != 0) out.triggerVk = vk;
        }
    }

    if (config.type == L"mouse") {
        out.isMouse = true;
        if (config.mouse_button == L"x1") out.mouseButton = 1;
        else if (config.mouse_button == L"x2") out.mouseButton = 2;
        out.valid = (out.mouseButton == 1 || out.mouseButton == 2);
    } else {
        out.isMouse = false;
        out.valid = (out.triggerVk != 0);
    }
    return out;
}

HotkeyManager& HotkeyManager::Instance() {
    static HotkeyManager inst;
    return inst;
}

void HotkeyManager::UpdateFromConfig(const HotkeyConfig& config) {
    compiled_ = CompileHotkeyConfig(config);
    suppressedVk_ = 0;
    suppressedXBtn_ = 0;
}

void HotkeyManager::StartHooks() {
    if (!hKeyHook_) {
        hKeyHook_ = SetWindowsHookExW(WH_KEYBOARD_LL, KeyboardHookProc, g_app.hInstance, 0);
    }
    if (!hMouseHook_) {
        hMouseHook_ = SetWindowsHookExW(WH_MOUSE_LL, MouseHookProc, g_app.hInstance, 0);
    }
}

void HotkeyManager::StopHooks() {
    if (hKeyHook_) {
        UnhookWindowsHookEx(hKeyHook_);
        hKeyHook_ = nullptr;
    }
    if (hMouseHook_) {
        UnhookWindowsHookEx(hMouseHook_);
        hMouseHook_ = nullptr;
    }
    suppressedVk_ = 0;
    suppressedXBtn_ = 0;
}

void HotkeyManager::SetRecording(bool recording, HWND targetHwnd) {
    isRecording_ = recording;
    recordTarget_ = recording ? targetHwnd : nullptr;
}

uint8_t HotkeyManager::QueryCurrentModifiers() {
    uint8_t mask = 0;
    if ((GetAsyncKeyState(VK_CONTROL) & 0x8000) != 0) mask |= kModCtrl;
    if ((GetAsyncKeyState(VK_SHIFT) & 0x8000) != 0)   mask |= kModShift;
    if ((GetAsyncKeyState(VK_MENU) & 0x8000) != 0)    mask |= kModAlt;
    return mask;
}

LRESULT CALLBACK HotkeyManager::KeyboardHookProc(int nCode, WPARAM wParam, LPARAM lParam) {
    auto& self = Instance();
    if (nCode >= 0) {
        const auto* kbd = reinterpret_cast<const KBDLLHOOKSTRUCT*>(lParam);
        const bool isDown = (wParam == WM_KEYDOWN || wParam == WM_SYSKEYDOWN);
        const bool isUp = (wParam == WM_KEYUP || wParam == WM_SYSKEYUP);

        // Recording mode: async PostMessage (never synchronous SendMessage inside LL hook!)
        if (self.isRecording_) {
            if (isDown && self.recordTarget_) {
                if (kbd->vkCode == VK_BROWSER_BACK) {
                    PostMessageW(self.recordTarget_, WM_HOTKEY_RECORDED, WM_XBUTTONDOWN, 1);
                } else if (kbd->vkCode == VK_BROWSER_FORWARD) {
                    PostMessageW(self.recordTarget_, WM_HOTKEY_RECORDED, WM_XBUTTONDOWN, 2);
                } else {
                    PostMessageW(self.recordTarget_, WM_HOTKEY_RECORDED, wParam, static_cast<LPARAM>(kbd->vkCode));
                }
            }
            return 1;
        }

        const CompiledHotkey& hk = self.compiled_;
        if (hk.valid) {
            // Pair-swallow matching keyup cleanly
            if (isUp && self.suppressedVk_ != 0 && kbd->vkCode == self.suppressedVk_) {
                self.suppressedVk_ = 0;
                return 1;
            }

            if (hk.isMouse) {
                // Handle mouse drivers that emit VK_BROWSER_BACK / VK_BROWSER_FORWARD instead of XBUTTON
                int mappedSide = 0;
                if (kbd->vkCode == VK_BROWSER_BACK) mappedSide = 1;
                else if (kbd->vkCode == VK_BROWSER_FORWARD) mappedSide = 2;

                if (mappedSide != 0 && mappedSide == hk.mouseButton && isDown) {
                    if (QueryCurrentModifiers() == hk.modMask) {
                        if (g_app.hWndMain) PostMessageW(g_app.hWndMain, WM_TRIGGER_CAPTURE, 0, 0);
                        if (hk.suppress) {
                            self.suppressedVk_ = kbd->vkCode;
                            return 1;
                        }
                    }
                }
            } else if (kbd->vkCode == hk.triggerVk && isDown) {
                if (QueryCurrentModifiers() == hk.modMask) {
                    if (g_app.hWndMain) PostMessageW(g_app.hWndMain, WM_TRIGGER_CAPTURE, 0, 0);
                    if (hk.suppress) {
                        self.suppressedVk_ = kbd->vkCode;
                        return 1;
                    }
                }
            }
        }
    }
    return CallNextHookEx(self.hKeyHook_, nCode, wParam, lParam);
}

LRESULT CALLBACK HotkeyManager::MouseHookProc(int nCode, WPARAM wParam, LPARAM lParam) {
    auto& self = Instance();
    if (nCode >= 0 && (wParam == WM_XBUTTONDOWN || wParam == WM_XBUTTONUP)) {
        const auto* ms = reinterpret_cast<const MSLLHOOKSTRUCT*>(lParam);
        int xbtn = GET_XBUTTON_WPARAM(ms->mouseData);

        if (self.isRecording_) {
            if (wParam == WM_XBUTTONDOWN && self.recordTarget_) {
                PostMessageW(self.recordTarget_, WM_HOTKEY_RECORDED, wParam, xbtn);
            }
            return 1;
        }

        const CompiledHotkey& hk = self.compiled_;
        if (hk.valid && hk.isMouse && xbtn == hk.mouseButton) {
            if (wParam == WM_XBUTTONUP && self.suppressedXBtn_ == xbtn) {
                self.suppressedXBtn_ = 0;
                return 1;
            }
            if (wParam == WM_XBUTTONDOWN && QueryCurrentModifiers() == hk.modMask) {
                if (g_app.hWndMain) PostMessageW(g_app.hWndMain, WM_TRIGGER_CAPTURE, 0, 0);
                if (hk.suppress) {
                    self.suppressedXBtn_ = xbtn;
                    return 1;
                }
            }
        }
    }
    return CallNextHookEx(self.hMouseHook_, nCode, wParam, lParam);
}

} // namespace snap
