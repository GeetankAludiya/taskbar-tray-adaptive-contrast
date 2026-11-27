// ==WindhawkMod==
// @id              taskbar-tray-adaptive-contrast
// @name            Taskbar Tray Adaptive Contrast
// @description     Automatically switches Windows 11 System Tray icon and clock colors between dark and light based on background brightness
// @version         1.0
// @author          Geetank Aludiya
// @github          https://github.com/GeetankAludiya
// @include         explorer.exe
// @architecture    x86-64
// @license         MIT
// @compilerOptions -lcomctl32 -ldwmapi -lgdi32 -lole32 -loleaut32 -lruntimeobject -lshell32 -lversion
// ==/WindhawkMod==

// ==WindhawkModReadme==
/*
# Taskbar Tray Adaptive Contrast

Automatically adapts Windows 11 System Tray icon, glyph, and clock foreground
colors based on the brightness of the wallpaper or window directly behind the
notification area (`SystemTrayFrameGrid`). Ideal for translucent, acrylic, or
Liquid Glass taskbar themes.

## Features
- **Real-time luminance adaptation**: Samples only the System Tray bounding box
  using a trimmed Rec.709 luminance mean (middle 60% of pixels) with
  configurable hysteresis so text never flickers on borderline backgrounds.
- **Preserves semantic battery colors**: Monochrome tray glyphs (chevron,
  Wi-Fi, volume, notification bell, clock/date, battery outline and percentage)
  switch cleanly between your dark and light colors while preserving chromatic
  battery states (green charging, amber battery saver, red critical).
- **Zero conflict with other taskbar mods**: Does **not** attach a second XAML
  Diagnostics session to `explorer.exe`. Hooks
  `SystemTrayFrame::MeasureOverride` directly, staying compatible with
  **Windows 11 Taskbar Styler**, **Taskbar dock animation**, and **Taskbar height
  and icon size**.
- **Minimal CPU and memory footprint**: Reuses a single capture DIB without
  per-tick heap or GDI allocations, reacts to window foreground/move events,
  and pauses automatically when the display is off, the taskbar auto-hides, or
  a fullscreen app covers the monitor.
*/
// ==/WindhawkModReadme==

// ==WindhawkModSettings==
/*
- darkForeground: "#141414"
  $name: Foreground color on bright backgrounds
  $description: Hex color (#RRGGBB or #AARRGGBB) applied when background luminance is high.
- lightForeground: "#FFFFFF"
  $name: Foreground color on dark backgrounds
  $description: Hex color (#RRGGBB or #AARRGGBB) applied when background luminance is low.
- brightThreshold: 155
  $name: Bright threshold (0-255 luminance)
  $description: Switch to dark foreground when trimmed Rec.709 luminance meets or exceeds this value.
- darkThreshold: 105
  $name: Dark threshold (0-255 luminance)
  $description: Switch back to light foreground when trimmed Rec.709 luminance drops to or below this value (gap provides hysteresis).
- pollIntervalMs: 400
  $name: Idle sample interval (ms)
  $description: Fallback check interval when active; window switches and moves also trigger immediate sampling.
- adaptRequestedTheme: true
  $name: Adapt SystemTrayFrameGrid RequestedTheme (Light/Dark)
  $description: Also switches Light/Dark semantics on SystemTrayFrameGrid so native hover plates and semantic green battery fills adapt to bright/dark backdrops.
- pauseOnFullscreen: true
  $name: Pause when fullscreen app covers taskbar
- pauseWhenDisplayOff: true
  $name: Pause when display is off
*/
// ==/WindhawkModSettings==

#include <windhawk_utils.h>
#include <windows.h>
#include <dwmapi.h>
#include <shellapi.h>

#undef GetCurrentTime

#include <winrt/base.h>
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Foundation.Collections.h>
#include <winrt/Windows.UI.h>
#include <winrt/Windows.UI.Xaml.h>
#include <winrt/Windows.UI.Xaml.Controls.h>
#include <winrt/Windows.UI.Xaml.Media.h>
#include <winrt/Windows.UI.Xaml.Shapes.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_set>
#include <vector>

using namespace winrt::Windows::UI::Xaml;
namespace Media = winrt::Windows::UI::Xaml::Media;
namespace Controls = winrt::Windows::UI::Xaml::Controls;
namespace Shapes = winrt::Windows::UI::Xaml::Shapes;

#ifndef EVENT_OBJECT_CLOAKED
#define EVENT_OBJECT_CLOAKED 0x8017
#endif
#ifndef EVENT_OBJECT_UNCLOAKED
#define EVENT_OBJECT_UNCLOAKED 0x8018
#endif

// GUID_CONSOLE_DISPLAY_STATE ({6FE69556-704A-47A0-8F24-C28D936FDA47})
static constexpr GUID kGuidConsoleDisplayState = {
    0x6fe69556,
    0x704a,
    0x47a0,
    {0x8f, 0x24, 0xc2, 0x8d, 0x93, 0x6f, 0xda, 0x47}};

enum class Polarity : int {
    Unset = 0,
    LightOnDark = 1,   // Crisp white glyphs/text (#FFFFFF)
    DarkOnBright = 2,  // Dark charcoal glyphs/text (#141414)
};

struct Settings {
    winrt::Windows::UI::Color darkColor{255, 0x14, 0x14, 0x14};
    winrt::Windows::UI::Color lightColor{255, 0xFF, 0xFF, 0xFF};
    int brightThreshold = 155;
    int darkThreshold = 105;
    int pollIntervalMs = 400;
    bool adaptRequestedTheme = true;
    bool pauseOnFullscreen = true;
    bool pauseWhenDisplayOff = true;
};

Settings g_settings;
std::mutex g_settingsMutex;

std::atomic<bool> g_unloading{false};
std::atomic<bool> g_systemTrayModuleHooked{false};
std::atomic<bool> g_displayOn{true};
std::atomic<int> g_hookCallCounter{0};

std::atomic<Polarity> g_desiredPolarity{Polarity::Unset};
std::atomic<uint64_t> g_settingsGeneration{1};

static const UINT g_applyThemeMsg =
    RegisterWindowMessage(L"Windhawk_ApplyAdaptiveTray_" WH_MOD_ID);

// Shared physical bounding box of SystemTrayFrameGrid for the sampler thread.
struct TrayGeometrySnapshot {
    HWND hTaskbarWnd = nullptr;
    RECT trayScreenRect{};
    bool valid = false;
};

std::mutex g_geomMutex;
TrayGeometrySnapshot g_primaryTrayGeom;

// UI-thread state (only touched on Explorer's taskbar UI thread).
struct OverriddenElementRecord {
    enum class Kind {
        TextBlockFg,
        IconElementFg,
        ShapeFill,
        ShapeStroke,
        BatteryBorderBrush,
        TrayGridTheme,
    };

    winrt::weak_ref<DependencyObject> obj;
    Kind kind;
};

struct TrackedTrayFrame {
    void* rawKey = nullptr;
    winrt::weak_ref<FrameworkElement> trayFrame;
    winrt::weak_ref<FrameworkElement> trayGrid;
    FrameworkElement::LayoutUpdated_revoker layoutUpdatedRevoker;
    HWND hTaskbarWnd = nullptr;
    HWND hBridgeWnd = nullptr;
    uint64_t lastAppliedGen = 0;
    Polarity lastAppliedPolarity = Polarity::Unset;
    int lastElementCount = -1;
};

std::vector<std::unique_ptr<TrackedTrayFrame>> g_trackedTrays;
std::vector<OverriddenElementRecord> g_overriddenRecords;
std::unordered_set<uintptr_t> g_overriddenPtrs;
std::unordered_set<HWND> g_subclassedTaskbarWnds;

