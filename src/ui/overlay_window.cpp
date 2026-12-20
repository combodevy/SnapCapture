#include "ui/overlay_window.h"
#include "annotation/mosaic.h"
#include "annotation/renderer.h"
#include "annotation/shapes.h"
#include "app.h"
#include "capture/clipboard_io.h"
#include "capture/screen_capture.h"
#include "capture/scroll_capture.h"
#include "core/config.h"
#include "core/dpi.h"
#include "core/font_cache.h"
#include "core/utf16_text.h"
#include "system/hotkey.h"
#include "ui/pin_window.h"
#include "ui/settings_window.h"
#include "ui/toolbar_layout.h"

#include <commdlg.h>
#include <gdiplus.h>
#include <imm.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <memory>
#include <string>
#include <vector>

namespace snap {

namespace {

constexpr UINT_PTR kTimerCaret = 1;
constexpr UINT_PTR kTimerToolbarAnim = 2;
constexpr UINT_PTR kTimerColorFeedback = 3;
constexpr DWORD kToolbarAnimMs = 150;
constexpr int kMinSelectionSize = 5;

enum class ResizeHandle {
    None = 0,
    TL, T, TR, R, BR, B, BL, L, Move
};

bool PromptForColor(HWND hWnd, uint32_t& inOutArgb) {
    COLORREF cust[16]{};
    for (int i = 0; i < 16; ++i) cust[i] = static_cast<COLORREF>(g_config.dialog_colors[i]);

    Gdiplus::Color cur(inOutArgb);
    CHOOSECOLORW cc{};
    cc.lStructSize = sizeof(cc);
    cc.hwndOwner = hWnd;
    cc.lpCustColors = cust;
    cc.rgbResult = RGB(cur.GetR(), cur.GetG(), cur.GetB());
    cc.Flags = CC_FULLOPEN | CC_RGBINIT;

    if (ChooseColorW(&cc) == TRUE) {
        for (int i = 0; i < 16; ++i) g_config.dialog_colors[i] = static_cast<uint32_t>(cust[i]);
        inOutArgb = Gdiplus::Color(255, GetRValue(cc.rgbResult), GetGValue(cc.rgbResult), GetBValue(cc.rgbResult)).GetValue();
        SaveConfig();
        return true;
    }
    return false;
}

bool PromptForFont(HWND hWnd, std::wstring& outFamily, int& outSize, int& outStyle) {
    LOGFONTW lf{};
    HDC hdc = GetDC(hWnd);
    int dpiY = hdc ? GetDeviceCaps(hdc, LOGPIXELSY) : 96;
    if (hdc) ReleaseDC(hWnd, hdc);

    lf.lfHeight = -MulDiv(outSize, dpiY, 72);
    wcsncpy_s(lf.lfFaceName, LF_FACESIZE, outFamily.c_str(), _TRUNCATE);
    lf.lfCharSet = DEFAULT_CHARSET;
    lf.lfWeight = (outStyle & Gdiplus::FontStyleBold) ? FW_BOLD : FW_NORMAL;
    lf.lfItalic = (outStyle & Gdiplus::FontStyleItalic) ? TRUE : FALSE;

    CHOOSEFONTW cf{};
    cf.lStructSize = sizeof(cf);
    cf.hwndOwner = hWnd;
    cf.lpLogFont = &lf;
    cf.iPointSize = outSize * 10;
    cf.Flags = CF_SCREENFONTS | CF_INITTOLOGFONTSTRUCT;

    if (ChooseFontW(&cf) == TRUE) {
        outFamily = lf.lfFaceName;
        outSize = std::max(8, std::min(120, cf.iPointSize / 10));
        outStyle = Gdiplus::FontStyleRegular;
        if (lf.lfWeight >= FW_BOLD) outStyle |= Gdiplus::FontStyleBold;
        if (lf.lfItalic) outStyle |= Gdiplus::FontStyleItalic;
        return true;
    }
    return false;
}

std::wstring ReadClipboardText(HWND owner) {
    std::wstring res;
    if (!OpenClipboard(owner)) return res;
    HANDLE hData = GetClipboardData(CF_UNICODETEXT);
    if (hData) {
        const wchar_t* ptr = static_cast<const wchar_t*>(GlobalLock(hData));
        if (ptr) {
            res = ptr;
            GlobalUnlock(hData);
        }
    }
    CloseClipboard();
    // Normalize CRLF -> LF and strip control chars except newline
    std::wstring clean;
    clean.reserve(res.size());
    for (wchar_t c : res) {
        if (c == L'\r') continue;
        if (c == L'\n' || c >= 32) clean.push_back(c);
    }
    return clean;
}

class OverlaySession {
public:
    HWND hWnd = nullptr;
    FrozenScreen screen;
    MosaicEngine mosaic;
    ScrollCaptureSession scrollSession;

    // Selection state (overlay coordinates)
    RECT selection{ 0, 0, 0, 0 };
    bool selectionDone = false;
    bool isSelecting = false;
    bool isResizing = false;
    bool isPossibleClick = false;
    ResizeHandle activeHandle = ResizeHandle::None;
    POINT startPos{ 0, 0 };
    POINT dragStartPos{ 0, 0 };
    RECT dragStartRect{ 0, 0, 0, 0 };

    // Window hover detection
    RECT detectedWindowRect{ 0, 0, 0, 0 };
    bool hasDetectedWindow = false;

    // Cursor & loupe state
    POINT lastMousePt{ -10000, -10000 };
    bool hasMousePos = false;
    std::wstring copiedHexFeedback;
    DWORD copiedHexExpireTick = 0;

    // Annotation state
    AnnotationMode annotationMode = AnnotationMode::None;
    std::vector<DrawingShape> shapes;
    ShapeHistory history;
    int selectedIndex = -1;

    bool isDrawingShape = false;
    DrawingShape tempShape{};

    // Generic shape drag (move any selected shape)
    bool isDraggingShape = false;
    POINT shapeDragLastPt{ 0, 0 };
    std::vector<DrawingShape> preTransformSnapshot;
    bool shapeMovedDuringDrag = false;

    // Text rotate / resize state
    bool isRotatingText = false;
    float initialMouseAngle = 0.0f;
    float initialTextAngle = 0.0f;
    bool isResizingText = false;
    float fixedOppositeX = 0.0f;
    float fixedOppositeY = 0.0f;
    float initialScreenDirX = 0.0f;
    float initialScreenDirY = 0.0f;
    float diagonalLocalLength = 0.0f;

    // Active inline text editing state
    bool isEditingText = false;
    int editingOrigIndex = -1; // >=0 when editing an existing shape (Esc restores cleanly!)
    std::wstring editingText;
    bool editingSelectAll = false;
    int editingCaretIndex = 0;
    POINT editTextPos{ 0, 0 };
    float editAngle = 0.0f;
    float editScale = 1.0f;
    bool isDraggingEditingText = false;
    POINT editingDragOffset{ 0, 0 };
    RECT lastEditInvalidRect{ 0, 0, 0, 0 };

    // IME inline composition state
    bool imeComposing = false;
    std::wstring imeComposition;
    int imeCaretInComp = 0;
    float editCaretScreenX = 0.0f;
    float editCaretScreenY = 0.0f;

    // Tool defaults
    uint32_t currentColor = 0xFFE74C3Cu;
    int currentThickness = 4;
    int currentHighlighterThickness = 22;
    int currentStepDiameter = 28;
    int activeCustomSlotIndex = 0;
    int currentFontSize = 24;
    std::wstring currentFontFamily = L"Microsoft YaHei";
    int currentFontStyle = 0;

    // Round radius hover-typing state
    bool isHoveringRoundRadius = false;
    std::wstring editingRoundRadiusStr;

    // Mosaic UI state
    int mosaicShapeMode = 0; // 0 = brush, 1 = rect
    int mosaicSliderDrag = 0; // 0 = none, 1 = brush, 2 = quality
    RECT draggingSliderTrack{ 0, 0, 0, 0 };
    RECT draggingSliderStrip{ 0, 0, 0, 0 };
    bool showMosaicCursor = false;
    POINT mosaicCursorPt{ 0, 0 };
    bool circleOnBuffer = false;
    RECT circleLastRect{ 0, 0, 0, 0 };

    // Toolbar UI state
    int hoveredButtonIndex = -1;
    DWORD toolbarAnimStart = 0;

    // Long capture preview state
    bool longPreviewActive = false;
    HBITMAP longFinalHbmp = nullptr;
    std::unique_ptr<Gdiplus::Bitmap> longViewBmp;
    int longFinalW = 0;
    int longFinalH = 0;

    // Frame paint clip
    RECT paintRect{ 0, 0, 0, 0 };

    // ---------- Helpers ----------

    UINT ActiveUiDpi() const {
        POINT pt = selectionDone
            ? POINT{ (selection.left + selection.right) / 2 + screen.ScreenX(),
                     (selection.top + selection.bottom) / 2 + screen.ScreenY() }
            : POINT{ lastMousePt.x + screen.ScreenX(), lastMousePt.y + screen.ScreenY() };
        return GetDpiForScreenPoint(pt);
    }

    RECT ActiveMonitorBoundsOverlay() const {
        RECT refScreen = selectionDone
            ? RECT{ selection.left + screen.ScreenX(), selection.top + screen.ScreenY(),
                    selection.right + screen.ScreenX(), selection.bottom + screen.ScreenY() }
            : RECT{ lastMousePt.x + screen.ScreenX(), lastMousePt.y + screen.ScreenY(),
                    lastMousePt.x + screen.ScreenX() + 1, lastMousePt.y + screen.ScreenY() + 1 };
        RECT mon = GetMonitorRectForScreenRect(refScreen);
        return RECT{
            std::max(0L, mon.left - screen.ScreenX()),
            std::max(0L, mon.top - screen.ScreenY()),
            std::min(static_cast<LONG>(screen.Width()), mon.right - screen.ScreenX()),
            std::min(static_cast<LONG>(screen.Height()), mon.bottom - screen.ScreenY())
        };
    }

    const DrawingShape* SelectedShape() const {
        if (selectedIndex >= 0 && selectedIndex < static_cast<int>(shapes.size())) {
            return &shapes[static_cast<size_t>(selectedIndex)];
        }
        return nullptr;
    }

    DrawingShape* SelectedShape() {
        if (selectedIndex >= 0 && selectedIndex < static_cast<int>(shapes.size())) {
            return &shapes[static_cast<size_t>(selectedIndex)];
        }
        return nullptr;
    }

    ToolbarLayout BuildMainLayout() const {
        SubToolbarKind subKind = longPreviewActive
            ? SubToolbarKind::None
            : ResolveSubToolbarKind(annotationMode, isEditingText, SelectedShape());
        return ComputeToolbarLayout(selection, ActiveMonitorBoundsOverlay(), ActiveUiDpi(),
                                    longPreviewActive, subKind != SubToolbarKind::None,
                                    history.CanUndo(), history.CanRedo());
    }

    SubToolbarLayout BuildSubLayout(const ToolbarLayout& mainLayout) const {
        if (longPreviewActive) return SubToolbarLayout{};
        SubToolbarKind subKind = ResolveSubToolbarKind(annotationMode, isEditingText, SelectedShape());
        return ComputeSubToolbarLayout(mainLayout, subKind, mosaicShapeMode);
    }

    RECT MosaicCursorRect(POINT pt) const {
        int r = g_config.mosaic_brush / 2 + 8;
        return RECT{ pt.x - r, pt.y - r, pt.x + r, pt.y + r };
    }

    void StartToolbarSlideIn() {
        toolbarAnimStart = GetTickCount();
        if (hWnd) SetTimer(hWnd, kTimerToolbarAnim, 16, nullptr);
    }

    void StopToolbarSlideIn() {
        toolbarAnimStart = 0;
        if (hWnd) KillTimer(hWnd, kTimerToolbarAnim);
    }

    void ResetEditingTextState() {
        isEditingText = false;
        editingOrigIndex = -1;
        editingText.clear();
        editingSelectAll = false;
        editingCaretIndex = 0;
        isDraggingEditingText = false;
        imeComposing = false;
        imeComposition.clear();
        imeCaretInComp = 0;
        if (hWnd) KillTimer(hWnd, kTimerCaret);
    }

    void BeginEditingNewText(POINT pt) {
        isEditingText = true;
        editingOrigIndex = -1;
        editingText.clear();
        editingSelectAll = false;
        editingCaretIndex = 0;
        editTextPos = pt;
        editAngle = 0.0f;
        editScale = 1.0f;
        imeComposing = false;
        imeComposition.clear();
        imeCaretInComp = 0;
        if (hWnd) SetTimer(hWnd, kTimerCaret, 500, nullptr);
    }

    bool CommitEditingText() {
        if (!isEditingText) return false;
        if (editingText.empty()) {
            // If user cleared an existing text box completely, delete it with undo support
            if (editingOrigIndex >= 0 && editingOrigIndex < static_cast<int>(shapes.size())) {
                history.RecordBeforeChange(shapes);
                shapes.erase(shapes.begin() + editingOrigIndex);
                selectedIndex = -1;
            }
            ResetEditingTextState();
            return false;
        }

        DrawingShape textShape;
        textShape.type = ShapeType::Text;
        textShape.start = editTextPos;
        textShape.end = editTextPos;
        textShape.color = currentColor;
        textShape.thickness = currentThickness;
        textShape.text = editingText;
        textShape.angle = editAngle;
        textShape.scale = editScale;
        textShape.fontSize = currentFontSize;
        textShape.fontFamily = currentFontFamily;
        textShape.fontStyle = currentFontStyle;

        // Measure immediately using double buffer DC so export matches preview 1:1
        {
            HDC hBorrowed = nullptr;
            HDC hDC = screen.DoubleBufferDC();
            if (!hDC) {
                hBorrowed = GetDC(nullptr);
                hDC = hBorrowed;
            }
            if (hDC) {
                Gdiplus::Graphics g(hDC);
                EnsureTextShapeMeasured(g, textShape);
            }
            if (hBorrowed) ReleaseDC(nullptr, hBorrowed);
        }

        history.RecordBeforeChange(shapes);
        if (editingOrigIndex >= 0 && editingOrigIndex < static_cast<int>(shapes.size())) {
            shapes[static_cast<size_t>(editingOrigIndex)] = std::move(textShape);
            selectedIndex = editingOrigIndex;
        } else {
            shapes.push_back(std::move(textShape));
            selectedIndex = static_cast<int>(shapes.size()) - 1;
        }

        ResetEditingTextState();
        return true;
    }

    void ResetSessionData() {
        selection = { 0, 0, 0, 0 };
        selectionDone = false;
        isSelecting = false;
        isResizing = false;
        isPossibleClick = false;
        activeHandle = ResizeHandle::None;
        hasDetectedWindow = false;
        annotationMode = AnnotationMode::None;
        shapes.clear();
        history.Clear();
        selectedIndex = -1;
        isDrawingShape = false;
        isDraggingShape = false;
        isRotatingText = false;
        isResizingText = false;
        ResetEditingTextState();
        isHoveringRoundRadius = false;
        editingRoundRadiusStr.clear();
        mosaicShapeMode = 0;
        mosaicSliderDrag = 0;
        showMosaicCursor = false;
        circleOnBuffer = false;
        hoveredButtonIndex = -1;
        StopToolbarSlideIn();
        scrollSession.CancelSilent();
        longPreviewActive = false;
        longViewBmp.reset();
        if (longFinalHbmp) {
            DeleteObject(longFinalHbmp);
            longFinalHbmp = nullptr;
        }
        longFinalW = longFinalH = 0;
        copiedHexFeedback.clear();
        copiedHexExpireTick = 0;
    }

    ResizeHandle HitTestSelectionHandle(POINT pt) const {
        if (!selectionDone || longPreviewActive) return ResizeHandle::None;
        int hw = DpiScale(7, ActiveUiDpi());
        RECT r = selection;
        auto inHandle = [&](int hx, int hy) {
            return pt.x >= hx - hw && pt.x <= hx + hw && pt.y >= hy - hw && pt.y <= hy + hw;
        };
        if (inHandle(r.left, r.top))     return ResizeHandle::TL;
        if (inHandle(r.right, r.top))    return ResizeHandle::TR;
        if (inHandle(r.right, r.bottom)) return ResizeHandle::BR;
        if (inHandle(r.left, r.bottom))  return ResizeHandle::BL;

        int cx = (r.left + r.right) / 2;
        int cy = (r.top + r.bottom) / 2;
        if (inHandle(cx, r.top))    return ResizeHandle::T;
        if (inHandle(r.right, cy))  return ResizeHandle::R;
        if (inHandle(cx, r.bottom)) return ResizeHandle::B;
        if (inHandle(r.left, cy))   return ResizeHandle::L;

        if (PtInRect(&r, pt)) return ResizeHandle::Move;
        return ResizeHandle::None;
    }

    bool IsPointInEditingText(POINT pt, float& outW, float& outH) const {
        if (!isEditingText) return false;
        HDC hDC = screen.DoubleBufferDC();
        HDC borrowed = nullptr;
        if (!hDC) {
            borrowed = GetDC(hWnd);
            hDC = borrowed;
        }
        {
            Gdiplus::Graphics g(hDC);
            Gdiplus::Font* pFont = FontCache::Instance().Get(
                currentFontFamily.c_str(), static_cast<Gdiplus::REAL>(currentFontSize),
                static_cast<Gdiplus::FontStyle>(currentFontStyle));
            std::wstring txt = editingText.empty() ? L" " : editingText;
            Gdiplus::RectF b;
            g.MeasureString(txt.c_str(), -1, pFont, Gdiplus::PointF(0, 0), &b);
            outW = std::max(b.Width, 40.0f);
            outH = std::max(b.Height, 20.0f);
        }
        if (borrowed) ReleaseDC(hWnd, borrowed);

        float cx = editTextPos.x + outW * 0.5f;
        float cy = editTextPos.y + outH * 0.5f;
        float dx = pt.x - cx;
        float dy = pt.y - cy;
        float rad = -editAngle * 3.14159265f / 180.0f;
        float scaleSafe = std::max(0.05f, editScale);
        float lx = (dx * std::cos(rad) - dy * std::sin(rad)) / scaleSafe;
        float ly = (dx * std::sin(rad) + dy * std::cos(rad)) / scaleSafe;
        return lx >= -outW * 0.5f - 10.0f && lx <= outW * 0.5f + 10.0f &&
               ly >= -outH * 0.5f - 8.0f && ly <= outH * 0.5f + 8.0f;
    }

