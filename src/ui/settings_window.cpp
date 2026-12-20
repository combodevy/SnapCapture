#include "ui/settings_window.h"
#include "annotation/renderer.h"
#include "app.h"
#include "core/config.h"
#include "core/dpi.h"
#include "core/font_cache.h"
#include "system/hotkey.h"
#include "system/tray.h"
#include "ui/toolbar_layout.h"

#include <dwmapi.h>
#include <gdiplus.h>
#include <shellapi.h>
#include <shlobj.h>
#include <shobjidl.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <string>
#include <vector>

namespace snap {

namespace {

#ifndef DWMWA_USE_IMMERSIVE_DARK_MODE
#define DWMWA_USE_IMMERSIVE_DARK_MODE 20
#endif
#ifndef DWMWA_WINDOW_CORNER_PREFERENCE
#define DWMWA_WINDOW_CORNER_PREFERENCE 33
#endif
#ifndef DWMWCP_ROUND
#define DWMWCP_ROUND 2
#endif
#ifndef DWMWA_BORDER_COLOR
#define DWMWA_BORDER_COLOR 34
#endif

constexpr UINT_PTR kTimerAnim = 1;
constexpr UINT_PTR kTimerPulse = 2;

// Inline COM GUIDs for IFileOpenDialog so no extra -luuid link flag is needed.
static const CLSID kClsidFileOpenDialog = {
    0xDC1C5A9C, 0xE88A, 0x4DDE, { 0xA5, 0xA1, 0x60, 0xF8, 0x2A, 0x20, 0xAE, 0xF7 }
};
static const IID kIidFileOpenDialog = {
    0xD57C7288, 0xD4AD, 0x4768, { 0xBE, 0x02, 0x9D, 0x96, 0x95, 0x32, 0xD9, 0x60 }
};

enum class SettingsTab {
    General = 0,
    Hotkey = 1,
    Output = 2,
    Annotation = 3
};

enum class HitId {
    None = 0,
    TitleDrag,
    BtnMin,
    BtnClose,
    NavGeneral,
    NavHotkey,
    NavOutput,
    NavAnnotation,
    BtnOpenConfigDir,

    // General tab
    SegModeWindow,
    SegModeRegion,
    ToggleAutostart,
    ToggleNotification,

    // Hotkey tab
    HotkeyStage,
    BtnRecord,
    PresetMouse4,
    PresetCtrlShiftA,
    PresetF1,
    PresetPrtSc,
    ToggleSuppress,

    // Output tab
    ToggleClipboard,
    BtnChooseDir,
    BtnOpenDir,
    BtnClearDir,

    // Annotation tab
    SliderRound,
    SegMosaicPixel,
    SegMosaicBlur,
    SliderMosaicBlock,
    SliderMosaicBrush,

    // Footer
    BtnResetDefaults,
    BtnCancel,
    BtnSave
};

bool PickFolderModern(HWND owner, const std::wstring& initialDir, std::wstring& outPath) {
    HRESULT hrInit = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    bool shouldUninit = SUCCEEDED(hrInit);

    IFileOpenDialog* dlg = nullptr;
    HRESULT hr = CoCreateInstance(kClsidFileOpenDialog, nullptr, CLSCTX_INPROC_SERVER,
                                  kIidFileOpenDialog, reinterpret_cast<void**>(&dlg));
    if (SUCCEEDED(hr) && dlg) {
        DWORD opts = 0;
        if (SUCCEEDED(dlg->GetOptions(&opts))) {
            dlg->SetOptions(opts | FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM | FOS_PATHMUSTEXIST);
        }
        dlg->SetTitle(L"选择截图自动保存目录");
        if (!initialDir.empty()) {
            IShellItem* initItem = nullptr;
            if (SUCCEEDED(SHCreateItemFromParsingName(initialDir.c_str(), nullptr,
                                                      IID_PPV_ARGS(&initItem))) && initItem) {
                dlg->SetFolder(initItem);
                initItem->Release();
            }
        }
        bool picked = false;
        if (SUCCEEDED(dlg->Show(owner))) {
            IShellItem* item = nullptr;
            if (SUCCEEDED(dlg->GetResult(&item)) && item) {
                PWSTR pszPath = nullptr;
                if (SUCCEEDED(item->GetDisplayName(SIGDN_FILESYSPATH, &pszPath)) && pszPath) {
                    outPath = pszPath;
                    CoTaskMemFree(pszPath);
                    picked = true;
                }
                item->Release();
            }
        }
        dlg->Release();
        if (shouldUninit) CoUninitialize();
        return picked;
    }

    if (shouldUninit) CoUninitialize();

    // Fallback to SHBrowseForFolderW if COM dialog is unavailable
    BROWSEINFOW bi{};
    bi.hwndOwner = owner;
    bi.lpszTitle = L"选择截图自动保存目录";
    bi.ulFlags = BIF_RETURNONLYFSDIRS | BIF_NEWDIALOGSTYLE;
    LPITEMIDLIST pidl = SHBrowseForFolderW(&bi);
    if (pidl) {
        wchar_t buf[MAX_PATH] = {};
        bool ok = SHGetPathFromIDListW(pidl, buf) != FALSE;
        CoTaskMemFree(pidl);
        if (ok) {
            outPath = buf;
            return true;
        }
    }
    return false;
}

std::vector<std::wstring> SplitKeycapTokens(const HotkeyConfig& cfg) {
    std::vector<std::wstring> tokens;
    for (const auto& k : cfg.keys) {
        if (k == L"ctrl") tokens.push_back(L"Ctrl");
        else if (k == L"shift") tokens.push_back(L"Shift");
        else if (k == L"alt") tokens.push_back(L"Alt");
        else if (k == L"print_screen") tokens.push_back(L"PrintScreen");
        else if (k.size() == 1) {
            wchar_t c = k[0];
            if (c >= L'a' && c <= L'z') c = static_cast<wchar_t>(c - L'a' + L'A');
            tokens.push_back(std::wstring(1, c));
        } else if (!k.empty()) {
            std::wstring cap = k;
            if (cap[0] >= L'a' && cap[0] <= L'z') cap[0] = static_cast<wchar_t>(cap[0] - L'a' + L'A');
            tokens.push_back(std::move(cap));
        }
    }
    if (cfg.type == L"mouse") {
        if (cfg.mouse_button == L"x1") tokens.push_back(L"Mouse4");
        else if (cfg.mouse_button == L"x2") tokens.push_back(L"Mouse5");
    }
    if (tokens.empty()) tokens.push_back(L"未设置");
    return tokens;
}

bool HotkeysEqual(const HotkeyConfig& a, const HotkeyConfig& b) {
    return a.type == b.type && a.keys == b.keys &&
           a.mouse_button == b.mouse_button && a.suppress == b.suppress;
}

Gdiplus::Color LerpColor(Gdiplus::Color a, Gdiplus::Color b, float t) {
    t = std::max(0.0f, std::min(1.0f, t));
    auto lerp = [&](BYTE ca, BYTE cb) {
        return static_cast<BYTE>(std::lround(ca + (cb - ca) * t));
    };
    return Gdiplus::Color(lerp(a.GetA(), b.GetA()), lerp(a.GetR(), b.GetR()),
                          lerp(a.GetG(), b.GetG()), lerp(a.GetB(), b.GetB()));
}

struct SettingsWindow {
    HWND hWnd = nullptr;
    UINT dpi = 96;
    int winW = 688;
    int winH = 520;
    HICON hAppIcon = nullptr;

    // Double buffer
    HDC memDC = nullptr;
    HBITMAP memBmp = nullptr;
    HGDIOBJ oldMemBmp = nullptr;
    int memW = 0;
    int memH = 0;

    // Editable draft state
    SettingsTab activeTab = SettingsTab::General;
    HotkeyConfig recordedHotkey{};
    bool suppress = true;
    bool autostart = false;
    bool clipboard = true;
    bool notification = true;
    bool windowMode = false;
    std::wstring saveDirectory;
    int roundRadius = 0;
    int mosaicBlock = 12;
    int mosaicBrush = 24;
    int mosaicStyle = 0;

    // Recording & interactive state
    bool isRecording = false;
    std::wstring liveModPreview;
    DWORD pulseTick = 0;
    HitId hovered = HitId::None;
    HitId pressed = HitId::None;
    int draggingSlider = 0; // 0=none, 1=round, 2=mosaicBlock, 3=mosaicBrush

    // Animated toggle switch positions [0.0..1.0]
    float animAutostart = 0.0f;
    float animNotification = 0.0f;
    float animSuppress = 0.0f;
    float animClipboard = 0.0f;
    bool animTimerOn = false;

    // Cached slider track rects for smooth dragging
    RECT rRoundTrack{ 0, 0, 0, 0 };
    RECT rBlockTrack{ 0, 0, 0, 0 };
    RECT rBrushTrack{ 0, 0, 0, 0 };

    int S(int px) const { return DpiScale(px, dpi); }
    float SF(float px) const { return DpiScaleF(px, dpi); }

    void LoadFromConfig() {
        recordedHotkey = g_config.hotkey;
        suppress = g_config.hotkey.suppress;
        autostart = g_config.auto_start;
        clipboard = g_config.save_to_clipboard;
        notification = g_config.notification;
        windowMode = g_config.IsWindowMode();
        saveDirectory = g_config.save_directory;
        roundRadius = g_config.round_radius;
        mosaicBlock = g_config.mosaic_block;
        mosaicBrush = g_config.mosaic_brush;
        mosaicStyle = g_config.mosaic_style;

        animAutostart = autostart ? 1.0f : 0.0f;
        animNotification = notification ? 1.0f : 0.0f;
        animSuppress = suppress ? 1.0f : 0.0f;
        animClipboard = clipboard ? 1.0f : 0.0f;
    }

    bool HasUnsavedChanges() const {
        HotkeyConfig curHk = recordedHotkey;
        curHk.suppress = suppress;
        return !HotkeysEqual(curHk, g_config.hotkey) ||
               autostart != g_config.auto_start ||
               clipboard != g_config.save_to_clipboard ||
               notification != g_config.notification ||
               windowMode != g_config.IsWindowMode() ||
               saveDirectory != g_config.save_directory ||
               roundRadius != g_config.round_radius ||
               mosaicBlock != g_config.mosaic_block ||
               mosaicBrush != g_config.mosaic_brush ||
               mosaicStyle != g_config.mosaic_style;
    }

    void ApplyAndSave() {
        g_config.hotkey = recordedHotkey;
        g_config.hotkey.suppress = suppress;
        g_config.auto_start = autostart;
        g_config.save_to_clipboard = clipboard;
        g_config.notification = notification;
        g_config.capture_mode = windowMode ? L"window" : L"region";
        g_config.save_directory = saveDirectory;
        g_config.round_radius = roundRadius;
        g_config.mosaic_block = mosaicBlock;
        g_config.mosaic_brush = mosaicBrush;
        g_config.mosaic_style = mosaicStyle;

        SaveConfig();
        ApplyAutostart();
        HotkeyManager::Instance().UpdateFromConfig(g_config.hotkey);
        HotkeyManager::Instance().StopHooks();
        HotkeyManager::Instance().StartHooks();
        ShowTrayNotification(L"SnapCapture", L"设置已保存并生效。", NIIF_INFO);
        DestroyWindow(hWnd);
    }

    void ResetToDefaults() {
        AppConfig def{};
        recordedHotkey = def.hotkey;
        suppress = def.hotkey.suppress;
        autostart = def.auto_start;
        clipboard = def.save_to_clipboard;
        notification = def.notification;
        windowMode = def.IsWindowMode();
        saveDirectory = def.save_directory;
        roundRadius = def.round_radius;
        mosaicBlock = def.mosaic_block;
        mosaicBrush = def.mosaic_brush;
        mosaicStyle = def.mosaic_style;
        StopRecording();
        StartToggleAnim();
        InvalidateRect(hWnd, nullptr, FALSE);
    }