Media::SolidColorBrush g_cachedDarkBrush{nullptr};
Media::SolidColorBrush g_cachedLightBrush{nullptr};
uint64_t g_cachedBrushGen = 0;

HANDLE g_workerThread = nullptr;
DWORD g_workerThreadId = 0;
HANDLE g_wakeEvent = nullptr;
HANDLE g_stopEvent = nullptr;

// Helper: parse "#RRGGBB" or "#AARRGGBB"
winrt::Windows::UI::Color ParseHexColor(
    PCWSTR hex,
    winrt::Windows::UI::Color fallback) {
    if (!hex || !*hex) {
        return fallback;
    }
    if (*hex == L'#') {
        hex++;
    }
    size_t len = wcslen(hex);
    if (len != 6 && len != 8) {
        return fallback;
    }
    wchar_t* endPtr = nullptr;
    unsigned long val = wcstoul(hex, &endPtr, 16);
    if (!endPtr || *endPtr != L'\0') {
        return fallback;
    }
    if (len == 6) {
        return winrt::Windows::UI::Color{
            255,
            static_cast<uint8_t>((val >> 16) & 0xFF),
            static_cast<uint8_t>((val >> 8) & 0xFF),
            static_cast<uint8_t>(val & 0xFF),
        };
    }
    return winrt::Windows::UI::Color{
        static_cast<uint8_t>((val >> 24) & 0xFF),
        static_cast<uint8_t>((val >> 16) & 0xFF),
        static_cast<uint8_t>((val >> 8) & 0xFF),
        static_cast<uint8_t>(val & 0xFF),
    };
}

void LoadSettings() {
    Settings next;

    auto darkStr = WindhawkUtils::StringSetting::make(L"darkForeground");
    next.darkColor = ParseHexColor(darkStr.get(), {255, 0x14, 0x14, 0x14});

    auto lightStr = WindhawkUtils::StringSetting::make(L"lightForeground");
    next.lightColor = ParseHexColor(lightStr.get(), {255, 0xFF, 0xFF, 0xFF});

    next.brightThreshold =
        std::clamp(Wh_GetIntSetting(L"brightThreshold"), 40, 245);
    next.darkThreshold =
        std::clamp(Wh_GetIntSetting(L"darkThreshold"), 10, next.brightThreshold - 10);
    next.pollIntervalMs =
        std::clamp(Wh_GetIntSetting(L"pollIntervalMs"), 150, 5000);
    next.adaptRequestedTheme = Wh_GetIntSetting(L"adaptRequestedTheme") != 0;
    next.pauseOnFullscreen = Wh_GetIntSetting(L"pauseOnFullscreen") != 0;
    next.pauseWhenDisplayOff = Wh_GetIntSetting(L"pauseWhenDisplayOff") != 0;

    {
        std::lock_guard<std::mutex> lock(g_settingsMutex);
        g_settings = next;
    }
    g_settingsGeneration.fetch_add(1, std::memory_order_release);
}

bool IsChromaticColor(winrt::Windows::UI::Color const& c) {
    if (c.A <= 16) {
        return false;
    }
    int maxC = std::max({(int)c.R, (int)c.G, (int)c.B});
    int minC = std::min({(int)c.R, (int)c.G, (int)c.B});
    return (maxC - minC) > 22;
}

uintptr_t RecordTag(DependencyObject const& obj,
                    OverriddenElementRecord::Kind kind) {
    return (reinterpret_cast<uintptr_t>(winrt::get_abi(obj)) ^
            (static_cast<uintptr_t>(kind) * 0x9E3779B97F4A7C15ULL));
}

void TrackOverride(DependencyObject const& obj,
                   OverriddenElementRecord::Kind kind) {
    if (g_overriddenRecords.size() > 256) {
        g_overriddenPtrs.clear();
        std::erase_if(g_overriddenRecords, [](OverriddenElementRecord const& rec) {
            return !rec.obj.get();
        });
        for (auto const& rec : g_overriddenRecords) {
            if (auto alive = rec.obj.get()) {
                g_overriddenPtrs.insert(RecordTag(alive, rec.kind));
            }
        }
    }
    uintptr_t tag = RecordTag(obj, kind);
    if (g_overriddenPtrs.insert(tag).second) {
        g_overriddenRecords.push_back({winrt::make_weak(obj), kind});
    }
}

bool WasOverriddenByUs(DependencyObject const& obj,
                       OverriddenElementRecord::Kind kind) {
    return g_overriddenPtrs.contains(RecordTag(obj, kind));
}

void UntrackAndClear(DependencyObject const& obj,
                     DependencyProperty const& prop,
                     OverriddenElementRecord::Kind kind) {
    uintptr_t tag = RecordTag(obj, kind);
    g_overriddenPtrs.erase(tag);
    try {
        obj.ClearValue(prop);
    } catch (...) {
    }
}

void ClearAllOverridesOnUIThread() {
    for (auto const& rec : g_overriddenRecords) {
        auto obj = rec.obj.get();
        if (!obj) {
            continue;
        }
        try {
            switch (rec.kind) {
                case OverriddenElementRecord::Kind::TextBlockFg:
                    obj.ClearValue(Controls::TextBlock::ForegroundProperty());
                    break;
                case OverriddenElementRecord::Kind::IconElementFg:
                    obj.ClearValue(Controls::IconElement::ForegroundProperty());
                    break;
                case OverriddenElementRecord::Kind::ShapeFill:
                    obj.ClearValue(Shapes::Shape::FillProperty());
                    break;
                case OverriddenElementRecord::Kind::ShapeStroke:
                    obj.ClearValue(Shapes::Shape::StrokeProperty());
                    break;
                case OverriddenElementRecord::Kind::BatteryBorderBrush:
                    obj.ClearValue(Controls::Border::BorderBrushProperty());
                    break;
                case OverriddenElementRecord::Kind::TrayGridTheme:
                    obj.ClearValue(FrameworkElement::RequestedThemeProperty());
                    break;
            }
        } catch (...) {
        }
    }
    g_overriddenRecords.clear();
    g_overriddenPtrs.clear();

    for (auto& tray : g_trackedTrays) {
        tray->lastAppliedPolarity = Polarity::Unset;
        tray->lastElementCount = -1;
    }
}

void EnsureUiBrushes(Settings const& s) {
    uint64_t gen = g_settingsGeneration.load(std::memory_order_acquire);
    if (g_cachedBrushGen != gen || !g_cachedDarkBrush || !g_cachedLightBrush) {
        g_cachedDarkBrush = Media::SolidColorBrush(s.darkColor);
        g_cachedLightBrush = Media::SolidColorBrush(s.lightColor);
        g_cachedBrushGen = gen;
    }
}

