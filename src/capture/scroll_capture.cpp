#include "capture/scroll_capture.h"
#include "annotation/renderer.h"
#include "app.h"
#include "capture/screen_capture.h"
#include "core/dpi.h"
#include "core/font_cache.h"

#include <gdiplus.h>

#include <algorithm>
#include <cmath>
#include <cstring>

namespace snap {

namespace {

constexpr UINT_PTR kTimerPoll = 1;
constexpr UINT_PTR kTimerAnim = 2;

void ExcludeWindowFromCapture(HWND hWnd) {
    HMODULE hUser32 = GetModuleHandleW(L"user32.dll");
    if (!hUser32) return;
    using PfnSetAff = BOOL(WINAPI*)(HWND, DWORD);
    FARPROC raw = GetProcAddress(hUser32, "SetWindowDisplayAffinity");
    PfnSetAff fn = nullptr;
    std::memcpy(&fn, &raw, sizeof(fn));
    if (fn) fn(hWnd, WDA_EXCLUDEFROMCAPTURE);
}

} // namespace

RECT ScrollCaptureSession::DoneButtonRect() const {
    int pad = DpiScale(12, dpi_);
    int btnW = DpiScale(92, dpi_);
    int btnH = DpiScale(34, dpi_);
    int by = panelH_ - btnH - pad;
    return RECT{ panelW_ - btnW - pad, by, panelW_ - pad, by + btnH };
}

RECT ScrollCaptureSession::CancelButtonRect() const {
    int pad = DpiScale(12, dpi_);
    int gap = DpiScale(10, dpi_);
    int btnW = DpiScale(92, dpi_);
    int btnH = DpiScale(34, dpi_);
    int by = panelH_ - btnH - pad;
    int right = panelW_ - btnW - pad - gap;
    return RECT{ right - btnW, by, right, by + btnH };
}

RECT ScrollCaptureSession::PreviewAreaRect() const {
    int pad = DpiScale(12, dpi_);
    int top = DpiScale(58, dpi_);
    int bottomPad = DpiScale(58, dpi_);
    return RECT{ pad, top, panelW_ - pad, panelH_ - bottomPad };
}

void ScrollCaptureSession::ReleaseCaptureBuffer() {
    if (capDC_) {
        if (oldCapBmp_) SelectObject(capDC_, oldCapBmp_);
        DeleteDC(capDC_);
        capDC_ = nullptr;
        oldCapBmp_ = nullptr;
    }
    if (capBmp_) {
        DeleteObject(capBmp_);
        capBmp_ = nullptr;
        capBgra_ = nullptr;
    }
}

void ScrollCaptureSession::ReleasePanelBuffer() {
    if (memDC_) {
        if (oldMemBmp_) SelectObject(memDC_, oldMemBmp_);
        DeleteDC(memDC_);
        memDC_ = nullptr;
        oldMemBmp_ = nullptr;
    }
    if (memBmp_) {
        DeleteObject(memBmp_);
        memBmp_ = nullptr;
    }
    memW_ = memH_ = 0;
}

bool ScrollCaptureSession::Start(const RECT& regionScreen,
                                 const uint8_t* initialRegionBgra, int initialStride,
                                 int virtualScreenX, int virtualScreenY,
                                 int virtualScreenW, int virtualScreenH,
                                 CompleteCallback onComplete, CancelCallback onCancel) {
    CancelSilent();

    int rw = regionScreen.right - regionScreen.left;
    int rh = regionScreen.bottom - regionScreen.top;
    if (rw < 60 || rh < 60 || !initialRegionBgra) return false;

    if (!stitcher_.Init(rw, rh, initialRegionBgra, initialStride)) {
        return false;
    }

    regionScreen_ = regionScreen;
    onComplete_ = std::move(onComplete);
    onCancel_ = std::move(onCancel);
    dpi_ = GetDpiForScreenRect(regionScreen);

    // Allocate persistent capture DIBSection once for the entire session
    HDC hScr = GetDC(nullptr);
    capDC_ = CreateCompatibleDC(hScr);
    capBmp_ = CreateTopDownDib32(hScr, rw, rh, &capBgra_);
    ReleaseDC(nullptr, hScr);
    if (!capDC_ || !capBmp_ || !capBgra_) {
        ReleaseCaptureBuffer();
        stitcher_.Reset();
        return false;
    }
    oldCapBmp_ = SelectObject(capDC_, capBmp_);

    static bool s_registered = false;
    if (!s_registered) {
        WNDCLASSEXW wc{};
        wc.cbSize = sizeof(wc);
        wc.lpfnWndProc = PanelWndProc;
        wc.hInstance = g_app.hInstance;
        wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        wc.lpszClassName = kLongPanelClass;
        RegisterClassExW(&wc);
        s_registered = true;
    }

    // Place panel cleanly outside the capture region on the same monitor if possible
    RECT monRc = GetMonitorRectForScreenRect(regionScreen);
    int monW = monRc.right - monRc.left;
    int monH = monRc.bottom - monRc.top;

    int maxPreviewH = std::max(DpiScale(180, dpi_), std::min(DpiScale(480, dpi_), monH - DpiScale(180, dpi_)));
    int previewH = std::max(DpiScale(120, dpi_), std::min(rh, maxPreviewH));
    panelW_ = DpiScale(320, dpi_);
    panelH_ = previewH + DpiScale(116, dpi_);
    panelScale_ = -1.0f;
    hoveredBtn_ = 0;
    lastStep_ = {};
    animTimerActive_ = false;

    int margin = DpiScale(12, dpi_);
    int px = 0, py = 0;
    if (regionScreen.right + margin + panelW_ <= monRc.right) {
        px = regionScreen.right + margin;
        py = std::max(static_cast<int>(monRc.top) + margin,
                      std::min(static_cast<int>(regionScreen.top), static_cast<int>(monRc.bottom) - panelH_ - margin));
    } else if (regionScreen.left - margin - panelW_ >= monRc.left) {
        px = regionScreen.left - margin - panelW_;
        py = std::max(static_cast<int>(monRc.top) + margin,
                      std::min(static_cast<int>(regionScreen.top), static_cast<int>(monRc.bottom) - panelH_ - margin));
    } else if (regionScreen.bottom + margin + panelH_ <= monRc.bottom) {
        py = regionScreen.bottom + margin;
        px = std::max(static_cast<int>(monRc.left) + margin,
                      std::min(static_cast<int>(regionScreen.left), static_cast<int>(monRc.right) - panelW_ - margin));
    } else if (regionScreen.top - margin - panelH_ >= monRc.top) {
        py = regionScreen.top - margin - panelH_;
        px = std::max(static_cast<int>(monRc.left) + margin,
                      std::min(static_cast<int>(regionScreen.left), static_cast<int>(monRc.right) - panelW_ - margin));
    } else {
        int sx = virtualScreenX, sy = virtualScreenY, sw = virtualScreenW, sh = virtualScreenH;
        px = std::min(static_cast<int>(monRc.right) - panelW_ - margin, sx + sw - panelW_ - margin);
        py = std::min(static_cast<int>(monRc.bottom) - panelH_ - margin, sy + sh - panelH_ - margin);
        (void)monW;
    }

    active_ = true;
    hPanel_ = CreateWindowExW(
        WS_EX_TOOLWINDOW | WS_EX_TOPMOST,
        kLongPanelClass,
        L"SnapCapture 长截屏",
        WS_POPUP,
        px, py, panelW_, panelH_,
        nullptr, nullptr, g_app.hInstance, this);

    if (!hPanel_) {
        active_ = false;
        ReleaseCaptureBuffer();
        stitcher_.Reset();
        return false;
    }

    ExcludeWindowFromCapture(hPanel_);
    ShowWindow(hPanel_, SW_SHOWNOACTIVATE);
    pollMs_ = 90;
    SetTimer(hPanel_, kTimerPoll, static_cast<UINT>(pollMs_), nullptr);
    return true;
}

void ScrollCaptureSession::PollStep() {
    if (!active_ || !capDC_ || !capBgra_) return;

    int rw = regionScreen_.right - regionScreen_.left;
    int rh = regionScreen_.bottom - regionScreen_.top;
    HDC hScr = GetDC(nullptr);
    if (!hScr) return;
    BitBlt(capDC_, 0, 0, rw, rh, hScr, regionScreen_.left, regionScreen_.top, SRCCOPY);
    GdiFlush();
    ReleaseDC(nullptr, hScr);

    lastStep_ = stitcher_.FeedFrame(capBgra_, rw * 4);

    if (lastStep_.reachedLimit) {
        Finish();
        return;
    }

    // Adaptive polling: speed up to 50ms when relay detects fast scrolling, relax to 90ms otherwise
    int wantPoll = (lastStep_.diagPath == 2) ? 50 : 90;
    if (wantPoll != pollMs_ && hPanel_) {
        pollMs_ = wantPoll;
        SetTimer(hPanel_, kTimerPoll, static_cast<UINT>(pollMs_), nullptr);
    }

    if (hPanel_) {
        if (lastStep_.appended && !animTimerActive_) {
            animTimerActive_ = true;
            SetTimer(hPanel_, kTimerAnim, 16, nullptr);
        }
        InvalidateRect(hPanel_, nullptr, FALSE);
    }
}

void ScrollCaptureSession::Finish() {
    if (!active_) return;
    active_ = false;

    if (hPanel_) {
        KillTimer(hPanel_, kTimerPoll);
        KillTimer(hPanel_, kTimerAnim);
        animTimerActive_ = false;
        HWND panel = hPanel_;
        hPanel_ = nullptr;
        DestroyWindow(panel);
    }
    ReleaseCaptureBuffer();

    std::vector<uint8_t> finalBgra;
    int finalW = 0, finalH = 0;
    HBITMAP finalBmp = nullptr;
    if (stitcher_.ConsumeIntoBuffer(finalBgra, finalW, finalH)) {
        HDC hScr = GetDC(nullptr);
        uint8_t* dstBits = nullptr;
        finalBmp = CreateTopDownDib32(hScr, finalW, finalH, &dstBits);
        ReleaseDC(nullptr, hScr);
        if (finalBmp && dstBits) {
            std::memcpy(dstBits, finalBgra.data(), finalBgra.size());
            // Ensure fully opaque alpha
            size_t pixels = static_cast<size_t>(finalW) * static_cast<size_t>(finalH);
            for (size_t i = 0; i < pixels; ++i) {
                dstBits[i * 4 + 3] = 255;
            }
        } else if (finalBmp) {
            DeleteObject(finalBmp);
            finalBmp = nullptr;
        }
    }
    stitcher_.Reset();

    auto cb = std::move(onComplete_);
    onCancel_ = nullptr;
    if (cb) cb(finalBmp, finalW, finalH);
    else if (finalBmp) DeleteObject(finalBmp);
}

void ScrollCaptureSession::Cancel() {
    if (!active_) return;
    auto cb = std::move(onCancel_);
    CancelSilent();
    if (cb) cb();
}

void ScrollCaptureSession::CancelSilent() {
    active_ = false;
    if (hPanel_) {
        KillTimer(hPanel_, kTimerPoll);
        KillTimer(hPanel_, kTimerAnim);
        animTimerActive_ = false;
        HWND panel = hPanel_;
        hPanel_ = nullptr;
        DestroyWindow(panel);
    }
    ReleaseCaptureBuffer();
    ReleasePanelBuffer();
    stitcher_.Reset();
    onComplete_ = nullptr;
    onCancel_ = nullptr;
}

void ScrollCaptureSession::PaintPanel(HWND hWnd, HDC hdc) {
    RECT rc{};
    GetClientRect(hWnd, &rc);
    int w = rc.right - rc.left;
    int h = rc.bottom - rc.top;
    if (w <= 0 || h <= 0) return;

    if (!memDC_ || memW_ != w || memH_ != h) {
        ReleasePanelBuffer();
        memDC_ = CreateCompatibleDC(hdc);
        memBmp_ = CreateCompatibleBitmap(hdc, w, h);
        oldMemBmp_ = SelectObject(memDC_, memBmp_);
        memW_ = w;
        memH_ = h;
    }

    RECT pv = PreviewAreaRect();
    int pvW = pv.right - pv.left;
    int pvH = pv.bottom - pv.top;

    // Step smooth scale animation cleanly with proper <= 1.0f clamping (fixes CPU busy-loop bug!)
    float clampedTarget = 1.0f;
    if (stitcher_.Width() > 0 && stitcher_.TotalHeight() > 0 && pvW > 0 && pvH > 0) {
        clampedTarget = std::min(1.0f, std::min(
            static_cast<float>(pvW) / static_cast<float>(stitcher_.Width()),
            static_cast<float>(pvH) / static_cast<float>(stitcher_.TotalHeight())));
        if (panelScale_ < 0.0f) panelScale_ = clampedTarget;
        panelScale_ += (clampedTarget - panelScale_) * 0.24f;
        if (std::fabs(clampedTarget - panelScale_) < 0.002f) {
            panelScale_ = clampedTarget;
            if (animTimerActive_) {
                KillTimer(hWnd, kTimerAnim);
                animTimerActive_ = false;
            }
        }
    }

    // Background + chrome via GDI+
    {
        using namespace Gdiplus;
        Graphics g(memDC_);
        g.SetSmoothingMode(SmoothingModeAntiAlias);
        g.SetTextRenderingHint(TextRenderingHintClearTypeGridFit);

        SolidBrush bg(Color(255, 24, 24, 28));
        g.FillRectangle(&bg, 0, 0, w, h);
        Pen outerBorder(Color(255, 62, 62, 70), 1.0f);
        g.DrawRectangle(&outerBorder, 0, 0, w - 1, h - 1);

        int pad = DpiScale(12, dpi_);
        Font* titleFont = FontCache::Instance().Get(L"Microsoft YaHei", DpiScaleF(14.5f, dpi_), FontStyleBold, UnitPixel);
        SolidBrush white(Color(255, 242, 242, 246));
        g.DrawString(L"滚动截屏", -1, titleFont,
                     RectF(static_cast<REAL>(pad), DpiScaleF(8.0f, dpi_), DpiScaleF(140.0f, dpi_), DpiScaleF(24.0f, dpi_)),
                     nullptr, &white);

        Font* statFont = FontCache::Instance().Get(L"Segoe UI", DpiScaleF(12.5f, dpi_), FontStyleBold, UnitPixel);
        SolidBrush accentBrush(Color(255, 0, 174, 255));
        std::wstring stat = std::to_wstring(stitcher_.Width()) + L" × " + std::to_wstring(stitcher_.TotalHeight());
        StringFormat sfR;
        sfR.SetAlignment(StringAlignmentFar);
        sfR.SetLineAlignment(StringAlignmentCenter);
        g.DrawString(stat.c_str(), -1, statFont,
                     RectF(static_cast<REAL>(w) - DpiScaleF(150.0f, dpi_), DpiScaleF(8.0f, dpi_),
                           DpiScaleF(138.0f, dpi_), DpiScaleF(24.0f, dpi_)),
                     &sfR, &accentBrush);

        Font* hintFont = FontCache::Instance().Get(L"Microsoft YaHei", DpiScaleF(11.5f, dpi_), FontStyleRegular, UnitPixel);
        SolidBrush hintBrush(Color(255, 156, 156, 166));
        const wchar_t* hint = (stitcher_.StallCount() >= 25)
            ? L"似乎已到底部，点击完成即可"
            : L"在页面中向下滚动即可自动拼接";
        g.DrawString(hint, -1, hintFont,
                     RectF(static_cast<REAL>(pad), DpiScaleF(33.0f, dpi_), static_cast<REAL>(w - pad * 2), DpiScaleF(20.0f, dpi_)),
                     nullptr, &hintBrush);

        // Shift key shows subtle diagnostics
        if ((GetAsyncKeyState(VK_SHIFT) & 0x8000) != 0) {
            std::wstring diag = L"e" + std::to_wstring(lastStep_.diagExt) +
                                L" r" + std::to_wstring(lastStep_.diagRun) +
                                L" d" + std::to_wstring(lastStep_.diagD) +
                                L" p" + std::to_wstring(lastStep_.diagPath) +
                                (lastStep_.appended ? L" +" : L" -");
            g.DrawString(diag.c_str(), -1, hintFont,
                         RectF(static_cast<REAL>(w) - DpiScaleF(155.0f, dpi_), DpiScaleF(33.0f, dpi_),
                               DpiScaleF(143.0f, dpi_), DpiScaleF(20.0f, dpi_)),
                         &sfR, &hintBrush);
        }

        // Preview well background
        SolidBrush pvBg(Color(255, 14, 14, 17));
        FillRoundedRectangle(g, &pvBg, static_cast<REAL>(pv.left), static_cast<REAL>(pv.top),
                             static_cast<REAL>(pvW), static_cast<REAL>(pvH), DpiScaleF(6.0f, dpi_));

        // Done / Cancel buttons with hover state
        RECT rDone = DoneButtonRect();
        RECT rCancel = CancelButtonRect();
        SolidBrush doneBrush(hoveredBtn_ == 1 ? Color(255, 58, 218, 126) : Color(255, 42, 192, 106));
        FillRoundedRectangle(g, &doneBrush, static_cast<REAL>(rDone.left), static_cast<REAL>(rDone.top),
                             static_cast<REAL>(rDone.right - rDone.left), static_cast<REAL>(rDone.bottom - rDone.top),
                             DpiScaleF(6.0f, dpi_));

        SolidBrush cancelBrush(hoveredBtn_ == 2 ? Color(255, 78, 78, 86) : Color(255, 56, 56, 63));
        FillRoundedRectangle(g, &cancelBrush, static_cast<REAL>(rCancel.left), static_cast<REAL>(rCancel.top),
                             static_cast<REAL>(rCancel.right - rCancel.left), static_cast<REAL>(rCancel.bottom - rCancel.top),
                             DpiScaleF(6.0f, dpi_));

        Font* btnFont = FontCache::Instance().Get(L"Microsoft YaHei", DpiScaleF(13.0f, dpi_), FontStyleBold, UnitPixel);
        StringFormat sfC;
        sfC.SetAlignment(StringAlignmentCenter);
        sfC.SetLineAlignment(StringAlignmentCenter);
        SolidBrush btnText(Color(255, 255, 255, 255));
        g.DrawString(L"完成", -1, btnFont,
                     RectF(static_cast<REAL>(rDone.left), static_cast<REAL>(rDone.top),
                           static_cast<REAL>(rDone.right - rDone.left), static_cast<REAL>(rDone.bottom - rDone.top)),
                     &sfC, &btnText);
        g.DrawString(L"取消", -1, btnFont,
                     RectF(static_cast<REAL>(rCancel.left), static_cast<REAL>(rCancel.top),
                           static_cast<REAL>(rCancel.right - rCancel.left), static_cast<REAL>(rCancel.bottom - rCancel.top)),
                     &sfC, &btnText);
    }

    // Fast GDI StretchDIBits for live strip preview (far faster than creating GDI+ bitmaps)
    if (stitcher_.TotalHeight() > 0 && stitcher_.StripCount() > 0 && panelScale_ > 0.0f) {
        int dispW = std::max(1, static_cast<int>(std::lround(stitcher_.Width() * panelScale_)));
        int dispX = pv.left + (pvW - dispW) / 2;

        int savedDC = SaveDC(memDC_);
        IntersectClipRect(memDC_, pv.left, pv.top, pv.right, pv.bottom);
        SetStretchBltMode(memDC_, HALFTONE);
        SetBrushOrgEx(memDC_, 0, 0, nullptr);

        float yCursor = static_cast<float>(pv.top);
        for (size_t i = 0; i < stitcher_.StripCount(); ++i) {
            int rows = stitcher_.StripFilledRows(i);
            if (rows <= 0) continue;
            float nextY = yCursor + static_cast<float>(rows) * panelScale_;
            int dstY = static_cast<int>(std::lround(yCursor));
            int dstH = std::max(1, static_cast<int>(std::lround(nextY)) - dstY);

            BITMAPINFO bmi{};
            bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
            bmi.bmiHeader.biWidth = stitcher_.Width();
            bmi.bmiHeader.biHeight = -rows; // top-down
            bmi.bmiHeader.biPlanes = 1;
            bmi.bmiHeader.biBitCount = 32;
            bmi.bmiHeader.biCompression = BI_RGB;

            StretchDIBits(memDC_, dispX, dstY, dispW, dstH,
                          0, 0, stitcher_.Width(), rows,
                          stitcher_.StripPixels(i), &bmi, DIB_RGB_COLORS, SRCCOPY);
            yCursor = nextY;
        }
        RestoreDC(memDC_, savedDC);

        Gdiplus::Graphics g(memDC_);
        Gdiplus::Pen framePen(Gdiplus::Color(255, 72, 72, 80), 1.0f);
        int dispTotalH = std::min(pvH, static_cast<int>(std::lround(stitcher_.TotalHeight() * panelScale_)));
        g.DrawRectangle(&framePen, dispX, pv.top, dispW, dispTotalH);
    }

    BitBlt(hdc, 0, 0, w, h, memDC_, 0, 0, SRCCOPY);
}

LRESULT CALLBACK ScrollCaptureSession::PanelWndProc(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    ScrollCaptureSession* self = nullptr;
    if (msg == WM_NCCREATE) {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lParam);
        self = static_cast<ScrollCaptureSession*>(cs->lpCreateParams);
        SetWindowLongPtrW(hWnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
    } else {
        self = reinterpret_cast<ScrollCaptureSession*>(GetWindowLongPtrW(hWnd, GWLP_USERDATA));
    }
    if (self) return self->HandleMessage(hWnd, msg, wParam, lParam);
    return DefWindowProcW(hWnd, msg, wParam, lParam);
}

LRESULT ScrollCaptureSession::HandleMessage(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    switch (msg) {
        case WM_PAINT: {
            PAINTSTRUCT ps{};
            HDC hdc = BeginPaint(hWnd, &ps);
            PaintPanel(hWnd, hdc);
            EndPaint(hWnd, &ps);
            return 0;
        }
        case WM_ERASEBKGND:
            return 1;
        case WM_SETCURSOR:
            if (LOWORD(lParam) == HTCLIENT) {
                POINT scr{};
                GetCursorPos(&scr);
                ScreenToClient(hWnd, &scr);
                RECT rDone = DoneButtonRect();
                RECT rCancel = CancelButtonRect();
                if (PtInRect(&rDone, scr) || PtInRect(&rCancel, scr)) {
                    SetCursor(LoadCursorW(nullptr, IDC_HAND));
                } else if (scr.y < DpiScale(52, dpi_)) {
                    SetCursor(LoadCursorW(nullptr, IDC_SIZEALL));
                } else {
                    SetCursor(LoadCursorW(nullptr, IDC_ARROW));
                }
                return TRUE;
            }
            return DefWindowProcW(hWnd, msg, wParam, lParam);
        case WM_TIMER:
            if (wParam == kTimerPoll && active_) {
                PollStep();
            } else if (wParam == kTimerAnim && active_) {
                InvalidateRect(hWnd, nullptr, FALSE);
            }
            return 0;
        case WM_MOUSEMOVE: {
            POINT pt{ static_cast<short>(LOWORD(lParam)), static_cast<short>(HIWORD(lParam)) };
            RECT rDone = DoneButtonRect();
            RECT rCancel = CancelButtonRect();
            int nextHover = 0;
            if (PtInRect(&rDone, pt)) nextHover = 1;
            else if (PtInRect(&rCancel, pt)) nextHover = 2;
            if (nextHover != hoveredBtn_) {
                hoveredBtn_ = nextHover;
                InvalidateRect(hWnd, nullptr, FALSE);
            }
            TRACKMOUSEEVENT tme{ sizeof(tme), TME_LEAVE, hWnd, 0 };
            TrackMouseEvent(&tme);
            return 0;
        }
        case WM_MOUSELEAVE:
            if (hoveredBtn_ != 0) {
                hoveredBtn_ = 0;
                InvalidateRect(hWnd, nullptr, FALSE);
            }
            return 0;
        case WM_LBUTTONDOWN: {
            POINT pt{ static_cast<short>(LOWORD(lParam)), static_cast<short>(HIWORD(lParam)) };
            RECT rDone = DoneButtonRect();
            RECT rCancel = CancelButtonRect();
            if (PtInRect(&rDone, pt)) {
                Finish();
            } else if (PtInRect(&rCancel, pt)) {
                Cancel();
            } else if (pt.y < DpiScale(52, dpi_)) {
                // Allow dragging the floating panel by its header bar
                ReleaseCapture();
                SendMessageW(hWnd, WM_NCLBUTTONDOWN, HTCAPTION, 0);
            }
            return 0;
        }
        case WM_KEYDOWN:
            if (wParam == VK_ESCAPE) Cancel();
            else if (wParam == VK_RETURN) Finish();
            return 0;
        case WM_DESTROY:
            KillTimer(hWnd, kTimerPoll);
            KillTimer(hWnd, kTimerAnim);
            animTimerActive_ = false;
            ReleasePanelBuffer();
            if (hPanel_ == hWnd) hPanel_ = nullptr;
            return 0;
        default:
            return DefWindowProcW(hWnd, msg, wParam, lParam);
    }
}

} // namespace snap
