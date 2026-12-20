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
constexpr float kPi = 3.14159265358979323846f;

enum class ResizeHandle {
    None = 0,
    TL, T, TR, R, BR, B, BL, L, Move
};

enum class EditTextHitZone {
    None = 0,
    Interior, // I-beam: click to place caret / drag to select text
    Border    // SizeAll: drag dashed frame rim to reposition text box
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
    std::wstring clean;
    clean.reserve(res.size());
    for (wchar_t c : res) {
        if (c == L'\r') continue;
        if (c == L'\n' || c >= 32) clean.push_back(c);
    }
    return clean;
}

// Measure advance width of a single line substring including trailing spaces accurately.
float MeasureLinePrefixWidth(Gdiplus::Graphics& g, Gdiplus::Font* font, const std::wstring& line, size_t count) {
    if (count == 0 || line.empty()) return 0.0f;
    size_t n = std::min(count, line.size());
    std::wstring sub = line.substr(0, n);
    // Use sentinel '|' to avoid GDI+ collapsing trailing spaces while keeping consistent font shaping
    std::wstring probe = sub + L"|";
    Gdiplus::StringFormat sf(Gdiplus::StringFormat::GenericTypographic());
    sf.SetFormatFlags(sf.GetFormatFlags() | Gdiplus::StringFormatFlagsMeasureTrailingSpaces);
    Gdiplus::RectF bAll, bPipe;
    g.MeasureString(probe.c_str(), -1, font, Gdiplus::PointF(0, 0), &sf, &bAll);
    g.MeasureString(L"|", -1, font, Gdiplus::PointF(0, 0), &sf, &bPipe);
    return std::max(0.0f, bAll.Width - bPipe.Width);
}

struct TextLineSpan {
    size_t startIdx = 0; // start offset in full text
    size_t length = 0;   // characters before '\n'
};