    void UpdateImeComposition(LPARAM lParam) {
        HIMC hIMC = ImmGetContext(hWnd);
        if (!hIMC) return;
        if (lParam & GCS_COMPSTR) {
            LONG bytes = ImmGetCompositionStringW(hIMC, GCS_COMPSTR, nullptr, 0);
            if (bytes > 0) {
                std::vector<wchar_t> buf(static_cast<size_t>(bytes / sizeof(wchar_t)) + 2, L'\0');
                LONG copied = ImmGetCompositionStringW(hIMC, GCS_COMPSTR, buf.data(), static_cast<DWORD>(bytes));
                if (copied > 0) imeComposition.assign(buf.data(), static_cast<size_t>(copied / sizeof(wchar_t)));
                else imeComposition.clear();
            } else {
                imeComposition.clear();
            }
        }
        if (lParam & GCS_CURSORPOS) {
            LONG pos = ImmGetCompositionStringW(hIMC, GCS_CURSORPOS, nullptr, 0);
            imeCaretInComp = std::max(0, std::min(static_cast<int>(imeComposition.size()), static_cast<int>(pos)));
        }
        ImmReleaseContext(hWnd, hIMC);
    }

    void UpdateImeWindowPosition() {
        HIMC hIMC = ImmGetContext(hWnd);
        if (!hIMC) return;
        COMPOSITIONFORM cf{};
        cf.dwStyle = CFS_POINT;
        cf.ptCurrentPos.x = static_cast<LONG>(editCaretScreenX);
        cf.ptCurrentPos.y = static_cast<LONG>(editCaretScreenY);
        ImmSetCompositionWindow(hIMC, &cf);
        ImmReleaseContext(hWnd, hIMC);
    }

    HBITMAP ProduceFinalBitmap(bool& outOwned) {
        CommitEditingText();
        selectedIndex = -1;
        if (longPreviewActive && longFinalHbmp) {
            outOwned = false;
            return longFinalHbmp;
        }
        outOwned = true;
        return screen.CropWithAnnotations(selection, shapes, &mosaic);
    }

    void DoConfirm() {
        bool owned = false;
        HBITMAP hBmp = ProduceFinalBitmap(owned);
        if (hBmp) {
            FinalizeCaptureOutput(hWnd, hBmp, false, nullptr);
            if (owned) DeleteObject(hBmp);
        }
        SendMessageW(hWnd, WM_CLOSE, 0, 0);
    }

    void DoSaveAs() {
        bool owned = false;
        HBITMAP hBmp = ProduceFinalBitmap(owned);
        if (hBmp) {
            FinalizeCaptureOutput(hWnd, hBmp, true, nullptr);
            if (owned) DeleteObject(hBmp);
        }
        SendMessageW(hWnd, WM_CLOSE, 0, 0);
    }

    void DoPin() {
        if (!selectionDone) return;
        bool owned = false;
        HBITMAP hBmp = ProduceFinalBitmap(owned);
        if (!hBmp) return;

        POINT screenTopLeft{
            selection.left + screen.ScreenX(),
            selection.top + screen.ScreenY()
        };
        bool takeOwnership = owned;
        if (!owned && longPreviewActive && hBmp == longFinalHbmp) {
            // Transfer ownership of longFinalHbmp cleanly to PinWindow
            longFinalHbmp = nullptr;
            takeOwnership = true;
        }
        if (!CreatePinWindow(hBmp, screenTopLeft, takeOwnership) && takeOwnership) {
            DeleteObject(hBmp);
        }
        SendMessageW(hWnd, WM_CLOSE, 0, 0);
    }

    void EnterScrollCapture() {
        if (!selectionDone || scrollSession.IsActive() || longPreviewActive) return;
        int x1 = std::max(0L, std::min(selection.left, selection.right));
        int y1 = std::max(0L, std::min(selection.top, selection.bottom));
        int x2 = std::min(static_cast<LONG>(screen.Width()), std::max(selection.left, selection.right));
        int y2 = std::min(static_cast<LONG>(screen.Height()), std::max(selection.top, selection.bottom));
        int rw = x2 - x1;
        int rh = y2 - y1;
        if (rw < 60 || rh < 60) return;

        CommitEditingText();
        selectedIndex = -1;

        RECT regionScreen{
            x1 + screen.ScreenX(),
            y1 + screen.ScreenY(),
            x2 + screen.ScreenX(),
            y2 + screen.ScreenY()
        };

        const uint8_t* initPtr = screen.SourceBgra() +
                                 static_cast<size_t>(y1) * static_cast<size_t>(screen.SourceStride()) +
                                 static_cast<size_t>(x1) * 4;

        ShowWindow(hWnd, SW_HIDE);
        bool started = scrollSession.Start(
            regionScreen, initPtr, screen.SourceStride(),
            screen.ScreenX(), screen.ScreenY(), screen.Width(), screen.Height(),
            [this](HBITMAP finalBmp, int finalW, int finalH) {
                OnScrollComplete(finalBmp, finalW, finalH);
            },
            [this]() {
                OnScrollCancel();
            });

        if (!started) {
            ShowWindow(hWnd, SW_SHOW);
            SetForegroundWindow(hWnd);
            InvalidateRect(hWnd, nullptr, FALSE);
        }
    }

    void OnScrollComplete(HBITMAP finalBmp, int finalW, int finalH) {
        if (!finalBmp || finalW <= 0 || finalH <= 0) {
            if (finalBmp) DeleteObject(finalBmp);
            OnScrollCancel();
            return;
        }

        if (longFinalHbmp) DeleteObject(longFinalHbmp);
        longFinalHbmp = finalBmp;
        longFinalW = finalW;
        longFinalH = finalH;

        // Build fitted high-quality preview bitmap centered on the active monitor
        RECT mon = ActiveMonitorBoundsOverlay();
        UINT dpi = ActiveUiDpi();
        int maxW = std::max(120, static_cast<int>(mon.right - mon.left) - DpiScale(160, dpi));
        int maxH = std::max(120, static_cast<int>(mon.bottom - mon.top) - DpiScale(180, dpi));
        double scale = std::min(1.0, std::min(static_cast<double>(maxW) / finalW,
                                              static_cast<double>(maxH) / finalH));
        scale = std::max(0.02, scale);
        int vw = std::max(1, static_cast<int>(std::lround(finalW * scale)));
        int vh = std::max(1, static_cast<int>(std::lround(finalH * scale)));

        std::unique_ptr<Gdiplus::Bitmap> srcGdi(Gdiplus::Bitmap::FromHBITMAP(finalBmp, nullptr));
        std::unique_ptr<Gdiplus::Bitmap> view(new Gdiplus::Bitmap(vw, vh, PixelFormat32bppARGB));
        if (srcGdi && view && srcGdi->GetLastStatus() == Gdiplus::Ok && view->GetLastStatus() == Gdiplus::Ok) {
            Gdiplus::Graphics gv(view.get());
            gv.SetInterpolationMode(Gdiplus::InterpolationModeHighQualityBicubic);
            gv.DrawImage(srcGdi.get(), Gdiplus::Rect(0, 0, vw, vh), 0, 0, finalW, finalH, Gdiplus::UnitPixel);
            longViewBmp = std::move(view);
        }

        int vx = mon.left + ((mon.right - mon.left) - vw) / 2;
        int vy = static_cast<int>(mon.top) +
                 std::max(DpiScale(36, dpi), static_cast<int>((mon.bottom - mon.top) - vh - DpiScale(60, dpi)) / 2);
        selection = RECT{ vx, vy, vx + vw, vy + vh };
        longPreviewActive = true;
        annotationMode = AnnotationMode::None;
        selectedIndex = -1;
        shapes.clear();
        history.Clear();

        if (hWnd) {
            ShowWindow(hWnd, SW_SHOW);
            SetForegroundWindow(hWnd);
            StartToolbarSlideIn();
            InvalidateRect(hWnd, nullptr, FALSE);
        }
    }

    void OnScrollCancel() {
        if (hWnd) {
            ShowWindow(hWnd, SW_SHOW);
            SetForegroundWindow(hWnd);
            InvalidateRect(hWnd, nullptr, FALSE);
        }
    }

    void ToggleAnnotationMode(AnnotationMode mode) {
        CommitEditingText();
        selectedIndex = -1;
        annotationMode = (annotationMode == mode) ? AnnotationMode::None : mode;
        if (annotationMode == AnnotationMode::Mosaic && selectionDone) {
            POINT origin{};
            mosaic.GetBrush(selection, g_config.mosaic_block, g_config.mosaic_style, origin);
        }
        InvalidateRect(hWnd, nullptr, FALSE);
    }

    void HandleToolbarAction(ToolAction act) {
        switch (act) {
            case ToolAction::Rect:        ToggleAnnotationMode(AnnotationMode::Rectangle); break;
            case ToolAction::Circle:      ToggleAnnotationMode(AnnotationMode::Circle); break;
            case ToolAction::Arrow:       ToggleAnnotationMode(AnnotationMode::Arrow); break;
            case ToolAction::Pencil:      ToggleAnnotationMode(AnnotationMode::Pencil); break;
            case ToolAction::Highlighter: ToggleAnnotationMode(AnnotationMode::Highlighter); break;
            case ToolAction::Mosaic:      ToggleAnnotationMode(AnnotationMode::Mosaic); break;
            case ToolAction::Step:        ToggleAnnotationMode(AnnotationMode::Step); break;
            case ToolAction::Text:        ToggleAnnotationMode(AnnotationMode::Text); break;
            case ToolAction::LongCapture: EnterScrollCapture(); break;
            case ToolAction::Pin:         DoPin(); break;
            case ToolAction::Undo:
                selectedIndex = -1;
                if (isEditingText) {
                    ResetEditingTextState();
                } else {
                    history.Undo(shapes);
                }
                InvalidateRect(hWnd, nullptr, FALSE);
                break;
            case ToolAction::Redo:
                selectedIndex = -1;
                history.Redo(shapes);
                InvalidateRect(hWnd, nullptr, FALSE);
                break;
            case ToolAction::Save:    DoSaveAs(); break;
            case ToolAction::Cancel:  SendMessageW(hWnd, WM_CLOSE, 0, 0); break;
            case ToolAction::Confirm: DoConfirm(); break;
            default: break;
        }
    }

    // ---------- Rendering ----------

    void DrawToolbarIcon(Gdiplus::Graphics& g, ToolAction act, const RECT& r, Gdiplus::Color col, UINT dpi) const {
        using namespace Gdiplus;
        REAL s = static_cast<REAL>(dpi) / 96.0f;
        REAL cx = (r.left + r.right) * 0.5f;
        REAL cy = (r.top + r.bottom) * 0.5f;

        Pen p(col, 1.6f * s);
        p.SetStartCap(LineCapRound);
        p.SetEndCap(LineCapRound);
        p.SetLineJoin(LineJoinRound);

        switch (act) {
            case ToolAction::Rect:
                DrawRoundedRectangle(g, &p, cx - 8.0f * s, cy - 5.8f * s, 16.0f * s, 11.6f * s, 2.5f * s);
                break;
            case ToolAction::Circle:
                g.DrawEllipse(&p, cx - 6.8f * s, cy - 6.8f * s, 13.6f * s, 13.6f * s);
                break;
            case ToolAction::Arrow:
                g.DrawLine(&p, cx - 7.5f * s, cy + 7.5f * s, cx + 6.8f * s, cy - 6.8f * s);
                g.DrawLine(&p, cx + 6.8f * s, cy - 6.8f * s, cx - 0.5f * s, cy - 6.8f * s);
                g.DrawLine(&p, cx + 6.8f * s, cy - 6.8f * s, cx + 6.8f * s, cy + 0.5f * s);
                break;
            case ToolAction::Pencil:
                g.DrawLine(&p, cx + 7.5f * s, cy - 4.2f * s, cx - 2.5f * s, cy + 5.8f * s);
                g.DrawLine(&p, cx + 4.2f * s, cy - 7.5f * s, cx - 5.8f * s, cy + 2.5f * s);
                g.DrawLine(&p, cx + 7.5f * s, cy - 4.2f * s, cx + 4.2f * s, cy - 7.5f * s);
                g.DrawLine(&p, cx - 2.5f * s, cy + 5.8f * s, cx - 5.8f * s, cy + 2.5f * s);
                g.DrawLine(&p, cx - 2.5f * s, cy + 5.8f * s, cx - 7.2f * s, cy + 7.2f * s);
                g.DrawLine(&p, cx - 5.8f * s, cy + 2.5f * s, cx - 7.2f * s, cy + 7.2f * s);
                break;
            case ToolAction::Highlighter: {
                // Chisel-tip highlighter marker + highlight bar
                Pen hiBar(Color(150, col.GetR(), col.GetG(), col.GetB()), 3.0f * s);
                hiBar.SetStartCap(LineCapRound);
                hiBar.SetEndCap(LineCapRound);
                g.DrawLine(&hiBar, cx - 7.5f * s, cy + 7.2f * s, cx + 7.5f * s, cy + 7.2f * s);
                PointF body[4] = {
                    PointF(cx + 2.0f * s, cy - 8.0f * s),
                    PointF(cx + 7.0f * s, cy - 3.0f * s),
                    PointF(cx - 1.5f * s, cy + 5.2f * s),
                    PointF(cx - 6.5f * s, cy + 0.2f * s)
                };
                g.DrawPolygon(&p, body, 4);
                g.DrawLine(&p, cx - 6.5f * s, cy + 0.2f * s, cx - 7.5f * s, cy + 4.8f * s);
                g.DrawLine(&p, cx - 1.5f * s, cy + 5.2f * s, cx - 7.5f * s, cy + 4.8f * s);
                break;
            }
            case ToolAction::Mosaic: {
                SolidBrush mb(col);
                REAL ms = 4.6f * s;
                REAL x0 = cx - 6.9f * s, y0 = cy - 6.9f * s;
                g.FillRectangle(&mb, x0, y0, ms, ms);
                g.FillRectangle(&mb, x0 + 2 * ms, y0, ms, ms);
                g.FillRectangle(&mb, x0 + ms, y0 + ms, ms, ms);
                g.FillRectangle(&mb, x0, y0 + 2 * ms, ms, ms);
                g.FillRectangle(&mb, x0 + 2 * ms, y0 + 2 * ms, ms, ms);
                break;
            }
            case ToolAction::Step: {
                // Circled "1" badge icon
                g.DrawEllipse(&p, cx - 7.2f * s, cy - 7.2f * s, 14.4f * s, 14.4f * s);
                Font* f = FontCache::Instance().Get(L"Segoe UI", 10.5f * s, FontStyleBold, UnitPixel);
                StringFormat sf;
                sf.SetAlignment(StringAlignmentCenter);
                sf.SetLineAlignment(StringAlignmentCenter);
                SolidBrush b(col);
                g.DrawString(L"1", -1, f, RectF(cx - 7.0f * s, cy - 7.0f * s, 14.0f * s, 14.5f * s), &sf, &b);
                break;
            }
            case ToolAction::Text:
                g.DrawLine(&p, cx - 6.0f * s, cy - 5.2f * s, cx + 6.0f * s, cy - 5.2f * s);
                g.DrawLine(&p, cx, cy - 5.2f * s, cx, cy + 6.8f * s);
                break;
            case ToolAction::LongCapture:
                DrawRoundedRectangle(g, &p, cx - 5.8f * s, cy - 8.2f * s, 11.6f * s, 10.6f * s, 1.8f * s);
                g.DrawLine(&p, cx - 3.0f * s, cy - 5.0f * s, cx + 3.0f * s, cy - 5.0f * s);
                g.DrawLine(&p, cx - 3.0f * s, cy - 2.2f * s, cx + 3.0f * s, cy - 2.2f * s);
                g.DrawLine(&p, cx, cy + 3.5f * s, cx, cy + 8.4f * s);
                g.DrawLine(&p, cx - 3.2f * s, cy + 5.2f * s, cx, cy + 8.4f * s);
                g.DrawLine(&p, cx + 3.2f * s, cy + 5.2f * s, cx, cy + 8.4f * s);
                break;
            case ToolAction::Pin: {
                // Tilted pushpin icon
                g.DrawLine(&p, cx - 1.5f * s, cy - 7.5f * s, cx + 7.5f * s, cy + 1.5f * s);
                g.DrawLine(&p, cx + 1.2f * s, cy - 4.8f * s, cx - 3.2f * s, cy - 0.4f * s);
                g.DrawLine(&p, cx + 4.8f * s, cy - 1.2f * s, cx + 0.4f * s, cy + 3.2f * s);
                g.DrawLine(&p, cx - 5.5f * s, cy - 2.5f * s, cx + 2.5f * s, cy + 5.5f * s);
                g.DrawLine(&p, cx - 1.8f * s, cy + 1.8f * s, cx - 7.4f * s, cy + 7.4f * s);
                break;
            }
            case ToolAction::Undo: {
                Pen up(col, 1.8f * s);
                up.SetStartCap(LineCapRound);
                up.SetEndCap(LineCapRound);
                g.DrawArc(&up, cx - 6.5f * s, cy - 5.0f * s, 13.0f * s, 12.0f * s, 210.0f, 220.0f);
                g.DrawLine(&up, cx - 5.8f * s, cy - 2.2f * s, cx - 6.2f * s, cy - 6.8f * s);
                g.DrawLine(&up, cx - 5.8f * s, cy - 2.2f * s, cx - 1.5f * s, cy - 2.5f * s);
                break;
            }
            case ToolAction::Redo: {
                Pen rp(col, 1.8f * s);
                rp.SetStartCap(LineCapRound);
                rp.SetEndCap(LineCapRound);
                g.DrawArc(&rp, cx - 6.5f * s, cy - 5.0f * s, 13.0f * s, 12.0f * s, -30.0f, -220.0f);
                g.DrawLine(&rp, cx + 5.8f * s, cy - 2.2f * s, cx + 6.2f * s, cy - 6.8f * s);
                g.DrawLine(&rp, cx + 5.8f * s, cy - 2.2f * s, cx + 1.5f * s, cy - 2.5f * s);
                break;
            }
            case ToolAction::Save:
                g.DrawLine(&p, cx, cy - 7.4f * s, cx, cy + 2.2f * s);
                g.DrawLine(&p, cx, cy + 2.2f * s, cx - 4.0f * s, cy - 1.8f * s);
                g.DrawLine(&p, cx, cy + 2.2f * s, cx + 4.0f * s, cy - 1.8f * s);
                g.DrawLine(&p, cx - 7.2f * s, cy + 4.2f * s, cx - 7.2f * s, cy + 7.4f * s);
                g.DrawLine(&p, cx - 7.2f * s, cy + 7.4f * s, cx + 7.2f * s, cy + 7.4f * s);
                g.DrawLine(&p, cx + 7.2f * s, cy + 7.4f * s, cx + 7.2f * s, cy + 4.2f * s);
                break;
            case ToolAction::Cancel:
                g.DrawLine(&p, cx - 5.8f * s, cy - 5.8f * s, cx + 5.8f * s, cy + 5.8f * s);
                g.DrawLine(&p, cx + 5.8f * s, cy - 5.8f * s, cx - 5.8f * s, cy + 5.8f * s);
                break;
            case ToolAction::Confirm:
                g.DrawLine(&p, cx - 6.8f * s, cy + 0.4f * s, cx - 2.0f * s, cy + 5.2f * s);
                g.DrawLine(&p, cx - 2.0f * s, cy + 5.2f * s, cx + 6.8f * s, cy - 4.8f * s);
                break;
            default:
                break;
        }
    }