// Walks SystemTrayFrameGrid recursively on the UI thread, adapting text and
// monochrome icons while leaving chromatic semantic indicators (green charging
// fill, amber battery saver, red critical, notification count badges) intact.
void ApplyContrastRecursive(DependencyObject const& node,
                            Media::SolidColorBrush const& targetBrush,
                            bool inBattery,
                            bool inAccentOverlay,
                            int& visitedCount) {
    if (!node) {
        return;
    }
    visitedCount++;

    std::wstring className;
    std::wstring elemName;
    try {
        className = winrt::get_class_name(node);
        if (auto fe = node.try_as<FrameworkElement>()) {
            elemName = fe.Name();
        }
    } catch (...) {
        return;
    }

    // Never recolor notification badge pills (keeps white text on accent dots)
    // or the ShowDesktop separator / hover Border plates.
    if (className == L"SystemTray.BadgeIconContent" ||
        className == L"Microsoft.UI.Xaml.Controls.InfoBadge" ||
        elemName == L"ShowDesktopStack" ||
        elemName == L"ShowDesktopPipe" ||
        elemName == L"BackgroundBorder") {
        return;
    }

    bool childInBattery =
        inBattery ||
        className == L"SystemTray.BatteryIconContent" ||
        className == L"WindowsUdk.UI.Shell.PowerUX.BatteryIcon";
    bool childInAccentOverlay =
        inAccentOverlay ||
        elemName == L"AccentOverlay" ||
        elemName == L"Underlay";

    if (auto tb = node.try_as<Controls::TextBlock>()) {
        bool isPercentageText = (elemName == L"BatteryTextBlock");
        // Leave #AccentOverlay and #Underlay under RequestedTheme control so
        // dynamic charging green / battery-saver yellow / critical red visual
        // states are never masked by a local Foreground value.
        if (!childInAccentOverlay || isPercentageText) {
            try {
                auto currentBrush =
                    tb.Foreground().try_as<Media::SolidColorBrush>();
                bool allow = true;
                if (currentBrush) {
                    auto c = currentBrush.Color();
                    if (c.A <= 16) {
                        allow = false;
                    } else if (IsChromaticColor(c)) {
                        // Chromatic semantic foreground (e.g. battery green):
                        // preserve it and release any prior local override.
                        allow = false;
                        if (WasOverriddenByUs(
                                tb, OverriddenElementRecord::Kind::TextBlockFg)) {
                            UntrackAndClear(
                                tb, Controls::TextBlock::ForegroundProperty(),
                                OverriddenElementRecord::Kind::TextBlockFg);
                        }
                    }
                }
                if (allow) {
                    if (currentBrush != targetBrush) {
                        tb.Foreground(targetBrush);
                    }
                    TrackOverride(tb, OverriddenElementRecord::Kind::TextBlockFg);
                }
            } catch (...) {
            }
        }
    } else if (auto icon = node.try_as<Controls::IconElement>()) {
        if (!childInAccentOverlay) {
            try {
                auto currentBrush =
                    icon.Foreground().try_as<Media::SolidColorBrush>();
                bool allow = true;
                if (currentBrush) {
                    auto c = currentBrush.Color();
                    if (c.A <= 16 || IsChromaticColor(c)) {
                        allow = false;
                    }
                }
                if (allow) {
                    if (currentBrush != targetBrush) {
                        icon.Foreground(targetBrush);
                    }
                    TrackOverride(icon,
                                  OverriddenElementRecord::Kind::IconElementFg);
                }
            } catch (...) {
            }
        }
    } else if (auto shape = node.try_as<Shapes::Shape>()) {
        // Only adapt monochrome vector Paths or Battery shapes so layout rects
        // are left untouched; any semantic green Fill is automatically skipped.
        bool isVectorPath = (className == L"Windows.UI.Xaml.Shapes.Path");
        if (childInBattery || isVectorPath) {
            try {
                if (auto fillBrush =
                        shape.Fill().try_as<Media::SolidColorBrush>()) {
                    auto fc = fillBrush.Color();
                    if (fc.A > 16) {
                        if (IsChromaticColor(fc)) {
                            if (WasOverriddenByUs(
                                    shape,
                                    OverriddenElementRecord::Kind::ShapeFill)) {
                                UntrackAndClear(
                                    shape, Shapes::Shape::FillProperty(),
                                    OverriddenElementRecord::Kind::ShapeFill);
                            }
                        } else if (!childInAccentOverlay) {
                            if (fillBrush != targetBrush) {
                                shape.Fill(targetBrush);
                            }
                            TrackOverride(
                                shape, OverriddenElementRecord::Kind::ShapeFill);
                        }
                    }
                }
                if (auto strokeBrush =
                        shape.Stroke().try_as<Media::SolidColorBrush>()) {
                    auto sc = strokeBrush.Color();
                    if (sc.A > 16) {
                        if (IsChromaticColor(sc)) {
                            if (WasOverriddenByUs(
                                    shape,
                                    OverriddenElementRecord::Kind::ShapeStroke)) {
                                UntrackAndClear(
                                    shape, Shapes::Shape::StrokeProperty(),
                                    OverriddenElementRecord::Kind::ShapeStroke);
                            }
                        } else {
                            if (strokeBrush != targetBrush) {
                                shape.Stroke(targetBrush);
                            }
                            TrackOverride(
                                shape,
                                OverriddenElementRecord::Kind::ShapeStroke);
                        }
                    }
                }
            } catch (...) {
            }
        }
    } else if (childInBattery) {
        if (auto border = node.try_as<Controls::Border>()) {
            try {
                if (auto bb =
                        border.BorderBrush().try_as<Media::SolidColorBrush>()) {
                    auto bc = bb.Color();
                    if (bc.A > 16 && !IsChromaticColor(bc)) {
                        if (bb != targetBrush) {
                            border.BorderBrush(targetBrush);
                        }
                        TrackOverride(
                            border,
                            OverriddenElementRecord::Kind::BatteryBorderBrush);
                    }
                }
            } catch (...) {
            }
        }
    }

    int count = 0;
    try {
        count = Media::VisualTreeHelper::GetChildrenCount(node);
    } catch (...) {
        return;
    }
    for (int i = 0; i < count; i++) {
        try {
            auto child = Media::VisualTreeHelper::GetChild(node, i);
            ApplyContrastRecursive(child, targetBrush, childInBattery,
                                   childInAccentOverlay, visitedCount);
        } catch (...) {
        }
    }
}

int CountSubtreeNodesQuick(DependencyObject const& node, int depth = 0) {
    if (!node || depth > 12) {
        return 0;
    }
    int total = 1;
    int c = 0;
    try {
        c = Media::VisualTreeHelper::GetChildrenCount(node);
    } catch (...) {
        return 1;
    }
    for (int i = 0; i < c; i++) {
        try {
            total += CountSubtreeNodesQuick(
                Media::VisualTreeHelper::GetChild(node, i), depth + 1);
        } catch (...) {
        }
    }
    return total;
}

FrameworkElement FindSystemTrayFrameGrid(FrameworkElement const& trayFrame) {
    if (!trayFrame) {
        return nullptr;
    }
    try {
        if (auto named =
                trayFrame.FindName(L"SystemTrayFrameGrid")
                    .try_as<FrameworkElement>()) {
            return named;
        }
    } catch (...) {
    }
    try {
        int count = Media::VisualTreeHelper::GetChildrenCount(trayFrame);
        for (int i = 0; i < count; i++) {
            auto child = Media::VisualTreeHelper::GetChild(trayFrame, i)
                             .try_as<FrameworkElement>();
            if (child && child.Name() == L"SystemTrayFrameGrid") {
                return child;
            }
        }
    } catch (...) {
    }
    return trayFrame;
}

HWND FindCurrentProcessPrimaryTaskbarWnd() {
    HWND hTaskbarWnd = nullptr;
    EnumWindows(
        [](HWND hWnd, LPARAM lParam) -> BOOL {
            DWORD pid = 0;
            WCHAR cls[32];
            if (GetWindowThreadProcessId(hWnd, &pid) &&
                pid == GetCurrentProcessId() &&
                GetClassName(hWnd, cls, ARRAYSIZE(cls)) &&
                _wcsicmp(cls, L"Shell_TrayWnd") == 0) {
                *reinterpret_cast<HWND*>(lParam) = hWnd;
                return FALSE;
            }
            return TRUE;
        },
        reinterpret_cast<LPARAM>(&hTaskbarWnd));
    return hTaskbarWnd;
}

