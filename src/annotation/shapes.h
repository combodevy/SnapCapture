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

namespace snap {

enum class AnnotationMode {
    None = 0,
    Rectangle,
    Circle,
    Arrow,
    Pencil,
    Highlighter,
    Mosaic,
    Step,
    Text
};

enum class ShapeType {
    Rectangle = 0,
    Circle,
    Arrow,
    Pencil,
    Highlighter,
    MosaicBrush,
    MosaicRect,
    Step,
    Text
};

struct DrawingShape {
    ShapeType type = ShapeType::Rectangle;
    POINT start{ 0, 0 };
    POINT end{ 0, 0 };
    uint32_t color = 0xFFE74C3Cu; // ARGB
    int thickness = 4;
    int roundRadius = 0;

    // Freehand / mosaic stroke points
    std::vector<POINT> points;

    // Per-shape mosaic parameters so changing sliders does not mutate older strokes
    int mosaicBlock = 12;
    int mosaicStyle = 0; // 0 = pixelate, 1 = blur

    // Step badge number (1, 2, 3...)
    int stepNumber = 1;

    // Text annotation properties
    std::wstring text;
    float angle = 0.0f;
    float scale = 1.0f;
    float origW = 0.0f;
    float origH = 0.0f;
    float origX = 0.0f;
    float origY = 0.0f;
    int fontSize = 24;
    std::wstring fontFamily = L"Microsoft YaHei";
    int fontStyle = 0; // Gdiplus::FontStyle bitmask
};

struct TextHandlesGeometry {
    POINT corners[3]{}; // 0: TL, 1: TR, 2: BL
    POINT rotateCenter{};
    float rotateRadius = 16.0f;
    float cx = 0.0f;
    float cy = 0.0f;
};

// Apply Shift constraint (square / circle / 45-degree snapped arrow / horizontal or vertical highlighter)
POINT ApplyShiftConstraint(ShapeType type, POINT start, POINT rawEnd);

// Bounding box in overlay coordinates (includes stroke thickness, caps, transforms, and margin)
RECT GetShapeBounds(const DrawingShape& shp);

// Compute screen-space handles for a measured text shape
TextHandlesGeometry ComputeTextHandles(const DrawingShape& shp, UINT dpi);

// Hit test any annotation shape in overlay coordinates
bool HitTestShape(const DrawingShape& shp, POINT pt);

// Hit test a text shape's rotate handle or resize corner (-1=none, 0=TL, 1=TR, 2=BL)
bool HitTestTextRotateHandle(const DrawingShape& shp, POINT pt, UINT dpi);
int HitTestTextResizeHandle(const DrawingShape& shp, POINT pt, UINT dpi);

// Hit test non-text shape edit handles:
// - Arrow: 0 = start point, 1 = end point
// - Rectangle / Circle / MosaicRect: 0 = TL, 1 = TR, 2 = BR, 3 = BL
// Returns -1 if none hit.
int HitTestGenericShapeHandle(const DrawingShape& shp, POINT pt, UINT dpi);

// Compute rotation-aware resize cursor ID (IDC_SIZENS / IDC_SIZEWE / IDC_SIZENWSE / IDC_SIZENESW)
LPCWSTR GetRotatedResizeCursor(float angleDeg, int cornerIndex);

// Translate any shape by (dx, dy)
void TranslateShape(DrawingShape& shp, int dx, int dy);

// Return next available step badge number (max existing + 1, or 1 if none)
int NextStepNumber(const std::vector<DrawingShape>& shapes);

// Snapshot-based full Undo/Redo history supporting add, delete, move, resize, rotate, and property edits.
class ShapeHistory {
public:
    static constexpr size_t kMaxDepth = 100;

    void Clear();
    void RecordBeforeChange(const std::vector<DrawingShape>& current);
    bool CanUndo() const { return !undoStack_.empty(); }
    bool CanRedo() const { return !redoStack_.empty(); }
    bool Undo(std::vector<DrawingShape>& current);
    bool Redo(std::vector<DrawingShape>& current);

private:
    std::vector<std::vector<DrawingShape>> undoStack_;
    std::vector<std::vector<DrawingShape>> redoStack_;
};

} // namespace snap
