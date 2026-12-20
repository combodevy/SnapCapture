#include "ui/pin_window.h"
#include "annotation/renderer.h"
#include "app.h"
#include "capture/clipboard_io.h"
#include "core/dpi.h"
#include "core/font_cache.h"

#include <gdiplus.h>

#include <algorithm>
#include <cmath>
#include <memory>
#include <string>
#include <vector>

namespace snap {

namespace {

constexpr UINT_PTR kPinHudTimer = 1;
constexpr UINT kPinCmdCopy    = 3001;
constexpr UINT kPinCmdSave    = 3002;
constexpr UINT kPinCmdReset   = 3003;
constexpr UINT kPinCmdTopmost = 3004;
constexpr UINT kPinCmdOp100   = 3005;
constexpr UINT kPinCmdOp80    = 3006;
constexpr UINT kPinCmdOp50    = 3007;
constexpr UINT kPinCmdClose   = 3008;
constexpr UINT kPinCmdCloseAll = 3009;

struct PinWindow {
    HWND hWnd = nullptr;
    HBITMAP hBmp = nullptr;
    std::unique_ptr<Gdiplus::Bitmap> gdiBmp;
    int origW = 0;
    int origH = 0;
    float scale = 1.0f;
    BYTE opacity = 255;
    bool topmost = true;
    bool hovered = false;
    bool dragging = false;
    POINT dragStartScreen{ 0, 0 };
    POINT winStartPos{ 0, 0 };
    std::wstring hudText;
    DWORD hudExpireTick = 0;
};

std::vector<PinWindow*> g_pins;

void ApplyPinOpacity(PinWindow* pin) {
    if (pin && pin->hWnd) {
        SetLayeredWindowAttributes(pin->hWnd, 0, pin->opacity, LWA_ALPHA);
    }
}

void ShowPinHud(PinWindow* pin, const std::wstring& text) {
    if (!pin || !pin->hWnd) return;
    pin->hudText = text;
    pin->hudExpireTick = GetTickCount() + 900;
    SetTimer(pin->hWnd, kPinHudTimer, 100, nullptr);
    InvalidateRect(pin->hWnd, nullptr, FALSE);
}

void ResizePinAroundPoint(PinWindow* pin, float newScale, POINT anchorScreen) {
    newScale = std::max(0.20f, std::min(5.0f, newScale));
    if (std::fabs(newScale - pin->scale) < 1e-4f) return;

    RECT rc{};
    GetWindowRect(pin->hWnd, &rc);
    int oldW = std::max(1, static_cast<int>(rc.right - rc.left));
    int oldH = std::max(1, static_cast<int>(rc.bottom - rc.top));

    float relX = static_cast<float>(anchorScreen.x - rc.left) / static_cast<float>(oldW);
    float relY = static_cast<float>(anchorScreen.y - rc.top) / static_cast<float>(oldH);
    relX = std::max(0.0f, std::min(1.0f, relX));
    relY = std::max(0.0f, std::min(1.0f, relY));

    pin->scale = newScale;
    int newW = std::max(32, static_cast<int>(std::lround(pin->origW * pin->scale)));
    int newH = std::max(32, static_cast<int>(std::lround(pin->origH * pin->scale)));
    int newX = static_cast<int>(std::lround(anchorScreen.x - relX * newW));
    int newY = static_cast<int>(std::lround(anchorScreen.y - relY * newH));

    SetWindowPos(pin->hWnd, pin->topmost ? HWND_TOPMOST : HWND_NOTOPMOST,
                 newX, newY, newW, newH, SWP_NOACTIVATE);
    ShowPinHud(pin, std::to_wstring(static_cast<int>(std::lround(pin->scale * 100.0f))) + L"%");
}

void ShowPinContextMenu(PinWindow* pin) {
    POINT pt{};
    GetCursorPos(&pt);

    HMENU menu = CreatePopupMenu();
    AppendMenuW(menu, MF_STRING, kPinCmdCopy, L"复制图片 (Ctrl+C)");
    AppendMenuW(menu, MF_STRING, kPinCmdSave, L"另存为 PNG... (Ctrl+S)");
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING, kPinCmdReset, L"重置为 100% 原始大小 (0)");
    AppendMenuW(menu, MF_STRING | (pin->topmost ? MF_CHECKED : MF_UNCHECKED), kPinCmdTopmost, L"窗口置顶");
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING | (pin->opacity == 255 ? MF_CHECKED : MF_UNCHECKED), kPinCmdOp100, L"透明度 100%");
    AppendMenuW(menu, MF_STRING | (pin->opacity == 204 ? MF_CHECKED : MF_UNCHECKED), kPinCmdOp80,  L"透明度 80%");
    AppendMenuW(menu, MF_STRING | (pin->opacity == 128 ? MF_CHECKED : MF_UNCHECKED), kPinCmdOp50,  L"透明度 50%");
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING, kPinCmdClose, L"关闭此贴图 (Esc)");
    if (g_pins.size() > 1) {
        AppendMenuW(menu, MF_STRING, kPinCmdCloseAll, L"关闭全部贴图");
    }

    SetForegroundWindow(pin->hWnd);
    UINT cmd = static_cast<UINT>(TrackPopupMenu(menu, TPM_RETURNCMD | TPM_RIGHTBUTTON, pt.x, pt.y, 0, pin->hWnd, nullptr));
    DestroyMenu(menu);

    switch (cmd) {
        case kPinCmdCopy:
            if (CopyBitmapToClipboard(pin->hBmp)) {
                ShowPinHud(pin, L"已复制");
            }
            break;
        case kPinCmdSave: {
            std::wstring path;
            if (SaveBitmapWithDialog(pin->hWnd, pin->hBmp, path)) {
                ShowPinHud(pin, L"已保存");
            }
            break;
        }
        case kPinCmdReset: {
            RECT rc{};
            GetWindowRect(pin->hWnd, &rc);
            POINT center{ (rc.left + rc.right) / 2, (rc.top + rc.bottom) / 2 };
            ResizePinAroundPoint(pin, 1.0f, center);
            break;
        }
        case kPinCmdTopmost:
            pin->topmost = !pin->topmost;
            SetWindowPos(pin->hWnd, pin->topmost ? HWND_TOPMOST : HWND_NOTOPMOST,
                         0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
            ShowPinHud(pin, pin->topmost ? L"已置顶" : L"取消置顶");
            break;
        case kPinCmdOp100:
            pin->opacity = 255;
            ApplyPinOpacity(pin);
            ShowPinHud(pin, L"透明度 100%");
            break;
        case kPinCmdOp80:
            pin->opacity = 204;
            ApplyPinOpacity(pin);
            ShowPinHud(pin, L"透明度 80%");
            break;
        case kPinCmdOp50:
            pin->opacity = 128;
            ApplyPinOpacity(pin);
            ShowPinHud(pin, L"透明度 50%");
            break;
        case kPinCmdClose:
            DestroyWindow(pin->hWnd);
            break;
        case kPinCmdCloseAll:
            CloseAllPinWindows();
            break;
        default:
            break;
    }
}

