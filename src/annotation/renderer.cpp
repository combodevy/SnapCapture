#include "annotation/renderer.h"
#include "core/dpi.h"
#include "core/font_cache.h"

#include <algorithm>
#include <cmath>
#include <vector>

namespace snap {

using namespace Gdiplus;

void DrawRoundedRectangle(Graphics& g, Pen* pen, REAL x, REAL y, REAL width, REAL height, REAL radius) {
    if (width <= 0.0f || height <= 0.0f) return;
    if (radius <= 0.0f) {
        g.DrawRectangle(pen, x, y, width, height);
        return;
    }
    REAL maxR = std::min(width, height) * 0.5f;
    if (radius > maxR) radius = maxR;
    REAL d = radius * 2.0f;

    GraphicsPath path;
    path.AddArc(x, y, d, d, 180.0f, 90.0f);
    path.AddArc(x + width - d, y, d, d, 270.0f, 90.0f);
    path.AddArc(x + width - d, y + height - d, d, d, 0.0f, 90.0f);
    path.AddArc(x, y + height - d, d, d, 90.0f, 90.0f);
    path.CloseFigure();
    g.DrawPath(pen, &path);
}

void FillRoundedRectangle(Graphics& g, Brush* brush, REAL x, REAL y, REAL width, REAL height, REAL radius) {
    if (width <= 0.0f || height <= 0.0f) return;
    if (radius <= 0.0f) {
        g.FillRectangle(brush, x, y, width, height);
        return;
    }
    REAL maxR = std::min(width, height) * 0.5f;
    if (radius > maxR) radius = maxR;
    REAL d = radius * 2.0f;

    GraphicsPath path;
    path.AddArc(x, y, d, d, 180.0f, 90.0f);
    path.AddArc(x + width - d, y, d, d, 270.0f, 90.0f);
    path.AddArc(x + width - d, y + height - d, d, d, 0.0f, 90.0f);
    path.AddArc(x, y + height - d, d, d, 90.0f, 90.0f);
    path.CloseFigure();
    g.FillPath(brush, &path);
}

void EnsureTextShapeMeasured(Graphics& g, DrawingShape& shp) {
    if (shp.type != ShapeType::Text || shp.text.empty() || shp.origW != 0.0f) return;

    Font* pFont = FontCache::Instance().Get(shp.fontFamily.c_str(),
                                            static_cast<REAL>(shp.fontSize),
                                            static_cast<FontStyle>(shp.fontStyle));
    RectF bounds;
    g.MeasureString(shp.text.c_str(), -1, pFont, PointF(0.0f, 0.0f), &bounds);
    shp.origW = std::max(bounds.Width, 4.0f);
    shp.origH = std::max(bounds.Height, 4.0f);
    shp.origX = bounds.X;
    shp.origY = bounds.Y;

    if (shp.end.x == shp.start.x && shp.end.y == shp.start.y) {
        // Edit-mode anchor places the transform center at (start.x + origW/2, start.y + origH/2),
        // so preserving that center keeps scaled/rotated text rock-steady on commit.
        float cx = shp.start.x + shp.origW * 0.5f;
        float cy = shp.start.y + shp.origH * 0.5f;
        shp.start.x = static_cast<LONG>(std::lround(cx - (shp.origW * shp.scale) * 0.5f));
        shp.start.y = static_cast<LONG>(std::lround(cy - (shp.origH * shp.scale) * 0.5f));
        shp.end.x   = static_cast<LONG>(std::lround(cx + (shp.origW * shp.scale) * 0.5f));
        shp.end.y   = static_cast<LONG>(std::lround(cy + (shp.origH * shp.scale) * 0.5f));
    } else {
        float cx = (shp.start.x + shp.end.x) * 0.5f;
        float cy = (shp.start.y + shp.end.y) * 0.5f;
        shp.start.x = static_cast<LONG>(std::lround(cx - (shp.origW * shp.scale) * 0.5f));
        shp.start.y = static_cast<LONG>(std::lround(cy - (shp.origH * shp.scale) * 0.5f));
        shp.end.x = static_cast<LONG>(std::lround(cx + (shp.origW * shp.scale) * 0.5f));
        shp.end.y = static_cast<LONG>(std::lround(cy + (shp.origH * shp.scale) * 0.5f));
    }
}

namespace {

void DrawVectorArrow(Graphics& g, Color color, REAL thickness, REAL x1, REAL y1, REAL x2, REAL y2) {
    REAL dx = x2 - x1;
    REAL dy = y2 - y1;
    REAL len = std::hypot(dx, dy);
    if (len < 1.0f) return;

    REAL ux = dx / len;
    REAL uy = dy / len;
    REAL px = -uy;
    REAL py = ux;

    // Clean, well-proportioned filled arrowhead scaled gently with thickness
    REAL headLen = std::min(len * 0.65f, std::max(12.0f, thickness * 3.8f + 6.0f));
    REAL headHalfW = headLen * 0.42f;
    REAL neckDist = headLen * 0.78f;

    REAL baseX = x2 - ux * neckDist;
    REAL baseY = y2 - uy * neckDist;

    Pen shaftPen(color, thickness);
    shaftPen.SetStartCap(LineCapRound);
    shaftPen.SetEndCap(LineCapFlat);
    g.DrawLine(&shaftPen, x1, y1, baseX, baseY);

    PointF head[4] = {
        PointF(x2, y2),
        PointF(x2 - ux * headLen + px * headHalfW, y2 - uy * headLen + py * headHalfW),
        PointF(baseX, baseY),
        PointF(x2 - ux * headLen - px * headHalfW, y2 - uy * headLen - py * headHalfW)
    };
    SolidBrush headBrush(color);
    g.FillPolygon(&headBrush, head, 4);
}

void DrawMosaicShapeImpl(Graphics& g, const DrawingShape& shp, int ox, int oy,
                         MosaicEngine* mosaic, const RECT* regionHint) {
    if (!mosaic) return;

    RECT needed = regionHint ? *regionHint : GetShapeBounds(shp);
    POINT origin{ 0, 0 };
    TextureBrush* brush = mosaic->GetBrush(needed, shp.mosaicBlock, shp.mosaicStyle, origin);
    if (!brush) return;

    brush->ResetTransform();
    brush->TranslateTransform(static_cast<REAL>(origin.x + ox), static_cast<REAL>(origin.y + oy));

    if (shp.type == ShapeType::MosaicBrush) {
        if (shp.points.size() == 1) {
            REAL r = static_cast<REAL>(shp.thickness) * 0.5f;
            g.FillEllipse(brush, static_cast<REAL>(shp.points[0].x + ox) - r,
                          static_cast<REAL>(shp.points[0].y + oy) - r, r * 2.0f, r * 2.0f);
        } else if (shp.points.size() >= 2) {
            std::vector<PointF> pts(shp.points.size());
            for (size_t k = 0; k < shp.points.size(); ++k) {
                pts[k] = PointF(static_cast<REAL>(shp.points[k].x + ox),
                                static_cast<REAL>(shp.points[k].y + oy));
            }
            Pen texPen(brush, static_cast<REAL>(shp.thickness));
            texPen.SetStartCap(LineCapRound);
            texPen.SetEndCap(LineCapRound);
            texPen.SetLineJoin(LineJoinRound);
            g.DrawLines(&texPen, pts.data(), static_cast<INT>(pts.size()));
        }
    } else {
        int rx = std::min(shp.start.x, shp.end.x);
        int ry = std::min(shp.start.y, shp.end.y);
        int rw = std::abs(shp.end.x - shp.start.x);
        int rh = std::abs(shp.end.y - shp.start.y);
        if (rw > 0 && rh > 0) {
            g.FillRectangle(brush, Rect(rx + ox, ry + oy, rw, rh));
        }
    }

    brush->ResetTransform();
}

} // namespace

void DrawShape(Graphics& g, DrawingShape& shp, int ox, int oy,
               MosaicEngine* mosaic, const RECT* mosaicRegionHint) {
    Color col(shp.color);

    switch (shp.type) {
        case ShapeType::Arrow: {
            DrawVectorArrow(g, col, static_cast<REAL>(shp.thickness),
                            static_cast<REAL>(shp.start.x + ox), static_cast<REAL>(shp.start.y + oy),
                            static_cast<REAL>(shp.end.x + ox), static_cast<REAL>(shp.end.y + oy));
            break;
        }
        case ShapeType::Rectangle: {
            int rx = std::min(shp.start.x, shp.end.x) + ox;
            int ry = std::min(shp.start.y, shp.end.y) + oy;
            int rw = std::abs(shp.end.x - shp.start.x);
            int rh = std::abs(shp.end.y - shp.start.y);
            Pen pen(col, static_cast<REAL>(shp.thickness));
            DrawRoundedRectangle(g, &pen, static_cast<REAL>(rx), static_cast<REAL>(ry),
                                 static_cast<REAL>(rw), static_cast<REAL>(rh),
                                 static_cast<REAL>(shp.roundRadius));
            break;
        }
        case ShapeType::Circle: {
            int rx = std::min(shp.start.x, shp.end.x) + ox;
            int ry = std::min(shp.start.y, shp.end.y) + oy;
            int rw = std::abs(shp.end.x - shp.start.x);
            int rh = std::abs(shp.end.y - shp.start.y);
            Pen pen(col, static_cast<REAL>(shp.thickness));
            g.DrawEllipse(&pen, static_cast<REAL>(rx), static_cast<REAL>(ry),
                          static_cast<REAL>(rw), static_cast<REAL>(rh));
            break;
        }
        case ShapeType::Pencil: {
            if (shp.points.size() == 1) {
                SolidBrush dotBrush(col);
                REAL r = static_cast<REAL>(shp.thickness) * 0.5f;
                g.FillEllipse(&dotBrush, static_cast<REAL>(shp.points[0].x + ox) - r,
                              static_cast<REAL>(shp.points[0].y + oy) - r, r * 2.0f, r * 2.0f);
            } else if (shp.points.size() >= 2) {
                Pen pen(col, static_cast<REAL>(shp.thickness));
                pen.SetStartCap(LineCapRound);
                pen.SetEndCap(LineCapRound);
                pen.SetLineJoin(LineJoinRound);
                std::vector<PointF> pts(shp.points.size());
                for (size_t k = 0; k < shp.points.size(); ++k) {
                    pts[k] = PointF(static_cast<REAL>(shp.points[k].x + ox),
                                    static_cast<REAL>(shp.points[k].y + oy));
                }
                g.DrawLines(&pen, pts.data(), static_cast<INT>(pts.size()));
            }
            break;
        }
        case ShapeType::Highlighter: {
            // Translucent marker stroke drawn in a single path to avoid alpha darkening at joints
            Color hiCol(105, col.GetR(), col.GetG(), col.GetB());
            if (shp.points.size() == 1) {
                SolidBrush dotBrush(hiCol);
                REAL r = static_cast<REAL>(shp.thickness) * 0.5f;
                g.FillEllipse(&dotBrush, static_cast<REAL>(shp.points[0].x + ox) - r,
                              static_cast<REAL>(shp.points[0].y + oy) - r, r * 2.0f, r * 2.0f);
            } else if (shp.points.size() >= 2) {
                Pen pen(hiCol, static_cast<REAL>(shp.thickness));
                pen.SetStartCap(LineCapRound);
                pen.SetEndCap(LineCapRound);
                pen.SetLineJoin(LineJoinRound);
                std::vector<PointF> pts(shp.points.size());
                for (size_t k = 0; k < shp.points.size(); ++k) {
                    pts[k] = PointF(static_cast<REAL>(shp.points[k].x + ox),
                                    static_cast<REAL>(shp.points[k].y + oy));
                }
                g.DrawLines(&pen, pts.data(), static_cast<INT>(pts.size()));
            }
            break;
        }
        case ShapeType::MosaicBrush:
        case ShapeType::MosaicRect: {
            DrawMosaicShapeImpl(g, shp, ox, oy, mosaic, mosaicRegionHint);
            break;
        }
        case ShapeType::Step: {
            REAL diameter = static_cast<REAL>(std::max(18, shp.thickness));
            REAL r = diameter * 0.5f;
            REAL cx = static_cast<REAL>(shp.start.x + ox);
            REAL cy = static_cast<REAL>(shp.start.y + oy);

            // Soft drop shadow
            SolidBrush shadowBrush(Color(75, 0, 0, 0));
            g.FillEllipse(&shadowBrush, cx - r + 1.0f, cy - r + 2.0f, diameter, diameter);

            // Colored badge circle + crisp white border
            SolidBrush fillBrush(col);
            g.FillEllipse(&fillBrush, cx - r, cy - r, diameter, diameter);
            Pen rimPen(Color(245, 255, 255, 255), std::max(1.5f, diameter * 0.07f));
            g.DrawEllipse(&rimPen, cx - r, cy - r, diameter, diameter);

            // Contrast-aware number text (dark text on bright yellow/white, white text otherwise)
            int luma = (static_cast<int>(col.GetR()) * 299 +
                        static_cast<int>(col.GetG()) * 587 +
                        static_cast<int>(col.GetB()) * 114) / 1000;
            SolidBrush numBrush(luma > 195 ? Color(255, 25, 25, 28) : Color(255, 255, 255, 255));

            std::wstring numStr = std::to_wstring(shp.stepNumber);
            REAL fontPx = diameter * (numStr.size() >= 2 ? 0.48f : 0.56f);
            Font* pFont = FontCache::Instance().Get(L"Segoe UI", fontPx, FontStyleBold, UnitPixel);
            StringFormat sf;
            sf.SetAlignment(StringAlignmentCenter);
            sf.SetLineAlignment(StringAlignmentCenter);

            GraphicsState st = g.Save();
            g.SetTextRenderingHint(TextRenderingHintAntiAlias);
            g.DrawString(numStr.c_str(), -1, pFont,
                         RectF(cx - r, cy - r + 0.5f, diameter, diameter), &sf, &numBrush);
            g.Restore(st);
            break;
        }
        case ShapeType::Text: {
            if (shp.text.empty()) break;
            EnsureTextShapeMeasured(g, shp);
            Font* pFont = FontCache::Instance().Get(shp.fontFamily.c_str(),
                                                    static_cast<REAL>(shp.fontSize),
                                                    static_cast<FontStyle>(shp.fontStyle));
            SolidBrush txtBrush(col);
            float cx = (shp.start.x + shp.end.x) * 0.5f + static_cast<float>(ox);
            float cy = (shp.start.y + shp.end.y) * 0.5f + static_cast<float>(oy);

            GraphicsState st = g.Save();
            g.SetTextRenderingHint(TextRenderingHintAntiAlias);
            g.TranslateTransform(cx, cy);
            g.RotateTransform(shp.angle);
            g.ScaleTransform(shp.scale, shp.scale);
            g.DrawString(shp.text.c_str(), -1, pFont,
                         PointF(-shp.origW * 0.5f - shp.origX, -shp.origH * 0.5f - shp.origY),
                         &txtBrush);
            g.Restore(st);
            break;
        }
    }
}

void DrawShapeSelectionOverlay(Graphics& g, const DrawingShape& shp, UINT dpi) {
    float dpiFactor = static_cast<float>(dpi) / 96.0f;

    if (shp.type == ShapeType::Text && !shp.text.empty() && shp.origW > 0.0f) {
        float cx = (shp.start.x + shp.end.x) * 0.5f;
        float cy = (shp.start.y + shp.end.y) * 0.5f;
        float scaleSafe = std::max(0.05f, shp.scale);

        GraphicsState state = g.Save();
        g.TranslateTransform(cx, cy);
        g.RotateTransform(shp.angle);
        g.ScaleTransform(scaleSafe, scaleSafe);

        // 1. Dashed box
        Pen selectBorderPen(Color(255, 0, 174, 255), (1.2f * dpiFactor) / scaleSafe);
        selectBorderPen.SetDashStyle(DashStyleDash);
        g.DrawRectangle(&selectBorderPen, -shp.origW * 0.5f - 4.0f, -shp.origH * 0.5f - 2.0f,
                        shp.origW + 8.0f, shp.origH + 4.0f);

        // 2. 3 resize handles (TL, TR, BL)
        float handleSize = (7.0f * dpiFactor) / scaleSafe;
        float hs = handleSize * 0.5f;
        SolidBrush handleBrush(Color(255, 0, 174, 255));
        Pen whitePen(Color(255, 255, 255, 255), (1.0f * dpiFactor) / scaleSafe);

        PointF corners[3] = {
            PointF(-shp.origW * 0.5f - 4.0f, -shp.origH * 0.5f - 2.0f),
            PointF( shp.origW * 0.5f + 4.0f, -shp.origH * 0.5f - 2.0f),
            PointF(-shp.origW * 0.5f - 4.0f,  shp.origH * 0.5f + 2.0f)
        };
        for (int i = 0; i < 3; ++i) {
            g.FillRectangle(&handleBrush, corners[i].X - hs, corners[i].Y - hs, handleSize, handleSize);
            g.DrawRectangle(&whitePen, corners[i].X - hs, corners[i].Y - hs, handleSize, handleSize);
        }

        // 3. BR rotate handle circle
        float circleR = (14.0f * dpiFactor) / scaleSafe;
        float rx = shp.origW * 0.5f + (18.0f * dpiFactor) / scaleSafe;
        float ry = shp.origH * 0.5f + (14.0f * dpiFactor) / scaleSafe;

        Pen connPen(Color(200, 0, 174, 255), (1.5f * dpiFactor) / scaleSafe);
        g.DrawLine(&connPen, shp.origW * 0.5f + 4.0f, shp.origH * 0.5f + 2.0f, rx, ry);

        SolidBrush circleBrush(Color(255, 0, 174, 255));
        g.FillEllipse(&circleBrush, rx - circleR, ry - circleR, circleR * 2.0f, circleR * 2.0f);
        Pen circleOutline(Color(255, 255, 255, 255), (1.6f * dpiFactor) / scaleSafe);
        g.DrawEllipse(&circleOutline, rx - circleR, ry - circleR, circleR * 2.0f, circleR * 2.0f);

        float iconR = circleR * 0.5f;
        Pen iconPen(Color(255, 255, 255, 255), (1.5f * dpiFactor) / scaleSafe);
        g.DrawArc(&iconPen, rx - iconR, ry - iconR, iconR * 2.0f, iconR * 2.0f, -60.0f, 240.0f);
        float radTip = -60.0f * 3.14159265f / 180.0f;
        float tipX = rx + iconR * std::cos(radTip);
        float tipY = ry + iconR * std::sin(radTip);
        float as = (3.0f * dpiFactor) / scaleSafe;
        g.DrawLine(&iconPen, tipX, tipY, tipX + as, tipY + as * 1.4f);
        g.DrawLine(&iconPen, tipX, tipY, tipX - as * 1.2f, tipY + as * 0.5f);

        g.Restore(state);
        return;
    }

    // Specialized endpoint handles for Arrow
    if (shp.type == ShapeType::Arrow) {
        REAL r = 5.0f * dpiFactor;
        Pen linePen(Color(150, 0, 174, 255), 1.2f * dpiFactor);
        linePen.SetDashStyle(DashStyleDash);
        g.DrawLine(&linePen, static_cast<REAL>(shp.start.x), static_cast<REAL>(shp.start.y),
                   static_cast<REAL>(shp.end.x), static_cast<REAL>(shp.end.y));
        SolidBrush hFill(Color(255, 255, 255, 255));
        Pen hRim(Color(255, 0, 174, 255), 2.0f * dpiFactor);
        POINT ep[2] = { shp.start, shp.end };
        for (int i = 0; i < 2; ++i) {
            g.FillEllipse(&hFill, ep[i].x - r, ep[i].y - r, r * 2.0f, r * 2.0f);
            g.DrawEllipse(&hRim, ep[i].x - r, ep[i].y - r, r * 2.0f, r * 2.0f);
        }
        return;
    }

    // Resizable 4-corner handles for Rectangle / Circle / MosaicRect
    if (shp.type == ShapeType::Rectangle || shp.type == ShapeType::Circle || shp.type == ShapeType::MosaicRect) {
        REAL x1 = static_cast<REAL>(std::min(shp.start.x, shp.end.x));
        REAL y1 = static_cast<REAL>(std::min(shp.start.y, shp.end.y));
        REAL x2 = static_cast<REAL>(std::max(shp.start.x, shp.end.x));
        REAL y2 = static_cast<REAL>(std::max(shp.start.y, shp.end.y));
        Pen borderPen(Color(220, 0, 174, 255), 1.2f * dpiFactor);
        borderPen.SetDashStyle(DashStyleDash);
        g.DrawRectangle(&borderPen, x1, y1, std::max(4.0f, x2 - x1), std::max(4.0f, y2 - y1));

        REAL hs = 7.0f * dpiFactor;
        REAL half = hs * 0.5f;
        SolidBrush fill(Color(255, 255, 255, 255));
        Pen rim(Color(255, 0, 174, 255), 1.6f * dpiFactor);
        PointF pts[4] = { PointF(x1, y1), PointF(x2, y1), PointF(x2, y2), PointF(x1, y2) };
        for (int i = 0; i < 4; ++i) {
            g.FillRectangle(&fill, pts[i].X - half, pts[i].Y - half, hs, hs);
            g.DrawRectangle(&rim, pts[i].X - half, pts[i].Y - half, hs, hs);
        }
        return;
    }

    // Generic selection frame for freehand / step shapes
    RECT b = GetShapeBounds(shp);
    int shrink = 3;
    REAL x = static_cast<REAL>(b.left + shrink);
    REAL y = static_cast<REAL>(b.top + shrink);
    REAL w = static_cast<REAL>(std::max(8L, (b.right - b.left) - shrink * 2));
    REAL h = static_cast<REAL>(std::max(8L, (b.bottom - b.top) - shrink * 2));

    Pen borderPen(Color(235, 0, 174, 255), 1.4f * dpiFactor);
    borderPen.SetDashStyle(DashStyleDash);
    g.DrawRectangle(&borderPen, x, y, w, h);

    REAL ms = 5.0f * dpiFactor;
    REAL mh = ms * 0.5f;
    SolidBrush cornerBrush(Color(255, 0, 174, 255));
    Pen whitePen(Color(255, 255, 255, 255), 1.0f);
    PointF pts[4] = { PointF(x, y), PointF(x + w, y), PointF(x + w, y + h), PointF(x, y + h) };
    for (int i = 0; i < 4; ++i) {
        g.FillRectangle(&cornerBrush, pts[i].X - mh, pts[i].Y - mh, ms, ms);
        g.DrawRectangle(&whitePen, pts[i].X - mh, pts[i].Y - mh, ms, ms);
    }
}

} // namespace snap
