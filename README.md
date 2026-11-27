# Taskbar Tray Adaptive Contrast

A lightweight [Windhawk](https://windhawk.net/) mod for Windows 11 that automatically adapts the foreground color of the taskbar notification area (System Tray icons, Wi-Fi, volume, chevron, battery outline/percentage, and clock/date text) based on the brightness of whatever window or wallpaper sits directly behind it.

Designed specifically for translucent, blur, acrylic, and **Liquid Glass** taskbar setups where fixed white or fixed black text becomes unreadable over bright or dark content.

## Features

- **Real-time Adaptive Contrast**: Samples only the screen bounding box behind `SystemTrayFrameGrid` and computes a trimmed Rec.709 luminance mean (middle 60% of pixels) to avoid highlight outliers and self-feedback flicker.
- **Flicker-Free Hysteresis**: Separate bright (`155`) and dark (`105`) luminance thresholds prevent rapid switching on borderline wallpapers.
- **Preserves Semantic Colors**: Monochrome tray icons, battery outline/percentage text, and clock/date text switch between crisp dark charcoal (`#141414`) and crisp white (`#FFFFFF`), while keeping semantic battery charging (green), battery saver (amber), and critical (red) indicator fills intact.
- **Conflict-Free Architecture**: Does **not** open a second XAML Diagnostics session on `explorer.exe`. Hooks `SystemTrayFrame::MeasureOverride` directly alongside:
  - **Windows 11 Taskbar Styler**
  - **Taskbar dock animation**
  - **Taskbar height and icon size**
- **Minimal CPU & Memory Footprint**: Reuses a single capture DIB (`768x192` max) with zero per-tick allocations or GDI leaks, wakes on foreground/move window events (`SetWinEventHook`), and automatically pauses when the display is off, the taskbar auto-hides, or a fullscreen app covers the monitor.
- **Clean Toggle Support**: Restores overridden tray properties, removes subclasses, unhooks WinEvents, and frees all handles cleanly when disabled or unloaded.

## Screenshots

> _Add screenshots showing light-background dark tray icons vs. dark-background white tray icons here (for example `docs/light-backdrop.png` and `docs/dark-backdrop.png`)._

```markdown
![Adaptive contrast on bright background](docs/light-backdrop.png)
![Adaptive contrast on dark background](docs/dark-backdrop.png)
```

## Installation

### From Windhawk Mods Catalog (once published)
1. Install [Windhawk](https://windhawk.net/).
2. Search for **Taskbar Tray Adaptive Contrast** in the Windhawk **Explore** tab and click **Install**.

### Manual Installation
1. Open Windhawk and click **Create a new mod** (at the bottom right of the main screen).
2. Replace the template editor contents with the full contents of [`taskbar-tray-adaptive-contrast.wh.cpp`](./taskbar-tray-adaptive-contrast.wh.cpp).
3. Click **Compile mod** and then **Exit editing mode**.

## Customization Settings

| Setting | Default | Description |
| --- | --- | --- |
| **Foreground color on bright backgrounds** (`darkForeground`) | `#141414` | Hex color (`#RRGGBB` or `#AARRGGBB`) applied when background luminance meets or exceeds the bright threshold. |
| **Foreground color on dark backgrounds** (`lightForeground`) | `#FFFFFF` | Hex color (`#RRGGBB` or `#AARRGGBB`) applied when background luminance drops to or below the dark threshold. |
| **Bright threshold** (`brightThreshold`) | `155` | Rec.709 luminance (`0`–`255`) at which the tray switches to the dark foreground color. |
| **Dark threshold** (`darkThreshold`) | `105` | Rec.709 luminance (`0`–`255`) at which the tray switches back to the light foreground color. |
| **Idle sample interval (ms)** (`pollIntervalMs`) | `400` | Fallback polling interval while active; window focus switches and window drags also trigger immediate sampling. |
| **Adapt SystemTrayFrameGrid RequestedTheme** (`adaptRequestedTheme`) | `true` | Switches `Light`/`Dark` theme semantics on `SystemTrayFrameGrid` so hover plates and charging green fills match the backdrop. |
| **Pause when fullscreen app covers taskbar** (`pauseOnFullscreen`) | `true` | Suspends luminance sampling while a fullscreen window covers the taskbar monitor. |
| **Pause when display is off** (`pauseWhenDisplayOff`) | `true` | Suspends sampling on `GUID_CONSOLE_DISPLAY_STATE` display-off transitions. |

## Requirements & Compatibility

- Windows 11 (x86-64 `explorer.exe`)
- Windhawk v1.4+
- Compatible with **Windows 11 Taskbar Styler**, **Taskbar dock animation**, and **Taskbar height and icon size**.

## License

Licensed under the [MIT License](./LICENSE).
