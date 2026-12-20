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
#include <gdiplus.h>

#include "annotation/mosaic.h"
#include "annotation/shapes.h"

namespace snap {

void DrawRoundedRectangle(Gdiplus::Graphics& g, Gdiplus::Pen* pen,
                          Gdiplus::REAL x, Gdiplus::REAL y,
                          Gdiplus::REAL width, Gdiplus::REAL height,
                          Gdiplus::REAL radius);

void FillRoundedRectangle(Gdiplus::Graphics& g, Gdiplus::Brush* brush,
                          Gdiplus::REAL x, Gdiplus::REAL y,
                          Gdiplus::REAL width, Gdiplus::REAL height,
                          Gdiplus::REAL radius);

// Measure and anchor text bounds consistently across preview, hit-testing, and export.
void EnsureTextShapeMeasured(Gdiplus::Graphics& g, DrawingShape& shp);

// Single source of truth for rendering ANY shape (used by both overlay preview and crop export).
// (ox, oy) is translation from overlay coords to target Graphics coords (0,0 on overlay, -x1,-y1 on export).
void DrawShape(Gdiplus::Graphics& g, DrawingShape& shp, int ox, int oy,
               MosaicEngine* mosaic, const RECT* mosaicRegionHint = nullptr);

// Draw selection highlight & handles for the currently selected shape on the overlay.
void DrawShapeSelectionOverlay(Gdiplus::Graphics& g, const DrawingShape& shp, UINT dpi);

} // namespace snap
