#pragma once
#define WIN32_LEAN_AND_MEAN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <cstdint>
#include <map>
#include <string>
#include <vector>
#include "providers/battery_device.h"

enum class IconMode : int {
    DualNumeric   = 0,   // Two numeric tray icons
    SingleMinimal = 1,   // Single minimalist tray icon
    SingleNumeric = 2    // Single numeric tray icon (lowest battery device)
};

enum class ItemVisualState : int {
    Unknown  = 0,        // Never read yet ("--")
    Active   = 1,        // Active live reading
    Charging = 2,        // Charging live (shows lightning indicator)
    Cached   = 3         // Sleeping / disconnected / closed case (dimmed gray with last %)
};

struct RingItemState {
    int pct = -1;                 // 1..100, or -1 if never read
    bool charging = false;
    bool live = false;            // true = reporting right now; false = cached/sleeping/closed
    int voltage_mv = 0;           // Mouse only (e.g. 3980 -> 3.98V)
    bool wired = false;           // Mouse only
    bool sleeping = false;        // Mouse only (dongle present, mouse asleep)
    bool in_ear = false;          // L/R earbuds
    bool out_of_case = false;     // L/R earbuds

    ItemVisualState visual_state() const {
        if (pct < 1 || pct > 100) return ItemVisualState::Unknown;
        if (!live) return ItemVisualState::Cached;
        if (charging) return ItemVisualState::Charging;
        return ItemVisualState::Active;
    }
};

struct BatterySnapshot {
    RingItemState mouse;
    RingItemState left_bud;
    RingItemState right_bud;
    RingItemState case_box;

    bool mouse_present = false;   // True if a compatible ATK/VXE mouse/dongle is currently detected
    bool bt_found = false;        // True if a compatible Bluetooth audio device is paired/found
    bool bt_connected = false;
    bool bt_rfcomm_live = false;
    bool bt_is_tws_split = false; // True if L/R/Case individual readings are supported/available
    bool case_lid_open = false;
    int bt_fallback_pct = -1;     // SetupAPI DEVPKEY_Bluetooth_Battery
    wchar_t mouse_name[64] = L"";
    wchar_t bt_name[64] = L"";
    SYSTEMTIME last_mouse_time = {};
    SYSTEMTIME last_bt_time = {};
    std::vector<BatteryDevice> devices;

    bool has_mouse() const {
        return mouse_present || mouse.live || mouse.sleeping || (mouse.pct >= 1 && mouse.pct <= 100);
    }

    bool has_bt() const {
        return bt_found || bt_connected || bt_rfcomm_live ||
               (bt_fallback_pct >= 1 && bt_fallback_pct <= 100) ||
               (left_bud.pct >= 1 && left_bud.pct <= 100) ||
               (right_bud.pct >= 1 && right_bud.pct <= 100) ||
               (case_box.pct >= 1 && case_box.pct <= 100);
    }

    bool has_split_buds() const {
        return bt_is_tws_split || bt_rfcomm_live ||
               (left_bud.pct >= 1 && right_bud.pct >= 1) ||
               (case_box.pct >= 1);
    }
};

constexpr int kWidgetPosUnset          = -32000;
constexpr int kMinFlyoutOpacityPct     = 0;
constexpr int kMaxFlyoutOpacityPct     = 100;
constexpr int kDefaultFlyoutOpacityPct = 75;

struct PersistedConfig {
    IconMode icon_mode = IconMode::DualNumeric;
    int poll_interval_sec = 150;

    // Flyout continuous opacity (0%..100%)
    int flyout_opacity_pct = kDefaultFlyoutOpacityPct;

    // Visible devices filter (applies to both widget and system tray)
    bool show_mouse = true;
    bool show_headphones = true;
    bool show_case = true;
    std::map<std::wstring, bool> hidden_devices; // key = BatteryDevice::id, true = hidden

    bool IsDeviceVisible(const std::wstring& id) const {
        auto it = hidden_devices.find(id);
        return it == hidden_devices.end() || !it->second;
    }

    // On-demand advanced TWS BLE/RFCOMM scanner (default 0 to keep idle RAM < 1 MB)
    bool advanced_tws_ble = false;

    // UI language code ("auto" or one of the 13 supported codes in i18n.h)
    wchar_t language[16] = L"auto";

    // Widget mode & placement
    bool widget_pinned = false;
    bool widget_behind_windows = false; // false = Topmost, true = Bottom (behind windows)
    int widget_x = kWidgetPosUnset;
    int widget_y = kWidgetPosUnset;

    // Cached last known percentages (preserved across closed case / sleep / restarts)
    int last_mouse_pct = -1;
    int last_mouse_mv = 0;
    int last_left_pct = -1;
    int last_right_pct = -1;
    int last_case_pct = -1;
    uint64_t bt_mac_addr = 0;
    wchar_t last_mouse_name[64] = L"";
    wchar_t last_bt_name[64] = L"";
};

// Persistence (%APPDATA%\BatteryTray\config.ini) & Startup Registry helpers
std::wstring GetStateIniPath();
PersistedConfig LoadPersistedConfig();
void SavePersistedConfig(const PersistedConfig& cfg);

// Key-value map helpers for [DeviceNames] and [DeviceAliases] in config.ini
std::map<std::wstring, std::wstring> LoadIniSectionMap(const wchar_t* section);
void SaveIniSectionValue(const wchar_t* section, const std::wstring& key, const std::wstring& value);

bool IsStartupEnabled();
bool SetStartupEnabled(bool enabled);
void MigratePythonStartupIfPresent();
bool IsSystemLightTheme(bool forTaskbar);

// Native Windows 10 1903+ / Windows 11 dark/light theme support for Win32 popup menus & windows
void InitNativeDarkThemeSupport();
void SyncNativeMenuTheme(bool forTaskbarMenu = true);
void ApplyDarkThemeToWindow(HWND hwnd, bool forTaskbarMenu = false);
