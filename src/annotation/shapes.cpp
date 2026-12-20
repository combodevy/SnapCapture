#include "annotation/shapes.h"
#include "core/dpi.h"

#include <algorithm>
#include <cmath>

namespace snap {

namespace {

constexpr float kPi = 3.14159265358979323846f;

float DistPointToSegment(float px, float py, float x1, float y1, float x2, float y2) {
    float dx = x2 - x1;
    float dy = y2 - y1;
    float lenSq = dx * dx + dy * dy;
    if (lenSq < 1e-4f) {
        return std::hypot(px - x1, py - y1);
    }
    float t = ((px - x1) * dx + (py - y1) * dy) / lenSq;
    t = std::max(0.0f, std::min(1.0f, t));
    float projX = x1 + t * dx;
    float projY = y1 + t * dy;
    return std::hypot(px - projX, py - projY);
}

POINT RotateScaleLocal(float cx, float cy, float lx, float ly, float scale, float angleDeg) {
    float rad = angleDeg * kPi / 180.0f;
    float c = std::cos(rad);
    float s = std::sin(rad);
    float sx = lx * scale;
    float sy = ly * scale;
    POINT res;
    res.x = static_cast<LONG>(std::lround(cx + (sx * c - sy * s)));
    res.y = static_cast<LONG>(std::lround(cy + (sx * s + sy * c)));
    return res;
}

} // namespace

POINT ApplyShiftConstraint(ShapeType type, POINT start, POINT rawEnd) {
    int dx = rawEnd.x - start.x;
    int dy = rawEnd.y - start.y;

    if (type == ShapeType::Rectangle || type == ShapeType::Circle || type == ShapeType::MosaicRect) {
        int side = std::max(std::abs(dx), std::abs(dy));
        return POINT{
            start.x + (dx >= 0 ? side : -side),
            start.y + (dy >= 0 ? side : -side)
        };
    }

    if (type == ShapeType::Arrow || type == ShapeType::Highlighter || type == ShapeType::Pencil) {
        double len = std::hypot(static_cast<double>(dx), static_cast<double>(dy));
        if (len < 1.0) return rawEnd;
        double angle = std::atan2(static_cast<double>(dy), static_cast<double>(dx));
        constexpr double kStep = 3.14159265358979323846 / 4.0; // 45 degrees
        double snapped = std::round(angle / kStep) * kStep;
        return POINT{
            start.x + static_cast<LONG>(std::lround(len * std::cos(snapped))),
            start.y + static_cast<LONG>(std::lround(len * std::sin(snapped)))
        };
    }

    return rawEnd;
}

RECT GetShapeBounds(const DrawingShape& shp) {
    int pad = std::max(6, shp.thickness + 6);
    switch (shp.type) {
        case ShapeType::Rectangle:
        case ShapeType::Circle:
        case ShapeType::MosaicRect: {
            int x1 = std::min(shp.start.x, shp.end.x) - pad;
            int y1 = std::min(shp.start.y, shp.end.y) - pad;
            int x2 = std::max(shp.start.x, shp.end.x) + pad;
            int y2 = std::max(shp.start.y, shp.end.y) + pad;
            return RECT{ x1, y1, x2, y2 };
        }
        case ShapeType::Arrow: {
            int arrowPad = std::max(18, shp.thickness * 4 + 8);
            int x1 = std::min(shp.start.x, shp.end.x) - arrowPad;
            int y1 = std::min(shp.start.y, shp.end.y) - arrowPad;
            int x2 = std::max(shp.start.x, shp.end.x) + arrowPad;
            int y2 = std::max(shp.start.y, shp.end.y) + arrowPad;
            return RECT{ x1, y1, x2, y2 };
        }
        case ShapeType::Pencil:
        case ShapeType::Highlighter:
        case ShapeType::MosaicBrush: {
            if (shp.points.empty()) {
                return RECT{ shp.start.x - pad, shp.start.y - pad, shp.start.x + pad, shp.start.y + pad };
            }
            int x1 = shp.points[0].x, x2 = shp.points[0].x;
            int y1 = shp.points[0].y, y2 = shp.points[0].y;
            for (const auto& p : shp.points) {
                if (p.x < x1) x1 = p.x;
                if (p.x > x2) x2 = p.x;
                if (p.y < y1) y1 = p.y;
                if (p.y > y2) y2 = p.y;
            }
            int half = shp.thickness / 2 + 8;
            return RECT{ x1 - half, y1 - half, x2 + half, y2 + half };
        }
        case ShapeType::Step: {
            int r = std::max(10, shp.thickness / 2) + 6;
            return RECT{ shp.start.x - r, shp.start.y - r, shp.start.x + r, shp.start.y + r };
        }
        case ShapeType::Text: {
            if (shp.origW <= 0.0f || shp.origH <= 0.0f) {
                int x1 = std::min(shp.start.x, shp.end.x) - 20;
                int y1 = std::min(shp.start.y, shp.end.y) - 20;
                int x2 = std::max(shp.start.x, shp.end.x) + 120;
                int y2 = std::max(shp.start.y, shp.end.y) + 60;
                return RECT{ x1, y1, x2, y2 };
            }
            float cx = (shp.start.x + shp.end.x) * 0.5f;
            float cy = (shp.start.y + shp.end.y) * 0.5f;
            float hw = shp.origW * 0.5f + 10.0f;
            float hh = shp.origH * 0.5f + 10.0f;
            POINT pts[4] = {
                RotateScaleLocal(cx, cy, -hw, -hh, shp.scale, shp.angle),
                RotateScaleLocal(cx, cy,  hw, -hh, shp.scale, shp.angle),
                RotateScaleLocal(cx, cy,  hw,  hh, shp.scale, shp.angle),
                RotateScaleLocal(cx, cy, -hw,  hh, shp.scale, shp.angle),
            };
            int x1 = pts[0].x, x2 = pts[0].x, y1 = pts[0].y, y2 = pts[0].y;
            for (int i = 1; i < 4; ++i) {
                x1 = std::min(x1, static_cast<int>(pts[i].x));
                x2 = std::max(x2, static_cast<int>(pts[i].x));
                y1 = std::min(y1, static_cast<int>(pts[i].y));
                y2 = std::max(y2, static_cast<int>(pts[i].y));
            }
            // Extra allowance for rotated handles at high DPI
            return RECT{ x1 - 96, y1 - 96, x2 + 96, y2 + 96 };
        }
    }
    return RECT{ 0, 0, 0, 0 };
}

TextHandlesGeometry ComputeTextHandles(const DrawingShape& shp, UINT dpi) {
    TextHandlesGeometry g;
    g.cx = (shp.start.x + shp.end.x) * 0.5f;
    g.cy = (shp.start.y + shp.end.y) * 0.5f;
    float scaleSafe = std::max(0.05f, shp.scale);
    float dpiFactor = static_cast<float>(dpi) / 96.0f;
    float padX = 4.0f;
    float padY = 2.0f;

    g.corners[0] = RotateScaleLocal(g.cx, g.cy, -shp.origW * 0.5f - padX, -shp.origH * 0.5f - padY, scaleSafe, shp.angle);
    g.corners[1] = RotateScaleLocal(g.cx, g.cy,  shp.origW * 0.5f + padX, -shp.origH * 0.5f - padY, scaleSafe, shp.angle);
    g.corners[2] = RotateScaleLocal(g.cx, g.cy, -shp.origW * 0.5f - padX,  shp.origH * 0.5f + padY, scaleSafe, shp.angle);

    float rotOffsetX = shp.origW * 0.5f + (18.0f * dpiFactor) / scaleSafe;
    float rotOffsetY = shp.origH * 0.5f + (14.0f * dpiFactor) / scaleSafe;
    g.rotateCenter = RotateScaleLocal(g.cx, g.cy, rotOffsetX, rotOffsetY, scaleSafe, shp.angle);
    g.rotateRadius = 14.0f * dpiFactor;
    return g;
}

bool HitTestTextRotateHandle(const DrawingShape& shp, POINT pt, UINT dpi) {
    if (shp.type != ShapeType::Text || shp.origW <= 0.0f) return false;
    auto g = ComputeTextHandles(shp, dpi);
    float dist = std::hypot(static_cast<float>(pt.x - g.rotateCenter.x),
                            static_cast<float>(pt.y - g.rotateCenter.y));
    return dist <= g.rotateRadius + DpiScaleF(10.0f, dpi);
}

int HitTestTextResizeHandle(const DrawingShape& shp, POINT pt, UINT dpi) {
    if (shp.type != ShapeType::Text || shp.origW <= 0.0f) return -1;
    auto g = ComputeTextHandles(shp, dpi);
    float hitR = DpiScaleF(14.0f, dpi);
    for (int k = 0; k < 3; ++k) {
        float dist = std::hypot(static_cast<float>(pt.x - g.corners[k].x),
                                static_cast<float>(pt.y - g.corners[k].y));
        if (dist <= hitR) return k;
    }
    return -1;
}

int HitTestGenericShapeHandle(const DrawingShape& shp, POINT pt, UINT dpi) {
    float hitR = DpiScaleF(10.0f, dpi);
    if (shp.type == ShapeType::Arrow) {
        if (std::hypot(static_cast<float>(pt.x - shp.start.x), static_cast<float>(pt.y - shp.start.y)) <= hitR) return 0;
        if (std::hypot(static_cast<float>(pt.x - shp.end.x),   static_cast<float>(pt.y - shp.end.y))   <= hitR) return 1;
        return -1;
    }
    if (shp.type == ShapeType::Rectangle || shp.type == ShapeType::Circle || shp.type == ShapeType::MosaicRect) {
        LONG x1 = std::min(shp.start.x, shp.end.x);
        LONG y1 = std::min(shp.start.y, shp.end.y);
        LONG x2 = std::max(shp.start.x, shp.end.x);
        LONG y2 = std::max(shp.start.y, shp.end.y);
        POINT corners[4] = { { x1, y1 }, { x2, y1 }, { x2, y2 }, { x1, y2 } };
        for (int k = 0; k < 4; ++k) {
            if (std::hypot(static_cast<float>(pt.x - corners[k].x),
                           static_cast<float>(pt.y - corners[k].y)) <= hitR) {
                return k;
            }
        }
    }
    return -1;
}

LPCWSTR GetRotatedResizeCursor(float angleDeg, int cornerIndex) {
    // Base diagonal direction for corner: 0=TL (-135deg), 1=TR (-45deg), 2=BL (135deg -> same axis as TR)
    float baseAngle = (cornerIndex == 0) ? 45.0f : 135.0f;
    float a = std::fmod(baseAngle + angleDeg, 180.0f);
    if (a < 0.0f) a += 180.0f;
    // Map [0, 180) into 4 sectors of 45 degrees centered on 0 (WE), 45 (NWSE), 90 (NS), 135 (NESW)
    if (a < 22.5f || a >= 157.5f) return IDC_SIZEWE;
    if (a < 67.5f)                return IDC_SIZENWSE;
    if (a < 112.5f)               return IDC_SIZENS;
    return IDC_SIZENESW;
}

bool HitTestShape(const DrawingShape& shp, POINT pt) {
    float px = static_cast<float>(pt.x);
    float py = static_cast<float>(pt.y);

    switch (shp.type) {
        case ShapeType::Rectangle: {
            float x1 = static_cast<float>(std::min(shp.start.x, shp.end.x));
            float y1 = static_cast<float>(std::min(shp.start.y, shp.end.y));
            float x2 = static_cast<float>(std::max(shp.start.x, shp.end.x));
            float y2 = static_cast<float>(std::max(shp.start.y, shp.end.y));
            float tol = std::max(8.0f, shp.thickness * 0.5f + 5.0f);
            if (px < x1 - tol || px > x2 + tol || py < y1 - tol || py > y2 + tol) return false;
            if ((x2 - x1) < tol * 2.5f || (y2 - y1) < tol * 2.5f) return true;
            bool insideInner = (px > x1 + tol && px < x2 - tol && py > y1 + tol && py < y2 - tol);
            return !insideInner;
        }
        case ShapeType::Circle: {
            float x1 = static_cast<float>(std::min(shp.start.x, shp.end.x));
            float y1 = static_cast<float>(std::min(shp.start.y, shp.end.y));
            float x2 = static_cast<float>(std::max(shp.start.x, shp.end.x));
            float y2 = static_cast<float>(std::max(shp.start.y, shp.end.y));
            float rx = (x2 - x1) * 0.5f;
            float ry = (y2 - y1) * 0.5f;
            if (rx < 1.0f || ry < 1.0f) return false;
            float cx = (x1 + x2) * 0.5f;
            float cy = (y1 + y2) * 0.5f;
            float tol = std::max(8.0f, shp.thickness * 0.5f + 5.0f);
            float dx = px - cx;
            float dy = py - cy;
            float ox = rx + tol;
            float oy = ry + tol;
            float outer = (dx * dx) / (ox * ox) + (dy * dy) / (oy * oy);
            if (outer > 1.0f) return false;
            float ix = rx - tol;
            float iy = ry - tol;
            if (ix <= 1.0f || iy <= 1.0f) return true;
            float inner = (dx * dx) / (ix * ix) + (dy * dy) / (iy * iy);
            return inner >= 1.0f;
        }
        case ShapeType::Arrow: {
            float tol = std::max(10.0f, shp.thickness * 0.5f + 6.0f);
            return DistPointToSegment(px, py,
                                      static_cast<float>(shp.start.x), static_cast<float>(shp.start.y),
                                      static_cast<float>(shp.end.x), static_cast<float>(shp.end.y)) <= tol;
        }
        case ShapeType::Pencil:
        case ShapeType::Highlighter:
        case ShapeType::MosaicBrush: {
            if (shp.points.empty()) return false;
            float tol = std::max(8.0f, shp.thickness * 0.5f + 4.0f);
            if (shp.points.size() == 1) {
                return std::hypot(px - shp.points[0].x, py - shp.points[0].y) <= tol;
            }
            for (size_t i = 1; i < shp.points.size(); ++i) {
                if (DistPointToSegment(px, py,
                                       static_cast<float>(shp.points[i - 1].x), static_cast<float>(shp.points[i - 1].y),
                                       static_cast<float>(shp.points[i].x), static_cast<float>(shp.points[i].y)) <= tol) {
                    return true;
                }
            }
            return false;
        }
        case ShapeType::MosaicRect: {
            int x1 = std::min(shp.start.x, shp.end.x) - 4;
            int y1 = std::min(shp.start.y, shp.end.y) - 4;
            int x2 = std::max(shp.start.x, shp.end.x) + 4;
            int y2 = std::max(shp.start.y, shp.end.y) + 4;
            return pt.x >= x1 && pt.x <= x2 && pt.y >= y1 && pt.y <= y2;
        }
        case ShapeType::Step: {
            float r = std::max(12.0f, shp.thickness * 0.5f) + 4.0f;
            return std::hypot(px - shp.start.x, py - shp.start.y) <= r;
        }
        case ShapeType::Text: {
            if (shp.text.empty() || shp.origW <= 0.0f || shp.origH <= 0.0f) return false;
            float cx = (shp.start.x + shp.end.x) * 0.5f;
            float cy = (shp.start.y + shp.end.y) * 0.5f;
            float dx = px - cx;
            float dy = py - cy;
            float rad = -shp.angle * kPi / 180.0f;
            float scaleSafe = std::max(0.05f, shp.scale);
            float localX = (dx * std::cos(rad) - dy * std::sin(rad)) / scaleSafe;
            float localY = (dx * std::sin(rad) + dy * std::cos(rad)) / scaleSafe;
            return localX >= -shp.origW * 0.5f - 6.0f && localX <= shp.origW * 0.5f + 6.0f &&
                   localY >= -shp.origH * 0.5f - 4.0f && localY <= shp.origH * 0.5f + 4.0f;
        }
    }
    return false;
}

void TranslateShape(DrawingShape& shp, int dx, int dy) {
    shp.start.x += dx;
    shp.start.y += dy;
    shp.end.x += dx;
    shp.end.y += dy;
    for (auto& p : shp.points) {
        p.x += dx;
        p.y += dy;
    }
}

int NextStepNumber(const std::vector<DrawingShape>& shapes) {
    int maxNum = 0;
    for (const auto& s : shapes) {
        if (s.type == ShapeType::Step && s.stepNumber > maxNum) {
            maxNum = s.stepNumber;
        }
    }
    return maxNum + 1;
}

void ShapeHistory::Clear() {
    undoStack_.clear();
    redoStack_.clear();
}

void ShapeHistory::RecordBeforeChange(const std::vector<DrawingShape>& current) {
    undoStack_.push_back(current);
    if (undoStack_.size() > kMaxDepth) {
        undoStack_.erase(undoStack_.begin());
    }
    redoStack_.clear();
}

bool ShapeHistory::Undo(std::vector<DrawingShape>& current) {
    if (undoStack_.empty()) return false;
    redoStack_.push_back(current);
    current = std::move(undoStack_.back());
    undoStack_.pop_back();
    return true;
}

bool ShapeHistory::Redo(std::vector<DrawingShape>& current) {
    if (redoStack_.empty()) return false;
    undoStack_.push_back(current);
    current = std::move(redoStack_.back());
    redoStack_.pop_back();
    return true;
}

} // namespace snap
