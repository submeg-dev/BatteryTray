#pragma once
#include "state.h"

enum class TrayDeviceKind {
    Mouse = 0,
    Headphones = 1
};

// Renders a crisp DPI-native Direct2D/DirectWrite numeric battery HICON with a clean
// 2px progress micro-bar and mouse/headphones glyph indicator underneath.
// Caller owns the returned HICON and must DestroyIcon() when replacing/exiting.
HICON RenderNumericTrayIcon(TrayDeviceKind kind, int percentage, ItemVisualState state, bool lightTaskbar, UINT dpi = 96);

// Renders a crisp DPI-native Direct2D single minimalist battery HICON colored by worst active status.
HICON RenderMinimalistTrayIcon(int worstActivePct, bool anyActive, bool anyCharging, bool lightTaskbar, UINT dpi = 96);

// Releases cached D2D/DWrite/WIC COM factories explicitly before CoUninitialize().
void ShutdownTrayIconResources();
