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
#include <string>

#include "capture/scroll_stitcher.h"

namespace snap {

// Manages live scrolling long-capture session:
// - Persistent top-down DIBSection capture (zero allocations per poll)
// - Click-through per-pixel-alpha border overlay framing the active capture region (WDA_EXCLUDEFROMCAPTURE)
// - Scoped global Esc keyboard hook so cancel works even when panel is unfocused
// - Dual Manual + Auto-Scroll mode with automatic user-takeover and bottom-of-page detection
// - Pause/Resume & Restart controls
// - Interactive scrollable/fit-toggle live preview well (only paints visible strips, ~0% idle CPU)
// - Deferred Finish/Cancel lifecycle (never destroys HWND synchronously inside WM_LBUTTONDOWN / WM_TIMER)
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

    void RequestFinish();
    void RequestCancel();
    void Finish();
    void Cancel();
    void CancelSilent();
    void BringToFront();

private:
    enum class BtnId {
        None = 0,
        AutoScroll,
        Pause,
        Restart,
        SideCrop,
        ViewMode,
        Cancel,
        Done
    };

    static LRESULT CALLBACK PanelWndProc(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam);
    static LRESULT CALLBACK FrameWndProc(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam);
    static LRESULT CALLBACK ScopedKeyHookProc(int nCode, WPARAM wParam, LPARAM lParam);

    LRESULT HandlePanelMessage(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam);

    void PollStep();
    void AutoScrollTick();
    void ToggleAutoScroll();
    void StopAutoScroll(const wchar_t* reasonBanner = nullptr);
    void TogglePause();
    void RestartCapture();

    void CreateFrameOverlay();
    void DestroyFrameOverlay();
    void UpdateFrameOverlayVisual();
    void UpdatePanelDisplayAffinity();

    void InstallScopedEscHook();
    void RemoveScopedEscHook();

    void PaintPanel(HWND hWnd, HDC hdc);
    void ReleaseCaptureBuffer();
    void ReleasePatchBuffer();
    void ReleasePanelBuffer();
    bool CaptureCleanRegionFrame();
    void PatchPanelOverlapFromUnderlyingWindows(HDC dstDC, const RECT& interScreen);

    RECT HeaderRect() const;
    RECT PreviewAreaRect() const;
    RECT SideCropPillRect() const;
    RECT ViewModePillRect() const;
    RECT AutoScrollButtonRect() const;
    RECT PauseButtonRect() const;
    RECT RestartButtonRect() const;
    RECT CancelButtonRect() const;
    RECT DoneButtonRect() const;
    BtnId HitTestButton(POINT pt) const;

    float ComputePreviewScale(int pvW, int pvH) const;
    int MaxPreviewScrollY(int pvW, int pvH, float scale) const;
    void ClampPreviewScroll(int pvW, int pvH);

    bool active_ = false;
    bool closing_ = false;
    bool inModalMove_ = false;
    HWND hPanel_ = nullptr;
    HWND hFrame_ = nullptr;
    UINT dpi_ = 96;
    RECT regionScreen_{ 0, 0, 0, 0 };
    RECT frameWindowRect_{ 0, 0, 0, 0 };
    int panelW_ = 344;
    int panelH_ = 540;
    int pollMs_ = 85;
    BtnId hoveredBtn_ = BtnId::None;

    // Preview scroll & mode state
    bool previewFitAll_ = false; // false = follow tail (readable width-fit), true = fit whole image
    bool previewFollowTail_ = true;
    int previewScrollY_ = 0; // in rendered preview pixels

    // Session modes & live feedback
    bool paused_ = false;
    bool autoScrolling_ = false;
    bool autoArmed_ = false;
    bool remoteDisplayDetected_ = false;
    bool panelExcludedFromCapture_ = false;
    int autoStallTicks_ = 0;
    int autoMovedTicks_ = 0;
    POINT autoCursorExpected_{ 0, 0 };
    DWORD lastStitchTick_ = 0;
    bool borderFlashActive_ = false;
    std::wstring statusOverride_;
    DWORD statusOverrideExpireTick_ = 0;
    int lastDisplayedStallState_ = 0;

    ScrollStitcher stitcher_;
    ScrollStitcher::StepResult lastStep_{};

    // Persistent 32bpp top-down DIBSection for zero-copy per-poll capture
    HDC capDC_ = nullptr;
    HBITMAP capBmp_ = nullptr;
    HGDIOBJ oldCapBmp_ = nullptr;
    uint8_t* capBgra_ = nullptr;

    // Persistent scratch DIB for PrintWindow overlap patching when WDA_EXCLUDEFROMCAPTURE is disabled
    HDC patchDC_ = nullptr;
    HBITMAP patchBmp_ = nullptr;
    HGDIOBJ oldPatchBmp_ = nullptr;
    int patchW_ = 0;
    int patchH_ = 0;

    // Panel double buffer
    HDC memDC_ = nullptr;
    HBITMAP memBmp_ = nullptr;
    HGDIOBJ oldMemBmp_ = nullptr;
    int memW_ = 0;
    int memH_ = 0;

    // Scoped global Esc hook
    HHOOK hEscHook_ = nullptr;
    bool swallowEscUp_ = false;

    CompleteCallback onComplete_;
    CancelCallback onCancel_;

    static ScrollCaptureSession* s_hookOwner_;
};

} // namespace snap
