#include "capture/scroll_capture.h"
#include "annotation/renderer.h"
#include "app.h"
#include "capture/screen_capture.h"
#include "core/dpi.h"
#include "core/font_cache.h"

#include <dwmapi.h>
#include <gdiplus.h>
#include <tlhelp32.h>

#ifndef PW_RENDERFULLCONTENT
#define PW_RENDERFULLCONTENT 0x00000002
#endif

#include <algorithm>
#include <cmath>
#include <cstring>
#include <cwctype>

namespace snap {

ScrollCaptureSession* ScrollCaptureSession::s_hookOwner_ = nullptr;

namespace {

constexpr UINT_PTR kTimerPoll = 1;
constexpr UINT_PTR kTimerAutoScroll = 2;
constexpr UINT_PTR kTimerFlash = 3;

constexpr UINT WM_APP_FINISH = WM_APP + 11;
constexpr UINT WM_APP_CANCEL = WM_APP + 12;
constexpr UINT WM_APP_RESTART = WM_APP + 13;

void SetWindowCaptureExclusion(HWND hWnd, bool exclude) {
    if (!hWnd) return;
    HMODULE hUser32 = GetModuleHandleW(L"user32.dll");
    if (!hUser32) return;
    using PfnSetAff = BOOL(WINAPI*)(HWND, DWORD);
    FARPROC raw = GetProcAddress(hUser32, "SetWindowDisplayAffinity");
    PfnSetAff fn = nullptr;
    std::memcpy(&fn, &raw, sizeof(fn));
    if (fn) fn(hWnd, exclude ? WDA_EXCLUDEFROMCAPTURE : WDA_NONE);
}

// Detect remote desktop / screen-streaming sessions (UU远程 GameViewer, ToDesk, Sunlogin, AnyDesk,
// TeamViewer, Parsec, RustDesk, Sunshine, Windows RDP) where WDA_EXCLUDEFROMCAPTURE hides windows
// from the user's own screen!
bool IsRemoteOrStreamingDisplay() {
    if (GetSystemMetrics(SM_REMOTESESSION) != 0) return true;

    // Fast window-class check for active remote viewer overlays (e.g. NetEase UU Remote / GameViewer)
    static const wchar_t* kRemoteClasses[] = {
        L"GameViewerPrivacyMonitorWindowClass",
        L"ToDesk_Session_Window",
        L"SunloginClientWnd"
    };
    for (const wchar_t* cls : kRemoteClasses) {
        if (FindWindowW(cls, nullptr) != nullptr) return true;
    }

    // Lightweight running process check for common remote control / streaming hosts
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return false;

    static const wchar_t* kRemoteExes[] = {
        L"gameviewer", L"uuyc", L"todesk", L"sunloginclient", L"oray",
        L"anydesk", L"teamviewer", L"parsecd", L"rustdesk", L"sunshine",
        L"steamlink", L"moonlight"
    };

    PROCESSENTRY32W pe{};
    pe.dwSize = sizeof(pe);
    bool found = false;
    if (Process32FirstW(snap, &pe)) {
        do {
            std::wstring name = pe.szExeFile;
            for (wchar_t& c : name) c = static_cast<wchar_t>(std::towlower(static_cast<wint_t>(c)));
            for (const wchar_t* kw : kRemoteExes) {
                if (name.find(kw) != std::wstring::npos) {
                    found = true;
                    break;
                }
            }
        } while (!found && Process32NextW(snap, &pe));
    }
    CloseHandle(snap);
    return found;
}

void DrawButtonBox(Gdiplus::Graphics& g, const RECT& r, Gdiplus::Color fill, Gdiplus::Color border,
                   const wchar_t* text, Gdiplus::Font* font, Gdiplus::Color textCol, UINT dpi) {
    using namespace Gdiplus;
    REAL x = static_cast<REAL>(r.left);
    REAL y = static_cast<REAL>(r.top);
    REAL w = static_cast<REAL>(r.right - r.left);
    REAL h = static_cast<REAL>(r.bottom - r.top);
    REAL rad = DpiScaleF(6.0f, dpi);

    SolidBrush bg(fill);
    FillRoundedRectangle(g, &bg, x, y, w, h, rad);
    if (border.GetA() > 0) {
        Pen rim(border, 1.0f);
        DrawRoundedRectangle(g, &rim, x, y, w, h, rad);
    }
    StringFormat sf;
    sf.SetAlignment(StringAlignmentCenter);
    sf.SetLineAlignment(StringAlignmentCenter);
    SolidBrush fg(textCol);
    g.DrawString(text, -1, font, RectF(x, y, w, h), &sf, &fg);
}

} // namespace

// ---------- Layout Geometry ----------

RECT ScrollCaptureSession::HeaderRect() const {
    return RECT{ 0, 0, panelW_, DpiScale(60, dpi_) };
}

RECT ScrollCaptureSession::PreviewAreaRect() const {
    int pad = DpiScale(12, dpi_);
    int top = DpiScale(62, dpi_);
    int bottomChrome = DpiScale(94, dpi_); // 2 button rows + spacing + padding
    return RECT{ pad, top, panelW_ - pad, std::max(top + DpiScale(80, dpi_), panelH_ - bottomChrome) };
}

RECT ScrollCaptureSession::ViewModePillRect() const {
    RECT pv = PreviewAreaRect();
    int pw = DpiScale(64, dpi_);
    int ph = DpiScale(22, dpi_);
    int m = DpiScale(6, dpi_);
    return RECT{ pv.right - pw - m, pv.top + m, pv.right - m, pv.top + m + ph };
}

RECT ScrollCaptureSession::SideCropPillRect() const {
    if (!stitcher_.HasStaticSidebars()) return RECT{ 0, 0, 0, 0 };
    RECT vm = ViewModePillRect();
    int pw = DpiScale(54, dpi_);
    int gap = DpiScale(5, dpi_);
    return RECT{ vm.left - gap - pw, vm.top, vm.left - gap, vm.bottom };
}

RECT ScrollCaptureSession::AutoScrollButtonRect() const {
    int pad = DpiScale(12, dpi_);
    int gap = DpiScale(6, dpi_);
    int rowH = DpiScale(30, dpi_);
    int row2H = DpiScale(34, dpi_);
    int y = panelH_ - pad - row2H - DpiScale(8, dpi_) - rowH;
    int availW = panelW_ - pad * 2;
    int w1 = (availW - gap * 2) * 44 / 100;
    return RECT{ pad, y, pad + w1, y + rowH };
}

RECT ScrollCaptureSession::PauseButtonRect() const {
    RECT r1 = AutoScrollButtonRect();
    int pad = DpiScale(12, dpi_);
    int gap = DpiScale(6, dpi_);
    int availW = panelW_ - pad * 2;
    int w2 = (availW - gap * 2) * 30 / 100;
    return RECT{ r1.right + gap, r1.top, r1.right + gap + w2, r1.bottom };
}

RECT ScrollCaptureSession::RestartButtonRect() const {
    RECT r2 = PauseButtonRect();
    int pad = DpiScale(12, dpi_);
    int gap = DpiScale(6, dpi_);
    return RECT{ r2.right + gap, r2.top, panelW_ - pad, r2.bottom };
}

RECT ScrollCaptureSession::CancelButtonRect() const {
    int pad = DpiScale(12, dpi_);
    int gap = DpiScale(8, dpi_);
    int btnH = DpiScale(34, dpi_);
    int by = panelH_ - btnH - pad;
    int availW = panelW_ - pad * 2 - gap;
    int cancelW = availW * 42 / 100;
    return RECT{ pad, by, pad + cancelW, by + btnH };
}

RECT ScrollCaptureSession::DoneButtonRect() const {
    RECT rc = CancelButtonRect();
    int pad = DpiScale(12, dpi_);
    int gap = DpiScale(8, dpi_);
    return RECT{ rc.right + gap, rc.top, panelW_ - pad, rc.bottom };
}

ScrollCaptureSession::BtnId ScrollCaptureSession::HitTestButton(POINT pt) const {
    RECT r;
    r = ViewModePillRect();    if (PtInRect(&r, pt)) return BtnId::ViewMode;
    if (stitcher_.HasStaticSidebars()) {
        r = SideCropPillRect();
        if (PtInRect(&r, pt)) return BtnId::SideCrop;
    }
    r = DoneButtonRect();      if (PtInRect(&r, pt)) return BtnId::Done;
    r = CancelButtonRect();    if (PtInRect(&r, pt)) return BtnId::Cancel;
    r = AutoScrollButtonRect();if (PtInRect(&r, pt)) return BtnId::AutoScroll;
    r = PauseButtonRect();     if (PtInRect(&r, pt)) return BtnId::Pause;
    r = RestartButtonRect();   if (PtInRect(&r, pt)) return BtnId::Restart;
    return BtnId::None;
}

float ScrollCaptureSession::ComputePreviewScale(int pvW, int pvH) const {
    if (stitcher_.Width() <= 0 || stitcher_.TotalHeight() <= 0 || pvW <= 0 || pvH <= 0) {
        return 1.0f;
    }
    int innerW = std::max(1, pvW - DpiScale(10, dpi_)); // leave slim margin for scrollbar
    float fitW = std::min(1.0f, static_cast<float>(innerW) / static_cast<float>(std::max(1, stitcher_.OutputWidth())));
    if (!previewFitAll_) {
        return fitW;
    }
    float fitH = std::min(1.0f, static_cast<float>(pvH) / static_cast<float>(stitcher_.TotalHeight()));
    return std::min(fitW, fitH);
}

int ScrollCaptureSession::MaxPreviewScrollY(int pvW, int pvH, float scale) const {
    (void)pvW;
    int totalDispH = static_cast<int>(std::lround(stitcher_.TotalHeight() * scale));
    return std::max(0, totalDispH - pvH);
}

void ScrollCaptureSession::ClampPreviewScroll(int pvW, int pvH) {
    float sc = ComputePreviewScale(pvW, pvH);
    int maxScroll = MaxPreviewScrollY(pvW, pvH, sc);
    if (previewFitAll_ || maxScroll == 0) {
        previewScrollY_ = 0;
        previewFollowTail_ = true;
    } else if (previewFollowTail_) {
        previewScrollY_ = maxScroll;
    } else {
        previewScrollY_ = std::max(0, std::min(maxScroll, previewScrollY_));
    }
}

// ---------- Buffers & Lifecycle ----------

void ScrollCaptureSession::ReleasePatchBuffer() {
    if (patchDC_) {
        if (oldPatchBmp_) SelectObject(patchDC_, oldPatchBmp_);
        DeleteDC(patchDC_);
        patchDC_ = nullptr;
        oldPatchBmp_ = nullptr;
    }
    if (patchBmp_) {
        DeleteObject(patchBmp_);
        patchBmp_ = nullptr;
    }
    patchW_ = 0;
    patchH_ = 0;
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
    ReleasePatchBuffer();
}

void ScrollCaptureSession::PatchPanelOverlapFromUnderlyingWindows(HDC dstDC, const RECT& interScreen) {
    if (!dstDC) return;
    struct EnumCtx {
        DWORD selfPid;
        RECT inter;
        std::vector<HWND> hwnds;
    } ctx{ GetCurrentProcessId(), interScreen, {} };

    EnumWindows([](HWND hwnd, LPARAM lp) -> BOOL {
        auto* c = reinterpret_cast<EnumCtx*>(lp);
        if (c->hwnds.size() >= 8) return FALSE;
        DWORD pid = 0;
        GetWindowThreadProcessId(hwnd, &pid);
        if (pid == c->selfPid) return TRUE;
        if (!IsWindowVisible(hwnd) || IsIconic(hwnd)) return TRUE;

        DWORD cloaked = 0;
        if (SUCCEEDED(DwmGetWindowAttribute(hwnd, DWMWA_CLOAKED, &cloaked, sizeof(cloaked))) && cloaked != 0) {
            return TRUE;
        }

        RECT wr{};
        if (!GetWindowRect(hwnd, &wr)) return TRUE;
        int ww = wr.right - wr.left;
        int wh = wr.bottom - wr.top;
        if (ww <= 4 || wh <= 4 || ww > 8192 || wh > 8192) return TRUE;

        RECT ov{};
        if (!IntersectRect(&ov, &wr, &c->inter)) return TRUE;

        c->hwnds.push_back(hwnd);

        LONG_PTR exStyle = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
        if ((exStyle & WS_EX_LAYERED) == 0 &&
            wr.left <= c->inter.left && wr.top <= c->inter.top &&
            wr.right >= c->inter.right && wr.bottom >= c->inter.bottom) {
            return FALSE; // Opaque window completely covers interScreen
        }
        return TRUE;
    }, reinterpret_cast<LPARAM>(&ctx));

    if (ctx.hwnds.empty()) return;

    HDC hScr = GetDC(nullptr);
    if (!hScr) return;

    for (auto it = ctx.hwnds.rbegin(); it != ctx.hwnds.rend(); ++it) {
        HWND hwnd = *it;
        RECT wr{};
        if (!GetWindowRect(hwnd, &wr)) continue;
        int ww = wr.right - wr.left;
        int wh = wr.bottom - wr.top;
        if (ww <= 0 || wh <= 0 || ww > 8192 || wh > 8192) continue;

        if (!patchDC_ || !patchBmp_ || patchW_ < ww || patchH_ < wh) {
            ReleasePatchBuffer();
            patchDC_ = CreateCompatibleDC(hScr);
            uint8_t* dummy = nullptr;
            patchBmp_ = CreateTopDownDib32(hScr, ww, wh, &dummy);
            if (!patchDC_ || !patchBmp_) {
                ReleasePatchBuffer();
                break;
            }
            oldPatchBmp_ = SelectObject(patchDC_, patchBmp_);
            patchW_ = ww;
            patchH_ = wh;
        }

        if (PrintWindow(hwnd, patchDC_, PW_RENDERFULLCONTENT)) {
            RECT clip{};
            if (IntersectRect(&clip, &wr, &interScreen)) {
                BitBlt(dstDC,
                       clip.left - regionScreen_.left,
                       clip.top - regionScreen_.top,
                       clip.right - clip.left,
                       clip.bottom - clip.top,
                       patchDC_,
                       clip.left - wr.left,
                       clip.top - wr.top,
                       SRCCOPY);
            }
        }
    }

    ReleaseDC(nullptr, hScr);
}

bool ScrollCaptureSession::CaptureCleanRegionFrame() {
    if (!capDC_ || !capBgra_) return false;
    int rw = regionScreen_.right - regionScreen_.left;
    int rh = regionScreen_.bottom - regionScreen_.top;
    if (rw <= 0 || rh <= 0) return false;

    HDC hScr = GetDC(nullptr);
    if (!hScr) return false;
    BitBlt(capDC_, 0, 0, rw, rh, hScr, regionScreen_.left, regionScreen_.top, SRCCOPY);
    ReleaseDC(nullptr, hScr);

    if (hPanel_ && IsWindowVisible(hPanel_) && !panelExcludedFromCapture_) {
        RECT panelRc{};
        RECT inter{};
        if (GetWindowRect(hPanel_, &panelRc) && IntersectRect(&inter, &panelRc, &regionScreen_)) {
            PatchPanelOverlapFromUnderlyingWindows(capDC_, inter);
        }
    }

    GdiFlush();
    return true;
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

// ---------- Scoped Global Esc Hook ----------

LRESULT CALLBACK ScrollCaptureSession::ScopedKeyHookProc(int nCode, WPARAM wParam, LPARAM lParam) {
    ScrollCaptureSession* self = s_hookOwner_;
    if (nCode >= 0 && self && self->active_ && !self->closing_ && self->hPanel_) {
        const auto* kbd = reinterpret_cast<const KBDLLHOOKSTRUCT*>(lParam);
        if (kbd->vkCode == VK_ESCAPE) {
            if (wParam == WM_KEYDOWN || wParam == WM_SYSKEYDOWN) {
                self->swallowEscUp_ = true;
                PostMessageW(self->hPanel_, WM_APP_CANCEL, 0, 0);
                return 1;
            }
            if ((wParam == WM_KEYUP || wParam == WM_SYSKEYUP) && self->swallowEscUp_) {
                self->swallowEscUp_ = false;
                return 1;
            }
        }
    }
    return CallNextHookEx(self ? self->hEscHook_ : nullptr, nCode, wParam, lParam);
}

void ScrollCaptureSession::InstallScopedEscHook() {
    RemoveScopedEscHook();
    s_hookOwner_ = this;
    swallowEscUp_ = false;
    hEscHook_ = SetWindowsHookExW(WH_KEYBOARD_LL, ScopedKeyHookProc, g_app.hInstance, 0);
}

void ScrollCaptureSession::RemoveScopedEscHook() {
    if (hEscHook_) {
        UnhookWindowsHookEx(hEscHook_);
        hEscHook_ = nullptr;
    }
    if (s_hookOwner_ == this) {
        s_hookOwner_ = nullptr;
    }
    swallowEscUp_ = false;
}

// ---------- Click-Through Visual Capture Border Overlay ----------

LRESULT CALLBACK ScrollCaptureSession::FrameWndProc(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    if (msg == WM_NCHITTEST) return HTTRANSPARENT;
    if (msg == WM_ERASEBKGND) return 1;
    return DefWindowProcW(hWnd, msg, wParam, lParam);
}

void ScrollCaptureSession::CreateFrameOverlay() {
    DestroyFrameOverlay();

    static bool s_frameRegistered = false;
    if (!s_frameRegistered) {
        WNDCLASSEXW wc{};
        wc.cbSize = sizeof(wc);
        wc.lpfnWndProc = FrameWndProc;
        wc.hInstance = g_app.hInstance;
        wc.lpszClassName = kLongFrameClass;
        RegisterClassExW(&wc);
        s_frameRegistered = true;
    }

    int pad = DpiScale(6, dpi_);
    int pillH = DpiScale(26, dpi_);
    RECT mon = GetMonitorRectForScreenRect(regionScreen_);

    // Place pill strictly OUTSIDE regionScreen_ (above top edge) when room exists;
    // when flush with screen top, omit the in-frame pill (hPanel_ already shows full status) so zero pixels enter regionScreen_.
    int topExtra = (regionScreen_.top - pillH - pad >= mon.top) ? (pillH + pad) : pad;
    frameWindowRect_ = RECT{
        regionScreen_.left - pad,
        regionScreen_.top - topExtra,
        regionScreen_.right + pad,
        regionScreen_.bottom + pad
    };

    int fw = frameWindowRect_.right - frameWindowRect_.left;
    int fh = frameWindowRect_.bottom - frameWindowRect_.top;
    if (fw <= 0 || fh <= 0) return;

    hFrame_ = CreateWindowExW(
        WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_TOOLWINDOW | WS_EX_TOPMOST | WS_EX_NOACTIVATE,
        kLongFrameClass,
        L"",
        WS_POPUP,
        frameWindowRect_.left, frameWindowRect_.top, fw, fh,
        nullptr, nullptr, g_app.hInstance, nullptr);

    if (!hFrame_) return;
    // Never set WDA_EXCLUDEFROMCAPTURE on hFrame_: border & pill stay strictly outside regionScreen_,
    // so hFrame_ remains 100% visible on remote desktop / streaming sessions (GameViewer/ToDesk/RDP) too!
    UpdateFrameOverlayVisual();
    ShowWindow(hFrame_, SW_SHOWNOACTIVATE);
}

void ScrollCaptureSession::DestroyFrameOverlay() {
    if (hFrame_) {
        HWND f = hFrame_;
        hFrame_ = nullptr;
        if (IsWindow(f)) DestroyWindow(f);
    }
}

void ScrollCaptureSession::UpdateFrameOverlayVisual() {
    if (!hFrame_ || !IsWindow(hFrame_)) return;
    int fw = frameWindowRect_.right - frameWindowRect_.left;
    int fh = frameWindowRect_.bottom - frameWindowRect_.top;
    if (fw <= 0 || fh <= 0) return;

    HDC hScr = GetDC(nullptr);
    if (!hScr) return;
    HDC memDC = CreateCompatibleDC(hScr);
    uint8_t* bits = nullptr;
    HBITMAP hBmp = CreateTopDownDib32(hScr, fw, fh, &bits);
    if (!memDC || !hBmp || !bits) {
        if (memDC) DeleteDC(memDC);
        if (hBmp) DeleteObject(hBmp);
        ReleaseDC(nullptr, hScr);
        return;
    }

    // Clear completely transparent (premultiplied ARGB 0,0,0,0 -> click-through hole!)
    std::memset(bits, 0, static_cast<size_t>(fw) * static_cast<size_t>(fh) * 4);
    HGDIOBJ old = SelectObject(memDC, hBmp);

    {
        using namespace Gdiplus;
        Graphics g(memDC);
        g.SetSmoothingMode(SmoothingModeAntiAlias);
        g.SetTextRenderingHint(TextRenderingHintAntiAliasGridFit);

        int bx = regionScreen_.left - frameWindowRect_.left;
        int by = regionScreen_.top - frameWindowRect_.top;
        int bw = regionScreen_.right - regionScreen_.left;
        int bh = regionScreen_.bottom - regionScreen_.top;
        float stroke = DpiScaleF(2.5f, dpi_);

        Color frameCol(240, 0, 174, 255); // Default brand blue
        const wchar_t* stateLabel = L"滚动截屏中";
        if (paused_) {
            frameCol = Color(240, 245, 166, 35);
            stateLabel = L"已暂停";
        } else if (lastStep_.status == ScrollStitcher::StepStatus::TooFast && stitcher_.TooFastCount() >= 3) {
            frameCol = Color(240, 245, 166, 35);
            stateLabel = L"滚动过快";
        } else if (borderFlashActive_) {
            frameCol = Color(250, 46, 204, 113);
            stateLabel = autoScrolling_ ? L"自动滚动拼接中" : L"拼接中";
        } else if (autoScrolling_) {
            frameCol = Color(245, 0, 212, 255);
            stateLabel = L"自动滚动中";
        }

        // Crisp outer glow + solid colored border strictly OUTSIDE regionScreen_
        float x1 = static_cast<float>(bx) - stroke * 0.5f - 1.0f;
        float y1 = static_cast<float>(by) - stroke * 0.5f - 1.0f;
        float x2 = static_cast<float>(bx + bw) + stroke * 0.5f + 1.0f;
        float y2 = static_cast<float>(by + bh) + stroke * 0.5f + 1.0f;

        Pen glowPen(Color(75, frameCol.GetR(), frameCol.GetG(), frameCol.GetB()), stroke + 2.0f);
        g.DrawRectangle(&glowPen, x1, y1, std::max(4.0f, x2 - x1), std::max(4.0f, y2 - y1));

        Pen mainPen(frameCol, stroke);
        g.DrawRectangle(&mainPen, x1, y1, std::max(4.0f, x2 - x1), std::max(4.0f, y2 - y1));

        // Compact status pill strictly ABOVE regionScreen_ when space exists (never overlaps captured pixels!)
        REAL ph = DpiScaleF(22.0f, dpi_);
        if (by >= static_cast<int>(ph) + 4) {
            std::wstring pillText = std::wstring(stateLabel) + L"  " +
                                    std::to_wstring(stitcher_.OutputWidth()) + L" × " +
                                    std::to_wstring(stitcher_.TotalHeight()) + L"  |  Esc取消";
            Font* f = FontCache::Instance().Get(L"Microsoft YaHei", DpiScaleF(11.5f, dpi_), FontStyleBold, UnitPixel);
            RectF tb;
            g.MeasureString(pillText.c_str(), -1, f, PointF(0, 0), &tb);
            REAL pw = std::min(static_cast<REAL>(fw - 8), tb.Width + DpiScaleF(22.0f, dpi_));
            REAL px = static_cast<REAL>(std::max(2, bx));
            REAL py = static_cast<REAL>(by) - ph - 3.0f;

            SolidBrush pillBg(Color(225, 18, 20, 26));
            FillRoundedRectangle(g, &pillBg, px, py, pw, ph, ph * 0.5f);
            Pen pillRim(frameCol, 1.2f);
            DrawRoundedRectangle(g, &pillRim, px, py, pw, ph, ph * 0.5f);

            REAL dotR = DpiScaleF(3.5f, dpi_);
            SolidBrush dotBrush(frameCol);
            g.FillEllipse(&dotBrush, px + DpiScaleF(8.0f, dpi_), py + ph * 0.5f - dotR, dotR * 2.0f, dotR * 2.0f);

            StringFormat sf;
            sf.SetAlignment(StringAlignmentNear);
            sf.SetLineAlignment(StringAlignmentCenter);
            sf.SetTrimming(StringTrimmingEllipsisCharacter);
            sf.SetFormatFlags(StringFormatFlagsNoWrap);
            SolidBrush fg(Color(255, 245, 246, 250));
            g.DrawString(pillText.c_str(), -1, f,
                         RectF(px + DpiScaleF(18.0f, dpi_), py, std::max(10.0f, pw - DpiScaleF(22.0f, dpi_)), ph),
                         &sf, &fg);
        }
    }

    // Guarantee zero anti-aliased glow pixels EVER enter regionScreen_
    {
        int bx = std::max(0, static_cast<int>(regionScreen_.left - frameWindowRect_.left));
        int by = std::max(0, static_cast<int>(regionScreen_.top - frameWindowRect_.top));
        int bxEnd = std::min(fw, static_cast<int>(regionScreen_.right - frameWindowRect_.left));
        int byEnd = std::min(fh, static_cast<int>(regionScreen_.bottom - frameWindowRect_.top));
        if (bxEnd > bx && byEnd > by) {
            size_t clearBytes = static_cast<size_t>(bxEnd - bx) * 4;
            for (int y = by; y < byEnd; ++y) {
                std::memset(bits + (static_cast<size_t>(y) * static_cast<size_t>(fw) + static_cast<size_t>(bx)) * 4,
                            0, clearBytes);
            }
        }
    }

    POINT dstPos{ frameWindowRect_.left, frameWindowRect_.top };
    SIZE sz{ fw, fh };
    POINT srcPos{ 0, 0 };
    BLENDFUNCTION bf{};
    bf.BlendOp = AC_SRC_OVER;
    bf.SourceConstantAlpha = 255;
    bf.AlphaFormat = AC_SRC_ALPHA;
    UpdateLayeredWindow(hFrame_, hScr, &dstPos, &sz, memDC, &srcPos, 0, &bf, ULW_ALPHA);

    SelectObject(memDC, old);
    DeleteObject(hBmp);
    DeleteDC(memDC);
    ReleaseDC(nullptr, hScr);
}

// ---------- Session Start ----------

bool ScrollCaptureSession::Start(const RECT& regionScreen,
                                 const uint8_t* initialRegionBgra, int initialStride,
                                 int virtualScreenX, int virtualScreenY,
                                 int virtualScreenW, int virtualScreenH,
                                 CompleteCallback onComplete, CancelCallback onCancel) {
    CancelSilent();

    int rw = regionScreen.right - regionScreen.left;
    int rh = regionScreen.bottom - regionScreen.top;
    if (rw < 40 || rh < 40 || !initialRegionBgra) return false;

    if (!stitcher_.Init(rw, rh, initialRegionBgra, initialStride)) {
        return false;
    }

    regionScreen_ = regionScreen;
    onComplete_ = std::move(onComplete);
    onCancel_ = std::move(onCancel);
    dpi_ = GetDpiForScreenRect(regionScreen);

    // Allocate persistent capture DIBSection once for the entire session
    HDC hScr = GetDC(nullptr);
    if (!hScr) {
        stitcher_.Reset();
        return false;
    }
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

    RECT monRc = GetMonitorRectForScreenRect(regionScreen);
    int monH = monRc.bottom - monRc.top;

    int maxPreviewH = std::max(DpiScale(200, dpi_), std::min(DpiScale(460, dpi_), monH - DpiScale(220, dpi_)));
    int previewH = std::max(DpiScale(180, dpi_), std::min(rh, maxPreviewH));
    panelW_ = DpiScale(344, dpi_);
    panelH_ = previewH + DpiScale(156, dpi_);

    hoveredBtn_ = BtnId::None;
    previewFitAll_ = false;
    previewFollowTail_ = true;
    previewScrollY_ = 0;
    paused_ = false;
    autoScrolling_ = false;
    autoArmed_ = false;
    autoStallTicks_ = 0;
    autoMovedTicks_ = 0;
    lastStitchTick_ = 0;
    borderFlashActive_ = false;
    statusOverride_.clear();
    statusOverrideExpireTick_ = 0;
    lastDisplayedStallState_ = 0;
    lastStep_ = {};
    closing_ = false;
    inModalMove_ = false;

    // Place panel cleanly outside the capture region on the same monitor if possible
    int margin = DpiScale(14, dpi_);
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
        px = std::min(static_cast<int>(monRc.right) - panelW_ - margin, virtualScreenX + virtualScreenW - panelW_ - margin);
        py = std::min(static_cast<int>(monRc.bottom) - panelH_ - margin, virtualScreenY + virtualScreenH - panelH_ - margin);
    }

    remoteDisplayDetected_ = IsRemoteOrStreamingDisplay();
    panelExcludedFromCapture_ = false;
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

    // Only exclude panel from capture when it physically overlaps regionScreen_ on a LOCAL monitor.
    // On remote desktop / streaming sessions (e.g. GameViewer/UU远程/ToDesk/Sunlogin/RDP), NEVER apply
    // WDA_EXCLUDEFROMCAPTURE — otherwise the panel becomes completely invisible to the user!
    UpdatePanelDisplayAffinity();
    CreateFrameOverlay();
    InstallScopedEscHook();

    ShowWindow(hPanel_, SW_SHOWNOACTIVATE);
    pollMs_ = 85;
    SetTimer(hPanel_, kTimerPoll, static_cast<UINT>(pollMs_), nullptr);
    return true;
}

void ScrollCaptureSession::UpdatePanelDisplayAffinity() {
    if (!hPanel_ || !IsWindow(hPanel_)) return;
    RECT panelRc{};
    GetWindowRect(hPanel_, &panelRc);
    RECT inter{};
    bool overlaps = IntersectRect(&inter, &panelRc, &regionScreen_) != FALSE;
    bool wantExclude = overlaps && !remoteDisplayDetected_;
    if (wantExclude != panelExcludedFromCapture_) {
        SetWindowCaptureExclusion(hPanel_, wantExclude);
        panelExcludedFromCapture_ = wantExclude;
    }
}

void ScrollCaptureSession::BringToFront() {
    if (!active_ || !hPanel_ || !IsWindow(hPanel_)) return;
    SetWindowPos(hPanel_, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_SHOWWINDOW);
    if (hFrame_ && IsWindow(hFrame_)) {
        SetWindowPos(hFrame_, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    }
    statusOverride_ = L"长截屏进行中，完成后点击「完成」或按 Esc 取消";
    statusOverrideExpireTick_ = GetTickCount() + 2000;
    InvalidateRect(hPanel_, nullptr, FALSE);
}

// ---------- Controls: Auto-Scroll, Pause, Restart ----------

void ScrollCaptureSession::ToggleAutoScroll() {
    if (!active_ || closing_) return;
    if (autoScrolling_) {
        StopAutoScroll(L"已停止自动滚动，可继续手动滚动");
        return;
    }
    if (paused_) {
        paused_ = false;
    }
    autoScrolling_ = true;
    autoArmed_ = false; // Wait until click's mouse button is released before arming cursor/click detection
    autoStallTicks_ = 0;
    autoMovedTicks_ = 0;

    statusOverride_ = L"正在自动滚动，移动鼠标或点击即可随时接管";
    statusOverrideExpireTick_ = GetTickCount() + 2600;
    if (hPanel_) {
        SetTimer(hPanel_, kTimerAutoScroll, 240, nullptr);
        InvalidateRect(hPanel_, nullptr, FALSE);
    }
    UpdateFrameOverlayVisual();
}

void ScrollCaptureSession::StopAutoScroll(const wchar_t* reasonBanner) {
    if (!autoScrolling_) return;
    autoScrolling_ = false;
    autoArmed_ = false;
    autoStallTicks_ = 0;
    if (hPanel_) KillTimer(hPanel_, kTimerAutoScroll);
    if (reasonBanner && reasonBanner[0]) {
        statusOverride_ = reasonBanner;
        statusOverrideExpireTick_ = GetTickCount() + 2400;
    }
    if (hPanel_) InvalidateRect(hPanel_, nullptr, FALSE);
    UpdateFrameOverlayVisual();
}

void ScrollCaptureSession::AutoScrollTick() {
    if (!active_ || closing_ || !autoScrolling_ || paused_) return;

    if (!autoArmed_) {
        // Wait cleanly for user to release the button click that activated Auto-Scroll
        if ((GetAsyncKeyState(VK_LBUTTON) & 0x8000) != 0) return;
        int rw = regionScreen_.right - regionScreen_.left;
        int rh = regionScreen_.bottom - regionScreen_.top;
        autoCursorExpected_.x = regionScreen_.left + std::max(12, rw / 2);
        autoCursorExpected_.y = regionScreen_.top + std::max(12, rh / 2);
        SetCursorPos(autoCursorExpected_.x, autoCursorExpected_.y);
        GetCursorPos(&autoCursorExpected_);
        autoArmed_ = true;
    }

    // Immediately yield control if user moves mouse or presses any mouse button!
    if ((GetAsyncKeyState(VK_LBUTTON) & 0x8000) != 0 ||
        (GetAsyncKeyState(VK_RBUTTON) & 0x8000) != 0 ||
        (GetAsyncKeyState(VK_MBUTTON) & 0x8000) != 0) {
        StopAutoScroll(L"检测到手动点击，已暂停自动滚动");
        return;
    }

    POINT cur{};
    GetCursorPos(&cur);
    if (std::abs(cur.x - autoCursorExpected_.x) > 28 ||
        std::abs(cur.y - autoCursorExpected_.y) > 28) {
        StopAutoScroll(L"检测到鼠标移动，已切换回手动滚动");
        return;
    }

    // Check if we've reached the bottom (stalled for ~1.8 seconds after dispatching scrolls)
    if (autoMovedTicks_ >= 2 && autoStallTicks_ >= 8) {
        StopAutoScroll(L"似乎已到底部，自动滚动已停止");
        return;
    }

    // Dispatch smooth downward mouse wheel input (-180 = -1.5 notches so small viewports stay well overlapped)
    INPUT inp{};
    inp.type = INPUT_MOUSE;
    inp.mi.dwFlags = MOUSEEVENTF_WHEEL;
    inp.mi.mouseData = static_cast<DWORD>(-180);
    SendInput(1, &inp, sizeof(inp));
    ++autoMovedTicks_;
    ++autoStallTicks_;
}

void ScrollCaptureSession::TogglePause() {
    if (!active_ || closing_) return;
    if (autoScrolling_) StopAutoScroll();
    paused_ = !paused_;
    statusOverride_ = paused_ ? L"已暂停拼接，可自由操作页面后点击继续" : L"已恢复拼接，向下滚动继续";
    statusOverrideExpireTick_ = GetTickCount() + 2000;
    UpdateFrameOverlayVisual();
    if (hPanel_) InvalidateRect(hPanel_, nullptr, FALSE);
}

void ScrollCaptureSession::RestartCapture() {
    if (!active_ || closing_ || !capDC_ || !capBgra_) return;
    if (autoScrolling_) StopAutoScroll();
    paused_ = false;

    int rw = regionScreen_.right - regionScreen_.left;
    int rh = regionScreen_.bottom - regionScreen_.top;
    if (CaptureCleanRegionFrame()) {
        stitcher_.Init(rw, rh, capBgra_, rw * 4);
    }

    previewFollowTail_ = true;
    previewScrollY_ = 0;
    lastStep_ = {};
    lastDisplayedStallState_ = 0;
    statusOverride_ = L"已清空并重新开始捕获当前画面";
    statusOverrideExpireTick_ = GetTickCount() + 2000;
    UpdateFrameOverlayVisual();
    if (hPanel_) InvalidateRect(hPanel_, nullptr, FALSE);
}

// ---------- Polling & Stitching ----------

void ScrollCaptureSession::PollStep() {
    if (!active_ || closing_ || paused_ || !capDC_ || !capBgra_) return;

    int rw = regionScreen_.right - regionScreen_.left;
    if (!CaptureCleanRegionFrame()) return;

    ScrollStitcher::StepResult step = stitcher_.FeedFrame(capBgra_, rw * 4);
    lastStep_ = step;

    if (step.reachedLimit) {
        StopAutoScroll();
        statusOverride_ = L"已达到长图安全高度上限，正在生成预览…";
        statusOverrideExpireTick_ = GetTickCount() + 2000;
        if (hPanel_) InvalidateRect(hPanel_, nullptr, FALSE);
        RequestFinish();
        return;
    }

    // Adaptive polling: 50ms while actively scrolling/stitching, 90ms ready, 140ms when idle for ~2s
    int wantPoll = 90;
    if (step.status == ScrollStitcher::StepStatus::Stitched ||
        step.status == ScrollStitcher::StepStatus::TooFast) {
        wantPoll = 50;
    } else if (stitcher_.StallCount() >= 20 && !autoScrolling_) {
        wantPoll = 140;
    }
    if (wantPoll != pollMs_ && hPanel_) {
        pollMs_ = wantPoll;
        SetTimer(hPanel_, kTimerPoll, static_cast<UINT>(pollMs_), nullptr);
    }

    bool needPanelRepaint = false;
    bool needFrameRepaint = false;

    if (step.appended) {
        autoStallTicks_ = 0;
        lastStitchTick_ = GetTickCount();
        if (!borderFlashActive_) {
            borderFlashActive_ = true;
            if (hPanel_) SetTimer(hPanel_, kTimerFlash, 420, nullptr);
        }
        RECT pv = PreviewAreaRect();
        ClampPreviewScroll(pv.right - pv.left, pv.bottom - pv.top);
        needPanelRepaint = true;
        needFrameRepaint = true;
    } else {
        // Only repaint when visible status transitions (eliminates 11Hz wasted idle GDI+ repaints!)
        int curStallState = 0;
        if (step.status == ScrollStitcher::StepStatus::TooFast && stitcher_.TooFastCount() >= 3) {
            curStallState = 2; // too fast warning
        } else if (stitcher_.StallCount() >= 26 && stitcher_.StitchedFrames() > 0) {
            curStallState = 1; // likely reached bottom
        } else if (!statusOverride_.empty() && GetTickCount() >= statusOverrideExpireTick_) {
            statusOverride_.clear();
            needPanelRepaint = true;
        }
        if (curStallState != lastDisplayedStallState_) {
            lastDisplayedStallState_ = curStallState;
            needPanelRepaint = true;
            needFrameRepaint = true;
        }
    }

    if (needFrameRepaint) UpdateFrameOverlayVisual();
    if (needPanelRepaint && hPanel_) InvalidateRect(hPanel_, nullptr, FALSE);
}

// ---------- Deferred / Safe Finish & Cancel ----------

void ScrollCaptureSession::RequestFinish() {
    if (!active_ || closing_) return;
    closing_ = true;
    if (hPanel_ && IsWindow(hPanel_)) {
        PostMessageW(hPanel_, WM_APP_FINISH, 0, 0);
    } else {
        Finish();
    }
}

void ScrollCaptureSession::RequestCancel() {
    if (!active_ || closing_) return;
    closing_ = true;
    if (hPanel_ && IsWindow(hPanel_)) {
        PostMessageW(hPanel_, WM_APP_CANCEL, 0, 0);
    } else {
        Cancel();
    }
}

void ScrollCaptureSession::Finish() {
    if (!active_) return;
    active_ = false;
    closing_ = true;
    autoScrolling_ = false;

    RemoveScopedEscHook();
    DestroyFrameOverlay();

    if (hPanel_) {
        KillTimer(hPanel_, kTimerPoll);
        KillTimer(hPanel_, kTimerAutoScroll);
        KillTimer(hPanel_, kTimerFlash);
        HWND panel = hPanel_;
        hPanel_ = nullptr;
        if (IsWindow(panel)) DestroyWindow(panel);
    }
    ReleaseCaptureBuffer();
    ReleasePanelBuffer();

    // Zero-extra-copy output directly into a single 32bpp top-down DIBSection!
    int finalW = stitcher_.OutputWidth();
    int finalH = stitcher_.TotalHeight();
    HBITMAP finalBmp = nullptr;
    if (finalW > 0 && finalH > 0 && stitcher_.StripCount() > 0) {
        HDC hScr = GetDC(nullptr);
        if (hScr) {
            uint8_t* dstBits = nullptr;
            finalBmp = CreateTopDownDib32(hScr, finalW, finalH, &dstBits);
            ReleaseDC(nullptr, hScr);
            if (finalBmp && dstBits) {
                if (!stitcher_.ConsumeIntoDib(dstBits, finalW * 4, finalW, finalH)) {
                    DeleteObject(finalBmp);
                    finalBmp = nullptr;
                }
            } else if (finalBmp) {
                DeleteObject(finalBmp);
                finalBmp = nullptr;
            }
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
    closing_ = false;
    autoScrolling_ = false;
    RemoveScopedEscHook();
    DestroyFrameOverlay();
    if (hPanel_) {
        KillTimer(hPanel_, kTimerPoll);
        KillTimer(hPanel_, kTimerAutoScroll);
        KillTimer(hPanel_, kTimerFlash);
        HWND panel = hPanel_;
        hPanel_ = nullptr;
        if (IsWindow(panel)) DestroyWindow(panel);
    }
    ReleaseCaptureBuffer();
    ReleasePanelBuffer();
    stitcher_.Reset();
    onComplete_ = nullptr;
    onCancel_ = nullptr;
}

// ---------- Panel Painting ----------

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
        if (!memDC_ || !memBmp_) {
            ReleasePanelBuffer();
            return;
        }
        oldMemBmp_ = SelectObject(memDC_, memBmp_);
        memW_ = w;
        memH_ = h;
    }

    RECT pv = PreviewAreaRect();
    int pvW = pv.right - pv.left;
    int pvH = pv.bottom - pv.top;
    ClampPreviewScroll(pvW, pvH);
    float scale = ComputePreviewScale(pvW, pvH);

    // 1. Panel chrome & header via GDI+
    {
        using namespace Gdiplus;
        Graphics g(memDC_);
        g.SetSmoothingMode(SmoothingModeAntiAlias);
        g.SetTextRenderingHint(TextRenderingHintClearTypeGridFit);

        SolidBrush bg(Color(255, 24, 25, 30));
        g.FillRectangle(&bg, 0, 0, w, h);

        // Subtle header divider & outer border
        SolidBrush headerBg(Color(255, 30, 31, 38));
        g.FillRectangle(&headerBg, 1, 1, w - 2, DpiScale(58, dpi_));
        Pen divPen(Color(255, 48, 50, 60), 1.0f);
        g.DrawLine(&divPen, 1, DpiScale(58, dpi_), w - 2, DpiScale(58, dpi_));
        Pen outerBorder(Color(255, 66, 68, 78), 1.0f);
        g.DrawRectangle(&outerBorder, 0, 0, w - 1, h - 1);

        int pad = DpiScale(12, dpi_);

        // Live status indicator dot
        Color dotCol(255, 0, 174, 255);
        if (paused_) dotCol = Color(255, 245, 166, 35);
        else if (lastStep_.status == ScrollStitcher::StepStatus::TooFast && stitcher_.TooFastCount() >= 3)
            dotCol = Color(255, 245, 166, 35);
        else if (borderFlashActive_) dotCol = Color(255, 46, 204, 113);
        else if (autoScrolling_) dotCol = Color(255, 0, 212, 255);

        REAL dotSz = DpiScaleF(8.0f, dpi_);
        SolidBrush dotBrush(dotCol);
        g.FillEllipse(&dotBrush, static_cast<REAL>(pad), DpiScaleF(16.0f, dpi_), dotSz, dotSz);

        Font* titleFont = FontCache::Instance().Get(L"Microsoft YaHei", DpiScaleF(14.0f, dpi_), FontStyleBold, UnitPixel);
        SolidBrush white(Color(255, 244, 245, 250));
        g.DrawString(L"滚动长截屏", -1, titleFont,
                     RectF(static_cast<REAL>(pad) + DpiScaleF(14.0f, dpi_), DpiScaleF(9.0f, dpi_),
                           DpiScaleF(120.0f, dpi_), DpiScaleF(22.0f, dpi_)),
                     nullptr, &white);

        // Live dimension badge (W x H px)
        Font* statFont = FontCache::Instance().Get(L"Segoe UI", DpiScaleF(12.5f, dpi_), FontStyleBold, UnitPixel);
        SolidBrush accentBrush(Color(255, 0, 186, 255));
        std::wstring stat = std::to_wstring(stitcher_.OutputWidth()) + L" × " + std::to_wstring(stitcher_.TotalHeight()) + L" px";
        StringFormat sfR;
        sfR.SetAlignment(StringAlignmentFar);
        sfR.SetLineAlignment(StringAlignmentCenter);
        g.DrawString(stat.c_str(), -1, statFont,
                     RectF(static_cast<REAL>(w) - DpiScaleF(170.0f, dpi_), DpiScaleF(9.0f, dpi_),
                           DpiScaleF(158.0f, dpi_), DpiScaleF(22.0f, dpi_)),
                     &sfR, &accentBrush);

        // Status subtitle line
        Font* hintFont = FontCache::Instance().Get(L"Microsoft YaHei", DpiScaleF(11.0f, dpi_), FontStyleRegular, UnitPixel);
        std::wstring hint;
        Color hintCol(255, 162, 166, 178);
        if (!statusOverride_.empty() && GetTickCount() < statusOverrideExpireTick_) {
            hint = statusOverride_;
            hintCol = Color(255, 224, 232, 245);
        } else if (paused_) {
            hint = L"已暂停拼接，点击「继续」恢复";
            hintCol = Color(255, 245, 184, 72);
        } else if (lastStep_.status == ScrollStitcher::StepStatus::TooFast && stitcher_.TooFastCount() >= 3) {
            hint = L"滚动过快未能对齐，请稍慢回拉一点";
            hintCol = Color(255, 245, 184, 72);
        } else if (autoScrolling_) {
            hint = L"自动滚动拼接中… 移开鼠标或点击随时接管";
            hintCol = Color(255, 96, 224, 255);
        } else if (stitcher_.StallCount() >= 26 && stitcher_.StitchedFrames() > 0) {
            hint = L"似乎已到底部，点击「完成」即可保存/复制";
            hintCol = Color(255, 92, 224, 150);
        } else {
            hint = L"向下滚动页面自动拼接，或点击下方「自动滚动」";
        }
        SolidBrush hintBrush(hintCol);
        StringFormat sfL;
        sfL.SetTrimming(StringTrimmingEllipsisCharacter);
        sfL.SetFormatFlags(StringFormatFlagsNoWrap);
        g.DrawString(hint.c_str(), -1, hintFont,
                     RectF(static_cast<REAL>(pad), DpiScaleF(35.0f, dpi_),
                           static_cast<REAL>(w - pad * 2), DpiScaleF(18.0f, dpi_)),
                     &sfL, &hintBrush);

        // Subtle height capacity bar along header bottom
        if (stitcher_.MaxAllowedHeight() > 0) {
            float ratio = std::min(1.0f, static_cast<float>(stitcher_.TotalHeight()) /
                                         static_cast<float>(stitcher_.MaxAllowedHeight()));
            SolidBrush progBg(Color(255, 38, 40, 48));
            g.FillRectangle(&progBg, 1.0f, static_cast<REAL>(DpiScale(57, dpi_)), static_cast<REAL>(w - 2), 2.0f);
            Color barCol = (ratio > 0.85f) ? Color(255, 245, 166, 35) : Color(255, 0, 174, 255);
            SolidBrush progFg(barCol);
            g.FillRectangle(&progFg, 1.0f, static_cast<REAL>(DpiScale(57, dpi_)),
                            std::max(4.0f, static_cast<REAL>(w - 2) * ratio), 2.0f);
        }

        // Preview well background
        SolidBrush pvBg(Color(255, 13, 14, 18));
        FillRoundedRectangle(g, &pvBg, static_cast<REAL>(pv.left), static_cast<REAL>(pv.top),
                             static_cast<REAL>(pvW), static_cast<REAL>(pvH), DpiScaleF(6.0f, dpi_));

        // Row 1 buttons: AutoScroll, Pause/Resume, Restart
        Font* smBtnFont = FontCache::Instance().Get(L"Microsoft YaHei", DpiScaleF(12.0f, dpi_), FontStyleRegular, UnitPixel);
        Font* lgBtnFont = FontCache::Instance().Get(L"Microsoft YaHei", DpiScaleF(13.0f, dpi_), FontStyleBold, UnitPixel);

        Color autoFill = autoScrolling_
            ? (hoveredBtn_ == BtnId::AutoScroll ? Color(255, 0, 194, 245) : Color(255, 0, 162, 224))
            : (hoveredBtn_ == BtnId::AutoScroll ? Color(255, 58, 62, 74) : Color(255, 44, 46, 56));
        DrawButtonBox(g, AutoScrollButtonRect(), autoFill,
                      autoScrolling_ ? Color(255, 110, 226, 255) : Color(255, 68, 70, 82),
                      autoScrolling_ ? L"停止滚动" : L"自动滚动",
                      smBtnFont, Color(255, 255, 255, 255), dpi_);

        Color pauseFill = paused_
            ? (hoveredBtn_ == BtnId::Pause ? Color(255, 232, 164, 42) : Color(255, 208, 142, 30))
            : (hoveredBtn_ == BtnId::Pause ? Color(255, 58, 62, 74) : Color(255, 44, 46, 56));
        DrawButtonBox(g, PauseButtonRect(), pauseFill,
                      paused_ ? Color(255, 255, 205, 100) : Color(255, 68, 70, 82),
                      paused_ ? L"继续" : L"暂停",
                      smBtnFont, Color(255, 255, 255, 255), dpi_);

        Color restartFill = (hoveredBtn_ == BtnId::Restart) ? Color(255, 58, 62, 74) : Color(255, 44, 46, 56);
        DrawButtonBox(g, RestartButtonRect(), restartFill, Color(255, 68, 70, 82),
                      L"重录", smBtnFont, Color(255, 235, 238, 246), dpi_);

        // Row 2 buttons: Cancel, Done
        Color cancelFill = (hoveredBtn_ == BtnId::Cancel) ? Color(255, 80, 62, 68) : Color(255, 56, 56, 65);
        DrawButtonBox(g, CancelButtonRect(), cancelFill, Color(255, 78, 78, 88),
                      L"取消 (Esc)", lgBtnFont, Color(255, 240, 240, 245), dpi_);

        Color doneFill = (hoveredBtn_ == BtnId::Done) ? Color(255, 54, 214, 122) : Color(255, 38, 186, 102);
        DrawButtonBox(g, DoneButtonRect(), doneFill, Color(255, 72, 230, 140),
                      L"完成长截屏", lgBtnFont, Color(255, 255, 255, 255), dpi_);
    }

    // 2. Fast GDI StretchDIBits ONLY for visible strips intersecting preview well!
    if (stitcher_.TotalHeight() > 0 && stitcher_.StripCount() > 0 && scale > 0.0f && pvW > 4 && pvH > 4) {
        const int cropL = stitcher_.CropLeft();
        const int cropR = stitcher_.CropRight();
        const int cropW = std::max(1, cropR - cropL);
        const int padL = stitcher_.PadLeft();
        const int outW = std::max(1, stitcher_.OutputWidth());

        int dispW = std::max(1, static_cast<int>(std::lround(outW * scale)));
        int dispCropXOff = static_cast<int>(std::lround(padL * scale));
        int dispCropW = std::max(1, static_cast<int>(std::lround(cropW * scale)));
        int totalDispH = std::max(1, static_cast<int>(std::lround(stitcher_.TotalHeight() * scale)));
        int maxScroll = MaxPreviewScrollY(pvW, pvH, scale);
        int scrollBarReserve = (maxScroll > 0) ? DpiScale(8, dpi_) : 0;
        int dispX = pv.left + (pvW - scrollBarReserve - dispW) / 2;

        int savedDC = SaveDC(memDC_);
        IntersectClipRect(memDC_, pv.left + 1, pv.top + 1, pv.right - 1, pv.bottom - 1);
        SetStretchBltMode(memDC_, HALFTONE);
        SetBrushOrgEx(memDC_, 0, 0, nullptr);

        float yCursor = static_cast<float>(pv.top - previewScrollY_);
        for (size_t i = 0; i < stitcher_.StripCount(); ++i) {
            int rows = stitcher_.StripFilledRows(i);
            if (rows <= 0) continue;
            float nextY = yCursor + static_cast<float>(rows) * scale;
            int dstY = static_cast<int>(std::lround(yCursor));
            int dstEnd = static_cast<int>(std::lround(nextY));
            int dstH = std::max(1, dstEnd - dstY);

            // Cull strips completely outside the visible preview well!
            if (dstY + dstH >= pv.top && dstY <= pv.bottom) {
                const uint8_t* pixels = stitcher_.StripPixels(i);
                if (pixels) {
                    BITMAPINFO bmi{};
                    bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
                    bmi.bmiHeader.biWidth = stitcher_.Width();
                    bmi.bmiHeader.biHeight = -rows;
                    bmi.bmiHeader.biPlanes = 1;
                    bmi.bmiHeader.biBitCount = 32;
                    bmi.bmiHeader.biCompression = BI_RGB;

                    StretchDIBits(memDC_, dispX + dispCropXOff, dstY, dispCropW, dstH,
                                  cropL, 0, cropW, rows,
                                  pixels, &bmi, DIB_RGB_COLORS, SRCCOPY);
                }
            }
            yCursor = nextY;
            if (dstY > pv.bottom) break;
        }
        RestoreDC(memDC_, savedDC);

        // 3. Preview overlay chrome: slim scrollbar thumb + Fit/Follow toggle pill
        using namespace Gdiplus;
        Graphics g(memDC_);
        g.SetSmoothingMode(SmoothingModeAntiAlias);
        g.SetTextRenderingHint(TextRenderingHintClearTypeGridFit);

        Pen wellRim(Color(255, 58, 60, 70), 1.0f);
        DrawRoundedRectangle(g, &wellRim, static_cast<REAL>(pv.left), static_cast<REAL>(pv.top),
                             static_cast<REAL>(pvW - 1), static_cast<REAL>(pvH - 1), DpiScaleF(6.0f, dpi_));

        if (maxScroll > 0) {
            REAL trackX = static_cast<REAL>(pv.right - DpiScale(6, dpi_));
            REAL trackY = static_cast<REAL>(pv.top + DpiScale(6, dpi_));
            REAL trackH = static_cast<REAL>(std::max(10, pvH - DpiScale(12, dpi_)));
            REAL thumbW = DpiScaleF(4.0f, dpi_);
            REAL thumbH = std::max(DpiScaleF(20.0f, dpi_), trackH * (static_cast<REAL>(pvH) / static_cast<REAL>(totalDispH)));
            REAL t = static_cast<REAL>(previewScrollY_) / static_cast<REAL>(maxScroll);
            REAL thumbY = trackY + (trackH - thumbH) * t;
            SolidBrush thumbBrush(Color(180, 140, 150, 168));
            FillRoundedRectangle(g, &thumbBrush, trackX, thumbY, thumbW, thumbH, thumbW * 0.5f);
        }

        // Toggle pill (top-right of preview well)
        RECT pill = ViewModePillRect();
        Font* pillFont = FontCache::Instance().Get(L"Microsoft YaHei", DpiScaleF(10.5f, dpi_), FontStyleRegular, UnitPixel);
        Color pillFill = (hoveredBtn_ == BtnId::ViewMode) ? Color(235, 42, 46, 58) : Color(195, 20, 22, 28);
        DrawButtonBox(g, pill, pillFill, Color(190, 90, 96, 112),
                      previewFitAll_ ? L"全览模式" : L"跟随底部",
                      pillFont, Color(240, 235, 240, 250), dpi_);

        if (stitcher_.HasStaticSidebars()) {
            RECT cropPill = SideCropPillRect();
            bool active = stitcher_.CropStaticSides();
            Color cropFill = active
                ? ((hoveredBtn_ == BtnId::SideCrop) ? Color(240, 0, 152, 224) : Color(215, 0, 126, 194))
                : ((hoveredBtn_ == BtnId::SideCrop) ? Color(235, 42, 46, 58) : Color(195, 20, 22, 28));
            Color cropBorder = active ? Color(230, 100, 212, 255) : Color(190, 90, 96, 112);
            DrawButtonBox(g, cropPill, cropFill, cropBorder,
                          active ? L"去侧栏" : L"全宽",
                          pillFont, Color(245, 245, 250, 255), dpi_);
        }
    }

    BitBlt(hdc, 0, 0, w, h, memDC_, 0, 0, SRCCOPY);
}

// ---------- Panel Message Loop ----------

LRESULT CALLBACK ScrollCaptureSession::PanelWndProc(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    ScrollCaptureSession* self = nullptr;
    if (msg == WM_NCCREATE) {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lParam);
        self = static_cast<ScrollCaptureSession*>(cs->lpCreateParams);
        SetWindowLongPtrW(hWnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
    } else {
        self = reinterpret_cast<ScrollCaptureSession*>(GetWindowLongPtrW(hWnd, GWLP_USERDATA));
    }
    if (self) return self->HandlePanelMessage(hWnd, msg, wParam, lParam);
    return DefWindowProcW(hWnd, msg, wParam, lParam);
}

LRESULT ScrollCaptureSession::HandlePanelMessage(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam) {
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
                if (HitTestButton(scr) != BtnId::None) {
                    SetCursor(LoadCursorW(nullptr, IDC_HAND));
                } else {
                    RECT hdr = HeaderRect();
                    if (PtInRect(&hdr, scr)) {
                        SetCursor(LoadCursorW(nullptr, IDC_SIZEALL));
                    } else {
                        SetCursor(LoadCursorW(nullptr, IDC_ARROW));
                    }
                }
                return TRUE;
            }
            return DefWindowProcW(hWnd, msg, wParam, lParam);
        case WM_ENTERSIZEMOVE:
            inModalMove_ = true;
            return 0;
        case WM_EXITSIZEMOVE:
            inModalMove_ = false;
            UpdatePanelDisplayAffinity();
            return 0;
        case WM_TIMER:
            if (!active_ || closing_) return 0;
            if (wParam == kTimerPoll) {
                if (!inModalMove_) PollStep();
            } else if (wParam == kTimerAutoScroll) {
                if (!inModalMove_) AutoScrollTick();
            } else if (wParam == kTimerFlash) {
                KillTimer(hWnd, kTimerFlash);
                if (borderFlashActive_ && (GetTickCount() - lastStitchTick_ >= 380)) {
                    borderFlashActive_ = false;
                    UpdateFrameOverlayVisual();
                    InvalidateRect(hWnd, nullptr, FALSE);
                } else if (borderFlashActive_) {
                    SetTimer(hWnd, kTimerFlash, 220, nullptr);
                }
            }
            return 0;
        case WM_APP_FINISH:
            Finish();
            return 0;
        case WM_APP_CANCEL:
            Cancel();
            return 0;
        case WM_APP_RESTART:
            RestartCapture();
            return 0;
        case WM_MOUSEMOVE: {
            POINT pt{ static_cast<short>(LOWORD(lParam)), static_cast<short>(HIWORD(lParam)) };
            BtnId nextHover = HitTestButton(pt);
            if (nextHover != hoveredBtn_) {
                hoveredBtn_ = nextHover;
                InvalidateRect(hWnd, nullptr, FALSE);
            }
            TRACKMOUSEEVENT tme{ sizeof(tme), TME_LEAVE, hWnd, 0 };
            TrackMouseEvent(&tme);
            return 0;
        }
        case WM_MOUSELEAVE:
            if (hoveredBtn_ != BtnId::None) {
                hoveredBtn_ = BtnId::None;
                InvalidateRect(hWnd, nullptr, FALSE);
            }
            return 0;
        case WM_MOUSEWHEEL: {
            // Allow scrolling through the live stitched preview well smoothly
            RECT pv = PreviewAreaRect();
            int pvW = pv.right - pv.left;
            int pvH = pv.bottom - pv.top;
            float sc = ComputePreviewScale(pvW, pvH);
            int maxScroll = MaxPreviewScrollY(pvW, pvH, sc);
            if (!previewFitAll_ && maxScroll > 0) {
                int delta = GET_WHEEL_DELTA_WPARAM(wParam);
                int step = DpiScale(64, dpi_);
                previewScrollY_ -= (delta > 0 ? step : -step);
                if (previewScrollY_ >= maxScroll) {
                    previewScrollY_ = maxScroll;
                    previewFollowTail_ = true;
                } else {
                    previewScrollY_ = std::max(0, previewScrollY_);
                    previewFollowTail_ = false;
                }
                InvalidateRect(hWnd, nullptr, FALSE);
            }
            return 0;
        }
        case WM_LBUTTONDOWN: {
            POINT pt{ static_cast<short>(LOWORD(lParam)), static_cast<short>(HIWORD(lParam)) };
            BtnId hit = HitTestButton(pt);
            switch (hit) {
                case BtnId::Done:
                    RequestFinish();
                    return 0;
                case BtnId::Cancel:
                    RequestCancel();
                    return 0;
                case BtnId::AutoScroll:
                    ToggleAutoScroll();
                    return 0;
                case BtnId::Pause:
                    TogglePause();
                    return 0;
                case BtnId::Restart:
                    PostMessageW(hWnd, WM_APP_RESTART, 0, 0);
                    return 0;
                case BtnId::SideCrop: {
                    stitcher_.SetCropStaticSides(!stitcher_.CropStaticSides());
                    RECT pv = PreviewAreaRect();
                    ClampPreviewScroll(pv.right - pv.left, pv.bottom - pv.top);
                    UpdateFrameOverlayVisual();
                    InvalidateRect(hWnd, nullptr, FALSE);
                    return 0;
                }
                case BtnId::ViewMode: {
                    previewFitAll_ = !previewFitAll_;
                    previewFollowTail_ = true;
                    RECT pv = PreviewAreaRect();
                    ClampPreviewScroll(pv.right - pv.left, pv.bottom - pv.top);
                    InvalidateRect(hWnd, nullptr, FALSE);
                    return 0;
                }
                case BtnId::None: {
                    RECT hdr = HeaderRect();
                    if (PtInRect(&hdr, pt)) {
                        ReleaseCapture();
                        SendMessageW(hWnd, WM_NCLBUTTONDOWN, HTCAPTION, 0);
                    }
                    return 0;
                }
            }
            return 0;
        }
        case WM_KEYDOWN:
            if (wParam == VK_ESCAPE) RequestCancel();
            else if (wParam == VK_RETURN) RequestFinish();
            else if (wParam == VK_SPACE) TogglePause();
            else if (wParam == 'A') ToggleAutoScroll();
            else if (wParam == 'R') PostMessageW(hWnd, WM_APP_RESTART, 0, 0);
            return 0;
        case WM_DESTROY:
            KillTimer(hWnd, kTimerPoll);
            KillTimer(hWnd, kTimerAutoScroll);
            KillTimer(hWnd, kTimerFlash);
            ReleasePanelBuffer();
            if (hPanel_ == hWnd) hPanel_ = nullptr;
            return 0;
        default:
            return DefWindowProcW(hWnd, msg, wParam, lParam);
    }
}

} // namespace snap