    void DrawSubChip(Gdiplus::Graphics& g, const RECT& r, bool active, const wchar_t* text, UINT dpi) const {
        using namespace Gdiplus;
        SolidBrush bg(active ? Color(255, 0, 174, 255) : Color(255, 58, 58, 66));
        FillRoundedRectangle(g, &bg, static_cast<REAL>(r.left), static_cast<REAL>(r.top),
                             static_cast<REAL>(r.right - r.left), static_cast<REAL>(r.bottom - r.top),
                             DpiScaleF(4.0f, dpi));
        Font* f = FontCache::Instance().Get(L"Microsoft YaHei", DpiScaleF(11.0f, dpi), FontStyleRegular, UnitPixel);
        StringFormat sf;
        sf.SetAlignment(StringAlignmentCenter);
        sf.SetLineAlignment(StringAlignmentCenter);
        SolidBrush fg(Color(255, 255, 255, 255));
        g.DrawString(text, -1, f,
                     RectF(static_cast<REAL>(r.left), static_cast<REAL>(r.top),
                           static_cast<REAL>(r.right - r.left), static_cast<REAL>(r.bottom - r.top)),
                     &sf, &fg);
    }

    void DrawSubSlider(Gdiplus::Graphics& g, const RECT& lblRect, const RECT& trackRect,
                       const wchar_t* label, int value, int minVal, int maxVal, bool active, UINT dpi) const {
        using namespace Gdiplus;
        Font* f = FontCache::Instance().Get(L"Microsoft YaHei", DpiScaleF(11.0f, dpi), FontStyleRegular, UnitPixel);
        StringFormat sfL;
        sfL.SetAlignment(StringAlignmentNear);
        sfL.SetLineAlignment(StringAlignmentCenter);
        SolidBrush lblBrush(Color(255, 175, 175, 184));
        g.DrawString(label, -1, f,
                     RectF(static_cast<REAL>(lblRect.left), static_cast<REAL>(lblRect.top),
                           static_cast<REAL>(lblRect.right - lblRect.left), static_cast<REAL>(lblRect.bottom - lblRect.top)),
                     &sfL, &lblBrush);

        REAL tx = static_cast<REAL>(trackRect.left);
        REAL ty = static_cast<REAL>(trackRect.top);
        REAL tw = static_cast<REAL>(trackRect.right - trackRect.left);
        REAL th = static_cast<REAL>(std::max(3L, trackRect.bottom - trackRect.top));
        REAL cy = (trackRect.top + trackRect.bottom) * 0.5f;

        SolidBrush trackBg(Color(255, 72, 72, 80));
        FillRoundedRectangle(g, &trackBg, tx, ty, tw, th, th * 0.5f);

        REAL t = (maxVal > minVal) ? static_cast<REAL>(value - minVal) / static_cast<REAL>(maxVal - minVal) : 0.0f;
        t = std::max(0.0f, std::min(1.0f, t));
        REAL fillW = std::max(th, tw * t);
        SolidBrush fillBrush(Color(255, 0, 174, 255));
        FillRoundedRectangle(g, &fillBrush, tx, ty, fillW, th, th * 0.5f);

        REAL thumbR = DpiScaleF(active ? 7.0f : 5.5f, dpi);
        REAL thumbX = tx + tw * t;
        SolidBrush thumbFill(Color(255, 248, 248, 252));
        g.FillEllipse(&thumbFill, thumbX - thumbR, cy - thumbR, thumbR * 2.0f, thumbR * 2.0f);
        Pen thumbRing(Color(255, 0, 174, 255), DpiScaleF(1.6f, dpi));
        g.DrawEllipse(&thumbRing, thumbX - thumbR, cy - thumbR, thumbR * 2.0f, thumbR * 2.0f);

        Font* vf = FontCache::Instance().Get(L"Segoe UI", DpiScaleF(11.0f, dpi), FontStyleBold, UnitPixel);
        SolidBrush vBrush(Color(255, 240, 240, 246));
        std::wstring vStr = std::to_wstring(value);
        g.DrawString(vStr.c_str(), -1, vf,
                     RectF(static_cast<REAL>(trackRect.right) + DpiScaleF(7.0f, dpi),
                           static_cast<REAL>(lblRect.top), DpiScaleF(30.0f, dpi),
                           static_cast<REAL>(lblRect.bottom - lblRect.top)),
                     &sfL, &vBrush);
    }

    // Precision magnifier + live pixel color picker
    void DrawLoupe(HDC hMemDC, Gdiplus::Graphics& g) const {
        if (!hasMousePos) return;
        bool showLoupe = (!selectionDone || isSelecting || (isResizing && activeHandle != ResizeHandle::Move));
        if (!showLoupe) return;

        POINT pt = lastMousePt;
        if (pt.x < 0 || pt.y < 0 || pt.x >= screen.Width() || pt.y >= screen.Height()) return;

        UINT dpi = GetDpiForScreenPoint(POINT{ pt.x + screen.ScreenX(), pt.y + screen.ScreenY() });
        RECT mon = ActiveMonitorBoundsOverlay();
        auto S = [&](int px) { return DpiScale(px, dpi); };

        constexpr int kGridW = 15;
        constexpr int kGridH = 11;
        int cellPx = std::max(6, S(9));
        int magW = kGridW * cellPx;
        int magH = kGridH * cellPx;
        int infoH = S(54);
        int cardW = magW + S(4);
        int cardH = magH + infoH + S(4);
        int offset = S(20);

        int lx = pt.x + offset;
        int ly = pt.y + offset;
        if (lx + cardW > mon.right - S(6))  lx = pt.x - cardW - offset;
        if (ly + cardH > mon.bottom - S(6)) ly = pt.y - cardH - offset;
        if (lx < mon.left + S(4)) lx = mon.left + S(4);
        if (ly < mon.top + S(4))  ly = mon.top + S(4);

        using namespace Gdiplus;
        // Card shadow + container
        SolidBrush shadow(Color(90, 0, 0, 0));
        FillRoundedRectangle(g, &shadow, static_cast<REAL>(lx + 2), static_cast<REAL>(ly + 3),
                             static_cast<REAL>(cardW), static_cast<REAL>(cardH), DpiScaleF(8.0f, dpi));
        SolidBrush bg(Color(242, 20, 20, 24));
        FillRoundedRectangle(g, &bg, static_cast<REAL>(lx), static_cast<REAL>(ly),
                             static_cast<REAL>(cardW), static_cast<REAL>(cardH), DpiScaleF(7.0f, dpi));

        // Magnified pixel grid via crisp nearest-neighbor StretchBlt directly from frozen DIB
        int gx = lx + S(2);
        int gy = ly + S(2);
        int srcX = pt.x - kGridW / 2;
        int srcY = pt.y - kGridH / 2;
        // Clamp safe source rectangle and fill out-of-bounds dark
        SolidBrush darkBg(Color(255, 12, 12, 14));
        g.FillRectangle(&darkBg, gx, gy, magW, magH);

        int sx0 = std::max(0, srcX);
        int sy0 = std::max(0, srcY);
        int sx1 = std::min(screen.Width(), srcX + kGridW);
        int sy1 = std::min(screen.Height(), srcY + kGridH);
        if (sx1 > sx0 && sy1 > sy0) {
            int dx = gx + (sx0 - srcX) * cellPx;
            int dy = gy + (sy0 - srcY) * cellPx;
            int dw = (sx1 - sx0) * cellPx;
            int dh = (sy1 - sy0) * cellPx;
            g.Flush(FlushIntentionSync);
            SetStretchBltMode(hMemDC, COLORONCOLOR);
            StretchBlt(hMemDC, dx, dy, dw, dh, screen.SourceDC(), sx0, sy0, sx1 - sx0, sy1 - sy0, SRCCOPY);
        }

        // Subtle pixel grid + brand blue center pixel crosshair
        Pen gridPen(Color(45, 255, 255, 255), 1.0f);
        for (int ix = 1; ix < kGridW; ++ix) {
            g.DrawLine(&gridPen, gx + ix * cellPx, gy, gx + ix * cellPx, gy + magH);
        }
        for (int iy = 1; iy < kGridH; ++iy) {
            g.DrawLine(&gridPen, gx, gy + iy * cellPx, gx + magW, gy + iy * cellPx);
        }

        int centerBoxX = gx + (kGridW / 2) * cellPx;
        int centerBoxY = gy + (kGridH / 2) * cellPx;
        Pen crossLine(Color(150, 0, 174, 255), 1.2f);
        g.DrawLine(&crossLine, gx, centerBoxY + cellPx / 2, centerBoxX, centerBoxY + cellPx / 2);
        g.DrawLine(&crossLine, centerBoxX + cellPx, centerBoxY + cellPx / 2, gx + magW, centerBoxY + cellPx / 2);
        g.DrawLine(&crossLine, centerBoxX + cellPx / 2, gy, centerBoxX + cellPx / 2, centerBoxY);
        g.DrawLine(&crossLine, centerBoxX + cellPx / 2, centerBoxY + cellPx, centerBoxX + cellPx / 2, gy + magH);

        Pen centerPen(Color(255, 0, 174, 255), DpiScaleF(1.8f, dpi));
        g.DrawRectangle(&centerPen, centerBoxX, centerBoxY, cellPx, cellPx);

        // Read center pixel color O(1)
        uint8_t r = 0, gr = 0, b = 0;
        screen.GetPixelRgb(pt.x, pt.y, r, gr, b);

        wchar_t hexBuf[16] = {};
        swprintf_s(hexBuf, L"#%02X%02X%02X", r, gr, b);
        wchar_t infoLine1[64] = {};
        if (isSelecting || isResizing) {
            int sw = std::abs(selection.right - selection.left);
            int sh = std::abs(selection.bottom - selection.top);
            swprintf_s(infoLine1, L"%d × %d  (%d,%d)", sw, sh, pt.x + screen.ScreenX(), pt.y + screen.ScreenY());
        } else {
            swprintf_s(infoLine1, L"POS (%d, %d)", pt.x + screen.ScreenX(), pt.y + screen.ScreenY());
        }

        int iy = gy + magH + S(5);
        int swSz = S(14);
        SolidBrush swatch(Color(255, r, gr, b));
        FillRoundedRectangle(g, &swatch, static_cast<REAL>(gx + S(6)), static_cast<REAL>(iy + S(2)),
                             static_cast<REAL>(swSz), static_cast<REAL>(swSz), DpiScaleF(3.0f, dpi));
        Pen swatchRim(Color(200, 255, 255, 255), 1.0f);
        DrawRoundedRectangle(g, &swatchRim, static_cast<REAL>(gx + S(6)), static_cast<REAL>(iy + S(2)),
                             static_cast<REAL>(swSz), static_cast<REAL>(swSz), DpiScaleF(3.0f, dpi));

        Font* monoFont = FontCache::Instance().Get(L"Consolas", DpiScaleF(11.0f, dpi), FontStyleBold, UnitPixel);
        Font* smallFont = FontCache::Instance().Get(L"Microsoft YaHei", DpiScaleF(10.0f, dpi), FontStyleRegular, UnitPixel);
        SolidBrush whiteBrush(Color(255, 240, 242, 248));
        SolidBrush subBrush(Color(255, 165, 168, 178));

        g.SetTextRenderingHint(TextRenderingHintClearTypeGridFit);
        g.DrawString(hexBuf, -1, monoFont, PointF(static_cast<REAL>(gx + S(25)), static_cast<REAL>(iy + S(1))), &whiteBrush);
        g.DrawString(infoLine1, -1, smallFont, PointF(static_cast<REAL>(gx + S(6)), static_cast<REAL>(iy + S(20))), &subBrush);

        if (!copiedHexFeedback.empty() && GetTickCount() < copiedHexExpireTick) {
            SolidBrush okBrush(Color(255, 46, 204, 113));
            std::wstring msg = L"已复制 " + copiedHexFeedback;
            g.DrawString(msg.c_str(), -1, smallFont, PointF(static_cast<REAL>(gx + S(6)), static_cast<REAL>(iy + S(35))), &okBrush);
        } else {
            wchar_t rgbBuf[48] = {};
            swprintf_s(rgbBuf, L"RGB(%u,%u,%u)  C复制", r, gr, b);
            g.DrawString(rgbBuf, -1, smallFont, PointF(static_cast<REAL>(gx + S(6)), static_cast<REAL>(iy + S(35))), &subBrush);
        }

        Pen outerRim(Color(255, 68, 70, 78), 1.0f);
        DrawRoundedRectangle(g, &outerRim, static_cast<REAL>(lx), static_cast<REAL>(ly),
                             static_cast<REAL>(cardW - 1), static_cast<REAL>(cardH - 1), DpiScaleF(7.0f, dpi));
    }