LRESULT CALLBACK PinWndProc(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    PinWindow* pin = nullptr;
    if (msg == WM_NCCREATE) {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lParam);
        pin = static_cast<PinWindow*>(cs->lpCreateParams);
        SetWindowLongPtrW(hWnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(pin));
    } else {
        pin = reinterpret_cast<PinWindow*>(GetWindowLongPtrW(hWnd, GWLP_USERDATA));
    }

    if (!pin) return DefWindowProcW(hWnd, msg, wParam, lParam);

    switch (msg) {
        case WM_PAINT: {
            PAINTSTRUCT ps{};
            HDC hdc = BeginPaint(hWnd, &ps);
            RECT rc{};
            GetClientRect(hWnd, &rc);
            int w = rc.right - rc.left;
            int h = rc.bottom - rc.top;
            if (w > 0 && h > 0 && (pin->gdiBmp || pin->hBmp)) {
                HDC memDC = CreateCompatibleDC(hdc);
                HBITMAP memBmp = CreateCompatibleBitmap(hdc, w, h);
                HGDIOBJ old = SelectObject(memDC, memBmp);

                if (!pin->gdiBmp && pin->hBmp) {
                    // Fallback for giant long-capture bitmaps where GDI+ Bitmap::FromHBITMAP failed
                    HDC srcDC = CreateCompatibleDC(hdc);
                    if (srcDC) {
                        HGDIOBJ oldSrc = SelectObject(srcDC, pin->hBmp);
                        SetStretchBltMode(memDC, HALFTONE);
                        SetBrushOrgEx(memDC, 0, 0, nullptr);
                        StretchBlt(memDC, 0, 0, w, h, srcDC, 0, 0, pin->origW, pin->origH, SRCCOPY);
                        SelectObject(srcDC, oldSrc);
                        DeleteDC(srcDC);
                    }
                }

                {
                    using namespace Gdiplus;
                    Graphics g(memDC);
                    if (pin->gdiBmp) {
                        g.SetInterpolationMode(pin->scale >= 1.5f ? InterpolationModeNearestNeighbor
                                                                  : InterpolationModeHighQualityBicubic);
                        g.SetPixelOffsetMode(PixelOffsetModeHalf);
                        g.DrawImage(pin->gdiBmp.get(), Rect(0, 0, w, h), 0, 0, pin->origW, pin->origH, UnitPixel);
                    }

                    // Crisp frame border (brand blue on hover/focus, subtle dark gray otherwise)
                    bool focused = (GetActiveWindow() == hWnd);
                    Color borderCol = (pin->hovered || focused)
                        ? Color(255, 0, 174, 255)
                        : Color(220, 75, 78, 86);
                    Pen borderPen(borderCol, 2.0f);
                    g.DrawRectangle(&borderPen, 0, 0, w - 1, h - 1);

                    // Transient HUD badge (scale / opacity / copy confirmation)
                    if (!pin->hudText.empty() && GetTickCount() < pin->hudExpireTick) {
                        UINT dpi = GetDpiForHwnd(hWnd);
                        g.SetSmoothingMode(SmoothingModeAntiAlias);
                        g.SetTextRenderingHint(TextRenderingHintClearTypeGridFit);
                        Font* font = FontCache::Instance().Get(L"Microsoft YaHei", DpiScaleF(12.0f, dpi), FontStyleBold, UnitPixel);
                        RectF tb;
                        g.MeasureString(pin->hudText.c_str(), -1, font, PointF(0, 0), &tb);
                        REAL bw = tb.Width + DpiScaleF(14.0f, dpi);
                        REAL bh = tb.Height + DpiScaleF(8.0f, dpi);
                        REAL bx = DpiScaleF(8.0f, dpi);
                        REAL by = DpiScaleF(8.0f, dpi);
                        SolidBrush bg(Color(210, 18, 18, 22));
                        FillRoundedRectangle(g, &bg, bx, by, bw, bh, bh * 0.5f);
                        StringFormat sf;
                        sf.SetAlignment(StringAlignmentCenter);
                        sf.SetLineAlignment(StringAlignmentCenter);
                        SolidBrush fg(Color(255, 255, 255, 255));
                        g.DrawString(pin->hudText.c_str(), -1, font, RectF(bx, by, bw, bh), &sf, &fg);
                    }
                }

                BitBlt(hdc, 0, 0, w, h, memDC, 0, 0, SRCCOPY);
                SelectObject(memDC, old);
                DeleteObject(memBmp);
                DeleteDC(memDC);
            }
            EndPaint(hWnd, &ps);
            return 0;
        }
        case WM_ERASEBKGND:
            return 1;
        case WM_SETCURSOR:
            if (LOWORD(lParam) == HTCLIENT) {
                SetCursor(LoadCursorW(nullptr, pin->dragging ? IDC_SIZEALL : IDC_ARROW));
                return TRUE;
            }
            return DefWindowProcW(hWnd, msg, wParam, lParam);
        case WM_CAPTURECHANGED:
            if (reinterpret_cast<HWND>(lParam) != hWnd) {
                pin->dragging = false;
            }
            return 0;
        case WM_MOUSEMOVE: {
            if (!pin->hovered) {
                pin->hovered = true;
                TRACKMOUSEEVENT tme{ sizeof(tme), TME_LEAVE, hWnd, 0 };
                TrackMouseEvent(&tme);
                InvalidateRect(hWnd, nullptr, FALSE);
            }
            if (pin->dragging) {
                POINT cur{};
                GetCursorPos(&cur);
                int nx = pin->winStartPos.x + (cur.x - pin->dragStartScreen.x);
                int ny = pin->winStartPos.y + (cur.y - pin->dragStartScreen.y);
                SetWindowPos(hWnd, nullptr, nx, ny, 0, 0, SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
            }
            return 0;
        }
        case WM_MOUSELEAVE:
            pin->hovered = false;
            InvalidateRect(hWnd, nullptr, FALSE);
            return 0;
        case WM_LBUTTONDOWN: {
            SetForegroundWindow(hWnd);
            SetFocus(hWnd);
            pin->dragging = true;
            GetCursorPos(&pin->dragStartScreen);
            RECT rc{};
            GetWindowRect(hWnd, &rc);
            pin->winStartPos = POINT{ rc.left, rc.top };
            SetCapture(hWnd);
            SetCursor(LoadCursorW(nullptr, IDC_SIZEALL));
            return 0;
        }
        case WM_LBUTTONUP:
            if (pin->dragging) {
                pin->dragging = false;
                ReleaseCapture();
                SetCursor(LoadCursorW(nullptr, IDC_ARROW));
            }
            return 0;
        case WM_LBUTTONDBLCLK:
            DestroyWindow(hWnd);
            return 0;
        case WM_RBUTTONUP:
            ShowPinContextMenu(pin);
            return 0;
        case WM_MOUSEWHEEL: {
            int delta = GET_WHEEL_DELTA_WPARAM(wParam);
            bool ctrl = (GetKeyState(VK_CONTROL) & 0x8000) != 0;
            if (ctrl) {
                int pct = static_cast<int>(std::lround(pin->opacity * 100.0 / 255.0));
                pct += (delta > 0 ? 10 : -10);
                pct = std::max(20, std::min(100, pct));
                pin->opacity = static_cast<BYTE>(std::lround(pct * 255.0 / 100.0));
                ApplyPinOpacity(pin);
                ShowPinHud(pin, L"透明度 " + std::to_wstring(pct) + L"%");
            } else {
                POINT ptScreen{ static_cast<short>(LOWORD(lParam)), static_cast<short>(HIWORD(lParam)) };
                float factor = (delta > 0) ? 1.10f : (1.0f / 1.10f);
                ResizePinAroundPoint(pin, pin->scale * factor, ptScreen);
            }
            return 0;
        }
        case WM_KEYDOWN: {
            bool ctrl = (GetKeyState(VK_CONTROL) & 0x8000) != 0;
            if (wParam == VK_ESCAPE) {
                DestroyWindow(hWnd);
            } else if (ctrl && wParam == 'C') {
                if (CopyBitmapToClipboard(pin->hBmp)) ShowPinHud(pin, L"已复制");
            } else if (ctrl && wParam == 'S') {
                std::wstring path;
                if (SaveBitmapWithDialog(hWnd, pin->hBmp, path)) ShowPinHud(pin, L"已保存");
            } else if (wParam == '0' || wParam == VK_NUMPAD0) {
                RECT rc{};
                GetWindowRect(hWnd, &rc);
                ResizePinAroundPoint(pin, 1.0f, POINT{ (rc.left + rc.right) / 2, (rc.top + rc.bottom) / 2 });
            }
            return 0;
        }
        case WM_ACTIVATE:
            InvalidateRect(hWnd, nullptr, FALSE);
            return 0;
        case WM_TIMER:
            if (wParam == kPinHudTimer && GetTickCount() >= pin->hudExpireTick) {
                KillTimer(hWnd, kPinHudTimer);
                pin->hudText.clear();
                InvalidateRect(hWnd, nullptr, FALSE);
            }
            return 0;
        case WM_DESTROY: {
            KillTimer(hWnd, kPinHudTimer);
            auto it = std::find(g_pins.begin(), g_pins.end(), pin);
            if (it != g_pins.end()) g_pins.erase(it);
            pin->gdiBmp.reset();
            if (pin->hBmp) {
                DeleteObject(pin->hBmp);
                pin->hBmp = nullptr;
            }
            SetWindowLongPtrW(hWnd, GWLP_USERDATA, 0);
            delete pin;
            return 0;
        }
        default:
            return DefWindowProcW(hWnd, msg, wParam, lParam);
    }
}

} // namespace