HWND ResolveTaskbarBridgeForThread(XamlRoot const& xamlRoot,
                                   HWND* outTopTaskbarWnd) {
    if (outTopTaskbarWnd) {
        *outTopTaskbarWnd = nullptr;
    }
    if (!xamlRoot) {
        return nullptr;
    }

    DWORD currentTid = GetCurrentThreadId();
    double scale = xamlRoot.RasterizationScale();
    auto xamlSize = xamlRoot.Size();
    int expectedW = static_cast<int>(std::lround(xamlSize.Width * scale));
    int expectedH = static_cast<int>(std::lround(xamlSize.Height * scale));

    struct MatchInfo {
        DWORD tid;
        double dipW;
        double dipH;
        int expectedW;
        int expectedH;
        HWND bestTop = nullptr;
        HWND bestBridge = nullptr;
        HWND fallbackTop = nullptr;
        HWND fallbackBridge = nullptr;
    } info{currentTid, xamlSize.Width, xamlSize.Height, expectedW, expectedH};

    EnumWindows(
        [](HWND hWnd, LPARAM lParam) -> BOOL {
            auto* p = reinterpret_cast<MatchInfo*>(lParam);
            DWORD pid = 0;
            DWORD tid = GetWindowThreadProcessId(hWnd, &pid);
            if (pid != GetCurrentProcessId() || tid != p->tid) {
                return TRUE;
            }
            WCHAR cls[32];
            if (!GetClassName(hWnd, cls, ARRAYSIZE(cls))) {
                return TRUE;
            }
            bool isPrimary = _wcsicmp(cls, L"Shell_TrayWnd") == 0;
            bool isSecondary = _wcsicmp(cls, L"Shell_SecondaryTrayWnd") == 0;
            if (!isPrimary && !isSecondary) {
                return TRUE;
            }

            HWND hBridge = FindWindowEx(
                hWnd, nullptr, L"Windows.UI.Composition.DesktopWindowContentBridge",
                nullptr);
            if (!hBridge) {
                return TRUE;
            }

            if (isPrimary && !p->fallbackBridge) {
                p->fallbackTop = hWnd;
                p->fallbackBridge = hBridge;
            }

            RECT rc{};
            if (GetClientRect(hBridge, &rc)) {
                UINT dpi = GetDpiForWindow(hBridge);
                double bridgeScale = dpi ? (dpi / 96.0) : 1.0;
                int bw = static_cast<int>(std::lround(p->dipW * bridgeScale));
                int bh = static_cast<int>(std::lround(p->dipH * bridgeScale));
                bool sizeMatch =
                    (std::abs(rc.right - p->expectedW) <= 4 &&
                     std::abs(rc.bottom - p->expectedH) <= 4) ||
                    (std::abs(rc.right - bw) <= 4 &&
                     std::abs(rc.bottom - bh) <= 4);
                if (sizeMatch && (!p->bestBridge || isPrimary)) {
                    p->bestTop = hWnd;
                    p->bestBridge = hBridge;
                }
            }
            return TRUE;
        },
        reinterpret_cast<LPARAM>(&info));

    HWND chosenTop = info.bestTop ? info.bestTop : info.fallbackTop;
    HWND chosenBridge = info.bestBridge ? info.bestBridge : info.fallbackBridge;
    if (outTopTaskbarWnd) {
        *outTopTaskbarWnd = chosenTop;
    }
    return chosenBridge;
}

bool ComputeTrayScreenRect(FrameworkElement const& trayGrid,
                           HWND hBridge,
                           RECT* outRect) {
    if (!trayGrid || !hBridge || !outRect) {
        return false;
    }
    try {
        auto xamlRoot = trayGrid.XamlRoot();
        if (!xamlRoot) {
            return false;
        }
        auto content = xamlRoot.Content();
        if (!content) {
            return false;
        }

        double w = trayGrid.ActualWidth();
        double h = trayGrid.ActualHeight();
        if (w <= 0 || h <= 0) {
            return false;
        }

        auto bounds =
            trayGrid.TransformToVisual(content).TransformBounds(
                {0.0f, 0.0f, static_cast<float>(w), static_cast<float>(h)});
        if (bounds.Width <= 0 || bounds.Height <= 0) {
            return false;
        }

        UINT dpi = GetDpiForWindow(hBridge);
        double scale = dpi ? (dpi / 96.0) : xamlRoot.RasterizationScale();
        if (scale <= 0.0) {
            return false;
        }

        POINT origin{0, 0};
        if (!ClientToScreen(hBridge, &origin)) {
            return false;
        }

        outRect->left = origin.x + static_cast<LONG>(std::lround(bounds.X * scale));
        outRect->top = origin.y + static_cast<LONG>(std::lround(bounds.Y * scale));
        outRect->right =
            outRect->left + static_cast<LONG>(std::lround(bounds.Width * scale));
        outRect->bottom =
            outRect->top + static_cast<LONG>(std::lround(bounds.Height * scale));
        return outRect->right > outRect->left && outRect->bottom > outRect->top;
    } catch (...) {
        return false;
    }
}

void PublishPrimaryTrayGeometry(TrackedTrayFrame const& tracked) {
    auto trayGrid = tracked.trayGrid.get();
    if (!trayGrid) {
        trayGrid = FindSystemTrayFrameGrid(tracked.trayFrame.get());
    }
    RECT rc{};
    if (trayGrid && ComputeTrayScreenRect(trayGrid, tracked.hBridgeWnd, &rc)) {
        std::lock_guard<std::mutex> lock(g_geomMutex);
        // Only publish interactive primary tray rect when this belongs to
        // Shell_TrayWnd (or if none published yet).
        WCHAR cls[32]{};
        bool isPrimary =
            tracked.hTaskbarWnd &&
            GetClassName(tracked.hTaskbarWnd, cls, ARRAYSIZE(cls)) &&
            _wcsicmp(cls, L"Shell_TrayWnd") == 0;
        if (isPrimary || !g_primaryTrayGeom.valid) {
            g_primaryTrayGeom.hTaskbarWnd = tracked.hTaskbarWnd;
            g_primaryTrayGeom.trayScreenRect = rc;
            g_primaryTrayGeom.valid = true;
        }
    }
}

void ApplyPolarityToTrackedTrays(Polarity mode, bool force) {
    if (mode == Polarity::Unset || g_unloading.load(std::memory_order_acquire)) {
        return;
    }

    Settings s;
    {
        std::lock_guard<std::mutex> lock(g_settingsMutex);
        s = g_settings;
    }
    EnsureUiBrushes(s);
    uint64_t gen = g_settingsGeneration.load(std::memory_order_acquire);
    Media::SolidColorBrush targetBrush =
        (mode == Polarity::DarkOnBright) ? g_cachedDarkBrush : g_cachedLightBrush;

    // Reap dead entries cleanly.
    std::erase_if(g_trackedTrays, [](std::unique_ptr<TrackedTrayFrame> const& t) {
        return !t || !t->trayFrame.get();
    });

    for (auto& trayPtr : g_trackedTrays) {
        TrackedTrayFrame& tray = *trayPtr;
        auto frame = tray.trayFrame.get();
        if (!frame) {
            continue;
        }
        auto grid = tray.trayGrid.get();
        if (!grid) {
            grid = FindSystemTrayFrameGrid(frame);
            if (!grid) {
                continue;
            }
            tray.trayGrid = winrt::make_weak(grid);
        }

        int nodeCount = CountSubtreeNodesQuick(grid);
        if (!force &&
            tray.lastAppliedPolarity == mode &&
            tray.lastAppliedGen == gen &&
            tray.lastElementCount == nodeCount) {
            continue;
        }

        if (s.adaptRequestedTheme) {
            try {
                ElementTheme desiredTheme = (mode == Polarity::DarkOnBright)
                                                ? ElementTheme::Light
                                                : ElementTheme::Dark;
                if (grid.RequestedTheme() != desiredTheme) {
                    grid.RequestedTheme(desiredTheme);
                }
                TrackOverride(grid, OverriddenElementRecord::Kind::TrayGridTheme);
            } catch (...) {
            }
        } else if (WasOverriddenByUs(
                       grid, OverriddenElementRecord::Kind::TrayGridTheme)) {
            UntrackAndClear(grid, FrameworkElement::RequestedThemeProperty(),
                            OverriddenElementRecord::Kind::TrayGridTheme);
        }

        int visited = 0;
        ApplyContrastRecursive(grid, targetBrush,
                               /*inBattery=*/false,
                               /*inAccentOverlay=*/false, visited);

        tray.lastAppliedPolarity = mode;
        tray.lastAppliedGen = gen;
        tray.lastElementCount = nodeCount;
    }
}

