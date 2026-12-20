#include "ui/settings_window.h"
#include "annotation/renderer.h"
#include "app.h"
#include "core/config.h"
#include "core/dpi.h"
#include "core/font_cache.h"
#include "system/hotkey.h"

#include <gdiplus.h>
#include <shlobj.h>

#include <string>
#include <vector>

namespace snap {

namespace {

constexpr UINT kIdSave         = 1001;
constexpr UINT kIdRecord       = 1002;
constexpr UINT kIdSuppress     = 1003;
constexpr UINT kIdAutostart    = 1004;
constexpr UINT kIdClipboard    = 1005;
constexpr UINT kIdNotification = 1006;
constexpr UINT kIdWindowMode   = 1007;
constexpr UINT kIdChooseDir    = 1008;
constexpr UINT kIdClearDir     = 1009;

struct SettingsState {
    HWND hWnd = nullptr;
    UINT dpi = 96;

    HBRUSH hBgBrush = nullptr;
    HFONT hTitleFont = nullptr;
    HFONT hBodyFont = nullptr;

    HWND hStaticHotkey = nullptr;
    HWND hBtnRecord = nullptr;
    HWND hCheckSuppress = nullptr;
    HWND hCheckAutostart = nullptr;
    HWND hCheckClipboard = nullptr;
    HWND hCheckNotification = nullptr;
    HWND hCheckWindowMode = nullptr;
    HWND hStaticSaveDir = nullptr;
    HWND hBtnChooseDir = nullptr;
    HWND hBtnClearDir = nullptr;
    HWND hBtnSave = nullptr;

    HotkeyConfig recordedHotkey{};
    bool suppress = true;
    bool autostart = false;
    bool clipboard = true;
    bool notification = true;
    bool windowMode = false;
    std::wstring saveDirectory;
};

HWND g_hWndSettings = nullptr;

LRESULT CALLBACK FlatButtonSubclassProc(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    auto oldProc = reinterpret_cast<WNDPROC>(GetPropW(hWnd, L"OLDPROC"));
    switch (msg) {
        case WM_SETCURSOR:
            SetCursor(LoadCursorW(nullptr, IsWindowEnabled(hWnd) ? IDC_HAND : IDC_ARROW));
            return TRUE;
        case WM_MOUSEMOVE:
            if (!GetPropW(hWnd, L"HOVERED")) {
                SetPropW(hWnd, L"HOVERED", reinterpret_cast<HANDLE>(1));
                TRACKMOUSEEVENT tme{ sizeof(tme), TME_LEAVE, hWnd, 0 };
                TrackMouseEvent(&tme);
                InvalidateRect(hWnd, nullptr, FALSE);
            }
            break;
        case WM_MOUSELEAVE:
            RemovePropW(hWnd, L"HOVERED");
            InvalidateRect(hWnd, nullptr, FALSE);
            break;
        case WM_NCDESTROY: {
            RemovePropW(hWnd, L"HOVERED");
            auto proc = reinterpret_cast<WNDPROC>(RemovePropW(hWnd, L"OLDPROC"));
            if (proc) SetWindowLongPtrW(hWnd, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(proc));
            return CallWindowProcW(proc ? proc : DefWindowProcW, hWnd, msg, wParam, lParam);
        }
        default:
            break;
    }
    return CallWindowProcW(oldProc ? oldProc : DefWindowProcW, hWnd, msg, wParam, lParam);
}

void MakeButtonFlat(HWND hBtn) {
    auto oldProc = reinterpret_cast<WNDPROC>(
        SetWindowLongPtrW(hBtn, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(FlatButtonSubclassProc)));
    SetPropW(hBtn, L"OLDPROC", reinterpret_cast<HANDLE>(oldProc));
}

void UpdateSaveDirLabel(SettingsState* st) {
    std::wstring txt = st->saveDirectory.empty()
        ? L"自动保存目录: 未设置"
        : (L"自动保存目录: " + st->saveDirectory);
    SetWindowTextW(st->hStaticSaveDir, txt.c_str());
    EnableWindow(st->hBtnClearDir, st->saveDirectory.empty() ? FALSE : TRUE);
    InvalidateRect(st->hBtnClearDir, nullptr, FALSE);
}

LRESULT CALLBACK SettingsWndProc(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    SettingsState* st = nullptr;
    if (msg == WM_NCCREATE) {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lParam);
        st = static_cast<SettingsState*>(cs->lpCreateParams);
        SetWindowLongPtrW(hWnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(st));
    } else {
        st = reinterpret_cast<SettingsState*>(GetWindowLongPtrW(hWnd, GWLP_USERDATA));
    }
    if (!st) return DefWindowProcW(hWnd, msg, wParam, lParam);