    void DrawOverlay(HDC hdc) {
        if (!screen.IsValid()) return;
        int w = screen.Width();
        int h = screen.Height();
        HDC hMemDC = screen.DoubleBufferDC();

        RECT pr = paintRect;
        pr.left = std::max(0L, pr.left);
        pr.top = std::max(0L, pr.top);
        pr.right = std::min(static_cast<LONG>(w), pr.right);
        pr.bottom = std::min(static_cast<LONG>(h), pr.bottom);
        if (pr.right <= pr.left || pr.bottom <= pr.top) return;

        // 1. Copy pre-darkened screen background for dirty rect only
        BitBlt(hMemDC, pr.left, pr.top, pr.right - pr.left, pr.bottom - pr.top,
               screen.MaskedDC(), pr.left, pr.top, SRCCOPY);

        using namespace Gdiplus;
        Graphics g(hMemDC);
        g.SetSmoothingMode(SmoothingModeAntiAlias);
        g.SetClip(Rect(pr.left, pr.top, pr.right - pr.left, pr.bottom - pr.top));

        RECT normSel{
            std::min(selection.left, selection.right),
            std::min(selection.top, selection.bottom),
            std::max(selection.left, selection.right),
            std::max(selection.top, selection.bottom)
        };
        bool hasSelection = (normSel.right - normSel.left > 0 && normSel.bottom - normSel.top > 0);
        UINT dpi = ActiveUiDpi();

        if (hasSelection) {
            // 2. Restore clear screen content (or fitted long preview) inside selection
            RECT rcClr{};
            if (IntersectRect(&rcClr, &normSel, &pr)) {
                if (longPreviewActive && longViewBmp) {
                    g.DrawImage(longViewBmp.get(),
                                RectF(static_cast<REAL>(rcClr.left), static_cast<REAL>(rcClr.top),
                                      static_cast<REAL>(rcClr.right - rcClr.left), static_cast<REAL>(rcClr.bottom - rcClr.top)),
                                static_cast<REAL>(rcClr.left - normSel.left), static_cast<REAL>(rcClr.top - normSel.top),
                                static_cast<REAL>(rcClr.right - rcClr.left), static_cast<REAL>(rcClr.bottom - rcClr.top),
                                UnitPixel);
                } else {
                    BitBlt(hMemDC, rcClr.left, rcClr.top, rcClr.right - rcClr.left, rcClr.bottom - rcClr.top,
                           screen.SourceDC(), rcClr.left, rcClr.top, SRCCOPY);
                }
            }

            // 3. Draw committed annotation shapes (skip shapes completely outside dirty rect!)
            for (size_t i = 0; i < shapes.size(); ++i) {
                if (isEditingText && static_cast<int>(i) == editingOrigIndex) continue;
                RECT sb = GetShapeBounds(shapes[i]);
                RECT inter{};
                if (!IntersectRect(&inter, &sb, &pr)) continue;
                DrawShape(g, shapes[i], 0, 0, &mosaic, &normSel);
            }

            // 4. Draw selection highlight & handles for selected shape
            if (const DrawingShape* selShp = SelectedShape()) {
                if (!(isEditingText && selectedIndex == editingOrigIndex)) {
                    DrawShapeSelectionOverlay(g, *selShp, dpi);
                }
            }

            // 5. Draw active inline editing text (with IME composition + caret + select-all highlight)
            if (isEditingText) {
                Font* pFont = FontCache::Instance().Get(currentFontFamily.c_str(),
                                                        static_cast<REAL>(currentFontSize),
                                                        static_cast<FontStyle>(currentFontStyle));
                SolidBrush txtBrush{ Color(currentColor) };
                g.SetTextRenderingHint(TextRenderingHintAntiAlias);

                int safeCaret = std::max(0, std::min(editingCaretIndex, static_cast<int>(editingText.size())));
                std::wstring prefix = editingText.substr(0, static_cast<size_t>(safeCaret));
                std::wstring comp = imeComposing ? imeComposition : std::wstring();
                std::wstring suffix = editingText.substr(static_cast<size_t>(safeCaret));
                std::wstring displayText = prefix + comp + suffix;
                if (displayText.empty()) displayText = L" ";

                RectF bound;
                g.MeasureString(displayText.c_str(), -1, pFont, PointF(0, 0), &bound);
                float ew = std::max(bound.Width, 8.0f);
                float eh = std::max(bound.Height, static_cast<float>(currentFontSize));
                float cx = editTextPos.x + ew * 0.5f;
                float cy = editTextPos.y + eh * 0.5f;
                float left = -ew * 0.5f - bound.X;
                float top = -eh * 0.5f - bound.Y;

                float scaleSafe = std::max(0.05f, editScale);
                GraphicsState st = g.Save();
                g.TranslateTransform(cx, cy);
                g.RotateTransform(editAngle);
                g.ScaleTransform(scaleSafe, scaleSafe);

                // Select-all visual highlight
                if (editingSelectAll && !editingText.empty()) {
                    SolidBrush selBg(Color(95, 0, 174, 255));
                    g.FillRectangle(&selBg, -ew * 0.5f, -eh * 0.5f, ew, eh);
                }

                // Multi-line aware caret & text rendering
                float caretX = left;
                float caretY = -eh * 0.5f + 2.0f;
                float lineH = eh;

                // Measure single-line height for multi-line caret calculation
                RectF singleLineB;
                g.MeasureString(L"Ag", -1, pFont, PointF(0, 0), &singleLineB);
                if (singleLineB.Height > 4.0f) lineH = singleLineB.Height;

                if (displayText.find(L'\n') == std::wstring::npos) {
                    float prefixW = 0.0f, compW = 0.0f;
                    if (!prefix.empty()) {
                        RectF b; g.MeasureString(prefix.c_str(), -1, pFont, PointF(0, 0), &b);
                        prefixW = b.Width;
                    }
                    if (!comp.empty()) {
                        RectF b; g.MeasureString(comp.c_str(), -1, pFont, PointF(0, 0), &b);
                        compW = b.Width;
                    }
                    float x = left;
                    if (!prefix.empty()) g.DrawString(prefix.c_str(), -1, pFont, PointF(x, top), &txtBrush);
                    x += prefixW;
                    if (!comp.empty()) {
                        g.DrawString(comp.c_str(), -1, pFont, PointF(x, top), &txtBrush);
                        Pen ulPen(Color(currentColor), 1.2f / scaleSafe);
                        g.DrawLine(&ulPen, x, top + eh - 2.0f, x + compW, top + eh - 2.0f);
                    }
                    x += compW;
                    if (!suffix.empty()) g.DrawString(suffix.c_str(), -1, pFont, PointF(x, top), &txtBrush);

                    caretX = left + prefixW;
                    if (!comp.empty() && imeCaretInComp > 0) {
                        std::wstring cp = comp.substr(0, static_cast<size_t>(imeCaretInComp));
                        RectF b; g.MeasureString(cp.c_str(), -1, pFont, PointF(0, 0), &b);
                        caretX += b.Width;
                    }
                    caretY = -eh * 0.5f + 2.0f;
                    lineH = eh - 4.0f;
                } else {
                    g.DrawString(displayText.c_str(), -1, pFont, PointF(left, top), &txtBrush);
                    std::wstring beforeCaret = prefix + comp.substr(0, static_cast<size_t>(std::max(0, imeCaretInComp)));
                    int lineIdx = 0;
                    size_t lastNl = std::wstring::npos;
                    for (size_t k = 0; k < beforeCaret.size(); ++k) {
                        if (beforeCaret[k] == L'\n') { ++lineIdx; lastNl = k; }
                    }
                    std::wstring curLine = (lastNl == std::wstring::npos) ? beforeCaret : beforeCaret.substr(lastNl + 1);
                    float curLineW = 0.0f;
                    if (!curLine.empty()) {
                        RectF b; g.MeasureString(curLine.c_str(), -1, pFont, PointF(0, 0), &b);
                        curLineW = b.Width;
                    }
                    caretX = left + curLineW;
                    caretY = -eh * 0.5f + lineIdx * lineH;
                }

                // Store screen caret for IME candidate window tracking
                {
                    float rad = editAngle * 3.14159265f / 180.0f;
                    float sx = caretX * scaleSafe;
                    float sy = (caretY + lineH) * scaleSafe;
                    editCaretScreenX = cx + (sx * std::cos(rad) - sy * std::sin(rad));
                    editCaretScreenY = cy + (sx * std::sin(rad) + sy * std::cos(rad));
                }

                if ((GetTickCount() / 500) % 2 == 0) {
                    Pen caretPen(Color(currentColor), 2.0f / scaleSafe);
                    g.DrawLine(&caretPen, caretX, caretY, caretX, caretY + std::max(8.0f, lineH));
                }

                Pen inputBorder(Color(180, 0, 174, 255), 1.2f / scaleSafe);
                inputBorder.SetDashStyle(DashStyleDash);
                float bx = -ew * 0.5f - 4.0f;
                float by = -eh * 0.5f - 2.0f;
                float bw = std::max(ew + 12.0f, 44.0f);
                float bh = eh + 4.0f;
                g.DrawRectangle(&inputBorder, bx, by, bw, bh);
                g.Restore(st);

                // Cache tight bounding rect for localized caret blink invalidation
                float maxDim = std::hypot(bw, bh) * scaleSafe * 0.5f + 16.0f;
                lastEditInvalidRect = RECT{
                    static_cast<LONG>(cx - maxDim), static_cast<LONG>(cy - maxDim),
                    static_cast<LONG>(cx + maxDim), static_cast<LONG>(cy + maxDim)
                };
            }

            // 6. Draw in-progress shape
            if (isDrawingShape) {
                DrawShape(g, tempShape, 0, 0, &mosaic, &normSel);
            }

            // 7. Selection crisp brand-blue border & 8 handles
            Pen borderPen(Color(255, 0, 174, 255), DpiScaleF(2.0f, dpi));
            g.DrawRectangle(&borderPen, static_cast<INT>(normSel.left), static_cast<INT>(normSel.top),
                            static_cast<INT>(normSel.right - normSel.left), static_cast<INT>(normSel.bottom - normSel.top));

            if (selectionDone && !longPreviewActive) {
                SolidBrush handleBrush(Color(255, 0, 174, 255));
                Pen whitePen(Color(255, 255, 255, 255), 1.0f);
                int sz = DpiScale(6, dpi);
                int hs = sz / 2;
                int cx = (normSel.left + normSel.right) / 2;
                int cy = (normSel.top + normSel.bottom) / 2;
                POINT pts[8] = {
                    { normSel.left, normSel.top }, { cx, normSel.top }, { normSel.right, normSel.top },
                    { normSel.right, cy }, { normSel.right, normSel.bottom }, { cx, normSel.bottom },
                    { normSel.left, normSel.bottom }, { normSel.left, cy }
                };
                for (int i = 0; i < 8; ++i) {
                    g.FillRectangle(&handleBrush, pts[i].x - hs, pts[i].y - hs, sz, sz);
                    g.DrawRectangle(&whitePen, pts[i].x - hs, pts[i].y - hs, sz, sz);
                }
            }

            // 8. Dimension pill badge
            std::wstring dimText = longPreviewActive
                ? (L"长截屏 " + std::to_wstring(longFinalW) + L" × " + std::to_wstring(longFinalH))
                : (std::to_wstring(normSel.right - normSel.left) + L" × " + std::to_wstring(normSel.bottom - normSel.top));
            Font* dimFont = FontCache::Instance().Get(L"Microsoft YaHei", DpiScaleF(12.0f, dpi), FontStyleBold, UnitPixel);
            StringFormat sfC;
            sfC.SetAlignment(StringAlignmentCenter);
            sfC.SetLineAlignment(StringAlignmentCenter);
            RectF tb;
            g.MeasureString(dimText.c_str(), -1, dimFont, PointF(0, 0), &tb);
            int lw = static_cast<int>(tb.Width) + DpiScale(14, dpi);
            int lh = static_cast<int>(tb.Height) + DpiScale(6, dpi);
            RECT mon = ActiveMonitorBoundsOverlay();
            int lx = std::max(static_cast<int>(mon.left) + 4,
                              std::min(static_cast<int>(normSel.left), static_cast<int>(mon.right) - lw - 4));
            int ly = normSel.top - lh - DpiScale(6, dpi);
            if (ly < mon.top + 4) ly = normSel.bottom + DpiScale(6, dpi);
            if (ly + lh > mon.bottom - 4) ly = normSel.top + DpiScale(6, dpi);

            SolidBrush dimBg(Color(210, 16, 16, 20));
            FillRoundedRectangle(g, &dimBg, static_cast<REAL>(lx), static_cast<REAL>(ly),
                                 static_cast<REAL>(lw), static_cast<REAL>(lh), lh * 0.5f);
            SolidBrush whiteBrush(Color(255, 255, 255, 255));
            g.SetTextRenderingHint(TextRenderingHintClearTypeGridFit);
            g.DrawString(dimText.c_str(), -1, dimFont,
                         RectF(static_cast<REAL>(lx), static_cast<REAL>(ly), static_cast<REAL>(lw), static_cast<REAL>(lh)),
                         &sfC, &whiteBrush);

            // 9. Floating main toolbar + attribute sub-toolbar + hover tooltip
            if (selectionDone && !isResizing) {
                ToolbarLayout mainLayout = BuildMainLayout();
                SubToolbarLayout subLayout = BuildSubLayout(mainLayout);

                REAL slideDy = 0.0f;
                if (toolbarAnimStart != 0) {
                    DWORD elapsed = GetTickCount() - toolbarAnimStart;
                    if (elapsed < kToolbarAnimMs) {
                        REAL rem = 1.0f - static_cast<REAL>(elapsed) / static_cast<REAL>(kToolbarAnimMs);
                        slideDy = DpiScaleF(12.0f, dpi) * rem * rem;
                    } else {
                        StopToolbarSlideIn();
                    }
                }

                GraphicsState animSt = 0;
                if (slideDy > 0.0f) {
                    animSt = g.Save();
                    g.TranslateTransform(0.0f, slideDy);
                }

                // Main toolbar container
                RECT bb = mainLayout.barBox;
                SolidBrush shadow(Color(65, 0, 0, 0));
                FillRoundedRectangle(g, &shadow, static_cast<REAL>(bb.left + 2), static_cast<REAL>(bb.top + 3),
                                     static_cast<REAL>(bb.right - bb.left), static_cast<REAL>(bb.bottom - bb.top),
                                     DpiScaleF(9.0f, dpi));
                SolidBrush barBg(Color(244, 24, 24, 29));
                FillRoundedRectangle(g, &barBg, static_cast<REAL>(bb.left), static_cast<REAL>(bb.top),
                                     static_cast<REAL>(bb.right - bb.left), static_cast<REAL>(bb.bottom - bb.top),
                                     DpiScaleF(8.0f, dpi));
                Pen barRim(Color(255, 62, 64, 72), 1.0f);
                DrawRoundedRectangle(g, &barRim, static_cast<REAL>(bb.left), static_cast<REAL>(bb.top),
                                     static_cast<REAL>(bb.right - bb.left), static_cast<REAL>(bb.bottom - bb.top),
                                     DpiScaleF(8.0f, dpi));

                // Separators
                Pen sepPen(Color(255, 58, 60, 68), 1.0f);
                for (int sx : mainLayout.separatorXs) {
                    g.DrawLine(&sepPen, sx, bb.top + DpiScale(8, dpi), sx, bb.bottom - DpiScale(8, dpi));
                }

                // Buttons
                for (size_t i = 0; i < mainLayout.buttons.size(); ++i) {
                    const auto& btn = mainLayout.buttons[i];
                    bool isHovered = (hoveredButtonIndex == static_cast<int>(i)) && btn.enabled;
                    bool isActive = false;
                    switch (btn.action) {
                        case ToolAction::Rect:        isActive = (annotationMode == AnnotationMode::Rectangle); break;
                        case ToolAction::Circle:      isActive = (annotationMode == AnnotationMode::Circle); break;
                        case ToolAction::Arrow:       isActive = (annotationMode == AnnotationMode::Arrow); break;
                        case ToolAction::Pencil:      isActive = (annotationMode == AnnotationMode::Pencil); break;
                        case ToolAction::Highlighter: isActive = (annotationMode == AnnotationMode::Highlighter); break;
                        case ToolAction::Mosaic:      isActive = (annotationMode == AnnotationMode::Mosaic); break;
                        case ToolAction::Step:        isActive = (annotationMode == AnnotationMode::Step); break;
                        case ToolAction::Text:        isActive = (annotationMode == AnnotationMode::Text); break;
                        default: break;
                    }

                    REAL bx = static_cast<REAL>(btn.rect.left);
                    REAL by = static_cast<REAL>(btn.rect.top);
                    REAL bw = static_cast<REAL>(btn.rect.right - btn.rect.left);
                    REAL bh = static_cast<REAL>(btn.rect.bottom - btn.rect.top);

                    if (isActive) {
                        SolidBrush ab(Color(255, 40, 56, 76));
                        FillRoundedRectangle(g, &ab, bx, by, bw, bh, DpiScaleF(6.0f, dpi));
                        Pen ap(Color(255, 0, 174, 255), 1.2f);
                        DrawRoundedRectangle(g, &ap, bx, by, bw, bh, DpiScaleF(6.0f, dpi));
                    } else if (isHovered) {
                        SolidBrush hb(Color(255, 54, 56, 64));
                        FillRoundedRectangle(g, &hb, bx, by, bw, bh, DpiScaleF(6.0f, dpi));
                    }

                    Color iconCol(btn.defaultColor);
                    if (!btn.enabled) {
                        iconCol = Color(100, 130, 130, 138);
                    } else if (isActive) {
                        iconCol = Color(255, 0, 174, 255);
                    } else if (isHovered) {
                        if (btn.action == ToolAction::Cancel) iconCol = Color(255, 255, 86, 86);
                        else if (btn.action == ToolAction::Confirm) iconCol = Color(255, 76, 232, 138);
                        else iconCol = Color(255, 255, 255, 255);
                    }

                    GraphicsState growSt = 0;
                    if (isHovered) {
                        REAL icx = bx + bw * 0.5f;
                        REAL icy = by + bh * 0.5f;
                        growSt = g.Save();
                        g.TranslateTransform(icx, icy);
                        g.ScaleTransform(1.10f, 1.10f);
                        g.TranslateTransform(-icx, -icy);
                    }
                    DrawToolbarIcon(g, btn.action, btn.rect, iconCol, dpi);
                    if (growSt) g.Restore(growSt);
                }

                // Sub-toolbar
                if (subLayout.kind != SubToolbarKind::None) {
                    RECT sb = subLayout.box;
                    FillRoundedRectangle(g, &barBg, static_cast<REAL>(sb.left), static_cast<REAL>(sb.top),
                                         static_cast<REAL>(sb.right - sb.left), static_cast<REAL>(sb.bottom - sb.top),
                                         DpiScaleF(8.0f, dpi));
                    DrawRoundedRectangle(g, &barRim, static_cast<REAL>(sb.left), static_cast<REAL>(sb.top),
                                         static_cast<REAL>(sb.right - sb.left), static_cast<REAL>(sb.bottom - sb.top),
                                         DpiScaleF(8.0f, dpi));

                    const DrawingShape* selS = SelectedShape();

                    if (subLayout.kind == SubToolbarKind::Mosaic) {
                        int dispBlock = (selS && (selS->type == ShapeType::MosaicBrush || selS->type == ShapeType::MosaicRect))
                            ? selS->mosaicBlock : g_config.mosaic_block;
                        int dispStyle = (selS && (selS->type == ShapeType::MosaicBrush || selS->type == ShapeType::MosaicRect))
                            ? selS->mosaicStyle : g_config.mosaic_style;
                        DrawSubChip(g, subLayout.chipBrush, mosaicShapeMode == 0, L"涂抹", dpi);
                        DrawSubChip(g, subLayout.chipRect,  mosaicShapeMode == 1, L"矩形", dpi);
                        DrawSubChip(g, subLayout.chipPixel, dispStyle == 0, L"像素", dpi);
                        DrawSubChip(g, subLayout.chipBlur,  dispStyle == 1, L"模糊", dpi);
                        if (mosaicShapeMode == 0) {
                            DrawSubSlider(g, subLayout.brushSliderLabel, subLayout.brushSliderTrack,
                                          L"粗细", g_config.mosaic_brush, kMosaicBrushMin, kMosaicBrushMax,
                                          mosaicSliderDrag == 1, dpi);
                        }
                        DrawSubSlider(g, subLayout.qualitySliderLabel, subLayout.qualitySliderTrack,
                                      L"强度", dispBlock, kMosaicBlockMin, kMosaicBlockMax,
                                      mosaicSliderDrag == 2, dpi);
                    } else if (subLayout.kind == SubToolbarKind::Text) {
                        int dispSize = (!isEditingText && selS && selS->type == ShapeType::Text) ? selS->fontSize : currentFontSize;
                        std::wstring dispFam = (!isEditingText && selS && selS->type == ShapeType::Text) ? selS->fontFamily : currentFontFamily;

                        SolidBrush btnBg(Color(255, 58, 58, 66));
                        Font* ctrlFont = FontCache::Instance().Get(L"Microsoft YaHei", DpiScaleF(12.0f, dpi), FontStyleBold, UnitPixel);
                        Font* famFont  = FontCache::Instance().Get(L"Microsoft YaHei", DpiScaleF(11.0f, dpi), FontStyleRegular, UnitPixel);

                        auto drawSmallBtn = [&](const RECT& r, const wchar_t* t, Font* f) {
                            FillRoundedRectangle(g, &btnBg, static_cast<REAL>(r.left), static_cast<REAL>(r.top),
                                                 static_cast<REAL>(r.right - r.left), static_cast<REAL>(r.bottom - r.top),
                                                 DpiScaleF(4.0f, dpi));
                            g.DrawString(t, -1, f, RectF(static_cast<REAL>(r.left), static_cast<REAL>(r.top),
                                                         static_cast<REAL>(r.right - r.left), static_cast<REAL>(r.bottom - r.top)),
                                         &sfC, &whiteBrush);
                        };
                        drawSmallBtn(subLayout.fontDecRect, L"-", ctrlFont);
                        g.DrawString(std::to_wstring(dispSize).c_str(), -1, ctrlFont,
                                     RectF(static_cast<REAL>(subLayout.fontSizeLabelRect.left), static_cast<REAL>(subLayout.fontSizeLabelRect.top),
                                           static_cast<REAL>(subLayout.fontSizeLabelRect.right - subLayout.fontSizeLabelRect.left),
                                           static_cast<REAL>(subLayout.fontSizeLabelRect.bottom - subLayout.fontSizeLabelRect.top)),
                                     &sfC, &whiteBrush);
                        drawSmallBtn(subLayout.fontIncRect, L"+", ctrlFont);

                        std::wstring famLabel = dispFam.size() > 9 ? (dispFam.substr(0, 8) + L"..") : dispFam;
                        drawSmallBtn(subLayout.fontFamilyRect, famLabel.c_str(), famFont);
                    } else {
                        // Size dots (thickness / highlighter width / step diameter)
                        bool isHi = (annotationMode == AnnotationMode::Highlighter) ||
                                    (selS && selS->type == ShapeType::Highlighter);
                        bool isStep = (subLayout.kind == SubToolbarKind::StepBadge);
                        int values[3] = { 2, 4, 8 };
                        int activeVal = selS ? selS->thickness : currentThickness;
                        if (isHi) {
                            values[0] = 14; values[1] = 22; values[2] = 34;
                            activeVal = (selS && selS->type == ShapeType::Highlighter) ? selS->thickness : currentHighlighterThickness;
                        } else if (isStep) {
                            values[0] = 24; values[1] = 30; values[2] = 38;
                            activeVal = (selS && selS->type == ShapeType::Step) ? selS->thickness : currentStepDiameter;
                        }
                        int dotSizes[3] = { DpiScale(6, dpi), DpiScale(10, dpi), DpiScale(14, dpi) };
                        for (int i = 0; i < 3; ++i) {
                            RECT br = subLayout.sizeButtons[i];
                            if (activeVal == values[i]) {
                                Pen selP(Color(220, 0, 174, 255), DpiScaleF(1.5f, dpi));
                                DrawRoundedRectangle(g, &selP, static_cast<REAL>(br.left), static_cast<REAL>(br.top),
                                                     static_cast<REAL>(br.right - br.left), static_cast<REAL>(br.bottom - br.top),
                                                     DpiScaleF(5.0f, dpi));
                            }
                            int ds = dotSizes[i];
                            int dx = br.left + ((br.right - br.left) - ds) / 2;
                            int dy = br.top + ((br.bottom - br.top) - ds) / 2;
                            g.FillEllipse(&whiteBrush, dx, dy, ds, ds);
                        }

                        if (subLayout.kind == SubToolbarKind::Rectangle) {
                            int dispRound = (selS && selS->type == ShapeType::Rectangle) ? selS->roundRadius : g_config.round_radius;
                            SolidBrush btnBg(Color(255, 58, 58, 66));
                            SolidBrush inputBg(Color(255, 42, 44, 50));
                            Font* ctrlFont = FontCache::Instance().Get(L"Microsoft YaHei", DpiScaleF(12.0f, dpi), FontStyleBold, UnitPixel);
                            Font* lblFont  = FontCache::Instance().Get(L"Microsoft YaHei", DpiScaleF(11.0f, dpi), FontStyleRegular, UnitPixel);

                            FillRoundedRectangle(g, &btnBg, static_cast<REAL>(subLayout.roundDecRect.left), static_cast<REAL>(subLayout.roundDecRect.top),
                                                 static_cast<REAL>(subLayout.roundDecRect.right - subLayout.roundDecRect.left),
                                                 static_cast<REAL>(subLayout.roundDecRect.bottom - subLayout.roundDecRect.top), DpiScaleF(4.0f, dpi));
                            g.DrawString(L"-", -1, ctrlFont,
                                         RectF(static_cast<REAL>(subLayout.roundDecRect.left), static_cast<REAL>(subLayout.roundDecRect.top),
                                               static_cast<REAL>(subLayout.roundDecRect.right - subLayout.roundDecRect.left),
                                               static_cast<REAL>(subLayout.roundDecRect.bottom - subLayout.roundDecRect.top)), &sfC, &whiteBrush);

                            FillRoundedRectangle(g, &inputBg, static_cast<REAL>(subLayout.roundValueRect.left), static_cast<REAL>(subLayout.roundValueRect.top),
                                                 static_cast<REAL>(subLayout.roundValueRect.right - subLayout.roundValueRect.left),
                                                 static_cast<REAL>(subLayout.roundValueRect.bottom - subLayout.roundValueRect.top), DpiScaleF(4.0f, dpi));
                            if (isHoveringRoundRadius) {
                                Pen hl(Color(255, 0, 174, 255), DpiScaleF(1.4f, dpi));
                                DrawRoundedRectangle(g, &hl, static_cast<REAL>(subLayout.roundValueRect.left), static_cast<REAL>(subLayout.roundValueRect.top),
                                                     static_cast<REAL>(subLayout.roundValueRect.right - subLayout.roundValueRect.left),
                                                     static_cast<REAL>(subLayout.roundValueRect.bottom - subLayout.roundValueRect.top), DpiScaleF(4.0f, dpi));
                            }
                            std::wstring rTxt = L"圆角:" + (isHoveringRoundRadius && !editingRoundRadiusStr.empty()
                                ? editingRoundRadiusStr : std::to_wstring(dispRound));
                            g.DrawString(rTxt.c_str(), -1, lblFont,
                                         RectF(static_cast<REAL>(subLayout.roundValueRect.left), static_cast<REAL>(subLayout.roundValueRect.top),
                                               static_cast<REAL>(subLayout.roundValueRect.right - subLayout.roundValueRect.left),
                                               static_cast<REAL>(subLayout.roundValueRect.bottom - subLayout.roundValueRect.top)), &sfC, &whiteBrush);

                            FillRoundedRectangle(g, &btnBg, static_cast<REAL>(subLayout.roundIncRect.left), static_cast<REAL>(subLayout.roundIncRect.top),
                                                 static_cast<REAL>(subLayout.roundIncRect.right - subLayout.roundIncRect.left),
                                                 static_cast<REAL>(subLayout.roundIncRect.bottom - subLayout.roundIncRect.top), DpiScaleF(4.0f, dpi));
                            g.DrawString(L"+", -1, ctrlFont,
                                         RectF(static_cast<REAL>(subLayout.roundIncRect.left), static_cast<REAL>(subLayout.roundIncRect.top),
                                               static_cast<REAL>(subLayout.roundIncRect.right - subLayout.roundIncRect.left),
                                               static_cast<REAL>(subLayout.roundIncRect.bottom - subLayout.roundIncRect.top)), &sfC, &whiteBrush);
                        }
                    }

                    // Color swatches (7 preset + 4 custom + "+")
                    if (subLayout.hasColors) {
                        uint32_t activeCol = selS ? selS->color : currentColor;
                        const uint32_t* presets = GetPresetColors();
                        for (int i = 0; i < 12; ++i) {
                            RECT sr = subLayout.colorSwatches[i];
                            REAL sx = static_cast<REAL>(sr.left);
                            REAL sy = static_cast<REAL>(sr.top);
                            REAL sw = static_cast<REAL>(sr.right - sr.left);
                            REAL sh = static_cast<REAL>(sr.bottom - sr.top);

                            if (i < 11) {
                                uint32_t argb = (i < 7) ? presets[i] : g_config.custom_colors[i - 7];
                                SolidBrush cb{ Color(argb) };
                                FillRoundedRectangle(g, &cb, sx, sy, sw, sh, DpiScaleF(4.0f, dpi));

                                bool selectedSwatch = (i < 7)
                                    ? (activeCol == argb)
                                    : (activeCol == argb && activeCustomSlotIndex == (i - 7));
                                if (selectedSwatch) {
                                    Pen wp(Color(255, 255, 255, 255), DpiScaleF(2.0f, dpi));
                                    DrawRoundedRectangle(g, &wp, sx - 2, sy - 2, sw + 4, sh + 4, DpiScaleF(5.5f, dpi));
                                    Pen bp(Color(255, 0, 0, 0), 1.0f);
                                    DrawRoundedRectangle(g, &bp, sx - 1, sy - 1, sw + 2, sh + 2, DpiScaleF(4.5f, dpi));
                                } else if (i >= 7) {
                                    Pen rim(Color(255, 86, 88, 96), 1.0f);
                                    DrawRoundedRectangle(g, &rim, sx, sy, sw, sh, DpiScaleF(4.0f, dpi));
                                    if (activeCustomSlotIndex == (i - 7)) {
                                        SolidBrush dot(Color(200, 255, 255, 255));
                                        REAL dr = DpiScaleF(2.0f, dpi);
                                        g.FillEllipse(&dot, sx + sw * 0.5f - dr, sy + sh * 0.5f - dr, dr * 2.0f, dr * 2.0f);
                                    }
                                }
                            } else {
                                SolidBrush gb(Color(255, 58, 60, 68));
                                FillRoundedRectangle(g, &gb, sx, sy, sw, sh, DpiScaleF(4.0f, dpi));
                                Pen rim(Color(255, 86, 88, 96), 1.0f);
                                DrawRoundedRectangle(g, &rim, sx, sy, sw, sh, DpiScaleF(4.0f, dpi));
                                Pen plusPen(Color(255, 224, 224, 232), DpiScaleF(1.5f, dpi));
                                REAL m = DpiScaleF(3.5f, dpi);
                                g.DrawLine(&plusPen, sx + m, sy + sh * 0.5f, sx + sw - m, sy + sh * 0.5f);
                                g.DrawLine(&plusPen, sx + sw * 0.5f, sy + m, sx + sw * 0.5f, sy + sh - m);
                            }
                        }
                    }
                }

                // Hover tooltip pill above/below hovered main button (when not animating)
                if (slideDy == 0.0f && hoveredButtonIndex >= 0 &&
                    hoveredButtonIndex < static_cast<int>(mainLayout.buttons.size())) {
                    const auto& hbtn = mainLayout.buttons[static_cast<size_t>(hoveredButtonIndex)];
                    if (hbtn.tooltip && hbtn.tooltip[0]) {
                        Font* tipFont = FontCache::Instance().Get(L"Microsoft YaHei", DpiScaleF(11.0f, dpi), FontStyleRegular, UnitPixel);
                        RectF tipBounds;
                        g.MeasureString(hbtn.tooltip, -1, tipFont, PointF(0, 0), &tipBounds);
                        int tw = static_cast<int>(tipBounds.Width) + DpiScale(14, dpi);
                        int th = static_cast<int>(tipBounds.Height) + DpiScale(8, dpi);
                        int tx = (hbtn.rect.left + hbtn.rect.right - tw) / 2;
                        int ty = mainLayout.barBox.top - th - DpiScale(6, dpi);
                        if (ty < mon.top + 4) {
                            ty = (subLayout.kind != SubToolbarKind::None ? subLayout.box.bottom : mainLayout.barBox.bottom) + DpiScale(6, dpi);
                        }
                        tx = std::max(static_cast<int>(mon.left) + 4, std::min(tx, static_cast<int>(mon.right) - tw - 4));

                        SolidBrush tipBg(Color(235, 16, 16, 20));
                        FillRoundedRectangle(g, &tipBg, static_cast<REAL>(tx), static_cast<REAL>(ty),
                                             static_cast<REAL>(tw), static_cast<REAL>(th), DpiScaleF(5.0f, dpi));
                        Pen tipRim(Color(255, 68, 70, 78), 1.0f);
                        DrawRoundedRectangle(g, &tipRim, static_cast<REAL>(tx), static_cast<REAL>(ty),
                                             static_cast<REAL>(tw), static_cast<REAL>(th), DpiScaleF(5.0f, dpi));
                        g.DrawString(hbtn.tooltip, -1, tipFont,
                                     RectF(static_cast<REAL>(tx), static_cast<REAL>(ty), static_cast<REAL>(tw), static_cast<REAL>(th)),
                                     &sfC, &whiteBrush);
                    }
                }

                if (animSt) g.Restore(animSt);
            }
        } else {
            // Pre-selection state: highlight hovered window or show guidance pill
            if (hasDetectedWindow) {
                RECT rWin = detectedWindowRect;
                RECT rcWin{};
                if (IntersectRect(&rcWin, &rWin, &pr)) {
                    BitBlt(hMemDC, rcWin.left, rcWin.top, rcWin.right - rcWin.left, rcWin.bottom - rcWin.top,
                           screen.SourceDC(), rcWin.left, rcWin.top, SRCCOPY);
                }
                Pen hoverPen(Color(255, 0, 174, 255), DpiScaleF(2.5f, dpi));
                g.DrawRectangle(&hoverPen, static_cast<INT>(rWin.left), static_cast<INT>(rWin.top),
                                static_cast<INT>(rWin.right - rWin.left), static_cast<INT>(rWin.bottom - rWin.top));
            } else {
                const wchar_t* hint = g_config.IsWindowMode()
                    ? L"单击窗口快速截图，或拖拽框选区域  |  按 C 复制像素色值  |  Esc 取消"
                    : L"拖拽鼠标框选截图区域  |  按 C 复制像素色值  |  Esc 取消";
                RECT mon = ActiveMonitorBoundsOverlay();
                Font* hf = FontCache::Instance().Get(L"Microsoft YaHei", DpiScaleF(14.0f, dpi), FontStyleRegular, UnitPixel);
                StringFormat sfC;
                sfC.SetAlignment(StringAlignmentCenter);
                sfC.SetLineAlignment(StringAlignmentCenter);
                RectF tb;
                g.MeasureString(hint, -1, hf, PointF(0, 0), &tb);
                int bw = static_cast<int>(tb.Width) + DpiScale(36, dpi);
                int bh = static_cast<int>(tb.Height) + DpiScale(18, dpi);
                int bx = mon.left + ((mon.right - mon.left) - bw) / 2;
                int by = mon.top + ((mon.bottom - mon.top) - bh) / 2;

                SolidBrush bg(Color(195, 16, 16, 20));
                FillRoundedRectangle(g, &bg, static_cast<REAL>(bx), static_cast<REAL>(by),
                                     static_cast<REAL>(bw), static_cast<REAL>(bh), DpiScaleF(10.0f, dpi));
                SolidBrush fg(Color(225, 244, 246, 252));
                g.SetTextRenderingHint(TextRenderingHintClearTypeGridFit);
                g.DrawString(hint, -1, hf,
                             RectF(static_cast<REAL>(bx), static_cast<REAL>(by), static_cast<REAL>(bw), static_cast<REAL>(bh)),
                             &sfC, &fg);
            }
        }

        // 10. Magnifier & pixel color picker (before selection / during drag or edge resize)
        DrawLoupe(hMemDC, g);

        // 11. Live mosaic brush coverage ring cursor
        if (showMosaicCursor && annotationMode == AnnotationMode::Mosaic && mosaicShapeMode == 0) {
            REAL br = static_cast<REAL>(g_config.mosaic_brush) * 0.5f;
            REAL mx = static_cast<REAL>(mosaicCursorPt.x);
            REAL my = static_cast<REAL>(mosaicCursorPt.y);
            Pen outer(Color(200, 0, 0, 0), 3.0f);
            g.DrawEllipse(&outer, mx - br - 1.5f, my - br - 1.5f, (br + 1.5f) * 2.0f, (br + 1.5f) * 2.0f);
            Pen inner(Color(235, 255, 255, 255), 1.5f);
            g.DrawEllipse(&inner, mx - br, my - br, br * 2.0f, br * 2.0f);
            SolidBrush dot(Color(255, 255, 255, 255));
            g.FillEllipse(&dot, mx - 1.0f, my - 1.0f, 2.0f, 2.0f);
        }

        // 12. Present dirty rect to screen
        BitBlt(hdc, pr.left, pr.top, pr.right - pr.left, pr.bottom - pr.top,
               hMemDC, pr.left, pr.top, SRCCOPY);
    }