    void StartRecording() {
        isRecording = true;
        liveModPreview.clear();
        pulseTick = GetTickCount();
        HotkeyManager::Instance().SetRecording(true, hWnd);
        if (hWnd) {
            SetTimer(hWnd, kTimerPulse, 40, nullptr);
            InvalidateRect(hWnd, nullptr, FALSE);
        }
    }

    void StopRecording() {
        if (!isRecording && !HotkeyManager::Instance().IsRecording()) return;
        isRecording = false;
        liveModPreview.clear();
        HotkeyManager::Instance().SetRecording(false);
        if (hWnd) {
            KillTimer(hWnd, kTimerPulse);
            InvalidateRect(hWnd, nullptr, FALSE);
        }
    }

    void StartToggleAnim() {
        if (!animTimerOn && hWnd) {
            animTimerOn = true;
            SetTimer(hWnd, kTimerAnim, 16, nullptr);
        }
    }

    void StepToggleAnimations() {
        auto step = [](float& cur, bool target) {
            float dst = target ? 1.0f : 0.0f;
            float diff = dst - cur;
            if (std::fabs(diff) < 0.02f) {
                cur = dst;
                return false;
            }
            cur += diff * 0.30f;
            return true;
        };
        bool any = false;
        any |= step(animAutostart, autostart);
        any |= step(animNotification, notification);
        any |= step(animSuppress, suppress);
        any |= step(animClipboard, clipboard);
        if (!any && animTimerOn && hWnd) {
            KillTimer(hWnd, kTimerAnim);
            animTimerOn = false;
        }
    }

    void ReleaseBuffer() {
        if (memDC) {
            if (oldMemBmp) SelectObject(memDC, oldMemBmp);
            DeleteDC(memDC);
            memDC = nullptr;
            oldMemBmp = nullptr;
        }
        if (memBmp) {
            DeleteObject(memBmp);
            memBmp = nullptr;
        }
        memW = memH = 0;
    }

    // ---------- Single Source of Truth Layout Rects ----------

    int SidebarW() const { return S(186); }
    int ContentL() const { return SidebarW() + S(26); }
    int ContentR() const { return winW - S(26); }
    int FooterTop() const { return winH - S(58); }

    RECT RectBtnClose() const { return RECT{ winW - S(42), S(10), winW - S(10), S(38) }; }
    RECT RectBtnMin()   const { return RECT{ winW - S(78), S(10), winW - S(46), S(38) }; }

    RECT RectNav(int idx) const {
        int y = S(86) + idx * S(44);
        return RECT{ S(12), y, SidebarW() - S(12), y + S(38) };
    }

    RECT RectOpenConfigDir() const {
        return RECT{ S(14), winH - S(64), SidebarW() - S(14), winH - S(34) };
    }

    // Footer rects
    RECT RectBtnSave()  const { return RECT{ ContentR() - S(116), FooterTop() + S(12), ContentR(), FooterTop() + S(46) }; }
    RECT RectBtnCancel() const { return RECT{ ContentR() - S(116) - S(10) - S(76), FooterTop() + S(12), ContentR() - S(116) - S(10), FooterTop() + S(46) }; }
    RECT RectBtnReset() const { return RECT{ ContentL(), FooterTop() + S(15), ContentL() + S(82), FooterTop() + S(43) }; }

    // General tab rects
    RECT RectGenCardMode() const { return RECT{ ContentL(), S(64), ContentR(), S(162) }; }
    RECT RectSegModeBox()  const { return RECT{ ContentL() + S(16), S(114), ContentR() - S(16), S(148) }; }
    RECT RectSegModeWin()  const { RECT b = RectSegModeBox(); int mid = (b.left + b.right) / 2; return RECT{ b.left + S(3), b.top + S(3), mid - S(2), b.bottom - S(3) }; }
    RECT RectSegModeReg()  const { RECT b = RectSegModeBox(); int mid = (b.left + b.right) / 2; return RECT{ mid + S(2), b.top + S(3), b.right - S(3), b.bottom - S(3) }; }

    RECT RectGenCardSys()    const { return RECT{ ContentL(), S(176), ContentR(), S(308) }; }
    RECT RectRowAutostart()  const { return RECT{ ContentL(), S(176), ContentR(), S(242) }; }
    RECT RectRowNotify()     const { return RECT{ ContentL(), S(242), ContentR(), S(308) }; }
    RECT RectGenCardTips()   const { return RECT{ ContentL(), S(322), ContentR(), S(438) }; }

    // Hotkey tab rects
    RECT RectHkCardMain()   const { return RECT{ ContentL(), S(64), ContentR(), S(222) }; }
    RECT RectBtnRecord()    const { return RECT{ ContentR() - S(16) - S(112), S(76), ContentR() - S(16), S(104) }; }
    RECT RectHkStage()      const { return RECT{ ContentL() + S(16), S(114), ContentR() - S(16), S(166) }; }
    RECT RectPresetPill(int idx) const {
        int startX = ContentL() + S(74);
        int y = S(178);
        int h = S(28);
        int widths[4] = { S(76), S(116), S(48), S(94) };
        int gap = S(7);
        int x = startX;
        for (int i = 0; i < idx; ++i) x += widths[i] + gap;
        return RECT{ x, y, x + widths[idx], y + h };
    }
    RECT RectHkCardSuppress() const { return RECT{ ContentL(), S(234), ContentR(), S(300) }; }
    RECT RectHkCardCheat()    const { return RECT{ ContentL(), S(312), ContentR(), S(444) }; }

    // Output tab rects
    RECT RectOutCardClip() const { return RECT{ ContentL(), S(64), ContentR(), S(130) }; }
    RECT RectOutCardDir()  const { return RECT{ ContentL(), S(144), ContentR(), S(312) }; }
    RECT RectOutPathBox()  const { return RECT{ ContentL() + S(16), S(206), ContentR() - S(16), S(244) }; }
    RECT RectBtnChooseDir() const { return RECT{ ContentL() + S(16), S(258), ContentL() + S(16) + S(128), S(292) }; }
    RECT RectBtnOpenDir()   const { return RECT{ ContentL() + S(154), S(258), ContentL() + S(154) + S(104), S(292) }; }
    RECT RectBtnClearDir()  const { return RECT{ ContentL() + S(268), S(258), ContentL() + S(268) + S(76), S(292) }; }
    RECT RectOutCardSummary() const { return RECT{ ContentL(), S(326), ContentR(), S(424) }; }

    // Annotation tab rects
    RECT RectAnnCardRound()  const { return RECT{ ContentL(), S(64), ContentR(), S(164) }; }
    RECT RectAnnRoundTrack() const { return RECT{ ContentL() + S(18), S(130), ContentR() - S(86), S(136) }; }
    RECT RectAnnRoundHit()   const { RECT t = RectAnnRoundTrack(); return RECT{ t.left - S(8), t.top - S(12), t.right + S(8), t.bottom + S(12) }; }

    RECT RectAnnCardMosaic() const { return RECT{ ContentL(), S(178), ContentR(), S(406) }; }
    RECT RectSegMosaicBox()  const { return RECT{ ContentR() - S(16) - S(196), S(196), ContentR() - S(16), S(228) }; }
    RECT RectSegMosPixel()   const { RECT b = RectSegMosaicBox(); int mid = (b.left + b.right) / 2; return RECT{ b.left + S(3), b.top + S(3), mid - S(2), b.bottom - S(3) }; }
    RECT RectSegMosBlur()    const { RECT b = RectSegMosaicBox(); int mid = (b.left + b.right) / 2; return RECT{ mid + S(2), b.top + S(3), b.right - S(3), b.bottom - S(3) }; }

    RECT RectAnnBlockTrack() const { return RECT{ ContentL() + S(18), S(286), ContentR() - S(72), S(292) }; }
    RECT RectAnnBlockHit()   const { RECT t = RectAnnBlockTrack(); return RECT{ t.left - S(8), t.top - S(12), t.right + S(8), t.bottom + S(12) }; }
    RECT RectAnnBrushTrack() const { return RECT{ ContentL() + S(18), S(364), ContentR() - S(72), S(370) }; }
    RECT RectAnnBrushHit()   const { RECT t = RectAnnBrushTrack(); return RECT{ t.left - S(8), t.top - S(12), t.right + S(8), t.bottom + S(12) }; }

    HitId HitTest(POINT pt) const {
        auto inR = [&](const RECT& r) { return PtInRect(&r, pt) != FALSE; };
        if (inR(RectBtnClose())) return HitId::BtnClose;
        if (inR(RectBtnMin()))   return HitId::BtnMin;

        if (inR(RectNav(0))) return HitId::NavGeneral;
        if (inR(RectNav(1))) return HitId::NavHotkey;
        if (inR(RectNav(2))) return HitId::NavOutput;
        if (inR(RectNav(3))) return HitId::NavAnnotation;
        if (inR(RectOpenConfigDir())) return HitId::BtnOpenConfigDir;

        if (inR(RectBtnSave()))   return HitId::BtnSave;
        if (inR(RectBtnCancel())) return HitId::BtnCancel;
        if (inR(RectBtnReset()))  return HitId::BtnResetDefaults;

        if (activeTab == SettingsTab::General) {
            if (inR(RectSegModeWin()))   return HitId::SegModeWindow;
            if (inR(RectSegModeReg()))   return HitId::SegModeRegion;
            if (inR(RectRowAutostart())) return HitId::ToggleAutostart;
            if (inR(RectRowNotify()))    return HitId::ToggleNotification;
        } else if (activeTab == SettingsTab::Hotkey) {
            if (inR(RectBtnRecord()))      return HitId::BtnRecord;
            if (inR(RectHkStage()))        return HitId::HotkeyStage;
            if (inR(RectPresetPill(0)))    return HitId::PresetMouse4;
            if (inR(RectPresetPill(1)))    return HitId::PresetCtrlShiftA;
            if (inR(RectPresetPill(2)))    return HitId::PresetF1;
            if (inR(RectPresetPill(3)))    return HitId::PresetPrtSc;
            if (inR(RectHkCardSuppress())) return HitId::ToggleSuppress;
        } else if (activeTab == SettingsTab::Output) {
            if (inR(RectOutCardClip()))  return HitId::ToggleClipboard;
            if (inR(RectBtnChooseDir())) return HitId::BtnChooseDir;
            if (!saveDirectory.empty() && inR(RectBtnOpenDir()))  return HitId::BtnOpenDir;
            if (!saveDirectory.empty() && inR(RectBtnClearDir())) return HitId::BtnClearDir;
        } else if (activeTab == SettingsTab::Annotation) {
            if (inR(RectAnnRoundHit()))  return HitId::SliderRound;
            if (inR(RectSegMosPixel()))  return HitId::SegMosaicPixel;
            if (inR(RectSegMosBlur()))   return HitId::SegMosaicBlur;
            if (inR(RectAnnBlockHit()))  return HitId::SliderMosaicBlock;
            if (inR(RectAnnBrushHit()))  return HitId::SliderMosaicBrush;
        }

        // Top header strip or upper sidebar acts as window drag handle
        if (pt.y < S(56) || (pt.x < SidebarW() && pt.y < S(82))) {
            return HitId::TitleDrag;
        }
        return HitId::None;
    }

    // ---------- Vector Icon & Widget Drawing Helpers ----------

    void DrawBrandCamera(Gdiplus::Graphics& g, float x, float y, float size) const {
        using namespace Gdiplus;
        REAL s = size / 32.0f;
        SolidBrush brandBlue(Color(255, 0, 174, 255));
        FillRoundedRectangle(g, &brandBlue, x + 10.0f * s, y + 4.0f * s, 12.0f * s, 7.0f * s, 2.5f * s);
        FillRoundedRectangle(g, &brandBlue, x + 2.0f * s, y + 8.0f * s, 28.0f * s, 20.0f * s, 4.5f * s);
        SolidBrush white(Color(255, 255, 255, 255));
        g.FillEllipse(&white, x + 9.0f * s, y + 11.0f * s, 14.0f * s, 14.0f * s);
        SolidBrush deep(Color(255, 0, 108, 185));
        g.FillEllipse(&deep, x + 11.8f * s, y + 13.8f * s, 8.4f * s, 8.4f * s);
        g.FillEllipse(&white, x + 13.2f * s, y + 15.0f * s, 2.8f * s, 2.8f * s);
        SolidBrush flash(Color(255, 255, 224, 102));
        g.FillEllipse(&flash, x + 23.8f * s, y + 10.8f * s, 3.2f * s, 3.2f * s);
    }