    switch (msg) {
        case WM_CREATE: {
            st->hWnd = hWnd;
            st->dpi = GetDpiForHwnd(hWnd);
            auto S = [&](int px) { return DpiScale(px, st->dpi); };

            st->recordedHotkey = g_config.hotkey;
            st->suppress = g_config.hotkey.suppress;
            st->autostart = g_config.auto_start;
            st->clipboard = g_config.save_to_clipboard;
            st->notification = g_config.notification;
            st->windowMode = g_config.IsWindowMode();
            st->saveDirectory = g_config.save_directory;

            st->hBgBrush = CreateSolidBrush(RGB(28, 28, 32));
            st->hTitleFont = CreateFontW(-S(20), 0, 0, 0, FW_BOLD, FALSE, FALSE, FALSE,
                                         DEFAULT_CHARSET, OUT_OUTLINE_PRECIS, CLIP_DEFAULT_PRECIS,
                                         CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_DONTCARE, L"Microsoft YaHei");
            st->hBodyFont = CreateFontW(-S(14), 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
                                        DEFAULT_CHARSET, OUT_OUTLINE_PRECIS, CLIP_DEFAULT_PRECIS,
                                        CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_DONTCARE, L"Microsoft YaHei");

            int clientW = S(520);
            HWND hTitle = CreateWindowW(L"STATIC", L"SnapCapture 设置中心",
                                        WS_VISIBLE | WS_CHILD | SS_CENTER,
                                        S(20), S(18), clientW - S(40), S(30), hWnd, nullptr, g_app.hInstance, nullptr);
            SendMessageW(hTitle, WM_SETFONT, reinterpret_cast<WPARAM>(st->hTitleFont), TRUE);

            std::wstring hkText = L"当前快捷键: " + FormatHotkeyConfig(st->recordedHotkey);
            st->hStaticHotkey = CreateWindowW(L"STATIC", hkText.c_str(),
                                              WS_VISIBLE | WS_CHILD | SS_CENTER,
                                              S(20), S(60), clientW - S(40), S(24), hWnd, nullptr, g_app.hInstance, nullptr);
            SendMessageW(st->hStaticHotkey, WM_SETFONT, reinterpret_cast<WPARAM>(st->hBodyFont), TRUE);

            st->hBtnRecord = CreateWindowW(L"BUTTON", L"录入新快捷键",
                                           WS_VISIBLE | WS_CHILD | BS_OWNERDRAW,
                                           (clientW - S(200)) / 2, S(94), S(200), S(36),
                                           hWnd, reinterpret_cast<HMENU>(static_cast<INT_PTR>(kIdRecord)), g_app.hInstance, nullptr);
            MakeButtonFlat(st->hBtnRecord);

            int cx = S(56);
            int cw = clientW - S(96);
            int ch = S(28);
            int y = S(150);
            int step = S(34);

            auto makeCheck = [&](UINT id, const wchar_t* label) {
                HWND h = CreateWindowW(L"BUTTON", label, WS_VISIBLE | WS_CHILD | BS_OWNERDRAW,
                                       cx, y, cw, ch, hWnd,
                                       reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)), g_app.hInstance, nullptr);
                MakeButtonFlat(h);
                y += step;
                return h;
            };