    // ---------- Message Handling ----------

    LRESULT HandleMessage(UINT msg, WPARAM wParam, LPARAM lParam) {
        switch (msg) {
            case WM_PAINT: {
                PAINTSTRUCT ps{};
                HDC hdc = BeginPaint(hWnd, &ps);
                if (toolbarAnimStart != 0) {
                    paintRect = RECT{ 0, 0, screen.Width(), screen.Height() };
                } else {
                    paintRect = ps.rcPaint;
                }
                DrawOverlay(hdc);
                EndPaint(hWnd, &ps);
                return 0;
            }
            case WM_ERASEBKGND:
                return 1;
            case WM_SETCURSOR:
                return TRUE;
            case WM_TIMER:
                if (wParam == kTimerCaret && isEditingText) {
                    InvalidateRect(hWnd, &lastEditInvalidRect, FALSE);
                } else if (wParam == kTimerToolbarAnim && toolbarAnimStart != 0) {
                    InvalidateRect(hWnd, nullptr, FALSE);
                } else if (wParam == kTimerColorFeedback) {
                    if (GetTickCount() >= copiedHexExpireTick) {
                        KillTimer(hWnd, kTimerColorFeedback);
                        copiedHexFeedback.clear();
                        InvalidateRect(hWnd, nullptr, FALSE);
                    }
                }
                return 0;
            case WM_MOUSEMOVE:
                OnMouseMove(POINT{ static_cast<short>(LOWORD(lParam)), static_cast<short>(HIWORD(lParam)) });
                return 0;
            case WM_LBUTTONDBLCLK:
                OnLButtonDblClk(POINT{ static_cast<short>(LOWORD(lParam)), static_cast<short>(HIWORD(lParam)) });
                return 0;
            case WM_LBUTTONDOWN:
                OnLButtonDown(POINT{ static_cast<short>(LOWORD(lParam)), static_cast<short>(HIWORD(lParam)) });
                return 0;
            case WM_LBUTTONUP:
                OnLButtonUp(POINT{ static_cast<short>(LOWORD(lParam)), static_cast<short>(HIWORD(lParam)) });
                return 0;
            case WM_RBUTTONUP:
                SendMessageW(hWnd, WM_CLOSE, 0, 0);
                return 0;
            case WM_IME_SETCONTEXT: {
                LRESULT res = DefWindowProcW(hWnd, msg, wParam, lParam);
                UpdateImeWindowPosition();
                return res;
            }
            case WM_IME_STARTCOMPOSITION:
                if (isEditingText) {
                    if (editingSelectAll) {
                        editingText.clear();
                        editingCaretIndex = 0;
                        editingSelectAll = false;
                    }
                    imeComposing = true;
                    imeComposition.clear();
                    imeCaretInComp = 0;
                    UpdateImeWindowPosition();
                    InvalidateRect(hWnd, nullptr, FALSE);
                }
                return DefWindowProcW(hWnd, msg, wParam, lParam);
            case WM_IME_COMPOSITION:
                if (isEditingText) {
                    UpdateImeComposition(lParam);
                    UpdateImeWindowPosition();
                    InvalidateRect(hWnd, nullptr, FALSE);
                }
                return DefWindowProcW(hWnd, msg, wParam, lParam);
            case WM_IME_ENDCOMPOSITION:
                imeComposing = false;
                imeComposition.clear();
                imeCaretInComp = 0;
                InvalidateRect(hWnd, nullptr, FALSE);
                return DefWindowProcW(hWnd, msg, wParam, lParam);
            case WM_KEYDOWN:
                OnKeyDown(wParam);
                return 0;
            case WM_CHAR:
                OnChar(static_cast<wchar_t>(wParam));
                return 0;
            case WM_MOUSEWHEEL:
                OnMouseWheel(GET_WHEEL_DELTA_WPARAM(wParam));
                return 0;
            case WM_CLOSE:
                if (GetCapture() == hWnd) ReleaseCapture();
                KillTimer(hWnd, kTimerCaret);
                KillTimer(hWnd, kTimerToolbarAnim);
                KillTimer(hWnd, kTimerColorFeedback);
                ResetSessionData();
                mosaic.Clear();
                screen.Release();
                DestroyWindow(hWnd);
                return 0;
            case WM_DESTROY:
                hWnd = nullptr;
                HotkeyManager::Instance().StartHooks();
                return 0;
            default:
                return DefWindowProcW(hWnd, msg, wParam, lParam);
        }
    }