    void DrawNavIcon(Gdiplus::Graphics& g, int tabIdx, float cx, float cy, Gdiplus::Color col) const {
        using namespace Gdiplus;
        REAL s = SF(1.0f);
        Pen p(col, 1.6f * s);
        p.SetStartCap(LineCapRound);
        p.SetEndCap(LineCapRound);
        p.SetLineJoin(LineJoinRound);

        if (tabIdx == 0) {
            // Viewfinder / General icon
            DrawRoundedRectangle(g, &p, cx - 7.0f * s, cy - 5.8f * s, 14.0f * s, 11.6f * s, 2.4f * s);
            g.DrawEllipse(&p, cx - 2.6f * s, cy - 2.6f * s, 5.2f * s, 5.2f * s);
        } else if (tabIdx == 1) {
            // Keyboard / Hotkey icon
            DrawRoundedRectangle(g, &p, cx - 7.8f * s, cy - 5.2f * s, 15.6f * s, 10.4f * s, 2.2f * s);
            g.DrawLine(&p, cx - 4.5f * s, cy - 1.5f * s, cx - 2.5f * s, cy - 1.5f * s);
            g.DrawLine(&p, cx - 0.5f * s, cy - 1.5f * s, cx + 1.5f * s, cy - 1.5f * s);
            g.DrawLine(&p, cx + 3.5f * s, cy - 1.5f * s, cx + 4.8f * s, cy - 1.5f * s);
            g.DrawLine(&p, cx - 3.8f * s, cy + 2.2f * s, cx + 3.8f * s, cy + 2.2f * s);
        } else if (tabIdx == 2) {
            // Folder / Output icon
            PointF pts[6] = {
                PointF(cx - 7.5f * s, cy - 5.5f * s),
                PointF(cx - 2.0f * s, cy - 5.5f * s),
                PointF(cx - 0.2f * s, cy - 3.2f * s),
                PointF(cx + 7.5f * s, cy - 3.2f * s),
                PointF(cx + 7.5f * s, cy + 5.8f * s),
                PointF(cx - 7.5f * s, cy + 5.8f * s)
            };
            g.DrawPolygon(&p, pts, 6);
        } else {
            // Sliders / Annotation defaults icon
            g.DrawLine(&p, cx - 7.2f * s, cy - 4.0f * s, cx + 7.2f * s, cy - 4.0f * s);
            g.DrawLine(&p, cx - 7.2f * s, cy + 0.2f * s, cx + 7.2f * s, cy + 0.2f * s);
            g.DrawLine(&p, cx - 7.2f * s, cy + 4.4f * s, cx + 7.2f * s, cy + 4.4f * s);
            SolidBrush dot(col);
            g.FillEllipse(&dot, cx - 3.5f * s, cy - 6.0f * s, 4.0f * s, 4.0f * s);
            g.FillEllipse(&dot, cx + 1.2f * s, cy - 1.8f * s, 4.0f * s, 4.0f * s);
            g.FillEllipse(&dot, cx - 1.8f * s, cy + 2.4f * s, 4.0f * s, 4.0f * s);
        }
    }

    void DrawCard(Gdiplus::Graphics& g, const RECT& r, bool accentBorder = false) const {
        using namespace Gdiplus;
        REAL x = static_cast<REAL>(r.left);
        REAL y = static_cast<REAL>(r.top);
        REAL w = static_cast<REAL>(r.right - r.left);
        REAL h = static_cast<REAL>(r.bottom - r.top);
        REAL rad = SF(10.0f);
        SolidBrush bg(Color(255, 33, 36, 44));
        FillRoundedRectangle(g, &bg, x, y, w, h, rad);
        Pen rim(accentBorder ? Color(180, 0, 174, 255) : Color(255, 47, 51, 63), 1.0f);
        DrawRoundedRectangle(g, &rim, x, y, w, h, rad);
    }

    void DrawToggleSwitch(Gdiplus::Graphics& g, int rightEdge, int centerY, float animT, bool hover) const {
        using namespace Gdiplus;
        REAL tw = SF(42.0f);
        REAL th = SF(22.0f);
        REAL x = static_cast<REAL>(rightEdge) - tw;
        REAL y = static_cast<REAL>(centerY) - th * 0.5f;

        Color offBg = hover ? Color(255, 72, 77, 92) : Color(255, 58, 62, 74);
        Color onBg  = hover ? Color(255, 24, 188, 255) : Color(255, 0, 168, 245);
        SolidBrush track(LerpColor(offBg, onBg, animT));
        FillRoundedRectangle(g, &track, x, y, tw, th, th * 0.5f);

        REAL pad = SF(3.0f);
        REAL knobD = th - pad * 2.0f;
        REAL knobX = x + pad + (tw - knobD - pad * 2.0f) * animT;
        REAL knobY = y + pad;
        SolidBrush shadow(Color(55, 0, 0, 0));
        g.FillEllipse(&shadow, knobX, knobY + 1.0f, knobD, knobD);
        SolidBrush knob(Color(255, 250, 252, 255));
        g.FillEllipse(&knob, knobX, knobY, knobD, knobD);
    }

    void DrawToggleRow(Gdiplus::Graphics& g, const RECT& r, const wchar_t* title, const wchar_t* desc,
                       float animT, bool hover, bool roundTop, bool roundBottom) const {
        using namespace Gdiplus;
        if (hover) {
            SolidBrush hb(Color(255, 39, 43, 53));
            REAL rad = (roundTop && roundBottom) ? SF(10.0f) : SF(6.0f);
            FillRoundedRectangle(g, &hb, static_cast<REAL>(r.left + 1), static_cast<REAL>(r.top + 1),
                                 static_cast<REAL>(r.right - r.left - 2), static_cast<REAL>(r.bottom - r.top - 2), rad);
        }

        Font* fTitle = FontCache::Instance().Get(L"Microsoft YaHei", SF(13.5f), FontStyleRegular, UnitPixel);
        Font* fDesc  = FontCache::Instance().Get(L"Microsoft YaHei", SF(11.5f), FontStyleRegular, UnitPixel);
        SolidBrush cTitle(Color(255, 238, 241, 248));
        SolidBrush cDesc(Color(255, 140, 147, 166));

        REAL tx = static_cast<REAL>(r.left + S(16));
        REAL tw = static_cast<REAL>((r.right - r.left) - S(84));
        int cy = (r.top + r.bottom) / 2;

        StringFormat sf;
        sf.SetTrimming(StringTrimmingEllipsisCharacter);
        sf.SetFormatFlags(StringFormatFlagsNoWrap);
        g.DrawString(title, -1, fTitle, RectF(tx, static_cast<REAL>(cy - S(19)), tw, SF(20.0f)), &sf, &cTitle);
        g.DrawString(desc, -1, fDesc, RectF(tx, static_cast<REAL>(cy + S(2)), tw, SF(18.0f)), &sf, &cDesc);

        DrawToggleSwitch(g, r.right - S(16), cy, animT, hover);
    }

    void DrawButton(Gdiplus::Graphics& g, const RECT& r, const wchar_t* label,
                    Gdiplus::Color fill, Gdiplus::Color border, Gdiplus::Color textCol,
                    float fontSizePx = 12.5f, bool bold = false, float radiusPx = 7.0f) const {
        using namespace Gdiplus;
        REAL x = static_cast<REAL>(r.left);
        REAL y = static_cast<REAL>(r.top);
        REAL w = static_cast<REAL>(r.right - r.left);
        REAL h = static_cast<REAL>(r.bottom - r.top);
        REAL rad = SF(radiusPx);

        SolidBrush bg(fill);
        FillRoundedRectangle(g, &bg, x, y, w, h, rad);
        if (border.GetA() > 0) {
            Pen rim(border, 1.0f);
            DrawRoundedRectangle(g, &rim, x, y, w, h, rad);
        }

        Font* f = FontCache::Instance().Get(L"Microsoft YaHei", SF(fontSizePx),
                                            bold ? FontStyleBold : FontStyleRegular, UnitPixel);
        StringFormat sf;
        sf.SetAlignment(StringAlignmentCenter);
        sf.SetLineAlignment(StringAlignmentCenter);
        SolidBrush fg(textCol);
        g.DrawString(label, -1, f, RectF(x, y, w, h), &sf, &fg);
    }

    void DrawSlider(Gdiplus::Graphics& g, const RECT& track, int val, int minV, int maxV,
                    bool active, bool hover) const {
        using namespace Gdiplus;
        REAL x = static_cast<REAL>(track.left);
        REAL y = static_cast<REAL>(track.top);
        REAL w = static_cast<REAL>(track.right - track.left);
        REAL h = static_cast<REAL>(std::max(4L, track.bottom - track.top));
        REAL cy = y + h * 0.5f;

        SolidBrush bg(Color(255, 52, 56, 68));
        FillRoundedRectangle(g, &bg, x, y, w, h, h * 0.5f);

        float t = (maxV > minV) ? static_cast<float>(val - minV) / static_cast<float>(maxV - minV) : 0.0f;
        t = std::max(0.0f, std::min(1.0f, t));
        REAL fillW = std::max(h, w * t);
        SolidBrush fg(Color(255, 0, 174, 255));
        FillRoundedRectangle(g, &fg, x, y, fillW, h, h * 0.5f);

        REAL thumbX = x + w * t;
        REAL thumbR = SF(active ? 8.5f : (hover ? 7.5f : 6.8f));
        if (active || hover) {
            SolidBrush glow(Color(60, 0, 174, 255));
            g.FillEllipse(&glow, thumbX - thumbR - SF(3.0f), cy - thumbR - SF(3.0f),
                          (thumbR + SF(3.0f)) * 2.0f, (thumbR + SF(3.0f)) * 2.0f);
        }
        SolidBrush thumbFill(Color(255, 250, 252, 255));
        g.FillEllipse(&thumbFill, thumbX - thumbR, cy - thumbR, thumbR * 2.0f, thumbR * 2.0f);
        Pen thumbRim(Color(255, 0, 174, 255), SF(2.0f));
        g.DrawEllipse(&thumbRim, thumbX - thumbR, cy - thumbR, thumbR * 2.0f, thumbR * 2.0f);
    }

    // ---------- Tab Painters ----------

