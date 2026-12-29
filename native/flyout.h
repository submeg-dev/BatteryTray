#pragma once
#include "state.h"

// Messages posted from BatteryFlyout to ownerHwnd
constexpr UINT WM_APP_REQUEST_REFRESH    = WM_APP + 11;
constexpr UINT WM_APP_TOGGLE_PIN         = WM_APP + 12;
constexpr UINT WM_APP_WIDGET_MOVED       = WM_APP + 13; // wParam = (WPARAM)x, lParam = (LPARAM)y
constexpr UINT WM_APP_SHOW_CONTEXT_MENU  = WM_APP + 14; // wParam = screenX, lParam = screenY

class BatteryFlyout {
public:
    BatteryFlyout();
    ~BatteryFlyout();

    bool Initialize(HINSTANCE hInst, HWND ownerHwnd);
    void Shutdown();

    // Configure pinned widget mode, Z-order layer, and saved coordinates
    void SetWidgetConfig(bool pinned, bool behindWindows, int savedX, int savedY);
    bool IsPinned() const { return pinned_; }
    bool IsBehindWindows() const { return behind_windows_; }

    // Real-time continuous opacity (0%..100%) and dynamic hidden devices filter
    void SetOpacityPct(int opacityPct);
    int GetOpacityPct() const { return opacity_pct_; }
    void SetHiddenDevices(const std::map<std::wstring, bool>& hiddenDevices);

    // Toggles flyout anchored above the clicked tray icon (or near system tray area)
    void Toggle(const RECT& anchorIconRect, const BatterySnapshot& snapshot);
    void Show(const RECT& anchorIconRect, const BatterySnapshot& snapshot);
    void ShowPinnedAtSavedOrDefault(const BatterySnapshot& snapshot);
    void ShowPreviewNoActivate(const RECT& anchorIconRect, const BatterySnapshot& snapshot);
    bool IsPreviewOpen() const { return preview_open_; }
    HWND GetHwnd() const { return hwnd_; }
    void Hide();

    bool IsVisible() const;
    void UpdateSnapshot(const BatterySnapshot& snapshot);
    void RefreshAppearance();

    // Prevents instant re-open when clicking the tray icon while flyout was active
    bool WasJustDeactivatedWithinMs(DWORD ms) const;

private:
    static LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);
    LRESULT HandleMessage(UINT msg, WPARAM wParam, LPARAM lParam);

    void ShowInternal(const RECT& anchorIconRect, const BatterySnapshot& snapshot, bool activateIfUnpinned);
    void ComputeDesiredSizeDip(float& outWidthDip, float& outHeightDip, int& outCols, int& outRows) const;
    void ApplyWindowLayerAndStyles();
    void ApplyLayeredCornerAttributes();
    void UpdateOcclusionAndDesktopVisibility();
    bool IsCompletelyOccluded() const;
    bool EnsureD2DResources();
    bool EnsureDibSurface(int widthPx, int heightPx);
    void DiscardDibSurface();
    void DiscardD2DRenderTarget();
    void RenderAndPresent();
    void UpdateHitRects();

    HINSTANCE hinst_ = nullptr;
    HWND owner_hwnd_ = nullptr;
    HWND hwnd_ = nullptr;
    BatterySnapshot snap_ = {};
    DWORD last_deactivate_tick_ = 0;

    bool pinned_ = false;
    bool behind_windows_ = false;
    int saved_x_ = kWidgetPosUnset;
    int saved_y_ = kWidgetPosUnset;
    int opacity_pct_ = kDefaultFlyoutOpacityPct;
    std::map<std::wstring, bool> hidden_devices_;
    bool preview_open_ = false;

    float current_width_dip_ = 392.0f;
    float current_height_dip_ = 194.0f;
    bool occluded_ = false;
    bool desktop_foreground_lift_ = false;

    bool hover_refresh_ = false;
    bool hover_pin_ = false;
    RECT refresh_hit_dip_ = { 348, 10, 376, 36 };
    RECT pin_hit_dip_ = { 318, 10, 346, 36 };

    struct D2DContext;
    D2DContext* d2d_ = nullptr;
};