            st->hCheckSuppress     = makeCheck(kIdSuppress,     L"阻止其他应用接收此快捷键");
            st->hCheckAutostart    = makeCheck(kIdAutostart,    L"开机自启动");
            st->hCheckClipboard    = makeCheck(kIdClipboard,    L"截图后自动复制到剪贴板");
            st->hCheckNotification = makeCheck(kIdNotification, L"截图完成后显示托盘通知");
            st->hCheckWindowMode   = makeCheck(kIdWindowMode,   L"默认窗口探测模式（关闭则为区域框选）");

            y += S(10);
            st->hStaticSaveDir = CreateWindowW(L"STATIC", L"",
                                               WS_VISIBLE | WS_CHILD | SS_LEFT | SS_PATHELLIPSIS,
                                               S(36), y, clientW - S(72), S(24), hWnd, nullptr, g_app.hInstance, nullptr);
            SendMessageW(st->hStaticSaveDir, WM_SETFONT, reinterpret_cast<WPARAM>(st->hBodyFont), TRUE);

            y += S(32);
            int dirBtnW = S(170);
            int clrBtnW = S(100);
            int gap = S(12);
            int pairX = (clientW - (dirBtnW + gap + clrBtnW)) / 2;
            st->hBtnChooseDir = CreateWindowW(L"BUTTON", L"选择自动保存目录",
                                              WS_VISIBLE | WS_CHILD | BS_OWNERDRAW,
                                              pairX, y, dirBtnW, S(34),
                                              hWnd, reinterpret_cast<HMENU>(static_cast<INT_PTR>(kIdChooseDir)), g_app.hInstance, nullptr);
            MakeButtonFlat(st->hBtnChooseDir);

            st->hBtnClearDir = CreateWindowW(L"BUTTON", L"清空目录",
                                             WS_VISIBLE | WS_CHILD | BS_OWNERDRAW,
                                             pairX + dirBtnW + gap, y, clrBtnW, S(34),
                                             hWnd, reinterpret_cast<HMENU>(static_cast<INT_PTR>(kIdClearDir)), g_app.hInstance, nullptr);
            MakeButtonFlat(st->hBtnClearDir);

            y += S(54);
            st->hBtnSave = CreateWindowW(L"BUTTON", L"保存设置",
                                         WS_VISIBLE | WS_CHILD | BS_OWNERDRAW,
                                         (clientW - S(200)) / 2, y, S(200), S(42),
                                         hWnd, reinterpret_cast<HMENU>(static_cast<INT_PTR>(kIdSave)), g_app.hInstance, nullptr);
            MakeButtonFlat(st->hBtnSave);