bool CreatePinWindow(HBITMAP hBmp, POINT screenTopLeft, bool takeOwnership) {
    if (!hBmp) return false;

    HBITMAP ownedBmp = hBmp;
    if (!takeOwnership) {
        ownedBmp = static_cast<HBITMAP>(CopyImage(hBmp, IMAGE_BITMAP, 0, 0, LR_CREATEDIBSECTION));
        if (!ownedBmp) return false;
    }

    BITMAP bm{};
    if (GetObjectW(ownedBmp, sizeof(BITMAP), &bm) == 0 || bm.bmWidth <= 0 || bm.bmHeight <= 0) {
        DeleteObject(ownedBmp);
        return false;
    }

    static bool s_registered = false;
    if (!s_registered) {
        WNDCLASSEXW wc{};
        wc.cbSize = sizeof(wc);
        wc.style = CS_DBLCLKS;
        wc.lpfnWndProc = PinWndProc;
        wc.hInstance = g_app.hInstance;
        wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        wc.lpszClassName = kPinWindowClass;
        RegisterClassExW(&wc);
        s_registered = true;
    }

    auto* pin = new PinWindow();
    pin->hBmp = ownedBmp;
    pin->origW = bm.bmWidth;
    pin->origH = bm.bmHeight;
    // Try GDI+ wrapper for crisp bicubic scaling; if giant long bitmap exceeds GDI+ limits,
    // keep gdiBmp=nullptr and WM_PAINT seamlessly falls back to HALFTONE StretchBlt from hBmp.
    pin->gdiBmp.reset(Gdiplus::Bitmap::FromHBITMAP(ownedBmp, nullptr));
    if (pin->gdiBmp && pin->gdiBmp->GetLastStatus() != Gdiplus::Ok) {
        pin->gdiBmp.reset();
    }

    // Fit very large / long screenshots comfortably within the monitor initially
    RECT mon = GetMonitorRectForScreenPoint(screenTopLeft);
    int maxW = std::max(200, static_cast<int>((mon.right - mon.left) * 0.85));
    int maxH = std::max(200, static_cast<int>((mon.bottom - mon.top) * 0.85));
    float initScale = 1.0f;
    if (pin->origW > maxW || pin->origH > maxH) {
        initScale = std::min(static_cast<float>(maxW) / pin->origW,
                             static_cast<float>(maxH) / pin->origH);
    }
    pin->scale = initScale;
    int winW = std::max(32, static_cast<int>(std::lround(pin->origW * initScale)));
    int winH = std::max(32, static_cast<int>(std::lround(pin->origH * initScale)));

    int x = screenTopLeft.x;
    int y = screenTopLeft.y;
    if (x + winW > mon.right) x = mon.right - winW - 8;
    if (y + winH > mon.bottom) y = mon.bottom - winH - 8;
    if (x < mon.left) x = mon.left + 8;
    if (y < mon.top) y = mon.top + 8;

    g_pins.push_back(pin);
    pin->hWnd = CreateWindowExW(
        WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_LAYERED,
        kPinWindowClass,
        L"SnapCapture Pin",
        WS_POPUP,
        x, y, winW, winH,
        nullptr, nullptr, g_app.hInstance, pin);

    if (!pin->hWnd) {
        auto it = std::find(g_pins.begin(), g_pins.end(), pin);
        if (it != g_pins.end()) g_pins.erase(it);
        pin->gdiBmp.reset();
        DeleteObject(ownedBmp);
        delete pin;
        return false;
    }

    ApplyPinOpacity(pin);
    ShowWindow(pin->hWnd, SW_SHOW);
    UpdateWindow(pin->hWnd);
    return true;
}

void CloseAllPinWindows() {
    std::vector<HWND> hwnds;
    hwnds.reserve(g_pins.size());
    for (PinWindow* p : g_pins) {
        if (p && p->hWnd) hwnds.push_back(p->hWnd);
    }
    for (HWND h : hwnds) {
        if (IsWindow(h)) DestroyWindow(h);
    }
    g_pins.clear();
}

size_t GetPinWindowCount() {
    return g_pins.size();
}

} // namespace snap