LRESULT CALLBACK TaskbarSubclassProc(HWND hWnd,
                                     UINT uMsg,
                                     WPARAM wParam,
                                     LPARAM lParam,
                                     DWORD_PTR) {
    if (uMsg == g_applyThemeMsg) {
        if (!g_unloading.load(std::memory_order_acquire)) {
            Polarity desired = static_cast<Polarity>(wParam);
            bool force = (lParam != 0);
            for (auto& tray : g_trackedTrays) {
                PublishPrimaryTrayGeometry(*tray);
            }
            ApplyPolarityToTrackedTrays(desired, force);
        }
        return 0;
    } else if (uMsg == WM_NCDESTROY) {
        g_subclassedTaskbarWnds.erase(hWnd);
    }

    return DefSubclassProc(hWnd, uMsg, wParam, lParam);
}

void EnsureTaskbarSubclass(HWND hTaskbarWnd) {
    if (!hTaskbarWnd || g_subclassedTaskbarWnds.contains(hTaskbarWnd)) {
        return;
    }
    if (WindhawkUtils::SetWindowSubclassFromAnyThread(
            hTaskbarWnd, TaskbarSubclassProc, 0)) {
        g_subclassedTaskbarWnds.insert(hTaskbarWnd);
    }
}

void RegisterOrUpdateTrackedTray(void* pThis, FrameworkElement const& trayFrame) {
    if (!trayFrame) {
        return;
    }
    XamlRoot xamlRoot = nullptr;
    try {
        xamlRoot = trayFrame.XamlRoot();
    } catch (...) {
    }
    if (!xamlRoot) {
        return;
    }

    TrackedTrayFrame* entry = nullptr;
    for (auto& t : g_trackedTrays) {
        if (t->rawKey == pThis) {
            entry = t.get();
            break;
        }
    }

    bool newlyAdded = false;
    if (!entry) {
        auto item = std::make_unique<TrackedTrayFrame>();
        entry = item.get();
        entry->rawKey = pThis;
        entry->trayFrame = winrt::make_weak(trayFrame);
        g_trackedTrays.push_back(std::move(item));
        newlyAdded = true;

        void* rawKey = pThis;
        entry->layoutUpdatedRevoker = trayFrame.LayoutUpdated(
            winrt::auto_revoke,
            [rawKey](winrt::Windows::Foundation::IInspectable const&,
                     winrt::Windows::Foundation::IInspectable const&) {
                if (g_unloading.load(std::memory_order_acquire)) {
                    return;
                }
                for (auto& t : g_trackedTrays) {
                    if (t && t->rawKey == rawKey) {
                        PublishPrimaryTrayGeometry(*t);
                        break;
                    }
                }
            });
    }

    if (!entry->hBridgeWnd || !IsWindow(entry->hBridgeWnd)) {
        HWND topWnd = nullptr;
        HWND bridgeWnd = ResolveTaskbarBridgeForThread(xamlRoot, &topWnd);
        entry->hTaskbarWnd = topWnd;
        entry->hBridgeWnd = bridgeWnd;
        if (topWnd) {
            EnsureTaskbarSubclass(topWnd);
        }
    }

    auto grid = FindSystemTrayFrameGrid(trayFrame);
    if (grid) {
        entry->trayGrid = winrt::make_weak(grid);
    }

    PublishPrimaryTrayGeometry(*entry);

    if (newlyAdded && g_wakeEvent) {
        SetEvent(g_wakeEvent);
    }

    Polarity active = g_desiredPolarity.load(std::memory_order_acquire);
    if (active != Polarity::Unset) {
        ApplyPolarityToTrackedTrays(active, /*force=*/false);
    }
}

using SystemTrayFrame_MeasureOverride_t =
    int(WINAPI*)(void* pThis,
                 winrt::Windows::Foundation::Size size,
                 winrt::Windows::Foundation::Size* resultSize);
SystemTrayFrame_MeasureOverride_t SystemTrayFrame_MeasureOverride_Original;

int WINAPI SystemTrayFrame_MeasureOverride_Hook(
    void* pThis,
    winrt::Windows::Foundation::Size size,
    winrt::Windows::Foundation::Size* resultSize) {
    g_hookCallCounter.fetch_add(1, std::memory_order_acq_rel);

    int ret = SystemTrayFrame_MeasureOverride_Original(pThis, size, resultSize);

    if (!g_unloading.load(std::memory_order_acquire)) {
        FrameworkElement trayFrame{nullptr};
        ((IUnknown*)pThis)
            ->QueryInterface(winrt::guid_of<FrameworkElement>(),
                             winrt::put_abi(trayFrame));
        if (trayFrame) {
            RegisterOrUpdateTrackedTray(pThis, trayFrame);
        }
    }

    g_hookCallCounter.fetch_sub(1, std::memory_order_acq_rel);
    return ret;
}

// ---------- Worker Thread: Event-Driven & Throttled Luminance Sampler ----------

bool IsWindowCloaked(HWND hWnd) {
    BOOL cloaked = FALSE;
    return SUCCEEDED(
               DwmGetWindowAttribute(hWnd, DWMWA_CLOAKED, &cloaked, sizeof(cloaked))) &&
           cloaked;
}

bool IsFullscreenWindowCoveringMonitor(HMONITOR monitor) {
    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    if (!GetMonitorInfo(monitor, &mi)) {
        return false;
    }

    HWND hFg = GetForegroundWindow();
    if (!hFg || !IsWindowVisible(hFg) || IsIconic(hFg) || IsWindowCloaked(hFg)) {
        return false;
    }
    if (hFg == GetShellWindow()) {
        return false;
    }

    WCHAR cls[32]{};
    if (GetClassName(hFg, cls, ARRAYSIZE(cls))) {
        if (_wcsicmp(cls, L"Shell_TrayWnd") == 0 ||
            _wcsicmp(cls, L"Shell_SecondaryTrayWnd") == 0 ||
            _wcsicmp(cls, L"Progman") == 0 ||
            _wcsicmp(cls, L"WorkerW") == 0) {
            return false;
        }
    }

    if (MonitorFromWindow(hFg, MONITOR_DEFAULTTONEAREST) != monitor) {
        return false;
    }

    RECT fgRect{};
    if (FAILED(DwmGetWindowAttribute(hFg, DWMWA_EXTENDED_FRAME_BOUNDS, &fgRect,
                                     sizeof(fgRect)))) {
        if (!GetWindowRect(hFg, &fgRect)) {
            return false;
        }
    }

    return fgRect.left <= mi.rcMonitor.left &&
           fgRect.top <= mi.rcMonitor.top &&
           fgRect.right >= mi.rcMonitor.right &&
           fgRect.bottom >= mi.rcMonitor.bottom;
}

struct ReusableCaptureBuffer {
    static constexpr int kMaxW = 768;
    static constexpr int kMaxH = 192;

    HDC hMemDC = nullptr;
    HBITMAP hDib = nullptr;
    HGDIOBJ hOldObj = nullptr;
    uint8_t* pBits = nullptr;

    ~ReusableCaptureBuffer() { Release(); }