            UpdateSaveDirLabel(st);
            return 0;
        }
        case WM_ERASEBKGND: {
            HDC hdc = reinterpret_cast<HDC>(wParam);
            RECT rc{};
            GetClientRect(hWnd, &rc);
            FillRect(hdc, &rc, st->hBgBrush);
            return 1;
        }
        case WM_CTLCOLORSTATIC: {
            HDC hdc = reinterpret_cast<HDC>(wParam);
            SetTextColor(hdc, RGB(224, 224, 230));
            SetBkColor(hdc, RGB(28, 28, 32));
            return reinterpret_cast<INT_PTR>(st->hBgBrush);
        }
        case WM_DRAWITEM: {
            auto* pDIS = reinterpret_cast<DRAWITEMSTRUCT*>(lParam);
            HDC hdc = pDIS->hDC;
            RECT r = pDIS->rcItem;
            UINT id = pDIS->CtlID;
            bool isPressed = (pDIS->itemState & ODS_SELECTED) != 0;
            bool isDisabled = (pDIS->itemState & ODS_DISABLED) != 0;
            bool isHovered = !isDisabled && GetPropW(pDIS->hwndItem, L"HOVERED") != nullptr;

            using namespace Gdiplus;
            Graphics g(hdc);
            g.SetSmoothingMode(SmoothingModeAntiAlias);
            g.SetTextRenderingHint(TextRenderingHintClearTypeGridFit);

            SolidBrush bgBrush(Color(255, 28, 28, 32));
            g.FillRectangle(&bgBrush, static_cast<INT>(r.left), static_cast<INT>(r.top),
                            static_cast<INT>(r.right - r.left), static_cast<INT>(r.bottom - r.top));

            REAL radius = DpiScaleF(6.0f, st->dpi);
            if (id == kIdSave || id == kIdRecord || id == kIdChooseDir || id == kIdClearDir) {
                Color btnColor;
                Color borderColor;
                if (isDisabled) {
                    btnColor = Color(255, 42, 42, 48);
                    borderColor = Color(255, 55, 55, 62);
                } else if (id == kIdSave) {
                    if (isPressed) btnColor = Color(255, 30, 130, 72);
                    else if (isHovered) btnColor = Color(255, 46, 204, 113);
                    else btnColor = Color(255, 39, 174, 96);
                    borderColor = Color(255, 26, 122, 68);
                } else if (id == kIdClearDir) {
                    if (isPressed) btnColor = Color(255, 110, 42, 46);
                    else if (isHovered) btnColor = Color(255, 180, 66, 66);
                    else btnColor = Color(255, 76, 48, 52);
                    borderColor = Color(255, 120, 62, 66);
                } else {
                    if (isPressed) btnColor = Color(255, 32, 44, 58);
                    else if (isHovered) btnColor = Color(255, 0, 174, 255);
                    else btnColor = Color(255, 48, 66, 86);
                    borderColor = Color(255, 64, 88, 112);
                }

                SolidBrush bBrush(btnColor);
                FillRoundedRectangle(g, &bBrush, static_cast<REAL>(r.left), static_cast<REAL>(r.top),
                                     static_cast<REAL>(r.right - r.left - 1), static_cast<REAL>(r.bottom - r.top - 1), radius);
                Pen bPen(borderColor, 1.0f);
                DrawRoundedRectangle(g, &bPen, static_cast<REAL>(r.left), static_cast<REAL>(r.top),
                                     static_cast<REAL>(r.right - r.left - 1), static_cast<REAL>(r.bottom - r.top - 1), radius);

                wchar_t text[128] = {};
                GetWindowTextW(pDIS->hwndItem, text, 128);
                Font* font = FontCache::Instance().Get(L"Microsoft YaHei",
                                                       DpiScaleF(id == kIdSave ? 14.0f : 13.0f, st->dpi),
                                                       FontStyleBold, UnitPixel);
                StringFormat sf;
                sf.SetAlignment(StringAlignmentCenter);
                sf.SetLineAlignment(StringAlignmentCenter);
                SolidBrush textBrush(isDisabled ? Color(255, 120, 120, 128) : Color(255, 255, 255, 255));
                g.DrawString(text, -1, font,
                             RectF(static_cast<REAL>(r.left), static_cast<REAL>(r.top),
                                   static_cast<REAL>(r.right - r.left), static_cast<REAL>(r.bottom - r.top)),
                             &sf, &textBrush);
            } else if (id >= kIdSuppress && id <= kIdWindowMode) {
                bool checked = false;
                if (id == kIdSuppress) checked = st->suppress;
                else if (id == kIdAutostart) checked = st->autostart;
                else if (id == kIdClipboard) checked = st->clipboard;
                else if (id == kIdNotification) checked = st->notification;
                else if (id == kIdWindowMode) checked = st->windowMode;

                int boxSize = DpiScale(18, st->dpi);
                int boxX = r.left + DpiScale(2, st->dpi);
                int boxY = r.top + (r.bottom - r.top - boxSize) / 2;
                REAL boxR = DpiScaleF(4.0f, st->dpi);

                if (checked) {
                    SolidBrush cb(Color(255, 0, 174, 255));
                    FillRoundedRectangle(g, &cb, static_cast<REAL>(boxX), static_cast<REAL>(boxY),
                                         static_cast<REAL>(boxSize), static_cast<REAL>(boxSize), boxR);
                    Pen checkPen(Color(255, 255, 255, 255), DpiScaleF(2.0f, st->dpi));
                    checkPen.SetStartCap(LineCapRound);
                    checkPen.SetEndCap(LineCapRound);
                    g.DrawLine(&checkPen, boxX + boxSize * 0.24f, boxY + boxSize * 0.52f,
                               boxX + boxSize * 0.44f, boxY + boxSize * 0.72f);
                    g.DrawLine(&checkPen, boxX + boxSize * 0.44f, boxY + boxSize * 0.72f,
                               boxX + boxSize * 0.78f, boxY + boxSize * 0.28f);
                } else {
                    Pen borderPen(isHovered ? Color(255, 185, 185, 195) : Color(255, 108, 108, 118),
                                  DpiScaleF(1.5f, st->dpi));
                    DrawRoundedRectangle(g, &borderPen, static_cast<REAL>(boxX), static_cast<REAL>(boxY),
                                         static_cast<REAL>(boxSize), static_cast<REAL>(boxSize), boxR);
                }

                wchar_t text[128] = {};
                GetWindowTextW(pDIS->hwndItem, text, 128);
                Font* font = FontCache::Instance().Get(L"Microsoft YaHei", DpiScaleF(13.5f, st->dpi),
                                                       FontStyleRegular, UnitPixel);
                StringFormat sf;
                sf.SetAlignment(StringAlignmentNear);
                sf.SetLineAlignment(StringAlignmentCenter);
                SolidBrush textBrush(isHovered ? Color(255, 255, 255, 255) : Color(255, 210, 210, 218));
                int textX = boxX + boxSize + DpiScale(10, st->dpi);
                g.DrawString(text, -1, font,
                             RectF(static_cast<REAL>(textX), static_cast<REAL>(r.top),
                                   static_cast<REAL>(r.right - textX), static_cast<REAL>(r.bottom - r.top)),
                             &sf, &textBrush);
            }
            return TRUE;
        }
        case WM_HOTKEY_RECORDED: {
            if (!HotkeyManager::Instance().IsRecording()) return 0;

            if (wParam == WM_KEYDOWN || wParam == WM_SYSKEYDOWN) {
                DWORD vk = static_cast<DWORD>(lParam);
                if (vk == VK_ESCAPE) {
                    HotkeyManager::Instance().SetRecording(false);
                    SetWindowTextW(st->hStaticHotkey, (L"当前快捷键: " + FormatHotkeyConfig(st->recordedHotkey)).c_str());
                    SetWindowTextW(st->hBtnRecord, L"录入新快捷键");
                    EnableWindow(st->hBtnRecord, TRUE);
                    return 0;
                }
                if (IsModifierVk(vk)) {
                    std::wstring modStr;
                    if ((GetAsyncKeyState(VK_CONTROL) & 0x8000) != 0) modStr += L"Ctrl + ";
                    if ((GetAsyncKeyState(VK_SHIFT) & 0x8000) != 0)   modStr += L"Shift + ";
                    if ((GetAsyncKeyState(VK_MENU) & 0x8000) != 0)    modStr += L"Alt + ";
                    if (modStr.empty()) modStr = L"... + ";
                    SetWindowTextW(st->hStaticHotkey, (L"当前录入: " + modStr).c_str());
                } else {
                    std::wstring keyName = VkToKeyName(vk);
                    if (!keyName.empty()) {
                        std::vector<std::wstring> keys;
                        if ((GetAsyncKeyState(VK_CONTROL) & 0x8000) != 0) keys.push_back(L"ctrl");
                        if ((GetAsyncKeyState(VK_SHIFT) & 0x8000) != 0)   keys.push_back(L"shift");
                        if ((GetAsyncKeyState(VK_MENU) & 0x8000) != 0)    keys.push_back(L"alt");
                        keys.push_back(keyName);

                        st->recordedHotkey.type = L"keyboard";
                        st->recordedHotkey.keys = std::move(keys);
                        st->recordedHotkey.mouse_button.clear();

                        HotkeyManager::Instance().SetRecording(false);
                        SetWindowTextW(st->hStaticHotkey, (L"已录入新快捷键: " + FormatHotkeyConfig(st->recordedHotkey)).c_str());
                        SetWindowTextW(st->hBtnRecord, L"录入新快捷键");
                        EnableWindow(st->hBtnRecord, TRUE);
                    }
                }
            } else if (wParam == WM_XBUTTONDOWN) {
                int xbtn = static_cast<int>(lParam);
                std::vector<std::wstring> keys;
                if ((GetAsyncKeyState(VK_CONTROL) & 0x8000) != 0) keys.push_back(L"ctrl");
                if ((GetAsyncKeyState(VK_SHIFT) & 0x8000) != 0)   keys.push_back(L"shift");
                if ((GetAsyncKeyState(VK_MENU) & 0x8000) != 0)    keys.push_back(L"alt");

                st->recordedHotkey.type = L"mouse";
                st->recordedHotkey.keys = std::move(keys);
                st->recordedHotkey.mouse_button = (xbtn == 1) ? L"x1" : L"x2";

                HotkeyManager::Instance().SetRecording(false);
                SetWindowTextW(st->hStaticHotkey, (L"已录入新快捷键: " + FormatHotkeyConfig(st->recordedHotkey)).c_str());
                SetWindowTextW(st->hBtnRecord, L"录入新快捷键");
                EnableWindow(st->hBtnRecord, TRUE);
            }
            return 0;
        }
        case WM_COMMAND: {
            UINT id = LOWORD(wParam);
            switch (id) {
                case kIdSave:
                    g_config.hotkey = st->recordedHotkey;
                    g_config.hotkey.suppress = st->suppress;
                    g_config.auto_start = st->autostart;
                    g_config.save_to_clipboard = st->clipboard;
                    g_config.notification = st->notification;
                    g_config.capture_mode = st->windowMode ? L"window" : L"region";
                    g_config.save_directory = st->saveDirectory;

                    SaveConfig();
                    ApplyAutostart();
                    HotkeyManager::Instance().UpdateFromConfig(g_config.hotkey);
                    HotkeyManager::Instance().StopHooks();
                    HotkeyManager::Instance().StartHooks();
                    ShowTrayNotification(L"SnapCapture", L"设置已保存并生效。", NIIF_INFO);
                    DestroyWindow(hWnd);
                    break;
                case kIdRecord:
                    HotkeyManager::Instance().SetRecording(true, hWnd);
                    SetWindowTextW(st->hStaticHotkey, L"请按下快捷键或鼠标侧键... (Esc 取消)");
                    SetWindowTextW(st->hBtnRecord, L"监听中...");
                    EnableWindow(st->hBtnRecord, FALSE);
                    break;
                case kIdSuppress:
                    st->suppress = !st->suppress;
                    InvalidateRect(st->hCheckSuppress, nullptr, FALSE);
                    break;
                case kIdAutostart:
                    st->autostart = !st->autostart;
                    InvalidateRect(st->hCheckAutostart, nullptr, FALSE);
                    break;
                case kIdClipboard:
                    st->clipboard = !st->clipboard;
                    InvalidateRect(st->hCheckClipboard, nullptr, FALSE);
                    break;
                case kIdNotification:
                    st->notification = !st->notification;
                    InvalidateRect(st->hCheckNotification, nullptr, FALSE);
                    break;
                case kIdWindowMode:
                    st->windowMode = !st->windowMode;
                    InvalidateRect(st->hCheckWindowMode, nullptr, FALSE);
                    break;
                case kIdChooseDir: {
                    BROWSEINFOW bi{};
                    bi.hwndOwner = hWnd;
                    bi.lpszTitle = L"选择截图自动保存目录";
                    bi.ulFlags = BIF_RETURNONLYFSDIRS | BIF_NEWDIALOGSTYLE;
                    LPITEMIDLIST pidl = SHBrowseForFolderW(&bi);
                    if (pidl) {
                        wchar_t selectedPath[MAX_PATH] = {};
                        if (SHGetPathFromIDListW(pidl, selectedPath)) {
                            st->saveDirectory = selectedPath;
                            UpdateSaveDirLabel(st);
                        }
                        CoTaskMemFree(pidl);
                    }
                    break;
                }
                case kIdClearDir:
                    st->saveDirectory.clear();
                    UpdateSaveDirLabel(st);
                    break;
                default:
                    break;
            }
            return 0;
        }
        case WM_CLOSE:
            DestroyWindow(hWnd);
            return 0;
        case WM_DESTROY:
            HotkeyManager::Instance().SetRecording(false);
            if (st->hBgBrush)   DeleteObject(st->hBgBrush);
            if (st->hTitleFont) DeleteObject(st->hTitleFont);
            if (st->hBodyFont)  DeleteObject(st->hBodyFont);
            if (g_hWndSettings == hWnd) g_hWndSettings = nullptr;
            SetWindowLongPtrW(hWnd, GWLP_USERDATA, 0);
            delete st;
            return 0;
        default:
            return DefWindowProcW(hWnd, msg, wParam, lParam);
    }
}

} // namespace

