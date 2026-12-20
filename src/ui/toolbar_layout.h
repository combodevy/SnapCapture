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

#include <cstdint>
#include <string>
#include <vector>

#include "annotation/shapes.h"

namespace snap {

enum class ToolAction {
    None = 0,
    Rect,
    Circle,
    Arrow,
    Pencil,
    Highlighter,
    Mosaic,
    Step,
    Text,
    LongCapture,
    Pin,
    Undo,
    Redo,
    Save,
    Cancel,
    Confirm
};

struct ToolbarButtonItem {
    ToolAction action = ToolAction::None;
    RECT rect{ 0, 0, 0, 0 };
    uint32_t defaultColor = 0xFFD2D2D8u;
    const wchar_t* tooltip = L"";
    bool enabled = true;
};

struct ToolbarLayout {
    RECT barBox{ 0, 0, 0, 0 };
    std::vector<ToolbarButtonItem> buttons;
    std::vector<int> separatorXs;
    UINT dpi = 96;
};

enum class SubToolbarKind {
    None = 0,
    BasicStroke,   // Circle / Arrow / Pencil / Highlighter
    Rectangle,     // Stroke + round radius
    StepBadge,     // 3 badge sizes + colors
    Mosaic,        // Mode/Style chips + Brush/Quality sliders
    Text           // Font size +/- + Font picker + colors
};

struct SubToolbarLayout {
    SubToolbarKind kind = SubToolbarKind::None;
    RECT box{ 0, 0, 0, 0 };

    // Thickness or step size buttons (3 presets)
    RECT sizeButtons[3]{};

    // Rectangle round-radius controls
    RECT roundDecRect{ 0, 0, 0, 0 };
    RECT roundValueRect{ 0, 0, 0, 0 };
    RECT roundIncRect{ 0, 0, 0, 0 };

    // Text font controls
    RECT fontDecRect{ 0, 0, 0, 0 };
    RECT fontSizeLabelRect{ 0, 0, 0, 0 };
    RECT fontIncRect{ 0, 0, 0, 0 };
    RECT fontFamilyRect{ 0, 0, 0, 0 };

    // Mosaic controls
    RECT chipBrush{ 0, 0, 0, 0 };
    RECT chipRect{ 0, 0, 0, 0 };
    RECT chipPixel{ 0, 0, 0, 0 };
    RECT chipBlur{ 0, 0, 0, 0 };

    RECT brushSliderLabel{ 0, 0, 0, 0 };
    RECT brushSliderTrack{ 0, 0, 0, 0 };
    RECT brushSliderHit{ 0, 0, 0, 0 };
    RECT brushSliderStrip{ 0, 0, 0, 0 };

    RECT qualitySliderLabel{ 0, 0, 0, 0 };
    RECT qualitySliderTrack{ 0, 0, 0, 0 };
    RECT qualitySliderHit{ 0, 0, 0, 0 };
    RECT qualitySliderStrip{ 0, 0, 0, 0 };

    // Color swatches (7 presets + 4 custom slots + 1 palette "+")
    bool hasColors = false;
    RECT colorSwatches[12]{};
};

// 7 standard preset colors (ARGB)
const uint32_t* GetPresetColors();

// Single source of truth for main toolbar layout (monitor-aware and DPI-aware)
ToolbarLayout ComputeToolbarLayout(const RECT& selOverlay,
                                   const RECT& monitorBoundsOverlay,
                                   UINT dpi,
                                   bool longPreviewActive,
                                   bool hasSubToolbar,
                                   bool canUndo,
                                   bool canRedo);

// Determine which sub-toolbar kind should be displayed
SubToolbarKind ResolveSubToolbarKind(AnnotationMode mode, bool isEditingText, const DrawingShape* selectedShape);

// Single source of truth for sub-toolbar control hitboxes & draw rects
SubToolbarLayout ComputeSubToolbarLayout(const ToolbarLayout& mainLayout,
                                         SubToolbarKind kind,
                                         int mosaicShapeMode);

int SliderValueFromX(int x, const RECT& trackRect, int minVal, int maxVal);

} // namespace snap