    void PaintTabGeneral(Gdiplus::Graphics& g) const {
        using namespace Gdiplus;
        Font* fTitle = FontCache::Instance().Get(L"Microsoft YaHei", SF(13.5f), FontStyleRegular, UnitPixel);
        Font* fDesc  = FontCache::Instance().Get(L"Microsoft YaHei", SF(11.5f), FontStyleRegular, UnitPixel);
        Font* fBold  = FontCache::Instance().Get(L"Microsoft YaHei", SF(12.5f), FontStyleBold, UnitPixel);
        SolidBrush cTitle(Color(255, 238, 241, 248));
        SolidBrush cDesc(Color(255, 140, 147, 166));

        // Card 1: Capture Mode Segmented Control
        RECT c1 = RectGenCardMode();
        DrawCard(g, c1);
        g.DrawString(L"默认截图选区方式", -1, fTitle,
                     RectF(static_cast<REAL>(c1.left + S(16)), static_cast<REAL>(c1.top + S(12)),
                           static_cast<REAL>(c1.right - c1.left - S(32)), SF(20.0f)), nullptr, &cTitle);
        g.DrawString(L"按下热键进入截图时，选择自动识别窗口边缘还是自由框选区域", -1, fDesc,
                     RectF(static_cast<REAL>(c1.left + S(16)), static_cast<REAL>(c1.top + S(32)),
                           static_cast<REAL>(c1.right - c1.left - S(32)), SF(18.0f)), nullptr, &cDesc);

        RECT segBox = RectSegModeBox();
        SolidBrush wellBg(Color(255, 22, 24, 30));
        FillRoundedRectangle(g, &wellBg, static_cast<REAL>(segBox.left), static_cast<REAL>(segBox.top),
                             static_cast<REAL>(segBox.right - segBox.left), static_cast<REAL>(segBox.bottom - segBox.top),
                             SF(8.0f));
        Pen wellRim(Color(255, 42, 46, 56), 1.0f);
        DrawRoundedRectangle(g, &wellRim, static_cast<REAL>(segBox.left), static_cast<REAL>(segBox.top),
                             static_cast<REAL>(segBox.right - segBox.left), static_cast<REAL>(segBox.bottom - segBox.top),
                             SF(8.0f));

        auto drawSeg = [&](const RECT& r, const wchar_t* lbl, bool active, bool hov) {
            Color fill = active ? Color(255, 0, 148, 224)
                                : (hov ? Color(255, 42, 46, 58) : Color(0, 0, 0, 0));
            Color rim  = active ? Color(255, 56, 194, 255) : Color(0, 0, 0, 0);
            Color fg   = active ? Color(255, 255, 255, 255)
                                : (hov ? Color(255, 232, 236, 246) : Color(255, 162, 168, 184));
            DrawButton(g, r, lbl, fill, rim, fg, 12.5f, active, 6.0f);
        };
        drawSeg(RectSegModeWin(), L"窗口智能探测（推荐）", windowMode, hovered == HitId::SegModeWindow);
        drawSeg(RectSegModeReg(), L"自由区域框选", !windowMode, hovered == HitId::SegModeRegion);

        // Card 2: System & Notification Switches
        RECT c2 = RectGenCardSys();
        DrawCard(g, c2);
        DrawToggleRow(g, RectRowAutostart(),
                      L"开机自动启动",
                      L"登录 Windows 时自动在系统托盘静默运行，随时待命",
                      animAutostart, hovered == HitId::ToggleAutostart, true, false);
        Pen div(Color(255, 45, 49, 60), 1.0f);
        g.DrawLine(&div, static_cast<INT>(c2.left + S(16)), static_cast<INT>(c2.top + S(66)),
                   static_cast<INT>(c2.right - S(16)), static_cast<INT>(c2.top + S(66)));
        DrawToggleRow(g, RectRowNotify(),
                      L"截图完成托盘通知",
                      L"复制或保存截图后在系统右下角显示轻量完成提示",
                      animNotification, hovered == HitId::ToggleNotification, false, true);

        // Card 3: Quick Feature Guide
        RECT c3 = RectGenCardTips();
        SolidBrush tipBg(Color(255, 26, 33, 44));
        FillRoundedRectangle(g, &tipBg, static_cast<REAL>(c3.left), static_cast<REAL>(c3.top),
                             static_cast<REAL>(c3.right - c3.left), static_cast<REAL>(c3.bottom - c3.top), SF(10.0f));
        Pen tipRim(Color(110, 0, 174, 255), 1.0f);
        DrawRoundedRectangle(g, &tipRim, static_cast<REAL>(c3.left), static_cast<REAL>(c3.top),
                             static_cast<REAL>(c3.right - c3.left), static_cast<REAL>(c3.bottom - c3.top), SF(10.0f));

        SolidBrush accentTxt(Color(255, 72, 200, 255));
        g.DrawString(L"效率技巧", -1, fBold,
                     RectF(static_cast<REAL>(c3.left + S(16)), static_cast<REAL>(c3.top + S(12)),
                           SF(160.0f), SF(20.0f)), nullptr, &accentTxt);

        const wchar_t* tips[3] = {
            L"框选前按 C 键可直接复制放大镜中心像素的 #RRGGBB 色值",
            L"选定区域后按 L 启动滚动长截屏（支持自动滚动与双粘性栏过滤）",
            L"按 T 可将当前截图或长截屏置顶贴图到屏幕，滚轮缩放 / Ctrl+滚轮调透明"
        };
        SolidBrush dotBrush(Color(255, 0, 184, 255));
        SolidBrush tipTxt(Color(255, 198, 206, 222));
        for (int i = 0; i < 3; ++i) {
            REAL ty = static_cast<REAL>(c3.top + S(40) + i * S(24));
            g.FillEllipse(&dotBrush, static_cast<REAL>(c3.left + S(17)), ty + SF(6.0f), SF(4.5f), SF(4.5f));
            g.DrawString(tips[i], -1, fDesc,
                         RectF(static_cast<REAL>(c3.left + S(29)), ty,
                               static_cast<REAL>(c3.right - c3.left - S(44)), SF(20.0f)), nullptr, &tipTxt);
        }
    }

    void PaintTabHotkey(Gdiplus::Graphics& g) const {
        using namespace Gdiplus;
        Font* fTitle = FontCache::Instance().Get(L"Microsoft YaHei", SF(13.5f), FontStyleRegular, UnitPixel);
        Font* fDesc  = FontCache::Instance().Get(L"Microsoft YaHei", SF(11.5f), FontStyleRegular, UnitPixel);
        Font* fKey   = FontCache::Instance().Get(L"Segoe UI", SF(13.5f), FontStyleBold, UnitPixel);
        Font* fSmallKey = FontCache::Instance().Get(L"Microsoft YaHei", SF(10.5f), FontStyleBold, UnitPixel);
        SolidBrush cTitle(Color(255, 238, 241, 248));
        SolidBrush cDesc(Color(255, 140, 147, 166));

        // Card 1: Hotkey Recorder + Keycaps + Presets
        RECT c1 = RectHkCardMain();
        DrawCard(g, c1, isRecording);
        g.DrawString(L"全局截图触发快捷键", -1, fTitle,
                     RectF(static_cast<REAL>(c1.left + S(16)), static_cast<REAL>(c1.top + S(16)),
                           SF(220.0f), SF(22.0f)), nullptr, &cTitle);

        RECT rRec = RectBtnRecord();
        if (isRecording) {
            DrawButton(g, rRec, L"取消录制 (Esc)",
                       hovered == HitId::BtnRecord ? Color(255, 196, 68, 74) : Color(255, 152, 52, 58),
                       Color(255, 230, 96, 102), Color(255, 255, 255, 255), 11.5f, true, 6.0f);
        } else {
            DrawButton(g, rRec, L"录制快捷键",
                       hovered == HitId::BtnRecord ? Color(255, 0, 174, 255) : Color(255, 46, 56, 72),
                       hovered == HitId::BtnRecord ? Color(255, 92, 212, 255) : Color(255, 68, 82, 104),
                       Color(255, 255, 255, 255), 12.0f, true, 6.0f);
        }

        // Tactile Keycap Stage
        RECT stg = RectHkStage();
        SolidBrush stgBg(isRecording ? Color(255, 20, 32, 46)
                                     : (hovered == HitId::HotkeyStage ? Color(255, 26, 29, 36) : Color(255, 21, 23, 29)));
        FillRoundedRectangle(g, &stgBg, static_cast<REAL>(stg.left), static_cast<REAL>(stg.top),
                             static_cast<REAL>(stg.right - stg.left), static_cast<REAL>(stg.bottom - stg.top), SF(8.0f));

        Color stgRimCol(255, 50, 54, 66);
        if (isRecording) {
            float phase = 0.5f + 0.5f * std::sin(static_cast<float>(GetTickCount() - pulseTick) * 0.008f);
            stgRimCol = LerpColor(Color(255, 0, 130, 210), Color(255, 76, 220, 255), phase);
        } else if (hovered == HitId::HotkeyStage) {
            stgRimCol = Color(200, 0, 174, 255);
        }
        Pen stgRim(stgRimCol, isRecording ? SF(1.8f) : 1.0f);
        DrawRoundedRectangle(g, &stgRim, static_cast<REAL>(stg.left), static_cast<REAL>(stg.top),
                             static_cast<REAL>(stg.right - stg.left), static_cast<REAL>(stg.bottom - stg.top), SF(8.0f));

        StringFormat sfC;
        sfC.SetAlignment(StringAlignmentCenter);
        sfC.SetLineAlignment(StringAlignmentCenter);

        if (isRecording) {
            std::wstring prompt = liveModPreview.empty()
                ? L"请按下键盘组合键或鼠标侧键（Mouse4 / Mouse5）..."
                : (L"已按住修饰键:  " + liveModPreview + L" 请继续按主键...");
            SolidBrush cyanTxt(Color(255, 92, 216, 255));
            g.DrawString(prompt.c_str(), -1, fTitle,
                         RectF(static_cast<REAL>(stg.left + S(12)), static_cast<REAL>(stg.top),
                               static_cast<REAL>(stg.right - stg.left - S(24)),
                               static_cast<REAL>(stg.bottom - stg.top)),
                         &sfC, &cyanTxt);
        } else {
            auto tokens = SplitKeycapTokens(recordedHotkey);
            std::vector<float> capWidths(tokens.size(), 0.0f);
            float plusW = SF(20.0f);
            float totalW = 0.0f;
            for (size_t i = 0; i < tokens.size(); ++i) {
                RectF tb;
                g.MeasureString(tokens[i].c_str(), -1, fKey, PointF(0, 0), &tb);
                capWidths[i] = std::max(SF(36.0f), tb.Width + SF(24.0f));
                totalW += capWidths[i];
                if (i + 1 < tokens.size()) totalW += plusW;
            }
            float curX = stg.left + ((stg.right - stg.left) - totalW) * 0.5f;
            float capH = SF(32.0f);
            float capY = stg.top + ((stg.bottom - stg.top) - capH) * 0.5f;
            SolidBrush capShadow(Color(110, 0, 0, 0));
            SolidBrush capFace(Color(255, 48, 53, 66));
            Pen capEdge(Color(255, 84, 92, 112), 1.0f);
            SolidBrush whiteTxt(Color(255, 248, 250, 255));
            SolidBrush plusTxt(Color(255, 130, 138, 156));

            for (size_t i = 0; i < tokens.size(); ++i) {
                // 3D tactile keycap base shadow + top face
                FillRoundedRectangle(g, &capShadow, curX, capY + SF(2.5f), capWidths[i], capH, SF(6.0f));
                FillRoundedRectangle(g, &capFace, curX, capY, capWidths[i], capH, SF(6.0f));
                DrawRoundedRectangle(g, &capEdge, curX, capY, capWidths[i], capH, SF(6.0f));
                g.DrawString(tokens[i].c_str(), -1, fKey, RectF(curX, capY, capWidths[i], capH), &sfC, &whiteTxt);
                curX += capWidths[i];
                if (i + 1 < tokens.size()) {
                    g.DrawString(L"+", -1, fKey, RectF(curX, capY, plusW, capH), &sfC, &plusTxt);
                    curX += plusW;
                }
            }
        }

        // Preset shortcut chips
        g.DrawString(L"快捷预设", -1, fDesc,
                     RectF(static_cast<REAL>(c1.left + S(16)), static_cast<REAL>(S(182)),
                           SF(56.0f), SF(20.0f)), nullptr, &cDesc);
        const wchar_t* presetLabels[4] = { L"Mouse4", L"Ctrl+Shift+A", L"F1", L"PrintScreen" };
        HitId presetHits[4] = { HitId::PresetMouse4, HitId::PresetCtrlShiftA, HitId::PresetF1, HitId::PresetPrtSc };
        bool presetMatch[4] = {
            (recordedHotkey.type == L"mouse" && recordedHotkey.keys.empty() && recordedHotkey.mouse_button == L"x1"),
            (recordedHotkey.type == L"keyboard" && recordedHotkey.keys == std::vector<std::wstring>{ L"ctrl", L"shift", L"a" }),
            (recordedHotkey.type == L"keyboard" && recordedHotkey.keys == std::vector<std::wstring>{ L"f1" }),
            (recordedHotkey.type == L"keyboard" && recordedHotkey.keys == std::vector<std::wstring>{ L"print_screen" })
        };
        for (int i = 0; i < 4; ++i) {
            bool isHov = (hovered == presetHits[i]);
            bool isSel = presetMatch[i];
            Color fill = isSel ? Color(255, 24, 52, 74)
                               : (isHov ? Color(255, 48, 56, 70) : Color(255, 38, 42, 52));
            Color rim  = (isSel || isHov) ? Color(220, 0, 174, 255) : Color(255, 58, 63, 76);
            Color fg   = isSel ? Color(255, 110, 220, 255)
                               : (isHov ? Color(255, 255, 255, 255) : Color(255, 198, 204, 218));
            DrawButton(g, RectPresetPill(i), presetLabels[i], fill, rim, fg, 11.0f, isSel, 6.0f);
        }

        // Card 2: Suppress Toggle
        RECT c2 = RectHkCardSuppress();
        DrawCard(g, c2);
        DrawToggleRow(g, c2,
                      L"阻止其他应用接收此快捷键",
                      L"触发截图时吞掉原始事件，避免鼠标侧键引发浏览器后退",
                      animSuppress, hovered == HitId::ToggleSuppress, true, true);

        // Card 3: Built-in Shortcuts Reference
        RECT c3 = RectHkCardCheat();
        DrawCard(g, c3);
        Font* fSec = FontCache::Instance().Get(L"Microsoft YaHei", SF(12.0f), FontStyleBold, UnitPixel);
        SolidBrush cSec(Color(255, 165, 172, 190));
        g.DrawString(L"截图界面内置快捷键速查", -1, fSec,
                     RectF(static_cast<REAL>(c3.left + S(16)), static_cast<REAL>(c3.top + S(11)),
                           SF(220.0f), SF(18.0f)), nullptr, &cSec);

        struct ShortcutRow { const wchar_t* key; const wchar_t* desc; };
        const ShortcutRow rows[8] = {
            { L"1 ~ 8",   L"切换标注工具" },
            { L"L",       L"启动滚动长截屏" },
            { L"T",       L"置顶贴图到屏幕" },
            { L"C",       L"复制放大镜色值" },
            { L"Shift",   L"锁定正圆 / 直线" },
            { L"方向键",   L"1px 精调选区" },
            { L"Ctrl+Z/Y",L"多步撤销 / 重做" },
            { L"Enter",   L"确认复制并完成" }
        };
        int colW = (c3.right - c3.left - S(32)) / 2;
        SolidBrush badgeBg(Color(255, 44, 48, 60));
        SolidBrush badgeFg(Color(255, 224, 232, 246));
        SolidBrush descFg(Color(255, 152, 158, 174));

        for (int i = 0; i < 8; ++i) {
            int col = i % 2;
            int row = i / 2;
            int rx = c3.left + S(16) + col * colW;
            int ry = c3.top + S(36) + row * S(24);
            REAL bw = SF(66.0f);
            REAL bh = SF(19.0f);
            FillRoundedRectangle(g, &badgeBg, static_cast<REAL>(rx), static_cast<REAL>(ry), bw, bh, SF(4.0f));
            g.DrawString(rows[i].key, -1, fSmallKey, RectF(static_cast<REAL>(rx), static_cast<REAL>(ry), bw, bh), &sfC, &badgeFg);
            g.DrawString(rows[i].desc, -1, fDesc,
                         RectF(static_cast<REAL>(rx) + bw + SF(8.0f), static_cast<REAL>(ry + S(1)),
                               static_cast<REAL>(colW) - bw - SF(14.0f), bh),
                         nullptr, &descFg);
        }
    }