void OpenSettingsWindow() {
    if (g_hWndSettings && IsWindow(g_hWndSettings)) {
        SetForegroundWindow(g_hWndSettings);
        return;
    }

    static bool s_registered = false;
    if (!s_registered) {
        WNDCLASSEXW wc{};
        wc.cbSize = sizeof(wc);
        wc.lpfnWndProc = SettingsWndProc;
        wc.hInstance = g_app.hInstance;
        wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        wc.lpszClassName = kSettingsWindowClass;
        RegisterClassExW(&wc);
        s_registered = true;
    }

    POINT cursor{};
    GetCursorPos(&cursor);
    UINT dpi = GetDpiForScreenPoint(cursor);
    RECT mon = GetMonitorRectForScreenPoint(cursor);

    RECT desired{ 0, 0, DpiScale(520, dpi), DpiScale(492, dpi) };
    DWORD style = WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU;
    AdjustWindowRectEx(&desired, style, FALSE, WS_EX_TOPMOST);
    int wW = desired.right - desired.left;
    int wH = desired.bottom - desired.top;
    int wx = mon.left + (mon.right - mon.left - wW) / 2;
    int wy = mon.top + (mon.bottom - mon.top - wH) / 2;

    auto* st = new SettingsState();
    g_hWndSettings = CreateWindowExW(
        WS_EX_TOPMOST,
        kSettingsWindowClass,
        L"SnapCapture 设置中心",
        style,
        wx, wy, wW, wH,
        nullptr, nullptr, g_app.hInstance, st);

    if (!g_hWndSettings) {
        delete st;
        return;
    }
    ShowWindow(g_hWndSettings, SW_SHOW);
    UpdateWindow(g_hWndSettings);
}

void CloseSettingsWindow() {
    if (g_hWndSettings && IsWindow(g_hWndSettings)) {
        DestroyWindow(g_hWndSettings);
    }
    g_hWndSettings = nullptr;
}

HWND GetSettingsWindowHwnd() {
    return g_hWndSettings;
}

} // namespace snap