    bool EnsureInitialized() {
        if (hMemDC && hDib && pBits) {
            return true;
        }

        hMemDC = CreateCompatibleDC(nullptr);
        if (!hMemDC) {
            return false;
        }

        BITMAPINFO bmi{};
        bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
        bmi.bmiHeader.biWidth = kMaxW;
        bmi.bmiHeader.biHeight = -kMaxH;  // Top-down 32bpp BGRA
        bmi.bmiHeader.biPlanes = 1;
        bmi.bmiHeader.biBitCount = 32;
        bmi.bmiHeader.biCompression = BI_RGB;

        void* bits = nullptr;
        hDib = CreateDIBSection(hMemDC, &bmi, DIB_RGB_COLORS, &bits, nullptr, 0);
        if (!hDib || !bits) {
            Release();
            return false;
        }

        pBits = static_cast<uint8_t*>(bits);
        hOldObj = SelectObject(hMemDC, hDib);
        return true;
    }

    void Release() {
        if (hMemDC && hOldObj) {
            SelectObject(hMemDC, hOldObj);
            hOldObj = nullptr;
        }
        if (hDib) {
            DeleteObject(hDib);
            hDib = nullptr;
        }
        if (hMemDC) {
            DeleteDC(hMemDC);
            hMemDC = nullptr;
        }
        pBits = nullptr;
    }
};

// Samples the interior of `trayRect`, computing the 20%..80% trimmed Rec.709
// luminance average so clock/icon foregrounds never trigger self-oscillation.
bool SampleTrayAreaLuminance(ReusableCaptureBuffer& buf,
                             RECT const& trayRect,
                             int* outLuma) {
    if (!outLuma || !buf.EnsureInitialized()) {
        return false;
    }

    int w = trayRect.right - trayRect.left;
    int h = trayRect.bottom - trayRect.top;
    if (w <= 16 || h <= 12) {
        return false;
    }

    // Inset slightly so pill rim strokes don't bias luminance.
    int insetX = std::min(8, w / 8);
    int insetY = std::min(5, h / 6);
    int sx = trayRect.left + insetX;
    int sy = trayRect.top + insetY;
    int sw = w - 2 * insetX;
    int sh = h - 2 * insetY;
    if (sw <= 4 || sh <= 4) {
        return false;
    }

    int capW = std::min(sw, ReusableCaptureBuffer::kMaxW);
    int capH = std::min(sh, ReusableCaptureBuffer::kMaxH);

    HDC hScreenDC = GetDC(nullptr);
    if (!hScreenDC) {
        return false;
    }

    BOOL ok = FALSE;
    if (sw <= ReusableCaptureBuffer::kMaxW &&
        sh <= ReusableCaptureBuffer::kMaxH) {
        ok = BitBlt(buf.hMemDC, 0, 0, capW, capH, hScreenDC, sx, sy, SRCCOPY);
    } else {
        SetStretchBltMode(buf.hMemDC, COLORONCOLOR);
        ok = StretchBlt(buf.hMemDC, 0, 0, capW, capH, hScreenDC, sx, sy, sw,
                        sh, SRCCOPY);
    }
    ReleaseDC(nullptr, hScreenDC);

    if (!ok) {
        return false;
    }

    uint32_t hist[256] = {};
    uint32_t total = 0;

    int stepX = std::max(1, capW / 96);
    int stepY = std::max(1, capH / 24);
    const int strideBytes = ReusableCaptureBuffer::kMaxW * 4;

    for (int y = 0; y < capH; y += stepY) {
        const uint8_t* row = buf.pBits + y * strideBytes;
        for (int x = 0; x < capW; x += stepX) {
            const uint8_t* px = row + x * 4;
            uint32_t b = px[0];
            uint32_t g = px[1];
            uint32_t r = px[2];
            uint32_t luma = (2126u * r + 7152u * g + 722u * b + 5000u) / 10000u;
            if (luma > 255u) {
                luma = 255u;
            }
            hist[luma]++;
            total++;
        }
    }

    if (total == 0) {
        return false;
    }

    // Average only the middle 60% of samples (trim top 20% and bottom 20%).
    uint32_t loCut = total / 5;
    uint32_t hiCut = total - (total / 5);
    if (hiCut <= loCut) {
        loCut = 0;
        hiCut = total;
    }

    uint64_t sum = 0;
    uint64_t kept = 0;
    uint32_t seen = 0;

    for (uint32_t val = 0; val < 256; val++) {
        uint32_t cnt = hist[val];
        if (!cnt) {
            continue;
        }
        uint32_t start = seen;
        uint32_t end = seen + cnt;
        seen = end;

        if (end <= loCut) {
            continue;
        }
        if (start >= hiCut) {
            break;
        }

        uint32_t clippedStart = std::max(start, loCut);
        uint32_t clippedEnd = std::min(end, hiCut);
        uint32_t take = clippedEnd - clippedStart;
        sum += static_cast<uint64_t>(val) * take;
        kept += take;
    }

    if (kept == 0) {
        return false;
    }

    *outLuma = static_cast<int>(sum / kept);
    return true;
}

std::atomic<ULONGLONG> g_lastLocationEventTick{0};

void CALLBACK WinEventProc(HWINEVENTHOOK,
                           DWORD event,
                           HWND hWnd,
                           LONG idObject,
                           LONG idChild,
                           DWORD,
                           DWORD) {
    if (idObject != OBJID_WINDOW || idChild != CHILDID_SELF || !g_wakeEvent) {
        return;
    }
    if (event == EVENT_OBJECT_LOCATIONCHANGE) {
        if (hWnd != GetForegroundWindow()) {
            return;
        }
        ULONGLONG now = GetTickCount64();
        ULONGLONG prev = g_lastLocationEventTick.load(std::memory_order_relaxed);
        if (now - prev < 90) {
            return;
        }
        g_lastLocationEventTick.store(now, std::memory_order_relaxed);
    }
    SetEvent(g_wakeEvent);
}

LRESULT CALLBACK HelperWndProc(HWND hWnd,
                               UINT uMsg,
                               WPARAM wParam,
                               LPARAM lParam) {
    if (uMsg == WM_POWERBROADCAST && wParam == PBT_POWERSETTINGCHANGE &&
        lParam) {
        const auto* pbs = reinterpret_cast<const POWERBROADCAST_SETTING*>(lParam);
        if (IsEqualGUID(pbs->PowerSetting, kGuidConsoleDisplayState) &&
            pbs->DataLength >= sizeof(DWORD)) {
            DWORD state = *reinterpret_cast<const DWORD*>(pbs->Data);
            bool on = (state != 0);
            g_displayOn.store(on, std::memory_order_release);
            if (on && g_wakeEvent) {
                SetEvent(g_wakeEvent);
            }
        }
        return TRUE;
    }
    return DefWindowProc(hWnd, uMsg, wParam, lParam);
}