    void PaintTabOutput(Gdiplus::Graphics& g) const {
        using namespace Gdiplus;
        Font* fTitle = FontCache::Instance().Get(L"Microsoft YaHei", SF(13.5f), FontStyleRegular, UnitPixel);
        Font* fDesc  = FontCache::Instance().Get(L"Microsoft YaHei", SF(11.5f), FontStyleRegular, UnitPixel);
        Font* fMono  = FontCache::Instance().Get(L"Consolas", SF(12.0f), FontStyleRegular, UnitPixel);
        SolidBrush cTitle(Color(255, 238, 241, 248));
        SolidBrush cDesc(Color(255, 140, 147, 166));

        // Card 1: Clipboard toggle
        RECT c1 = RectOutCardClip();
        DrawCard(g, c1);
        DrawToggleRow(g, c1,
                      L"截图后自动复制到剪贴板",
                      L"同时写入 24 位无损 DIB 与标准 PNG，兼容微信 / Office / 浏览器",
                      animClipboard, hovered == HitId::ToggleClipboard, true, true);

        // Card 2: Save directory card
        RECT c2 = RectOutCardDir();
        DrawCard(g, c2);
        g.DrawString(L"自动保存目录", -1, fTitle,
                     RectF(static_cast<REAL>(c2.left + S(16)), static_cast<REAL>(c2.top + S(14)),
                           SF(240.0f), SF(20.0f)), nullptr, &cTitle);
        g.DrawString(L"设置目录后，每次确认截图将自动按时间戳保存无损 PNG 文件", -1, fDesc,
                     RectF(static_cast<REAL>(c2.left + S(16)), static_cast<REAL>(c2.top + S(35)),
                           static_cast<REAL>(c2.right - c2.left - S(32)), SF(18.0f)), nullptr, &cDesc);

        RECT pBox = RectOutPathBox();
        SolidBrush wellBg(Color(255, 20, 22, 28));
        FillRoundedRectangle(g, &wellBg, static_cast<REAL>(pBox.left), static_cast<REAL>(pBox.top),
                             static_cast<REAL>(pBox.right - pBox.left), static_cast<REAL>(pBox.bottom - pBox.top), SF(7.0f));
        Pen wellRim(Color(255, 48, 52, 64), 1.0f);
        DrawRoundedRectangle(g, &wellRim, static_cast<REAL>(pBox.left), static_cast<REAL>(pBox.top),
                             static_cast<REAL>(pBox.right - pBox.left), static_cast<REAL>(pBox.bottom - pBox.top), SF(7.0f));

        StringFormat sfPath;
        sfPath.SetAlignment(StringAlignmentNear);
        sfPath.SetLineAlignment(StringAlignmentCenter);
        sfPath.SetTrimming(StringTrimmingEllipsisPath);
        sfPath.SetFormatFlags(StringFormatFlagsNoWrap);
        if (saveDirectory.empty()) {
            SolidBrush emptyCol(Color(255, 118, 124, 140));
            g.DrawString(L"未设置（仅复制到剪贴板，或点击工具栏另存为）", -1, fDesc,
                         RectF(static_cast<REAL>(pBox.left + S(12)), static_cast<REAL>(pBox.top),
                               static_cast<REAL>(pBox.right - pBox.left - S(24)),
                               static_cast<REAL>(pBox.bottom - pBox.top)),
                         &sfPath, &emptyCol);
        } else {
            SolidBrush pathCol(Color(255, 226, 234, 248));
            g.DrawString(saveDirectory.c_str(), -1, fMono,
                         RectF(static_cast<REAL>(pBox.left + S(12)), static_cast<REAL>(pBox.top),
                               static_cast<REAL>(pBox.right - pBox.left - S(24)),
                               static_cast<REAL>(pBox.bottom - pBox.top)),
                         &sfPath, &pathCol);
        }

        bool hasDir = !saveDirectory.empty();
        DrawButton(g, RectBtnChooseDir(), L"选择保存目录...",
                   hovered == HitId::BtnChooseDir ? Color(255, 0, 174, 255) : Color(255, 44, 58, 76),
                   hovered == HitId::BtnChooseDir ? Color(255, 92, 212, 255) : Color(255, 64, 84, 110),
                   Color(255, 255, 255, 255), 12.0f, true, 7.0f);

        DrawButton(g, RectBtnOpenDir(), L"打开文件夹",
                   !hasDir ? Color(255, 36, 39, 47)
                           : (hovered == HitId::BtnOpenDir ? Color(255, 56, 61, 74) : Color(255, 45, 49, 60)),
                   !hasDir ? Color(255, 48, 52, 62) : Color(255, 68, 74, 90),
                   !hasDir ? Color(255, 102, 108, 122) : Color(255, 232, 236, 246), 12.0f, false, 7.0f);

        DrawButton(g, RectBtnClearDir(), L"清空",
                   !hasDir ? Color(255, 36, 39, 47)
                           : (hovered == HitId::BtnClearDir ? Color(255, 176, 58, 64) : Color(255, 68, 44, 49)),
                   !hasDir ? Color(255, 48, 52, 62) : Color(255, 126, 64, 70),
                   !hasDir ? Color(255, 102, 108, 122) : Color(255, 255, 230, 232), 12.0f, false, 7.0f);

        // Card 3: Current output policy summary
        RECT c3 = RectOutCardSummary();
        SolidBrush sumBg(Color(255, 26, 33, 44));
        FillRoundedRectangle(g, &sumBg, static_cast<REAL>(c3.left), static_cast<REAL>(c3.top),
                             static_cast<REAL>(c3.right - c3.left), static_cast<REAL>(c3.bottom - c3.top), SF(10.0f));
        Pen sumRim(Color(110, 0, 174, 255), 1.0f);
        DrawRoundedRectangle(g, &sumRim, static_cast<REAL>(c3.left), static_cast<REAL>(c3.top),
                             static_cast<REAL>(c3.right - c3.left), static_cast<REAL>(c3.bottom - c3.top), SF(10.0f));

        Font* fBold = FontCache::Instance().Get(L"Microsoft YaHei", SF(12.0f), FontStyleBold, UnitPixel);
        SolidBrush accentTxt(Color(255, 72, 200, 255));
        g.DrawString(L"当前输出策略预览", -1, fBold,
                     RectF(static_cast<REAL>(c3.left + S(16)), static_cast<REAL>(c3.top + S(13)),
                           SF(200.0f), SF(18.0f)), nullptr, &accentTxt);

        std::wstring summary;
        if (clipboard && hasDir) {
            summary = L"确认截图时：同时复制到剪贴板，并自动保存 PNG 到所选目录。";
        } else if (hasDir) {
            summary = L"确认截图时：自动保存 PNG 到所选目录（不写入剪贴板）。";
        } else {
            summary = L"确认截图时：直接复制到剪贴板（可通过工具栏或 Ctrl+S 手动另存）。";
        }
        SolidBrush sumTxt(Color(255, 205, 212, 226));
        g.DrawString(summary.c_str(), -1, fDesc,
                     RectF(static_cast<REAL>(c3.left + S(16)), static_cast<REAL>(c3.top + S(38)),
                           static_cast<REAL>(c3.right - c3.left - S(32)), SF(20.0f)), nullptr, &sumTxt);
        g.DrawString(L"命名示例: SnapCapture_YYYYMMDD_HHMMSS.png", -1, fMono,
                     RectF(static_cast<REAL>(c3.left + S(16)), static_cast<REAL>(c3.top + S(63)),
                           static_cast<REAL>(c3.right - c3.left - S(32)), SF(18.0f)), nullptr, &cDesc);
    }