    void OnMouseMove(POINT pt) {
        lastMousePt = pt;
        hasMousePos = true;
        showMosaicCursor = false;

        // 1. Active mosaic slider drag (event-driven, zero idle CPU!)
        if (mosaicSliderDrag == 1) {
            int nextVal = SliderValueFromX(pt.x, draggingSliderTrack, kMosaicBrushMin, kMosaicBrushMax);
            if (nextVal != g_config.mosaic_brush) {
                g_config.mosaic_brush = nextVal;
                InvalidateRect(hWnd, &draggingSliderStrip, FALSE);
            }
            showMosaicCursor = true;
            mosaicCursorPt = pt;
        } else if (mosaicSliderDrag == 2) {
            int nextVal = SliderValueFromX(pt.x, draggingSliderTrack, kMosaicBlockMin, kMosaicBlockMax);
            if (nextVal != g_config.mosaic_block) {
                g_config.mosaic_block = nextVal;
                if (auto* selS = SelectedShape()) {
                    if (selS->type == ShapeType::MosaicBrush || selS->type == ShapeType::MosaicRect) {
                        selS->mosaicBlock = nextVal;
                        InvalidateRect(hWnd, nullptr, FALSE);
                    } else {
                        InvalidateRect(hWnd, &draggingSliderStrip, FALSE);
                    }
                } else {
                    InvalidateRect(hWnd, &draggingSliderStrip, FALSE);
                }
            }
        } else if (isRotatingText && SelectedShape() && SelectedShape()->type == ShapeType::Text) {
            auto& shp = *SelectedShape();
            float cx = (shp.start.x + shp.end.x) * 0.5f;
            float cy = (shp.start.y + shp.end.y) * 0.5f;
            float curAngle = std::atan2(pt.y - cy, pt.x - cx) * 180.0f / 3.14159265f;
            float nextAngle = initialTextAngle + (curAngle - initialMouseAngle);
            // Snap to 15-degree increments while holding Shift
            if ((GetKeyState(VK_SHIFT) & 0x8000) != 0) {
                nextAngle = std::round(nextAngle / 15.0f) * 15.0f;
            }
            shp.angle = nextAngle;
            shapeMovedDuringDrag = true;
            InvalidateRect(hWnd, nullptr, FALSE);
        } else if (isResizingText && SelectedShape() && SelectedShape()->type == ShapeType::Text) {
            auto& shp = *SelectedShape();
            float vx = pt.x - fixedOppositeX;
            float vy = pt.y - fixedOppositeY;
            float dNow = vx * initialScreenDirX + vy * initialScreenDirY;
            if (dNow > 8.0f && diagonalLocalLength > 0.0f) {
                shp.scale = std::max(0.1f, std::min(15.0f, dNow / diagonalLocalLength));
                float projX = fixedOppositeX + dNow * initialScreenDirX;
                float projY = fixedOppositeY + dNow * initialScreenDirY;
                float cxNew = (fixedOppositeX + projX) * 0.5f;
                float cyNew = (fixedOppositeY + projY) * 0.5f;
                shp.start.x = static_cast<LONG>(std::lround(cxNew - (shp.origW * 0.5f) * shp.scale));
                shp.start.y = static_cast<LONG>(std::lround(cyNew - (shp.origH * 0.5f) * shp.scale));
                shp.end.x   = static_cast<LONG>(std::lround(cxNew + (shp.origW * 0.5f) * shp.scale));
                shp.end.y   = static_cast<LONG>(std::lround(cyNew + (shp.origH * 0.5f) * shp.scale));
                shapeMovedDuringDrag = true;
            }
            InvalidateRect(hWnd, nullptr, FALSE);
        } else if (isDraggingEditingText) {
            editTextPos.x = pt.x - editingDragOffset.x;
            editTextPos.y = pt.y - editingDragOffset.y;
            InvalidateRect(hWnd, nullptr, FALSE);
        } else if (isDraggingShape && SelectedShape()) {
            int dx = pt.x - shapeDragLastPt.x;
            int dy = pt.y - shapeDragLastPt.y;
            if (dx != 0 || dy != 0) {
                TranslateShape(*SelectedShape(), dx, dy);
                shapeDragLastPt = pt;
                shapeMovedDuringDrag = true;
                InvalidateRect(hWnd, nullptr, FALSE);
            }
        } else if (isDrawingShape) {
            bool shiftDown = (GetKeyState(VK_SHIFT) & 0x8000) != 0;
            if (tempShape.type == ShapeType::Pencil || tempShape.type == ShapeType::MosaicBrush) {
                POINT prevPt = tempShape.points.empty() ? pt : tempShape.points.back();
                tempShape.points.push_back(pt);
                int half = tempShape.thickness / 2 + 8;
                RECT rc{ std::min(prevPt.x, pt.x) - half, std::min(prevPt.y, pt.y) - half,
                         std::max(prevPt.x, pt.x) + half, std::max(prevPt.y, pt.y) + half };
                InvalidateRect(hWnd, &rc, FALSE);
                if (tempShape.type == ShapeType::MosaicBrush) {
                    showMosaicCursor = true;
                    mosaicCursorPt = pt;
                }
            } else if (tempShape.type == ShapeType::Highlighter) {
                if (shiftDown) {
                    // Shift + Highlighter draws a crisp straight line!
                    POINT constrained = ApplyShiftConstraint(ShapeType::Highlighter, tempShape.start, pt);
                    tempShape.points = { tempShape.start, constrained };
                    InvalidateRect(hWnd, nullptr, FALSE);
                } else {
                    POINT prevPt = tempShape.points.empty() ? pt : tempShape.points.back();
                    tempShape.points.push_back(pt);
                    int half = tempShape.thickness / 2 + 8;
                    RECT rc{ std::min(prevPt.x, pt.x) - half, std::min(prevPt.y, pt.y) - half,
                             std::max(prevPt.x, pt.x) + half, std::max(prevPt.y, pt.y) + half };
                    InvalidateRect(hWnd, &rc, FALSE);
                }
            } else {
                tempShape.end = shiftDown ? ApplyShiftConstraint(tempShape.type, tempShape.start, pt) : pt;
                InvalidateRect(hWnd, nullptr, FALSE);
            }
        } else if (isSelecting) {
            if (isPossibleClick) {
                int dx = pt.x - startPos.x;
                int dy = pt.y - startPos.y;
                if (std::hypot(dx, dy) > 5.0) isPossibleClick = false;
            }
            selection.right = pt.x;
            selection.bottom = pt.y;
            InvalidateRect(hWnd, nullptr, FALSE);
        } else if (isResizing) {
            int dx = pt.x - dragStartPos.x;
            int dy = pt.y - dragStartPos.y;
            RECT r = dragStartRect;
            if (activeHandle == ResizeHandle::Move) {
                int rw = r.right - r.left;
                int rh = r.bottom - r.top;
                r.left = std::max(0L, std::min(static_cast<LONG>(screen.Width() - rw), r.left + dx));
                r.top  = std::max(0L, std::min(static_cast<LONG>(screen.Height() - rh), r.top + dy));
                r.right = r.left + rw;
                r.bottom = r.top + rh;
            } else {
                LONG left = r.left, top = r.top, right = r.right, bottom = r.bottom;
                if (activeHandle == ResizeHandle::TL || activeHandle == ResizeHandle::L || activeHandle == ResizeHandle::BL)
                    left = std::max(0L, std::min(right - kMinSelectionSize, left + dx));
                if (activeHandle == ResizeHandle::TR || activeHandle == ResizeHandle::R || activeHandle == ResizeHandle::BR)
                    right = std::min(static_cast<LONG>(screen.Width()), std::max(left + kMinSelectionSize, right + dx));
                if (activeHandle == ResizeHandle::TL || activeHandle == ResizeHandle::T || activeHandle == ResizeHandle::TR)
                    top = std::max(0L, std::min(bottom - kMinSelectionSize, top + dy));
                if (activeHandle == ResizeHandle::BL || activeHandle == ResizeHandle::B || activeHandle == ResizeHandle::BR)
                    bottom = std::min(static_cast<LONG>(screen.Height()), std::max(top + kMinSelectionSize, bottom + dy));
                r = RECT{ left, top, right, bottom };
            }
            selection = r;
            InvalidateRect(hWnd, nullptr, FALSE);
        } else if (!selectionDone) {
            // Pure-memory O(N_windows) Z-order hit test (zero DWM IPC!)
            if (g_config.IsWindowMode()) {
                RECT rcWin{};
                if (screen.HitTestWindow(pt, rcWin)) {
                    detectedWindowRect = rcWin;
                    hasDetectedWindow = true;
                } else {
                    hasDetectedWindow = false;
                }
            } else {
                hasDetectedWindow = false;
            }
            SetCursor(LoadCursorW(nullptr, IDC_CROSS));
            InvalidateRect(hWnd, nullptr, FALSE); // updates loupe + hovered window smoothly
        } else {
            // Post-selection idle cursor & toolbar hover handling
            ToolbarLayout mainLayout = BuildMainLayout();
            SubToolbarLayout subLayout = BuildSubLayout(mainLayout);

            bool onToolbarUi = (PtInRect(&mainLayout.barBox, pt) != FALSE);
            int nextHover = -1;
            for (size_t i = 0; i < mainLayout.buttons.size(); ++i) {
                if (PtInRect(&mainLayout.buttons[i].rect, pt)) {
                    nextHover = static_cast<int>(i);
                    break;
                }
            }

            bool onRoundInput = false;
            if (subLayout.kind != SubToolbarKind::None && PtInRect(&subLayout.box, pt)) {
                onToolbarUi = true;
                if (subLayout.kind == SubToolbarKind::Rectangle && PtInRect(&subLayout.roundValueRect, pt)) {
                    onRoundInput = true;
                }
            }

            if (onRoundInput != isHoveringRoundRadius) {
                isHoveringRoundRadius = onRoundInput;
                editingRoundRadiusStr.clear();
                InvalidateRect(hWnd, &subLayout.box, FALSE);
            }

            if (nextHover != hoveredButtonIndex) {
                hoveredButtonIndex = nextHover;
                // Invalidate toolbar + tooltip zone cleanly
                UINT dpi = ActiveUiDpi();
                RECT inv = mainLayout.barBox;
                inv.top -= DpiScale(36, dpi);
                inv.bottom += DpiScale(84, dpi);
                inv.left -= DpiScale(40, dpi);
                inv.right += DpiScale(40, dpi);
                InvalidateRect(hWnd, &inv, FALSE);
            }

            if (onRoundInput) {
                SetCursor(LoadCursorW(nullptr, IDC_IBEAM));
            } else if (onToolbarUi) {
                SetCursor(LoadCursorW(nullptr, IDC_HAND));
            } else if (longPreviewActive) {
                SetCursor(LoadCursorW(nullptr, IDC_ARROW));
            } else {
                UpdateCanvasCursor(pt);
            }
        }

        // Localized mosaic brush coverage circle repaint
        if (showMosaicCursor && !circleOnBuffer) {
            circleLastRect = MosaicCursorRect(mosaicCursorPt);
            InvalidateRect(hWnd, &circleLastRect, FALSE);
            circleOnBuffer = true;
        } else if (showMosaicCursor && circleOnBuffer) {
            RECT rcNew = MosaicCursorRect(mosaicCursorPt);
            RECT rcU{};
            UnionRect(&rcU, &rcNew, &circleLastRect);
            InvalidateRect(hWnd, &rcU, FALSE);
            circleLastRect = rcNew;
        } else if (circleOnBuffer) {
            InvalidateRect(hWnd, &circleLastRect, FALSE);
            circleOnBuffer = false;
        }
    }

    void UpdateCanvasCursor(POINT pt) {
        UINT dpi = ActiveUiDpi();
        if (const DrawingShape* selS = SelectedShape()) {
            if (selS->type == ShapeType::Text) {
                if (HitTestTextRotateHandle(*selS, pt, dpi)) {
                    SetCursor(LoadCursorW(nullptr, IDC_HAND));
                    return;
                }
                int rh = HitTestTextResizeHandle(*selS, pt, dpi);
                if (rh >= 0) {
                    SetCursor(LoadCursorW(nullptr, rh == 0 ? IDC_SIZENWSE : IDC_SIZENESW));
                    return;
                }
            }
        }

        if (isEditingText) {
            float ew = 0, eh = 0;
            if (IsPointInEditingText(pt, ew, eh)) {
                SetCursor(LoadCursorW(nullptr, IDC_SIZEALL));
                return;
            }
        }

        if (annotationMode == AnnotationMode::Mosaic && mosaicShapeMode == 0 && PtInRect(&selection, pt)) {
            showMosaicCursor = true;
            mosaicCursorPt = pt;
            SetCursor(nullptr);
            return;
        }

        if (annotationMode == AnnotationMode::None || annotationMode == AnnotationMode::Text) {
            for (int i = static_cast<int>(shapes.size()) - 1; i >= 0; --i) {
                if (annotationMode == AnnotationMode::Text && shapes[static_cast<size_t>(i)].type != ShapeType::Text) continue;
                if (HitTestShape(shapes[static_cast<size_t>(i)], pt)) {
                    SetCursor(LoadCursorW(nullptr, IDC_SIZEALL));
                    return;
                }
            }
        }

        if (annotationMode != AnnotationMode::None && PtInRect(&selection, pt)) {
            SetCursor(LoadCursorW(nullptr, IDC_CROSS));
            return;
        }

        switch (HitTestSelectionHandle(pt)) {
            case ResizeHandle::TL:
            case ResizeHandle::BR:   SetCursor(LoadCursorW(nullptr, IDC_SIZENWSE)); break;
            case ResizeHandle::TR:
            case ResizeHandle::BL:   SetCursor(LoadCursorW(nullptr, IDC_SIZENESW)); break;
            case ResizeHandle::T:
            case ResizeHandle::B:    SetCursor(LoadCursorW(nullptr, IDC_SIZENS)); break;
            case ResizeHandle::L:
            case ResizeHandle::R:    SetCursor(LoadCursorW(nullptr, IDC_SIZEWE)); break;
            case ResizeHandle::Move: SetCursor(LoadCursorW(nullptr, IDC_SIZEALL)); break;
            default:                 SetCursor(LoadCursorW(nullptr, IDC_CROSS)); break;
        }
    }

