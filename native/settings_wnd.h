#pragma once
#include "state.h"
#include <string>

struct SettingsCallbacks {
    void* ctx = nullptr;
    void (*onConfigChanged)(void* ctx, const PersistedConfig& newCfg, bool saveToDisk, bool previewFlyout) = nullptr;
    void (*onDeviceVisibilityToggled)(void* ctx, const std::wstring& deviceId, bool visible) = nullptr;
    void (*onDeviceAliasChanged)(void* ctx, const std::wstring& deviceId, const std::wstring& newAlias) = nullptr;
    void (*onStartupToggled)(void* ctx, bool enabled) = nullptr;
    void (*onDeactivated)(void* ctx, HWND newActiveHwnd) = nullptr;
    void (*onClosed)(void* ctx) = nullptr;
};

// Non-interactive automation messages
constexpr UINT WM_APP_SET_LANG_IDX   = WM_APP + 25; // wParam = 0 ("auto") or 1..13
constexpr UINT WM_APP_TOGGLE_ADV_TWS = WM_APP + 26; // toggles AdvancedTwsBle (0 <-> 1)

class SettingsWindow {
public:
    SettingsWindow();
    ~SettingsWindow();

    void Open(HINSTANCE hInst, HWND ownerHwnd, const PersistedConfig& cfg,
              const BatterySnapshot& snap, bool startupEnabled, const SettingsCallbacks& cb,
              bool activate = true, int initialX = kWidgetPosUnset, int initialY = kWidgetPosUnset);
    void Close();
    bool IsOpen() const;

    void UpdateState(const PersistedConfig& cfg, const BatterySnapshot& snap, bool startupEnabled);
    void RefreshTheme();

private:
    static LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);
    LRESULT HandleMessage(UINT msg, WPARAM wParam, LPARAM lParam);

    struct LayoutMetrics {
        int visibleRows = 1;
        int maxScroll = 0;
        float devCardTop = 278.0f;
        float devCardBottom = 316.0f;
        float twsCardTop = 328.0f;
        float twsCardBottom = 384.0f;
        float langCardTop = 394.0f;
        float langCardBottom = 442.0f;
        float startCardTop = 452.0f;
        float startCardBottom = 500.0f;
        float totalHeight = 516.0f;
    };

    LayoutMetrics ComputeLayout() const;
    void ResizeWindowToFitLayout(bool recenter);

    void ApplyWindowChrome();
    void UpdateWindowIcons();
    void DestroyWindowIcons();
    bool EnsureD2DResources();
    void ReleaseAllD2DResources();
    void Render();

    int HitTestZone(float dipX, float dipY, int& outDeviceIdx, bool& outIsRenameBtn) const;
    int OpacityFromDipX(float dipX) const;
    void OpenRenameDialogForDevice(int deviceIdx);
    void OpenLanguageDropdownMenu();

    HINSTANCE hinst_ = nullptr;
    HWND owner_hwnd_ = nullptr;
    HWND hwnd_ = nullptr;
    HICON icon_small_ = nullptr;
    HICON icon_big_ = nullptr;

    PersistedConfig cfg_ = {};
    BatterySnapshot snap_ = {};
    bool startup_enabled_ = false;
    SettingsCallbacks cb_ = {};

    int hover_zone_ = -1;
    int hover_dev_idx_ = -1;
    bool hover_rename_btn_ = false;
    bool dragging_slider_ = false;
    int device_scroll_ = 0;
    float last_layout_height_dip_ = 0.0f;

    struct D2DResources;
    D2DResources* d2d_ = nullptr;
};