    void PaintTabAnnotation(Gdiplus::Graphics& g) const {
        using namespace Gdiplus;
        Font* fTitle = FontCache::Instance().Get(L"Microsoft YaHei", SF(13.5f), FontStyleRegular, UnitPixel);
        Font* fDesc  = FontCache::Instance().Get(L"Microsoft YaHei", SF(11.5f), FontStyleRegular, UnitPixel);
        Font* fVal   = FontCache::Instance().Get(L"Segoe UI", SF(12.5f), FontStyleBold, UnitPixel);
        SolidBrush cTitle(Color(255, 238, 241, 248));
        SolidBrush cDesc(Color(255, 140, 147, 166));
        SolidBrush cVal(Color(255, 72, 200, 255));

        // Card 1: Rectangle Round Radius + Live Preview Box
        RECT c1 = RectAnnCardRound();
        DrawCard(g, c1);
        g.DrawString(L"矩形默认圆角半径", -1, fTitle,
                     RectF(static_cast<REAL>(c1.left + S(16)), static_cast<REAL>(c1.top + S(14)),
                           SF(200.0f), SF(20.0f)), nullptr, &cTitle);
        g.DrawString(L"绘制矩形标注时的默认圆角大小（0 表示直角矩形）", -1, fDesc,
                     RectF(static_cast<REAL>(c1.left + S(16)), static_cast<REAL>(c1.top + S(35)),
                           SF(310.0f), SF(18.0f)), nullptr, &cDesc);

        // Live rounded-rectangle visual preview on top-right
        REAL prevSz = SF(42.0f);
        REAL prevX = static_cast<REAL>(c1.right - S(18)) - prevSz;
        REAL prevY = static_cast<REAL>(c1.top + S(20));
        Pen prevPen(Color(255, 0, 174, 255), SF(2.2f));
        DrawRoundedRectangle(g, &prevPen, prevX, prevY, prevSz, prevSz,
                             std::min(prevSz * 0.48f, SF(static_cast<float>(roundRadius) * 0.7f)));

        RECT rTrk = RectAnnRoundTrack();
        DrawSlider(g, rTrk, roundRadius, kRoundRadiusMin, kRoundRadiusMax,
                   draggingSlider == 1, hovered == HitId::SliderRound);

        std::wstring roundValStr = std::to_wstring(roundRadius) + L" px";
        StringFormat sfC;
        sfC.SetAlignment(StringAlignmentCenter);
        sfC.SetLineAlignment(StringAlignmentCenter);
        g.DrawString(roundValStr.c_str(), -1, fVal,
                     RectF(prevX - SF(6.0f), prevY + prevSz + SF(5.0f), prevSz + SF(12.0f), SF(18.0f)), &sfC, &cVal);

        // Card 2: Mosaic Style + Block Size + Brush Size
        RECT c2 = RectAnnCardMosaic();
        DrawCard(g, c2);
        g.DrawString(L"马赛克默认风格", -1, fTitle,
                     RectF(static_cast<REAL>(c2.left + S(16)), static_cast<REAL>(c2.top + S(16)),
                           SF(160.0f), SF(20.0f)), nullptr, &cTitle);
        g.DrawString(L"选择像素块遮挡或平滑高斯模糊", -1, fDesc,
                     RectF(static_cast<REAL>(c2.left + S(16)), static_cast<REAL>(c2.top + S(37)),
                           SF(200.0f), SF(18.0f)), nullptr, &cDesc);

        RECT mSeg = RectSegMosaicBox();
        SolidBrush wellBg(Color(255, 22, 24, 30));
        FillRoundedRectangle(g, &wellBg, static_cast<REAL>(mSeg.left), static_cast<REAL>(mSeg.top),
                             static_cast<REAL>(mSeg.right - mSeg.left), static_cast<REAL>(mSeg.bottom - mSeg.top), SF(7.0f));
        auto drawMSeg = [&](const RECT& r, const wchar_t* lbl, bool active, bool hov) {
            Color fill = active ? Color(255, 0, 148, 224)
                                : (hov ? Color(255, 42, 46, 58) : Color(0, 0, 0, 0));
            Color fg = active ? Color(255, 255, 255, 255) : Color(255, 170, 176, 192);
            DrawButton(g, r, lbl, fill, Color(0, 0, 0, 0), fg, 11.5f, active, 5.0f);
        };
        drawMSeg(RectSegMosPixel(), L"像素马赛克", mosaicStyle == 0, hovered == HitId::SegMosaicPixel);
        drawMSeg(RectSegMosBlur(),  L"高斯模糊",   mosaicStyle == 1, hovered == HitId::SegMosaicBlur);

        Pen div(Color(255, 45, 49, 60), 1.0f);
        g.DrawLine(&div, static_cast<INT>(c2.left + S(16)), static_cast<INT>(c2.top + S(68)),
                   static_cast<INT>(c2.right - S(16)), static_cast<INT>(c2.top + S(68)));

        // Block intensity slider
        g.DrawString(L"遮挡强度（像素块 / 模糊半径）", -1, fTitle,
                     RectF(static_cast<REAL>(c2.left + S(16)), static_cast<REAL>(c2.top + S(80)),
                           SF(280.0f), SF(20.0f)), nullptr, &cTitle);
        RECT bTrk = RectAnnBlockTrack();
        DrawSlider(g, bTrk, mosaicBlock, kMosaicBlockMin, kMosaicBlockMax,
                   draggingSlider == 2, hovered == HitId::SliderMosaicBlock);
        std::wstring blkStr = std::to_wstring(mosaicBlock) + L" px";
        g.DrawString(blkStr.c_str(), -1, fVal,
                     RectF(static_cast<REAL>(bTrk.right + S(10)), static_cast<REAL>(bTrk.top - S(9)),
                           SF(52.0f), SF(22.0f)), &sfC, &cVal);

        // Brush size slider
        g.DrawString(L"涂抹笔刷粗细", -1, fTitle,
                     RectF(static_cast<REAL>(c2.left + S(16)), static_cast<REAL>(c2.top + S(156)),
                           SF(200.0f), SF(20.0f)), nullptr, &cTitle);
        RECT brTrk = RectAnnBrushTrack();
        DrawSlider(g, brTrk, mosaicBrush, kMosaicBrushMin, kMosaicBrushMax,
                   draggingSlider == 3, hovered == HitId::SliderMosaicBrush);
        std::wstring brStr = std::to_wstring(mosaicBrush) + L" px";
        g.DrawString(brStr.c_str(), -1, fVal,
                     RectF(static_cast<REAL>(brTrk.right + S(10)), static_cast<REAL>(brTrk.top - S(9)),
                           SF(52.0f), SF(22.0f)), &sfC, &cVal);

        g.DrawString(L"注：上述参数将作为每次截图的默认初始值，标注过程中仍可在属性栏即时微调", -1, fDesc,
                     RectF(static_cast<REAL>(c2.left + S(16)), static_cast<REAL>(c2.bottom + S(12)),
                           static_cast<REAL>(c2.right - c2.left - S(32)), SF(20.0f)), nullptr, &cDesc);
    }

    // ---------- Master Frame Renderer ----------

    void Paint(HDC hdc) {
        if (winW <= 0 || winH <= 0) return;
        if (!memDC || memW != winW || memH != winH) {
            ReleaseBuffer();
            memDC = CreateCompatibleDC(hdc);
            memBmp = CreateCompatibleBitmap(hdc, winW, winH);
            if (!memDC || !memBmp) {
                ReleaseBuffer();
                return;
            }
            oldMemBmp = SelectObject(memDC, memBmp);
            memW = winW;
            memH = winH;
        }

        {
            using namespace Gdiplus;
            Graphics g(memDC);
            g.SetSmoothingMode(SmoothingModeAntiAlias);
            g.SetTextRenderingHint(TextRenderingHintClearTypeGridFit);

            int sbW = SidebarW();

            // 1. Two-tone obsidian backgrounds (sidebar + main canvas)
            SolidBrush mainBg(Color(255, 25, 27, 32));
            g.FillRectangle(&mainBg, sbW, 0, winW - sbW, winH);

            SolidBrush sideBg(Color(255, 19, 20, 25));
            g.FillRectangle(&sideBg, 0, 0, sbW, winH);

            // Subtle sidebar vertical hairline divider
            Pen vDiv(Color(255, 40, 44, 54), 1.0f);
            g.DrawLine(&vDiv, sbW, 0, sbW, winH);

            // 2. Sidebar Brand Lockup
            DrawBrandCamera(g, SF(18.0f), SF(20.0f), SF(30.0f));
            Font* fBrand = FontCache::Instance().Get(L"Segoe UI", SF(15.5f), FontStyleBold, UnitPixel);
            Font* fSub   = FontCache::Instance().Get(L"Microsoft YaHei", SF(11.0f), FontStyleRegular, UnitPixel);
            SolidBrush white(Color(255, 245, 247, 252));
            SolidBrush muted(Color(255, 134, 140, 158));
            g.DrawString(L"SnapCapture", -1, fBrand, RectF(SF(55.0f), SF(18.0f), SF(122.0f), SF(20.0f)), nullptr, &white);
            g.DrawString(L"设置中心", -1, fSub, RectF(SF(56.0f), SF(38.0f), SF(120.0f), SF(16.0f)), nullptr, &muted);

            // 3. Sidebar Navigation Items
            const wchar_t* navLabels[4] = { L"常规与截图", L"快捷键", L"输出与保存", L"标注默认" };
            HitId navHits[4] = { HitId::NavGeneral, HitId::NavHotkey, HitId::NavOutput, HitId::NavAnnotation };
            Font* fNav = FontCache::Instance().Get(L"Microsoft YaHei", SF(13.0f), FontStyleRegular, UnitPixel);
            Font* fNavAct = FontCache::Instance().Get(L"Microsoft YaHei", SF(13.0f), FontStyleBold, UnitPixel);
            StringFormat sfL;
            sfL.SetAlignment(StringAlignmentNear);
            sfL.SetLineAlignment(StringAlignmentCenter);

            for (int i = 0; i < 4; ++i) {
                RECT nr = RectNav(i);
                bool active = (static_cast<int>(activeTab) == i);
                bool hov = (hovered == navHits[i]);
                if (active) {
                    SolidBrush actBg(Color(255, 34, 42, 56));
                    FillRoundedRectangle(g, &actBg, static_cast<REAL>(nr.left), static_cast<REAL>(nr.top),
                                         static_cast<REAL>(nr.right - nr.left), static_cast<REAL>(nr.bottom - nr.top),
                                         SF(8.0f));
                    // Signature left cyan accent pill indicator
                    SolidBrush bar(Color(255, 0, 174, 255));
                    FillRoundedRectangle(g, &bar, static_cast<REAL>(nr.left + S(2)), static_cast<REAL>(nr.top + S(9)),
                                         SF(3.2f), static_cast<REAL>((nr.bottom - nr.top) - S(18)), SF(2.0f));
                } else if (hov) {
                    SolidBrush hBg(Color(255, 29, 32, 40));
                    FillRoundedRectangle(g, &hBg, static_cast<REAL>(nr.left), static_cast<REAL>(nr.top),
                                         static_cast<REAL>(nr.right - nr.left), static_cast<REAL>(nr.bottom - nr.top),
                                         SF(8.0f));
                }

                Color iconCol = active ? Color(255, 0, 184, 255)
                                       : (hov ? Color(255, 215, 222, 236) : Color(255, 138, 146, 166));
                DrawNavIcon(g, i, static_cast<float>(nr.left + S(22)),
                            static_cast<float>((nr.top + nr.bottom) * 0.5f), iconCol);

                SolidBrush lblBrush(active ? Color(255, 246, 248, 252)
                                           : (hov ? Color(255, 222, 226, 236) : Color(255, 166, 173, 190)));
                g.DrawString(navLabels[i], -1, active ? fNavAct : fNav,
                             RectF(static_cast<REAL>(nr.left + S(40)), static_cast<REAL>(nr.top),
                                   static_cast<REAL>(nr.right - nr.left - S(46)),
                                   static_cast<REAL>(nr.bottom - nr.top)),
                             &sfL, &lblBrush);
            }

            // Sidebar bottom config folder shortcut & version footer
            RECT rCfg = RectOpenConfigDir();
            DrawButton(g, rCfg, L"打开配置目录",
                       hovered == HitId::BtnOpenConfigDir ? Color(255, 34, 38, 48) : Color(255, 25, 27, 34),
                       Color(255, 45, 49, 60),
                       hovered == HitId::BtnOpenConfigDir ? Color(255, 232, 236, 246) : Color(255, 148, 155, 172),
                       11.5f, false, 7.0f);

            StringFormat sfC;
            sfC.SetAlignment(StringAlignmentCenter);
            sfC.SetLineAlignment(StringAlignmentCenter);
            SolidBrush verCol(Color(255, 96, 102, 118));
            g.DrawString(L"v2.1  Win32 Native", -1, fSub,
                         RectF(0.0f, static_cast<REAL>(winH - S(26)), static_cast<REAL>(sbW), SF(18.0f)),
                         &sfC, &verCol);

            // 4. Right Header (Page Title + Custom Window Controls)
            Font* fPage = FontCache::Instance().Get(L"Microsoft YaHei", SF(18.0f), FontStyleBold, UnitPixel);
            g.DrawString(navLabels[static_cast<int>(activeTab)], -1, fPage,
                         RectF(static_cast<REAL>(ContentL()), SF(18.0f), SF(280.0f), SF(28.0f)),
                         nullptr, &white);

            // Minimize button
            RECT rMin = RectBtnMin();
            if (hovered == HitId::BtnMin) {
                SolidBrush mh(Color(255, 44, 48, 58));
                FillRoundedRectangle(g, &mh, static_cast<REAL>(rMin.left), static_cast<REAL>(rMin.top),
                                     static_cast<REAL>(rMin.right - rMin.left), static_cast<REAL>(rMin.bottom - rMin.top),
                                     SF(6.0f));
            }
            Pen minPen(hovered == HitId::BtnMin ? Color(255, 245, 247, 252) : Color(255, 158, 164, 180), SF(1.5f));
            REAL mcx = (rMin.left + rMin.right) * 0.5f;
            REAL mcy = (rMin.top + rMin.bottom) * 0.5f;
            g.DrawLine(&minPen, mcx - SF(5.0f), mcy, mcx + SF(5.0f), mcy);

            // Close button
            RECT rCls = RectBtnClose();
            if (hovered == HitId::BtnClose) {
                SolidBrush ch(Color(255, 214, 66, 74));
                FillRoundedRectangle(g, &ch, static_cast<REAL>(rCls.left), static_cast<REAL>(rCls.top),
                                     static_cast<REAL>(rCls.right - rCls.left), static_cast<REAL>(rCls.bottom - rCls.top),
                                     SF(6.0f));
            }
            Pen clsPen(hovered == HitId::BtnClose ? Color(255, 255, 255, 255) : Color(255, 158, 164, 180), SF(1.6f));
            clsPen.SetStartCap(LineCapRound);
            clsPen.SetEndCap(LineCapRound);
            REAL ccx = (rCls.left + rCls.right) * 0.5f;
            REAL ccy = (rCls.top + rCls.bottom) * 0.5f;
            REAL cr = SF(4.8f);
            g.DrawLine(&clsPen, ccx - cr, ccy - cr, ccx + cr, ccy + cr);
            g.DrawLine(&clsPen, ccx + cr, ccy - cr, ccx - cr, ccy + cr);

            // 5. Active Tab Content
            switch (activeTab) {
                case SettingsTab::General:    PaintTabGeneral(g); break;
                case SettingsTab::Hotkey:     PaintTabHotkey(g); break;
                case SettingsTab::Output:     PaintTabOutput(g); break;
                case SettingsTab::Annotation: PaintTabAnnotation(g); break;
            }

            // 6. Fixed Bottom Action Bar
            int ft = FooterTop();
            SolidBrush footBg(Color(255, 21, 23, 28));
            g.FillRectangle(&footBg, sbW + 1, ft, winW - sbW - 1, winH - ft);
            Pen hDiv(Color(255, 42, 46, 56), 1.0f);
            g.DrawLine(&hDiv, sbW + 1, ft, winW, ft);

            DrawButton(g, RectBtnReset(), L"恢复默认",
                       hovered == HitId::BtnResetDefaults ? Color(255, 42, 46, 58) : Color(0, 0, 0, 0),
                       hovered == HitId::BtnResetDefaults ? Color(255, 64, 70, 86) : Color(255, 48, 52, 64),
                       hovered == HitId::BtnResetDefaults ? Color(255, 235, 238, 246) : Color(255, 148, 154, 170),
                       11.5f, false, 6.0f);

            bool dirty = HasUnsavedChanges();
            SolidBrush stDot(dirty ? Color(255, 245, 174, 52) : Color(255, 58, 198, 122));
            int statusX = ContentL() + S(96);
            int statusCy = ft + S(29);
            g.FillEllipse(&stDot, static_cast<REAL>(statusX), static_cast<REAL>(statusCy) - SF(3.5f), SF(7.0f), SF(7.0f));
            SolidBrush stTxt(dirty ? Color(255, 245, 192, 92) : Color(255, 134, 142, 160));
            g.DrawString(dirty ? L"有未保存更改" : L"配置已同步", -1, fSub,
                         RectF(static_cast<REAL>(statusX + S(12)), static_cast<REAL>(ft + S(16)),
                               SF(120.0f), SF(26.0f)), &sfL, &stTxt);

            DrawButton(g, RectBtnCancel(), L"取消",
                       hovered == HitId::BtnCancel ? Color(255, 54, 58, 70) : Color(255, 40, 44, 54),
                       Color(255, 62, 68, 82),
                       Color(255, 224, 228, 238), 12.5f, false, 7.0f);

            Color saveFill = (pressed == HitId::BtnSave) ? Color(255, 0, 132, 204)
                           : (hovered == HitId::BtnSave ? Color(255, 24, 190, 255) : Color(255, 0, 162, 242));
            DrawButton(g, RectBtnSave(), L"保存并应用",
                       saveFill, Color(255, 68, 206, 255),
                       Color(255, 255, 255, 255), 12.5f, true, 7.0f);

            // 7. Crisp outer 1px window border
            Pen outerRim(Color(255, 58, 62, 76), 1.0f);
            g.DrawRectangle(&outerRim, 0, 0, winW - 1, winH - 1);
        }

        BitBlt(hdc, 0, 0, winW, winH, memDC, 0, 0, SRCCOPY);
    }