    void OnLButtonDblClk(POINT pt) {
        if (!selectionDone || longPreviewActive) return;

        // Allow double-clicking ANY text shape in ANY mode to edit it inline!
        for (int i = static_cast<int>(shapes.size()) - 1; i >= 0; --i) {
            auto& shp = shapes[static_cast<size_t>(i)];
            if (shp.type != ShapeType::Text || shp.text.empty()) continue;
            if (shp.origW <= 0.0f) {
                Gdiplus::Graphics g(screen.DoubleBufferDC());
                EnsureTextShapeMeasured(g, shp);
            }
            if (HitTestShape(shp, pt)) {
                CommitEditingText();
                isEditingText = true;
                editingOrigIndex = i; // preserved in shapes[] so Esc restores safely!
                editingText = shp.text;
                editingSelectAll = false;
                editingCaretIndex = static_cast<int>(editingText.size());
                editTextPos.x = static_cast<LONG>(std::lround((shp.start.x + shp.end.x) * 0.5f - shp.origW * 0.5f));
                editTextPos.y = static_cast<LONG>(std::lround((shp.start.y + shp.end.y) * 0.5f - shp.origH * 0.5f));
                editAngle = shp.angle;
                editScale = shp.scale;
                currentColor = shp.color;
                currentThickness = shp.thickness;
                currentFontSize = shp.fontSize;
                currentFontFamily = shp.fontFamily;
                currentFontStyle = shp.fontStyle;
                selectedIndex = i;
                annotationMode = AnnotationMode::Text;
                SetTimer(hWnd, kTimerCaret, 500, nullptr);
                InvalidateRect(hWnd, nullptr, FALSE);
                return;
            }
        }
    }

    bool HandleSubToolbarClick(const SubToolbarLayout& sub, POINT pt) {
        if (sub.kind == SubToolbarKind::None || !PtInRect(&sub.box, pt)) return false;

        DrawingShape* selS = SelectedShape();

        if (sub.kind == SubToolbarKind::Mosaic) {
            if (PtInRect(&sub.chipBrush, pt)) {
                mosaicShapeMode = 0;
                InvalidateRect(hWnd, nullptr, FALSE);
                return true;
            }
            if (PtInRect(&sub.chipRect, pt)) {
                mosaicShapeMode = 1;
                InvalidateRect(hWnd, nullptr, FALSE);
                return true;
            }
            if (PtInRect(&sub.chipPixel, pt) || PtInRect(&sub.chipBlur, pt)) {
                int newStyle = PtInRect(&sub.chipBlur, pt) ? 1 : 0;
                g_config.mosaic_style = newStyle;
                SaveConfig();
                if (selS && (selS->type == ShapeType::MosaicBrush || selS->type == ShapeType::MosaicRect)) {
                    history.RecordBeforeChange(shapes);
                    selS->mosaicStyle = newStyle;
                }
                InvalidateRect(hWnd, nullptr, FALSE);
                return true;
            }
            if (mosaicShapeMode == 0 && PtInRect(&sub.brushSliderHit, pt)) {
                mosaicSliderDrag = 1;
                draggingSliderTrack = sub.brushSliderTrack;
                draggingSliderStrip = sub.brushSliderStrip;
                g_config.mosaic_brush = SliderValueFromX(pt.x, draggingSliderTrack, kMosaicBrushMin, kMosaicBrushMax);
                SetCapture(hWnd);
                showMosaicCursor = true;
                mosaicCursorPt = pt;
                circleLastRect = MosaicCursorRect(pt);
                circleOnBuffer = true;
                InvalidateRect(hWnd, &draggingSliderStrip, FALSE);
                InvalidateRect(hWnd, &circleLastRect, FALSE);
                return true;
            }
            if (PtInRect(&sub.qualitySliderHit, pt)) {
                mosaicSliderDrag = 2;
                draggingSliderTrack = sub.qualitySliderTrack;
                draggingSliderStrip = sub.qualitySliderStrip;
                int v = SliderValueFromX(pt.x, draggingSliderTrack, kMosaicBlockMin, kMosaicBlockMax);
                g_config.mosaic_block = v;
                if (selS && (selS->type == ShapeType::MosaicBrush || selS->type == ShapeType::MosaicRect)) {
                    preTransformSnapshot = shapes;
                    selS->mosaicBlock = v;
                    shapeMovedDuringDrag = true;
                }
                SetCapture(hWnd);
                InvalidateRect(hWnd, nullptr, FALSE);
                return true;
            }
            return true;
        }

        if (sub.kind == SubToolbarKind::Text) {
            auto applySize = [&](int delta) {
                int cur = (!isEditingText && selS && selS->type == ShapeType::Text) ? selS->fontSize : currentFontSize;
                int next = std::max(8, std::min(120, cur + delta));
                currentFontSize = next;
                if (!isEditingText && selS && selS->type == ShapeType::Text) {
                    history.RecordBeforeChange(shapes);
                    selS->fontSize = next;
                    selS->origW = 0.0f;
                }
                InvalidateRect(hWnd, nullptr, FALSE);
            };
            if (PtInRect(&sub.fontDecRect, pt)) { applySize(-2); return true; }
            if (PtInRect(&sub.fontIncRect, pt)) { applySize(+2); return true; }
            if (PtInRect(&sub.fontFamilyRect, pt)) {
                std::wstring fam = (!isEditingText && selS && selS->type == ShapeType::Text) ? selS->fontFamily : currentFontFamily;
                int sz = (!isEditingText && selS && selS->type == ShapeType::Text) ? selS->fontSize : currentFontSize;
                int st = (!isEditingText && selS && selS->type == ShapeType::Text) ? selS->fontStyle : currentFontStyle;
                if (PromptForFont(hWnd, fam, sz, st)) {
                    currentFontFamily = fam;
                    currentFontSize = sz;
                    currentFontStyle = st;
                    if (!isEditingText && selS && selS->type == ShapeType::Text) {
                        history.RecordBeforeChange(shapes);
                        selS->fontFamily = fam;
                        selS->fontSize = sz;
                        selS->fontStyle = st;
                        selS->origW = 0.0f;
                    }
                }
                SetForegroundWindow(hWnd);
                SetFocus(hWnd);
                InvalidateRect(hWnd, nullptr, FALSE);
                return true;
            }
        } else {
            // Thickness / Step size buttons
            bool isHi = (annotationMode == AnnotationMode::Highlighter) || (selS && selS->type == ShapeType::Highlighter);
            bool isStep = (sub.kind == SubToolbarKind::StepBadge);
            int values[3] = { 2, 4, 8 };
            if (isHi) { values[0] = 14; values[1] = 22; values[2] = 34; }
            else if (isStep) { values[0] = 24; values[1] = 30; values[2] = 38; }

            for (int i = 0; i < 3; ++i) {
                if (PtInRect(&sub.sizeButtons[i], pt)) {
                    if (isHi) currentHighlighterThickness = values[i];
                    else if (isStep) currentStepDiameter = values[i];
                    else currentThickness = values[i];
                    if (selS) {
                        history.RecordBeforeChange(shapes);
                        selS->thickness = values[i];
                    }
                    InvalidateRect(hWnd, nullptr, FALSE);
                    return true;
                }
            }

            if (sub.kind == SubToolbarKind::Rectangle) {
                auto applyRound = [&](int delta) {
                    int cur = (selS && selS->type == ShapeType::Rectangle) ? selS->roundRadius : g_config.round_radius;
                    int next = std::max(kRoundRadiusMin, std::min(kRoundRadiusMax, cur + delta));
                    g_config.round_radius = next;
                    SaveConfig();
                    if (selS && selS->type == ShapeType::Rectangle) {
                        history.RecordBeforeChange(shapes);
                        selS->roundRadius = next;
                    }
                    InvalidateRect(hWnd, nullptr, FALSE);
                };
                if (PtInRect(&sub.roundDecRect, pt)) { applyRound(-5); return true; }
                if (PtInRect(&sub.roundIncRect, pt)) { applyRound(+5); return true; }
            }
        }

        // Color swatches
        if (sub.hasColors) {
            const uint32_t* presets = GetPresetColors();
            for (int i = 0; i < 12; ++i) {
                if (!PtInRect(&sub.colorSwatches[i], pt)) continue;
                uint32_t picked = currentColor;
                bool apply = false;
                if (i < 7) {
                    picked = presets[i];
                    apply = true;
                } else if (i < 11) {
                    activeCustomSlotIndex = i - 7;
                    picked = g_config.custom_colors[activeCustomSlotIndex];
                    apply = true;
                } else {
                    uint32_t tempCol = g_config.custom_colors[activeCustomSlotIndex];
                    if (PromptForColor(hWnd, tempCol)) {
                        g_config.custom_colors[activeCustomSlotIndex] = tempCol;
                        SaveConfig();
                        picked = tempCol;
                        apply = true;
                    }
                    SetForegroundWindow(hWnd);
                    SetFocus(hWnd);
                }
                if (apply) {
                    currentColor = picked;
                    if (selS) {
                        history.RecordBeforeChange(shapes);
                        selS->color = picked;
                    }
                }
                InvalidateRect(hWnd, nullptr, FALSE);
                return true;
            }
        }
        return true; // swallow click inside sub-toolbar chrome
    }

    void OnLButtonDown(POINT pt) {
        if (!selectionDone) {
            startPos = pt;
            selection = RECT{ pt.x, pt.y, pt.x, pt.y };
            isSelecting = true;
            isPossibleClick = g_config.IsWindowMode();
            SetCapture(hWnd);
            InvalidateRect(hWnd, nullptr, FALSE);
            return;
        }

        ToolbarLayout mainLayout = BuildMainLayout();
        SubToolbarLayout subLayout = BuildSubLayout(mainLayout);

        if (HandleSubToolbarClick(subLayout, pt)) return;

        for (size_t i = 0; i < mainLayout.buttons.size(); ++i) {
            if (PtInRect(&mainLayout.buttons[i].rect, pt)) {
                if (mainLayout.buttons[i].enabled) {
                    hoveredButtonIndex = static_cast<int>(i);
                    HandleToolbarAction(mainLayout.buttons[i].action);
                }
                return;
            }
        }
        if (PtInRect(&mainLayout.barBox, pt)) return;
        if (longPreviewActive) return;

        UINT dpi = ActiveUiDpi();

        // Check selected text handles first (even if outside selection border slightly!)
        if (DrawingShape* selS = SelectedShape()) {
            if (selS->type == ShapeType::Text && !selS->text.empty() && selS->origW > 0.0f) {
                float cx = (selS->start.x + selS->end.x) * 0.5f;
                float cy = (selS->start.y + selS->end.y) * 0.5f;
                if (HitTestTextRotateHandle(*selS, pt, dpi)) {
                    preTransformSnapshot = shapes;
                    shapeMovedDuringDrag = false;
                    isRotatingText = true;
                    initialMouseAngle = std::atan2(pt.y - cy, pt.x - cx) * 180.0f / 3.14159265f;
                    initialTextAngle = selS->angle;
                    SetCapture(hWnd);
                    return;
                }
                int rh = HitTestTextResizeHandle(*selS, pt, dpi);
                if (rh >= 0) {
                    preTransformSnapshot = shapes;
                    shapeMovedDuringDrag = false;
                    isResizingText = true;

                    float lxDrag = 0, lyDrag = 0, lxOpp = 0, lyOpp = 0;
                    if (rh == 0)      { lxDrag = -selS->origW * 0.5f; lyDrag = -selS->origH * 0.5f; lxOpp =  selS->origW * 0.5f; lyOpp =  selS->origH * 0.5f; }
                    else if (rh == 1) { lxDrag =  selS->origW * 0.5f; lyDrag = -selS->origH * 0.5f; lxOpp = -selS->origW * 0.5f; lyOpp =  selS->origH * 0.5f; }
                    else              { lxDrag = -selS->origW * 0.5f; lyDrag =  selS->origH * 0.5f; lxOpp =  selS->origW * 0.5f; lyOpp = -selS->origH * 0.5f; }

                    float rad = selS->angle * 3.14159265f / 180.0f;
                    float c = std::cos(rad), s = std::sin(rad);
                    fixedOppositeX = cx + (lxOpp * selS->scale * c - lyOpp * selS->scale * s);
                    fixedOppositeY = cy + (lxOpp * selS->scale * s + lyOpp * selS->scale * c);
                    float dragX = cx + (lxDrag * selS->scale * c - lyDrag * selS->scale * s);
                    float dragY = cy + (lxDrag * selS->scale * s + lyDrag * selS->scale * c);
                    float vx = dragX - fixedOppositeX;
                    float vy = dragY - fixedOppositeY;
                    float dInit = std::hypot(vx, vy);
                    if (dInit > 1e-3f) {
                        initialScreenDirX = vx / dInit;
                        initialScreenDirY = vy / dInit;
                    }
                    diagonalLocalLength = std::hypot(lxDrag - lxOpp, lyDrag - lyOpp);
                    SetCapture(hWnd);
                    return;
                }
            }
        }

        // Drag active editing text box if clicked inside it
        if (isEditingText) {
            float ew = 0, eh = 0;
            if (IsPointInEditingText(pt, ew, eh)) {
                isDraggingEditingText = true;
                editingDragOffset = POINT{ pt.x - editTextPos.x, pt.y - editTextPos.y };
                SetCapture(hWnd);
                return;
            }
        }

        // Inside selection area: draw new annotation OR select/drag existing annotation
        if (PtInRect(&selection, pt)) {
            if (annotationMode == AnnotationMode::None) {
                // Pointer mode: hit-test ANY existing shape to select and drag!
                for (int i = static_cast<int>(shapes.size()) - 1; i >= 0; --i) {
                    if (HitTestShape(shapes[static_cast<size_t>(i)], pt)) {
                        selectedIndex = i;
                        preTransformSnapshot = shapes;
                        shapeMovedDuringDrag = false;
                        isDraggingShape = true;
                        shapeDragLastPt = pt;
                        currentColor = shapes[static_cast<size_t>(i)].color;
                        SetCapture(hWnd);
                        InvalidateRect(hWnd, nullptr, FALSE);
                        return;
                    }
                }
                // Clicked empty area inside selection in pointer mode -> deselect shape & allow moving selection
                selectedIndex = -1;
            } else if (annotationMode == AnnotationMode::Text) {
                // Hit-test existing text shapes to select/move
                for (int i = static_cast<int>(shapes.size()) - 1; i >= 0; --i) {
                    auto& shp = shapes[static_cast<size_t>(i)];
                    if (shp.type != ShapeType::Text || shp.text.empty()) continue;
                    if (shp.origW <= 0.0f) {
                        Gdiplus::Graphics g(screen.DoubleBufferDC());
                        EnsureTextShapeMeasured(g, shp);
                    }
                    if (HitTestShape(shp, pt)) {
                        CommitEditingText();
                        selectedIndex = i;
                        preTransformSnapshot = shapes;
                        shapeMovedDuringDrag = false;
                        isDraggingShape = true;
                        shapeDragLastPt = pt;
                        currentColor = shp.color;
                        SetCapture(hWnd);
                        InvalidateRect(hWnd, nullptr, FALSE);
                        return;
                    }
                }
                // Clicked blank spot -> commit current text and start a new text box
                CommitEditingText();
                selectedIndex = -1;
                BeginEditingNewText(pt);
                InvalidateRect(hWnd, nullptr, FALSE);
                return;
            } else if (annotationMode == AnnotationMode::Step) {
                // Instant placement of auto-numbered step badge
                CommitEditingText();
                DrawingShape stepShp;
                stepShp.type = ShapeType::Step;
                stepShp.start = pt;
                stepShp.end = pt;
                stepShp.color = currentColor;
                stepShp.thickness = currentStepDiameter;
                stepShp.stepNumber = NextStepNumber(shapes);
                history.RecordBeforeChange(shapes);
                shapes.push_back(std::move(stepShp));
                selectedIndex = static_cast<int>(shapes.size()) - 1;
                InvalidateRect(hWnd, nullptr, FALSE);
                return;
            } else {
                // Begin drawing Rect / Circle / Arrow / Pencil / Highlighter / Mosaic
                CommitEditingText();
                selectedIndex = -1;
                isDrawingShape = true;
                tempShape = DrawingShape{};
                tempShape.start = pt;
                tempShape.end = pt;
                tempShape.color = currentColor;
                tempShape.thickness = currentThickness;
                tempShape.roundRadius = g_config.round_radius;
                tempShape.mosaicBlock = g_config.mosaic_block;
                tempShape.mosaicStyle = g_config.mosaic_style;

                switch (annotationMode) {
                    case AnnotationMode::Rectangle:   tempShape.type = ShapeType::Rectangle; break;
                    case AnnotationMode::Circle:      tempShape.type = ShapeType::Circle; break;
                    case AnnotationMode::Arrow:       tempShape.type = ShapeType::Arrow; break;
                    case AnnotationMode::Pencil:
                        tempShape.type = ShapeType::Pencil;
                        tempShape.points.push_back(pt);
                        break;
                    case AnnotationMode::Highlighter:
                        tempShape.type = ShapeType::Highlighter;
                        tempShape.thickness = currentHighlighterThickness;
                        tempShape.points.push_back(pt);
                        break;
                    case AnnotationMode::Mosaic:
                        tempShape.type = (mosaicShapeMode == 1) ? ShapeType::MosaicRect : ShapeType::MosaicBrush;
                        if (mosaicShapeMode == 0) {
                            tempShape.thickness = g_config.mosaic_brush;
                            tempShape.points.push_back(pt);
                        }
                        break;
                    default: break;
                }
                SetCapture(hWnd);
                return;
            }
        }

        // Resize/Move selection handles OR click outside selection to re-select
        CommitEditingText();
        selectedIndex = -1;
        ResizeHandle rh = HitTestSelectionHandle(pt);
        if (rh != ResizeHandle::None) {
            isResizing = true;
            activeHandle = rh;
            dragStartPos = pt;
            dragStartRect = selection;
            SetCapture(hWnd);
            InvalidateRect(hWnd, nullptr, FALSE);
        } else {
            // Reset selection cleanly (respecting capture_mode and clearing undo history!)
            selectionDone = false;
            shapes.clear();
            history.Clear();
            annotationMode = AnnotationMode::None;
            startPos = pt;
            selection = RECT{ pt.x, pt.y, pt.x, pt.y };
            isSelecting = true;
            isPossibleClick = g_config.IsWindowMode();
            SetCapture(hWnd);
            InvalidateRect(hWnd, nullptr, FALSE);
        }
    }