std::vector<TextLineSpan> SplitTextLines(const std::wstring& text) {
    std::vector<TextLineSpan> lines;
    size_t start = 0;
    for (size_t i = 0; i < text.size(); ++i) {
        if (text[i] == L'\n') {
            lines.push_back(TextLineSpan{ start, i - start });
            start = i + 1;
        }
    }
    lines.push_back(TextLineSpan{ start, text.size() - start });
    return lines;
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

    // Cursor & loupe state (with localized dirty-rect tracking)
    POINT lastMousePt{ -10000, -10000 };
    bool hasMousePos = false;
    bool hasLastLoupeRect = false;
    RECT lastLoupeRect{ 0, 0, 0, 0 };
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

    // Generic shape handle resize (Arrow endpoints 0/1; Rect/Circle/MosaicRect corners 0..3)
    bool isResizingGenericShape = false;
    int resizingGenericHandle = -1;
    RECT genericOrigRect{ 0, 0, 0, 0 };

    // Text rotate / resize state
    bool isRotatingText = false;
    float initialMouseAngle = 0.0f;
    float initialTextAngle = 0.0f;
    bool isResizingText = false;
    int resizingTextCorner = 0;
    float fixedOppositeX = 0.0f;
    float fixedOppositeY = 0.0f;
    float initialScreenDirX = 0.0f;
    float initialScreenDirY = 0.0f;
    float diagonalLocalLength = 0.0f;

    // Active inline text editing state (anchored strictly at visual top-left so edits never jump!)
    bool isEditingText = false;
    int editingOrigIndex = -1; // >=0 when re-editing existing shape (kept untouched until commit!)
    AnnotationMode modeBeforeReedit = AnnotationMode::None;
    bool restoreModeAfterEdit = false;

    std::wstring editingText;
    int editingCaretIndex = 0;
    int editingSelAnchor = 0; // range selection [min(anchor, caret), max(anchor, caret)]
    bool isSelectingEditText = false;

    float editAnchorX = 0.0f;
    float editAnchorY = 0.0f;
    float editAngle = 0.0f;
    float editScale = 1.0f;
    bool isDraggingEditingText = false;
    float editingDragOffsetX = 0.0f;
    float editingDragOffsetY = 0.0f;
    DWORD caretBlinkStartTick = 0;
    RECT lastEditInvalidRect{ 0, 0, 0, 0 };

    // IME inline composition state
    bool imeComposing = false;
    std::wstring imeComposition;
    int imeCaretInComp = 0;
    float editCaretScreenX = 0.0f;
    float editCaretScreenY = 0.0f;

    // Tool defaults (isolated from shapes[] during text editing so Esc restores 100% cleanly)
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
    RECT hoveredSubControlRect{ 0, 0, 0, 0 };
    bool hasHoveredSubControl = false;
    DWORD toolbarAnimStart = 0;

    // Long capture preview state (zero-copy direct DIBSection rendering + scroll/zoom inspection)
    bool pendingLongCapture = false;
    bool longPreviewActive = false;
    HBITMAP longFinalHbmp = nullptr;
    HDC longFinalDC = nullptr;
    int longFinalW = 0;
    int longFinalH = 0;
    double longPreviewScale = 1.0;
    double longFitScale = 1.0;
    double longReadScale = 1.0;
    double longScrollX = 0.0;
    double longScrollY = 0.0;
    bool isPanningLongPreview = false;
    POINT longPanLastPt{ 0, 0 };

    // Frame paint clip
    RECT paintRect{ 0, 0, 0, 0 };

    // ---------- Geometry & State Helpers ----------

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
        if (isEditingText) return nullptr; // Strictly isolate shapes[] while editing text
        if (selectedIndex >= 0 && selectedIndex < static_cast<int>(shapes.size())) {
            return &shapes[static_cast<size_t>(selectedIndex)];
        }
        return nullptr;
    }

    DrawingShape* SelectedShape() {
        if (isEditingText) return nullptr;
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

    RECT ComputeLoupeRect(POINT pt) const {
        UINT dpi = GetDpiForScreenPoint(POINT{ pt.x + screen.ScreenX(), pt.y + screen.ScreenY() });
        RECT mon = ActiveMonitorBoundsOverlay();
        auto S = [&](int px) { return DpiScale(px, dpi); };
        int cellPx = std::max(6, S(9));
        int magW = 15 * cellPx;
        int magH = 11 * cellPx;
        int cardW = magW + S(4);
        int cardH = magH + S(62) + S(4);
        int offset = S(20);
        int lx = pt.x + offset;
        int ly = pt.y + offset;
        if (lx + cardW > mon.right - S(6))  lx = pt.x - cardW - offset;
        if (ly + cardH > mon.bottom - S(6)) ly = pt.y - cardH - offset;
        if (lx < mon.left + S(4)) lx = mon.left + S(4);
        if (ly < mon.top + S(4))  ly = mon.top + S(4);
        return RECT{ lx - 4, ly - 4, lx + cardW + 8, ly + cardH + 8 };
    }

    void StartToolbarSlideIn() {
        toolbarAnimStart = GetTickCount();
        if (hWnd) SetTimer(hWnd, kTimerToolbarAnim, 16, nullptr);
    }

    void StopToolbarSlideIn() {
        toolbarAnimStart = 0;
        if (hWnd) KillTimer(hWnd, kTimerToolbarAnim);
    }

    void ResetCaretBlink() {
        caretBlinkStartTick = GetTickCount();
        if (hWnd && isEditingText) {
            SetTimer(hWnd, kTimerCaret, 500, nullptr);
        }
    }

    bool HasTextSelection() const {
        return editingSelAnchor != editingCaretIndex;
    }

    void GetTextSelectionRange(int& outStart, int& outEnd) const {
        int len = static_cast<int>(editingText.size());
        int a = std::max(0, std::min(len, editingSelAnchor));
        int b = std::max(0, std::min(len, editingCaretIndex));
        outStart = std::min(a, b);
        outEnd = std::max(a, b);
    }

    void ReplaceSelectedText(const std::wstring& insertStr) {
        int s = 0, e = 0;
        GetTextSelectionRange(s, e);
        if (e > s) {
            editingText.erase(static_cast<size_t>(s), static_cast<size_t>(e - s));
        }
        if (!insertStr.empty()) {
            editingText.insert(static_cast<size_t>(s), insertStr);
        }
        editingCaretIndex = s + static_cast<int>(insertStr.size());
        editingSelAnchor = editingCaretIndex;
        ResetCaretBlink();
    }

    void ResetEditingTextState() {
        bool shouldRestore = restoreModeAfterEdit;
        AnnotationMode prevMode = modeBeforeReedit;
        isEditingText = false;
        editingOrigIndex = -1;
        restoreModeAfterEdit = false;
        editingText.clear();
        editingCaretIndex = 0;
        editingSelAnchor = 0;
        isSelectingEditText = false;
        isDraggingEditingText = false;
        imeComposing = false;
        imeComposition.clear();
        imeCaretInComp = 0;
        if (hWnd) KillTimer(hWnd, kTimerCaret);
        if (shouldRestore) {
            annotationMode = prevMode;
        }
    }

    void BeginEditingNewText(POINT pt) {
        isEditingText = true;
        editingOrigIndex = -1;
        restoreModeAfterEdit = false;
        editingText.clear();
        editingCaretIndex = 0;
        editingSelAnchor = 0;
        isSelectingEditText = false;
        isDraggingEditingText = false;
        editAnchorX = static_cast<float>(pt.x);
        editAnchorY = static_cast<float>(pt.y);
        editAngle = 0.0f;
        editScale = 1.0f;
        imeComposing = false;
        imeComposition.clear();
        imeCaretInComp = 0;
        ResetCaretBlink();
        SyncCursorNow();
    }

    // Visual metrics for the current editing text box in local coordinates (origin = visual top-left)
    struct EditBoxMetrics {
        float textW = 0.0f;
        float textH = 0.0f;
        float boxW = 44.0f;
        float boxH = 28.0f;
        float boundX = 0.0f;
        float boundY = 0.0f;
        float lineH = 24.0f;
    };

    EditBoxMetrics MeasureEditingBox(Gdiplus::Graphics& g, const std::wstring& displayText) const {
        EditBoxMetrics m{};
        Gdiplus::Font* pFont = FontCache::Instance().Get(
            currentFontFamily.c_str(), static_cast<Gdiplus::REAL>(currentFontSize),
            static_cast<Gdiplus::FontStyle>(currentFontStyle));
        std::wstring probe = displayText.empty() ? L" " : displayText;
        Gdiplus::RectF b, bSingle;
        g.MeasureString(probe.c_str(), -1, pFont, Gdiplus::PointF(0, 0), &b);
        g.MeasureString(L"Ag", -1, pFont, Gdiplus::PointF(0, 0), &bSingle);
        m.lineH = std::max(10.0f, bSingle.Height);
        m.textW = std::max(4.0f, b.Width);
        m.textH = std::max(m.lineH, b.Height);
        m.boundX = b.X;
        m.boundY = b.Y;
        m.boxW = std::max(m.textW + 10.0f, 44.0f);
        m.boxH = std::max(m.textH + 4.0f, m.lineH + 4.0f);
        return m;
    }

    void ScreenToEditLocal(POINT pt, float& outLx, float& outLy) const {
        float dx = static_cast<float>(pt.x) - editAnchorX;
        float dy = static_cast<float>(pt.y) - editAnchorY;
        float rad = -editAngle * kPi / 180.0f;
        float scaleSafe = std::max(0.05f, editScale);
        outLx = (dx * std::cos(rad) - dy * std::sin(rad)) / scaleSafe;
        outLy = (dx * std::sin(rad) + dy * std::cos(rad)) / scaleSafe;
    }

    void EditLocalToScreen(float lx, float ly, float& outSx, float& outSy) const {
        float rad = editAngle * kPi / 180.0f;
        float scaleSafe = std::max(0.05f, editScale);
        float sx = lx * scaleSafe;
        float sy = ly * scaleSafe;
        outSx = editAnchorX + (sx * std::cos(rad) - sy * std::sin(rad));
        outSy = editAnchorY + (sx * std::sin(rad) + sy * std::cos(rad));
    }

    EditTextHitZone HitTestEditingTextBox(POINT pt) const {
        if (!isEditingText || !screen.IsValid()) return EditTextHitZone::None;
        Gdiplus::Graphics g(screen.DoubleBufferDC());
        EditBoxMetrics m = MeasureEditingBox(g, editingText);

        float lx = 0.0f, ly = 0.0f;
        ScreenToEditLocal(pt, lx, ly);

        float scaleSafe = std::max(0.05f, editScale);
        float rimOuter = DpiScaleF(9.0f, ActiveUiDpi()) / scaleSafe;
        float padL = 4.0f, padT = 2.0f;
        float x0 = -padL, y0 = -padT;
        float x1 = x0 + m.boxW, y1 = y0 + m.boxH;

        if (lx < x0 - rimOuter || lx > x1 + rimOuter || ly < y0 - rimOuter || ly > y1 + rimOuter) {
            return EditTextHitZone::None;
        }
        // Inner area = I-beam text editing; outer border band (and top grab margin) = move text box!
        float innerInset = DpiScaleF(3.0f, ActiveUiDpi()) / scaleSafe;
        if (lx >= x0 + innerInset && lx <= x1 - innerInset &&
            ly >= y0 + innerInset && ly <= y1 - innerInset) {
            return EditTextHitZone::Interior;
        }
        return EditTextHitZone::Border;
    }

    // Precisely map a screen click inside the editing text box to a UTF-16 character boundary index
    int HitTestEditingTextCaret(POINT pt) const {
        if (!isEditingText || editingText.empty() || !screen.IsValid()) return 0;
        Gdiplus::Graphics g(screen.DoubleBufferDC());
        Gdiplus::Font* pFont = FontCache::Instance().Get(
            currentFontFamily.c_str(), static_cast<Gdiplus::REAL>(currentFontSize),
            static_cast<Gdiplus::FontStyle>(currentFontStyle));
        EditBoxMetrics m = MeasureEditingBox(g, editingText);

        float lx = 0.0f, ly = 0.0f;
        ScreenToEditLocal(pt, lx, ly);

        auto lines = SplitTextLines(editingText);
        int lineIdx = static_cast<int>(std::floor(ly / std::max(1.0f, m.lineH)));
        lineIdx = std::max(0, std::min(static_cast<int>(lines.size()) - 1, lineIdx));

        const auto& span = lines[static_cast<size_t>(lineIdx)];
        std::wstring lineStr = editingText.substr(span.startIdx, span.length);
        if (lineStr.empty() || lx <= 0.0f) return static_cast<int>(span.startIdx);

        // Walk codepoint boundaries to find closest character boundary to lx
        size_t bestOff = 0;
        float bestDist = std::fabs(lx);
        size_t pos = 0;
        while (pos < lineStr.size()) {
            int step = NextCodePointStep(lineStr, static_cast<int>(pos));
            if (step <= 0) break;
            pos += static_cast<size_t>(step);
            float w = MeasureLinePrefixWidth(g, pFont, lineStr, pos);
            float d = std::fabs(lx - w);
            if (d <= bestDist) {
                bestDist = d;
                bestOff = pos;
            }
        }
        return static_cast<int>(span.startIdx + bestOff);
    }

    // Move caret vertically across lines preserving horizontal visual X column
    void MoveCaretVertical(int lineDelta, bool extendSelection) {
        if (editingText.empty() || !screen.IsValid()) return;
        auto lines = SplitTextLines(editingText);
        if (lines.size() <= 1) return;

        int safeCaret = std::max(0, std::min(editingCaretIndex, static_cast<int>(editingText.size())));
        int curLine = 0;
        size_t curCol = 0;
        for (size_t i = 0; i < lines.size(); ++i) {
            size_t end = lines[i].startIdx + lines[i].length;
            if (static_cast<size_t>(safeCaret) >= lines[i].startIdx && static_cast<size_t>(safeCaret) <= end) {
                curLine = static_cast<int>(i);
                curCol = static_cast<size_t>(safeCaret) - lines[i].startIdx;
                break;
            }
        }

        int targetLine = std::max(0, std::min(static_cast<int>(lines.size()) - 1, curLine + lineDelta));
        if (targetLine == curLine) return;

        Gdiplus::Graphics g(screen.DoubleBufferDC());
        Gdiplus::Font* pFont = FontCache::Instance().Get(
            currentFontFamily.c_str(), static_cast<Gdiplus::REAL>(currentFontSize),
            static_cast<Gdiplus::FontStyle>(currentFontStyle));
        std::wstring curStr = editingText.substr(lines[static_cast<size_t>(curLine)].startIdx,
                                                 lines[static_cast<size_t>(curLine)].length);
        float targetX = MeasureLinePrefixWidth(g, pFont, curStr, curCol);

        const auto& dstSpan = lines[static_cast<size_t>(targetLine)];
        std::wstring dstStr = editingText.substr(dstSpan.startIdx, dstSpan.length);
        size_t bestOff = 0;
        float bestDist = targetX;
        size_t pos = 0;
        while (pos < dstStr.size()) {
            int step = NextCodePointStep(dstStr, static_cast<int>(pos));
            if (step <= 0) break;
            pos += static_cast<size_t>(step);
            float w = MeasureLinePrefixWidth(g, pFont, dstStr, pos);
            float d = std::fabs(targetX - w);
            if (d <= bestDist) {
                bestDist = d;
                bestOff = pos;
            }
        }
        editingCaretIndex = static_cast<int>(dstSpan.startIdx + bestOff);
        if (!extendSelection) editingSelAnchor = editingCaretIndex;
        ResetCaretBlink();
    }

    bool CommitEditingText() {
        if (!isEditingText) return false;
        int origIdx = editingOrigIndex;

        if (editingText.empty()) {
            if (origIdx >= 0 && origIdx < static_cast<int>(shapes.size())) {
                history.RecordBeforeChange(shapes);
                shapes.erase(shapes.begin() + origIdx);
                selectedIndex = -1;
            }
            ResetEditingTextState();
            SyncCursorNow();
            return false;
        }

        DrawingShape textShape;
        textShape.type = ShapeType::Text;
        textShape.color = currentColor;
        textShape.thickness = currentThickness;
        textShape.text = editingText;
        textShape.angle = editAngle;
        textShape.scale = editScale;
        textShape.fontSize = currentFontSize;
        textShape.fontFamily = currentFontFamily;
        textShape.fontStyle = currentFontStyle;

        // Measure precisely and anchor by visual top-left (editAnchorX, editAnchorY)
        // so rotated/scaled text has ZERO shift on commit!
        {
            HDC hBorrowed = nullptr;
            HDC hDC = screen.DoubleBufferDC();
            if (!hDC) {
                hBorrowed = GetDC(nullptr);
                hDC = hBorrowed;
            }
            if (hDC) {
                Gdiplus::Graphics g(hDC);
                Gdiplus::Font* pFont = FontCache::Instance().Get(
                    textShape.fontFamily.c_str(), static_cast<Gdiplus::REAL>(textShape.fontSize),
                    static_cast<Gdiplus::FontStyle>(textShape.fontStyle));
                Gdiplus::RectF bounds;
                g.MeasureString(textShape.text.c_str(), -1, pFont, Gdiplus::PointF(0, 0), &bounds);
                textShape.origW = std::max(bounds.Width, 4.0f);
                textShape.origH = std::max(bounds.Height, 4.0f);
                textShape.origX = bounds.X;
                textShape.origY = bounds.Y;

                float cxNew = 0.0f, cyNew = 0.0f;
                EditLocalToScreen(textShape.origW * 0.5f, textShape.origH * 0.5f, cxNew, cyNew);
                textShape.start.x = static_cast<LONG>(std::lround(cxNew - textShape.origW * textShape.scale * 0.5f));
                textShape.start.y = static_cast<LONG>(std::lround(cyNew - textShape.origH * textShape.scale * 0.5f));
                textShape.end.x   = static_cast<LONG>(std::lround(cxNew + textShape.origW * textShape.scale * 0.5f));
                textShape.end.y   = static_cast<LONG>(std::lround(cyNew + textShape.origH * textShape.scale * 0.5f));
            }
            if (hBorrowed) ReleaseDC(nullptr, hBorrowed);
        }

        // Only push undo snapshot if something actually changed when re-editing
        bool changed = true;
        if (origIdx >= 0 && origIdx < static_cast<int>(shapes.size())) {
            const auto& old = shapes[static_cast<size_t>(origIdx)];
            if (old.text == textShape.text && old.color == textShape.color &&
                old.fontSize == textShape.fontSize && old.fontFamily == textShape.fontFamily &&
                old.fontStyle == textShape.fontStyle &&
                std::abs(old.start.x - textShape.start.x) <= 1 &&
                std::abs(old.start.y - textShape.start.y) <= 1 &&
                std::fabs(old.angle - textShape.angle) < 0.01f &&
                std::fabs(old.scale - textShape.scale) < 0.001f) {
                changed = false;
            }
            if (changed) {
                history.RecordBeforeChange(shapes);
                shapes[static_cast<size_t>(origIdx)] = std::move(textShape);
            }
            selectedIndex = origIdx;
        } else {
            history.RecordBeforeChange(shapes);
            shapes.push_back(std::move(textShape));
            selectedIndex = static_cast<int>(shapes.size()) - 1;
        }

        ResetEditingTextState();
        SyncCursorNow();
        return changed;
    }

    void CancelActiveDrags() {
        pendingLongCapture = false;
        isPanningLongPreview = false;
        mosaicSliderDrag = 0;
        isRotatingText = false;
        isResizingText = false;
        isResizingGenericShape = false;
        resizingGenericHandle = -1;
        isDraggingShape = false;
        isDraggingEditingText = false;
        isSelectingEditText = false;
        isDrawingShape = false;
        if (isSelecting) {
            isSelecting = false;
            if (!selectionDone) selection = RECT{ 0, 0, 0, 0 };
        }
        if (isResizing) {
            isResizing = false;
            activeHandle = ResizeHandle::None;
        }
        shapeMovedDuringDrag = false;
    }

    void ResetSessionData() {
        CancelActiveDrags();
        selection = { 0, 0, 0, 0 };
        selectionDone = false;
        isPossibleClick = false;
        hasDetectedWindow = false;
        hasLastLoupeRect = false;
        annotationMode = AnnotationMode::None;
        shapes.clear();
        history.Clear();
        selectedIndex = -1;
        ResetEditingTextState();
        isHoveringRoundRadius = false;
        editingRoundRadiusStr.clear();
        mosaicShapeMode = 0;
        showMosaicCursor = false;
        circleOnBuffer = false;
        hoveredButtonIndex = -1;
        hasHoveredSubControl = false;
        StopToolbarSlideIn();
        scrollSession.CancelSilent();
        longPreviewActive = false;
        pendingLongCapture = false;
        isPanningLongPreview = false;
        if (longFinalDC) {
            DeleteDC(longFinalDC);
            longFinalDC = nullptr;
        }
        if (longFinalHbmp) {
            DeleteObject(longFinalHbmp);
            longFinalHbmp = nullptr;
        }
        longFinalW = longFinalH = 0;
        longPreviewScale = longFitScale = longReadScale = 1.0;
        longScrollX = longScrollY = 0.0;
        copiedHexFeedback.clear();
        copiedHexExpireTick = 0;
    }

    double LongPreviewMaxScrollX() const {
        if (!longPreviewActive || longFinalW <= 0) return 0.0;
        int vw = std::max(1, static_cast<int>(selection.right - selection.left));
        return std::max(0.0, longFinalW * longPreviewScale - static_cast<double>(vw));
    }

    double LongPreviewMaxScrollY() const {
        if (!longPreviewActive || longFinalH <= 0) return 0.0;
        int vh = std::max(1, static_cast<int>(selection.bottom - selection.top));
        return std::max(0.0, longFinalH * longPreviewScale - static_cast<double>(vh));
    }

    void ClampLongPreviewScroll() {
        longScrollX = std::max(0.0, std::min(LongPreviewMaxScrollX(), longScrollX));
        longScrollY = std::max(0.0, std::min(LongPreviewMaxScrollY(), longScrollY));
    }

    void UpdateLongPreviewViewportForScale(double newScale, bool keepCenter) {
        if (!longPreviewActive || longFinalW <= 0 || longFinalH <= 0) return;
        RECT mon = ActiveMonitorBoundsOverlay();
        UINT dpi = ActiveUiDpi();
        int maxW = std::max(160, static_cast<int>(mon.right - mon.left) - DpiScale(140, dpi));
        int maxH = std::max(160, static_cast<int>(mon.bottom - mon.top) - DpiScale(180, dpi));

        double oldScale = std::max(0.01, longPreviewScale);
        int oldVw = std::max(1, static_cast<int>(selection.right - selection.left));
        int oldVh = std::max(1, static_cast<int>(selection.bottom - selection.top));
        double centerImgX = (longScrollX + oldVw * 0.5) / oldScale;
        double centerImgY = (longScrollY + oldVh * 0.5) / oldScale;

        double minScale = std::max(0.02, std::min(longFitScale, 0.25));
        longPreviewScale = std::max(minScale, std::min(2.0, newScale));

        int vw = std::max(DpiScale(120, dpi), std::min(maxW, static_cast<int>(std::lround(longFinalW * longPreviewScale))));
        int vh = std::max(DpiScale(120, dpi), std::min(maxH, static_cast<int>(std::lround(longFinalH * longPreviewScale))));
        int vx = static_cast<int>(mon.left) + (static_cast<int>(mon.right - mon.left) - vw) / 2;
        int vy = static_cast<int>(mon.top) +
                 std::max(DpiScale(42, dpi), static_cast<int>((mon.bottom - mon.top) - vh - DpiScale(64, dpi)) / 2);
        selection = RECT{ vx, vy, vx + vw, vy + vh };

        if (keepCenter) {
            longScrollX = centerImgX * longPreviewScale - vw * 0.5;
            longScrollY = centerImgY * longPreviewScale - vh * 0.5;
        } else {
            longScrollX = 0.0;
            longScrollY = 0.0;
        }
        ClampLongPreviewScroll();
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

    // ---------- Authoritative Cursor Engine (called from WM_SETCURSOR, WM_MOUSEMOVE, and state changes) ----------

    // Returns true if pt hits an interactive control in the sub-toolbar, and populates outHitRect/outIsIBeam
    bool HitTestSubToolbarControl(const SubToolbarLayout& sub, POINT pt, RECT& outHitRect, bool& outIsIBeam) const {
        outIsIBeam = false;
        if (sub.kind == SubToolbarKind::None || !PtInRect(&sub.box, pt)) return false;

        auto check = [&](const RECT& r, bool ibeam = false) {
            if (r.right > r.left && r.bottom > r.top && PtInRect(&r, pt)) {
                outHitRect = r;
                outIsIBeam = ibeam;
                return true;
            }
            return false;
        };

        if (sub.kind == SubToolbarKind::Mosaic) {
            if (check(sub.chipBrush)) return true;
            if (check(sub.chipRect))  return true;
            if (check(sub.chipPixel)) return true;
            if (check(sub.chipBlur))  return true;
            if (mosaicShapeMode == 0 && check(sub.brushSliderHit)) return true;
            if (check(sub.qualitySliderHit)) return true;
            return false;
        }
        if (sub.kind == SubToolbarKind::Text) {
            if (check(sub.fontDecRect))    return true;
            if (check(sub.fontIncRect))    return true;
            if (check(sub.fontFamilyRect)) return true;
        } else {
            for (int i = 0; i < 3; ++i) {
                if (check(sub.sizeButtons[i])) return true;
            }
            if (sub.kind == SubToolbarKind::Rectangle) {
                if (check(sub.roundDecRect))         return true;
                if (check(sub.roundValueRect, true)) return true;
                if (check(sub.roundIncRect))         return true;
            }
        }
        if (sub.hasColors) {
            for (int i = 0; i < 12; ++i) {
                if (check(sub.colorSwatches[i])) return true;
            }
        }
        return false;
    }

    LPCWSTR SelectionHandleCursor(ResizeHandle h) const {
        switch (h) {
            case ResizeHandle::TL:
            case ResizeHandle::BR:   return IDC_SIZENWSE;
            case ResizeHandle::TR:
            case ResizeHandle::BL:   return IDC_SIZENESW;
            case ResizeHandle::T:
            case ResizeHandle::B:    return IDC_SIZENS;
            case ResizeHandle::L:
            case ResizeHandle::R:    return IDC_SIZEWE;
            case ResizeHandle::Move: return IDC_SIZEALL;
            default:                 return IDC_CROSS;
        }
    }

    void ApplyCursorForPoint(POINT pt) {
        // 1. Active drag states lock their exact semantic cursor
        if (isPanningLongPreview && longPreviewActive) {
            int dx = pt.x - longPanLastPt.x;
            int dy = pt.y - longPanLastPt.y;
            if (dx != 0 || dy != 0) {
                longScrollX -= static_cast<double>(dx);
                longScrollY -= static_cast<double>(dy);
                ClampLongPreviewScroll();
                longPanLastPt = pt;
                InvalidateRect(hWnd, &selection, FALSE);
            }
            ApplyCursorForPoint(pt);
            return;
        }

        if (mosaicSliderDrag == 1) { SetCursor(nullptr); return; }
        if (mosaicSliderDrag == 2) { SetCursor(LoadCursorW(nullptr, IDC_HAND)); return; }
        if (isRotatingText)        { SetCursor(LoadCursorW(nullptr, IDC_HAND)); return; }
        if (isResizingText) {
            if (const DrawingShape* selS = SelectedShape()) {
                SetCursor(LoadCursorW(nullptr, GetRotatedResizeCursor(selS->angle, resizingTextCorner)));
            } else {
                SetCursor(LoadCursorW(nullptr, IDC_SIZENWSE));
            }
            return;
        }
        if (isResizingGenericShape) {
            const DrawingShape* selS = SelectedShape();
            if (selS && selS->type == ShapeType::Arrow) {
                SetCursor(LoadCursorW(nullptr, IDC_CROSS));
            } else {
                bool nwse = (resizingGenericHandle == 0 || resizingGenericHandle == 2);
                SetCursor(LoadCursorW(nullptr, nwse ? IDC_SIZENWSE : IDC_SIZENESW));
            }
            return;
        }
        if (isSelectingEditText)   { SetCursor(LoadCursorW(nullptr, IDC_IBEAM)); return; }
        if (isDraggingEditingText) { SetCursor(LoadCursorW(nullptr, IDC_SIZEALL)); return; }
        if (isDraggingShape)       { SetCursor(LoadCursorW(nullptr, IDC_SIZEALL)); return; }
        if (isDrawingShape) {
            if (tempShape.type == ShapeType::MosaicBrush) SetCursor(nullptr);
            else SetCursor(LoadCursorW(nullptr, IDC_CROSS));
            return;
        }
        if (isSelecting) { SetCursor(LoadCursorW(nullptr, IDC_CROSS)); return; }
        if (isResizing)  { SetCursor(LoadCursorW(nullptr, SelectionHandleCursor(activeHandle))); return; }

        // 2. Pre-selection
        if (!selectionDone) {
            SetCursor(LoadCursorW(nullptr, IDC_CROSS));
            return;
        }

        // 3. Toolbar & sub-toolbar (enabled controls -> HAND, round input -> IBEAM, chrome/disabled -> ARROW)
        ToolbarLayout mainLayout = BuildMainLayout();
        SubToolbarLayout subLayout = BuildSubLayout(mainLayout);

        if (PtInRect(&mainLayout.barBox, pt)) {
            for (const auto& btn : mainLayout.buttons) {
                if (PtInRect(&btn.rect, pt)) {
                    SetCursor(LoadCursorW(nullptr, btn.enabled ? IDC_HAND : IDC_ARROW));
                    return;
                }
            }
            SetCursor(LoadCursorW(nullptr, IDC_ARROW));
            return;
        }
        if (subLayout.kind != SubToolbarKind::None && PtInRect(&subLayout.box, pt)) {
            RECT hitR{};
            bool isIBeam = false;
            if (HitTestSubToolbarControl(subLayout, pt, hitR, isIBeam)) {
                SetCursor(LoadCursorW(nullptr, isIBeam ? IDC_IBEAM : IDC_HAND));
            } else {
                SetCursor(LoadCursorW(nullptr, IDC_ARROW));
            }
            return;
        }

        if (longPreviewActive) {
            if (isPanningLongPreview) {
                SetCursor(LoadCursorW(nullptr, IDC_SIZEALL));
            } else if (PtInRect(&selection, pt) && (LongPreviewMaxScrollY() > 0.5 || LongPreviewMaxScrollX() > 0.5)) {
                SetCursor(LoadCursorW(nullptr, IDC_HAND));
            } else {
                SetCursor(LoadCursorW(nullptr, IDC_ARROW));
            }
            return;
        }

        // 4. Active inline text editor (interior -> IBEAM, dashed rim -> SIZEALL)
        if (isEditingText) {
            EditTextHitZone z = HitTestEditingTextBox(pt);
            if (z == EditTextHitZone::Interior) { SetCursor(LoadCursorW(nullptr, IDC_IBEAM)); return; }
            if (z == EditTextHitZone::Border)   { SetCursor(LoadCursorW(nullptr, IDC_SIZEALL)); return; }
        }

        // 5. Selected shape handles (text rotate/resize or generic rect/circle/arrow handles)
        UINT dpi = ActiveUiDpi();
        if (const DrawingShape* selS = SelectedShape()) {
            if (selS->type == ShapeType::Text) {
                if (HitTestTextRotateHandle(*selS, pt, dpi)) {
                    SetCursor(LoadCursorW(nullptr, IDC_HAND));
                    return;
                }
                int rh = HitTestTextResizeHandle(*selS, pt, dpi);
                if (rh >= 0) {
                    SetCursor(LoadCursorW(nullptr, GetRotatedResizeCursor(selS->angle, rh)));
                    return;
                }
            } else {
                int gh = HitTestGenericShapeHandle(*selS, pt, dpi);
                if (gh >= 0) {
                    if (selS->type == ShapeType::Arrow) {
                        SetCursor(LoadCursorW(nullptr, IDC_CROSS));
                    } else {
                        SetCursor(LoadCursorW(nullptr, (gh == 0 || gh == 2) ? IDC_SIZENWSE : IDC_SIZENESW));
                    }
                    return;
                }
            }
        }

        // 6. Inside selection area
        if (PtInRect(&selection, pt)) {
            if (annotationMode == AnnotationMode::Mosaic && mosaicShapeMode == 0) {
                SetCursor(nullptr); // live brush ring cursor replaces system cursor
                return;
            }
            if (annotationMode == AnnotationMode::None) {
                for (int i = static_cast<int>(shapes.size()) - 1; i >= 0; --i) {
                    if (HitTestShape(shapes[static_cast<size_t>(i)], pt)) {
                        SetCursor(LoadCursorW(nullptr, IDC_SIZEALL));
                        return;
                    }
                }
                SetCursor(LoadCursorW(nullptr, SelectionHandleCursor(HitTestSelectionHandle(pt))));
                return;
            }
            if (annotationMode == AnnotationMode::Text) {
                for (int i = static_cast<int>(shapes.size()) - 1; i >= 0; --i) {
                    if (isEditingText && i == editingOrigIndex) continue;
                    if (shapes[static_cast<size_t>(i)].type == ShapeType::Text &&
                        HitTestShape(shapes[static_cast<size_t>(i)], pt)) {
                        SetCursor(LoadCursorW(nullptr, IDC_SIZEALL));
                        return;
                    }
                }
                // Blank area in Text mode -> I-beam!
                SetCursor(LoadCursorW(nullptr, IDC_IBEAM));
                return;
            }
            SetCursor(LoadCursorW(nullptr, IDC_CROSS));
            return;
        }

        // 7. Outside selection: selection border handles OR arrow/cross
        ResizeHandle rh = HitTestSelectionHandle(pt);
        if (rh != ResizeHandle::None) {
            SetCursor(LoadCursorW(nullptr, SelectionHandleCursor(rh)));
            return;
        }
        // Only show crosshair outside selection when re-selecting is allowed (no shapes committed yet)
        SetCursor(LoadCursorW(nullptr, (shapes.empty() && !isEditingText) ? IDC_CROSS : IDC_ARROW));
    }

    void SyncCursorNow() {
        if (!hWnd || !IsWindow(hWnd)) return;
        POINT scr{};
        GetCursorPos(&scr);
        POINT pt{ scr.x - screen.ScreenX(), scr.y - screen.ScreenY() };
        ApplyCursorForPoint(pt);
    }

    // ---------- Capture Outputs ----------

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
        if (!screen.IsValid() || !screen.SourceBgra()) return;
        int x1 = std::max(0L, std::min(selection.left, selection.right));
        int y1 = std::max(0L, std::min(selection.top, selection.bottom));
        int x2 = std::min(static_cast<LONG>(screen.Width()), std::max(selection.left, selection.right));
        int y2 = std::min(static_cast<LONG>(screen.Height()), std::max(selection.top, selection.bottom));
        int rw = x2 - x1;
        int rh = y2 - y1;
        if (rw < 40 || rh < 40) {
            ShowTrayNotification(L"SnapCapture", L"选区过小（需至少 40×40 像素），无法开启滚动长截屏。", NIIF_INFO);
            return;
        }

        CommitEditingText();
        selectedIndex = -1;
        StopToolbarSlideIn();
        if (hWnd) KillTimer(hWnd, kTimerCaret);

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
            [this](HBITMAP finalBmp, int finalW, int finalH) { OnScrollComplete(finalBmp, finalW, finalH); },
            [this]() { OnScrollCancel(); });

        if (!started) {
            ShowWindow(hWnd, SW_SHOW);
            SetForegroundWindow(hWnd);
            InvalidateRect(hWnd, nullptr, FALSE);
            ShowTrayNotification(L"SnapCapture", L"滚动长截屏启动失败，请重试或缩小选区。", NIIF_WARNING);
        }
    }

    void OnScrollComplete(HBITMAP finalBmp, int finalW, int finalH) {
        if (!finalBmp || finalW <= 0 || finalH <= 0) {
            if (finalBmp) DeleteObject(finalBmp);
            OnScrollCancel();
            return;
        }

        if (longFinalDC) {
            DeleteDC(longFinalDC);
            longFinalDC = nullptr;
        }
        if (longFinalHbmp) {
            DeleteObject(longFinalHbmp);
            longFinalHbmp = nullptr;
        }
        longFinalHbmp = finalBmp;
        longFinalW = finalW;
        longFinalH = finalH;

        HDC hScr = GetDC(nullptr);
        if (hScr) {
            longFinalDC = CreateCompatibleDC(hScr);
            ReleaseDC(nullptr, hScr);
        }

        RECT mon = ActiveMonitorBoundsOverlay();
        UINT dpi = ActiveUiDpi();
        int maxW = std::max(160, static_cast<int>(mon.right - mon.left) - DpiScale(140, dpi));
        int maxH = std::max(160, static_cast<int>(mon.bottom - mon.top) - DpiScale(180, dpi));

        longFitScale = std::max(0.02, std::min(1.0, std::min(static_cast<double>(maxW) / finalW,
                                                             static_cast<double>(maxH) / finalH)));
        longReadScale = std::max(longFitScale, std::min(1.0, static_cast<double>(maxW) / finalW));

        longPreviewActive = true;
        // For tall long captures, open in readable full-width scrollable view instead of a squished sliver!
        double initScale = (finalH > static_cast<int>(maxH * 1.35)) ? longReadScale : longFitScale;
        UpdateLongPreviewViewportForScale(initScale, false);

        annotationMode = AnnotationMode::None;
        selectedIndex = -1;
        shapes.clear();
        history.Clear();

        if (hWnd) {
            ShowWindow(hWnd, SW_SHOW);
            SetForegroundWindow(hWnd);
            SetFocus(hWnd);
            StartToolbarSlideIn();
            InvalidateRect(hWnd, nullptr, FALSE);
            SyncCursorNow();
        }
    }

    void OnScrollCancel() {
        if (hWnd) {
            ShowWindow(hWnd, SW_SHOW);
            SetForegroundWindow(hWnd);
            InvalidateRect(hWnd, nullptr, FALSE);
            SyncCursorNow();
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
        // Update live mosaic ring visibility immediately when toggling via keyboard or toolbar
        if (annotationMode == AnnotationMode::Mosaic && mosaicShapeMode == 0 &&
            hasMousePos && PtInRect(&selection, lastMousePt)) {
            showMosaicCursor = true;
            mosaicCursorPt = lastMousePt;
            circleLastRect = MosaicCursorRect(mosaicCursorPt);
            circleOnBuffer = true;
        } else {
            showMosaicCursor = false;
            circleOnBuffer = false;
        }
        InvalidateRect(hWnd, nullptr, FALSE);
        SyncCursorNow();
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
                SyncCursorNow();
                break;
            case ToolAction::Redo:
                selectedIndex = -1;
                history.Redo(shapes);
                InvalidateRect(hWnd, nullptr, FALSE);
                SyncCursorNow();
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
            case ToolAction::Pin:
                g.DrawLine(&p, cx - 1.5f * s, cy - 7.5f * s, cx + 7.5f * s, cy + 1.5f * s);
                g.DrawLine(&p, cx + 1.2f * s, cy - 4.8f * s, cx - 3.2f * s, cy - 0.4f * s);
                g.DrawLine(&p, cx + 4.8f * s, cy - 1.2f * s, cx + 0.4f * s, cy + 3.2f * s);
                g.DrawLine(&p, cx - 5.5f * s, cy - 2.5f * s, cx + 2.5f * s, cy + 5.5f * s);
                g.DrawLine(&p, cx - 1.8f * s, cy + 1.8f * s, cx - 7.4f * s, cy + 7.4f * s);
                break;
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

    bool IsSubHovered(const RECT& r) const {
        return hasHoveredSubControl && EqualRect(&r, &hoveredSubControlRect) != FALSE;
    }

    void DrawSubChip(Gdiplus::Graphics& g, const RECT& r, bool active, const wchar_t* text, UINT dpi) const {
        using namespace Gdiplus;
        Color col = active ? Color(255, 0, 174, 255)
                           : (IsSubHovered(r) ? Color(255, 76, 78, 88) : Color(255, 58, 58, 66));
        SolidBrush bg(col);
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

    void DrawLoupe(HDC hMemDC, Gdiplus::Graphics& g) {
        if (!hasMousePos) return;
        bool showLoupe = (!selectionDone || isSelecting || (isResizing && activeHandle != ResizeHandle::Move));
        if (!showLoupe) {
            hasLastLoupeRect = false;
            return;
        }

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
        int infoH = S(62);
        int cardW = magW + S(4);
        int cardH = magH + infoH + S(4);
        int offset = S(20);

        int lx = pt.x + offset;
        int ly = pt.y + offset;
        if (lx + cardW > mon.right - S(6))  lx = pt.x - cardW - offset;
        if (ly + cardH > mon.bottom - S(6)) ly = pt.y - cardH - offset;
        if (lx < mon.left + S(4)) lx = mon.left + S(4);
        if (ly < mon.top + S(4))  ly = mon.top + S(4);

        lastLoupeRect = RECT{ lx - 4, ly - 4, lx + cardW + 8, ly + cardH + 8 };
        hasLastLoupeRect = true;

        using namespace Gdiplus;
        SolidBrush shadow(Color(90, 0, 0, 0));
        FillRoundedRectangle(g, &shadow, static_cast<REAL>(lx + 2), static_cast<REAL>(ly + 3),
                             static_cast<REAL>(cardW), static_cast<REAL>(cardH), DpiScaleF(8.0f, dpi));
        SolidBrush bg(Color(242, 20, 20, 24));
        FillRoundedRectangle(g, &bg, static_cast<REAL>(lx), static_cast<REAL>(ly),
                             static_cast<REAL>(cardW), static_cast<REAL>(cardH), DpiScaleF(7.0f, dpi));

        int gx = lx + S(2);
        int gy = ly + S(2);
        int srcX = pt.x - kGridW / 2;
        int srcY = pt.y - kGridH / 2;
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

        Pen gridPen(Color(45, 255, 255, 255), 1.0f);
        for (int ix = 1; ix < kGridW; ++ix) g.DrawLine(&gridPen, gx + ix * cellPx, gy, gx + ix * cellPx, gy + magH);
        for (int iy = 1; iy < kGridH; ++iy) g.DrawLine(&gridPen, gx, gy + iy * cellPx, gx + magW, gy + iy * cellPx);

        int centerBoxX = gx + (kGridW / 2) * cellPx;
        int centerBoxY = gy + (kGridH / 2) * cellPx;
        Pen crossLine(Color(150, 0, 174, 255), 1.2f);
        g.DrawLine(&crossLine, gx, centerBoxY + cellPx / 2, centerBoxX, centerBoxY + cellPx / 2);
        g.DrawLine(&crossLine, centerBoxX + cellPx, centerBoxY + cellPx / 2, gx + magW, centerBoxY + cellPx / 2);
        g.DrawLine(&crossLine, centerBoxX + cellPx / 2, gy, centerBoxX + cellPx / 2, centerBoxY);
        g.DrawLine(&crossLine, centerBoxX + cellPx / 2, centerBoxY + cellPx, centerBoxX + cellPx / 2, gy + magH);

        Pen centerPen(Color(255, 0, 174, 255), DpiScaleF(1.8f, dpi));
        g.DrawRectangle(&centerPen, centerBoxX, centerBoxY, cellPx, cellPx);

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

        int iy = gy + magH + S(6);
        int swSz = S(14);
        SolidBrush swatch(Color(255, r, gr, b));
        FillRoundedRectangle(g, &swatch, static_cast<REAL>(gx + S(6)), static_cast<REAL>(iy + S(2)),
                             static_cast<REAL>(swSz), static_cast<REAL>(swSz), DpiScaleF(3.0f, dpi));
        Pen swatchRim(Color(200, 255, 255, 255), 1.0f);
        DrawRoundedRectangle(g, &swatchRim, static_cast<REAL>(gx + S(6)), static_cast<REAL>(iy + S(2)),
                             static_cast<REAL>(swSz), static_cast<REAL>(swSz), DpiScaleF(3.0f, dpi));

        Font* monoFont  = FontCache::Instance().Get(L"Consolas", DpiScaleF(11.5f, dpi), FontStyleBold, UnitPixel);
        Font* smallFont = FontCache::Instance().Get(L"Microsoft YaHei", DpiScaleF(10.5f, dpi), FontStyleRegular, UnitPixel);
        SolidBrush whiteBrush(Color(255, 240, 242, 248));
        SolidBrush subBrush(Color(255, 165, 168, 178));

        g.SetTextRenderingHint(TextRenderingHintClearTypeGridFit);
        g.DrawString(hexBuf, -1, monoFont, PointF(static_cast<REAL>(gx + S(25)), static_cast<REAL>(iy + S(1))), &whiteBrush);
        g.DrawString(infoLine1, -1, smallFont, PointF(static_cast<REAL>(gx + S(6)), static_cast<REAL>(iy + S(21))), &subBrush);

        if (!copiedHexFeedback.empty() && GetTickCount() < copiedHexExpireTick) {
            SolidBrush okBrush(Color(255, 46, 204, 113));
            std::wstring msg = L"已复制 " + copiedHexFeedback;
            g.DrawString(msg.c_str(), -1, smallFont, PointF(static_cast<REAL>(gx + S(6)), static_cast<REAL>(iy + S(39))), &okBrush);
        } else {
            wchar_t rgbBuf[48] = {};
            swprintf_s(rgbBuf, L"RGB(%u,%u,%u)  C复制", r, gr, b);
            g.DrawString(rgbBuf, -1, smallFont, PointF(static_cast<REAL>(gx + S(6)), static_cast<REAL>(iy + S(39))), &subBrush);
        }

        Pen outerRim(Color(255, 68, 70, 78), 1.0f);
        DrawRoundedRectangle(g, &outerRim, static_cast<REAL>(lx), static_cast<REAL>(ly),
                             static_cast<REAL>(cardW - 1), static_cast<REAL>(cardH - 1), DpiScaleF(7.0f, dpi));
    }

    void DrawActiveTextEditor(Gdiplus::Graphics& g) {
        using namespace Gdiplus;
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

        EditBoxMetrics m = MeasureEditingBox(g, displayText);
        float scaleSafe = std::max(0.05f, editScale);

        GraphicsState st = g.Save();
        g.TranslateTransform(editAnchorX, editAnchorY);
        g.RotateTransform(editAngle);
        g.ScaleTransform(scaleSafe, scaleSafe);

        // 1. Subtle translucent editor backing & dashed grab border
        SolidBrush editBg(Color(35, 0, 0, 0));
        g.FillRectangle(&editBg, -4.0f, -2.0f, m.boxW, m.boxH);

        // 2. Selection highlight across single or multiple lines
        int selS = 0, selE = 0;
        GetTextSelectionRange(selS, selE);
        if (selE > selS && !imeComposing) {
            SolidBrush selBg(Color(110, 0, 174, 255));
            auto lines = SplitTextLines(editingText);
            for (size_t li = 0; li < lines.size(); ++li) {
                int lStart = static_cast<int>(lines[li].startIdx);
                int lEnd = lStart + static_cast<int>(lines[li].length);
                int hiS = std::max(selS, lStart);
                int hiE = std::min(selE, lEnd);
                if (hiE > hiS || (selS <= lEnd && selE > lEnd)) {
                    std::wstring lineStr = editingText.substr(lines[li].startIdx, lines[li].length);
                    float x0 = MeasureLinePrefixWidth(g, pFont, lineStr, static_cast<size_t>(hiS - lStart));
                    float x1 = MeasureLinePrefixWidth(g, pFont, lineStr, static_cast<size_t>(std::max(hiS, hiE) - lStart));
                    if (selE > lEnd) x1 += 8.0f; // show newline selection visually
                    g.FillRectangle(&selBg, x0, li * m.lineH, std::max(4.0f, x1 - x0), m.lineH);
                }
            }
        }

        // 3. Render text + IME underline
        if (!displayText.empty()) {
            g.DrawString(displayText.c_str(), -1, pFont, PointF(-m.boundX, -m.boundY), &txtBrush);
        }

        // Compute exact caret local position (x, y) using typographic prefix width
        std::wstring beforeCaret = prefix + (comp.empty() ? std::wstring()
            : comp.substr(0, static_cast<size_t>(std::max(0, std::min(imeCaretInComp, static_cast<int>(comp.size()))))));
        auto beforeLines = SplitTextLines(beforeCaret);
        int caretLine = std::max(0, static_cast<int>(beforeLines.size()) - 1);
        const auto& clSpan = beforeLines[static_cast<size_t>(caretLine)];
        std::wstring curLineStr = beforeCaret.substr(clSpan.startIdx, clSpan.length);
        float caretX = MeasureLinePrefixWidth(g, pFont, curLineStr, curLineStr.size());
        float caretY = caretLine * m.lineH + 1.0f;

        if (!comp.empty()) {
            auto prefLines = SplitTextLines(prefix);
            const auto& plSpan = prefLines.back();
            std::wstring plStr = prefix.substr(plSpan.startIdx, plSpan.length);
            float compStartX = MeasureLinePrefixWidth(g, pFont, plStr, plStr.size());
            float compW = MeasureLinePrefixWidth(g, pFont, comp, comp.size());
            Pen ulPen(Color(currentColor), 1.4f / scaleSafe);
            g.DrawLine(&ulPen, compStartX, (prefLines.size() - 1) * m.lineH + m.lineH - 2.0f,
                       compStartX + compW, (prefLines.size() - 1) * m.lineH + m.lineH - 2.0f);
        }

        // Save screen caret coordinates for IME candidate window
        EditLocalToScreen(caretX, caretY + m.lineH, editCaretScreenX, editCaretScreenY);

        // Steady-on caret right after typing/clicking, then smooth 500ms blink
        if (((GetTickCount() - caretBlinkStartTick) / 500) % 2 == 0) {
            Pen caretPen(Color(currentColor), 2.0f / scaleSafe);
            g.DrawLine(&caretPen, caretX, caretY, caretX, caretY + std::max(8.0f, m.lineH - 2.0f));
        }

        // Dashed border (rim acts as drag-to-move handle)
        Pen inputBorder(Color(210, 0, 174, 255), 1.3f / scaleSafe);
        inputBorder.SetDashStyle(DashStyleDash);
        g.DrawRectangle(&inputBorder, -4.0f, -2.0f, m.boxW, m.boxH);

        g.Restore(st);

        // Update tight screen-space bounding rect for localized caret blink invalidation
        float sx[4], sy[4];
        EditLocalToScreen(-12.0f, -10.0f, sx[0], sy[0]);
        EditLocalToScreen(m.boxW + 12.0f, -10.0f, sx[1], sy[1]);
        EditLocalToScreen(m.boxW + 12.0f, m.boxH + 10.0f, sx[2], sy[2]);
        EditLocalToScreen(-12.0f, m.boxH + 10.0f, sx[3], sy[3]);
        float minX = sx[0], maxX = sx[0], minY = sy[0], maxY = sy[0];
        for (int i = 1; i < 4; ++i) {
            minX = std::min(minX, sx[i]); maxX = std::max(maxX, sx[i]);
            minY = std::min(minY, sy[i]); maxY = std::max(maxY, sy[i]);
        }
        lastEditInvalidRect = RECT{
            static_cast<LONG>(std::floor(minX)), static_cast<LONG>(std::floor(minY)),
            static_cast<LONG>(std::ceil(maxX)),  static_cast<LONG>(std::ceil(maxY))
        };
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

        // 1. Copy pre-darkened screen background for dirty rect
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
            // 2. Restore clear screen content (or zero-copy scrollable/zoomable long preview) inside selection
            RECT rcClr{};
            if (IntersectRect(&rcClr, &normSel, &pr)) {
                if (longPreviewActive && longFinalHbmp && longFinalDC && longFinalW > 0 && longFinalH > 0) {
                    int vw = std::max(1, static_cast<int>(normSel.right - normSel.left));
                    int vh = std::max(1, static_cast<int>(normSel.bottom - normSel.top));
                    int srcX = std::max(0, std::min(longFinalW - 1, static_cast<int>(std::floor(longScrollX / longPreviewScale))));
                    int srcY = std::max(0, std::min(longFinalH - 1, static_cast<int>(std::floor(longScrollY / longPreviewScale))));
                    int srcW = std::max(1, std::min(longFinalW - srcX, static_cast<int>(std::ceil(vw / longPreviewScale))));
                    int srcH = std::max(1, std::min(longFinalH - srcY, static_cast<int>(std::ceil(vh / longPreviewScale))));

                    g.Flush(FlushIntentionSync);
                    int savedDC = SaveDC(hMemDC);
                    IntersectClipRect(hMemDC, rcClr.left, rcClr.top, rcClr.right, rcClr.bottom);
                    SetStretchBltMode(hMemDC, HALFTONE);
                    SetBrushOrgEx(hMemDC, 0, 0, nullptr);
                    // Select transiently so longFinalHbmp is never locked in a DC when GetDIBits/DeleteObject runs!
                    HGDIOBJ oldLong = SelectObject(longFinalDC, longFinalHbmp);
                    StretchBlt(hMemDC, normSel.left, normSel.top, vw, vh,
                               longFinalDC, srcX, srcY, srcW, srcH, SRCCOPY);
                    SelectObject(longFinalDC, oldLong);
                    RestoreDC(hMemDC, savedDC);

                    // Subtle scrollbar thumb on right edge when tall preview is scrollable
                    double maxSY = LongPreviewMaxScrollY();
                    if (maxSY > 1.0) {
                        REAL trackW = DpiScaleF(6.0f, dpi);
                        REAL pad = DpiScaleF(6.0f, dpi);
                        REAL trackX = static_cast<REAL>(normSel.right) - trackW - pad;
                        REAL trackY = static_cast<REAL>(normSel.top) + pad;
                        REAL trackH = std::max(16.0f, static_cast<REAL>(vh) - pad * 2.0f);
                        double totalDispH = longFinalH * longPreviewScale;
                        REAL thumbH = std::max(DpiScaleF(26.0f, dpi),
                                               static_cast<REAL>(trackH * (static_cast<double>(vh) / std::max(1.0, totalDispH))));
                        REAL t = static_cast<REAL>(longScrollY / maxSY);
                        REAL thumbY = trackY + (trackH - thumbH) * t;
                        SolidBrush trackBg(Color(90, 0, 0, 0));
                        FillRoundedRectangle(g, &trackBg, trackX, trackY, trackW, trackH, trackW * 0.5f);
                        SolidBrush thumbFg(Color(200, 0, 174, 255));
                        FillRoundedRectangle(g, &thumbFg, trackX, thumbY, trackW, thumbH, trackW * 0.5f);
                    }
                } else {
                    BitBlt(hMemDC, rcClr.left, rcClr.top, rcClr.right - rcClr.left, rcClr.bottom - rcClr.top,
                           screen.SourceDC(), rcClr.left, rcClr.top, SRCCOPY);
                }
            }

            // 3. Draw committed & in-progress shapes strictly clipped inside selection bounds
            {
                GraphicsState clipSt = g.Save();
                g.SetClip(Rect(normSel.left, normSel.top, normSel.right - normSel.left, normSel.bottom - normSel.top),
                          CombineModeIntersect);

                for (size_t i = 0; i < shapes.size(); ++i) {
                    if (isEditingText && static_cast<int>(i) == editingOrigIndex) continue;
                    RECT sb = GetShapeBounds(shapes[i]);
                    RECT inter{};
                    if (!IntersectRect(&inter, &sb, &pr)) continue;
                    DrawShape(g, shapes[i], 0, 0, &mosaic, &normSel);
                }
                if (isDrawingShape) {
                    DrawShape(g, tempShape, 0, 0, &mosaic, &normSel);
                }
                g.Restore(clipSt);
            }

            // 4. Active inline text editor (unclipped so editing rim remains visible near selection edges)
            if (isEditingText) {
                DrawActiveTextEditor(g);
            }

            // 5. Selection crisp brand-blue border & 8 handles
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

            // 6. Selected shape highlight & handles (drawn ABOVE selection border so rotate/resize handles never clip)
            if (const DrawingShape* selShp = SelectedShape()) {
                DrawShapeSelectionOverlay(g, *selShp, dpi);
            }

            // 7. Dimension pill badge
            std::wstring dimText;
            if (longPreviewActive) {
                int pct = static_cast<int>(std::lround(longPreviewScale * 100.0));
                dimText = L"长截屏 " + std::to_wstring(longFinalW) + L" × " + std::to_wstring(longFinalH) +
                          L"  (" + std::to_wstring(pct) + L"%)  |  滚轮浏览  Ctrl+滚轮缩放  0键切换全览";
            } else {
                dimText = std::to_wstring(normSel.right - normSel.left) + L" × " + std::to_wstring(normSel.bottom - normSel.top);
            }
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

            // 8. Floating main toolbar + attribute sub-toolbar + hover tooltip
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

                Pen sepPen(Color(255, 58, 60, 68), 1.0f);
                for (int sx : mainLayout.separatorXs) {
                    g.DrawLine(&sepPen, sx, bb.top + DpiScale(8, dpi), sx, bb.bottom - DpiScale(8, dpi));
                }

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
                        case ToolAction::Text:        isActive = (annotationMode == AnnotationMode::Text || isEditingText); break;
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
                        int dispSize = (selS && selS->type == ShapeType::Text) ? selS->fontSize : currentFontSize;
                        std::wstring dispFam = (selS && selS->type == ShapeType::Text) ? selS->fontFamily : currentFontFamily;

                        Font* ctrlFont = FontCache::Instance().Get(L"Microsoft YaHei", DpiScaleF(12.0f, dpi), FontStyleBold, UnitPixel);
                        Font* famFont  = FontCache::Instance().Get(L"Microsoft YaHei", DpiScaleF(11.0f, dpi), FontStyleRegular, UnitPixel);

                        auto drawSmallBtn = [&](const RECT& r, const wchar_t* t, Font* f) {
                            SolidBrush btnBg(IsSubHovered(r) ? Color(255, 76, 78, 88) : Color(255, 58, 58, 66));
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
                            if (IsSubHovered(br) && activeVal != values[i]) {
                                SolidBrush hb(Color(255, 58, 60, 68));
                                FillRoundedRectangle(g, &hb, static_cast<REAL>(br.left), static_cast<REAL>(br.top),
                                                     static_cast<REAL>(br.right - br.left), static_cast<REAL>(br.bottom - br.top),
                                                     DpiScaleF(5.0f, dpi));
                            }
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
                            SolidBrush inputBg(Color(255, 42, 44, 50));
                            Font* ctrlFont = FontCache::Instance().Get(L"Microsoft YaHei", DpiScaleF(12.0f, dpi), FontStyleBold, UnitPixel);
                            Font* lblFont  = FontCache::Instance().Get(L"Microsoft YaHei", DpiScaleF(11.0f, dpi), FontStyleRegular, UnitPixel);

                            SolidBrush decBg(IsSubHovered(subLayout.roundDecRect) ? Color(255, 76, 78, 88) : Color(255, 58, 58, 66));
                            FillRoundedRectangle(g, &decBg, static_cast<REAL>(subLayout.roundDecRect.left), static_cast<REAL>(subLayout.roundDecRect.top),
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

                            SolidBrush incBg(IsSubHovered(subLayout.roundIncRect) ? Color(255, 76, 78, 88) : Color(255, 58, 58, 66));
                            FillRoundedRectangle(g, &incBg, static_cast<REAL>(subLayout.roundIncRect.left), static_cast<REAL>(subLayout.roundIncRect.top),
                                                 static_cast<REAL>(subLayout.roundIncRect.right - subLayout.roundIncRect.left),
                                                 static_cast<REAL>(subLayout.roundIncRect.bottom - subLayout.roundIncRect.top), DpiScaleF(4.0f, dpi));
                            g.DrawString(L"+", -1, ctrlFont,
                                         RectF(static_cast<REAL>(subLayout.roundIncRect.left), static_cast<REAL>(subLayout.roundIncRect.top),
                                               static_cast<REAL>(subLayout.roundIncRect.right - subLayout.roundIncRect.left),
                                               static_cast<REAL>(subLayout.roundIncRect.bottom - subLayout.roundIncRect.top)), &sfC, &whiteBrush);
                        }
                    }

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
                                } else if (IsSubHovered(sr)) {
                                    Pen hp(Color(210, 255, 255, 255), 1.4f);
                                    DrawRoundedRectangle(g, &hp, sx - 1, sy - 1, sw + 2, sh + 2, DpiScaleF(4.5f, dpi));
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
                                SolidBrush gb(IsSubHovered(sr) ? Color(255, 76, 78, 88) : Color(255, 58, 60, 68));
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

                // Hover tooltip pill above/below hovered main button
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
            // Pre-selection state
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
                int bx = static_cast<int>(mon.left) + (static_cast<int>(mon.right - mon.left) - bw) / 2;
                int by = static_cast<int>(mon.top) + (static_cast<int>(mon.bottom - mon.top) - bh) / 2;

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

        // 9. Magnifier & pixel color picker
        DrawLoupe(hMemDC, g);

        // 10. Live mosaic brush coverage ring cursor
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

        // 11. Present dirty rect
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
                if (LOWORD(lParam) == HTCLIENT) {
                    SyncCursorNow();
                    return TRUE;
                }
                return DefWindowProcW(hWnd, msg, wParam, lParam);
            case WM_CAPTURECHANGED:
                // Protect against external focus steal (UAC / Alt+Tab / notifications) locking drag state
                if (reinterpret_cast<HWND>(lParam) != hWnd) {
                    CancelActiveDrags();
                    InvalidateRect(hWnd, nullptr, FALSE);
                }
                return 0;
            case WM_TIMER:
                if (wParam == kTimerCaret && isEditingText) {
                    InvalidateRect(hWnd, &lastEditInvalidRect, FALSE);
                } else if (wParam == kTimerToolbarAnim && toolbarAnimStart != 0) {
                    InvalidateRect(hWnd, nullptr, FALSE);
                } else if (wParam == kTimerColorFeedback) {
                    if (GetTickCount() >= copiedHexExpireTick) {
                        KillTimer(hWnd, kTimerColorFeedback);
                        copiedHexFeedback.clear();
                        if (hasLastLoupeRect) InvalidateRect(hWnd, &lastLoupeRect, FALSE);
                        else InvalidateRect(hWnd, nullptr, FALSE);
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
                OnRButtonUp();
                return 0;
            case WM_IME_SETCONTEXT: {
                LRESULT res = DefWindowProcW(hWnd, msg, wParam, lParam);
                UpdateImeWindowPosition();
                return res;
            }
            case WM_IME_STARTCOMPOSITION:
                if (isEditingText) {
                    if (HasTextSelection()) ReplaceSelectedText(L"");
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
                    ResetCaretBlink();
                    InvalidateRect(hWnd, nullptr, FALSE);
                }
                return DefWindowProcW(hWnd, msg, wParam, lParam);
            case WM_IME_ENDCOMPOSITION:
                imeComposing = false;
                imeComposition.clear();
                imeCaretInComp = 0;
                ResetCaretBlink();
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

    void OnRButtonUp() {
        if (isEditingText) {
            // Cancel current text edit cleanly without losing existing text or closing overlay
            ResetEditingTextState();
            InvalidateRect(hWnd, nullptr, FALSE);
            SyncCursorNow();
            return;
        }
        if (selectionDone && shapes.empty() && !longPreviewActive && !isSelecting && !isResizing) {
            // Classic Snipaste/QQ behavior: right-click an unannotated selection clears it to re-select;
            // right-click again exits capture.
            selectionDone = false;
            selection = RECT{ 0, 0, 0, 0 };
            annotationMode = AnnotationMode::None;
            selectedIndex = -1;
            hoveredButtonIndex = -1;
            hasHoveredSubControl = false;
            StopToolbarSlideIn();
            if (g_config.IsWindowMode() && hasMousePos) {
                RECT rcWin{};
                hasDetectedWindow = screen.HitTestWindow(lastMousePt, rcWin);
                if (hasDetectedWindow) detectedWindowRect = rcWin;
            }
            InvalidateRect(hWnd, nullptr, FALSE);
            SyncCursorNow();
            return;
        }
        SendMessageW(hWnd, WM_CLOSE, 0, 0);
    }

    void OnMouseMove(POINT pt) {
        lastMousePt = pt;
        hasMousePos = true;
        showMosaicCursor = false;

        if (isPanningLongPreview && longPreviewActive) {
            int dx = pt.x - longPanLastPt.x;
            int dy = pt.y - longPanLastPt.y;
            if (dx != 0 || dy != 0) {
                longScrollX -= static_cast<double>(dx);
                longScrollY -= static_cast<double>(dy);
                ClampLongPreviewScroll();
                longPanLastPt = pt;
                InvalidateRect(hWnd, &selection, FALSE);
            }
            ApplyCursorForPoint(pt);
            return;
        }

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
            float curAngle = std::atan2(pt.y - cy, pt.x - cx) * 180.0f / kPi;
            float nextAngle = initialTextAngle + (curAngle - initialMouseAngle);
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
            if (diagonalLocalLength > 0.0f) {
                float rawScale = dNow / diagonalLocalLength;
                shp.scale = std::max(0.15f, std::min(15.0f, rawScale));
                // Use CLAMPED distance so the opposite corner stays pinned at min/max limits!
                float dClamped = shp.scale * diagonalLocalLength;
                float projX = fixedOppositeX + dClamped * initialScreenDirX;
                float projY = fixedOppositeY + dClamped * initialScreenDirY;
                float cxNew = (fixedOppositeX + projX) * 0.5f;
                float cyNew = (fixedOppositeY + projY) * 0.5f;
                shp.start.x = static_cast<LONG>(std::lround(cxNew - (shp.origW * 0.5f) * shp.scale));
                shp.start.y = static_cast<LONG>(std::lround(cyNew - (shp.origH * 0.5f) * shp.scale));
                shp.end.x   = static_cast<LONG>(std::lround(cxNew + (shp.origW * 0.5f) * shp.scale));
                shp.end.y   = static_cast<LONG>(std::lround(cyNew + (shp.origH * 0.5f) * shp.scale));
                shapeMovedDuringDrag = true;
            }
            InvalidateRect(hWnd, nullptr, FALSE);
        } else if (isResizingGenericShape && SelectedShape()) {
            auto& shp = *SelectedShape();
            bool shiftDown = (GetKeyState(VK_SHIFT) & 0x8000) != 0;
            if (shp.type == ShapeType::Arrow) {
                if (resizingGenericHandle == 0) {
                    shp.start = shiftDown ? ApplyShiftConstraint(ShapeType::Arrow, shp.end, pt) : pt;
                } else {
                    shp.end = shiftDown ? ApplyShiftConstraint(ShapeType::Arrow, shp.start, pt) : pt;
                }
            } else {
                // Anchor opposite corner for 4-corner rect/circle/mosaic resize
                POINT opp{};
                if (resizingGenericHandle == 0)      opp = POINT{ genericOrigRect.right, genericOrigRect.bottom };
                else if (resizingGenericHandle == 1) opp = POINT{ genericOrigRect.left,  genericOrigRect.bottom };
                else if (resizingGenericHandle == 2) opp = POINT{ genericOrigRect.left,  genericOrigRect.top };
                else                                 opp = POINT{ genericOrigRect.right, genericOrigRect.top };

                POINT dragged = shiftDown ? ApplyShiftConstraint(shp.type, opp, pt) : pt;
                shp.start = POINT{ std::min(opp.x, dragged.x), std::min(opp.y, dragged.y) };
                shp.end   = POINT{ std::max(opp.x, dragged.x), std::max(opp.y, dragged.y) };
            }
            shapeMovedDuringDrag = true;
            InvalidateRect(hWnd, nullptr, FALSE);
        } else if (isSelectingEditText && isEditingText) {
            int idx = HitTestEditingTextCaret(pt);
            if (idx != editingCaretIndex) {
                editingCaretIndex = idx;
                ResetCaretBlink();
                InvalidateRect(hWnd, nullptr, FALSE);
            }
        } else if (isDraggingEditingText && isEditingText) {
            editAnchorX = static_cast<float>(pt.x) - editingDragOffsetX;
            editAnchorY = static_cast<float>(pt.y) - editingDragOffsetY;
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
            // Fast localized invalidation when detected window hasn't changed!
            bool prevHasWin = hasDetectedWindow;
            RECT prevWinRc = detectedWindowRect;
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

            bool winChanged = (prevHasWin != hasDetectedWindow) ||
                              (hasDetectedWindow && EqualRect(&prevWinRc, &detectedWindowRect) == FALSE);
            if (winChanged || !hasLastLoupeRect) {
                InvalidateRect(hWnd, nullptr, FALSE);
            } else {
                RECT nextLoupe = ComputeLoupeRect(pt);
                RECT u{};
                UnionRect(&u, &lastLoupeRect, &nextLoupe);
                InvalidateRect(hWnd, &u, FALSE);
            }
        } else {
            // Post-selection hover tracking
            ToolbarLayout mainLayout = BuildMainLayout();
            SubToolbarLayout subLayout = BuildSubLayout(mainLayout);

            int nextHover = -1;
            if (PtInRect(&mainLayout.barBox, pt)) {
                for (size_t i = 0; i < mainLayout.buttons.size(); ++i) {
                    if (PtInRect(&mainLayout.buttons[i].rect, pt)) {
                        nextHover = static_cast<int>(i);
                        break;
                    }
                }
            }

            RECT nextSubRect{ 0, 0, 0, 0 };
            bool nextSubIBeam = false;
            bool nextHasSub = HitTestSubToolbarControl(subLayout, pt, nextSubRect, nextSubIBeam);
            bool onRoundInput = nextHasSub && nextSubIBeam;

            if (onRoundInput != isHoveringRoundRadius) {
                isHoveringRoundRadius = onRoundInput;
                editingRoundRadiusStr.clear();
                InvalidateRect(hWnd, &subLayout.box, FALSE);
            }
            if (nextHasSub != hasHoveredSubControl ||
                (nextHasSub && EqualRect(&nextSubRect, &hoveredSubControlRect) == FALSE)) {
                hasHoveredSubControl = nextHasSub;
                hoveredSubControlRect = nextSubRect;
                InvalidateRect(hWnd, &subLayout.box, FALSE);
            }
            if (nextHover != hoveredButtonIndex) {
                hoveredButtonIndex = nextHover;
                UINT dpi = ActiveUiDpi();
                RECT inv = mainLayout.barBox;
                inv.top -= DpiScale(36, dpi);
                inv.bottom += DpiScale(84, dpi);
                inv.left -= DpiScale(40, dpi);
                inv.right += DpiScale(40, dpi);
                InvalidateRect(hWnd, &inv, FALSE);
            }

            // Show live mosaic brush coverage circle only inside selection & outside toolbar chrome
            bool onAnyBar = (PtInRect(&mainLayout.barBox, pt) != FALSE) ||
                            (subLayout.kind != SubToolbarKind::None && PtInRect(&subLayout.box, pt) != FALSE);
            if (!onAnyBar && !longPreviewActive &&
                annotationMode == AnnotationMode::Mosaic && mosaicShapeMode == 0 &&
                PtInRect(&selection, pt)) {
                showMosaicCursor = true;
                mosaicCursorPt = pt;
            }
        }

        // Always sync cursor coherently
        ApplyCursorForPoint(pt);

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

    void OnLButtonDblClk(POINT pt) {
        if (!selectionDone || longPreviewActive) return;

        // If double-clicking inside the ACTIVE editing text box -> select all text cleanly!
        if (isEditingText && HitTestEditingTextBox(pt) == EditTextHitZone::Interior) {
            editingSelAnchor = 0;
            editingCaretIndex = static_cast<int>(editingText.size());
            ResetCaretBlink();
            InvalidateRect(hWnd, nullptr, FALSE);
            return;
        }

        // Find target text shape BEFORE committing any prior edit so vector mutation never invalidates references!
        int targetIdx = -1;
        for (int i = static_cast<int>(shapes.size()) - 1; i >= 0; --i) {
            if (isEditingText && i == editingOrigIndex) continue;
            auto& shp = shapes[static_cast<size_t>(i)];
            if (shp.type != ShapeType::Text || shp.text.empty()) continue;
            if (shp.origW <= 0.0f) {
                Gdiplus::Graphics g(screen.DoubleBufferDC());
                EnsureTextShapeMeasured(g, shp);
            }
            if (HitTestShape(shp, pt)) {
                targetIdx = i;
                break;
            }
        }
        if (targetIdx < 0) return;

        // Cancel any transient drag started by the first click of the double-click
        CancelActiveDrags();
        if (GetCapture() == hWnd) ReleaseCapture();

        // Commit previous editing text safely, adjusting targetIdx if an empty earlier shape was erased
        if (isEditingText) {
            int oldOrig = editingOrigIndex;
            bool willEraseOld = (editingText.empty() && oldOrig >= 0 && oldOrig < static_cast<int>(shapes.size()));
            CommitEditingText();
            if (willEraseOld && oldOrig < targetIdx) {
                --targetIdx;
            }
        }
        if (targetIdx < 0 || targetIdx >= static_cast<int>(shapes.size())) return;

        // Copy fields by value from stable target shape
        DrawingShape snapShp = shapes[static_cast<size_t>(targetIdx)];
        if (snapShp.origW <= 0.0f) {
            Gdiplus::Graphics g(screen.DoubleBufferDC());
            EnsureTextShapeMeasured(g, snapShp);
            shapes[static_cast<size_t>(targetIdx)] = snapShp;
        }

        // Remember prior tool mode so completing re-edit returns cleanly to it
        modeBeforeReedit = annotationMode;
        restoreModeAfterEdit = (annotationMode != AnnotationMode::Text);

        // Compute exact visual top-left anchor from rotated/scaled center so box stays rock-steady
        float cx = (snapShp.start.x + snapShp.end.x) * 0.5f;
        float cy = (snapShp.start.y + snapShp.end.y) * 0.5f;
        float rad = snapShp.angle * kPi / 180.0f;
        float ox = -snapShp.origW * 0.5f * snapShp.scale;
        float oy = -snapShp.origH * 0.5f * snapShp.scale;

        isEditingText = true;
        editingOrigIndex = targetIdx;
        selectedIndex = -1; // Keep shapes[editingOrigIndex] completely untouched during re-edit!
        editingText = snapShp.text;
        editAnchorX = cx + (ox * std::cos(rad) - oy * std::sin(rad));
        editAnchorY = cy + (ox * std::sin(rad) + oy * std::cos(rad));
        editAngle = snapShp.angle;
        editScale = snapShp.scale;
        currentColor = snapShp.color;
        currentThickness = snapShp.thickness;
        currentFontSize = snapShp.fontSize;
        currentFontFamily = snapShp.fontFamily;
        currentFontStyle = snapShp.fontStyle;
        imeComposing = false;
        imeComposition.clear();
        imeCaretInComp = 0;

        // Place caret right where the user double-clicked!
        editingCaretIndex = HitTestEditingTextCaret(pt);
        editingSelAnchor = editingCaretIndex;
        ResetCaretBlink();

        InvalidateRect(hWnd, nullptr, FALSE);
        SyncCursorNow();
    }

    bool HandleSubToolbarClick(const SubToolbarLayout& sub, POINT pt) {
        if (sub.kind == SubToolbarKind::None || !PtInRect(&sub.box, pt)) return false;

        DrawingShape* selS = SelectedShape();

        if (sub.kind == SubToolbarKind::Mosaic) {
            if (PtInRect(&sub.chipBrush, pt)) {
                mosaicShapeMode = 0;
                InvalidateRect(hWnd, nullptr, FALSE);
                SyncCursorNow();
                return true;
            }
            if (PtInRect(&sub.chipRect, pt)) {
                mosaicShapeMode = 1;
                showMosaicCursor = false;
                circleOnBuffer = false;
                InvalidateRect(hWnd, nullptr, FALSE);
                SyncCursorNow();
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
                SetCursor(nullptr);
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
                int cur = (selS && selS->type == ShapeType::Text) ? selS->fontSize : currentFontSize;
                int next = std::max(8, std::min(120, cur + delta));
                currentFontSize = next;
                if (selS && selS->type == ShapeType::Text) {
                    history.RecordBeforeChange(shapes);
                    selS->fontSize = next;
                    selS->origW = 0.0f;
                }
                if (isEditingText) ResetCaretBlink();
                InvalidateRect(hWnd, nullptr, FALSE);
            };
            if (PtInRect(&sub.fontDecRect, pt)) { applySize(-2); return true; }
            if (PtInRect(&sub.fontIncRect, pt)) { applySize(+2); return true; }
            if (PtInRect(&sub.fontFamilyRect, pt)) {
                std::wstring fam = (selS && selS->type == ShapeType::Text) ? selS->fontFamily : currentFontFamily;
                int sz = (selS && selS->type == ShapeType::Text) ? selS->fontSize : currentFontSize;
                int st = (selS && selS->type == ShapeType::Text) ? selS->fontStyle : currentFontStyle;
                if (PromptForFont(hWnd, fam, sz, st)) {
                    currentFontFamily = fam;
                    currentFontSize = sz;
                    currentFontStyle = st;
                    if (selS && selS->type == ShapeType::Text) {
                        history.RecordBeforeChange(shapes);
                        selS->fontFamily = fam;
                        selS->fontSize = sz;
                        selS->fontStyle = st;
                        selS->origW = 0.0f;
                    }
                }
                SetForegroundWindow(hWnd);
                SetFocus(hWnd);
                if (isEditingText) ResetCaretBlink();
                InvalidateRect(hWnd, nullptr, FALSE);
                SyncCursorNow();
                return true;
            }
        } else {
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
                    SyncCursorNow();
                }
                if (apply) {
                    currentColor = picked;
                    // Note: SelectedShape() returns nullptr while isEditingText, so Esc remains 100% lossless!
                    if (selS) {
                        history.RecordBeforeChange(shapes);
                        selS->color = picked;
                    }
                    if (isEditingText) ResetCaretBlink();
                }
                InvalidateRect(hWnd, nullptr, FALSE);
                return true;
            }
        }
        return true;
    }

    void OnLButtonDown(POINT pt) {
        if (!selectionDone) {
            startPos = pt;
            selection = RECT{ pt.x, pt.y, pt.x, pt.y };
            isSelecting = true;
            isPossibleClick = g_config.IsWindowMode();
            SetCapture(hWnd);
            InvalidateRect(hWnd, nullptr, FALSE);
            ApplyCursorForPoint(pt);
            return;
        }

        ToolbarLayout mainLayout = BuildMainLayout();
        SubToolbarLayout subLayout = BuildSubLayout(mainLayout);

        if (HandleSubToolbarClick(subLayout, pt)) return;

        for (size_t i = 0; i < mainLayout.buttons.size(); ++i) {
            if (PtInRect(&mainLayout.buttons[i].rect, pt)) {
                if (mainLayout.buttons[i].enabled) {
                    hoveredButtonIndex = static_cast<int>(i);
                    if (mainLayout.buttons[i].action == ToolAction::LongCapture) {
                        // Defer hiding overlay until button-up so WM_LBUTTONUP never leaks into underlying app!
                        pendingLongCapture = true;
                        SetCapture(hWnd);
                        return;
                    }
                    HandleToolbarAction(mainLayout.buttons[i].action);
                }
                return;
            }
        }
        if (PtInRect(&mainLayout.barBox, pt)) return;
        if (longPreviewActive) {
            if (PtInRect(&selection, pt) && (LongPreviewMaxScrollY() > 0.5 || LongPreviewMaxScrollX() > 0.5)) {
                isPanningLongPreview = true;
                longPanLastPt = pt;
                SetCapture(hWnd);
                ApplyCursorForPoint(pt);
            }
            return;
        }

        // 1. Active inline text editor: interior -> place caret / drag-select; border -> drag-move!
        if (isEditingText) {
            EditTextHitZone z = HitTestEditingTextBox(pt);
            if (z == EditTextHitZone::Interior) {
                int idx = HitTestEditingTextCaret(pt);
                bool shift = (GetKeyState(VK_SHIFT) & 0x8000) != 0;
                editingCaretIndex = idx;
                if (!shift) editingSelAnchor = idx;
                isSelectingEditText = true;
                ResetCaretBlink();
                SetCapture(hWnd);
                InvalidateRect(hWnd, nullptr, FALSE);
                ApplyCursorForPoint(pt);
                return;
            }
            if (z == EditTextHitZone::Border) {
                isDraggingEditingText = true;
                editingDragOffsetX = static_cast<float>(pt.x) - editAnchorX;
                editingDragOffsetY = static_cast<float>(pt.y) - editAnchorY;
                SetCapture(hWnd);
                ApplyCursorForPoint(pt);
                return;
            }
            // Clicked OUTSIDE active text editor -> commit it cleanly and STOP (don't abruptly spawn a second empty box!)
            CommitEditingText();
            InvalidateRect(hWnd, nullptr, FALSE);
            SyncCursorNow();
            return;
        }

        UINT dpi = ActiveUiDpi();

        // 2. Selected shape handles (text rotate/resize OR arrow endpoints / rect-circle-mosaic 4 corners)
        if (DrawingShape* selS = SelectedShape()) {
            if (selS->type == ShapeType::Text && !selS->text.empty() && selS->origW > 0.0f) {
                float cx = (selS->start.x + selS->end.x) * 0.5f;
                float cy = (selS->start.y + selS->end.y) * 0.5f;
                if (HitTestTextRotateHandle(*selS, pt, dpi)) {
                    preTransformSnapshot = shapes;
                    shapeMovedDuringDrag = false;
                    isRotatingText = true;
                    initialMouseAngle = std::atan2(pt.y - cy, pt.x - cx) * 180.0f / kPi;
                    initialTextAngle = selS->angle;
                    SetCapture(hWnd);
                    ApplyCursorForPoint(pt);
                    return;
                }
                int rh = HitTestTextResizeHandle(*selS, pt, dpi);
                if (rh >= 0) {
                    preTransformSnapshot = shapes;
                    shapeMovedDuringDrag = false;
                    isResizingText = true;
                    resizingTextCorner = rh;

                    float lxDrag = 0, lyDrag = 0, lxOpp = 0, lyOpp = 0;
                    if (rh == 0)      { lxDrag = -selS->origW * 0.5f; lyDrag = -selS->origH * 0.5f; lxOpp =  selS->origW * 0.5f; lyOpp =  selS->origH * 0.5f; }
                    else if (rh == 1) { lxDrag =  selS->origW * 0.5f; lyDrag = -selS->origH * 0.5f; lxOpp = -selS->origW * 0.5f; lyOpp =  selS->origH * 0.5f; }
                    else              { lxDrag = -selS->origW * 0.5f; lyDrag =  selS->origH * 0.5f; lxOpp =  selS->origW * 0.5f; lyOpp = -selS->origH * 0.5f; }

                    float rad = selS->angle * kPi / 180.0f;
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
                    ApplyCursorForPoint(pt);
                    return;
                }
            } else {
                int gh = HitTestGenericShapeHandle(*selS, pt, dpi);
                if (gh >= 0) {
                    preTransformSnapshot = shapes;
                    shapeMovedDuringDrag = false;
                    isResizingGenericShape = true;
                    resizingGenericHandle = gh;
                    genericOrigRect = RECT{
                        std::min(selS->start.x, selS->end.x),
                        std::min(selS->start.y, selS->end.y),
                        std::max(selS->start.x, selS->end.x),
                        std::max(selS->start.y, selS->end.y)
                    };
                    SetCapture(hWnd);
                    ApplyCursorForPoint(pt);
                    return;
                }
            }
        }

        // 3. Inside selection area
        if (PtInRect(&selection, pt)) {
            if (annotationMode == AnnotationMode::None) {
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
                        ApplyCursorForPoint(pt);
                        return;
                    }
                }
                if (selectedIndex >= 0) {
                    selectedIndex = -1;
                    InvalidateRect(hWnd, nullptr, FALSE);
                    SyncCursorNow();
                    return;
                }
            } else if (annotationMode == AnnotationMode::Text) {
                for (int i = static_cast<int>(shapes.size()) - 1; i >= 0; --i) {
                    auto& shp = shapes[static_cast<size_t>(i)];
                    if (shp.type != ShapeType::Text || shp.text.empty()) continue;
                    if (shp.origW <= 0.0f) {
                        Gdiplus::Graphics g(screen.DoubleBufferDC());
                        EnsureTextShapeMeasured(g, shp);
                    }
                    if (HitTestShape(shp, pt)) {
                        selectedIndex = i;
                        preTransformSnapshot = shapes;
                        shapeMovedDuringDrag = false;
                        isDraggingShape = true;
                        shapeDragLastPt = pt;
                        currentColor = shp.color;
                        SetCapture(hWnd);
                        InvalidateRect(hWnd, nullptr, FALSE);
                        ApplyCursorForPoint(pt);
                        return;
                    }
                }
                // If a text shape was selected, first click on blank space deselects cleanly instead of forcing a new box
                if (selectedIndex >= 0) {
                    selectedIndex = -1;
                    InvalidateRect(hWnd, nullptr, FALSE);
                    SyncCursorNow();
                    return;
                }
                BeginEditingNewText(pt);
                InvalidateRect(hWnd, nullptr, FALSE);
                return;
            } else if (annotationMode == AnnotationMode::Step) {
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
                ApplyCursorForPoint(pt);
                return;
            }
        }

        // 4. Selection handles OR outside selection
        selectedIndex = -1;
        ResizeHandle rh = HitTestSelectionHandle(pt);
        if (rh != ResizeHandle::None) {
            isResizing = true;
            activeHandle = rh;
            dragStartPos = pt;
            dragStartRect = selection;
            SetCapture(hWnd);
            InvalidateRect(hWnd, nullptr, FALSE);
            ApplyCursorForPoint(pt);
        } else if (shapes.empty()) {
            // Only allow starting a brand-new selection when user hasn't drawn annotations yet!
            selectionDone = false;
            history.Clear();
            annotationMode = AnnotationMode::None;
            startPos = pt;
            selection = RECT{ pt.x, pt.y, pt.x, pt.y };
            isSelecting = true;
            isPossibleClick = g_config.IsWindowMode();
            SetCapture(hWnd);
            InvalidateRect(hWnd, nullptr, FALSE);
            ApplyCursorForPoint(pt);
        } else {
            // Protect user's annotations from accidental outside click!
            InvalidateRect(hWnd, nullptr, FALSE);
            SyncCursorNow();
        }
    }

    void OnLButtonUp(POINT pt) {
        if (pendingLongCapture) {
            pendingLongCapture = false;
            if (GetCapture() == hWnd) ReleaseCapture();
            ToolbarLayout mainLayout = BuildMainLayout();
            bool stillOnLongBtn = false;
            for (const auto& btn : mainLayout.buttons) {
                if (btn.action == ToolAction::LongCapture && PtInRect(&btn.rect, pt)) {
                    stillOnLongBtn = true;
                    break;
                }
            }
            if (stillOnLongBtn) {
                EnterScrollCapture();
            } else {
                ApplyCursorForPoint(pt);
            }
            return;
        }
        if (isPanningLongPreview) {
            isPanningLongPreview = false;
            if (GetCapture() == hWnd) ReleaseCapture();
            ApplyCursorForPoint(pt);
            return;
        }
        if (mosaicSliderDrag != 0) {
            bool wasQuality = (mosaicSliderDrag == 2);
            mosaicSliderDrag = 0;
            ReleaseCapture();
            SaveConfig();
            if (wasQuality && shapeMovedDuringDrag) {
                history.RecordBeforeChange(preTransformSnapshot);
                shapeMovedDuringDrag = false;
            }
            InvalidateRect(hWnd, nullptr, FALSE);
            ApplyCursorForPoint(pt);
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
            ApplyCursorForPoint(pt);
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
            ApplyCursorForPoint(pt);
            return;
        }
        if (isResizingGenericShape) {
            isResizingGenericShape = false;
            resizingGenericHandle = -1;
            ReleaseCapture();
            if (shapeMovedDuringDrag) {
                history.RecordBeforeChange(preTransformSnapshot);
                shapeMovedDuringDrag = false;
            }
            InvalidateRect(hWnd, nullptr, FALSE);
            ApplyCursorForPoint(pt);
            return;
        }
        if (isSelectingEditText) {
            isSelectingEditText = false;
            ReleaseCapture();
            ApplyCursorForPoint(pt);
            return;
        }
        if (isDraggingEditingText) {
            isDraggingEditingText = false;
            ReleaseCapture();
            InvalidateRect(hWnd, nullptr, FALSE);
            ApplyCursorForPoint(pt);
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
            ApplyCursorForPoint(pt);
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
            ApplyCursorForPoint(pt);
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
            ApplyCursorForPoint(pt);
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
            ApplyCursorForPoint(pt);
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
                        if (hasLastLoupeRect) InvalidateRect(hWnd, &lastLoupeRect, FALSE);
                        else InvalidateRect(hWnd, nullptr, FALSE);
                    }
                }
                return;
            }
        }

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

        // Full-featured inline text editor keyboard handling
        if (isEditingText) {
            if (ctrl && vk == 'A') {
                editingSelAnchor = 0;
                editingCaretIndex = static_cast<int>(editingText.size());
                ResetCaretBlink();
                InvalidateRect(hWnd, nullptr, FALSE);
                return;
            }
            if (ctrl && vk == 'C') {
                int s = 0, e = 0;
                GetTextSelectionRange(s, e);
                std::wstring chunk = (e > s) ? editingText.substr(static_cast<size_t>(s), static_cast<size_t>(e - s)) : editingText;
                if (!chunk.empty()) CopyTextToClipboard(chunk);
                return;
            }
            if (ctrl && vk == 'X') {
                int s = 0, e = 0;
                GetTextSelectionRange(s, e);
                if (e > s) {
                    CopyTextToClipboard(editingText.substr(static_cast<size_t>(s), static_cast<size_t>(e - s)));
                    ReplaceSelectedText(L"");
                    InvalidateRect(hWnd, nullptr, FALSE);
                }
                return;
            }
            if (ctrl && vk == 'V') {
                std::wstring pasted = ReadClipboardText(hWnd);
                if (!pasted.empty()) {
                    ReplaceSelectedText(pasted);
                    InvalidateRect(hWnd, nullptr, FALSE);
                }
                return;
            }
            if (vk == VK_BACK) {
                if (HasTextSelection()) {
                    ReplaceSelectedText(L"");
                    InvalidateRect(hWnd, nullptr, FALSE);
                } else if (DeletePrevCodePoint(editingText, editingCaretIndex)) {
                    editingSelAnchor = editingCaretIndex;
                    ResetCaretBlink();
                    InvalidateRect(hWnd, nullptr, FALSE);
                }
            } else if (vk == VK_DELETE) {
                if (HasTextSelection()) {
                    ReplaceSelectedText(L"");
                    InvalidateRect(hWnd, nullptr, FALSE);
                } else if (DeleteNextCodePoint(editingText, editingCaretIndex)) {
                    editingSelAnchor = editingCaretIndex;
                    ResetCaretBlink();
                    InvalidateRect(hWnd, nullptr, FALSE);
                }
            } else if (vk == VK_LEFT) {
                if (!shift && HasTextSelection()) {
                    int s = 0, e = 0;
                    GetTextSelectionRange(s, e);
                    editingCaretIndex = editingSelAnchor = s;
                } else {
                    MoveCaretLeft(editingText, editingCaretIndex);
                    if (!shift) editingSelAnchor = editingCaretIndex;
                }
                ResetCaretBlink();
                InvalidateRect(hWnd, nullptr, FALSE);
            } else if (vk == VK_RIGHT) {
                if (!shift && HasTextSelection()) {
                    int s = 0, e = 0;
                    GetTextSelectionRange(s, e);
                    editingCaretIndex = editingSelAnchor = e;
                } else {
                    MoveCaretRight(editingText, editingCaretIndex);
                    if (!shift) editingSelAnchor = editingCaretIndex;
                }
                ResetCaretBlink();
                InvalidateRect(hWnd, nullptr, FALSE);
            } else if (vk == VK_UP) {
                MoveCaretVertical(-1, shift);
                InvalidateRect(hWnd, nullptr, FALSE);
            } else if (vk == VK_DOWN) {
                MoveCaretVertical(+1, shift);
                InvalidateRect(hWnd, nullptr, FALSE);
            } else if (vk == VK_HOME) {
                editingCaretIndex = 0;
                if (!shift) editingSelAnchor = 0;
                ResetCaretBlink();
                InvalidateRect(hWnd, nullptr, FALSE);
            } else if (vk == VK_END) {
                editingCaretIndex = static_cast<int>(editingText.size());
                if (!shift) editingSelAnchor = editingCaretIndex;
                ResetCaretBlink();
                InvalidateRect(hWnd, nullptr, FALSE);
            } else if (vk == VK_RETURN) {
                if (shift) {
                    ReplaceSelectedText(L"\n");
                } else {
                    CommitEditingText();
                }
                InvalidateRect(hWnd, nullptr, FALSE);
            } else if (vk == VK_ESCAPE) {
                ResetEditingTextState();
                InvalidateRect(hWnd, nullptr, FALSE);
                SyncCursorNow();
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
        if (vk == 'T' && selectionDone)         { DoPin(); return; }
        if (!ctrl && vk == 'L' && selectionDone && !longPreviewActive) { EnterScrollCapture(); return; }

        // Long preview keyboard navigation (scroll + zoom + fit/read toggle)
        if (longPreviewActive) {
            int pageStep = std::max(80, static_cast<int>((selection.bottom - selection.top) * 0.8));
            int lineStep = DpiScale(80, ActiveUiDpi());
            if (vk == VK_DOWN) {
                longScrollY += lineStep;
                ClampLongPreviewScroll();
                InvalidateRect(hWnd, &selection, FALSE);
                return;
            }
            if (vk == VK_UP) {
                longScrollY -= lineStep;
                ClampLongPreviewScroll();
                InvalidateRect(hWnd, &selection, FALSE);
                return;
            }
            if (vk == VK_NEXT) {
                longScrollY += pageStep;
                ClampLongPreviewScroll();
                InvalidateRect(hWnd, &selection, FALSE);
                return;
            }
            if (vk == VK_PRIOR) {
                longScrollY -= pageStep;
                ClampLongPreviewScroll();
                InvalidateRect(hWnd, &selection, FALSE);
                return;
            }
            if (vk == VK_HOME) {
                longScrollY = 0.0;
                InvalidateRect(hWnd, &selection, FALSE);
                return;
            }
            if (vk == VK_END) {
                longScrollY = LongPreviewMaxScrollY();
                InvalidateRect(hWnd, &selection, FALSE);
                return;
            }
            if (vk == '0' || vk == VK_NUMPAD0) {
                bool atFit = (std::fabs(longPreviewScale - longFitScale) < 0.015);
                UpdateLongPreviewViewportForScale(atFit ? longReadScale : longFitScale, true);
                InvalidateRect(hWnd, nullptr, FALSE);
                SyncCursorNow();
                return;
            }
        }

        if ((vk == VK_DELETE || vk == VK_BACK) && SelectedShape()) {
            history.RecordBeforeChange(shapes);
            shapes.erase(shapes.begin() + selectedIndex);
            selectedIndex = -1;
            InvalidateRect(hWnd, nullptr, FALSE);
            SyncCursorNow();
            return;
        }

        // Pointer mode shortcut (V or 0)
        if (!ctrl && selectionDone && !longPreviewActive && (vk == 'V' || vk == '0')) {
            annotationMode = AnnotationMode::None;
            showMosaicCursor = false;
            circleOnBuffer = false;
            InvalidateRect(hWnd, nullptr, FALSE);
            SyncCursorNow();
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

        // Arrow keys: 1px (Ctrl: 10px) nudge selected shape OR selection box
        if (selectionDone && !longPreviewActive &&
            (vk == VK_LEFT || vk == VK_RIGHT || vk == VK_UP || vk == VK_DOWN)) {
            int step = ctrl ? 10 : 1;
            int dx = (vk == VK_LEFT ? -step : (vk == VK_RIGHT ? step : 0));
            int dy = (vk == VK_UP   ? -step : (vk == VK_DOWN  ? step : 0));
            if (DrawingShape* selS = SelectedShape()) {
                history.RecordBeforeChange(shapes);
                TranslateShape(*selS, dx, dy);
            } else if (shift) {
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
            ReplaceSelectedText(std::wstring(1, ch));
            InvalidateRect(hWnd, nullptr, FALSE);
        }
    }

    void OnMouseWheel(int delta) {
        if (longPreviewActive) {
            bool ctrl = (GetKeyState(VK_CONTROL) & 0x8000) != 0;
            if (ctrl) {
                double factor = (delta > 0) ? 1.15 : (1.0 / 1.15);
                UpdateLongPreviewViewportForScale(longPreviewScale * factor, true);
                InvalidateRect(hWnd, nullptr, FALSE);
                SyncCursorNow();
            } else {
                double step = static_cast<double>(DpiScale(110, ActiveUiDpi()));
                longScrollY -= (delta > 0 ? step : -step);
                ClampLongPreviewScroll();
                InvalidateRect(hWnd, &selection, FALSE);
            }
            return;
        }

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

        if (isEditingText) {
            currentFontSize = std::max(8, std::min(120, currentFontSize + (delta > 0 ? 2 : -2)));
            ResetCaretBlink();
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
    if (IsOverlayActive()) {
        if (g_overlaySession && g_overlaySession->scrollSession.IsActive()) {
            g_overlaySession->scrollSession.BringToFront();
        }
        return;
    }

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
    g_overlaySession->SyncCursorNow();
}

} // namespace snap