    // ---------- Input & Window Messages ----------

    void UpdateSliderFromX(int sliderIdx, int x) {
        if (sliderIdx == 1) {
            int v = SliderValueFromX(x, RectAnnRoundTrack(), kRoundRadiusMin, kRoundRadiusMax);
            if (v != roundRadius) { roundRadius = v; InvalidateRect(hWnd, nullptr, FALSE); }
        } else if (sliderIdx == 2) {
            int v = SliderValueFromX(x, RectAnnBlockTrack(), kMosaicBlockMin, kMosaicBlockMax);
            if (v != mosaicBlock) { mosaicBlock = v; InvalidateRect(hWnd, nullptr, FALSE); }
        } else if (sliderIdx == 3) {
            int v = SliderValueFromX(x, RectAnnBrushTrack(), kMosaicBrushMin, kMosaicBrushMax);
            if (v != mosaicBrush) { mosaicBrush = v; InvalidateRect(hWnd, nullptr, FALSE); }
        }
    }

    void OnClickHit(HitId hit, POINT pt) {
        switch (hit) {
            case HitId::BtnClose:
                DestroyWindow(hWnd);
                return;
            case HitId::BtnMin:
                ShowWindow(hWnd, SW_MINIMIZE);
                return;
            case HitId::NavGeneral:
                StopRecording();
                activeTab = SettingsTab::General;
                InvalidateRect(hWnd, nullptr, FALSE);
                return;
            case HitId::NavHotkey:
                activeTab = SettingsTab::Hotkey;
                InvalidateRect(hWnd, nullptr, FALSE);
                return;
            case HitId::NavOutput:
                StopRecording();
                activeTab = SettingsTab::Output;
                InvalidateRect(hWnd, nullptr, FALSE);
                return;
            case HitId::NavAnnotation:
                StopRecording();
                activeTab = SettingsTab::Annotation;
                InvalidateRect(hWnd, nullptr, FALSE);
                return;
            case HitId::BtnOpenConfigDir: {
                std::wstring cfgPath = GetDefaultConfigPath();
                std::wstring arg = L"/select,\"" + cfgPath + L"\"";
                ShellExecuteW(hWnd, L"open", L"explorer.exe", arg.c_str(), nullptr, SW_SHOWNORMAL);
                return;
            }
            case HitId::SegModeWindow:
                windowMode = true;
                InvalidateRect(hWnd, nullptr, FALSE);
                return;
            case HitId::SegModeRegion:
                windowMode = false;
                InvalidateRect(hWnd, nullptr, FALSE);
                return;
            case HitId::ToggleAutostart:
                autostart = !autostart;
                StartToggleAnim();
                InvalidateRect(hWnd, nullptr, FALSE);
                return;
            case HitId::ToggleNotification:
                notification = !notification;
                StartToggleAnim();
                InvalidateRect(hWnd, nullptr, FALSE);
                return;
            case HitId::BtnRecord:
            case HitId::HotkeyStage:
                if (isRecording) StopRecording();
                else StartRecording();
                return;
            case HitId::PresetMouse4:
                StopRecording();
                recordedHotkey.type = L"mouse";
                recordedHotkey.keys.clear();
                recordedHotkey.mouse_button = L"x1";
                InvalidateRect(hWnd, nullptr, FALSE);
                return;
            case HitId::PresetCtrlShiftA:
                StopRecording();
                recordedHotkey.type = L"keyboard";
                recordedHotkey.keys = { L"ctrl", L"shift", L"a" };
                recordedHotkey.mouse_button.clear();
                InvalidateRect(hWnd, nullptr, FALSE);
                return;
            case HitId::PresetF1:
                StopRecording();
                recordedHotkey.type = L"keyboard";
                recordedHotkey.keys = { L"f1" };
                recordedHotkey.mouse_button.clear();
                InvalidateRect(hWnd, nullptr, FALSE);
                return;
            case HitId::PresetPrtSc:
                StopRecording();
                recordedHotkey.type = L"keyboard";
                recordedHotkey.keys = { L"print_screen" };
                recordedHotkey.mouse_button.clear();
                InvalidateRect(hWnd, nullptr, FALSE);
                return;
            case HitId::ToggleSuppress:
                suppress = !suppress;
                StartToggleAnim();
                InvalidateRect(hWnd, nullptr, FALSE);
                return;
            case HitId::ToggleClipboard:
                clipboard = !clipboard;
                StartToggleAnim();
                InvalidateRect(hWnd, nullptr, FALSE);
                return;
            case HitId::BtnChooseDir: {
                std::wstring chosen;
                if (PickFolderModern(hWnd, saveDirectory, chosen)) {
                    saveDirectory = chosen;
                    InvalidateRect(hWnd, nullptr, FALSE);
                }
                SetForegroundWindow(hWnd);
                return;
            }
            case HitId::BtnOpenDir:
                if (!saveDirectory.empty()) {
                    ShellExecuteW(hWnd, L"open", saveDirectory.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
                }
                return;
            case HitId::BtnClearDir:
                saveDirectory.clear();
                InvalidateRect(hWnd, nullptr, FALSE);
                return;
            case HitId::SegMosaicPixel:
                mosaicStyle = 0;
                InvalidateRect(hWnd, nullptr, FALSE);
                return;
            case HitId::SegMosaicBlur:
                mosaicStyle = 1;
                InvalidateRect(hWnd, nullptr, FALSE);
                return;
            case HitId::SliderRound:
                draggingSlider = 1;
                SetCapture(hWnd);
                UpdateSliderFromX(1, pt.x);
                return;
            case HitId::SliderMosaicBlock:
                draggingSlider = 2;
                SetCapture(hWnd);
                UpdateSliderFromX(2, pt.x);
                return;
            case HitId::SliderMosaicBrush:
                draggingSlider = 3;
                SetCapture(hWnd);
                UpdateSliderFromX(3, pt.x);
                return;
            case HitId::BtnResetDefaults:
                ResetToDefaults();
                return;
            case HitId::BtnCancel:
                DestroyWindow(hWnd);
                return;
            case HitId::BtnSave:
                ApplyAndSave();
                return;
            case HitId::TitleDrag:
                ReleaseCapture();
                SendMessageW(hWnd, WM_NCLBUTTONDOWN, HTCAPTION, 0);
                return;
            default:
                return;
        }
    }

    LRESULT HandleMessage(UINT msg, WPARAM wParam, LPARAM lParam) {
        switch (msg) {
            case WM_CREATE: {
                dpi = GetDpiForHwnd(hWnd);
                RECT rc{};
                GetClientRect(hWnd, &rc);
                winW = rc.right - rc.left;
                winH = rc.bottom - rc.top;
                LoadFromConfig();

                // Native Windows 11 rounded corners + dark mode frame border
                BOOL dark = TRUE;
                DwmSetWindowAttribute(hWnd, DWMWA_USE_IMMERSIVE_DARK_MODE, &dark, sizeof(dark));
                DWORD cornerPref = DWMWCP_ROUND;
                DwmSetWindowAttribute(hWnd, DWMWA_WINDOW_CORNER_PREFERENCE, &cornerPref, sizeof(cornerPref));
                COLORREF borderCol = RGB(58, 62, 76);
                DwmSetWindowAttribute(hWnd, DWMWA_BORDER_COLOR, &borderCol, sizeof(borderCol));

                hAppIcon = CreateTrayCameraIcon(32);
                if (hAppIcon) {
                    SendMessageW(hWnd, WM_SETICON, ICON_BIG, reinterpret_cast<LPARAM>(hAppIcon));
                    SendMessageW(hWnd, WM_SETICON, ICON_SMALL, reinterpret_cast<LPARAM>(hAppIcon));
                }
                return 0;
            }
            case WM_SIZE:
                winW = LOWORD(lParam);
                winH = HIWORD(lParam);
                InvalidateRect(hWnd, nullptr, FALSE);
                return 0;
            case WM_DPICHANGED: {
                dpi = HIWORD(wParam);
                const auto* suggested = reinterpret_cast<const RECT*>(lParam);
                if (suggested) {
                    SetWindowPos(hWnd, nullptr, suggested->left, suggested->top,
                                 suggested->right - suggested->left, suggested->bottom - suggested->top,
                                 SWP_NOZORDER | SWP_NOACTIVATE);
                }
                InvalidateRect(hWnd, nullptr, FALSE);
                return 0;
            }
            case WM_PAINT: {
                PAINTSTRUCT ps{};
                HDC hdc = BeginPaint(hWnd, &ps);
                Paint(hdc);
                EndPaint(hWnd, &ps);
                return 0;
            }
            case WM_ERASEBKGND:
                return 1;
            case WM_SETCURSOR:
                if (LOWORD(lParam) == HTCLIENT) {
                    if (draggingSlider != 0) {
                        SetCursor(LoadCursorW(nullptr, IDC_HAND));
                        return TRUE;
                    }
                    POINT scr{};
                    GetCursorPos(&scr);
                    ScreenToClient(hWnd, &scr);
                    HitId h = HitTest(scr);
                    bool interactive = (h != HitId::None && h != HitId::TitleDrag);
                    SetCursor(LoadCursorW(nullptr, interactive ? IDC_HAND : IDC_ARROW));
                    return TRUE;
                }
                return DefWindowProcW(hWnd, msg, wParam, lParam);
            case WM_CAPTURECHANGED:
                if (reinterpret_cast<HWND>(lParam) != hWnd) {
                    draggingSlider = 0;
                    pressed = HitId::None;
                    InvalidateRect(hWnd, nullptr, FALSE);
                }
                return 0;
            case WM_MOUSEMOVE: {
                POINT pt{ static_cast<short>(LOWORD(lParam)), static_cast<short>(HIWORD(lParam)) };
                if (draggingSlider != 0) {
                    UpdateSliderFromX(draggingSlider, pt.x);
                    return 0;
                }
                HitId next = HitTest(pt);
                if (next != hovered) {
                    hovered = next;
                    InvalidateRect(hWnd, nullptr, FALSE);
                }
                TRACKMOUSEEVENT tme{ sizeof(tme), TME_LEAVE, hWnd, 0 };
                TrackMouseEvent(&tme);
                return 0;
            }
            case WM_MOUSELEAVE:
                if (hovered != HitId::None) {
                    hovered = HitId::None;
                    InvalidateRect(hWnd, nullptr, FALSE);
                }
                return 0;
            case WM_LBUTTONDOWN: {
                POINT pt{ static_cast<short>(LOWORD(lParam)), static_cast<short>(HIWORD(lParam)) };
                HitId h = HitTest(pt);
                pressed = h;
                if (h == HitId::TitleDrag || h == HitId::SliderRound ||
                    h == HitId::SliderMosaicBlock || h == HitId::SliderMosaicBrush) {
                    OnClickHit(h, pt);
                } else {
                    InvalidateRect(hWnd, nullptr, FALSE);
                }
                return 0;
            }
            case WM_LBUTTONUP: {
                POINT pt{ static_cast<short>(LOWORD(lParam)), static_cast<short>(HIWORD(lParam)) };
                if (draggingSlider != 0) {
                    draggingSlider = 0;
                    if (GetCapture() == hWnd) ReleaseCapture();
                    InvalidateRect(hWnd, nullptr, FALSE);
                    return 0;
                }
                HitId wasPressed = pressed;
                pressed = HitId::None;
                HitId nowHit = HitTest(pt);
                if (wasPressed != HitId::None && wasPressed == nowHit &&
                    wasPressed != HitId::TitleDrag) {
                    OnClickHit(nowHit, pt);
                } else {
                    InvalidateRect(hWnd, nullptr, FALSE);
                }
                return 0;
            }
            case WM_KEYDOWN: {
                bool ctrl = (GetKeyState(VK_CONTROL) & 0x8000) != 0;
                if (wParam == VK_ESCAPE) {
                    if (isRecording) StopRecording();
                    else DestroyWindow(hWnd);
                } else if (ctrl && wParam == 'S') {
                    ApplyAndSave();
                } else if (wParam == VK_RETURN && !isRecording) {
                    ApplyAndSave();
                }
                return 0;
            }
            case WM_TIMER:
                if (wParam == kTimerAnim) {
                    StepToggleAnimations();
                    InvalidateRect(hWnd, nullptr, FALSE);
                } else if (wParam == kTimerPulse && isRecording) {
                    RECT stg = RectHkStage();
                    InvalidateRect(hWnd, &stg, FALSE);
                }
                return 0;
            case WM_HOTKEY_RECORDED: {
                if (!HotkeyManager::Instance().IsRecording()) return 0;
                if (wParam == WM_KEYDOWN || wParam == WM_SYSKEYDOWN) {
                    DWORD vk = static_cast<DWORD>(lParam);
                    if (vk == VK_ESCAPE) {
                        StopRecording();
                        return 0;
                    }
                    if (IsModifierVk(vk)) {
                        std::wstring modStr;
                        if ((GetAsyncKeyState(VK_CONTROL) & 0x8000) != 0) modStr += L"Ctrl + ";
                        if ((GetAsyncKeyState(VK_SHIFT) & 0x8000) != 0)   modStr += L"Shift + ";
                        if ((GetAsyncKeyState(VK_MENU) & 0x8000) != 0)    modStr += L"Alt + ";
                        liveModPreview = modStr;
                        InvalidateRect(hWnd, nullptr, FALSE);
                    } else {
                        std::wstring keyName = VkToKeyName(vk);
                        if (!keyName.empty()) {
                            std::vector<std::wstring> keys;
                            if ((GetAsyncKeyState(VK_CONTROL) & 0x8000) != 0) keys.push_back(L"ctrl");
                            if ((GetAsyncKeyState(VK_SHIFT) & 0x8000) != 0)   keys.push_back(L"shift");
                            if ((GetAsyncKeyState(VK_MENU) & 0x8000) != 0)    keys.push_back(L"alt");
                            keys.push_back(keyName);
                            recordedHotkey.type = L"keyboard";
                            recordedHotkey.keys = std::move(keys);
                            recordedHotkey.mouse_button.clear();
                            StopRecording();
                        }
                    }
                } else if (wParam == WM_XBUTTONDOWN) {
                    int xbtn = static_cast<int>(lParam);
                    std::vector<std::wstring> keys;
                    if ((GetAsyncKeyState(VK_CONTROL) & 0x8000) != 0) keys.push_back(L"ctrl");
                    if ((GetAsyncKeyState(VK_SHIFT) & 0x8000) != 0)   keys.push_back(L"shift");
                    if ((GetAsyncKeyState(VK_MENU) & 0x8000) != 0)    keys.push_back(L"alt");
                    recordedHotkey.type = L"mouse";
                    recordedHotkey.keys = std::move(keys);
                    recordedHotkey.mouse_button = (xbtn == 1) ? L"x1" : L"x2";
                    StopRecording();
                }
                return 0;
            }
            case WM_CLOSE:
                DestroyWindow(hWnd);
                return 0;
            case WM_DESTROY:
                StopRecording();
                KillTimer(hWnd, kTimerAnim);
                KillTimer(hWnd, kTimerPulse);
                animTimerOn = false;
                ReleaseBuffer();
                if (hAppIcon) {
                    DestroyIcon(hAppIcon);
                    hAppIcon = nullptr;
                }
                return 0;
            default:
                return DefWindowProcW(hWnd, msg, wParam, lParam);
        }
    }
};

HWND g_hWndSettings = nullptr;

LRESULT CALLBACK SettingsWndProc(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    SettingsWindow* st = nullptr;
    if (msg == WM_NCCREATE) {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lParam);
        st = static_cast<SettingsWindow*>(cs->lpCreateParams);
        st->hWnd = hWnd;
        SetWindowLongPtrW(hWnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(st));
    } else {
        st = reinterpret_cast<SettingsWindow*>(GetWindowLongPtrW(hWnd, GWLP_USERDATA));
    }
    if (!st) return DefWindowProcW(hWnd, msg, wParam, lParam);