    void OnLButtonUp(POINT pt) {
        if (mosaicSliderDrag != 0) {
            bool wasQuality = (mosaicSliderDrag == 2);
            mosaicSliderDrag = 0;
            ReleaseCapture();
            SaveConfig(); // persist mosaic_brush / mosaic_block!
            if (wasQuality && shapeMovedDuringDrag) {
                history.RecordBeforeChange(preTransformSnapshot);
                shapeMovedDuringDrag = false;
            }
            InvalidateRect(hWnd, nullptr, FALSE);
            return;
        }
        if (isRotatingText) {
            isRotatingText = false;
            ReleaseCapture();
            if (shapeMovedDuringDrag) {
                history.RecordBeforeChange(preTransformSnapshot);
                shapeMovedDuringDrag = false;
            }
            InvalidateRect(hWnd, nullptr, FALSE);
            return;
        }
        if (isResizingText) {
            isResizingText = false;
            ReleaseCapture();
            if (shapeMovedDuringDrag) {
                history.RecordBeforeChange(preTransformSnapshot);
                shapeMovedDuringDrag = false;
            }
            InvalidateRect(hWnd, nullptr, FALSE);
            return;
        }
        if (isDraggingEditingText) {
            isDraggingEditingText = false;
            ReleaseCapture();
            InvalidateRect(hWnd, nullptr, FALSE);
            return;
        }
        if (isDraggingShape) {
            isDraggingShape = false;
            ReleaseCapture();
            if (shapeMovedDuringDrag) {
                history.RecordBeforeChange(preTransformSnapshot);
                shapeMovedDuringDrag = false;
            }
            InvalidateRect(hWnd, nullptr, FALSE);
            return;
        }
        if (isDrawingShape) {
            isDrawingShape = false;
            ReleaseCapture();
            bool shouldAdd = false;
            if (tempShape.type == ShapeType::Pencil ||
                tempShape.type == ShapeType::Highlighter ||
                tempShape.type == ShapeType::MosaicBrush) {
                shouldAdd = (tempShape.points.size() >= 2);
            } else {
                shouldAdd = (std::hypot(tempShape.end.x - tempShape.start.x,
                                        tempShape.end.y - tempShape.start.y) > 4.0);
            }
            if (shouldAdd) {
                history.RecordBeforeChange(shapes);
                shapes.push_back(std::move(tempShape));
            }
            InvalidateRect(hWnd, nullptr, FALSE);
            return;
        }
        if (isSelecting) {
            isSelecting = false;
            ReleaseCapture();
            if (isPossibleClick) {
                if (hasDetectedWindow) {
                    selection = detectedWindowRect;
                    selectionDone = true;
                    hasDetectedWindow = false;
                    StartToolbarSlideIn();
                } else {
                    selection = RECT{ 0, 0, 0, 0 };
                    selectionDone = false;
                }
            } else {
                selection.left   = std::max(0L, std::min(startPos.x, pt.x));
                selection.top    = std::max(0L, std::min(startPos.y, pt.y));
                selection.right  = std::min(static_cast<LONG>(screen.Width()), std::max(startPos.x, pt.x));
                selection.bottom = std::min(static_cast<LONG>(screen.Height()), std::max(startPos.y, pt.y));
                if ((selection.right - selection.left) > kMinSelectionSize &&
                    (selection.bottom - selection.top) > kMinSelectionSize) {
                    selectionDone = true;
                    StartToolbarSlideIn();
                } else {
                    selection = RECT{ 0, 0, 0, 0 };
                    selectionDone = false;
                }
            }
            InvalidateRect(hWnd, nullptr, FALSE);
            return;
        }
        if (isResizing) {
            isResizing = false;
            activeHandle = ResizeHandle::None;
            ReleaseCapture();
            if ((selection.right - selection.left) <= kMinSelectionSize ||
                (selection.bottom - selection.top) <= kMinSelectionSize) {
                selection = RECT{ 0, 0, 0, 0 };
                selectionDone = false;
            }
            InvalidateRect(hWnd, nullptr, FALSE);
        }
    }

    void OnKeyDown(WPARAM vk) {
        if (imeComposing) return;

        bool ctrl = (GetKeyState(VK_CONTROL) & 0x8000) != 0;
        bool shift = (GetKeyState(VK_SHIFT) & 0x8000) != 0;

        // Color picker copy shortcut ('C' while loupe is visible)
        if (!ctrl && !isEditingText && !isHoveringRoundRadius && vk == 'C') {
            bool loupeVisible = (!selectionDone || isSelecting || (isResizing && activeHandle != ResizeHandle::Move));
            if (loupeVisible && hasMousePos) {
                uint8_t r = 0, g = 0, b = 0;
                if (screen.GetPixelRgb(lastMousePt.x, lastMousePt.y, r, g, b)) {
                    wchar_t hexBuf[16] = {};
                    swprintf_s(hexBuf, L"#%02X%02X%02X", r, g, b);
                    if (CopyTextToClipboard(hexBuf)) {
                        copiedHexFeedback = hexBuf;
                        copiedHexExpireTick = GetTickCount() + 1200;
                        SetTimer(hWnd, kTimerColorFeedback, 150, nullptr);
                        InvalidateRect(hWnd, nullptr, FALSE);
                    }
                }
                return;
            }
        }

        // Round radius direct typing Backspace
        if (isHoveringRoundRadius) {
            if (vk == VK_BACK && !editingRoundRadiusStr.empty()) {
                editingRoundRadiusStr.pop_back();
                int val = editingRoundRadiusStr.empty() ? 0 : static_cast<int>(wcstol(editingRoundRadiusStr.c_str(), nullptr, 10));
                g_config.round_radius = std::max(kRoundRadiusMin, std::min(kRoundRadiusMax, val));
                SaveConfig();
                if (auto* selS = SelectedShape(); selS && selS->type == ShapeType::Rectangle) {
                    selS->roundRadius = g_config.round_radius;
                }
                InvalidateRect(hWnd, nullptr, FALSE);
            }
            return;
        }

        // Text inline editing keys
        if (isEditingText) {
            if (ctrl && vk == 'A') {
                editingSelectAll = true;
                editingCaretIndex = static_cast<int>(editingText.size());
                InvalidateRect(hWnd, nullptr, FALSE);
                return;
            }
            if (ctrl && vk == 'C') {
                if (!editingText.empty()) CopyTextToClipboard(editingText);
                return;
            }
            if (ctrl && vk == 'V') {
                std::wstring pasted = ReadClipboardText(hWnd);
                if (!pasted.empty()) {
                    if (editingSelectAll) {
                        editingText.clear();
                        editingCaretIndex = 0;
                        editingSelectAll = false;
                    }
                    editingText.insert(static_cast<size_t>(editingCaretIndex), pasted);
                    editingCaretIndex += static_cast<int>(pasted.size());
                    InvalidateRect(hWnd, nullptr, FALSE);
                }
                return;
            }
            if (vk == VK_BACK) {
                if (editingSelectAll) {
                    editingText.clear();
                    editingCaretIndex = 0;
                    editingSelectAll = false;
                    InvalidateRect(hWnd, nullptr, FALSE);
                } else if (DeletePrevCodePoint(editingText, editingCaretIndex)) {
                    InvalidateRect(hWnd, nullptr, FALSE);
                }
            } else if (vk == VK_DELETE) {
                if (editingSelectAll) {
                    editingText.clear();
                    editingCaretIndex = 0;
                    editingSelectAll = false;
                    InvalidateRect(hWnd, nullptr, FALSE);
                } else if (DeleteNextCodePoint(editingText, editingCaretIndex)) {
                    InvalidateRect(hWnd, nullptr, FALSE);
                }
            } else if (vk == VK_LEFT) {
                editingSelectAll = false;
                if (MoveCaretLeft(editingText, editingCaretIndex)) InvalidateRect(hWnd, nullptr, FALSE);
            } else if (vk == VK_RIGHT) {
                editingSelectAll = false;
                if (MoveCaretRight(editingText, editingCaretIndex)) InvalidateRect(hWnd, nullptr, FALSE);
            } else if (vk == VK_HOME) {
                editingSelectAll = false;
                editingCaretIndex = 0;
                InvalidateRect(hWnd, nullptr, FALSE);
            } else if (vk == VK_END) {
                editingSelectAll = false;
                editingCaretIndex = static_cast<int>(editingText.size());
                InvalidateRect(hWnd, nullptr, FALSE);
            } else if (vk == VK_RETURN) {
                if (shift) {
                    if (editingSelectAll) {
                        editingText.clear();
                        editingCaretIndex = 0;
                        editingSelectAll = false;
                    }
                    editingText.insert(static_cast<size_t>(editingCaretIndex), 1, L'\n');
                    ++editingCaretIndex;
                } else {
                    CommitEditingText();
                }
                InvalidateRect(hWnd, nullptr, FALSE);
            } else if (vk == VK_ESCAPE) {
                // Safely cancels edit without deleting existing shape!
                ResetEditingTextState();
                InvalidateRect(hWnd, nullptr, FALSE);
            }
            return;
        }

        // Global overlay shortcuts
        if (ctrl && vk == 'Z' && shift) { HandleToolbarAction(ToolAction::Redo); return; }
        if (ctrl && vk == 'Y')          { HandleToolbarAction(ToolAction::Redo); return; }
        if (ctrl && vk == 'Z')          { HandleToolbarAction(ToolAction::Undo); return; }
        if (ctrl && vk == 'S' && selectionDone) { DoSaveAs(); return; }
        if (ctrl && vk == 'C' && selectionDone) { DoConfirm(); return; }
        if (vk == VK_RETURN && selectionDone)   { DoConfirm(); return; }
        if ((vk == 'T') && selectionDone)       { DoPin(); return; }

        // Delete currently selected shape (with full Undo support!)
        if ((vk == VK_DELETE || vk == VK_BACK) && SelectedShape()) {
            history.RecordBeforeChange(shapes);
            shapes.erase(shapes.begin() + selectedIndex);
            selectedIndex = -1;
            InvalidateRect(hWnd, nullptr, FALSE);
            return;
        }

        // Quick tool hotkeys 1..8
        if (!ctrl && selectionDone && !longPreviewActive && vk >= '1' && vk <= '8') {
            static constexpr AnnotationMode kModes[8] = {
                AnnotationMode::Rectangle, AnnotationMode::Circle, AnnotationMode::Arrow,
                AnnotationMode::Pencil, AnnotationMode::Highlighter, AnnotationMode::Mosaic,
                AnnotationMode::Step, AnnotationMode::Text
            };
            ToggleAnnotationMode(kModes[vk - '1']);
            return;
        }

        // Arrow keys: 1px (or 10px with Ctrl) fine selection nudge; Shift + Arrow resizes selection
        if (selectionDone && !longPreviewActive &&
            (vk == VK_LEFT || vk == VK_RIGHT || vk == VK_UP || vk == VK_DOWN)) {
            int step = ctrl ? 10 : 1;
            int dx = (vk == VK_LEFT ? -step : (vk == VK_RIGHT ? step : 0));
            int dy = (vk == VK_UP   ? -step : (vk == VK_DOWN  ? step : 0));
            if (shift) {
                selection.right  = std::max(selection.left + kMinSelectionSize,
                                            std::min(static_cast<LONG>(screen.Width()), selection.right + dx));
                selection.bottom = std::max(selection.top + kMinSelectionSize,
                                            std::min(static_cast<LONG>(screen.Height()), selection.bottom + dy));
            } else {
                int rw = selection.right - selection.left;
                int rh = selection.bottom - selection.top;
                selection.left = std::max(0L, std::min(static_cast<LONG>(screen.Width() - rw), selection.left + dx));
                selection.top  = std::max(0L, std::min(static_cast<LONG>(screen.Height() - rh), selection.top + dy));
                selection.right  = selection.left + rw;
                selection.bottom = selection.top + rh;
            }
            InvalidateRect(hWnd, nullptr, FALSE);
            return;
        }

        if (vk == VK_ESCAPE) {
            SendMessageW(hWnd, WM_CLOSE, 0, 0);
        }
    }

    void OnChar(wchar_t ch) {
        if (isHoveringRoundRadius) {
            if (ch >= L'0' && ch <= L'9' && editingRoundRadiusStr.size() < 2) {
                editingRoundRadiusStr.push_back(ch);
                int val = static_cast<int>(wcstol(editingRoundRadiusStr.c_str(), nullptr, 10));
                g_config.round_radius = std::max(kRoundRadiusMin, std::min(kRoundRadiusMax, val));
                SaveConfig();
                if (auto* selS = SelectedShape(); selS && selS->type == ShapeType::Rectangle) {
                    selS->roundRadius = g_config.round_radius;
                }
                InvalidateRect(hWnd, nullptr, FALSE);
            }
            return;
        }
        if (isEditingText && ch >= 32 && ch != 127) {
            if (editingSelectAll) {
                editingText.clear();
                editingCaretIndex = 0;
                editingSelectAll = false;
            }
            editingText.insert(static_cast<size_t>(editingCaretIndex), 1, ch);
            ++editingCaretIndex;
            InvalidateRect(hWnd, nullptr, FALSE);
        }
    }

    void OnMouseWheel(int delta) {
        if (isHoveringRoundRadius) {
            int next = std::max(kRoundRadiusMin, std::min(kRoundRadiusMax, g_config.round_radius + (delta > 0 ? 1 : -1)));
            g_config.round_radius = next;
            SaveConfig();
            if (auto* selS = SelectedShape(); selS && selS->type == ShapeType::Rectangle) {
                selS->roundRadius = next;
            }
            InvalidateRect(hWnd, nullptr, FALSE);
            return;
        }

        if (auto* selS = SelectedShape()) {
            history.RecordBeforeChange(shapes);
            if (selS->type == ShapeType::Text) {
                selS->fontSize = std::max(8, std::min(120, selS->fontSize + (delta > 0 ? 2 : -2)));
                selS->origW = 0.0f;
                currentFontSize = selS->fontSize;
            } else if (selS->type == ShapeType::Step) {
                selS->thickness = std::max(18, std::min(60, selS->thickness + (delta > 0 ? 2 : -2)));
                currentStepDiameter = selS->thickness;
            } else if (selS->type == ShapeType::Highlighter) {
                selS->thickness = std::max(8, std::min(64, selS->thickness + (delta > 0 ? 2 : -2)));
                currentHighlighterThickness = selS->thickness;
            } else {
                selS->thickness = std::max(1, std::min(24, selS->thickness + (delta > 0 ? 1 : -1)));
                currentThickness = selS->thickness;
            }
            InvalidateRect(hWnd, nullptr, FALSE);
        } else if (annotationMode == AnnotationMode::Mosaic && mosaicShapeMode == 0) {
            // Wheel adjusts mosaic brush size live while hovering canvas!
            g_config.mosaic_brush = std::max(kMosaicBrushMin, std::min(kMosaicBrushMax, g_config.mosaic_brush + (delta > 0 ? 4 : -4)));
            SaveConfig();
            InvalidateRect(hWnd, nullptr, FALSE);
        }
    }
};

std::unique_ptr<OverlaySession> g_overlaySession;

LRESULT CALLBACK OverlayWndProc(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    if (g_overlaySession && (g_overlaySession->hWnd == hWnd || msg == WM_NCCREATE)) {
        if (msg == WM_NCCREATE) g_overlaySession->hWnd = hWnd;
        return g_overlaySession->HandleMessage(msg, wParam, lParam);
    }
    return DefWindowProcW(hWnd, msg, wParam, lParam);
}

} // namespace

bool IsOverlayActive() {
    return g_overlaySession && g_overlaySession->hWnd != nullptr && IsWindow(g_overlaySession->hWnd);
}

HWND GetOverlayHwnd() {
    return g_overlaySession ? g_overlaySession->hWnd : nullptr;
}

void CloseOverlayIfActive() {
    if (g_overlaySession && g_overlaySession->hWnd && IsWindow(g_overlaySession->hWnd)) {
        SendMessageW(g_overlaySession->hWnd, WM_CLOSE, 0, 0);
    }
    g_overlaySession.reset();
}

void StartOverlayCapture() {
    if (IsOverlayActive()) return;

    HotkeyManager::Instance().StopHooks();

    auto session = std::make_unique<OverlaySession>();
    if (!session->screen.Capture(nullptr, g_app.hWndMain, GetSettingsWindowHwnd())) {
        HotkeyManager::Instance().StartHooks();
        return;
    }

    session->mosaic.BindSource(session->screen.SourceBgra(), session->screen.SourceStride(),
                               session->screen.Width(), session->screen.Height());

    static bool s_registered = false;
    if (!s_registered) {
        WNDCLASSEXW wc{};
        wc.cbSize = sizeof(wc);
        wc.style = CS_HREDRAW | CS_VREDRAW | CS_DBLCLKS;
        wc.lpfnWndProc = OverlayWndProc;
        wc.hInstance = g_app.hInstance;
        wc.hCursor = LoadCursorW(nullptr, IDC_CROSS);
        wc.lpszClassName = kOverlayWindowClass;
        RegisterClassExW(&wc);
        s_registered = true;
    }

    POINT cursor{};
    GetCursorPos(&cursor);
    session->lastMousePt = POINT{ cursor.x - session->screen.ScreenX(), cursor.y - session->screen.ScreenY() };
    session->hasMousePos = true;
    if (g_config.IsWindowMode()) {
        RECT winRc{};
        if (session->screen.HitTestWindow(session->lastMousePt, winRc)) {
            session->detectedWindowRect = winRc;
            session->hasDetectedWindow = true;
        }
    }

    g_overlaySession = std::move(session);
    HWND hOverlay = CreateWindowExW(
        WS_EX_TOPMOST | WS_EX_TOOLWINDOW,
        kOverlayWindowClass,
        L"SnapCaptureOverlay",
        WS_POPUP | WS_VISIBLE,
        g_overlaySession->screen.ScreenX(), g_overlaySession->screen.ScreenY(),
        g_overlaySession->screen.Width(), g_overlaySession->screen.Height(),
        nullptr, nullptr, g_app.hInstance, nullptr);

    if (!hOverlay) {
        g_overlaySession.reset();
        HotkeyManager::Instance().StartHooks();
        return;
    }

    ShowWindow(hOverlay, SW_SHOW);
    UpdateWindow(hOverlay);
    SetForegroundWindow(hOverlay);
    SetFocus(hOverlay);
}

} // namespace snap