DWORD WINAPI SamplerThreadProc(LPVOID) {
    WNDCLASSEX wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = HelperWndProc;
    wc.hInstance = GetModuleHandle(nullptr);
    wc.lpszClassName = L"WindhawkAdaptiveTrayHelper_" WH_MOD_ID;
    WNDCLASSEX existingWc{};
    existingWc.cbSize = sizeof(existingWc);
    if (!GetClassInfoEx(wc.hInstance, wc.lpszClassName, &existingWc)) {
        RegisterClassEx(&wc);
    }

    HWND hHelperWnd =
        CreateWindowEx(0, wc.lpszClassName, L"", WS_POPUP, 0, 0, 0, 0, nullptr,
                       nullptr, wc.hInstance, nullptr);
    HPOWERNOTIFY hPowerNotify = nullptr;
    if (hHelperWnd) {
        hPowerNotify = RegisterPowerSettingNotification(
            hHelperWnd, &kGuidConsoleDisplayState, DEVICE_NOTIFY_WINDOW_HANDLE);
    }

    std::vector<HWINEVENTHOOK> eventHooks;
    auto addHook = [&](DWORD evMin, DWORD evMax) {
        if (HWINEVENTHOOK h = SetWinEventHook(
                evMin, evMax, nullptr, WinEventProc, 0, 0,
                WINEVENT_OUTOFCONTEXT | WINEVENT_SKIPOWNPROCESS)) {
            eventHooks.push_back(h);
        }
    };
    addHook(EVENT_SYSTEM_FOREGROUND, EVENT_SYSTEM_FOREGROUND);
    addHook(EVENT_SYSTEM_MOVESIZEEND, EVENT_SYSTEM_MOVESIZEEND);
    addHook(EVENT_SYSTEM_MINIMIZESTART, EVENT_SYSTEM_MINIMIZEEND);
    addHook(EVENT_SYSTEM_DESKTOPSWITCH, EVENT_SYSTEM_DESKTOPSWITCH);
    addHook(EVENT_OBJECT_SHOW, EVENT_OBJECT_HIDE);
    addHook(EVENT_OBJECT_LOCATIONCHANGE, EVENT_OBJECT_LOCATIONCHANGE);
    addHook(EVENT_OBJECT_CLOAKED, EVENT_OBJECT_UNCLOAKED);

    ReusableCaptureBuffer captureBuf;
    uint64_t lastSentSettingsGen = 0;

    while (!g_unloading.load(std::memory_order_acquire)) {
        Settings s;
        {
            std::lock_guard<std::mutex> lock(g_settingsMutex);
            s = g_settings;
        }
        uint64_t settingsGen =
            g_settingsGeneration.load(std::memory_order_acquire);

        bool canSample = true;
        if (s.pauseWhenDisplayOff &&
            !g_displayOn.load(std::memory_order_acquire)) {
            canSample = false;
        }

        if (canSample) {
            QUERY_USER_NOTIFICATION_STATE quns = QUNS_ACCEPTS_NOTIFICATIONS;
            if (SUCCEEDED(SHQueryUserNotificationState(&quns))) {
                if (quns == QUNS_RUNNING_D3D_FULL_SCREEN ||
                    quns == QUNS_PRESENTATION_MODE) {
                    canSample = false;
                }
            }
        }

        TrayGeometrySnapshot geom;
        {
            std::lock_guard<std::mutex> lock(g_geomMutex);
            geom = g_primaryTrayGeom;
        }

        if (canSample &&
            (!geom.valid || !geom.hTaskbarWnd || !IsWindow(geom.hTaskbarWnd) ||
             !IsWindowVisible(geom.hTaskbarWnd) ||
             IsWindowCloaked(geom.hTaskbarWnd))) {
            canSample = false;
        }

        HMONITOR monitor = nullptr;
        RECT taskbarWndRect{};
        if (canSample) {
            monitor =
                MonitorFromWindow(geom.hTaskbarWnd, MONITOR_DEFAULTTONEAREST);
            MONITORINFO mi{};
            mi.cbSize = sizeof(mi);
            if (!monitor || !GetMonitorInfo(monitor, &mi) ||
                !GetWindowRect(geom.hTaskbarWnd, &taskbarWndRect)) {
                canSample = false;
            } else {
                // Skip if taskbar is slid offscreen by auto-hide or tray rect is
                // outside monitor bounds.
                RECT clippedTray{};
                if (!IntersectRect(&clippedTray, &geom.trayScreenRect,
                                   &mi.rcMonitor) ||
                    taskbarWndRect.top >= mi.rcMonitor.bottom - 2 ||
                    taskbarWndRect.bottom <= mi.rcMonitor.top + 2) {
                    canSample = false;
                } else {
                    geom.trayScreenRect = clippedTray;
                }
            }
        }

        if (canSample && s.pauseOnFullscreen && monitor &&
            IsFullscreenWindowCoveringMonitor(monitor)) {
            canSample = false;
        }

        if (canSample) {
            int luma = 0;
            if (SampleTrayAreaLuminance(captureBuf, geom.trayScreenRect, &luma)) {
                Polarity current =
                    g_desiredPolarity.load(std::memory_order_acquire);
                Polarity next = current;

                if (current == Polarity::Unset) {
                    int mid = (s.brightThreshold + s.darkThreshold) / 2;
                    next = (luma >= mid) ? Polarity::DarkOnBright
                                         : Polarity::LightOnDark;
                } else if (current == Polarity::LightOnDark &&
                           luma >= s.brightThreshold) {
                    next = Polarity::DarkOnBright;
                } else if (current == Polarity::DarkOnBright &&
                           luma <= s.darkThreshold) {
                    next = Polarity::LightOnDark;
                }

                bool needApply =
                    (next != current) || (lastSentSettingsGen != settingsGen);
                if (needApply && next != Polarity::Unset) {
                    g_desiredPolarity.store(next, std::memory_order_release);
                    bool force = (lastSentSettingsGen != settingsGen);
                    lastSentSettingsGen = settingsGen;
                    PostMessage(geom.hTaskbarWnd, g_applyThemeMsg,
                                static_cast<WPARAM>(next), force ? 1 : 0);
                }
            }
        }

        DWORD waitTimeout =
            (!s.pauseWhenDisplayOff || g_displayOn.load(std::memory_order_acquire))
                ? static_cast<DWORD>(s.pollIntervalMs)
                : 3000;

        HANDLE waitHandles[2] = {g_stopEvent, g_wakeEvent};
        DWORD waitResult = MsgWaitForMultipleObjectsEx(
            2, waitHandles, waitTimeout, QS_ALLINPUT, MWMO_INPUTAVAILABLE);
        if (waitResult == WAIT_OBJECT_0) {
            break;
        }
        if (waitResult == WAIT_OBJECT_0 + 2) {
            MSG msg;
            while (PeekMessage(&msg, nullptr, 0, 0, PM_REMOVE)) {
                if (msg.message == WM_QUIT) {
                    goto exit_loop;
                }
                TranslateMessage(&msg);
                DispatchMessage(&msg);
            }
        }
    }

exit_loop:
    for (HWINEVENTHOOK h : eventHooks) {
        UnhookWinEvent(h);
    }
    if (hPowerNotify) {
        UnregisterPowerSettingNotification(hPowerNotify);
    }
    if (hHelperWnd) {
        DestroyWindow(hHelperWnd);
    }
    UnregisterClass(wc.lpszClassName, wc.hInstance);
    captureBuf.Release();
    return 0;
}

void StartWorkerThread() {
    if (g_workerThread) {
        return;
    }
    g_wakeEvent = CreateEvent(nullptr, FALSE, FALSE, nullptr);
    g_stopEvent = CreateEvent(nullptr, TRUE, FALSE, nullptr);
    g_workerThread =
        CreateThread(nullptr, 0, SamplerThreadProc, nullptr, 0, &g_workerThreadId);
}

void StopWorkerThread() {
    if (!g_workerThread) {
        return;
    }
    if (g_stopEvent) {
        SetEvent(g_stopEvent);
    }
    if (g_workerThreadId) {
        PostThreadMessage(g_workerThreadId, WM_QUIT, 0, 0);
    }
    WaitForSingleObject(g_workerThread, 3000);
    CloseHandle(g_workerThread);
    g_workerThread = nullptr;
    g_workerThreadId = 0;

    if (g_wakeEvent) {
        CloseHandle(g_wakeEvent);
        g_wakeEvent = nullptr;
    }
    if (g_stopEvent) {
        CloseHandle(g_stopEvent);
        g_stopEvent = nullptr;
    }
}

// ---------- Module Discovery & Windhawk Entry Points ----------

