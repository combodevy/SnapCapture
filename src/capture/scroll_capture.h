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

#include <functional>

#include "capture/scroll_stitcher.h"

namespace snap {

// Manages live scrolling long-capture session: persistent DIBSection capture (zero allocations per poll),
// DPI-aware floating control panel with smooth 60fps timer-driven animation (zero CPU busy-loop),
// and WDA_EXCLUDEFROMCAPTURE so the panel never contaminates frame stitching.
class ScrollCaptureSession {
public:
    using CompleteCallback = std::function<void(HBITMAP finalBmp, int finalW, int finalH)>;
    using CancelCallback = std::function<void()>;

    ~ScrollCaptureSession() { CancelSilent(); }

    bool IsActive() const { return active_; }

    bool Start(const RECT& regionScreen,
               const uint8_t* initialRegionBgra, int initialStride,
               int virtualScreenX, int virtualScreenY, int virtualScreenW, int virtualScreenH,
               CompleteCallback onComplete, CancelCallback onCancel);

    void Finish();
    void Cancel();
    void CancelSilent();

private:
    static LRESULT CALLBACK PanelWndProc(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam);
    LRESULT HandleMessage(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam);

    void PollStep();
    void PaintPanel(HWND hWnd, HDC hdc);
    void ReleaseCaptureBuffer();
    void ReleasePanelBuffer();

    RECT DoneButtonRect() const;
    RECT CancelButtonRect() const;
    RECT PreviewAreaRect() const;

    bool active_ = false;
    HWND hPanel_ = nullptr;
    UINT dpi_ = 96;
    RECT regionScreen_{ 0, 0, 0, 0 };
    int panelW_ = 320;
    int panelH_ = 500;
    int pollMs_ = 90;
    int hoveredBtn_ = 0; // 0=none, 1=done, 2=cancel
    float panelScale_ = -1.0f;
    bool animTimerActive_ = false;

    ScrollStitcher stitcher_;
    ScrollStitcher::StepResult lastStep_{};

    // Persistent 32bpp top-down DIBSection for zero-copy per-poll capture
    HDC capDC_ = nullptr;
    HBITMAP capBmp_ = nullptr;
    HGDIOBJ oldCapBmp_ = nullptr;
    uint8_t* capBgra_ = nullptr;

    // Panel double buffer
    HDC memDC_ = nullptr;
    HBITMAP memBmp_ = nullptr;
    HGDIOBJ oldMemBmp_ = nullptr;
    int memW_ = 0;
    int memH_ = 0;

    CompleteCallback onComplete_;
    CancelCallback onCancel_;
};

} // namespace snap
