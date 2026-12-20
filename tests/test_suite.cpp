#include "app.h"
#include "annotation/mosaic.h"
#include "annotation/shapes.h"
#include "capture/scroll_stitcher.h"
#include "core/config.h"
#include "core/json_lite.h"
#include "core/utf16_text.h"
#include "system/hotkey.h"
#include "ui/toolbar_layout.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <iostream>
#include <string>
#include <vector>

using namespace snap;

namespace snap {
AppGlobals g_app{};
}

namespace {

int g_failed = 0;

#define EXPECT_TRUE(cond)                                                              \
    do {                                                                               \
        if (!(cond)) {                                                                 \
            std::cerr << "[FAIL] " << __FILE__ << ":" << __LINE__                      \
                      << " condition failed: " << #cond << "\n";                       \
            ++g_failed;                                                                \
        }                                                                              \
    } while (0)

#define EXPECT_EQ(a, b)                                                                \
    do {                                                                               \
        auto _va = (a);                                                                \
        auto _vb = (b);                                                                \
        if (!(_va == _vb)) {                                                           \
            std::cerr << "[FAIL] " << __FILE__ << ":" << __LINE__                      \
                      << " expected " << #a << " == " << #b << "\n";                   \
            ++g_failed;                                                                \
        }                                                                              \
    } while (0)

void TestJsonAndConfigRoundTrip() {
    AppConfig cfg;
    cfg.hotkey.type = L"mouse";
    cfg.hotkey.keys = { L"ctrl", L"alt" };
    cfg.hotkey.mouse_button = L"x2";
    cfg.hotkey.suppress = true;
    cfg.auto_start = true;
    cfg.save_to_clipboard = false;
    // Path containing backslashes, commas, spaces, quotes, and CJK characters
    cfg.save_directory = L"C:\\Users\\Alice,Bob\\截图目录\\Sub \"1\"\\Out";
    cfg.notification = true;
    cfg.capture_mode = L"window";
    cfg.round_radius = 14;
    cfg.mosaic_block = 20;
    cfg.mosaic_brush = 64;
    cfg.mosaic_style = 1;
    cfg.custom_colors[2] = 0xFF123456u;
    cfg.dialog_colors[15] = 0x00ABCDEFu;

    // 5 consecutive round-trips must preserve backslashes identically (no doubling!)
    AppConfig cur = cfg;
    for (int iter = 0; iter < 5; ++iter) {
        std::wstring serialized = SerializeConfigJson(cur);
        AppConfig parsed;
        EXPECT_TRUE(ParseConfigJson(serialized, parsed));
        EXPECT_TRUE(parsed.save_directory == cfg.save_directory);
        EXPECT_TRUE(parsed.hotkey.type == L"mouse");
        EXPECT_EQ(parsed.hotkey.keys.size(), static_cast<size_t>(2));
        EXPECT_TRUE(parsed.hotkey.mouse_button == L"x2");
        EXPECT_EQ(parsed.round_radius, 14);
        EXPECT_EQ(parsed.mosaic_block, 20);
        EXPECT_EQ(parsed.mosaic_brush, 64);
        EXPECT_EQ(parsed.mosaic_style, 1);
        EXPECT_EQ(parsed.custom_colors[2], 0xFF123456u);
        EXPECT_EQ(parsed.dialog_colors[15], 0x00ABCDEFu);
        cur = parsed;
    }

    // Clamp out-of-range values gracefully
    AppConfig clamped;
    EXPECT_TRUE(ParseConfigJson(L"{\"round_radius\": 999, \"mosaic_block\": 1, \"mosaic_brush\": 999}", clamped));
    EXPECT_EQ(clamped.round_radius, kRoundRadiusMax);
    EXPECT_EQ(clamped.mosaic_block, kMosaicBlockMin);
    EXPECT_EQ(clamped.mosaic_brush, kMosaicBrushMax);

    // Default config path lives in Windows Roaming AppData\SnapCapture (never polluting user folders)
    std::wstring defPath = GetDefaultConfigPath();
    EXPECT_TRUE(defPath.find(L"SnapCapture\\config.json") != std::wstring::npos);
}

void TestHotkeyCompilation() {
    HotkeyConfig kb;
    kb.type = L"keyboard";
    kb.keys = { L"ctrl", L"shift", L"a" };
    kb.suppress = true;
    CompiledHotkey ck = CompileHotkeyConfig(kb);
    EXPECT_TRUE(ck.valid);
    EXPECT_TRUE(!ck.isMouse);
    EXPECT_EQ(ck.triggerVk, static_cast<DWORD>('A'));
    EXPECT_EQ(ck.modMask, static_cast<uint8_t>(kModCtrl | kModShift));
    EXPECT_TRUE(FormatHotkeyConfig(kb) == L"Ctrl + Shift + A");

    HotkeyConfig ms;
    ms.type = L"mouse";
    ms.keys = { L"alt" };
    ms.mouse_button = L"x1";
    CompiledHotkey cm = CompileHotkeyConfig(ms);
    EXPECT_TRUE(cm.valid);
    EXPECT_TRUE(cm.isMouse);
    EXPECT_EQ(cm.mouseButton, 1);
    EXPECT_EQ(cm.modMask, kModAlt);
    EXPECT_TRUE(FormatHotkeyConfig(ms) == L"Alt + Mouse4");

    EXPECT_EQ(KeyNameToVk(VkToKeyName(VK_F9)), static_cast<DWORD>(VK_F9));
    EXPECT_EQ(KeyNameToVk(VkToKeyName(VK_SNAPSHOT)), static_cast<DWORD>(VK_SNAPSHOT));
}

void TestUtf16SurrogateEditing() {
    // "Hi😀!" where 😀 = U+1F600 = D83D DE00
    std::wstring s;
    s.push_back(L'H');
    s.push_back(L'i');
    s.push_back(static_cast<wchar_t>(0xD83D));
    s.push_back(static_cast<wchar_t>(0xDE00));
    s.push_back(L'!');

    int caret = static_cast<int>(s.size()); // 5
    EXPECT_TRUE(MoveCaretLeft(s, caret));
    EXPECT_EQ(caret, 4); // before '!'
    EXPECT_TRUE(MoveCaretLeft(s, caret));
    EXPECT_EQ(caret, 2); // jumped full surrogate pair!
    EXPECT_TRUE(MoveCaretRight(s, caret));
    EXPECT_EQ(caret, 4); // jumped full surrogate pair forward!

    // Backspace deletes full emoji pair cleanly
    EXPECT_TRUE(DeletePrevCodePoint(s, caret));
    EXPECT_EQ(caret, 2);
    EXPECT_TRUE(s == L"Hi!");

    // Re-insert emoji and test forward Delete
    s.insert(2, 1, static_cast<wchar_t>(0xDE00));
    s.insert(2, 1, static_cast<wchar_t>(0xD83D));
    EXPECT_TRUE(DeleteNextCodePoint(s, caret));
    EXPECT_EQ(caret, 2);
    EXPECT_TRUE(s == L"Hi!");
}

void TestShapesGeometryAndHistory() {
    // Shift constraint: rectangle -> square
    POINT sq = ApplyShiftConstraint(ShapeType::Rectangle, POINT{ 100, 100 }, POINT{ 180, 130 });
    EXPECT_EQ(sq.x, 180);
    EXPECT_EQ(sq.y, 180);

    // Shift constraint: arrow near horizontal -> exact horizontal
    POINT arr = ApplyShiftConstraint(ShapeType::Arrow, POINT{ 100, 100 }, POINT{ 200, 108 });
    EXPECT_EQ(arr.y, 100);
    EXPECT_TRUE(arr.x > 195);

    // Hit test rectangle border vs interior hole
    DrawingShape rectShp;
    rectShp.type = ShapeType::Rectangle;
    rectShp.start = POINT{ 10, 10 };
    rectShp.end = POINT{ 210, 210 };
    rectShp.thickness = 4;
    EXPECT_TRUE(HitTestShape(rectShp, POINT{ 10, 100 }));   // left edge
    EXPECT_TRUE(!HitTestShape(rectShp, POINT{ 110, 110 })); // hollow center

    // Hit test circle edge vs center
    DrawingShape circShp;
    circShp.type = ShapeType::Circle;
    circShp.start = POINT{ 0, 0 };
    circShp.end = POINT{ 200, 200 };
    circShp.thickness = 4;
    EXPECT_TRUE(HitTestShape(circShp, POINT{ 200, 100 }));
    EXPECT_TRUE(!HitTestShape(circShp, POINT{ 100, 100 }));

    // Hit test step badge
    DrawingShape stepShp;
    stepShp.type = ShapeType::Step;
    stepShp.start = POINT{ 50, 50 };
    stepShp.thickness = 28;
    stepShp.stepNumber = 1;
    EXPECT_TRUE(HitTestShape(stepShp, POINT{ 55, 55 }));
    EXPECT_TRUE(!HitTestShape(stepShp, POINT{ 90, 90 }));

    // Generic shape handles (Arrow endpoints + Rectangle 4 corners) & rotated text resize cursor
    DrawingShape arrShp;
    arrShp.type = ShapeType::Arrow;
    arrShp.start = POINT{ 20, 30 };
    arrShp.end = POINT{ 150, 90 };
    EXPECT_EQ(HitTestGenericShapeHandle(arrShp, POINT{ 22, 31 }, 96), 0);
    EXPECT_EQ(HitTestGenericShapeHandle(arrShp, POINT{ 148, 89 }, 96), 1);
    EXPECT_EQ(HitTestGenericShapeHandle(arrShp, POINT{ 80, 60 }, 96), -1);

    EXPECT_EQ(HitTestGenericShapeHandle(rectShp, POINT{ 10, 10 }, 96), 0);
    EXPECT_EQ(HitTestGenericShapeHandle(rectShp, POINT{ 210, 10 }, 96), 1);
    EXPECT_EQ(HitTestGenericShapeHandle(rectShp, POINT{ 210, 210 }, 96), 2);
    EXPECT_EQ(HitTestGenericShapeHandle(rectShp, POINT{ 10, 210 }, 96), 3);

    EXPECT_TRUE(GetRotatedResizeCursor(0.0f, 0) == IDC_SIZENWSE);
    EXPECT_TRUE(GetRotatedResizeCursor(0.0f, 1) == IDC_SIZENESW);
    EXPECT_TRUE(GetRotatedResizeCursor(45.0f, 0) == IDC_SIZENS);
    EXPECT_TRUE(GetRotatedResizeCursor(90.0f, 0) == IDC_SIZENESW);
    EXPECT_TRUE(GetRotatedResizeCursor(135.0f, 0) == IDC_SIZEWE);

    // Full Undo/Redo including translate and delete
    std::vector<DrawingShape> shapes;
    ShapeHistory hist;

    hist.RecordBeforeChange(shapes);
    shapes.push_back(rectShp);
    EXPECT_EQ(NextStepNumber(shapes), 1);

    hist.RecordBeforeChange(shapes);
    shapes.push_back(stepShp);
    EXPECT_EQ(NextStepNumber(shapes), 2);

    // Move step badge
    hist.RecordBeforeChange(shapes);
    TranslateShape(shapes[1], 30, 40);
    EXPECT_EQ(shapes[1].start.x, 80);

    // Delete step badge
    hist.RecordBeforeChange(shapes);
    shapes.erase(shapes.begin() + 1);
    EXPECT_EQ(shapes.size(), static_cast<size_t>(1));

    // Undo delete -> step badge restored at moved position!
    EXPECT_TRUE(hist.Undo(shapes));
    EXPECT_EQ(shapes.size(), static_cast<size_t>(2));
    EXPECT_EQ(shapes[1].start.x, 80);

    // Undo move -> restored to (50, 50)
    EXPECT_TRUE(hist.Undo(shapes));
    EXPECT_EQ(shapes[1].start.x, 50);

    // Redo move & delete
    EXPECT_TRUE(hist.Redo(shapes));
    EXPECT_EQ(shapes[1].start.x, 80);
    EXPECT_TRUE(hist.Redo(shapes));
    EXPECT_EQ(shapes.size(), static_cast<size_t>(1));
}

void TestMosaicFilters() {
    // 16x16 image: top-left 8x8 half 0, half 200 -> block average should be 100
    constexpr int W = 16, H = 16;
    std::vector<uint8_t> src(W * H * 4, 0);
    for (int y = 0; y < H; ++y) {
        for (int x = 0; x < W; ++x) {
            uint8_t val = (x < 4 && y < 8) ? 0 : ((x < 8 && y < 8) ? 200 : 60);
            uint8_t* p = &src[(y * W + x) * 4];
            p[0] = val; p[1] = val; p[2] = val; p[3] = 255;
        }
    }
    std::vector<uint8_t> dst(W * H * 4, 0);
    PixelateBgra(src.data(), W * 4, W, H, 8, dst.data(), W * 4);
    for (int y = 0; y < 8; ++y) {
        for (int x = 0; x < 8; ++x) {
            const uint8_t* p = &dst[(y * W + x) * 4];
            EXPECT_EQ(p[0], 100);
            EXPECT_EQ(p[3], 255);
        }
    }

    // BoxBlur3Pass preserves constant solid color identically (no dark border artifact)
    std::vector<uint8_t> flat(32 * 32 * 4, 0);
    for (size_t i = 0; i < 32 * 32; ++i) {
        flat[i * 4 + 0] = 42;
        flat[i * 4 + 1] = 128;
        flat[i * 4 + 2] = 210;
        flat[i * 4 + 3] = 255;
    }
    std::vector<uint8_t> blurred(32 * 32 * 4, 0);
    BoxBlurBgra3Pass(flat.data(), 32 * 4, 32, 32, 6, blurred.data(), 32 * 4);
    for (size_t i = 0; i < 32 * 32; ++i) {
        EXPECT_EQ(blurred[i * 4 + 0], 42);
        EXPECT_EQ(blurred[i * 4 + 1], 128);
        EXPECT_EQ(blurred[i * 4 + 2], 210);
        EXPECT_EQ(blurred[i * 4 + 3], 255);
    }
}

void TestScrollStitcherSynthetic() {
    // Generate a 240 x 1100 synthetic document with unique non-repeating visual rows
    constexpr int W = 240;
    constexpr int DocH = 1100;
    constexpr int ViewH = 300;

    std::vector<uint8_t> doc(static_cast<size_t>(W) * DocH * 4, 255);
    for (int y = 0; y < DocH; ++y) {
        uint32_t rowSeed = static_cast<uint32_t>(y * 2654435761u) ^ 0x9E3779B9u;
        for (int x = 0; x < W; ++x) {
            uint8_t* p = &doc[(static_cast<size_t>(y) * W + static_cast<size_t>(x)) * 4];
            uint32_t h = rowSeed ^ static_cast<uint32_t>(x * 2246822519u);
            h ^= (h >> 13);
            h *= 1274126177u;
            // Create structured "text line" bands with high contrast
            bool band = ((y % 18) < 10) && (x >= 20 && x < W - 20);
            if (band) {
                p[0] = static_cast<uint8_t>(30 + ((h >> 0) & 0xBF));
                p[1] = static_cast<uint8_t>(30 + ((h >> 8) & 0xBF));
                p[2] = static_cast<uint8_t>(30 + ((h >> 16) & 0xBF));
            } else {
                p[0] = 248; p[1] = 248; p[2] = 248;
            }
            p[3] = 255;
        }
    }

    auto makeViewport = [&](int scrollY, int noiseDelta) {
        std::vector<uint8_t> frame(static_cast<size_t>(W) * ViewH * 4);
        for (int y = 0; y < ViewH; ++y) {
            const uint8_t* srcRow = &doc[(static_cast<size_t>(scrollY + y) * W) * 4];
            uint8_t* dstRow = &frame[(static_cast<size_t>(y) * W) * 4];
            for (int x = 0; x < W; ++x) {
                for (int c = 0; c < 3; ++c) {
                    int v = static_cast<int>(srcRow[x * 4 + c]) + (((x + y) & 1) ? noiseDelta : 0);
                    dstRow[x * 4 + c] = static_cast<uint8_t>(std::max(0, std::min(255, v)));
                }
                dstRow[x * 4 + 3] = 255;
            }
            // Simulate a moving scrollbar on the rightmost 12px
            for (int x = W - 12; x < W; ++x) {
                dstRow[x * 4 + 0] = static_cast<uint8_t>((scrollY + y) & 0xFF);
                dstRow[x * 4 + 1] = 100;
                dstRow[x * 4 + 2] = 100;
            }
        }
        return frame;
    };

    ScrollStitcher stitcher;
    auto f0 = makeViewport(0, 0);
    EXPECT_TRUE(stitcher.Init(W, ViewH, f0.data(), W * 4));
    EXPECT_EQ(stitcher.TotalHeight(), ViewH);

    // Scroll down in varied steps (including +/-1 subpixel noise)
    int scrollPositions[] = { 65, 140, 260, 385, 520, 660, 800 };
    for (int sy : scrollPositions) {
        auto frame = makeViewport(sy, 1);
        auto step = stitcher.FeedFrame(frame.data(), W * 4);
        EXPECT_TRUE(step.appended);
    }
    EXPECT_EQ(stitcher.TotalHeight(), DocH);

    // Scroll back UP -> must NEVER duplicate content or grow height!
    auto fUp1 = makeViewport(500, 0);
    auto upStep1 = stitcher.FeedFrame(fUp1.data(), W * 4);
    EXPECT_TRUE(!upStep1.appended);
    EXPECT_EQ(stitcher.TotalHeight(), DocH);

    auto fUp2 = makeViewport(200, 0);
    auto upStep2 = stitcher.FeedFrame(fUp2.data(), W * 4);
    EXPECT_TRUE(!upStep2.appended);
    EXPECT_EQ(stitcher.TotalHeight(), DocH);

    // Identical static frame -> fast idle bypass
    auto idleStep = stitcher.FeedFrame(fUp2.data(), W * 4);
    EXPECT_TRUE(!idleStep.appended);
    EXPECT_TRUE(idleStep.status == ScrollStitcher::StepStatus::Idle);

    // Consume output buffer and verify pixel accuracy in interior region
    std::vector<uint8_t> outBgra;
    int outW = 0, outH = 0;
    EXPECT_TRUE(stitcher.ConsumeIntoBuffer(outBgra, outW, outH));
    EXPECT_EQ(outW, W);
    EXPECT_EQ(outH, DocH);

    int maxDiff = 0;
    int cmpH = std::min(outH, DocH);
    for (int y = 0; y < cmpH; ++y) {
        for (int x = 24; x < W - 24; ++x) {
            const uint8_t* ref = &doc[(static_cast<size_t>(y) * W + static_cast<size_t>(x)) * 4];
            const uint8_t* got = &outBgra[(static_cast<size_t>(y) * W + static_cast<size_t>(x)) * 4];
            for (int c = 0; c < 3; ++c) {
                int d = std::abs(static_cast<int>(ref[c]) - static_cast<int>(got[c]));
                if (d > maxDiff) maxDiff = d;
            }
            EXPECT_EQ(got[3], 255);
        }
    }
    EXPECT_TRUE(maxDiff <= 1);
}

void TestScrollStitcherStickyBarsAndGuards() {
    // 1. Guard invalid inputs cleanly
    ScrollStitcher bad;
    EXPECT_TRUE(!bad.Init(10, 10, nullptr, 40));
    std::vector<uint8_t> tiny(10 * 10 * 4, 0);
    EXPECT_TRUE(!bad.Init(10, 10, tiny.data(), 40));

    // 2. Sticky header (60px) + sticky footer (50px) scrolling webpage
    constexpr int W = 320;
    constexpr int H = 400;
    constexpr int HeaderH = 60;
    constexpr int FooterH = 50;
    constexpr int BodyViewH = H - HeaderH - FooterH;
    constexpr int BodyDocH = 900;

    std::vector<uint8_t> body(static_cast<size_t>(W) * BodyDocH * 4, 250);
    for (int y = 0; y < BodyDocH; ++y) {
        uint32_t seed = static_cast<uint32_t>(y) * 2654435761u ^ 0x517CC1B7u;
        for (int x = 18; x < W - 18; ++x) {
            if ((y % 16) < 9) {
                uint32_t h = seed ^ (static_cast<uint32_t>(x) * 2246822519u);
                uint8_t* p = &body[(static_cast<size_t>(y) * W + static_cast<size_t>(x)) * 4];
                p[0] = static_cast<uint8_t>(20 + (h & 0xBF));
                p[1] = static_cast<uint8_t>(20 + ((h >> 8) & 0xBF));
                p[2] = static_cast<uint8_t>(20 + ((h >> 16) & 0xBF));
                p[3] = 255;
            }
        }
    }

    auto makeSticky = [&](int scrollY) {
        std::vector<uint8_t> fr(static_cast<size_t>(W) * H * 4, 240);
        for (int y = 0; y < HeaderH; ++y) {
            for (int x = 0; x < W; ++x) {
                uint8_t* p = &fr[(static_cast<size_t>(y) * W + static_cast<size_t>(x)) * 4];
                p[0] = 40; p[1] = 35; p[2] = static_cast<uint8_t>(30 + (x % 40)); p[3] = 255;
            }
        }
        for (int y = 0; y < BodyViewH; ++y) {
            std::copy_n(&body[(static_cast<size_t>(scrollY + y) * W) * 4],
                        static_cast<size_t>(W) * 4,
                        &fr[(static_cast<size_t>(HeaderH + y) * W) * 4]);
        }
        for (int y = H - FooterH; y < H; ++y) {
            for (int x = 0; x < W; ++x) {
                uint8_t* p = &fr[(static_cast<size_t>(y) * W + static_cast<size_t>(x)) * 4];
                p[0] = 220; p[1] = 225; p[2] = static_cast<uint8_t>(200 + (x % 30)); p[3] = 255;
            }
        }
        return fr;
    };

    ScrollStitcher st;
    auto f0 = makeSticky(0);
    EXPECT_TRUE(st.Init(W, H, f0.data(), W * 4));
    int scrolls[] = { 90, 190, 310, 440, 560, BodyDocH - BodyViewH };
    for (int sy : scrolls) {
        auto fr = makeSticky(sy);
        auto res = st.FeedFrame(fr.data(), W * 4);
        EXPECT_TRUE(res.appended);
        EXPECT_TRUE(res.status == ScrollStitcher::StepStatus::Stitched);
    }
    EXPECT_EQ(st.TotalHeight(), HeaderH + BodyDocH + FooterH);

    // 3. Zero-copy direct DIB write via ConsumeIntoDib
    int expectedH = st.TotalHeight();
    std::vector<uint8_t> dibBuf(static_cast<size_t>(W) * static_cast<size_t>(expectedH) * 4, 0);
    EXPECT_TRUE(st.ConsumeIntoDib(dibBuf.data(), W * 4, W, expectedH));
    // Verify alpha channel is 255 everywhere and header/footer preserved cleanly
    EXPECT_EQ(dibBuf[3], 255);
    EXPECT_EQ(dibBuf[(static_cast<size_t>(expectedH - 1) * W + 50) * 4 + 3], 255);
}

void TestScrollStitcherSidebarAndClearTypeJitter() {
    // 1. Fixed 260px left sidebar + sticky header (60px) + sticky footer (50px) + moving right scrollbar
    constexpr int W = 900;
    constexpr int SidebarW = 260;
    constexpr int H = 560;
    constexpr int HeaderH = 60;
    constexpr int FooterH = 50;
    constexpr int BodyViewH = H - HeaderH - FooterH;
    constexpr int BodyDocH = 1400;

    std::vector<uint8_t> body(static_cast<size_t>(W - SidebarW) * BodyDocH * 4, 30);
    for (int y = 0; y < BodyDocH; ++y) {
        uint32_t seed = static_cast<uint32_t>(y) * 2654435761u ^ 0xA511E9B3u;
        int bw = W - SidebarW;
        for (int x = 20; x < bw - 24; ++x) {
            bool textBand = ((y % 22) >= 5 && (y % 22) < 16);
            uint8_t* p = &body[(static_cast<size_t>(y) * bw + static_cast<size_t>(x)) * 4];
            if (textBand && ((x + y * 3) % 7) < 4) {
                uint32_t h = seed ^ (static_cast<uint32_t>(x) * 2246822519u);
                p[0] = static_cast<uint8_t>(160 + (h & 0x5F));
                p[1] = static_cast<uint8_t>(170 + ((h >> 8) & 0x55));
                p[2] = static_cast<uint8_t>(180 + ((h >> 16) & 0x4A));
            } else {
                p[0] = 30; p[1] = 32; p[2] = 38;
            }
            p[3] = 255;
        }
    }

    auto makeRealWorldFrame = [&](int scrollY, bool addHoverStrip, bool addClearTypeJitter) {
        std::vector<uint8_t> fr(static_cast<size_t>(W) * H * 4, 24);
        int bw = W - SidebarW;
        // Fixed left sidebar with rich varied rows (must be ignored by active-bin masking!)
        for (int y = 0; y < H; ++y) {
            for (int x = 0; x < SidebarW; ++x) {
                uint8_t* p = &fr[(static_cast<size_t>(y) * W + static_cast<size_t>(x)) * 4];
                bool navItem = ((y % 38) < 18) && (x >= 18 && x < SidebarW - 24);
                p[0] = navItem ? static_cast<uint8_t>(65 + (y % 60)) : 22;
                p[1] = navItem ? static_cast<uint8_t>(70 + (x % 40)) : 24;
                p[2] = navItem ? static_cast<uint8_t>(85 + ((x + y) % 50)) : 30;
                p[3] = 255;
            }
        }
        // Sticky header across right content pane
        for (int y = 0; y < HeaderH; ++y) {
            for (int x = SidebarW; x < W; ++x) {
                uint8_t* p = &fr[(static_cast<size_t>(y) * W + static_cast<size_t>(x)) * 4];
                p[0] = 44; p[1] = 46; p[2] = static_cast<uint8_t>(52 + (x % 20)); p[3] = 255;
            }
        }
        // Scrolling content body
        for (int y = 0; y < BodyViewH; ++y) {
            const uint8_t* srcRow = &body[(static_cast<size_t>(scrollY + y) * bw) * 4];
            uint8_t* dstRow = &fr[(static_cast<size_t>(HeaderH + y) * W + static_cast<size_t>(SidebarW)) * 4];
            for (int x = 0; x < bw; ++x) {
                for (int c = 0; c < 3; ++c) {
                    int v = static_cast<int>(srcRow[x * 4 + c]);
                    // Simulate ClearType fractional-DPI edge spikes (+/-35) on text strokes
                    if (addClearTypeJitter && v > 100 && ((x + y) % 5 == 0)) {
                        v += ((x * 7 + y * 11 + scrollY) & 1) ? 35 : -35;
                    }
                    // Localized 28px hover-highlight strip inside one frame
                    if (addHoverStrip && y >= 180 && y < 208 && x >= 40 && x < bw - 120) {
                        v = std::min(255, v + 32);
                    }
                    dstRow[x * 4 + c] = static_cast<uint8_t>(std::max(0, std::min(255, v)));
                }
                dstRow[x * 4 + 3] = 255;
            }
            // Moving scrollbar on rightmost 14px
            for (int x = bw - 14; x < bw; ++x) {
                bool thumb = (y >= (scrollY * BodyViewH) / BodyDocH && y < ((scrollY + BodyViewH) * BodyViewH) / BodyDocH);
                dstRow[x * 4 + 0] = thumb ? 140 : 40;
                dstRow[x * 4 + 1] = thumb ? 140 : 40;
                dstRow[x * 4 + 2] = thumb ? 145 : 44;
            }
        }
        // Sticky footer
        for (int y = H - FooterH; y < H; ++y) {
            for (int x = SidebarW; x < W; ++x) {
                uint8_t* p = &fr[(static_cast<size_t>(y) * W + static_cast<size_t>(x)) * 4];
                p[0] = 38; p[1] = 40; p[2] = static_cast<uint8_t>(48 + (x % 15)); p[3] = 255;
            }
        }
        return fr;
    };

    ScrollStitcher st;
    auto f0 = makeRealWorldFrame(0, false, false);
    EXPECT_TRUE(st.Init(W, H, f0.data(), W * 4));

    int scrolls[] = { 95, 210, 340, 480, 620, 770, 910, BodyDocH - BodyViewH };
    for (size_t i = 0; i < sizeof(scrolls) / sizeof(scrolls[0]); ++i) {
        bool hover = (i == 3);
        auto fr = makeRealWorldFrame(scrolls[i], hover, true);
        auto res = st.FeedFrame(fr.data(), W * 4);
        EXPECT_TRUE(res.appended);
        EXPECT_TRUE(res.status == ScrollStitcher::StepStatus::Stitched);
    }
    int expectedH = HeaderH + BodyDocH + FooterH;
    EXPECT_TRUE(std::abs(st.TotalHeight() - expectedH) <= 2);
    EXPECT_TRUE(st.HasStaticSidebars());
    EXPECT_TRUE(st.CropLeft() >= 240 && st.CropLeft() <= 290);
}

void TestScrollStitcherFloatingChatOverlay() {
    // Reproduces Antigravity/Electron chat layout:
    // Fixed left sidebar (240px) + fixed right pane (300px) + scrolling middle chat column
    // + frosted semi-transparent bottom input box (y=760..885) + floating circular ↓ button (x=580..620, y=708..744)
    constexpr int W = 1280;
    constexpr int H = 900;
    constexpr int LeftW = 240;
    constexpr int RightW = 300;
    constexpr int MidW = W - LeftW - RightW;
    constexpr int BodyDocH = 1800;

    std::vector<uint8_t> doc(static_cast<size_t>(MidW) * BodyDocH * 4, 22);
    for (int y = 0; y < BodyDocH; ++y) {
        int lineIdx = y / 28;
        bool textBand = ((y % 28) >= 7 && (y % 28) < 19);
        uint32_t seed = static_cast<uint32_t>(lineIdx + 1) * 2654435761u ^ 0x9E3779B9u;
        for (int x = 0; x < MidW; ++x) {
            uint8_t* p = &doc[(static_cast<size_t>(y) * MidW + static_cast<size_t>(x)) * 4];
            if (textBand && x >= 24 && x < MidW - 32 && ((x + lineIdx * 13) % 9) < 5) {
                uint32_t h = seed ^ (static_cast<uint32_t>(x) * 2246822519u);
                p[0] = static_cast<uint8_t>(110 + (h & 0x7F));
                p[1] = static_cast<uint8_t>(115 + ((h >> 8) & 0x6F));
                p[2] = static_cast<uint8_t>(125 + ((h >> 16) & 0x5F));
            } else {
                p[0] = 20; p[1] = 21; p[2] = 25;
            }
            p[3] = 255;
        }
    }

    auto makeChatFrame = [&](int scrollY) {
        std::vector<uint8_t> fr(static_cast<size_t>(W) * H * 4, 18);
        for (int y = 0; y < H; ++y) {
            // Fixed left sidebar
            for (int x = 0; x < LeftW; ++x) {
                uint8_t* p = &fr[(static_cast<size_t>(y) * W + static_cast<size_t>(x)) * 4];
                bool nav = ((y % 40) < 16) && x >= 16 && x < LeftW - 24;
                p[0] = nav ? 78 : 16; p[1] = nav ? 80 : 17; p[2] = nav ? 88 : 20; p[3] = 255;
            }
            // Scrolling middle column
            for (int x = 0; x < MidW; ++x) {
                const uint8_t* src = &doc[(static_cast<size_t>(scrollY + y) * MidW + static_cast<size_t>(x)) * 4];
                uint8_t* dst = &fr[(static_cast<size_t>(y) * W + static_cast<size_t>(LeftW + x)) * 4];
                dst[0] = src[0]; dst[1] = src[1]; dst[2] = src[2]; dst[3] = 255;
            }
            // Fixed right pane with static text/button bars (simulates editor tab "Preview is not available")
            for (int x = W - RightW; x < W; ++x) {
                uint8_t* p = &fr[(static_cast<size_t>(y) * W + static_cast<size_t>(x)) * 4];
                bool uiBar = ((y >= 220 && y <= 238) || (y >= 262 && y <= 278) || (y >= 302 && y <= 326)) &&
                             (x >= W - RightW + 40 && x < W - 40);
                p[0] = uiBar ? 88 : 22;
                p[1] = uiBar ? 92 : 22;
                p[2] = uiBar ? 104 : 26;
                p[3] = 255;
            }
        }
        // Low-contrast dark translucent floating circular ↓ button (x=580..620, y=708..744)
        for (int y = 708; y <= 744; ++y) {
            for (int x = 580; x <= 620; ++x) {
                int dx = x - 600, dy = y - 726;
                if (dx * dx + dy * dy <= 18 * 18) {
                    uint8_t* p = &fr[(static_cast<size_t>(y) * W + static_cast<size_t>(x)) * 4];
                    bool arrow = (std::abs(dx) <= 1 && dy >= -7 && dy <= 7) || (dy >= 2 && dy <= 7 && std::abs(dx) <= 8 - dy);
                    p[0] = arrow ? 115 : 42;
                    p[1] = arrow ? 120 : 45;
                    p[2] = arrow ? 130 : 52;
                    p[3] = 255;
                }
            }
        }
        // Frosted semi-transparent bottom input box (y=760..885, 80% opacity over scrolling chat)
        for (int y = 760; y <= 885; ++y) {
            for (int x = LeftW + 32; x < W - RightW - 32; ++x) {
                uint8_t* p = &fr[(static_cast<size_t>(y) * W + static_cast<size_t>(x)) * 4];
                bool border = (y <= 761 || y >= 884 || x <= LeftW + 33 || x >= W - RightW - 33);
                if (border) {
                    p[0] = 110; p[1] = 116; p[2] = 128;
                } else {
                    p[0] = static_cast<uint8_t>((p[0] * 2 + 44 * 8) / 10);
                    p[1] = static_cast<uint8_t>((p[1] * 2 + 46 * 8) / 10);
                    p[2] = static_cast<uint8_t>((p[2] * 2 + 54 * 8) / 10);
                }
                p[3] = 255;
            }
        }
        return fr;
    };

    ScrollStitcher st;
    auto f0 = makeChatFrame(0);
    EXPECT_TRUE(st.Init(W, H, f0.data(), W * 4));

    int scrolls[] = { 140, 290, 460, 620, 770, 900 };
    for (int sy : scrolls) {
        auto fr = makeChatFrame(sy);
        auto res = st.FeedFrame(fr.data(), W * 4);
        EXPECT_TRUE(res.appended);
        EXPECT_TRUE(res.status == ScrollStitcher::StepStatus::Stitched);
    }
    EXPECT_TRUE(std::abs(st.TotalHeight() - BodyDocH) <= 2);
    EXPECT_TRUE(st.HasStaticSidebars());
    EXPECT_TRUE(st.CropLeft() >= 210 && st.CropLeft() <= 270);
    EXPECT_TRUE(st.CropRight() >= 960 && st.CropRight() <= 1025);

    const int cLeft = st.CropLeft();
    const int pLeft = st.PadLeft();
    const int expectedOutW = st.OutputWidth();

    std::vector<uint8_t> out;
    int outW = 0, outH = 0;
    EXPECT_TRUE(st.ConsumeIntoBuffer(out, outW, outH));
    EXPECT_EQ(outW, expectedOutW);
    EXPECT_TRUE(outW < W - 300);

    // Verify middle column (corresponding to original x=580..620) between y=200 and outH-220
    // has ZERO baked low-contrast ↓ button or frosted input box
    int badPixels = 0;
    for (int y = 200; y < outH - 220; ++y) {
        for (int origX = 580; origX <= 620; ++origX) {
            int outX = (origX - cLeft) + pLeft;
            if (outX < 0 || outX >= outW) continue;
            const uint8_t* got = &out[(static_cast<size_t>(y) * outW + static_cast<size_t>(outX)) * 4];
            const uint8_t* ref = &doc[(static_cast<size_t>(y) * MidW + static_cast<size_t>(origX - LeftW)) * 4];
            int d = std::abs(static_cast<int>(got[0]) - static_cast<int>(ref[0])) +
                    std::abs(static_cast<int>(got[1]) - static_cast<int>(ref[1])) +
                    std::abs(static_cast<int>(got[2]) - static_cast<int>(ref[2]));
            if (d > 6) ++badPixels;
        }
    }
    EXPECT_EQ(badPixels, 0);
}

void TestToolbarLayoutGeometry() {
    RECT sel{ 100, 100, 900, 600 };
    RECT mon{ 0, 0, 1920, 1080 };
    ToolbarLayout main100 = ComputeToolbarLayout(sel, mon, 96, false, true, true, false);
    ToolbarLayout main150 = ComputeToolbarLayout(sel, mon, 144, false, true, true, false);
    EXPECT_EQ(main100.buttons.size(), static_cast<size_t>(15));
    EXPECT_TRUE((main150.barBox.right - main150.barBox.left) > (main100.barBox.right - main100.barBox.left));

    SubToolbarLayout sub = ComputeSubToolbarLayout(main100, SubToolbarKind::Mosaic, 0);
    EXPECT_EQ(sub.kind, SubToolbarKind::Mosaic);
    EXPECT_EQ(SliderValueFromX(sub.brushSliderTrack.left, sub.brushSliderTrack, kMosaicBrushMin, kMosaicBrushMax), kMosaicBrushMin);
    EXPECT_EQ(SliderValueFromX(sub.brushSliderTrack.right, sub.brushSliderTrack, kMosaicBrushMin, kMosaicBrushMax), kMosaicBrushMax);
}

} // namespace

int main() {
    TestJsonAndConfigRoundTrip();
    TestHotkeyCompilation();
    TestUtf16SurrogateEditing();
    TestShapesGeometryAndHistory();
    TestMosaicFilters();
    TestScrollStitcherSynthetic();
    TestScrollStitcherStickyBarsAndGuards();
    TestScrollStitcherSidebarAndClearTypeJitter();
    TestScrollStitcherFloatingChatOverlay();
    TestToolbarLayoutGeometry();

    if (g_failed == 0) {
        std::cout << "[PASS] All SnapCapture unit tests passed!\n";
        return 0;
    }
    std::cerr << "[FAIL] " << g_failed << " assertion(s) failed.\n";
    return 1;
}
