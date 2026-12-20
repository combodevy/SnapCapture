#include "ui/toolbar_layout.h"
#include "core/dpi.h"

#include <algorithm>
#include <cmath>

namespace snap {

namespace {

constexpr uint32_t kPresetColors[7] = {
    0xFFE74C3Cu, // Red
    0xFF3498DBu, // Blue
    0xFF2ECC71u, // Green
    0xFFF1C40Fu, // Yellow
    0xFF95A5A6u, // Gray
    0xFFFFFFFFu, // White
    0xFF2C3E50u  // Dark Slate
};

} // namespace

const uint32_t* GetPresetColors() {
    return kPresetColors;
}

SubToolbarKind ResolveSubToolbarKind(AnnotationMode mode, bool isEditingText, const DrawingShape* selectedShape) {
    if (isEditingText || mode == AnnotationMode::Text) return SubToolbarKind::Text;
    if (mode == AnnotationMode::Mosaic) return SubToolbarKind::Mosaic;
    if (mode == AnnotationMode::Rectangle) return SubToolbarKind::Rectangle;
    if (mode == AnnotationMode::Step) return SubToolbarKind::StepBadge;
    if (mode == AnnotationMode::Circle || mode == AnnotationMode::Arrow ||
        mode == AnnotationMode::Pencil || mode == AnnotationMode::Highlighter) {
        return SubToolbarKind::BasicStroke;
    }

    if (selectedShape) {
        switch (selectedShape->type) {
            case ShapeType::Text:        return SubToolbarKind::Text;
            case ShapeType::Rectangle:   return SubToolbarKind::Rectangle;
            case ShapeType::Step:        return SubToolbarKind::StepBadge;
            case ShapeType::MosaicBrush:
            case ShapeType::MosaicRect:  return SubToolbarKind::Mosaic;
            default:                     return SubToolbarKind::BasicStroke;
        }
    }
    return SubToolbarKind::None;
}

ToolbarLayout ComputeToolbarLayout(const RECT& selOverlay,
                                   const RECT& monitorBoundsOverlay,
                                   UINT dpi,
                                   bool longPreviewActive,
                                   bool hasSubToolbar,
                                   bool canUndo,
                                   bool canRedo) {
    ToolbarLayout layout;
    layout.dpi = dpi;
    auto S = [&](int px) { return DpiScale(px, dpi); };

    int btnW = S(36);
    int btnH = S(32);
    int gap = S(4);
    int sepW = S(13);
    int padX = S(8);
    int padY = S(6);
    int subH = hasSubToolbar ? S(42) : 0;
    int margin = S(8);

    struct Spec {
        ToolAction action;
        uint32_t color;
        const wchar_t* tip;
        bool enabled;
        bool sepBefore;
    };

    std::vector<Spec> specs;
    if (longPreviewActive) {
        const Spec longSpecs[] = {
            { ToolAction::Pin,     0xFFD2D2D8u, L"贴图到屏幕 (T)", true, false },
            { ToolAction::Save,    0xFFD2D2D8u, L"另存为 PNG (Ctrl+S)", true, true },
            { ToolAction::Cancel,  0xFFF05C5Cu, L"取消 (Esc)", true, false },
            { ToolAction::Confirm, 0xFF2ECC71u, L"完成并复制 (Enter)", true, false }
        };
        specs.assign(std::begin(longSpecs), std::end(longSpecs));
    } else {
        const Spec normalSpecs[] = {
            { ToolAction::Rect,        0xFFD2D2D8u, L"矩形 (1)", true, false },
            { ToolAction::Circle,      0xFFD2D2D8u, L"椭圆 (2)", true, false },
            { ToolAction::Arrow,       0xFFD2D2D8u, L"箭头 (3)", true, false },
            { ToolAction::Pencil,      0xFFD2D2D8u, L"画笔 (4)", true, false },
            { ToolAction::Highlighter, 0xFFD2D2D8u, L"荧光笔 (5)", true, false },
            { ToolAction::Mosaic,      0xFFD2D2D8u, L"马赛克 (6)", true, false },
            { ToolAction::Step,        0xFFD2D2D8u, L"步骤序号 (7)", true, false },
            { ToolAction::Text,        0xFFD2D2D8u, L"文字 (8)", true, false },
            { ToolAction::LongCapture, 0xFFD2D2D8u, L"滚动长截屏 (L)", true, true },
            { ToolAction::Pin,         0xFFD2D2D8u, L"贴图到屏幕 (T)", true, false },
            { ToolAction::Undo,        0xFFD2D2D8u, L"撤销 (Ctrl+Z)", canUndo, true },
            { ToolAction::Redo,        0xFFD2D2D8u, L"重做 (Ctrl+Y)", canRedo, false },
            { ToolAction::Save,        0xFFD2D2D8u, L"另存为 PNG (Ctrl+S)", true, true },
            { ToolAction::Cancel,      0xFFF05C5Cu, L"取消 (Esc)", true, false },
            { ToolAction::Confirm,     0xFF2ECC71u, L"完成并复制 (Enter)", true, false }
        };
        specs.assign(std::begin(normalSpecs), std::end(normalSpecs));
    }

    int totalW = padX * 2;
    for (size_t i = 0; i < specs.size(); ++i) {
        if (i > 0) totalW += specs[i].sepBefore ? sepW : gap;
        totalW += btnW;
    }
    int barH = btnH + padY * 2;
    int totalH = barH + subH;

    int monL = monitorBoundsOverlay.left;
    int monT = monitorBoundsOverlay.top;
    int monR = monitorBoundsOverlay.right;
    int monB = monitorBoundsOverlay.bottom;

    int tx = selOverlay.right - totalW;
    int ty = selOverlay.bottom + margin;
    if (ty + totalH > monB - S(4)) {
        ty = selOverlay.top - totalH - margin;
    }
    if (ty < monT + S(4)) {
        ty = std::max(monT + S(4), static_cast<int>(selOverlay.bottom) - totalH - margin);
    }
    if (tx < monL + S(4)) {
        tx = std::max(monL + S(4), static_cast<int>(selOverlay.left));
    }
    if (tx + totalW > monR - S(4)) {
        tx = std::max(monL + S(4), monR - totalW - S(4));
    }

    layout.barBox = RECT{ tx, ty, tx + totalW, ty + barH };

    int curX = tx + padX;
    int curY = ty + padY;
    layout.buttons.reserve(specs.size());
    for (size_t i = 0; i < specs.size(); ++i) {
        if (i > 0) {
            if (specs[i].sepBefore) {
                layout.separatorXs.push_back(curX + sepW / 2);
                curX += sepW;
            } else {
                curX += gap;
            }
        }
        ToolbarButtonItem item;
        item.action = specs[i].action;
        item.rect = RECT{ curX, curY, curX + btnW, curY + btnH };
        item.defaultColor = specs[i].color;
        item.tooltip = specs[i].tip;
        item.enabled = specs[i].enabled;
        layout.buttons.push_back(item);
        curX += btnW;
    }

    return layout;
}

SubToolbarLayout ComputeSubToolbarLayout(const ToolbarLayout& mainLayout,
                                         SubToolbarKind kind,
                                         int mosaicShapeMode) {
    SubToolbarLayout sub;
    sub.kind = kind;
    if (kind == SubToolbarKind::None) return sub;

    UINT dpi = mainLayout.dpi;
    auto S = [&](int px) { return DpiScale(px, dpi); };

    int stX = mainLayout.barBox.left;
    int stY = mainLayout.barBox.bottom + S(5);
    int stH = S(36);
    int stW = mainLayout.barBox.right - mainLayout.barBox.left;
    sub.box = RECT{ stX, stY, stX + stW, stY + stH };

    if (kind == SubToolbarKind::Mosaic) {
        int chipY = stY + S(7);
        int chipH = S(22);
        int chipW = S(44);
        sub.chipBrush = RECT{ stX + S(12),  chipY, stX + S(12) + chipW,  chipY + chipH };
        sub.chipRect  = RECT{ stX + S(60),  chipY, stX + S(60) + chipW,  chipY + chipH };
        sub.chipPixel = RECT{ stX + S(116), chipY, stX + S(116) + chipW, chipY + chipH };
        sub.chipBlur  = RECT{ stX + S(164), chipY, stX + S(164) + chipW, chipY + chipH };

        int sliderTrackW = S(96);
        int cy = stY + stH / 2;

        if (mosaicShapeMode == 0) {
            int lblX = stX + S(222);
            int trkX = stX + S(254);
            sub.brushSliderLabel = RECT{ lblX, cy - S(10), lblX + S(30), cy + S(10) };
            sub.brushSliderTrack = RECT{ trkX, cy - S(2), trkX + sliderTrackW, cy + S(2) };
            sub.brushSliderHit   = RECT{ trkX - S(6), stY + S(4), trkX + sliderTrackW + S(6), stY + stH - S(4) };
            sub.brushSliderStrip = RECT{ lblX - S(4), stY + S(2), trkX + sliderTrackW + S(36), stY + stH - S(2) };
        }

        int qLblX = stX + S(396);
        int qTrkX = stX + S(428);
        sub.qualitySliderLabel = RECT{ qLblX, cy - S(10), qLblX + S(30), cy + S(10) };
        sub.qualitySliderTrack = RECT{ qTrkX, cy - S(2), qTrkX + sliderTrackW, cy + S(2) };
        sub.qualitySliderHit   = RECT{ qTrkX - S(6), stY + S(4), qTrkX + sliderTrackW + S(6), stY + stH - S(4) };
        sub.qualitySliderStrip = RECT{ qLblX - S(4), stY + S(2), qTrkX + sliderTrackW + S(36), stY + stH - S(2) };
        return sub;
    }

    int colorStartOffset = S(116);
    if (kind == SubToolbarKind::BasicStroke || kind == SubToolbarKind::StepBadge || kind == SubToolbarKind::Rectangle) {
        for (int i = 0; i < 3; ++i) {
            int bx = stX + S(12) + i * S(30);
            int by = stY + S(6);
            sub.sizeButtons[i] = RECT{ bx, by, bx + S(24), by + S(24) };
        }
        if (kind == SubToolbarKind::Rectangle) {
            sub.roundDecRect   = RECT{ stX + S(108), stY + S(8), stX + S(128), stY + S(28) };
            sub.roundValueRect = RECT{ stX + S(132), stY + S(8), stX + S(198), stY + S(28) };
            sub.roundIncRect   = RECT{ stX + S(202), stY + S(8), stX + S(222), stY + S(28) };
            colorStartOffset = S(238);
        }
    } else if (kind == SubToolbarKind::Text) {
        sub.fontDecRect       = RECT{ stX + S(12), stY + S(8), stX + S(32), stY + S(28) };
        sub.fontSizeLabelRect = RECT{ stX + S(36), stY + S(8), stX + S(66), stY + S(28) };
        sub.fontIncRect       = RECT{ stX + S(70), stY + S(8), stX + S(90), stY + S(28) };
        sub.fontFamilyRect    = RECT{ stX + S(98), stY + S(8), stX + S(226), stY + S(28) };
        colorStartOffset = S(242);
    }

    sub.hasColors = true;
    int swSize = S(17);
    int swStep = S(22);
    int swY = stY + (stH - swSize) / 2;
    for (int i = 0; i < 12; ++i) {
        int cx = stX + colorStartOffset + i * swStep;
        sub.colorSwatches[i] = RECT{ cx, swY, cx + swSize, swY + swSize };
    }
    return sub;
}

int SliderValueFromX(int x, const RECT& trackRect, int minVal, int maxVal) {
    int trackW = trackRect.right - trackRect.left;
    if (trackW <= 0) return minVal;
    double t = static_cast<double>(x - trackRect.left) / static_cast<double>(trackW);
    t = std::max(0.0, std::min(1.0, t));
    int v = minVal + static_cast<int>(std::lround(t * (maxVal - minVal)));
    return std::max(minVal, std::min(maxVal, v));
}

} // namespace snap
