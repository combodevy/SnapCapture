# SnapCapture (CaptureTool)

[中文版](README.md)

SnapCapture is a lightweight, native Windows screenshot, pin-to-screen, and annotation utility built with C++17, pure Win32 API, and GDI/GDI+.

## Highlights

*   **Zero Dependencies**: Pure Win32 SDK and GDI+ with no third-party UI or runtime dependencies; statically linked into a single standalone executable.
*   **High Performance & Low Footprint**: Direct 32bpp top-down DIBSection screen capture, Z-order window snapshot caching at freeze time, region-scoped mosaic & linear-time 3-pass Box Blur, pure in-memory scrolling stitcher with block-mean signatures, and localized dirty-rect rendering.
*   **Per-Monitor High DPI Ready**: Overlay toolbars, attribute bars, pixel loupe, scroll-capture panel, and settings dialog all scale crisply per monitor across mixed-DPI setups.
*   **Modular C++17 Architecture & Unit Tests**: Cleanly structured into `core`, `annotation`, `capture`, `system`, and `ui` modules with a zero-dependency unit test suite verified under `-Wall -Wextra -Werror` in CI.

## Download

Grab the latest standalone `CaptureTool.exe` from the [Releases page](https://github.com/combodevy/SnapCapture/releases). No installer required.

## What's New in v2.0.0

*   **Modular C++17 Architecture**: Refactored from a single 5,900-line source file into cohesive modules with unified shape rendering, unified toolbar layout calculation, strict `-Wall -Wextra -Werror` builds, and automated unit tests.
*   **New: Pin to Screen**: Pin any capture (including long captures) as an always-on-top floating window (`T` or toolbar Pin button). Supports multiple pins, drag to move, cursor-anchored mouse wheel zoom (20%–500%), `Ctrl + Wheel` opacity (20%–100%), double-click/`Esc` to close, and right-click copy/save/reset/topmost actions.
*   **New: Pixel Loupe & Color Picker**: Automatic zoomed pixel grid around the cursor before/during selection showing coordinates/size, `HEX`, and `RGB`; press `C` to copy `#RRGGBB` directly to the clipboard.
*   **New: Highlighter & Step Badges**:
    *   **Highlighter (`5`)**: Smooth translucent marker with zero joint overlap artifacts; hold `Shift` for crisp straight horizontal/vertical/45° highlight lines.
    *   **Step Badges (`7`)**: Auto-incrementing numbered circular callouts (`1, 2, 3...`) with contrast-aware text color; numbering adapts cleanly after undo/delete.
*   **Enhanced Editing & Full Undo/Redo**:
    *   Select, move, recolor, resize, or delete any annotation shape in pointer mode; every operation—including deletions and moves—is fully undoable (`Ctrl+Z`) and redoable (`Ctrl+Y` / `Ctrl+Shift+Z`).
    *   Hold `Shift` while drawing rectangles/circles/mosaic rectangles for squares/circles, or arrows for 45° angle snapping.
    *   Fine-tune selection by 1px with arrow keys (`Ctrl + Arrows` for 10px, `Shift + Arrows` to resize).
    *   Double-click any text to edit in place with `Ctrl+A`, `Ctrl+V` paste, and `Shift+Enter` multiline support; pressing `Esc` safely cancels editing without deleting existing text.
*   **Core Performance & Reliability Fixes**:
    *   **Comprehensive Scrolling Capture Overhaul (`O(H)` Stitcher + Auto-Scroll + Capture Frame Overlay)**:
        *   **100x+ Faster & Rock-Solid**: Reusable zero-allocation buffers, `<0.05ms` static-frame bypass (~0% idle CPU), and 16-block RGB mean signatures with high-contrast informative anchors (`O(H)` coarse-to-fine alignment eliminates UI freezes on solid backgrounds); up to 30,000px / 256MB safety cap with zero-copy direct DIB output.
        *   **Sticky Header & Footer Exclusion**: Automatically detects and excludes both fixed top navbars and fixed bottom bars while seamlessly stitching scrolling body content.
        *   **Full Workflow Controls**: Click-through color-coded capture border overlay (stays outside the capture rect and auto-disables `WDA_EXCLUDEFROMCAPTURE` in remote desktop/streaming tools like GameViewer/ToDesk/Sunlogin/RDP so controls always remain visible), **Manual + Auto-Scroll** dual mode (auto-yields on mouse movement/click and auto-stops at page bottom), **Pause/Resume**, **Restart**, global `Esc` cancel, and an interactive scrollable live preview well with **Follow Tail / Fit All** toggle.
        *   **Interactive Post-Capture Long Preview**: Zero-extra-copy full-resolution preview supporting mouse-wheel scrolling, left-drag panning, `Ctrl + Wheel` zooming, `0` key Fit/Read toggle, and full-res Copy / Save / Pin.
    *   **Upgraded Mosaic Engine**: Region-scoped LRU cache (each stroke preserves its own block size & style), linear-time `O(W·H)` 3-pass Box Blur approximating true Gaussian blur, and proper config persistence.
    *   **~1000x Faster Window Detection**: Snapshots visible windows once in Z-order on capture start for pure-memory hit testing.
    *   **Zero-Allocation Low-Level Hooks**: Precompiled integer hotkey bitmasks and asynchronous `PostMessage` recording eliminate heap churn and hook-timeout drops.
    *   **Redesigned Modern Dark Settings Center**: Fully custom-drawn frameless rounded two-column sidebar UI (`General & Capture`, `Hotkeys`, `Output & Storage`, `Annotation Defaults`) with animated pill switches, segmented controls, tactile 3D keycap recorder & preset chips, modern Explorer folder picker (`IFileOpenDialog`), live rounded-rectangle & mosaic default sliders, and one-click reset.
    *   **System Polish**: Proper JSON string unescaping (fixes backslash doubling in `save_directory`), clipboard `OpenClipboard` retry + 24bpp DIB & exact-length PNG writes, true 32bpp anti-aliased tray icon with `TaskbarCreated` recovery, and launching a second instance triggers capture immediately.

## Shortcuts

| Shortcut | Action |
| --- | --- |
| Global Hotkey (default `Ctrl+Shift+A` or Mouse Side Button) | Start capture |
| `C` (while loupe is visible) | Copy center pixel `#RRGGBB` hex color |
| `1` – `8` | Toggle tools: Rect / Circle / Arrow / Pencil / Highlighter / Mosaic / Step / Text |
| `Shift` + Drag | Constrain square / circle / 45° arrow / straight highlighter / 15° text rotation |
| Arrow keys | Move selection by 1px (`Ctrl`: 10px, `Shift`: resize) |
| `Delete` / `Backspace` | Delete selected shape (undoable) |
| Mouse Wheel | Adjust selected shape size/thickness or mosaic brush width |
| `L` | Start scrolling long capture for current selection (global `Esc` cancels; wheel scrolls / `Ctrl+Wheel` zooms in preview) |
| `T` | Pin capture to screen |
| `Enter` / `Ctrl + C` | Confirm & copy to clipboard (and auto-save if configured) |
| `Ctrl + S` | Save as PNG |
| `Ctrl + Z` / `Ctrl + Y` (`Ctrl + Shift + Z`) | Undo / Redo |
| `Esc` / Right-Click | Exit capture (`Esc` cancels inline text edit safely) |

## Build & Test

### Prerequisites
*   Windows 7 / 10 / 11
*   MinGW-w64 GCC 11+ (C++17)
*   PowerShell

### Commands

```powershell
# Run unit tests and build stripped standalone CaptureTool.exe
.\build.ps1 -Test -Strip

# Build and launch immediately
.\build.ps1 -Strip -Run
```

## License

Released under the [MIT License](LICENSE).