    LRESULT res = st->HandleMessage(msg, wParam, lParam);
    if (msg == WM_NCDESTROY) {
        if (g_hWndSettings == hWnd) g_hWndSettings = nullptr;
        SetWindowLongPtrW(hWnd, GWLP_USERDATA, 0);
        delete st;
    }
    return res;
}

} // namespace

void OpenSettingsWindow() {
    if (g_hWndSettings && IsWindow(g_hWndSettings)) {
        if (IsIconic(g_hWndSettings)) ShowWindow(g_hWndSettings, SW_RESTORE);
        SetForegroundWindow(g_hWndSettings);
        return;
    }

    static bool s_registered = false;
    if (!s_registered) {
        WNDCLASSEXW wc{};
        wc.cbSize = sizeof(wc);
        wc.style = CS_HREDRAW | CS_VREDRAW | CS_DROPSHADOW;
        wc.lpfnWndProc = SettingsWndProc;
        wc.hInstance = g_app.hInstance;
        wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        wc.lpszClassName = kSettingsWindowClass;
        RegisterClassExW(&wc);
        s_registered = true;
    }

    POINT cursor{};
    GetCursorPos(&cursor);
    UINT dpi = GetDpiForScreenPoint(cursor);
    RECT mon = GetMonitorRectForScreenPoint(cursor);

    int wW = DpiScale(688, dpi);
    int wH = DpiScale(520, dpi);
    int wx = mon.left + (mon.right - mon.left - wW) / 2;
    int wy = mon.top + (mon.bottom - mon.top - wH) / 2;

    auto* st = new SettingsWindow();
    g_hWndSettings = CreateWindowExW(
        WS_EX_APPWINDOW,
        kSettingsWindowClass,
        L"SnapCapture 设置中心",
        WS_POPUP | WS_CLIPCHILDREN | WS_MINIMIZEBOX | WS_SYSMENU,
        wx, wy, wW, wH,
        nullptr, nullptr, g_app.hInstance, st);

    if (!g_hWndSettings) {
        delete st;
        return;
    }
    ShowWindow(g_hWndSettings, SW_SHOW);
    UpdateWindow(g_hWndSettings);
    SetForegroundWindow(g_hWndSettings);
}

void CloseSettingsWindow() {
    if (g_hWndSettings && IsWindow(g_hWndSettings)) {
        DestroyWindow(g_hWndSettings);
    }
    g_hWndSettings = nullptr;
}

HWND GetSettingsWindowHwnd() {
    return g_hWndSettings;
}

} // namespace snap