VS_FIXEDFILEINFO* GetModuleVersionInfo(HMODULE hModule) {
    void* pFixedFileInfo = nullptr;
    UINT uPtrLen = 0;
    HRSRC hRes =
        FindResource(hModule, MAKEINTRESOURCE(VS_VERSION_INFO), RT_VERSION);
    if (hRes) {
        HGLOBAL hGlob = LoadResource(hModule, hRes);
        if (hGlob) {
            void* pData = LockResource(hGlob);
            if (pData &&
                (!VerQueryValue(pData, L"\\", &pFixedFileInfo, &uPtrLen) ||
                 uPtrLen == 0)) {
                pFixedFileInfo = nullptr;
            }
        }
    }
    return static_cast<VS_FIXEDFILEINFO*>(pFixedFileInfo);
}

HMODULE GetSystemTrayModuleHandle() {
    HMODULE module = GetModuleHandle(L"SystemTray.dll");
    if (!module) {
        module = GetModuleHandle(L"Taskbar.View.dll");
        if (module) {
            VS_FIXEDFILEINFO* ffi = GetModuleVersionInfo(module);
            WORD major = ffi ? HIWORD(ffi->dwFileVersionMS) : 0;
            if (!major || major >= 2604) {
                module = nullptr;
            }
        }
    }
    if (!module) {
        module = GetModuleHandle(L"ExplorerExtensions.dll");
    }
    return module;
}

bool HookSystemTraySymbols(HMODULE module) {
    WindhawkUtils::SYMBOL_HOOK symbolHooks[] = {
        {
            {LR"(public: virtual int __cdecl winrt::impl::produce<struct winrt::SystemTray::implementation::SystemTrayFrame,struct winrt::Windows::UI::Xaml::IFrameworkElementOverrides>::MeasureOverride(struct winrt::Windows::Foundation::Size,struct winrt::Windows::Foundation::Size *))"},
            &SystemTrayFrame_MeasureOverride_Original,
            SystemTrayFrame_MeasureOverride_Hook,
        },
    };

    if (!WindhawkUtils::HookSymbols(module, symbolHooks, ARRAYSIZE(symbolHooks))) {
        Wh_Log(L"AdaptiveTray: HookSymbols failed");
        return false;
    }
    Wh_Log(L"AdaptiveTray: Hooked SystemTrayFrame::MeasureOverride");
    return true;
}

using LoadLibraryExW_t = decltype(&LoadLibraryExW);
LoadLibraryExW_t LoadLibraryExW_Original;

HMODULE WINAPI LoadLibraryExW_Hook(LPCWSTR lpLibFileName,
                                   HANDLE hFile,
                                   DWORD dwFlags) {
    HMODULE module = LoadLibraryExW_Original(lpLibFileName, hFile, dwFlags);
    if (module && !g_systemTrayModuleHooked.load(std::memory_order_acquire) &&
        GetSystemTrayModuleHandle() == module) {
        if (!g_systemTrayModuleHooked.exchange(true)) {
            if (HookSystemTraySymbols(module)) {
                Wh_ApplyHookOperations();
            }
        }
    }
    return module;
}

typedef void (*RunFromWindowThreadProc_t)(PVOID);

bool RunFromWindowThread(HWND hWnd,
                         RunFromWindowThreadProc_t proc,
                         PVOID procParam) {
    static const UINT runMsg =
        RegisterWindowMessage(L"Windhawk_RunFromWindowThread_" WH_MOD_ID);
    struct Param {
        RunFromWindowThreadProc_t proc;
        PVOID procParam;
    };

    DWORD tid = GetWindowThreadProcessId(hWnd, nullptr);
    if (!tid) {
        return false;
    }
    if (tid == GetCurrentThreadId()) {
        proc(procParam);
        return true;
    }

    HHOOK hook = SetWindowsHookEx(
        WH_CALLWNDPROC,
        [](int nCode, WPARAM wParam, LPARAM lParam) -> LRESULT {
            if (nCode == HC_ACTION) {
                const auto* cwp = reinterpret_cast<const CWPSTRUCT*>(lParam);
                if (cwp->message == runMsg) {
                    auto* p = reinterpret_cast<Param*>(cwp->lParam);
                    p->proc(p->procParam);
                }
            }
            return CallNextHookEx(nullptr, nCode, wParam, lParam);
        },
        nullptr, tid);
    if (!hook) {
        return false;
    }

    Param p{proc, procParam};
    SendMessage(hWnd, runMsg, 0, reinterpret_cast<LPARAM>(&p));
    UnhookWindowsHookEx(hook);
    return true;
}

BOOL Wh_ModInit() {
    Wh_Log(L"AdaptiveTray: Wh_ModInit");
    LoadSettings();

    if (HMODULE sysTrayMod = GetSystemTrayModuleHandle()) {
        g_systemTrayModuleHooked = true;
        if (!HookSystemTraySymbols(sysTrayMod)) {
            return FALSE;
        }
    } else {
        HMODULE kernelBase = GetModuleHandle(L"kernelbase.dll");
        auto pLoadLibraryExW = reinterpret_cast<LoadLibraryExW_t>(
            GetProcAddress(kernelBase, "LoadLibraryExW"));
        WindhawkUtils::SetFunctionHook(pLoadLibraryExW, LoadLibraryExW_Hook,
                                       &LoadLibraryExW_Original);
    }

    return TRUE;
}

void Wh_ModAfterInit() {
    Wh_Log(L"AdaptiveTray: Wh_ModAfterInit");

    if (!g_systemTrayModuleHooked) {
        if (HMODULE sysTrayMod = GetSystemTrayModuleHandle()) {
            if (!g_systemTrayModuleHooked.exchange(true)) {
                if (HookSystemTraySymbols(sysTrayMod)) {
                    Wh_ApplyHookOperations();
                }
            }
        }
    }

    StartWorkerThread();

    // Prompt Explorer to run a layout pass immediately so SystemTrayFrame is
    // captured right away even if clock seconds are off.
    if (HWND hTaskbarWnd = FindCurrentProcessPrimaryTaskbarWnd()) {
        HWND hReBar = FindWindowEx(hTaskbarWnd, nullptr, L"ReBarWindow32", nullptr);
        if (hReBar) {
            HWND hTaskSw = FindWindowEx(hReBar, nullptr, L"MSTaskSwWClass", nullptr);
            if (hTaskSw) {
                SendNotifyMessage(hTaskSw, 0x452, 3, 0);
            }
        }
    }
}

void Wh_ModBeforeUninit() {
    Wh_Log(L"AdaptiveTray: Wh_ModBeforeUninit");
    g_unloading.store(true, std::memory_order_release);

    StopWorkerThread();

    if (HWND hTaskbarWnd = FindCurrentProcessPrimaryTaskbarWnd()) {
        RunFromWindowThread(
            hTaskbarWnd,
            [](PVOID) {
                ClearAllOverridesOnUIThread();
                g_cachedDarkBrush = nullptr;
                g_cachedLightBrush = nullptr;
                for (HWND hWnd : g_subclassedTaskbarWnds) {
                    if (IsWindow(hWnd)) {
                        WindhawkUtils::RemoveWindowSubclassFromAnyThread(
                            hWnd, TaskbarSubclassProc);
                    }
                }
                g_subclassedTaskbarWnds.clear();
                g_trackedTrays.clear();
            },
            nullptr);
    }
}

void Wh_ModUninit() {
    while (g_hookCallCounter.load(std::memory_order_acquire) > 0) {
        Sleep(50);
    }
}

void Wh_ModSettingsChanged() {
    Wh_Log(L"AdaptiveTray: Wh_ModSettingsChanged");
    LoadSettings();
    if (g_wakeEvent) {
        SetEvent(g_wakeEvent);
    }
}